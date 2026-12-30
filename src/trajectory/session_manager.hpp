// SessionManager 与 session 生命周期(P0 新轨迹记录单 §3.2/§3.3/§15.3/§7.5)。
//
// 进程级 SessionManager 管 active SessionRuntime 与 `clear` 换账事务:
// 先备新目录,再封旧账,末后原子切 active 指针(§15.3)。八步换账照
// §3.3.1 逐字落死;状态迁移照 §3.3.2 全图,由 SessionManager 独占。
// SessionRuntime 不得原地清零后复用旧 Recorder——clear 后整只换新。
//
// 边界:trajectory 纯库,不 include app/cli/runtime。真正"停活/收口/清
// 内存"归运行时侧,经 ClearParticipant 回调进来(P0-2 接线,合成测试用
// fake);轨迹侧只掌账、只落事实。
#pragma once

#include "trajectory/session_recovery_view.hpp"

#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "trajectory/directory.hpp"
#include "trajectory/cas_store.hpp"
#include "trajectory/named_result_blobs.hpp"
#include "trajectory/managed_session_reservation.hpp"
#include "trajectory/opening.hpp"
#include "trajectory/recorder.hpp"
#include "trajectory/replay.hpp"
#include "trajectory/session_lock.hpp"
#include "trajectory/v3/reader.hpp"   // EffectiveConversationFromV3 的链投影入参
#include "trajectory/v3/writer.hpp"   // ActiveSession 的 v3 主账写者(接线点 1)

namespace lubancode::trajectory {

// ---------------------------------------------------------------------------
// 生命周期状态机(§3.3.2 全图)
// ---------------------------------------------------------------------------

// tombstone 不是 session 内状态,是 workspace 管理态(已删除目录),不进
// 这张枚举表(§3.3.2 明文)。
enum class SessionStatus {
    Preparing,
    Running,
    Closing,
    Closed,
    Incomplete,
    Corrupt,
    Archived,
};

const char* SessionStatusName(SessionStatus status);
std::optional<SessionStatus> SessionStatusFromName(std::string_view name);

// 迁移图逐边:
//   preparing -> running
//   running -> closing | incomplete
//   closing -> closed | incomplete
//   closed <-> archived
//   任意未 corrupt 态 -> corrupt(校验失败,只读隔离)
// 其余一律非法(preparing 不得直闭、closed 不得复活)。
bool CanTransitionSessionStatus(SessionStatus from, SessionStatus to);

// session.json 的 status 原子更新。from 取 manifest 现值,先验图再写;
// recovery_collapse=true 仅供恢复器:session.json 落后于 Journal 可证事实
// 时,允许把被跳过的中间态(closing)折叠掉(如 running->closed),其余
// 非法边照拒(§3.3.2"以 Journal 可证事实为准")。
std::expected<void, std::string> TransitionSessionStatus(const std::filesystem::path& session_dir,
                                                         SessionManifest* manifest,
                                                         SessionStatus to,
                                                         bool recovery_collapse = false);

// ---------------------------------------------------------------------------
// workspace lifecycle 账(§3.2)
// ---------------------------------------------------------------------------

// 只记四类管理操作(§3.2):session 创建、归档、恢复引用、删除。一次
// 管理操作一只目录(lifecycle/<operation_id>/intent.json + result.json),
// 无共享 append writer。clear 换账本体记在两场 session 的 Journal 里,
// 不占这张账;新 session 的创建是 create_session 操作。
enum class LifecycleOperation {
    CreateSession,
    ArchiveSession,
    UnarchiveSession,  // P0-2:archived -> closed 的目录管理逆操作
    ResumeReference,
    DeleteSession,
};
const char* LifecycleOperationName(LifecycleOperation operation);
std::optional<LifecycleOperation> LifecycleOperationFromName(std::string_view name);

struct LifecycleIntent {
    int schema_version = 1;
    std::string operation_id;
    std::string operation;  // create_session | archive_session | resume_reference | delete_session
    std::string workspace_key;
    std::string session_id;  // 目标 session(create 的产物、其余的操作对象)
    std::int64_t requested_at_ms = 0;
    nlohmann::json parameters = nlohmann::json::object();

    nlohmann::json ToJson() const;
    static std::optional<LifecycleIntent> FromJson(const nlohmann::json& json);
};

struct LifecycleResult {
    int schema_version = 1;
    std::string operation_id;
    std::string status;  // completed | failed
    std::int64_t completed_at_ms = 0;
    nlohmann::json outcome = nlohmann::json::object();

    nlohmann::json ToJson() const;
    static std::optional<LifecycleResult> FromJson(const nlohmann::json& json);
};

class WorkspaceLifecycle {
public:
    WorkspaceLifecycle() = default;
    explicit WorkspaceLifecycle(std::filesystem::path workspace_dir)
        : workspace_dir_(std::move(workspace_dir)) {}

    // create-new 占位并写 intent.json:operation_id 不得复用,目录已存在即
    // 失败(稳定码 lifecycle.intent_exists)。
    std::expected<std::filesystem::path, std::string> WriteIntent(
        const LifecycleIntent& intent) const;
    // 原子写 result.json:已存在即失败——历史结果不许改写
    // (lifecycle.result_exists)。
    std::expected<void, std::string> WriteResult(const LifecycleResult& result) const;

    static std::optional<LifecycleIntent> ReadIntent(const std::filesystem::path& operation_dir);
    static std::optional<LifecycleResult> ReadResult(const std::filesystem::path& operation_dir);

    const std::filesystem::path& dir() const { return workspace_dir_; }

private:
    std::filesystem::path workspace_dir_;
};

// 删除 session 的 tombstone(§3.2):id、首/末 hash、行数、删除时间与
// 原因;不留正文,不作重放材料。T15-B(V3-GAP-09)起补"范围"三件:
// first_event_hash/event_count 与 last_event_hash 合起来钉住被删账的
// 实际跨度(schema_version 升 2;旧档缺键读默认,不回写)。
struct SessionTombstone {
    int schema_version = 2;
    std::string session_id;
    std::int64_t deleted_at_ms = 0;
    std::string reason;  // user_delete | aborted_before_start
    std::optional<std::string> last_event_hash;  // 空 preparing 无事件 → nullopt
    std::optional<std::string> first_event_hash;  // T15-B:首行 hash(范围下界)
    std::uint64_t event_count = 0;  // T15-B:实际行数(v2 事件数/v3 两类行合计)
    std::string operation_id;

    nlohmann::json ToJson() const;
    static std::optional<SessionTombstone> FromJson(const nlohmann::json& json);
};

// 写 tombstone(tombstones/<session_id>.json,create-new:一枚 session 只
// 删一次,lifecycle.tombstone_exists)。
std::expected<void, std::string> WriteSessionTombstone(const std::filesystem::path& tombstones_dir,
                                                       const SessionTombstone& tombstone);
std::optional<SessionTombstone> ReadSessionTombstone(const std::filesystem::path& tombstones_dir,
                                                     const std::string& session_id);

// ---------------------------------------------------------------------------
// clear 的运行时回调合同(§3.3.1 第 3/8 步)
// ---------------------------------------------------------------------------

// 轨迹侧 SessionManager 掌账;真正停活、按取消合同收口 child、清内存归
// 运行时侧。回调返回的是"事实申报",SessionManager 落账时仍以 Journal
// 状态机校验兜底。
struct ClearParticipant {
    struct ChildClosure {
        std::string run_id;               // subagent/workflow/node run id
        bool terminal_written = false;    // 已在旧目录落 terminal
        bool unknown = false;             // 副作用不明——不许装成功
    };

    virtual ~ClearParticipant() = default;
    // 活动 main turn 的 turn_id;空串 = 没有。clear/exit 都先收它,否则
    // run terminal 写不进(状态机硬约束)。
    virtual std::string CancelActiveTurn() = 0;
    // 已在跑 child 的收口申报(各自旧目录写 terminal)。
    virtual std::vector<ChildClosure> CancelActiveChildren() = 0;
    // 未送达 queue item 的 item_id 清单(逐枚落 cancelled(reason=clear))。
    virtual std::vector<std::string> CancelQueuedItems() = 0;
    // 活动 /record 选段的 record_id;空串 = 没有(先封 interrupted,不跨
    // session 暗续)。
    virtual std::string ActiveRecordSelectionId() = 0;
    // 第 8 步:清 main history、turn state、临时队列与本 session 缓存。
    virtual void ResetInMemoryState() = 0;
};

// 空实现(纯合成路径/无活动执行时用)。
struct NullClearParticipant : ClearParticipant {
    std::string CancelActiveTurn() override { return {}; }
    std::vector<ChildClosure> CancelActiveChildren() override { return {}; }
    std::vector<std::string> CancelQueuedItems() override { return {}; }
    std::string ActiveRecordSelectionId() override { return {}; }
    void ResetInMemoryState() override {}
};

// ---------------------------------------------------------------------------
// 时间/随机/锁身份注入(单测喂固定钟与假进程身份)
// ---------------------------------------------------------------------------

struct SessionManagerClock : RecorderClock {
    // session_id/operation_id 尾部 6 位(大写字母数字)。
    virtual std::string Random6() const;
    // 锁持有者身份;默认当前真进程。测试注入死 PID 身份以模拟"上一只
    // 进程崩了留下的陈旧锁"。
    virtual SessionLockOwner LockOwner() const;
};

// ---------------------------------------------------------------------------
// 句柄与结果
// ---------------------------------------------------------------------------

// 跨 session 的事件引用(qualified ref / caused_by ref;§6.3 只靠稳定 id
// + event hash,不存可搬绝对路径)。
struct EventRef {
    std::string session_id;
    std::string event_id;
    std::string event_hash;

    nlohmann::json ToJson() const;
    static std::optional<EventRef> FromJson(const nlohmann::json& json);
};

// 一场活动 session 的轨迹侧句柄:目录 + main recorder + manifest + 独占
// 锁。SessionRuntime(P0-2)从这里领 scoped sink;clear 换账整只换新,
// 不原地清零复用旧 Recorder(§15.3)。
//
// 轨迹 v3 接线点 1(session_switch.hpp):v3 场以 v3_main 持写者,main
// (v2 recorder)恒空——两类场互斥,认 active 的代码一律先看 v3_main 有无
// 再碰 main。manifest 在 v3 场只是内存身份(session_id/main_run_id),不落
// session.json(盘上身份在 v3 账首行)。
struct ActiveSession {
    TrajectoryDirectory directory;
    SessionManifest manifest;
    // Immutable original native publication; contains no Writer, lock or Policy.
    // Its lifetime also covers a failed candidate and the post-Close read view.
    std::shared_ptr<const ManagedSessionOwnershipPublication> managed_publication;
    SessionLock lock;
    MemoryCapabilityLease memory_capability;
    NamedResultLease named_result_capability;
    std::shared_ptr<const SessionRecoveryView> recovery_view;
    // Member order also closes native writers before sealing CAS writes and
    // releasing the lock on a failed opening or owner's destruction.
    std::optional<TrajectoryRecorder> main;  // 关柄后仍在,只是拒写
    std::optional<v3::V3Writer> v3_main;     // v3 场的主账写者(与 main 互斥)
    SessionStatus status = SessionStatus::Preparing;

    std::filesystem::path session_dir() const { return directory.session_dir(); }
    const std::string& session_id() const { return manifest.session_id; }
    // 这场是不是 v3 写侧(接线点 1 开关在建场时二选一的结果)。
    bool is_v3() const { return v3_main.has_value(); }
};

struct ClearRequest {
    std::string command_id = "cmd-clear-0001";  // command lifecycle id
    std::string reason = "user_clear";
    // 真人敲 /clear → requested 的 actor=user/origin=external_user(§5.5);
    // 宿主自发清账走 false → host/scheduled_host。
    bool user_initiated = true;
};

struct ClearOutcome {
    // 空 = 成功。稳定码:
    //   clear.busy               同一时刻只许一场 clear(§3.3.1)
    //   clear.no_active_session  没有可换的 active running session
    //   clear.step<N>_failed     第 N 步落盘失败(旧账不撤,恢复器续办)
    std::string error_code;
    std::string message;

    std::string boundary_operation_id;
    std::string old_session_id;
    std::string new_session_id;
    std::string old_main_run_id;
    std::string new_main_run_id;

    // ---- 八步各自的落盘证据(事件 id/引用;失败止于断点前) ----
    // 第 1 步:新目录 session.json(status=preparing)已原子落。
    bool new_session_prepared = false;
    // 第 2 步:旧 main 两枚(qualified requested 在前,clear_requested 在后)。
    std::string requested_event_id;         // control.command.requested(旧 main)
    std::string clear_requested_event_id;   // session.clear_requested(旧 main)
    // 第 3 步:活动收口证据。
    std::string turn_cancelled_event_id;              // 可空
    std::vector<std::string> queue_cancelled_event_ids;
    std::string selection_interrupted_event_id;       // 可空
    // 第 4 步:旧 run terminal + session.ended 封链。
    std::string old_run_terminal_event_id;
    std::string old_run_terminal_kind;  // run.completed | run.failed
    std::string old_session_ended_event_id;
    std::string old_close_quality;      // clean | incomplete
    EventRef old_session_ended_ref;     // 新 run.started 反指的旧终态事件
    // 第 5 步:旧 session.json 已转 closed/incomplete。
    bool old_session_json_finalized = false;
    // 第 6 步:新 main 首两条。
    std::string new_run_started_event_id;
    std::string new_command_completed_event_id;
    // 第 7 步:新 session.json 转 running,active 指针已切。
    bool new_session_running = false;
    bool active_switched = false;
    // 关柄后旧账整本 hash(§8.3)。
    std::string old_journal_sha256;
};

struct CloseRequest {
    std::string reason = "exit";  // exit | eof | shutdown | switch_to_resume
};

struct CloseOutcome {
    // 空 = 成功。close.busy / close.no_active_session / close.step<N>_failed
    std::string error_code;
    std::string message;
    std::string session_id;
    std::string run_terminal_kind;
    std::string close_quality;  // clean | incomplete
    std::string journal_sha256;
};

// ---------------------------------------------------------------------------
// resume-as-new(§10.4 七步)
// ---------------------------------------------------------------------------

// v3 链输入 → ReplayMessage(有效对话;§4.10:只取本账链,compact 内部
// 问答/prompt 从未入链,天然排除)。工具配对键统一 actionId(§4.15)。
// resume 的第 3 步与 /export、/copy 一类 ReplayState 消费方
//(FoldMainReplay 的 v3 分支)共用这一份投影,不各造各账。
std::vector<ReplayMessage> EffectiveConversationFromV3(const v3::V3Ledger& ledger,
                                                       const v3::ModelContext& context);

// resume 沿源链折算的产出(D2,§4.10 第 3-4 条):有效对话(链序:最老
// 祖先 → 直接源)+ 逐位对应的新场抄本草稿。定义在 session_manager.cpp
//(ResumeAsNewV3Locked 第 6.5 步消费;此处的 incomplete 类型只上指针)。
struct V3ResumeFold;

// 交互 /resume 的跨 session command 生命周期素材(§14.1:旧 main 写
// requested 与 session terminal,新 main 在 run.started 之后写 command
// terminal,qualified ref 指回旧 requested,两边同带 boundary_operation_id)。
struct ResumeBoundaryCommand {
    std::string command_id;
    std::string requested_session_id;  // requested 所在的(刚封口的)session
    std::string requested_event_id;
    std::string boundary_operation_id;
};

struct ResumeRequest {
    std::string source_session_id;  // 空 = 本 workspace 最近一场可恢复的
    // 交互 /resume:第 6 步在新 main 补跨 session control.command.completed。
    // --continue 启动路不写(没有旧 requested 可指)。
    bool interactive = false;
    bool user_initiated = true;
    // 直接前驱 session(交互 /resume 封口的那场);--continue 无前驱,
    // previous_session_id 落 source。空串 = 让 manager 自取。
    std::string previous_session_id;
    ResumeBoundaryCommand boundary_command;  // interactive 时必填
    // 源场被外部活进程持锁(例如 CLI 终端仍开着)时,v3 源不原地冲突,改为
    // 走 ResumeAsNewV3Locked 派生带完整上下文链的新场(AppServer/Studio 用)。
    bool fork_if_locked = false;
};

struct ResumeOutcome {
    // 空 = 成功。稳定码:
    //   resume.busy                换账掌管中
    //   resume.source_not_found    指认的 source 不在(或没有可恢复场)
    //   resume.source_locked       source 仍被别的进程持写锁(§10.4 末段)
    //   resume.source_corrupt      hash chain/schema/父子边验不过(非截断)
    //   resume.source_chain_broken v3 源的 resume 来源链验不过(祖先缺失/
    //                               hash 对不上/环/超深,§4.10"精确上下文
    //                               恢复应拒绝")
    //   resume.source_unsupported  折叠 fail-closed(未知关键事件/超前版本)
    //   resume.step<N>_failed      第 N 步落盘失败
    std::string error_code;
    std::string message;

    std::string source_session_id;
    std::string new_session_id;
    std::string new_main_run_id;
    std::string source_main_last_event_hash;
    std::uint64_t source_event_count = 0;
    bool source_truncated_tail = false;  // incomplete 前缀恢复(§3.3.2)
    bool forked_from_locked_source = false;  // 源场活锁未放,已按 fork 新场续接
    // v3 源(session_switch 接线点 2/3,两回路按源目录格式分派):有效
    // 对话来自 ReadV3Ledger + ProjectModelContext 链投影,不是 v2 折叠;
    // runtime 侧据此走 v3 显示投影(RestoredHistoryView)。
    bool source_is_v3 = false;
    std::filesystem::path source_v3_stream;  // v3 源的 <id>.jsonl 路径

    // ---- 七步各自的落盘证据 ----
    // 第 1 步:source 验账过(链+父子边)。
    bool source_verified = false;
    // 第 2 步:checkpoint 高水位;false = 从头折叠。
    bool from_checkpoint = false;
    std::uint64_t checkpoint_seq = 0;
    std::string checkpoint_event_hash;
    // 第 3 步:折叠出的有效对话与控制态 + imported state hash。
    std::string replay_version;  // std::to_string(kReplayProjectionVersion)
    std::string imported_state_hash;
    std::vector<ReplayMessage> effective_conversation;  // 引用,不复制 child 正文
    ReplayControlState control;
    // 旧 session 缺字段时为空，调用侧保留当前启动配置。
    std::optional<ApprovalMode> approval_mode;
    // T11-A/T11-B(Session v3 旧设计清理单):源场已采用标题与源场档位
    // "原始事实"(v3 源折 session.title.applied / approval.mode.applied 的
    // 最后一枚;v2 源折 manifest)。title 供新场继承(inheritedFrom 指源
    // 事件);approval_mode 只作重算输入——恢复有效档 = 按宽严序取源场
    // 档与当前策略较严者,不静默提权。
    std::optional<std::string> source_title;
    std::string source_title_event_id;
    std::uint64_t source_title_seq = 0;
    std::string source_title_line_hash;
    std::optional<ApprovalMode> source_approval_mode;
    // 第 4 步:悬空工具三道账;unknown 副作用不重跑。
    std::vector<ReplayDanglingTool> dangling_tools;
    // 第 5 步:新 session 开张(run.started(start_reason=resume))。
    std::string new_run_started_event_id;
    // 第 6 步:resume.source.attached(+ 交互路跨 session command.completed)。
    // v3 源续接源场(2026-09-19)不写 attached——续接不是挂靠新账,
    // resume_attached_event_id 留空;交互路 command.completed 照落源账。
    std::string resume_attached_event_id;
    std::string command_completed_event_id;
    // 第 6.5 步(v3 链折算导入,D2):沿源链折出的祖先+直接源有效对话
    // 抄进新账并接纳进链的条数;0 = 无史可导(空会话/v2 源)。v3 源续接
    // 源场后本账自足,不抄链,恒 0。
    std::size_t imported_history_count = 0;
    // 第 7 步:session.json running,active 指针已切;新 turn/request/call/
    // seq 全从新命名空间起号(recorder 新开,天然新号)。v3 源续接时
    // new_session_id == source_session_id(同场续写,turn/request/seq 沿
    // 源账命名空间续号,不另起)。
    bool new_session_running = false;
    bool active_switched = false;
};

// ---------------------------------------------------------------------------
// 恢复器(§3.3.1 末段/§3.3.2)
// ---------------------------------------------------------------------------

// 一份 main.jsonl 的可证事实清单(恢复器与硬门共用;单遍扫描,不重放)。
struct MainJournalFacts {
    bool journal_exists = false;
    bool verify_ok = false;
    bool truncated_tail = false;
    std::string verify_error_code;

    bool has_run_started = false;
    std::string start_reason;
    std::optional<std::string> previous_session_id;
    std::string first_event_id;
    std::string first_event_hash;

    bool clear_requested = false;
    std::string clear_requested_next_session_id;
    // 换账操作 id(clear_requested/command.requested 的 correlation_id)。
    std::string boundary_operation_id;

    bool command_requested = false;
    std::string command_requested_event_id;
    std::string command_id;
    bool command_completed = false;

    bool run_terminal = false;
    std::string run_terminal_kind;
    bool session_ended = false;
    std::string close_quality;
    std::optional<std::string> next_session_id;
    std::string session_ended_event_id;
    std::string session_ended_event_hash;

    std::uint64_t event_count = 0;
    std::string last_event_id;
    std::string last_event_hash;

    // 悬空账(turn/queue item/record selection 开了没收口)。
    std::vector<std::string> dangling_turn_ids;
    std::vector<std::string> dangling_queue_item_ids;
    std::vector<std::string> dangling_selection_ids;
};

// 扫一份 stream(main/subagent/workflow 通用:只认状态机骨架事实)。
MainJournalFacts ScanStreamFacts(const std::filesystem::path& stream_path);

// 以 Journal 可证事实推导 session 状态(§3.3.2"session.json 更新失败时,
// 以 Journal 可证事实为准")。
SessionStatus DeriveSessionStatusFromFacts(const MainJournalFacts& facts);

struct SessionRecoveryEntry {
    std::string session_id;
    SessionStatus status = SessionStatus::Preparing;
    bool session_json_corrected = false;   // session.json 与事实不符,已重建
    bool clear_continued = false;          // 续办了换账(封旧账/开新账)
    bool aborted_before_start = false;     // 空 preparing 清账 + tombstone
    bool owned_by_live_process = false;    // 活锁在外进程,只读不动
    std::vector<std::string> notes;        // 证据摘要(事件 id 等)
};

struct WorkspaceRecoveryReport {
    std::vector<SessionRecoveryEntry> sessions;
    // 恢复后本进程接续的 active session(空 = 没有,调用方另开新场)。
    std::string adopted_session_id;
    // T15-B:恢复期顺办的生命周期清理账(挂起的删除四段续办结果),逐笔
    // 一条人话摘要;纯追加字段,旧消费方不受影响。
    std::vector<std::string> notes;
};

// 换账崩溃后续办策略:默认把空 preparing 的新账开张(续办到底);
// AbortEmptyPreparing 把空 preparing 清账(tombstone 记 aborted_before_start),
// 旧账按事实收口,不替用户开新场。
enum class ClearRecoveryPolicy { CompleteSwitch, AbortEmptyPreparing };

// ---------------------------------------------------------------------------
// SessionManager
// ---------------------------------------------------------------------------

struct SessionManagerOptions {
    // P0-2:唯一项目持久化根(=~/.lubancode/workspaces,直接含
    // <workspace_key>/;原 trajectories/workspaces 迁此)。空 = 调用方兜底。
    std::filesystem::path workspaces_root;
    // P0-1:身份由 workspace::ResolveWorkspaceIdentity 唯一裁决后整份递进
    //(workspace_key/display_name/checkout_root 全在 identity 里)。空
    // identity(旧测试/兜底)按 workspace_root 退 cwd_fallback 形状。
    workspace::WorkspaceIdentity identity;
    std::filesystem::path workspace_root;  // 兜底根(identity 空时用)
    std::string launch_cwd;  // UTF-8 文本,进 manifest
    std::string lubancode_version;
    ApprovalMode approval_mode = ApprovalMode::Default;
    // main run 的种类(单发轨迹断档单):默认 main_session;one_shot 一场
    // 递 RunKind::OneShot——manifest、run.started payload 与信封三处同源。
    RunKind main_run_kind = RunKind::MainSession;
    RecorderOptions recorder;
    // v3 场(接线点 1 开关开)的首行基础 system 正文(§1.2)。空串合法:
    // 建场时宿主还不知道最终 system,首行先立"此刻已知"的底,第一次
    // 模型请求带上真 system 时走 §4.3 三步切换。恢复不重拼(§4.3)。
    std::string v3_system_content;
    V3OpeningParticipant v3_opening_participant;
    std::shared_ptr<MemoryCapabilityFactory> memory_capability_factory;
    std::shared_ptr<NamedResultFactory> named_result_factory;
    RecoveryCaptureRequest recovery_capture;
    SessionRecoveryFactory recovery_factory;
    // Internal test-only, one fresh journal: observes actual native IO. Never public SDK input.
    std::shared_ptr<JournalNativeIoProbe> journal_native_io_probe;
    // v3 主账写者的提交故障注入(测试专用;生产恒空 = 零行为):非空稳定
    // 码即该枚提交按 IoFailed 收,写者句柄随后 broken——T08 召回快照的
    // fail-closed 测试用,与 subagent_start_fault 同款纪律。
    std::function<std::optional<std::string>()> v3_main_io_fault;
};

class SessionManager {
public:
    SessionManager(SessionManagerOptions options, SessionManagerClock* clock = nullptr);
    ~SessionManager();  // 析构不封账:正常退出走 Close,崩溃即崩(锁留陈旧)

    SessionManager(const SessionManager&) = delete;
    SessionManager& operator=(const SessionManager&) = delete;

    // 进程启动开一场(§3.1:一次启动一间):
    //   workspace 建/认 → lifecycle create intent → session 目录(preparing)
    //   → 独占锁 → main recorder → run.started(start_reason=process_launch)
    //   → session.json(running) → lifecycle result。
    std::expected<ActiveSession*, std::string> LaunchSession();

    // Internal new-only Managed admission. Takes the real Finish-owned directory,
    // lock and original durable publication together. No active Local session may
    // be converted. Once admitted to this mode, failures/Close never fall back to
    // LocalTrusted launch/resume/clear/recovery/admin. This is storage, not ACL.
    std::expected<ActiveSession*, std::string> LaunchManagedSession(
        ManagedSessionDirectory admitted, ManagedSessionCreationAudit creation);

    // clear 八步换账(§3.3.1 逐字)。串行掌管;重复请求回 clear.busy。
    ClearOutcome Clear(const ClearRequest& request, ClearParticipant* participant);

    // 正常封口(/exit 与 EOF,§14.5):cancel + bounded join 收齐活动流,
    // run terminal、session.ended、session.json closed;收不回的执行记
    // unknown,标 incomplete,不写 clean closed(§3.3.2 closed 硬门)。
    // reason=switch_to_resume 是交互 /resume 封当前场用——封口后由
    // ResumeAsNew 开新场,本柄不再接活。
    CloseOutcome Close(const CloseRequest& request, ClearParticipant* participant);

    // resume(§10.4 七步;2026-09-19 用户拍板改落点):只读 source(验账→
    // checkpoint/从头折叠→悬空分档)后按源格式分派落点——
    //   v3 源:续接源场(ResumeInPlaceV3Locked)——不开新账,writer 从源
    //          账尾 append,列表不新增条目;源账 append-only,旧行不动;
    //   v2 源:维持 fork 迁移——v2 账写不动,开一间新 session
    //          (start_reason=resume,resumed_from=source),新场按写侧开关
    //          落 v3/v2(原路不动)。
    // 已完成的 child 只核 terminal hash,不把正文灌进新 main。active
    // session 存在时先由调用方 Close(switch_to_resume)——本口不管封旧场。
    ResumeOutcome ResumeAsNew(const ResumeRequest& request);

    // 显式会话分叉(Persistent/Btw/Fork 设计单 §五):按当前或指定历史 Turn
    // 锚点(cut_turn_spec = "" | "turn-N" | "-K")从 V3 源场派生独立新场:
    //   - start_reason 固定写 "fork"(ProjectGoalLineage 遇 fork 边自动断链);
    //   - 源场若存在未收口的在飞尾轮(in_flight_turn_id 或未闭合请求),缺省切点
    //     自动回退到上一枚已收口轮末尾;
    //   - switch_active=true:新场建稳并跑完 before_seal 后封旧场并切 active_;
    //   - switch_active=false(--stay / AppServer thread/fork):原 active_ 毫发无损,
    //     新场跑完 before_seal 后写 session.ended(reason=fork_created)封存备续。
    struct ForkRequest {
        std::string source_session_id;    // 空 = 当前 active_ 场
        std::string cut_turn_spec;        // 空 = 最新已收口轮;"turn-N" 或 "-K"
        std::string in_flight_turn_id;    // 源场正在跑的回合号(有则自动排除该未完轮)
        std::string title_override;       // 非空 = source:manual 显式标题;空 = 继承源标题 + " (fork)"
        std::string launch_cwd_override;  // 非空(--worktree) = 新场的 launchCwd
        bool switch_active = true;
    };
    struct ForkOutcome {
        std::string error_code;
        std::string message;
        std::string source_session_id;
        std::string new_session_id;
        std::string new_main_run_id;
        std::string cut_turn_id;          // 切点落定的最后一轮 turn-N(基线切点为空)
        std::uint64_t cut_seq = 0;        // 源账切点 seq
        std::size_t closed_turns_in_source = 0;
        std::size_t turns_kept = 0;
        std::string effective_title;
        std::string effective_cwd;
        std::optional<ApprovalMode> approval_mode;
        std::vector<ReplayMessage> effective_conversation;
        ReplayControlState control;
        std::string resume_attached_event_id;
        std::filesystem::path new_v3_stream;
        bool active_switched = false;
        bool ok() const { return error_code.empty(); }
    };
    using ForkBeforeSealHook = std::function<std::expected<void, std::string>(
        v3::V3Writer& forked_writer, const std::filesystem::path& forked_dir,
        const std::filesystem::path& source_dir, const v3::V3Ledger& cut_source_ledger,
        const std::string& resume_attached_event_id)>;
    ForkOutcome ForkV3(const ForkRequest& request, ForkBeforeSealHook before_seal = {});

    // 恢复源只读预检(Resume 接入 v3 单 R3):单段名/目录/格式探针/
    // one_shot(v2 manifest 与 v3 session.started 两路)/活锁。interactive
    // 入口在 Close 当前场之前先调它——预检不过当场报错返回,当前场不封、
    // 新场不建、模型请求不发。error_code 空 = 可以往下走(七步仍要验全账,
    // 这里只挡"一眼就过不了"的)。
    struct ResumeSourceProbe {
        std::string error_code;
        std::string message;
        bool ok() const { return error_code.empty(); }
    };
    ResumeSourceProbe ProbeResumeSource(const std::string& source_session_id);

    // 本 workspace 最近一场可恢复的 session(closed/archived/incomplete,
    // 按创建时间取新);跳过本进程 active 的那场。空串 = 没有。
    std::string LatestResumableSessionId();

    // 运行中更新 active 场的审批档(单子 §七"切档即写"):manifest 内存份
    // 与 session.json 原子写一起换——clear 换账继承的是内存份,resume 继承
    // 的是盘上份,两本账同拍才算数。没有 active 场(未开张/已封口)回错,
    // 调用方决定要不要声张。不落事件:这是会话元数据修补,不是工具裁定。
    std::expected<void, std::string> UpdateApprovalMode(ApprovalMode mode);

    // 启动恢复器:扫 workspace 全部 session,以 Journal 可证事实为准重建
    // session.json;clear 崩在半路的按 next_session_id 与两边终态续办
    // (不合并两本 JSONL,不复用旧 session_id);可接续的新账收作 active。
    WorkspaceRecoveryReport RecoverWorkspace(ClearRecoveryPolicy policy =
                                                 ClearRecoveryPolicy::CompleteSwitch);

    // ---- workspace 管理操作(§3.2;只动非 active 的 session) ----
    // closed -> archived;lifecycle 记 intent/result。正文与 hash 不变。
    std::expected<void, std::string> ArchiveSession(const std::string& session_id);
    // archived -> closed(解除归档);lifecycle 同记一笔。
    std::expected<void, std::string> UnarchiveSession(const std::string& session_id);
    // 真删目录:durable intent → tombstone → 删目录 → result。活锁或
    // active session 拒绝。
    std::expected<void, std::string> DeleteSession(const std::string& session_id,
                                                   const std::string& reason);
    // 记一次恢复引用(resume 的 source 指认;不另开 session)。
    std::expected<void, std::string> RecordResumeReference(const std::string& source_session_id,
                                                           const std::string& note);

    // P0-1(§4.5):同 workspace 的检出登记/开仓对账(last_opened_at_ms +
    // checkouts upsert,linked worktree 进出房各记一笔)。身份 key 与本
    // manager 不合同拒绝(identity.key_mismatch 隔离语义)。空 = 成功。
    std::expected<void, std::string> RegisterCheckout(const workspace::WorkspaceIdentity& identity);

    // ---- 观测 ----
    ActiveSession* active() { return active_.has_value() ? &*active_ : nullptr; }
    const ActiveSession* active() const { return active_.has_value() ? &*active_ : nullptr; }
    const std::string& workspace_key() const { return workspace_key_; }
    const std::filesystem::path& workspace_dir() const { return workspace_dir_; }
    std::filesystem::path SessionDirOf(const std::string& session_id) const;
    WorkspaceLifecycle lifecycle() const { return WorkspaceLifecycle(workspace_dir_); }

    // session 内未收口的 stream 数(closed 硬门,§3.3.2):main +
    // subagents + workflow/node/goal/loop 各 JSONL 里没有 run terminal 的。
    static std::vector<std::filesystem::path> UnterminatedStreamsInSession(
        const std::filesystem::path& session_dir);

private:
    bool EnsureWorkspace(std::string* error);
    std::string NextMainRunId() const;
    std::string NewStampId() const;  // session_id/operation_id 同形状
    EventScope MainBaseScope(const SessionManifest& manifest) const;
    // LatestResumableSessionId 的持锁内版本(ResumeAsNew 七步内用)。
    std::string LatestResumableSessionIdLocked();

    // ---- 轨迹 v3 接线点 1 的写侧二选一(开关开时走这批) ----
    // LaunchSession 的 v3 分支(调用方已持 mutex_ 且验过 active/boundary)。
    std::expected<ActiveSession*, std::string> LaunchSessionV3Locked();
    // 开一场 v3 新场:建目录 + 独占锁 + V3Writer::Start(首行 system +
    // session.started)。lifecycle 账与 active 指针归调用方。
    std::expected<ActiveSession, std::string> OpenV3SessionLocked(
        const std::string& start_reason, const std::optional<std::string>& previous_session_id,
        const std::string& launch_cwd_override = {});
    // One actual resource/writer assembly, with each caller owning the same real
    // lock through the call. Managed metadata is immutable initial provenance.
    std::expected<ActiveSession, std::string> AssembleV3SessionLocked(
        const TrajectoryDirectory& directory, const SessionManifest& manifest,
        SessionLock& lock_file,
        std::shared_ptr<const ManagedSessionOwnershipPublication> managed_publication = {},
        std::optional<nlohmann::json> managed_metadata = std::nullopt);
    // Close 的 v3 分支(active 已验 running;调用方已持 mutex_):session.ended
    // 封账,无 run terminal/session.json 可写。
    CloseOutcome CloseV3Locked(const CloseRequest& request, ClearParticipant* participant);
    // Clear 八步的 v3 折算(接线点 1 收尾棒;调用方已持 mutex_ 与串行闸):
    // 关当前场(session.ended reason=clear)开新场(首行 system +
    // session.started,start_reason=clear),旧场保留可 resume;v2 的
    // run terminal/session.json/跨场 v2 事件账在 v3 无对应物,折算映射
    // 见实现处逐条注记。
    ClearOutcome ClearV3Locked(const ClearRequest& request, ClearParticipant* participant);
    // ResumeAsNew 第 5-7 步的 v3 分支(开关开时新场也是 v3):首行 system +
    // session.started + resume.source.attached(五键指源末行,§4.10)。
    // 源头五键由调用方从第 1-4 步的验账结果递进(v2/v3 源各取各的事实)。
    // chain_fold 非空(v3 源)时第 6.5 步把链折算的祖先史抄进新账并接纳
    // 进链(§4.10 第 3-5 条,D2);空(v2 源)不动——v2 源无链可遍历。
    // 2026-09-19 起 v3 源不走这路(改 ResumeInPlaceV3Locked 续接源场);
    // 本路只收 v2 源的 fork 迁移与未来显式 fork。
    ResumeOutcome ResumeAsNewV3Locked(const ResumeRequest& request, const std::string& source_id,
                                      const std::string& previous_session_id,
                                      const std::string& source_run_id,
                                      const std::string& source_last_event_id,
                                      std::uint64_t source_seq, ResumeOutcome outcome,
                                      const V3ResumeFold* chain_fold);
    // ResumeAsNew 的 v3 源落点(2026-09-19 用户拍板:"resume 就是 resume"):
    // 源场重开为当前场——不开新账、不写 resume.source.attached、不抄祖先
    // 链(本账自足)。V3Writer::Continue 整卷重验后续卷,seq/hash 链断在
    // 半路拒开;此后的写全是 append,旧行一个字节不动。续接事实落
    // lifecycle 账(resume_reference,start_reason=resume_in_place)——
    // v3 schema 没有 session.resume/继续事件,不发明新 kind。审批档重算
    // 与交互路跨 session command.completed 沿 fork 路同款。
    ResumeOutcome ResumeInPlaceV3Locked(const ResumeRequest& request, const std::string& source_id,
                                        const std::string& source_run_id,
                                        const std::string& source_run_kind,
                                        ResumeOutcome outcome);

    // ---- 恢复器内部(RecoverWorkspace 持锁调用) ----
    // 换账新侧续办:空 preparing 开张(Start)或半开的续写(Continue),
    // 补 command.completed、session.json 转 running,可接续则收作 active。
    void ContinueNewSide(const std::filesystem::path& next_dir, const std::string& next_id,
                         const MainJournalFacts& next_facts, const MainJournalFacts& old_facts,
                         SessionRecoveryEntry* old_entry, WorkspaceRecoveryReport* report);
    // 空 preparing 清账:delete lifecycle op + tombstone(aborted_before_start)。
    SessionRecoveryEntry AbortEmptyPreparing(const std::filesystem::path& session_dir,
                                             const std::string& session_id);
    // 管理操作共用的 lifecycle intent+result 落账。
    std::expected<std::string, std::string> RunLifecycleOp(
        LifecycleOperation operation, const std::string& session_id,
        const nlohmann::json& parameters, const nlohmann::json& outcome);

    // 第 3 步共用的"活动收口"落账(clear 与 close 同一合同)。
    struct ClosureEvidence {
        std::string turn_cancelled_event_id;
        std::vector<std::string> queue_cancelled_event_ids;
        std::string selection_interrupted_event_id;
        bool unknown_present = false;  // child/turn 有 unknown 或没收口
    };
    ClosureEvidence CloseActiveWork(ActiveSession* session, ClearParticipant* participant,
                                    const std::string& cancel_reason,
                                    const std::string& selection_interrupt_reason);

    SessionManagerOptions options_;
    SessionManagerClock default_clock_;
    SessionManagerClock* clock_ = &default_clock_;
    std::string workspace_key_;
    std::filesystem::path workspace_dir_;
    std::optional<ActiveSession> active_;
    bool managed_mode_ = false; // Immutable transition, under the Manager mutex.
    // clear/close 同一把串行闸:换账掌管期间,并发请求回 clear/close.busy
    // (§3.3.1"重复请求要排队或回 clear_in_progress",这里选回忙)。
    std::atomic<bool> boundary_in_progress_{false};
    std::mutex mutex_;
};

// ---------------------------------------------------------------------------
// P0-2:workspace 管理操作的自由函数形态(命令面/session 服务用)
// ---------------------------------------------------------------------------

// SessionManager 的成员版绑着 active session(进程内一场);/sessions、
// app-server thread/list 这类命令面要在没有任何活动会话的进程里搬删
// 任意 workspace 的场次。这三只自由函数与成员版同一条路(状态图校验 +
// lifecycle intent/result + tombstone),只是拿 workspace_dir 直接干活。
// now_ms 由调用方递(单测可钉固定钟)。
struct SessionAdminOutcome {
    std::string error_code;  // 空 = 成功;稳定码同成员版
    std::string message;

    bool ok() const { return error_code.empty(); }
};

SessionAdminOutcome ArchiveSessionDir(const std::filesystem::path& workspace_dir,
                                      const std::string& session_id, std::int64_t now_ms);
SessionAdminOutcome UnarchiveSessionDir(const std::filesystem::path& workspace_dir,
                                        const std::string& session_id, std::int64_t now_ms);
SessionAdminOutcome DeleteSessionDir(const std::filesystem::path& workspace_dir,
                                     const std::string& session_id, const std::string& reason,
                                     std::int64_t now_ms);

// ---------------------------------------------------------------------------
// T15-B / V3-GAP-09(Session v3 旧设计清理单):v3 场的完整生命周期面。
// v3 场无 session.json——执行状态从账首行/终态推导,归档是 lifecycle 账
// 上的目录管理状态,与执行 closed/interrupted 分开记。
// ---------------------------------------------------------------------------

// 一场 session 的目录管理状态(v3 归档真值):lifecycle 流水里该 session
// 最新一笔 completed 的 archive_session/unarchive_session。
struct SessionAdminState {
    bool archived = false;
    std::int64_t changed_at_ms = 0;  // 那笔 result.completed_at_ms
    std::string operation_id;        // 最新那笔(审计反查)
};

// 扫 workspace lifecycle 账折"哪些 session 现在归档中"。只认 operation
// 为 archive_session/unarchive_session 且 result.status==completed 的笔;
// 按 (completed_at_ms, operation_id) 取每场最新一笔(同毫秒并列时
// unarchive_session 字典序在后即赢——先归档再解归档的直觉序)。memory
// 域的 lifecycle 笔(operation=memory_save 等)不掺和。索引重建与
// archive/unarchive 幂等判定共用这一份。
std::map<std::string, SessionAdminState> ScanSessionArchiveState(
    const std::filesystem::path& workspace_dir);

// 目标 session 的 incoming 引用清册(删除准入,T15-B 首版):
//   resume_referrers   别场账把目标当 resume 源(v3 resume.source.attached
//                      的 sourceRef.sessionId;v2 run.started 的
//                      previous_session_id)——删源即坏别场恢复链;
//   subagent_referrers 别场 spawn 的 childSessionRef 指到目标目录(正常
//                      形状子账在父目录内随删;跨目录引用属异常摆放);
//   memory_files       workspace 项目记忆里正文/frontmatter 引用目标
//                      session id 的条目文件(溯源引用,宁拒不漏)。
// 逐场行级宽松解析(不整卷验链——别场坏尾不挡引用提取,坏行跳过)。
struct IncomingSessionRefs {
    std::vector<std::string> resume_referrers;
    std::vector<std::string> subagent_referrers;
    std::vector<std::string> memory_files;
    // Body was not read: ownership is Managed, malformed or unreadable. These
    // are unknown references, never fabricated resume/subagent facts.
    std::vector<std::string> ownership_unreadable_sessions;

    bool empty() const {
        return resume_referrers.empty() && subagent_referrers.empty() && memory_files.empty() &&
               ownership_unreadable_sessions.empty();
    }
};

IncomingSessionRefs ScanIncomingSessionRefs(const std::filesystem::path& workspace_dir,
                                            const std::string& session_id);

// 删除四段(intent → tombstone → remove → result)崩溃后的续办。
// 对 lifecycle 里 operation=delete_session 且无 result.json 的笔:
//   无 tombstone + 目录在   → result(failed, interrupted_before_tombstone):
//                             tombstone 未落即删除未承诺,不代用户续删,
//                             目录原样,可重新请求删除;
//   无 tombstone + 目录不在 → result(failed, directory_missing):异常现场
//                             (手删/外因),留收据说明;
//   tombstone 在 + 目录在   → 续办 remove_all + result(completed):tombstone
//                             已 durable 即删除已承诺,物理收尾幂等续办;
//   tombstone 在 + 目录不在 → 补 result(completed)。
// 幂等:重复跑结果一致。RecoverWorkspace 启动时与 DeleteSessionDir 开头
// 各挂一次。
struct DeleteRecoveryEntry {
    std::string operation_id;
    std::string session_id;
    std::string action;  // completed_resumed_remove | completed_receipt_backlog |
                         // failed_interrupted | failed_missing
    std::string detail;  // 人话摘要(路径/原因)
};
std::vector<DeleteRecoveryEntry> RecoverPendingDeletes(const std::filesystem::path& workspace_dir,
                                                       std::int64_t now_ms);

}  // namespace lubancode::trajectory
