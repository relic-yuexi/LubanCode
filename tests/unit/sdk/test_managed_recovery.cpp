#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include <lubancore/managed.hpp>

using namespace lubancore::managed::v1;

namespace {

struct TempDir {
    std::filesystem::path path;

    explicit TempDir(const std::string& label) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("lubancore_managed_test_" + label + "_" + std::to_string(stamp));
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

TEST_CASE("managed.v1.ValidateSessionOwnership rejects invalid fields") {
    SessionOwnership ok{"tenant-a", "proj-1", "ws-1", "sess-1", 1};
    CHECK(ValidateSessionOwnership(ok).has_value());

    SessionOwnership zero_version = ok;
    zero_version.binding_version = 0;
    CHECK_FALSE(ValidateSessionOwnership(zero_version).has_value());

    SessionOwnership empty_tenant = ok;
    empty_tenant.tenant_id.clear();
    CHECK_FALSE(ValidateSessionOwnership(empty_tenant).has_value());
}

TEST_CASE("managed.v1.ManagedSessionHandle open, prepare, idempotency, commit, and reopen") {
    TempDir temp("lifecycle");
    const SessionOwnership ownership{"tenant-a", "proj-1", "ws-1", "sess-100", 1};

    OpenOptions opts;
    opts.ownership = ownership;
    opts.session_dir = PathUtf8(temp.path / "sess-100");
    opts.create_if_missing = true;

    auto opened = ManagedSessionHandle::OpenSameId(opts);
    REQUIRE(opened.has_value());
    CHECK(opened->descriptor().ownership == ownership);
    CHECK_FALSE(opened->is_closed());

    auto prep1 = opened->PrepareOperation(
        "op-1", "client-key-1", "input-1", R"({"prompt":"hello"})", Durability::ProcessCrash);
    REQUIRE(prep1.has_value());
    CHECK_FALSE(prep1->duplicate);
    CHECK(prep1->payload_hash.size() == 64);

    // Repeating same client key with identical payload returns duplicate receipt.
    auto prep_dup = opened->PrepareOperation(
        "op-2", "client-key-1", "input-1", R"({"prompt":"hello"})", Durability::ProcessCrash);
    REQUIRE(prep_dup.has_value());
    CHECK(prep_dup->duplicate);
    CHECK(prep_dup->operation_id == "op-1");

    // Repeating same client key with divergent payload fails.
    auto prep_conflict = opened->PrepareOperation(
        "op-3", "client-key-1", "input-1", R"({"prompt":"different"})", Durability::ProcessCrash);
    CHECK_FALSE(prep_conflict.has_value());
    CHECK(prep_conflict.error().code == "managed.operation.idempotency_conflict");

    // Commit finalizes the operation.
    auto commit = opened->CommitOperation(
        *prep1, "turn-1", "succeeded", {"msg-1"}, true, Durability::ProcessCrash);
    REQUIRE(commit.has_value());
    CHECK(commit->committed());
    CHECK(commit->operation_id == "op-1");
    CHECK(commit->turn_id == "turn-1");
    REQUIRE(commit->confirmed_durability.has_value());
    CHECK(*commit->confirmed_durability == Durability::ProcessCrash);

    // Re-committing is rejected.
    CHECK_FALSE(opened->CommitOperation(*prep1, "turn-2", "succeeded").has_value());

    REQUIRE(opened->CloseChecked().has_value());
    REQUIRE(opened->CloseChecked().has_value());
    CHECK(opened->is_closed());

    // Read-only recovery inspection still works after CloseChecked().
    auto plan = opened->InspectRecovery();
    REQUIRE(plan.has_value());
    CHECK(plan->state == RecoveryState::Clean);
    CHECK(plan->can_reopen);
    CHECK(plan->finalized_operations.size() == 1);
    CHECK(plan->incomplete_operations.empty());

    // Same-ID reopen succeeds; mismatched ownership fails.
    opts.create_if_missing = false;
    auto reopened = ManagedSessionHandle::OpenSameId(opts);
    REQUIRE(reopened.has_value());
    REQUIRE(reopened->CloseChecked().has_value());

    OpenOptions wrong_owner = opts;
    wrong_owner.ownership.tenant_id = "tenant-b";
    auto rejected = ManagedSessionHandle::OpenSameId(wrong_owner);
    CHECK_FALSE(rejected.has_value());
    CHECK(rejected.error().code == "managed.ownership.mismatch");
}

TEST_CASE("managed.v1.InspectRecovery detects incomplete commits and truncated ledgers") {
    TempDir temp("recovery");
    const SessionOwnership ownership{"tenant-r", "proj-r", "ws-r", "sess-r", 2};
    const auto session_dir = temp.path / "sess-r";

    OpenOptions opts;
    opts.ownership = ownership;
    opts.session_dir = PathUtf8(session_dir);
    opts.create_if_missing = true;

    auto handle = ManagedSessionHandle::OpenSameId(opts);
    REQUIRE(handle.has_value());
    auto prep = handle->PrepareOperation("op-crash", "ck-crash", "in-crash", R"({"x":1})");
    REQUIRE(prep.has_value());
    REQUIRE(handle->CloseChecked().has_value());

    // Prepared but not finalized -> IncompleteCommit.
    auto plan = InspectSessionRecovery(PathUtf8(session_dir), ownership);
    REQUIRE(plan.has_value());
    CHECK(plan->state == RecoveryState::IncompleteCommit);
    CHECK(plan->can_reopen);
    REQUIRE(plan->incomplete_operations.size() == 1);
    CHECK(plan->incomplete_operations.front() == "op-crash");

    // Disallowing incomplete recovery refuses reopen.
    OpenOptions strict = opts;
    strict.create_if_missing = false;
    strict.allow_incomplete_recovery = false;
    CHECK_FALSE(ManagedSessionHandle::OpenSameId(strict).has_value());

    // Append truncated trailing line -> Rejected.
    {
        std::ofstream out(session_dir / "operations.jsonl", std::ios::binary | std::ios::app);
        out << R"({"schemaVersion":2,"kind":"operation.fin)";
    }
    auto corrupt = InspectSessionRecovery(PathUtf8(session_dir), ownership);
    REQUIRE(corrupt.has_value());
    CHECK(corrupt->state == RecoveryState::Rejected);
    CHECK_FALSE(corrupt->can_reopen);
    CHECK(corrupt->requires_manual_intervention);
}
