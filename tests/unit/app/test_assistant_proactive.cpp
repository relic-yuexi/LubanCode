#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "app/assistant_proactive.hpp"
#include "app_server/server.hpp"

namespace fs = std::filesystem;
using lubancode::app::AssistantProactiveFace;
using lubancode::app::RegisterAssistantProactiveMethods;

namespace {

struct TempDir {
    fs::path path;

    explicit TempDir(const std::string& label) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("lubancode_proactive_test_" + label + "_" + std::to_string(stamp));
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

nlohmann::json CallRpc(lubancode::app_server::Dispatcher& dispatcher, int id,
                       const std::string& method, nlohmann::json params) {
    lubancode::app_server::DispatchContext ctx;
    lubancode::app_server::IncomingRequest init_req{0, "initialize", nlohmann::json::object()};
    (void)dispatcher.HandleRequest(init_req, ctx);
    lubancode::app_server::IncomingNotification init_note{"initialized", nlohmann::json::object()};
    (void)dispatcher.HandleNotification(init_note, ctx);

    lubancode::app_server::IncomingRequest req{id, method, std::move(params)};
    const auto out = dispatcher.HandleRequest(req, ctx);
    REQUIRE(out.outbound.size() == 1);
    return nlohmann::json::parse(out.outbound[0]);
}

}  // namespace

TEST_CASE("assistant_proactive: signal ingest/list/digest enforce dedupe and sensitivity filter") {
    TempDir tmp("signals");
    std::int64_t now = 1700000000000LL;
    std::vector<std::pair<std::string, nlohmann::json>> events;

    AssistantProactiveFace::Options opts;
    opts.state_root = tmp.path;
    opts.now_ms = [&]() { return now; };
    opts.event_sink = [&](const std::string& method, const nlohmann::json& params) {
        events.emplace_back(method, params);
    };
    auto face = std::make_shared<AssistantProactiveFace>(std::move(opts));
    lubancode::app_server::Dispatcher dispatcher;
    RegisterAssistantProactiveMethods(dispatcher, face);

    const auto added = CallRpc(dispatcher, 1, "signal/ingest", {
        {"sourceKind", "webhook"},
        {"sourceId", "github-ci"},
        {"externalId", "pr-409"},
        {"title", "PR #409 windows-msvc failed"},
        {"summary", "LNK2019 unresolved external symbol main"},
        {"sensitivity", "internal"},
        {"tags", nlohmann::json::array({"ci", "windows"})},
    });
    REQUIRE(added.contains("result"));
    CHECK(added["result"]["status"] == "added");
    CHECK(events.size() == 1);
    CHECK(events[0].first == "signal/ingested");

    // Identical content -> duplicate (no new event).
    const auto dup = CallRpc(dispatcher, 2, "signal/ingest", {
        {"sourceKind", "webhook"},
        {"sourceId", "github-ci"},
        {"externalId", "pr-409"},
        {"title", "PR #409 windows-msvc failed"},
        {"summary", "LNK2019 unresolved external symbol main"},
        {"sensitivity", "internal"},
        {"tags", nlohmann::json::array({"ci", "windows"})},
    });
    REQUIRE(dup.contains("result"));
    CHECK(dup["result"]["status"] == "duplicate");
    CHECK(events.size() == 1);

    // Private signal must be hidden by default (maxSensitivity = internal).
    const auto priv = CallRpc(dispatcher, 3, "signal/ingest", {
        {"sourceKind", "calendar"},
        {"sourceId", "personal"},
        {"externalId", "cal-1"},
        {"title", "Private doctor appointment"},
        {"sensitivity", "private"},
    });
    REQUIRE(priv.contains("result"));
    CHECK(priv["result"]["status"] == "added");

    const auto listed = CallRpc(dispatcher, 4, "signal/list", nlohmann::json::object());
    REQUIRE(listed.contains("result"));
    REQUIRE(listed["result"]["items"].size() == 1);
    CHECK(listed["result"]["items"][0]["sourceId"] == "github-ci");

    const auto digest = CallRpc(dispatcher, 5, "signal/digest", nlohmann::json::object());
    REQUIRE(digest.contains("result"));
    const std::string text = digest["result"]["digest"].get<std::string>();
    CHECK(text.find("PR #409") != std::string::npos);
    CHECK(text.find("doctor") == std::string::npos);
}

TEST_CASE("assistant_proactive: idea propose/list/snooze/accept/dismiss with CAS and dedupe") {
    TempDir tmp("ideas");
    std::int64_t now = 1700000000000LL;
    std::vector<std::string> event_names;

    AssistantProactiveFace::Options opts;
    opts.state_root = tmp.path;
    opts.now_ms = [&]() { return now; };
    opts.event_sink = [&](const std::string& method, const nlohmann::json&) {
        event_names.push_back(method);
    };
    auto face = std::make_shared<AssistantProactiveFace>(std::move(opts));
    lubancode::app_server::Dispatcher dispatcher;
    RegisterAssistantProactiveMethods(dispatcher, face);

    const auto proposed = CallRpc(dispatcher, 1, "idea/propose", {
        {"title", "Fix PR #409 doctest main macro"},
        {"summary", "Pass DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN on compile command line"},
        {"proposedPrompt", "Fix tests/CMakeLists.txt main.cpp macro"},
        {"riskLevel", "read_only"},
        {"triggerKind", "signal_event"},
        {"dedupeKey", "ci:pr-409:main-macro"},
    });
    REQUIRE(proposed.contains("result"));
    CHECK(proposed["result"]["status"] == "ok");
    const std::string idea_id = proposed["result"]["ideaId"].get<std::string>();
    const auto rev1 = proposed["result"]["card"]["revision"].get<std::uint64_t>();
    CHECK(rev1 == 1);
    CHECK(event_names.size() == 1);
    CHECK(event_names[0] == "idea/updated");

    // Duplicate dedupeKey is suppressed without spamming events.
    const auto dup = CallRpc(dispatcher, 2, "idea/propose", {
        {"title", "Fix PR #409 doctest main macro"},
        {"summary", "Pass DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN on compile command line"},
        {"proposedPrompt", "Fix tests/CMakeLists.txt main.cpp macro"},
        {"dedupeKey", "ci:pr-409:main-macro"},
    });
    REQUIRE(dup.contains("result"));
    CHECK(dup["result"]["status"] == "suppressed");
    CHECK(event_names.size() == 1);

    // Wrong revision fails CAS check.
    const auto stale = CallRpc(dispatcher, 3, "idea/snooze", {
        {"ideaId", idea_id},
        {"expectedRevision", 99},
        {"snoozeUntilMs", now + 60000},
    });
    REQUIRE(stale.contains("error"));

    // Snooze succeeds, hidden until due.
    const auto snoozed = CallRpc(dispatcher, 4, "idea/snooze", {
        {"ideaId", idea_id},
        {"expectedRevision", rev1},
        {"snoozeUntilMs", now + 60000},
    });
    REQUIRE(snoozed.contains("result"));
    const auto rev2 = snoozed["result"]["card"]["revision"].get<std::uint64_t>();
    CHECK(rev2 == 2);

    const auto hidden = CallRpc(dispatcher, 5, "idea/list", nlohmann::json::object());
    REQUIRE(hidden.contains("result"));
    CHECK(hidden["result"]["items"].empty());

    // Advance past snooze deadline -> visible again.
    now += 61000;
    const auto visible = CallRpc(dispatcher, 6, "idea/list", nlohmann::json::object());
    REQUIRE(visible.contains("result"));
    REQUIRE(visible["result"]["items"].size() == 1);

    // Accept transitions to Accepted.
    const auto accepted = CallRpc(dispatcher, 7, "idea/accept", {
        {"ideaId", idea_id},
        {"expectedRevision", rev2},
        {"acceptedJobId", "sess-123"},
    });
    REQUIRE(accepted.contains("result"));
    CHECK(accepted["result"]["card"]["status"] == "accepted");
    CHECK(accepted["result"]["card"]["acceptedJobId"] == "sess-123");

    // Re-proposing same dedupeKey remains suppressed after acceptance.
    const auto after_accept = CallRpc(dispatcher, 8, "idea/propose", {
        {"title", "Fix PR #409 doctest main macro"},
        {"summary", "Pass DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN on compile command line"},
        {"proposedPrompt", "Fix tests/CMakeLists.txt main.cpp macro"},
        {"dedupeKey", "ci:pr-409:main-macro"},
    });
    REQUIRE(after_accept.contains("result"));
    CHECK(after_accept["result"]["status"] == "suppressed");
}
