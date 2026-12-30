// /btw 旁路无痕顺带一问的异步/同步执行器(Persistent/Btw/Fork 设计单 §四)。
//
// 核心契约:
//   - 借用主会话最新闭合前缀(wire_base),100% 复用服务端 Prefix Cache;
//   - 走 RouteDetached 独占裸 Backend,不与正在跑的主轮争抢 HTTP 连接或流回调;
//   - 轨迹经 NewLeasedBypassRecorder(RequestPurpose::SideQuestion)落 V3
//     btw-turn-* 旁路回合,不调 AdmitMessages,不进主会话 contextChain;
//   - 持独立取消旗(RequestCancel),取消旁路问答绝不误触主轮 TurnRuntime::cancel;
//   - 控制面全持锁,允许空闲主循环、TurnInputListener(主轮忙碌期)与 AppServer 调用。
#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "agent/model_router.hpp"
#include "api/backend.hpp"
#include "api/types.hpp"
#include "cli/theme.hpp"

namespace lubancode::runtime {
class TrajectorySessionLedger;
}

namespace lubancode::app {

class BtwRunner {
public:
    struct Outcome;

    struct Inputs {
        std::unique_ptr<lubancode::api::Backend> backend;
        lubancode::api::Request wire_request;  // 已过 BuildBtwRequestFromBase 的完整请求
        std::string question;
        std::string model;
        std::string provider;
        std::string trajectory_wire;
        lubancode::runtime::TrajectorySessionLedger* trajectory = nullptr;
        int timeout_secs = 90;
        std::optional<int> max_tokens = 2048;
        std::uint64_t session_generation = 0;
        // 可选完工即时通知(在 worker 尾调用,不得抛异常;可用于唤醒 IdleWake、
        // 忙碌期安全刷屏或推送 AppServer turn/btw/completed 事件)。
        std::function<void(const Outcome&)> on_finished;
    };

    struct Outcome {
        std::string btw_id;
        std::string question;
        std::string answer;
        std::string model;
        bool ok = false;
        bool cancelled = false;
        std::string error_code;
        std::string error_message;
        lubancode::api::Usage usage;
        bool usage_reported = false;
        bool cache_hit = false;
        std::int64_t duration_ms = 0;
        std::uint64_t session_generation = 0;
    };

    BtwRunner() = default;
    ~BtwRunner();
    BtwRunner(const BtwRunner&) = delete;
    BtwRunner& operator=(const BtwRunner&) = delete;

    // 启动一次旁路问答;成功返回分配的 btw_id("btw-1"...);
    // 已有在途任务未完成时返回 unexpected("btw.busy")。
    std::expected<std::string, std::string> Start(Inputs&& inputs);

    // 取消当前在途的 /btw 请求(仅置取消旗,不阻塞等待网络收尾)。
    // 返回被取消的 btw_id;无在途任务返回 nullopt。
    std::optional<std::string> RequestCancel();

    bool Busy() const;
    bool Ready() const;
    std::optional<Outcome> TakeFinished();

private:
    struct Shared {
        std::string btw_id;
        std::atomic<bool> cancel{false};
        std::atomic<bool> done{false};
        std::mutex result_mutex;
        std::optional<Outcome> outcome;
        bool consumed = false;
    };

    void ReapCompletedWorkerLocked();

    mutable std::mutex control_mutex_;
    std::uint64_t next_id_ = 0;
    std::shared_ptr<Shared> shared_;
    std::thread worker_;
};

// 终端隔离框渲染:把 /btw 问答画成与主对话明显区分的旁注块,明确标注未写入主历史。
std::string FormatBtwOutcomeBox(const BtwRunner::Outcome& outcome,
                                const lubancode::cli::Theme& theme);

}  // namespace lubancode::app
