#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#include <lubancore/tenant_runtime.hpp>

using namespace lubancore::tenant::v1;
namespace auth = lubancore::authorization::v1;
namespace storage = lubancore::storage::v1;
namespace fs = std::filesystem;

namespace {

struct TempDir {
    fs::path path;

    explicit TempDir(const std::string& label) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("lubancore_tenant_test_" + label + "_" + std::to_string(stamp));
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

std::string PathUtf8(const fs::path& path) {
    const auto u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

fs::path IoPath(const fs::path& path) {
#if defined(_WIN32)
    const auto abs = fs::absolute(path).lexically_normal();
    const auto& s = abs.native();
    if (s.rfind(L"\\\\?\\", 0) == 0 || s.rfind(L"\\\\.\\", 0) == 0) {
        return abs;
    }
    if (s.rfind(L"\\\\", 0) == 0) {
        return fs::path(L"\\\\?\\UNC\\" + s.substr(2));
    }
    return fs::path(L"\\\\?\\" + s);
#else
    return path;
#endif
}

auth::AuthenticatedSubject MakeUser(const std::string& tenant_id, const std::string& user_id) {
    return auth::AuthenticatedSubject{
        tenant_id,
        user_id,
        auth::ActorKind::User,
        "cred-" + user_id
    };
}

auth::ExecutionContext MakeCtx(
    const auth::AuthenticatedSubject& actor,
    const std::string& tenant_id,
    const std::string& project_id,
    const std::string& workspace_key,
    const std::string& session_id,
    std::uint64_t binding_version = 1) {
    auth::ExecutionContext ctx;
    ctx.request_actor = actor;
    ctx.resource = {tenant_id, project_id, workspace_key, session_id};
    ctx.project_binding_version = binding_version;
    return ctx;
}

class FaultingJournalStore final : public storage::JournalStore {
public:
    struct SharedState {
        std::mutex mutex;
        std::vector<storage::JournalRecord> records;
        std::uint64_t head_seq = 0;
        bool return_indeterminate_next = false;
        bool throw_next = false;
        bool fail_close = false;
        int close_calls = 0;
        int append_attempts = 0;
    };

    explicit FaultingJournalStore(std::shared_ptr<SharedState> state)
        : state_(std::move(state)) {}

    storage::WriteReceipt Append(
        const storage::JournalRecord& record,
        storage::Durability required_durability) override {
        std::lock_guard<std::mutex> lock(state_->mutex);
        ++state_->append_attempts;
        if (state_->throw_next) {
            state_->throw_next = false;
            throw std::runtime_error("simulated journal crash mid-append");
        }
        if (state_->return_indeterminate_next) {
            state_->return_indeterminate_next = false;
            storage::WriteReceipt receipt;
            receipt.state = storage::CommitState::Indeterminate;
            receipt.error = {"test.journal.indeterminate", "injected indeterminate write"};
            return receipt;
        }
        storage::JournalRecord stored = record;
        stored.sequence = ++state_->head_seq;
        stored.bytes = stored.payload_json.size();
        if (stored.sha256.empty()) {
            stored.sha256 = storage::ComputeSha256Hex(stored.payload_json);
        }
        state_->records.push_back(stored);

        storage::WriteReceipt receipt;
        receipt.state = storage::CommitState::Committed;
        receipt.confirmed_durability = required_durability;
        receipt.sequence = stored.sequence;
        receipt.sha256 = stored.sha256;
        receipt.bytes = stored.bytes;
        return receipt;
    }

    lubancore::Result<storage::JournalRangeResult> ReadRange(
        const storage::JournalReadRange& range) const override {
        std::lock_guard<std::mutex> lock(state_->mutex);
        storage::JournalRangeResult result;
        result.next_sequence = range.from_sequence;
        for (const auto& rec : state_->records) {
            if (rec.sequence < range.from_sequence) {
                continue;
            }
            if (range.to_sequence_exclusive != 0 && rec.sequence >= range.to_sequence_exclusive) {
                break;
            }
            if (!range.stream_id.empty() && rec.stream_id != range.stream_id) {
                continue;
            }
            if (result.records.size() >= range.limits.max_records ||
                rec.payload_json.size() > range.limits.max_bytes - result.total_bytes) {
                result.truncated = true;
                result.next_sequence = rec.sequence;
                return result;
            }
            result.total_bytes += rec.payload_json.size();
            result.next_sequence = rec.sequence + 1;
            result.records.push_back(rec);
        }
        return result;
    }

    lubancore::Result<std::uint64_t> HeadSequence() const override {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->head_seq;
    }

    lubancore::Result<void> CloseChecked() override {
        std::lock_guard<std::mutex> lock(state_->mutex);
        ++state_->close_calls;
        if (state_->fail_close) {
            return std::unexpected(lubancore::Error{
                "test.journal.close_failed",
                "injected close failure"
            });
        }
        return {};
    }

private:
    std::shared_ptr<SharedState> state_;
};

class CorruptingBlobStore final : public storage::BlobStore {
public:
    struct SharedState {
        std::mutex mutex;
        std::map<std::string, std::string> blobs;
        bool corrupt_on_read = false;
        int put_calls = 0;
        int close_calls = 0;
    };

    explicit CorruptingBlobStore(std::shared_ptr<SharedState> state)
        : state_(std::move(state)) {}

    storage::WriteReceipt Put(const storage::BlobPutRequest& request) override {
        std::lock_guard<std::mutex> lock(state_->mutex);
        ++state_->put_calls;
        state_->blobs[request.descriptor.sha256] = request.bytes;
        storage::WriteReceipt receipt;
        receipt.state = storage::CommitState::Committed;
        receipt.confirmed_durability = request.required_durability;
        receipt.sha256 = storage::ComputeSha256Hex(request.bytes);
        receipt.bytes = request.bytes.size();
        return receipt;
    }

    lubancore::Result<std::string> Get(
        const storage::BlobDescriptor& descriptor,
        std::size_t byte_cap) const override {
        std::lock_guard<std::mutex> lock(state_->mutex);
        const auto it = state_->blobs.find(descriptor.sha256);
        if (it == state_->blobs.end()) {
            return std::unexpected(lubancore::Error{"storage.blob.not_found", "missing"});
        }
        if (it->second.size() > byte_cap) {
            return std::unexpected(lubancore::Error{"storage.blob.too_large", "too large"});
        }
        std::string out = it->second;
        if (state_->corrupt_on_read && !out.empty()) {
            out[0] = static_cast<char>(out[0] ^ 0x01);
        }
        return out;
    }

    lubancore::Result<storage::BlobMetadata> Head(
        const storage::BlobDescriptor& descriptor) const override {
        std::lock_guard<std::mutex> lock(state_->mutex);
        const auto it = state_->blobs.find(descriptor.sha256);
        return storage::BlobMetadata{descriptor, it != state_->blobs.end(), 0};
    }

    lubancore::Result<void> Delete(const storage::BlobDescriptor& descriptor) override {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->blobs.erase(descriptor.sha256);
        return {};
    }

    lubancore::Result<void> CloseChecked() override {
        std::lock_guard<std::mutex> lock(state_->mutex);
        ++state_->close_calls;
        return {};
    }

private:
    std::shared_ptr<SharedState> state_;
};

bool IsPathStrictlyInside(const fs::path& root, const fs::path& candidate) {
    const auto rel = candidate.lexically_relative(root);
    if (rel.empty()) {
        return false;
    }
    for (const auto& part : rel) {
        if (part == "..") {
            return false;
        }
    }
    return true;
}

} // namespace

TEST_CASE("tenant.v1.Create enforces non-null policy and absolute managed_root") {
    TempDir temp("create");
    auto policy = auth::RevocablePolicy::Create();

    TenantRuntimeOptions null_policy;
    null_policy.managed_root = PathUtf8(temp.path);
    auto r1 = TenantScopedRuntime::Create(null_policy);
    CHECK_FALSE(r1.has_value());
    CHECK(r1.error().code == "tenant.policy_missing");

    TenantRuntimeOptions empty_root;
    empty_root.policy = policy;
    CHECK_FALSE(TenantScopedRuntime::Create(empty_root).has_value());

    TenantRuntimeOptions rel_root;
    rel_root.managed_root = "relative/managed";
    rel_root.policy = policy;
    CHECK_FALSE(TenantScopedRuntime::Create(rel_root).has_value());

    TenantRuntimeOptions dot_root;
    dot_root.managed_root = PathUtf8(temp.path / ".." / "escape");
    dot_root.policy = policy;
    CHECK_FALSE(TenantScopedRuntime::Create(dot_root).has_value());

    TenantRuntimeOptions ok;
    ok.managed_root = PathUtf8(temp.path / "managed");
    ok.policy = policy;
    auto runtime = TenantScopedRuntime::Create(ok);
    REQUIRE(runtime.has_value());
}

TEST_CASE("tenant.v1.Multi-tenant isolation matrix with identical ids and identical blob bytes") {
    TempDir temp("isolation");
    const std::string managed_root = PathUtf8(temp.path / "managed");
    auto policy = auth::RevocablePolicy::Create();

    const auto admin_a = MakeUser("tenant-a", "alice");
    const auto admin_b = MakeUser("tenant-b", "bob");
    const auto viewer_a = MakeUser("tenant-a", "viewer");

    REQUIRE(policy->BindProject({"tenant-a", "shared-proj", "shared-ws", 1}).has_value());
    REQUIRE(policy->BindProject({"tenant-b", "shared-proj", "shared-ws", 1}).has_value());
    REQUIRE(policy->SetTenantAdministrator(admin_a, true).has_value());
    REQUIRE(policy->SetTenantAdministrator(admin_b, true).has_value());
    REQUIRE(policy->Grant(
        viewer_a,
        {"tenant-a", "shared-proj", "shared-ws", "shared-sess"},
        {auth::Action::ReadSession}).has_value());

    TenantRuntimeOptions opts;
    opts.managed_root = managed_root;
    opts.policy = policy;
    auto rt_res = TenantScopedRuntime::Create(opts);
    REQUIRE(rt_res.has_value());
    auto& rt = *rt_res->get();

    const auto open_a = MakeCtx(admin_a, "tenant-a", "shared-proj", "shared-ws", "");
    const auto ctx_a = MakeCtx(admin_a, "tenant-a", "shared-proj", "shared-ws", "shared-sess");
    const auto ctx_a2 = MakeCtx(admin_a, "tenant-a", "shared-proj", "shared-ws", "sess-a2");
    const auto open_b = MakeCtx(admin_b, "tenant-b", "shared-proj", "shared-ws", "");
    const auto ctx_b = MakeCtx(admin_b, "tenant-b", "shared-proj", "shared-ws", "shared-sess");

    const std::string shared_blob_bytes = "identical-content-across-tenants";
    const std::string shared_blob_sha = storage::ComputeSha256Hex(shared_blob_bytes);

    auto sa = rt.OpenSession(open_a, "shared-sess", {}, 1000);
    REQUIRE(sa.has_value());
    CHECK(sa->tenant_id == "tenant-a");

    auto sa2 = rt.OpenSession(open_a, "sess-a2", {}, 1001);
    REQUIRE(sa2.has_value());

    auto sb = rt.OpenSession(open_b, "shared-sess", {}, 1002);
    REQUIRE(sb.has_value());
    CHECK(sb->tenant_id == "tenant-b");

    auto op_a = rt.SubmitOperation(ctx_a, "op-1", "ck-1", R"({"tenant":"a"})");
    REQUIRE(op_a.has_value());
    CHECK(op_a->state == kOperationStateAccepted);

    auto blob_a = rt.PutResultBlob(ctx_a, "res-1", shared_blob_bytes);
    REQUIRE(blob_a.has_value());
    CHECK(*blob_a == shared_blob_sha);

    auto blob_b = rt.PutResultBlob(ctx_b, "res-1", shared_blob_bytes);
    REQUIRE(blob_b.has_value());
    CHECK(*blob_b == shared_blob_sha);

    auto appr_a = rt.RecordApprovalRequest(ctx_a, "req-1", "run_command", shared_blob_sha);
    REQUIRE(appr_a.has_value());
    CHECK(appr_a->state == kApprovalStatePending);

    // Cross-tenant attempts: Tenant B actor targeting Tenant A resource.
    const auto cross = MakeCtx(admin_b, "tenant-a", "shared-proj", "shared-ws", "shared-sess");
    const auto cross_proj = MakeCtx(admin_b, "tenant-a", "shared-proj", "shared-ws", "");

    CHECK_FALSE(rt.ReadSession(cross).has_value());
    CHECK_FALSE(rt.ResumeSession(cross).has_value());
    CHECK_FALSE(rt.ListProjectSessions(cross_proj).has_value());
    CHECK_FALSE(rt.SubmitOperation(cross, "op-evil", "ck-evil", "{}").has_value());
    CHECK_FALSE(rt.CommitOperation(cross, "op-1", "hijack").has_value());
    CHECK_FALSE(rt.CancelOperation(cross, "op-1", "hijack").has_value());
    CHECK_FALSE(rt.ResolveApproval(cross, "req-1", true, "hijack").has_value());
    CHECK_FALSE(rt.ReadResultBlob(cross, "res-1").has_value());
    CHECK_FALSE(rt.CloseSession(cross).has_value());

    // Zero side effects on Tenant A.
    auto check_a = rt.ReadSession(ctx_a);
    REQUIRE(check_a.has_value());
    CHECK_FALSE(check_a->closed);
    auto approvals_a = rt.ListApprovals(ctx_a);
    REQUIRE(approvals_a.has_value());
    REQUIRE(approvals_a->size() == 1);
    CHECK(approvals_a->front().state == kApprovalStatePending);
    auto read_blob_a = rt.ReadResultBlob(ctx_a, "res-1");
    REQUIRE(read_blob_a.has_value());
    CHECK(*read_blob_a == shared_blob_bytes);

    // Tenant A's op is still accepted and can be committed cleanly.
    auto commit_a = rt.CommitOperation(ctx_a, "op-1", "done", shared_blob_sha);
    REQUIRE(commit_a.has_value());
    CHECK(commit_a->state == kOperationStateCommitted);

    // ListProjectSessions filters strictly within tenant and authorized sessions before counting/paginating.
    auto list_b = rt.ListProjectSessions(open_b);
    REQUIRE(list_b.has_value());
    CHECK(list_b->total_authorized == 1);
    REQUIRE(list_b->items.size() == 1);
    CHECK(list_b->items.front().tenant_id == "tenant-b");

    auto list_a_page1 = rt.ListProjectSessions(open_a, 1);
    REQUIRE(list_a_page1.has_value());
    CHECK(list_a_page1->total_authorized == 2);
    REQUIRE(list_a_page1->items.size() == 1);
    REQUIRE(list_a_page1->next_cursor.has_value());
    CHECK(list_a_page1->items.front().session_id == "sess-a2");

    auto list_a_page2 = rt.ListProjectSessions(open_a, 1, *list_a_page1->next_cursor);
    REQUIRE(list_a_page2.has_value());
    CHECK(list_a_page2->total_authorized == 2);
    REQUIRE(list_a_page2->items.size() == 1);
    CHECK_FALSE(list_a_page2->next_cursor.has_value());
    CHECK(list_a_page2->items.front().session_id == "shared-sess");

    const auto viewer_ctx = MakeCtx(viewer_a, "tenant-a", "shared-proj", "shared-ws", "");
    auto list_viewer = rt.ListProjectSessions(viewer_ctx, 10);
    REQUIRE(list_viewer.has_value());
    CHECK(list_viewer->total_authorized == 1);
    REQUIRE(list_viewer->items.size() == 1);
    CHECK(list_viewer->items.front().session_id == "shared-sess");

    // Corrupt Tenant A's blob file on disk -> Tenant A fails integrity check, Tenant B stays intact.
    std::size_t blob_files_found = 0;
    for (const auto& entry : fs::recursive_directory_iterator(
             IoPath(temp.path / "managed"))) {
        if (entry.is_regular_file() && entry.path().extension() == ".blob") {
            ++blob_files_found;
        }
    }
    CHECK(blob_files_found == 2);

    // Find the first blob file belonging to Tenant A via sha256 directory under tenants/.
    const std::string tenant_a_dir = "tenant-" + storage::ComputeSha256Hex("tenant-a");
    for (const auto& entry : fs::recursive_directory_iterator(
             IoPath(temp.path / "managed" / "tenants" / tenant_a_dir))) {
        if (entry.is_regular_file() && entry.path().extension() == ".blob") {
            std::string flipped = shared_blob_bytes;
            flipped[0] = static_cast<char>(flipped[0] ^ 0x01);
            std::ofstream out(IoPath(entry.path()), std::ios::binary | std::ios::trunc);
            out << flipped;
        }
    }
    auto corrupt_read_a = rt.ReadResultBlob(ctx_a, "res-1");
    CHECK_FALSE(corrupt_read_a.has_value());
    CHECK(corrupt_read_a.error().code == "storage.blob.checksum_mismatch");

    auto healthy_read_b = rt.ReadResultBlob(ctx_b, "res-1");
    REQUIRE(healthy_read_b.has_value());
    CHECK(*healthy_read_b == shared_blob_bytes);

    REQUIRE(rt.CloseSession(ctx_a).has_value());
    REQUIRE(rt.CloseSession(ctx_a2).has_value());
    REQUIRE(rt.CloseSession(ctx_b).has_value());
}

TEST_CASE("tenant.v1.Single-user bootstrap and mid-session live revocation") {
    TempDir temp("revocation");
    auto policy = auth::RevocablePolicy::Create();
    const auto solo = MakeUser("solo-tenant", "owner");
    REQUIRE(policy->BindProject({"solo-tenant", "proj-1", "ws-1", 1}).has_value());
    REQUIRE(policy->SetTenantAdministrator(solo, true).has_value());

    TenantRuntimeOptions opts;
    opts.managed_root = PathUtf8(temp.path / "managed");
    opts.policy = policy;
    opts.enable_single_tenant_admin_check = true;
    auto rt_res = TenantScopedRuntime::Create(opts);
    REQUIRE(rt_res.has_value());
    auto& rt = *rt_res->get();

    const auto open_ctx = MakeCtx(solo, "solo-tenant", "proj-1", "ws-1", "");
    const auto sess_ctx = MakeCtx(solo, "solo-tenant", "proj-1", "ws-1", "sess-1");
    REQUIRE(rt.OpenSession(open_ctx, "sess-1", {}, 2000).has_value());
    auto op = rt.SubmitOperation(sess_ctx, "op-1", "ck-1", R"({"step":1})");
    REQUIRE(op.has_value());
    const std::string arg_sha = storage::ComputeSha256Hex("{}");
    REQUIRE(rt.RecordApprovalRequest(sess_ctx, "req-1", "edit_file", arg_sha).has_value());
    REQUIRE(rt.PutResultBlob(sess_ctx, "b-1", "payload").has_value());

    // Revoke admin mid-session -> every subsequent call immediately fails closed.
    REQUIRE(policy->SetTenantAdministrator(solo, false).has_value());
    CHECK_FALSE(rt.ReadSession(sess_ctx).has_value());
    CHECK_FALSE(rt.SubmitOperation(sess_ctx, "op-2", "ck-2", "{}").has_value());
    CHECK_FALSE(rt.ReadResultBlob(sess_ctx, "b-1").has_value());
    CHECK_FALSE(rt.CancelOperation(sess_ctx, "op-1", "stop").has_value());
    CHECK_FALSE(rt.ResolveApproval(sess_ctx, "req-1", true, "ok").has_value());
    CHECK_FALSE(rt.CloseSession(sess_ctx).has_value());

    // Re-grant narrowly via Bind/Grant then unbind project -> blocked immediately.
    REQUIRE(policy->Grant(
        solo,
        {"solo-tenant", "proj-1", "ws-1", "sess-1"},
        {auth::Action::ReadSession, auth::Action::Submit, auth::Action::CloseSession}).has_value());
    CHECK(rt.ReadSession(sess_ctx).has_value());
    REQUIRE(policy->UnbindProject("solo-tenant", "proj-1", "ws-1").has_value());
    CHECK_FALSE(rt.ReadSession(sess_ctx).has_value());
    CHECK_FALSE(rt.CloseSession(sess_ctx).has_value());
}

TEST_CASE("tenant.v1.Config merge precedence and frozen snapshot persistence across ResumeSession") {
    TempDir temp("config");
    auto policy = auth::RevocablePolicy::Create();
    const auto admin = MakeUser("t1", "admin");
    REQUIRE(policy->BindProject({"t1", "p1", "w1", 1}).has_value());
    REQUIRE(policy->SetTenantAdministrator(admin, true).has_value());

    ConfigLayer g;
    g.model = "global-model";
    g.system_prompt = "global-prompt";
    g.max_turn_tokens = 1000;
    g.allow_full_tool_results = false;
    g.attributes = {{"k1", "g"}, {"k2", "g"}, {"k3", "g"}, {"k4", "g"}};

    ConfigLayer t;
    t.model = "tenant-model";
    t.max_turn_tokens = 2000;
    t.attributes = {{"k2", "t"}, {"k3", "t"}, {"k4", "t"}};

    ConfigLayer p;
    p.system_prompt = "project-prompt";
    p.allow_full_tool_results = true;
    p.attributes = {{"k3", "p"}, {"k4", "p"}};

    ConfigLayer s;
    s.model = "session-model";
    s.attributes = {{"k4", "s"}};

    const auto merged_a = MergeConfigLayers(g, t, p, s, 42);
    const auto merged_b = MergeConfigLayers(g, t, p, s, 42);
    CHECK(merged_a.model == "session-model");
    CHECK(merged_a.system_prompt == "project-prompt");
    CHECK(merged_a.max_turn_tokens == 2000);
    CHECK(merged_a.allow_full_tool_results == true);
    CHECK(merged_a.attributes.at("k1") == "g");
    CHECK(merged_a.attributes.at("k2") == "t");
    CHECK(merged_a.attributes.at("k3") == "p");
    CHECK(merged_a.attributes.at("k4") == "s");
    CHECK(merged_a.snapshot_sha256.size() == 64);
    CHECK(merged_a.snapshot_sha256 == merged_b.snapshot_sha256);

    TenantRuntimeOptions opts;
    opts.managed_root = PathUtf8(temp.path / "managed");
    opts.policy = policy;
    auto rt_res = TenantScopedRuntime::Create(opts);
    REQUIRE(rt_res.has_value());
    auto& rt = *rt_res->get();

    REQUIRE(rt.SetGlobalConfig(g).has_value());
    REQUIRE(rt.SetTenantConfig("t1", t).has_value());
    REQUIRE(rt.SetProjectConfig("t1", "p1", p).has_value());

    const auto open_ctx = MakeCtx(admin, "t1", "p1", "w1", "");
    const auto sess_ctx = MakeCtx(admin, "t1", "p1", "w1", "sess-frozen");
    auto opened = rt.OpenSession(open_ctx, "sess-frozen", s, 42);
    REQUIRE(opened.has_value());
    CHECK(opened->config == merged_a);

    auto blob_sha = rt.PutResultBlob(sess_ctx, "saved-blob", "persisted-value");
    REQUIRE(blob_sha.has_value());
    auto op = rt.SubmitOperation(sess_ctx, "op-1", "ck-1", R"({"x":1})");
    REQUIRE(op.has_value());
    REQUIRE(rt.CloseSession(sess_ctx).has_value());

    // Mutate all higher layers after close.
    ConfigLayer g2;
    g2.model = "new-global-model";
    g2.max_turn_tokens = 9999;
    REQUIRE(rt.SetGlobalConfig(g2).has_value());
    ConfigLayer t2;
    t2.system_prompt = "new-tenant-prompt";
    REQUIRE(rt.SetTenantConfig("t1", t2).has_value());
    ConfigLayer p2;
    p2.allow_full_tool_results = false;
    REQUIRE(rt.SetProjectConfig("t1", "p1", p2).has_value());

    // Resumed session preserves its original frozen config snapshot and replayed state.
    auto resumed = rt.ResumeSession(sess_ctx);
    REQUIRE(resumed.has_value());
    CHECK(resumed->config == merged_a);
    auto read_blob = rt.ReadResultBlob(sess_ctx, "saved-blob");
    REQUIRE(read_blob.has_value());
    CHECK(*read_blob == "persisted-value");

    // Replaying existing client_operation_id after resume is idempotent.
    auto replay_op = rt.SubmitOperation(sess_ctx, "op-dup", "ck-1", R"({"x":1})");
    REQUIRE(replay_op.has_value());
    CHECK(replay_op->operation_id == "op-1");

    // New session picks up updated config layers.
    auto new_sess = rt.OpenSession(open_ctx, "sess-new", {}, 99);
    REQUIRE(new_sess.has_value());
    CHECK(new_sess->config.model == "new-global-model");
    CHECK(new_sess->config.system_prompt == "new-tenant-prompt");
    CHECK(new_sess->config.max_turn_tokens == 9999);
    CHECK(new_sess->config.allow_full_tool_results == false);

    REQUIRE(rt.CloseSession(sess_ctx).has_value());
    REQUIRE(rt.CloseSession(MakeCtx(admin, "t1", "p1", "w1", "sess-new")).has_value());
}

TEST_CASE("tenant.v1.Pluggable JournalStore and BlobStore SPI swap, sealing, and corruption detection") {
    TempDir temp("spi");
    auto policy = auth::RevocablePolicy::Create();
    const auto admin = MakeUser("spi-tenant", "admin");
    REQUIRE(policy->BindProject({"spi-tenant", "proj", "ws", 1}).has_value());
    REQUIRE(policy->SetTenantAdministrator(admin, true).has_value());

    auto journal_state = std::make_shared<FaultingJournalStore::SharedState>();
    auto blob_state = std::make_shared<CorruptingBlobStore::SharedState>();

    TenantRuntimeOptions opts;
    opts.managed_root = PathUtf8(temp.path / "managed");
    opts.policy = policy;
    opts.journal_store_factory = [journal_state](
        const std::string& tenant_dir_id,
        const auth::ResourceScope& scope,
        const std::string&) -> lubancore::Result<std::unique_ptr<storage::JournalStore>> {
        CHECK(tenant_dir_id.starts_with("tenant-"));
        CHECK(scope.tenant_id == "spi-tenant");
        return std::make_unique<FaultingJournalStore>(journal_state);
    };
    opts.blob_store_factory = [blob_state](
        const std::string& tenant_dir_id,
        const auth::ResourceScope& scope,
        const std::string&) -> lubancore::Result<std::unique_ptr<storage::BlobStore>> {
        CHECK(tenant_dir_id.starts_with("tenant-"));
        CHECK(scope.tenant_id == "spi-tenant");
        return std::make_unique<CorruptingBlobStore>(blob_state);
    };

    auto rt_res = TenantScopedRuntime::Create(opts);
    REQUIRE(rt_res.has_value());
    auto& rt = *rt_res->get();

    const auto open_ctx = MakeCtx(admin, "spi-tenant", "proj", "ws", "");
    const auto sess_ctx = MakeCtx(admin, "spi-tenant", "proj", "ws", "sess-spi");
    REQUIRE(rt.OpenSession(open_ctx, "sess-spi", {}, 500).has_value());

    // Idempotent replay does not append duplicate journal entries.
    const int before_submit = journal_state->append_attempts;
    auto op1 = rt.SubmitOperation(sess_ctx, "op-1", "client-1", R"({"v":1})");
    REQUIRE(op1.has_value());
    auto op1_dup = rt.SubmitOperation(sess_ctx, "op-2", "client-1", R"({"v":1})");
    REQUIRE(op1_dup.has_value());
    CHECK(op1_dup->operation_id == "op-1");
    CHECK(journal_state->append_attempts == before_submit + 1);

    auto op1_conflict = rt.SubmitOperation(sess_ctx, "op-3", "client-1", R"({"v":2})");
    CHECK_FALSE(op1_conflict.has_value());
    CHECK(op1_conflict.error().code == "tenant.operation.idempotency_conflict");

    // Blob corruption detected on read.
    REQUIRE(rt.PutResultBlob(sess_ctx, "blob-1", "integrity-checked-bytes").has_value());
    blob_state->corrupt_on_read = true;
    auto corrupt = rt.ReadResultBlob(sess_ctx, "blob-1");
    CHECK_FALSE(corrupt.has_value());
    CHECK(corrupt.error().code == "storage.blob.checksum_mismatch");

    // Indeterminate write seals further writes on the session.
    journal_state->return_indeterminate_next = true;
    auto ind = rt.SubmitOperation(sess_ctx, "op-ind", "client-ind", R"({"v":9})");
    CHECK_FALSE(ind.has_value());
    CHECK(ind.error().code == "tenant.journal.indeterminate");

    auto after_seal = rt.SubmitOperation(sess_ctx, "op-after", "client-after", R"({"v":10})");
    CHECK_FALSE(after_seal.has_value());
    CHECK(after_seal.error().code == "tenant.journal.indeterminate_sealed");

    // CloseChecked error is preserved across repeated CloseSession calls.
    journal_state->fail_close = true;
    auto close1 = rt.CloseSession(sess_ctx);
    CHECK_FALSE(close1.has_value());
    CHECK(close1.error().code == "test.journal.close_failed");
    auto close2 = rt.CloseSession(sess_ctx);
    CHECK_FALSE(close2.has_value());
    CHECK(close2.error().code == "test.journal.close_failed");
    CHECK(journal_state->close_calls == 1);
    CHECK(blob_state->close_calls == 1);

    // Thrown exception from custom JournalStore::Append is classified as Indeterminate and seals writes.
    const auto sess2_ctx = MakeCtx(admin, "spi-tenant", "proj", "ws", "sess-throw");
    journal_state->records.clear();
    journal_state->head_seq = 0;
    journal_state->fail_close = false;
    REQUIRE(rt.OpenSession(open_ctx, "sess-throw", {}, 501).has_value());
    journal_state->throw_next = true;
    auto thrown = rt.SubmitOperation(sess2_ctx, "op-throw", "ck-throw", "{}");
    CHECK_FALSE(thrown.has_value());
    CHECK(thrown.error().code == "tenant.journal.indeterminate");
    CHECK_FALSE(rt.CommitOperation(sess2_ctx, "op-throw", "nope").has_value());
    REQUIRE(rt.CloseSession(sess2_ctx).has_value());
}

TEST_CASE("tenant.v1.Path traversal IDs are safely hashed inside managed_root") {
    TempDir temp("traversal");
    const fs::path managed_root = temp.path / "managed";
    auto policy = auth::RevocablePolicy::Create();

    const std::string evil_tenant = "../escape-tenant";
    const std::string evil_project = "proj/../../escape-proj";
    const std::string evil_workspace = "ws\\..\\escape-ws";
    const std::string evil_session = "../escape-session";
    const auto actor = MakeUser(evil_tenant, "user-1");

    REQUIRE(policy->BindProject({evil_tenant, evil_project, evil_workspace, 1}).has_value());
    REQUIRE(policy->SetTenantAdministrator(actor, true).has_value());

    TenantRuntimeOptions opts;
    opts.managed_root = PathUtf8(managed_root);
    opts.policy = policy;
    auto rt_res = TenantScopedRuntime::Create(opts);
    REQUIRE(rt_res.has_value());
    auto& rt = *rt_res->get();

    const auto open_ctx = MakeCtx(actor, evil_tenant, evil_project, evil_workspace, "");
    const auto sess_ctx = MakeCtx(actor, evil_tenant, evil_project, evil_workspace, evil_session);
    REQUIRE(rt.OpenSession(open_ctx, evil_session, {}, 777).has_value());
    REQUIRE(rt.PutResultBlob(sess_ctx, "../../blob", "safe-payload").has_value());
    auto got = rt.ReadResultBlob(sess_ctx, "../../blob");
    REQUIRE(got.has_value());
    CHECK(*got == "safe-payload");
    REQUIRE(rt.CloseSession(sess_ctx).has_value());
    REQUIRE(rt.ResumeSession(sess_ctx).has_value());
    REQUIRE(rt.CloseSession(sess_ctx).has_value());

    // Everything created under temp.path must reside strictly inside managed_root.
    const fs::path io_managed_root = IoPath(managed_root);
    for (const auto& entry : fs::recursive_directory_iterator(
             IoPath(temp.path))) {
        if (entry.path() == io_managed_root) {
            continue;
        }
        CHECK(IsPathStrictlyInside(io_managed_root, entry.path()));
    }
    CHECK_FALSE(fs::exists(temp.path / "escape-tenant"));
    CHECK_FALSE(fs::exists(temp.path / "escape-session"));
}
