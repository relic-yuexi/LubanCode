#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "api/backend.hpp"
#include "app/assistant_workspaces.hpp"
#include "app/cli_options.hpp"
#include "app/node_turn_executor.hpp"
#include "app_server/connection.hpp"
#include "app_server/interaction.hpp"
#include "app_server/protocol.hpp"
#include "app_server/server.hpp"
#include "platform/paths.hpp"
#include "platform/process.hpp"
#include "runtime/interaction_broker.hpp"
#include "tools/agent_tool.hpp"
#include "tools/registry.hpp"
#include "tools/tool.hpp"
#include "workspace/identity.hpp"
#include "workspace/manifest.hpp"

namespace fs = std::filesystem;

namespace {

class TempDirGuard {
public:
    explicit TempDirGuard(const std::string& prefix) {
        static std::atomic<std::uint64_t> counter{1};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = fs::temp_directory_path() /
                (prefix + "-" + std::to_string(platform_pid()) + "-" +
                 std::to_string(stamp) + "-" + std::to_string(counter.fetch_add(1)));
        std::error_code ec;
        fs::create_directories(path_, ec);
    }

    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }

    const fs::path& path() const { return path_; }

private:
    static unsigned long platform_pid() { return lubancode::platform::CurrentProcessId(); }
    fs::path path_;
};

class ConfirmRequiredDummyTool final : public lubancode::tools::Tool {
public:
    std::string name() const override { return "confirm_dummy"; }
    std::string description() const override { return "Dummy tool requiring approval"; }
    nlohmann::json input_schema() const override {
        return nlohmann::json{{"type", "object"}, {"properties", nlohmann::json::object()}};
    }
    bool needs_confirm() const override { return true; }
    lubancode::tools::ApprovalClass approval_class() const override {
        return lubancode::tools::ApprovalClass::External;
    }
    lubancode::tools::Tool::Result execute(const nlohmann::json&) override {
        return lubancode::tools::Tool::Result::Text("dummy-executed");
    }
};

class ToolCallingFakeBackend final : public lubancode::api::Backend {
public:
    std::expected<void, lubancode::api::Error> send_stream(
        const lubancode::api::Request&,
        const std::function<void(const lubancode::api::StreamEvent&)>& on_event,
        const std::atomic<bool>*) override {
        const int call_no = calls_.fetch_add(1);
        on_event(lubancode::api::MessageStart{"msg-" + std::to_string(call_no), "fake"});
        if (call_no == 0) {
            on_event(lubancode::api::ToolUseStart{0, "tu-1", "confirm_dummy"});
            on_event(lubancode::api::ToolUseInputDelta{0, R"({"action":"check"})"});
            on_event(lubancode::api::ContentBlockDone{0, "tu-1"});
            on_event(lubancode::api::MessageDone{"tool_use", {}, true});
        } else {
            on_event(lubancode::api::TextDelta{"done"});
            on_event(lubancode::api::ContentBlockDone{0});
            on_event(lubancode::api::MessageDone{"end_turn", {}, true});
        }
        return {};
    }

private:
    std::atomic<int> calls_{0};
};

}  // namespace

TEST_CASE("AssistantWorkspaceFace: add, list, git inspect, remove, and validation") {
    TempDirGuard tmp("lubancode-ws-face");
    const fs::path state_root = tmp.path() / "state";
    const fs::path workspaces_root = state_root / "workspaces";
    const fs::path profile_dir = state_root / "assistant" / "default";
    const fs::path git_dir = tmp.path() / "repo_git";
    const fs::path plain_dir = tmp.path() / "repo_plain";
    fs::create_directories(git_dir);
    fs::create_directories(plain_dir);

    const auto init_res = lubancode::platform::RunProcess(
        {"git", "-C", lubancode::platform::PathToUtf8(git_dir), "init"}, 5000);
    REQUIRE_FALSE(init_res.spawn_failed);
    REQUIRE(init_res.exit_code == 0);

    std::mutex events_mutex;
    std::vector<std::pair<std::string, nlohmann::json>> events;

    lubancode::app::AssistantWorkspaceFace::Options opts;
    opts.workspaces_root = workspaces_root;
    opts.state_root = state_root;
    opts.profile_dir = profile_dir;
    opts.event_sink = [&](const std::string& method, const nlohmann::json& params) {
        std::lock_guard<std::mutex> lock(events_mutex);
        events.emplace_back(method, params);
    };
    lubancode::app::AssistantWorkspaceFace face(std::move(opts));

    int err_code = 0;
    std::string err_msg;

    SUBCASE("reject invalid, relative, and missing paths") {
        (void)face.HandleWorkspaceAdd(nlohmann::json{{"path", "relative/dir"}}, err_code, err_msg);
        CHECK(err_code == lubancode::app_server::kErrInvalidParams);

        (void)face.HandleWorkspaceAdd(
            nlohmann::json{{"path", lubancode::platform::PathToUtf8(tmp.path() / "does-not-exist")}},
            err_code, err_msg);
        CHECK(err_code == lubancode::app_server::kErrInvalidParams);

        (void)face.HandleWorkspaceRemove(nlohmann::json::object(), err_code, err_msg);
        CHECK(err_code == lubancode::app_server::kErrInvalidParams);
    }

    const nlohmann::json add_git = face.HandleWorkspaceAdd(
        nlohmann::json{{"path", lubancode::platform::PathToUtf8(git_dir)}, {"displayName", "GitRepo"}},
        err_code, err_msg);
    REQUIRE(err_code == 0);
    const std::string git_key = add_git["workspace"]["workspaceKey"].get<std::string>();
    CHECK(add_git["workspace"]["pinned"].get<bool>());
    CHECK(add_git["workspace"]["gitOk"].get<bool>());
    CHECK_FALSE(add_git["workspace"]["branch"].get<std::string>().empty());

    const nlohmann::json add_plain = face.HandleWorkspaceAdd(
        nlohmann::json{{"path", lubancode::platform::PathToUtf8(plain_dir)}}, err_code, err_msg);
    REQUIRE(err_code == 0);
    const std::string plain_key = add_plain["workspace"]["workspaceKey"].get<std::string>();
    CHECK(add_plain["workspace"]["pinned"].get<bool>());
    CHECK_FALSE(add_plain["workspace"]["gitOk"].get<bool>());

    const nlohmann::json listed = face.HandleWorkspaceList(nlohmann::json::object(), err_code, err_msg);
    REQUIRE(err_code == 0);
    REQUIRE(listed["workspaces"].is_array());
    bool found_git = false;
    bool found_plain = false;
    for (const auto& entry : listed["workspaces"]) {
        if (entry["workspaceKey"] == git_key) {
            found_git = true;
            CHECK(entry["pinned"].get<bool>());
            CHECK(entry["gitOk"].get<bool>());
            CHECK_FALSE(entry["branch"].get<std::string>().empty());
        } else if (entry["workspaceKey"] == plain_key) {
            found_plain = true;
            CHECK(entry["pinned"].get<bool>());
            CHECK_FALSE(entry["gitOk"].get<bool>());
        }
    }
    CHECK(found_git);
    CHECK(found_plain);

    // Create an untracked file in git_dir and verify workspace/inspect sees it.
    const fs::path untracked = git_dir / "hello.txt";
    {
        std::ofstream out(untracked);
        out << "untracked content";
    }
    const nlohmann::json inspected = face.HandleWorkspaceInspect(
        nlohmann::json{{"workspaceKey", git_key}}, err_code, err_msg);
    REQUIRE(err_code == 0);
    CHECK(inspected["gitOk"].get<bool>());
    CHECK(inspected["dirtyCount"].get<int>() >= 1);
    bool saw_hello = false;
    for (const auto& f : inspected["files"]) {
        if (f["path"].get<std::string>().find("hello.txt") != std::string::npos) {
            saw_hello = true;
            CHECK(f["status"].get<std::string>() == "??");
            CHECK_FALSE(f["staged"].get<bool>());
            CHECK(f["unstaged"].get<bool>());
        }
    }
    CHECK(saw_hello);

    // Remove unpins and hides from workspace/list without deleting files.
    const nlohmann::json removed = face.HandleWorkspaceRemove(
        nlohmann::json{{"workspaceKey", git_key}}, err_code, err_msg);
    REQUIRE(err_code == 0);
    CHECK(removed["ok"].get<bool>());
    CHECK(removed["removed"].get<bool>());
    CHECK(fs::exists(untracked));

    const nlohmann::json listed_after =
        face.HandleWorkspaceList(nlohmann::json::object(), err_code, err_msg);
    REQUIRE(err_code == 0);
    bool git_visible_after_remove = false;
    for (const auto& entry : listed_after["workspaces"]) {
        if (entry["workspaceKey"] == git_key) {
            git_visible_after_remove = true;
        }
    }
    CHECK_FALSE(git_visible_after_remove);
    REQUIRE(listed_after["hiddenWorkspaceKeys"].is_array());
    bool git_in_hidden_keys = false;
    for (const auto& k : listed_after["hiddenWorkspaceKeys"]) {
        if (k == git_key) git_in_hidden_keys = true;
    }
    CHECK(git_in_hidden_keys);
    bool git_in_hidden_paths = false;
    for (const auto& p : listed_after["hiddenWorkspacePaths"]) {
        if (p.get<std::string>().find("repo_git") != std::string::npos) {
            git_in_hidden_paths = true;
        }
    }
    CHECK(git_in_hidden_paths);

    // Re-adding a removed workspace unhides it cleanly.
    const nlohmann::json readded = face.HandleWorkspaceAdd(
        nlohmann::json{{"path", lubancode::platform::PathToUtf8(git_dir)}, {"displayName", "GitRepo"}},
        err_code, err_msg);
    REQUIRE(err_code == 0);
    CHECK(readded["workspace"]["workspaceKey"] == git_key);
    const nlohmann::json listed_readded =
        face.HandleWorkspaceList(nlohmann::json::object(), err_code, err_msg);
    REQUIRE(err_code == 0);
    bool git_visible_again = false;
    for (const auto& entry : listed_readded["workspaces"]) {
        if (entry["workspaceKey"] == git_key) git_visible_again = true;
    }
    CHECK(git_visible_again);
    bool git_still_hidden = false;
    for (const auto& k : listed_readded["hiddenWorkspaceKeys"]) {
        if (k == git_key) git_still_hidden = true;
    }
    CHECK_FALSE(git_still_hidden);

    // Removing an unpinned discovered room also hides it from workspace/list.
    const fs::path unpinned_dir = tmp.path() / "repo_unpinned";
    fs::create_directories(unpinned_dir);
    auto unpinned_id = lubancode::workspace::MakeFallbackIdentity(unpinned_dir);
    REQUIRE(lubancode::workspace::OpenOrRegisterWorkspace(workspaces_root, unpinned_id, 1000)
                .has_value());
    const nlohmann::json listed_with_unpinned =
        face.HandleWorkspaceList(nlohmann::json::object(), err_code, err_msg);
    REQUIRE(err_code == 0);
    bool found_unpinned_before = false;
    for (const auto& entry : listed_with_unpinned["workspaces"]) {
        if (entry["workspaceKey"] == unpinned_id.workspace_key) {
            found_unpinned_before = true;
            CHECK_FALSE(entry["pinned"].get<bool>());
        }
    }
    CHECK(found_unpinned_before);

    const nlohmann::json removed_unpinned = face.HandleWorkspaceRemove(
        nlohmann::json{{"workspaceKey", unpinned_id.workspace_key}}, err_code, err_msg);
    REQUIRE(err_code == 0);
    CHECK(removed_unpinned["removed"].get<bool>());
    const nlohmann::json listed_without_unpinned =
        face.HandleWorkspaceList(nlohmann::json::object(), err_code, err_msg);
    REQUIRE(err_code == 0);
    bool found_unpinned_after = false;
    for (const auto& entry : listed_without_unpinned["workspaces"]) {
        if (entry["workspaceKey"] == unpinned_id.workspace_key) {
            found_unpinned_after = true;
        }
    }
    CHECK_FALSE(found_unpinned_after);

    // Rename changes only displayName; rootPath and disk directory stay untouched.
    const nlohmann::json renamed = face.HandleWorkspaceRename(
        nlohmann::json{{"workspaceKey", plain_key}, {"displayName", "  我的演示项目  "}},
        err_code, err_msg);
    REQUIRE(err_code == 0);
    CHECK(renamed["workspace"]["displayName"] == "我的演示项目");
    CHECK(fs::exists(plain_dir));
    CHECK(renamed["workspace"]["rootPath"].get<std::string>().find("repo_plain") !=
          std::string::npos);

    const nlohmann::json listed_renamed =
        face.HandleWorkspaceList(nlohmann::json::object(), err_code, err_msg);
    REQUIRE(err_code == 0);
    bool found_renamed = false;
    for (const auto& entry : listed_renamed["workspaces"]) {
        if (entry["workspaceKey"] == plain_key) {
            found_renamed = true;
            CHECK(entry["displayName"] == "我的演示项目");
        }
    }
    CHECK(found_renamed);

    // Empty displayName resets to folder basename.
    const nlohmann::json reset = face.HandleWorkspaceRename(
        nlohmann::json{{"workspaceKey", plain_key}, {"displayName", "   "}},
        err_code, err_msg);
    REQUIRE(err_code == 0);
    CHECK(reset["workspace"]["displayName"] == "repo_plain");

    // Validation rejects overly long names or unknown keys.
    CHECK(face.HandleWorkspaceRename(
                  nlohmann::json{{"workspaceKey", plain_key},
                                 {"displayName", std::string(121, 'a')}},
                  err_code, err_msg)
              .is_null());
    CHECK(err_code != 0);
    CHECK(face.HandleWorkspaceRename(
                  nlohmann::json{{"workspaceKey", "no-such-workspace-key"},
                                 {"displayName", "Valid"}},
                  err_code, err_msg)
              .is_null());
    CHECK(err_code != 0);

    {
        std::lock_guard<std::mutex> lock(events_mutex);
        CHECK(events.size() >= 5);
        bool saw_rename_event = false;
        for (const auto& [name, payload] : events) {
            if (name == "workspace/updated" &&
                payload.contains("action") && payload["action"] == "rename" &&
                payload.contains("workspace") && payload["workspace"].is_object()) {
                saw_rename_event = true;
            }
        }
        CHECK(saw_rename_event);
    }
}

TEST_CASE("BuildSessionCwdToolRegistry: concurrent registries isolate relative paths") {
    TempDirGuard tmp("lubancode-cwd-tools");
    const fs::path dir_a = tmp.path() / "dirA";
    const fs::path dir_b = tmp.path() / "dirB";
    fs::create_directories(dir_a);
    fs::create_directories(dir_b);

    auto reg_a = lubancode::app::BuildSessionCwdToolRegistry(lubancode::platform::PathToUtf8(dir_a));
    auto reg_b = lubancode::app::BuildSessionCwdToolRegistry(lubancode::platform::PathToUtf8(dir_b));
    REQUIRE(reg_a != nullptr);
    REQUIRE(reg_b != nullptr);

    std::string read_a;
    std::string read_b;
    bool ok_a = false;
    bool ok_b = false;

    std::thread t_a([&] {
        auto* writer = reg_a->Find("write_file");
        auto* reader = reg_a->Find("read_file");
        if (writer == nullptr || reader == nullptr) return;
        const auto wr = writer->execute(nlohmann::json{{"path", "note.txt"}, {"content", "from-A"}});
        const auto rr = reader->execute(nlohmann::json{{"path", "note.txt"}});
        ok_a = !wr.is_error && !rr.is_error;
        read_a = rr.content;
    });
    std::thread t_b([&] {
        auto* writer = reg_b->Find("write_file");
        auto* reader = reg_b->Find("read_file");
        if (writer == nullptr || reader == nullptr) return;
        const auto wr = writer->execute(nlohmann::json{{"path", "note.txt"}, {"content", "from-B"}});
        const auto rr = reader->execute(nlohmann::json{{"path", "note.txt"}});
        ok_b = !wr.is_error && !rr.is_error;
        read_b = rr.content;
    });
    t_a.join();
    t_b.join();

    CHECK(ok_a);
    CHECK(ok_b);
    CHECK(read_a.find("from-A") != std::string::npos);
    CHECK(read_a.find("from-B") == std::string::npos);
    CHECK(read_b.find("from-B") != std::string::npos);
    CHECK(read_b.find("from-A") == std::string::npos);
    CHECK(fs::exists(dir_a / "note.txt"));
    CHECK(fs::exists(dir_b / "note.txt"));
}

TEST_CASE("InteractionLedger and Server: pending snapshots, active threads, and permission/resolved") {
    SUBCASE("InteractionLedger::ListPendingSnapshots stores exact emitted params") {
        lubancode::app_server::InteractionLedger ledger("thread-1");
        nlohmann::json emitted_approval;
        lubancode::runtime::ApprovalRequest req;
        req.tool_use_id = "tu-1";
        req.tool_name = "run_command";
        req.input = nlohmann::json{{"command", "echo hi"}};
        req.reason = "needs approval";
        auto future_a = ledger.AskApproval(req, "turn-1", [&](std::string_view, const nlohmann::json& params) {
            emitted_approval = params;
        });

        nlohmann::json emitted_question;
        lubancode::runtime::QuestionRequest qreq;
        qreq.header = "Pick";
        qreq.question = "Which option?";
        qreq.options.push_back({"A", "First"});
        auto future_q = ledger.AskQuestion(qreq, "turn-1", [&](std::string_view, const nlohmann::json& params) {
            emitted_question = params;
        });

        const auto snapshots = ledger.ListPendingSnapshots();
        REQUIRE(snapshots.size() == 2);
        bool saw_approval = false;
        bool saw_question = false;
        for (const auto& snap : snapshots) {
            if (snap == emitted_approval) saw_approval = true;
            if (snap == emitted_question) saw_question = true;
        }
        CHECK(saw_approval);
        CHECK(saw_question);
        ledger.CancelPending();
    }

    SUBCASE("Server::GetActiveThreadsSnapshot, RespondToInteraction, and permission/resolved") {
        TempDirGuard tmp("lubancode-srv-multiplex");
        lubancode::app_server::ServerOptions opts;
        opts.workspaces_dir = lubancode::platform::PathToUtf8(tmp.path() / "workspaces");
        opts.cwd = lubancode::platform::PathToUtf8(tmp.path());
        opts.approval_timeout_ms = 5000;
        opts.work_lifetime = lubancode::app_server::ServerOptions::WorkLifetime::Detached;

        auto server = std::make_unique<lubancode::app_server::Server>(
            std::move(opts),
            [] { return std::make_unique<ToolCallingFakeBackend>(); },
            [] {
                auto reg = std::make_unique<lubancode::tools::ToolRegistry>();
                reg->Register(std::make_unique<ConfirmRequiredDummyTool>());
                return reg;
            });

        std::mutex events_mutex;
        std::vector<std::pair<std::string, nlohmann::json>> events;
        auto conn = std::make_unique<lubancode::app_server::StdioConnection>(
            server->dispatcher_handle(),
            [](const std::string&) {},
            [] { return std::string(); });
        conn->SetEventQueuedObserverForTest(
            [&](std::string_view method, const nlohmann::json& params) {
                std::lock_guard<std::mutex> lock(events_mutex);
                events.emplace_back(std::string(method), params);
            });
        server->AttachForTest(std::move(conn));

        std::string err_code;
        const nlohmann::json started = server->HandleThreadStart(
            nlohmann::json{{"cwd", lubancode::platform::PathToUtf8(tmp.path())}}, err_code);
        REQUIRE(err_code.empty());
        const std::string thread_id = started["threadId"].get<std::string>();

        const nlohmann::json accepted =
            server->AcceptTurnStart(thread_id, "run dummy", {}, err_code);
        REQUIRE(err_code.empty());
        const std::string turn_id = accepted["turnId"].get<std::string>();

        std::string request_id;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < deadline && request_id.empty()) {
            const nlohmann::json active = server->GetActiveThreadsSnapshot();
            for (const auto& thread : active["threads"]) {
                if (thread["threadId"] == thread_id && !thread["pendingApprovals"].empty()) {
                    const auto& snap = thread["pendingApprovals"][0];
                    CHECK(snap["threadId"] == thread_id);
                    CHECK(snap["turnId"] == turn_id);
                    CHECK(snap["tool"] == "confirm_dummy");
                    request_id = snap["requestId"].get<std::string>();
                    break;
                }
            }
            if (request_id.empty()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
        REQUIRE_FALSE(request_id.empty());

        const auto res = server->RespondToInteraction(
            nlohmann::json{{"requestId", request_id}, {"decision", "accept"}});
        CHECK(res.ok);
        CHECK(res.thread_id == thread_id);
        CHECK(res.request_id == request_id);
        CHECK(res.kind_name == "approval");
        CHECK(res.approval.decision == lubancode::runtime::InteractionDecision::Accept);

        const auto stale = server->RespondToInteraction(
            nlohmann::json{{"requestId", request_id}, {"decision", "accept"}});
        CHECK_FALSE(stale.ok);
        CHECK(stale.error_code == lubancode::runtime::kStaleRequestId);

        server->Shutdown();

        bool saw_resolved = false;
        {
            std::lock_guard<std::mutex> lock(events_mutex);
            for (const auto& [method, params] : events) {
                if (method == "permission/resolved" &&
                    params.value("requestId", std::string()) == request_id) {
                    saw_resolved = true;
                    CHECK(params["threadId"] == thread_id);
                    CHECK(params["kind"] == "approval");
                    CHECK(params["decision"] == "accept");
                }
            }
        }
        CHECK(saw_resolved);
    }
}

TEST_CASE("ParseCliArgs: assistant --studio flag") {
    {
        const auto parsed = lubancode::app::ParseCliArgs({"lubancode", "assistant", "--studio"});
        REQUIRE(parsed.action == lubancode::app::CliAction::RunAssistant);
        CHECK(parsed.assistant.studio);
    }
    {
        const auto parsed = lubancode::app::ParseCliArgs(
            {"lubancode", "assistant", "--no-open", "--studio", "--port", "9090"});
        REQUIRE(parsed.action == lubancode::app::CliAction::RunAssistant);
        CHECK(parsed.assistant.studio);
        CHECK(parsed.assistant.no_open);
        CHECK(parsed.assistant.port == 9090);
    }
    {
        const auto parsed = lubancode::app::ParseCliArgs({"lubancode", "assistant"});
        REQUIRE(parsed.action == lubancode::app::CliAction::RunAssistant);
        CHECK_FALSE(parsed.assistant.studio);
    }
    {
        const auto parsed = lubancode::app::ParseCliArgs({"lubancode", "assistant", "--bogus"});
        CHECK(parsed.action == lubancode::app::CliAction::BadAssistant);
    }
}

TEST_CASE("AssistantWorkspaceFace: workspace/files and workspace/file/read with containment & binary checks") {
    TempDirGuard tmp("lubancode-ws-files");
    const fs::path state_root = tmp.path() / "state";
    const fs::path workspaces_root = state_root / "workspaces";
    const fs::path profile_dir = state_root / "assistant" / "default";
    const fs::path repo_dir = tmp.path() / "project";
    fs::create_directories(repo_dir / "src");
    fs::create_directories(tmp.path() / "outside");

    {
        std::ofstream out(repo_dir / "src" / "hello.cpp", std::ios::binary);
        out << "int answer() { return 42; }\n";
    }
    {
        std::ofstream out(repo_dir / "README.md", std::ios::binary);
        out << "# Demo Project\n";
    }
    {
        std::ofstream out(repo_dir / "blob.bin", std::ios::binary);
        const char bytes[] = {'A', 'B', '\0', 'C'};
        out.write(bytes, sizeof(bytes));
    }
    {
        std::ofstream out(tmp.path() / "outside" / "secret.txt", std::ios::binary);
        out << "top-secret";
    }

    lubancode::app::AssistantWorkspaceFace::Options opts;
    opts.workspaces_root = workspaces_root;
    opts.state_root = state_root;
    opts.profile_dir = profile_dir;
    lubancode::app::AssistantWorkspaceFace face(std::move(opts));

    int err_code = 0;
    std::string err_msg;
    const nlohmann::json added = face.HandleWorkspaceAdd(
        nlohmann::json{{"path", lubancode::platform::PathToUtf8(repo_dir)}}, err_code, err_msg);
    REQUIRE(err_code == 0);
    const std::string ws_key = added["workspace"]["workspaceKey"].get<std::string>();

    // Fuzzy file search
    const nlohmann::json found = face.HandleWorkspaceFiles(
        nlohmann::json{{"workspaceKey", ws_key}, {"query", "hello"}, {"limit", 10}},
        err_code, err_msg);
    REQUIRE(err_code == 0);
    REQUIRE(found["files"].is_array());
    REQUIRE_FALSE(found["files"].empty());
    CHECK(found["files"][0]["path"] == "src/hello.cpp");

    // Read UTF-8 file inside workspace
    const nlohmann::json read_ok = face.HandleWorkspaceFileRead(
        nlohmann::json{{"workspaceKey", ws_key}, {"filePath", "src/hello.cpp"}},
        err_code, err_msg);
    REQUIRE(err_code == 0);
    CHECK(read_ok["path"] == "src/hello.cpp");
    CHECK(read_ok["content"].get<std::string>().find("return 42") != std::string::npos);
    CHECK_FALSE(read_ok["truncated"].get<bool>());

    // Reject path traversal outside workspace root
    err_code = 0;
    err_msg.clear();
    (void)face.HandleWorkspaceFileRead(
        nlohmann::json{{"workspaceKey", ws_key}, {"filePath", "../outside/secret.txt"}},
        err_code, err_msg);
    CHECK(err_code == lubancode::app_server::kErrInvalidParams);

    // Reject binary file with NUL bytes
    err_code = 0;
    err_msg.clear();
    (void)face.HandleWorkspaceFileRead(
        nlohmann::json{{"workspaceKey", ws_key}, {"filePath", "blob.bin"}},
        err_code, err_msg);
    CHECK(err_code == lubancode::app_server::kErrInvalidParams);
}

TEST_CASE("Server: YOLO approvalMode, model/reasoningEffort overrides, and turn/context metrics") {
    TempDirGuard tmp("lubancode-srv-yolo-policy");

    struct PolicyInspectBackend final : public lubancode::api::Backend {
        std::string* seen_model = nullptr;
        std::string* seen_effort = nullptr;
        std::atomic<int> calls{0};

        std::expected<void, lubancode::api::Error> send_stream(
            const lubancode::api::Request& req,
            const std::function<void(const lubancode::api::StreamEvent&)>& on_event,
            const std::atomic<bool>*) override {
            const int step = calls.fetch_add(1);
            if (step == 0) {
                if (seen_model != nullptr) *seen_model = req.model;
                if (seen_effort != nullptr) *seen_effort = req.reasoning_effort;
                on_event(lubancode::api::MessageStart{"m-0", req.model});
                on_event(lubancode::api::ToolUseStart{0, "tu-yolo", "confirm_dummy"});
                on_event(lubancode::api::ToolUseInputDelta{0, "{}"});
                on_event(lubancode::api::ContentBlockDone{0, "tu-yolo"});
                on_event(lubancode::api::MessageDone{
                    "tool_use", lubancode::api::Usage{120, 30, 0, 0, 0}, true});
            } else {
                on_event(lubancode::api::MessageStart{"m-1", req.model});
                on_event(lubancode::api::TextDelta{"auto-approved!"});
                on_event(lubancode::api::ContentBlockDone{0});
                on_event(lubancode::api::MessageDone{
                    "end_turn", lubancode::api::Usage{150, 20, 0, 0, 0}, true});
            }
            return {};
        }
    };

    std::string captured_model;
    std::string captured_effort;

    lubancode::app_server::ServerOptions opts;
    opts.workspaces_dir = lubancode::platform::PathToUtf8(tmp.path() / "workspaces");
    opts.cwd = lubancode::platform::PathToUtf8(tmp.path());
    opts.approval_timeout_ms = 2000;

    auto server = std::make_unique<lubancode::app_server::Server>(
        std::move(opts),
        [&] {
            auto b = std::make_unique<PolicyInspectBackend>();
            b->seen_model = &captured_model;
            b->seen_effort = &captured_effort;
            return b;
        },
        [] {
            auto reg = std::make_unique<lubancode::tools::ToolRegistry>();
            reg->Register(std::make_unique<ConfirmRequiredDummyTool>());
            return reg;
        });

    std::mutex events_mutex;
    std::vector<std::pair<std::string, nlohmann::json>> events;
    auto conn = std::make_unique<lubancode::app_server::StdioConnection>(
        server->dispatcher_handle(),
        [](const std::string&) {},
        [] { return std::string(); });
    conn->SetEventQueuedObserverForTest(
        [&](std::string_view method, const nlohmann::json& params) {
            std::lock_guard<std::mutex> lock(events_mutex);
            events.emplace_back(std::string(method), params);
        });
    server->AttachForTest(std::move(conn));

    std::string err_code;
    const nlohmann::json started = server->HandleThreadStart(
        nlohmann::json{{"cwd", lubancode::platform::PathToUtf8(tmp.path())}}, err_code);
    REQUIRE(err_code.empty());
    const std::string thread_id = started["threadId"].get<std::string>();

    // Initialize dispatcher handshake so protocol methods (thread/policy/set & thread/read) work end-to-end
    lubancode::app_server::DispatchContext dctx;
    (void)server->dispatcher().HandleRequest(
        lubancode::app_server::IncomingRequest{1, "initialize", nlohmann::json::object()}, dctx);
    server->dispatcher().HandleNotification(
        lubancode::app_server::IncomingNotification{"initialized", nlohmann::json::object()}, dctx);

    const auto policy_out = server->dispatcher().HandleRequest(
        lubancode::app_server::IncomingRequest{
            2,
            "thread/policy/set",
            nlohmann::json{{"threadId", thread_id},
                           {"model", "claude-sonnet-4-5"},
                           {"reasoningEffort", "high"},
                           {"approvalMode", "yolo"}}},
        dctx);
    REQUIRE(policy_out.outbound.size() == 1);
    const nlohmann::json policy_resp = nlohmann::json::parse(policy_out.outbound[0]);
    CHECK(policy_resp["result"]["approvalMode"] == "yolo");

    const nlohmann::json completed =
        server->HandleTurnStart(thread_id, "run under yolo", {}, err_code);
    REQUIRE(err_code.empty());
    CHECK(completed["status"] == "success");
    CHECK(captured_model == "claude-sonnet-4-5");
    CHECK(captured_effort == "high");

    bool saw_permission_request = false;
    bool saw_context_fields = false;
    {
        std::lock_guard<std::mutex> lock(events_mutex);
        for (const auto& [method, params] : events) {
            if (method == "permission/request") {
                saw_permission_request = true;
            }
            if (method == "turn/context" && params.contains("context")) {
                const auto& ctx = params["context"];
                if (ctx.contains("usedTokens") && ctx.contains("limitTokens") &&
                    ctx.contains("ratio")) {
                    saw_context_fields = true;
                }
            }
        }
    }
    CHECK_FALSE(saw_permission_request);
    CHECK(saw_context_fields);

    const auto read_out = server->dispatcher().HandleRequest(
        lubancode::app_server::IncomingRequest{
            3, "thread/read", nlohmann::json{{"threadId", thread_id}, {"lastSeq", 0}}},
        dctx);
    REQUIRE(read_out.outbound.size() == 1);
    const nlohmann::json read_resp = nlohmann::json::parse(read_out.outbound[0]);
    REQUIRE(read_resp.contains("result"));
    CHECK(read_resp["result"].contains("contextSummary"));
    CHECK(read_resp["result"]["contextSummary"].contains("windowTokens"));

    server->HandleThreadStop(thread_id, err_code);
}

TEST_CASE("Server: AgentTool subagent execution emits subordinate child events and step/tool counts") {
    TempDirGuard tmp("lubancode-srv-subagent");

    class ReadOnlyEchoTool final : public lubancode::tools::Tool {
    public:
        std::string name() const override { return "echo_probe"; }
        std::string description() const override { return "Read-only probe tool"; }
        nlohmann::json input_schema() const override {
            return nlohmann::json{{"type", "object"}, {"properties", nlohmann::json::object()}};
        }
        bool needs_confirm() const override { return false; }
        lubancode::tools::Tool::Result execute(const nlohmann::json&) override {
            return lubancode::tools::Tool::Result::Text("probe-ok");
        }
    };

    class SubagentScriptBackend final : public lubancode::api::Backend {
    public:
        explicit SubagentScriptBackend(std::shared_ptr<std::atomic<int>> shared_step)
            : step_(std::move(shared_step)) {}

        std::expected<void, lubancode::api::Error> send_stream(
            const lubancode::api::Request&,
            const std::function<void(const lubancode::api::StreamEvent&)>& on_event,
            const std::atomic<bool>*) override {
            const int s = step_->fetch_add(1);
            on_event(lubancode::api::MessageStart{"m-" + std::to_string(s), "fake-sub"});
            if (s == 0) {
                // Parent calls "agent" tool
                on_event(lubancode::api::ToolUseStart{0, "call-sub-1", "agent"});
                on_event(lubancode::api::ToolUseInputDelta{
                    0, R"({"title":"Inspect codebase","prompt":"Run echo_probe"})"});
                on_event(lubancode::api::ContentBlockDone{0, "call-sub-1"});
                on_event(lubancode::api::MessageDone{"tool_use", {}, true});
            } else if (s == 1) {
                // Subordinate subagent calls "echo_probe"
                on_event(lubancode::api::ToolUseStart{0, "sub-child-1", "echo_probe"});
                on_event(lubancode::api::ToolUseInputDelta{0, "{}"});
                on_event(lubancode::api::ContentBlockDone{0, "sub-child-1"});
                on_event(lubancode::api::MessageDone{"tool_use", {}, true});
            } else if (s == 2) {
                // Subordinate subagent finishes with report
                on_event(lubancode::api::TextDelta{"Subagent report ready."});
                on_event(lubancode::api::ContentBlockDone{0});
                on_event(lubancode::api::MessageDone{"end_turn", {}, true});
            } else {
                // Parent finishes turn
                on_event(lubancode::api::TextDelta{"All done."});
                on_event(lubancode::api::ContentBlockDone{0});
                on_event(lubancode::api::MessageDone{"end_turn", {}, true});
            }
            return {};
        }

    private:
        std::shared_ptr<std::atomic<int>> step_;
    };

    auto shared_step = std::make_shared<std::atomic<int>>(0);
    auto shared_sub_backend = std::make_shared<SubagentScriptBackend>(shared_step);
    auto child_reg = std::make_shared<lubancode::tools::ToolRegistry>();
    child_reg->Register(std::make_unique<ReadOnlyEchoTool>());
    const std::string cwd_utf8 = lubancode::platform::PathToUtf8(tmp.path());

    lubancode::app_server::ServerOptions opts;
    opts.workspaces_dir = lubancode::platform::PathToUtf8(tmp.path() / "workspaces");
    opts.cwd = cwd_utf8;

    auto server = std::make_unique<lubancode::app_server::Server>(
        std::move(opts),
        [shared_step] { return std::make_unique<SubagentScriptBackend>(shared_step); },
        [shared_sub_backend, child_reg, cwd_utf8] {
            auto reg = std::make_unique<lubancode::tools::ToolRegistry>();
            reg->Register(std::make_unique<ReadOnlyEchoTool>());
            reg->Register(std::make_unique<lubancode::tools::AgentTool>(
                *shared_sub_backend, *child_reg, cwd_utf8));
            return reg;
        });

    std::mutex events_mutex;
    std::vector<std::pair<std::string, nlohmann::json>> events;
    auto conn = std::make_unique<lubancode::app_server::StdioConnection>(
        server->dispatcher_handle(),
        [](const std::string&) {},
        [] { return std::string(); });
    conn->SetEventQueuedObserverForTest(
        [&](std::string_view method, const nlohmann::json& params) {
            std::lock_guard<std::mutex> lock(events_mutex);
            events.emplace_back(std::string(method), params);
        });
    server->AttachForTest(std::move(conn));

    std::string err_code;
    const nlohmann::json started = server->HandleThreadStart(
        nlohmann::json{{"cwd", lubancode::platform::PathToUtf8(tmp.path())}}, err_code);
    REQUIRE(err_code.empty());
    const std::string thread_id = started["threadId"].get<std::string>();

    const nlohmann::json completed =
        server->HandleTurnStart(thread_id, "delegate to subagent", {}, err_code);
    REQUIRE(err_code.empty());
    CHECK(completed["status"] == "success");

    std::string parent_agent_item_id;
    bool saw_subordinate_child_start = false;
    bool saw_parent_subagent_counts = false;
    {
        std::lock_guard<std::mutex> lock(events_mutex);
        for (const auto& [method, params] : events) {
            if (method == "item/started" && params.contains("item")) {
                const auto& item = params["item"];
                if (item.value("tool", std::string()) == "agent" &&
                    !item.value("subordinate", false)) {
                    parent_agent_item_id = item.value("id", std::string());
                }
                if (item.value("tool", std::string()) == "echo_probe" &&
                    item.value("subordinate", false)) {
                    saw_subordinate_child_start = true;
                    CHECK(item.value("parentItemId", std::string()) == parent_agent_item_id);
                }
            }
            if (method == "item/completed" && params.contains("item")) {
                const auto& item = params["item"];
                if (!parent_agent_item_id.empty() &&
                    item.value("id", std::string()) == parent_agent_item_id) {
                    saw_parent_subagent_counts =
                        item.value("subagentSteps", 0) >= 1 &&
                        item.value("subagentTools", 0) == 1;
                }
            }
        }
    }
    CHECK_FALSE(parent_agent_item_id.empty());
    CHECK(saw_subordinate_child_start);
    CHECK(saw_parent_subagent_counts);

    server->HandleThreadStop(thread_id, err_code);
}

