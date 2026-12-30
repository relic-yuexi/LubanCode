// AppServer 协议层 Persistent 模式、turn/btw(|cancel) 与 thread/fork 单测。

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "api/backend.hpp"
#include "api/types.hpp"
#include "app_server/connection.hpp"
#include "app_server/dispatcher.hpp"
#include "app_server/protocol.hpp"
#include "app_server/schema.hpp"
#include "app_server/server.hpp"
#include "tools/registry.hpp"
#include "tools/todo_tool.hpp"
#include "trajectory/v3/reader.hpp"
#include "trajectory/v3/session_switch.hpp"

using namespace lubancode;
using namespace lubancode::app_server;

namespace {

struct EnvGuard {
    explicit EnvGuard(const char* name, const char* value) : name_(name) {
#ifdef _WIN32
        _putenv((std::string(name_) + "=" + value).c_str());
#else
        setenv(name_, value, 1);
#endif
    }
    ~EnvGuard() {
#ifdef _WIN32
        _putenv((std::string(name_) + "=").c_str());
#else
        unsetenv(name_);
#endif
    }
    const char* name_;
};

std::filesystem::path FreshServerRoot(const char* tag) {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lubancode-appserver-pbf-" + std::string(tag));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir / "cwd", ec);
    std::filesystem::create_directories(dir / "workspaces", ec);
    return dir;
}

class ScriptedAppBackend final : public api::Backend {
public:
    struct State {
        std::mutex mutex;
        int main_calls = 0;
        int btw_calls = 0;
        std::vector<api::Request> seen_requests;
    };

    explicit ScriptedAppBackend(std::shared_ptr<State> state) : state_(std::move(state)) {}

    std::expected<void, api::Error> send_stream(
        const api::Request& req,
        const std::function<void(const api::StreamEvent&)>& on_event,
        const std::atomic<bool>*) override {
        // 识别是不是 /btw 旁路请求(末条用户文本含 Side Question 标记)。
        bool is_btw = false;
        if (!req.messages.empty() && !req.messages.back().content.empty()) {
            if (const auto* tb = std::get_if<api::TextBlock>(&req.messages.back().content.back())) {
                if (tb->text.find("Side Question") != std::string::npos) {
                    is_btw = true;
                }
            }
        }

        int seq = 0;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->seen_requests.push_back(req);
            seq = is_btw ? ++state_->btw_calls : ++state_->main_calls;
        }

        if (is_btw) {
            on_event(api::MessageStart{"btw-msg-" + std::to_string(seq), "test-model"});
            on_event(api::TextDelta{"AppServer 旁路答复 #" + std::to_string(seq)});
            on_event(api::ContentBlockDone{0});
            api::MessageDone done;
            done.stop_reason = "end_turn";
            done.usage.input_tokens = 120;
            done.usage.cache_read_tokens = 100;
            done.usage.output_tokens = 15;
            on_event(done);
            return {};
        }

        on_event(api::MessageStart{"main-msg-" + std::to_string(seq), "test-model"});
        if (seq == 1) {
            // Persistent 测试第 1 步:建一条 in_progress 的 todo。
            on_event(api::ToolUseStart{0, "call-todo-1", "todo_write"});
            on_event(api::ToolUseInputDelta{
                0, R"({"items":[{"content":"写完接口实现","status":"in_progress"}]})"});
            on_event(api::ContentBlockDone{0});
            api::MessageDone done;
            done.stop_reason = "tool_use";
            done.usage.input_tokens = 100;
            done.usage.output_tokens = 20;
            on_event(done);
            return {};
        }
        if (seq == 2) {
            // 故意早停:PersistentStopGate 应在同一轮内拦截并催续!
            on_event(api::TextDelta{"先汇报一下阶段进展。"});
            on_event(api::ContentBlockDone{0});
            api::MessageDone done;
            done.stop_reason = "end_turn";
            done.usage.input_tokens = 130;
            done.usage.output_tokens = 12;
            on_event(done);
            return {};
        }
        if (seq == 3) {
            // 被 PersistentStopGate 催续后把 todo 标 completed。
            on_event(api::ToolUseStart{0, "call-todo-2", "todo_write"});
            on_event(api::ToolUseInputDelta{
                0, R"({"items":[{"content":"写完接口实现","status":"completed"}]})"});
            on_event(api::ContentBlockDone{0});
            api::MessageDone done;
            done.stop_reason = "tool_use";
            done.usage.input_tokens = 160;
            done.usage.output_tokens = 20;
            on_event(done);
            return {};
        }
        on_event(api::TextDelta{"已完成当前轮回复 #" + std::to_string(seq)});
        on_event(api::ContentBlockDone{0});
        api::MessageDone done;
        done.stop_reason = "end_turn";
        done.usage.input_tokens = 180;
        done.usage.output_tokens = 16;
        on_event(done);
        return {};
    }

private:
    std::shared_ptr<State> state_;
};

struct AppServerPbfHarness {
    std::filesystem::path root;
    std::shared_ptr<ScriptedAppBackend::State> backend_state =
        std::make_shared<ScriptedAppBackend::State>();
    std::mutex out_mutex;
    std::vector<nlohmann::json> outbound_frames;
    std::unique_ptr<Server> server;
    int next_id = 0;

    explicit AppServerPbfHarness(const char* tag) : root(FreshServerRoot(tag)) {
        ServerOptions options;
        options.cwd = (root / "cwd").generic_string();
        options.workspaces_dir = (root / "workspaces").generic_string();
        options.session_model = "test-model";
        options.session_provider = "anthropic";
        options.session_wire = "anthropic";
        options.auto_confirm = true;
        options.features_goal = true;

        auto state = backend_state;
        server = std::make_unique<Server>(
            std::move(options),
            [state]() { return std::make_unique<ScriptedAppBackend>(state); },
            []() {
                auto reg = std::make_unique<tools::ToolRegistry>();
                reg->Register(
                    std::make_unique<tools::TodoWriteTool>(std::make_shared<tools::TodoListState>()));
                return reg;
            });

        auto dispatcher = std::make_shared<Dispatcher>();
        auto conn = std::make_unique<StdioConnection>(
            std::move(dispatcher),
            [this](const std::string& line) {
                const auto parsed = nlohmann::json::parse(line, nullptr, false);
                if (!parsed.is_discarded()) {
                    std::lock_guard<std::mutex> lock(out_mutex);
                    outbound_frames.push_back(parsed);
                }
            },
            [] { return std::string(); },
            512);
        server->AttachForTest(std::move(conn));

        (void)Call("initialize", nlohmann::json::object());
        IncomingNotification init_note;
        init_note.method = "initialized";
        DispatchContext ctx;
        ctx.emit_event = [this](std::string_view m, const nlohmann::json& p, bool) {
            RecordEvent(m, p);
        };
        server->dispatcher().HandleNotification(init_note, ctx);
    }

    void RecordEvent(std::string_view method, const nlohmann::json& params) {
        std::lock_guard<std::mutex> lock(out_mutex);
        outbound_frames.push_back(nlohmann::json{{"method", std::string(method)}, {"params", params}});
    }

    nlohmann::json Call(const std::string& method, const nlohmann::json& params) {
        IncomingRequest req;
        req.id = ++next_id;
        req.method = method;
        req.params = params;
        DispatchContext ctx;
        ctx.emit_event = [this](std::string_view m, const nlohmann::json& p, bool) {
            RecordEvent(m, p);
        };
        const DispatchOutcome out = server->dispatcher().HandleRequest(req, ctx);
        REQUIRE_FALSE(out.outbound.empty());
        return nlohmann::json::parse(out.outbound.back());
    }
};

}  // namespace

TEST_CASE("AppServer Persistent + turn/btw + thread/fork 端到端闭环与 V3 账本验卷") {
    EnvGuard v3_on("LUBANCODE_TRAJECTORY_V3_NEW_SESSIONS", "1");
    AppServerPbfHarness fx("e2e");

    // 1. thread/start 直接启用 collaborationMode="persistent",并经 plan/set_mode 可切换。
    const nlohmann::json started =
        fx.Call(std::string(kMethodThreadStart), {{"collaborationMode", "persistent"}});
    REQUIRE(started.contains("result"));
    const std::string thread_id = started["result"]["threadId"].get<std::string>();
    CHECK(started["result"]["collaborationMode"].get<std::string>() == "persistent");

    const nlohmann::json mode_again =
        fx.Call(std::string(kMethodPlanSetMode), {{"threadId", thread_id}, {"mode", "persistent"}});
    REQUIRE(mode_again.contains("result"));
    CHECK(mode_again["result"]["mode"].get<std::string>() == "persistent");

    // 2. 跑第 1 轮(Persistent 生效):模型第 2 次采样试图早停,被 PersistentStopGate 同轮催续到第 4 次采样完成!
    std::string turn_err;
    const nlohmann::json turn1 =
        fx.server->HandleTurnStart(thread_id, "实现接口并把 todo 清空", {}, turn_err);
    REQUIRE_MESSAGE(turn_err.empty(), turn_err);
    CHECK(turn1["status"].get<std::string>() == "success");
    CHECK(fx.backend_state->main_calls == 4);
    const std::string first_turn_id = turn1["turnId"].get<std::string>();

    // 3. 发起 turn/btw 旁路无痕提问:独立后端返回,且不污染主历史、V3 哈希链与 inputMessageRefs 严丝合缝。
    const nlohmann::json btw_resp = fx.Call(
        std::string(kMethodTurnBtw),
        {{"threadId", thread_id}, {"prompt", "顺便问下刚才建了几个 todo?"}, {"timeoutSecs", 30}});
    REQUIRE(btw_resp.contains("result"));
    const std::string btw_id = btw_resp["result"]["btwId"].get<std::string>();
    CHECK(btw_id == "btw-1");

    // 等待 BtwRunner 后台线程收尾(再发一次 turn/btw 或轮询 btw_calls == 1 + 短暂收口)。
    for (int i = 0; i < 200; ++i) {
        int seen = 0;
        {
            std::lock_guard<std::mutex> lock(fx.backend_state->mutex);
            seen = fx.backend_state->btw_calls;
        }
        if (seen >= 1) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    // turn/btw/cancel 在无在途请求时幂等返回 cancelled=false。
    const nlohmann::json cancel_resp =
        fx.Call(std::string(kMethodTurnBtwCancel), {{"threadId", thread_id}});
    REQUIRE(cancel_resp.contains("result"));
    CHECK_FALSE(cancel_resp["result"]["cancelled"].get<bool>());

    // 验源场的 V3 主账:同时含 Persistent 宿主合成续跑消息 + btw-turn-* 旁路消息,VerifyV3File 必须 100% 通过!
    const std::filesystem::path main_stream = fx.server->ThreadMainPathForTest(thread_id);
    REQUIRE_FALSE(main_stream.empty());
    const auto verified_src = trajectory::v3::VerifyV3File(main_stream);
    CHECK_MESSAGE(verified_src.ok, (verified_src.error_code + " " + verified_src.message));

    // 4. 再跑一轮普通收口(turn-2),然后调用 thread/fork 按 cutTurnId=first_turn_id 分叉出独立活跃新 thread!
    const nlohmann::json turn2 =
        fx.server->HandleTurnStart(thread_id, "第二轮补充说明", {}, turn_err);
    REQUIRE_MESSAGE(turn_err.empty(), turn_err);
    CHECK(turn2["status"].get<std::string>() == "success");

    const nlohmann::json forked = fx.Call(
        std::string(kMethodThreadFork),
        {{"sourceThreadId", thread_id}, {"cutTurnId", first_turn_id}, {"title", "AppServer 分叉实验"}});
    REQUIRE_MESSAGE(forked.contains("result"), forked.dump());
    const std::string forked_id = forked["result"]["threadId"].get<std::string>();
    CHECK_FALSE(forked_id.empty());
    CHECK(forked_id != thread_id);
    CHECK(forked["result"]["sourceThreadId"].get<std::string>() == thread_id);
    CHECK(forked["result"]["cutTurnId"].get<std::string>() == first_turn_id);
    CHECK(forked["result"]["turnsKept"].get<std::size_t>() == 1);
    CHECK(forked["result"]["active"].get<bool>());

    // 分叉出的新 thread 已作为活场挂在 Server 内,可直接跑自己的下一轮!
    const nlohmann::json forked_turn =
        fx.server->HandleTurnStart(forked_id, "在分叉线程上继续探索方案 B", {}, turn_err);
    REQUIRE_MESSAGE(turn_err.empty(), turn_err);
    CHECK(forked_turn["status"].get<std::string>() == "success");

    const std::filesystem::path forked_stream = fx.server->ThreadMainPathForTest(forked_id);
    REQUIRE_FALSE(forked_stream.empty());
    const auto verified_fork = trajectory::v3::VerifyV3File(forked_stream);
    CHECK_MESSAGE(verified_fork.ok, (verified_fork.error_code + " " + verified_fork.message));
}
