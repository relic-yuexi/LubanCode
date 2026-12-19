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
#include "tools/registry.hpp"
#include "tools/tool.hpp"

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

    // Remove unpins without deleting files.
    const nlohmann::json removed = face.HandleWorkspaceRemove(
        nlohmann::json{{"workspaceKey", git_key}}, err_code, err_msg);
    REQUIRE(err_code == 0);
    CHECK(removed["ok"].get<bool>());
    CHECK(fs::exists(untracked));

    const nlohmann::json listed_after =
        face.HandleWorkspaceList(nlohmann::json::object(), err_code, err_msg);
    REQUIRE(err_code == 0);
    for (const auto& entry : listed_after["workspaces"]) {
        if (entry["workspaceKey"] == git_key) {
            CHECK_FALSE(entry["pinned"].get<bool>());
        }
    }
    {
        std::lock_guard<std::mutex> lock(events_mutex);
        CHECK(events.size() >= 3);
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
