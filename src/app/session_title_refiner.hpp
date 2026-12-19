// 会话标题的异步精炼器(实测问题 7):两层标题的第二层。
//
// Start 由会话在首问主回合铸号后(v3 场,触发时机提前单:发车即起飞,
// BeginTurn 后首模型请求前)或收口后的空闲边界(v2 场兜底)调。v3 场
// 回合内起飞不撞账:旁路桥的 title_refine 请求归首问主回合号
//(前台冻结 active_main_turn_id),v3 无轮账互斥,V3Writer 提交全程持锁,与主
// turn 的写在盘上串行;HTTP 侧走独占裸 backend(ModelRouterService 的
// RouteDetached 造,不与主会话共用 client,不抢流式回调)、只发一次
// cheap 采样——首问截段 600 字节、max_tokens=24、30 秒看门狗
//(kTitleRefineTimeoutSecs,直连/中转取舍见那边注释)、无工具。
// 起飞后谁也不等它,提示符照还。
//
// 完工的叫醒:Ready()(只读、线程安全)在结果备好待收时翻真,装配层把
// 它挂进 IdleWakeCoordinator——空闲 composer 的 100ms 拍一看真,ReadLine
// 以空串让位,主循环的收货点当场记账上屏,不等用户再敲一行。Busy() 与
// Ready() 的分别:Busy 在"完成待取"时也真(槽还占着,单飞防叠发),
// 拿它当唤醒条件会起飞即醒、空转到收货——唤醒只认 Ready。
//
// 结果只经 TakeFinished 出去:主线程记账/落盘/上屏全在主线程——后台线程
// 持 shared 槽、值材料与可撤销旁路代理；每次回调借场次短门。generation 是
// 起飞时的标题代数:人工 /title、/clear、/resume 都会翻代,迟到的结果由
// 调用方对代丢弃(usage 仍照记,账是真的)。
//
// 退出兜底照子代理的老方子(见 AgentTool 析构):RequestCancel 拉原子
// 取消旗,析构先等结果最多七秒,等不到就 detach——闭包自持 shared
// 状态与代理；场次实际退借后晚归不摸旧 writer。detach 不表示 Backend 停止。
// 结果已归后 join 另等线程与闭包析构,这段没有统一时限。
// 前台绑定、线程创建和后台函数体异常均给一次终态；已返回用量保留。
// 任意捕获析构重入及公开 SDK Backend owner 仍须另收证据。
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "agent/model_router.hpp"  // BackgroundCallAccounting
#include "api/backend.hpp"
#include "app/session_title.hpp"  // kTitleRefineTimeoutSecs(Inputs 默认预算)

namespace lubancode::runtime {
class TrajectorySessionLedger;
}

namespace lubancode::app {

class SessionTitleRefiner {
public:
    struct Inputs {
        std::unique_ptr<lubancode::api::Backend> backend;  // 独占裸 client,线程内独享
        std::string model;
        std::string effort;         // 路由档位;空 = 精炼请求禁用思考
        lubancode::api::ReasoningConfig reasoning;  // 按目标端 wire 收口后的推理档案
        std::string first_query;    // 首问原文(线程内截 600 字节)
        std::uint64_t generation = 0;  // 起飞时的标题代数,落地对代
        // 仅供前台 Start 短借。调用方保住账本直到 Start 返回；前台冻结
        // 实际首问轮，绑定 purpose=title_refine 的可撤销代理。worker
        // 不捕获此指针。空表示没接轨迹，绑定失败不能当无账发送许可。
        lubancode::runtime::TrajectorySessionLedger* trajectory = nullptr;
        std::string trajectory_wire;  // 桥 identity 的渠道名(与主 turn 桥同源)
        std::string provider;         // 精炼路由的 provider(桥 identity)
        // 采样看门狗预算(秒)。默认 kTitleRefineTimeoutSecs(30 秒,直连/
        // 中转的取舍见那边注释)。测试注入口:stub 后端配短预算打真超时,
        // 不为一次断言真等 30 秒。
        int timeout_secs = kTitleRefineTimeoutSecs;
    };
    struct Outcome {
        bool refinement_invoked = false;  // Entered RefineSessionTitle; not physical Backend calls.
        bool ok = false;         // 采样成功且清洗后非空
        std::string title;      // ok 时非空
        std::string model;      // 实际用的模型(记账用)
        std::uint64_t generation = 0;
        // 失败死因:RefineSessionTitle 的 std::unexpected 错误串原样带回
        //(超时/网络错/空回各报各的),报明行拿它填 {0}。ok 时为空。
        std::string error;
        lubancode::agent::BackgroundCallAccounting accounting;  // 失败半截也出账
    };

    SessionTitleRefiner() = default;
    ~SessionTitleRefiner();
    SessionTitleRefiner(const SessionTitleRefiner&) = delete;
    SessionTitleRefiner& operator=(const SessionTitleRefiner&) = delete;
    SessionTitleRefiner(SessionTitleRefiner&&) = delete;
    SessionTitleRefiner& operator=(SessionTitleRefiner&&) = delete;

    // 起一枚精炼任务。单飞:上一枚还在跑或结果还没被收走就拒(false),
    // 不叠发。backend 为空或模型为空同样拒。
    // Accepted binding/thread failures produce one ready Outcome and keep single flight.
    bool Start(Inputs&& inputs);

    // 主线程收货:任务完工(成功/失败/取消都算)给 Outcome 并复位,可再
    // Start;没完工给空,绝不等待。
    std::optional<Outcome> TakeFinished();

    // 拉取消旗(人工 /title 抢先、/clear 翻场、退出收尾)。只发信号不 join。
    void RequestCancel();

    // 有任务在跑或结果待收(还没被 TakeFinished 取走)。
    bool Busy() const;

    // 只读完工查询(空闲唤醒的条件):结果备好待收才 true。不 join、不
    // 取走、不清状态,真正的收货仍走 TakeFinished。运行中恒 false;
    // Busy() 在完成待取时也是 true——它管单飞,不管唤醒,别混用。
    bool Ready() const;

private:
    struct Shared {
        std::mutex mutex;
        std::optional<Outcome> outcome;   // 完工后等主线程收走
        std::atomic<bool> done{false};    // outcome 已写完的收讫旗
        std::atomic<bool> cancel{false};  // 取消链:看门狗与 RequestCancel 都拉它
        std::uint64_t generation = 0;
    };

    std::shared_ptr<Shared> shared_;
    std::thread worker_;
};

// Private CLI accounting: unused workers do not invent cheap calls.
bool RecordTitleRefinementCall(agent::ModelUsageLedger& ledger,
                               const SessionTitleRefiner::Outcome& outcome);

}  // namespace lubancode::app
