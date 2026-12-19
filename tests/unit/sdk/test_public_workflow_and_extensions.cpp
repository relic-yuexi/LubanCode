#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <lubancore/dynamic_extensions.hpp>
#include <lubancore/workflow.hpp>

namespace wf = lubancore::workflow::v1;
namespace ext = lubancore::dynamic_extensions::v1;

namespace {

struct TempDir {
    std::filesystem::path path;

    explicit TempDir(const std::string& label) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("lubancore_wf_ext_test_" + label + "_" + std::to_string(stamp));
        std::filesystem::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::string PathUtf8(const std::filesystem::path& path) {
    const auto u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

} // namespace

TEST_CASE("workflow.v1.IDs, state transitions, validation, and run snapshots") {
    CHECK(wf::IsValidWorkflowId("daily-digest"));
    CHECK_FALSE(wf::IsValidWorkflowId("DailyDigest"));
    CHECK_FALSE(wf::IsValidWorkflowId("1bad"));
    CHECK(wf::IsCanonicalPackagedWorkflowId("acme.research:daily-digest"));
    CHECK_FALSE(wf::IsCanonicalPackagedWorkflowId("acme:daily-digest"));

    CHECK(wf::IsValidRunTransition(wf::RunState::Created, wf::RunState::Validating));
    CHECK(wf::IsValidRunTransition(wf::RunState::Running, wf::RunState::Succeeded));
    CHECK_FALSE(wf::IsValidRunTransition(wf::RunState::Succeeded, wf::RunState::Running));
    CHECK(wf::IsTerminalRunState(wf::RunState::BudgetExhausted));

    CHECK(wf::IsValidNodeTransition(wf::NodeStatus::Pending, wf::NodeStatus::Ready));
    CHECK(wf::IsValidNodeTransition(wf::NodeStatus::Running, wf::NodeStatus::RetryWait));
    CHECK_FALSE(wf::IsValidNodeTransition(wf::NodeStatus::Failed, wf::NodeStatus::Running));
    CHECK(wf::IsTerminalNodeStatus(wf::NodeStatus::Interrupted));

    const std::string catalog_json = R"({
      "entries": [
        {
          "id": "paper-review",
          "version": "1.0.0",
          "name": "Paper Review",
          "scope": "project",
          "aliases": ["review", "blocked-alias"],
          "nodes": [
            {"id": "fetch", "kind": "tool", "target": "search_papers"},
            {"id": "summarize", "kind": "llm", "depends_on": ["fetch"]}
          ]
        }
      ],
      "disabled_aliases": {"blocked-alias": "conflict with skill"}
    })";
    auto catalog = wf::LoadCatalogFromJson(catalog_json);
    REQUIRE(catalog.has_value());
    CHECK(catalog->Find("paper-review") != nullptr);
    CHECK(catalog->FindByAlias("review") != nullptr);
    CHECK(catalog->FindByAlias("blocked-alias") == nullptr);

    TempDir temp("runs");
    const auto run1_dir = temp.path / "run-001";
    std::filesystem::create_directories(run1_dir);
    {
        std::ofstream out(run1_dir / "manifest.json", std::ios::binary);
        out << R"({
          "run_id": "run-001",
          "workflow_id": "paper-review",
          "workflow_version": "1.0.0",
          "state": "succeeded",
          "started_at_ms": 1000,
          "nodes": [
            {"node_id": "fetch", "status": "succeeded", "attempt": 1},
            {"node_id": "summarize", "status": "succeeded", "attempt": 1}
          ]
        })";
    }

    wf::WorkflowFacade facade(*catalog, PathUtf8(temp.path));
    auto described = facade.Describe("paper-review");
    REQUIRE(described.has_value());

    wf::CapabilitySet caps;
    caps.tools = {"search_papers"};
    CHECK(facade.Validate(*described, caps).ok());

    wf::CapabilitySet missing_caps;
    auto missing_report = facade.Validate(*described, missing_caps);
    CHECK_FALSE(missing_report.ok());
    CHECK(missing_report.first_code() == "unknown_tool");

    // Cycle detection and unbounded loop rejection.
    wf::WorkflowDescriptor cyclic;
    cyclic.id = "bad-flow";
    cyclic.nodes = {
        {"a", wf::NodeKind::Llm, "", "", {"b"}, 0, 0, 0},
        {"b", wf::NodeKind::Loop, "", "", {"a"}, 0, 0, 0}
    };
    auto cycle_report = facade.Validate(cyclic);
    CHECK_FALSE(cycle_report.ok());
    CHECK(cycle_report.issues.size() >= 2);

    auto runs = facade.ListRuns("paper-review");
    REQUIRE(runs.has_value());
    REQUIRE(runs->size() == 1);
    CHECK(runs->front().run_id == "run-001");

    auto snap = facade.ReadRunSnapshot("run-001");
    REQUIRE(snap.has_value());
    CHECK(snap->state == wf::RunState::Succeeded);
    CHECK(snap->nodes.size() == 2);
}

TEST_CASE("dynamic_extensions.v1.ValidateManifest and ExtensionRegistry lifecycle") {
    ext::ExtensionManifest manifest;
    manifest.schema_version = 1;
    manifest.id = "acme.sample-ext";
    manifest.version = "1.2.3";
    manifest.display_name = "Sample Extension";
    manifest.capabilities = {ext::Capability::Tools, ext::Capability::Middleware};
    manifest.min_host_version = "1.0.0";
    manifest.max_host_version = "2.0.0";

    auto ok_issues = ext::ExtensionRegistry::ValidateManifest(manifest, "1.5.0");
    REQUIRE(ok_issues.has_value());
    CHECK(ok_issues->empty());

    auto old_host = ext::ExtensionRegistry::ValidateManifest(manifest, "0.9.0");
    REQUIRE(old_host.has_value());
    CHECK_FALSE(old_host->empty());
    CHECK(old_host->front().code == "host_version_too_old");

    ext::ExtensionManifest bad = manifest;
    bad.id = "bad id with spaces";
    bad.expected_sha256 = "NOTHEX";
    bad.capabilities = {ext::Capability::Tools, ext::Capability::Tools};
    auto bad_issues = ext::ExtensionRegistry::ValidateManifest(bad);
    REQUIRE(bad_issues.has_value());
    CHECK(bad_issues->size() >= 3);

    std::vector<ext::LifecyclePhase> seen_phases;
    ext::LoadOptions load_opts;
    load_opts.host_version = "1.5.0";
    load_opts.on_phase_change = [&seen_phases](const ext::ExtensionManifest&, ext::LifecyclePhase phase) -> lubancore::Result<void> {
        seen_phases.push_back(phase);
        return {};
    };

    ext::ExtensionRegistry registry;
    auto handle = registry.Load(manifest, load_opts);
    REQUIRE(handle.has_value());
    CHECK(handle->phase == ext::LifecyclePhase::Loaded);
    CHECK(registry.List().size() == 1);

    // Duplicate load rejected.
    CHECK_FALSE(registry.Load(manifest, load_opts).has_value());

    REQUIRE(registry.SetPhase(manifest.id, ext::LifecyclePhase::Active).has_value());
    auto active = registry.Get(manifest.id);
    REQUIRE(active.has_value());
    CHECK(active->phase == ext::LifecyclePhase::Active);

    // Invalid transition rejected.
    CHECK_FALSE(registry.SetPhase(manifest.id, ext::LifecyclePhase::Validated).has_value());

    REQUIRE(registry.Unload(manifest.id).has_value());
    CHECK(registry.List().empty());
    REQUIRE(seen_phases.size() == 5);
    CHECK(seen_phases[0] == ext::LifecyclePhase::Validated);
    CHECK(seen_phases[1] == ext::LifecyclePhase::Loaded);
    CHECK(seen_phases[2] == ext::LifecyclePhase::Active);
    CHECK(seen_phases[3] == ext::LifecyclePhase::Stopping);
    CHECK(seen_phases[4] == ext::LifecyclePhase::Unloaded);
}
