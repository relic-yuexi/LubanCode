// 会话层排队队列(SteeringQueue)与队列区成行(BuildSteeringQueueRows)。
// 设计说明见 queue_model.hpp 文件头;键位/编辑事务/窗口化的规则全在这里,
// 不认终端、不认线程,单测钉在 tests/unit/agent/test_queue_model.cpp。

#include "cli/queue_model.hpp"

#include <algorithm>
#include <cctype>
#include <utility>

#include "cli/i18n.hpp"
#include "cli/line_editor.hpp"  // DisplayWidthUtf8 等纯函数(标题不走宽度,这里其实只借声明)
#include "platform/paths.hpp"   // GetEnvVar

namespace lubancode::cli {

// -----------------------------------------------------------------------
// 取回键判定
// -----------------------------------------------------------------------

bool ShouldRecallQueuedMessage(bool composer_empty, bool editing, std::size_t queue_size) {
    return composer_empty && !editing && queue_size > 0;
}

bool QueueRecallFallbackEnabled() {
    const auto value = lubancode::platform::GetEnvVar("LUBANCODE_QUEUE_RECALL_FALLBACK");
    if (!value.has_value()) {
        return true;  // 默认开:终端不报 Shift 修饰时至少有 Ctrl+Left 可用
    }
    std::string normalized = *value;
    for (char& c : normalized) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return !(normalized == "none" || normalized == "off" || normalized == "0" || normalized == "false");
}

bool IsQueueRecallKey(platform::KeyInput::Kind kind) {
    using K = platform::KeyInput::Kind;
    if (kind == K::ShiftLeft) {
        return true;
    }
    return kind == K::CtrlLeft && QueueRecallFallbackEnabled();
}

// 屏上提示的取回键写法(规格:按实际能力显示)。Windows 的键事件恒带修饰
// 键状态,Shift+← 稳;POSIX 有终端不报 Shift 修饰,备用键 Ctrl+← 一并写上
// ——备用键被环境变量关掉时只写主键。
std::string QueueRecallHint() {
    const bool with_fallback =
#ifdef _WIN32
        false;  // VK_LEFT+SHIFT_PRESSED 恒可判,不必推备用键
#else
        QueueRecallFallbackEnabled();
#endif
    return tr(with_fallback ? "queue.key_hint_fallback" : "queue.key_hint");
}

// -----------------------------------------------------------------------
// MessageTarget
// -----------------------------------------------------------------------

bool operator==(const MessageTarget& a, const MessageTarget& b) {
    return a.kind == b.kind && (a.kind != MessageTarget::Kind::Subagent || a.task_id == b.task_id);
}

bool operator!=(const MessageTarget& a, const MessageTarget& b) { return !(a == b); }

std::string MessageTarget::short_label() const {
    if (kind == Kind::Subagent) {
        return "#" + std::to_string(task_id);
    }
    return "main";
}

// -----------------------------------------------------------------------
// SteeringQueue
// -----------------------------------------------------------------------

namespace {

// P3:可取走(claim)的判据——状态 Queued 且没带暂停/过期标注。带标注的条目不投
// (用户没点头,不替用户拿主意);Claimed/TargetGone/Failed 自然不在其列。
bool it_is_claimable(const QueuedMessage& item) {
    return item.state == QueueItemState::Queued && item.expiry_note.empty();
}

}  // namespace

bool IsQueuedItemAutoDeliverable(const QueuedMessage& item) {
    if (item.edit_open) {
        return false;
    }
    if (item.state == QueueItemState::Claimed) {
        return true;
    }
    if (!it_is_claimable(item)) {
        return false;
    }
    if (item.target.is_main() && item.delivery_attempts >= SteeringQueue::kMaxAutoSendAttempts) {
        return false;
    }
    return true;
}

QueueId SteeringQueue::Enqueue(MessageTarget target, std::string text) {
    return EnqueueWithIntent(std::move(target), std::move(text), QueueIntent::Steer, QueueDeadline::TurnEnd);
}

QueueId SteeringQueue::EnqueueWithIntent(MessageTarget target, std::string text, QueueIntent intent,
                                         QueueDeadline deadline, std::string target_turn) {
    if (text.empty()) {
        return 0;
    }
    QueuedMessage delivered;
    QueueId id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        id = next_id_++;
        QueuedMessage item;
        item.id = id;
        item.target = target;
        item.text = text;
        item.delivery = immediate_ ? DeliveryMode::Immediate : DeliveryMode::AfterNextToolBoundary;
        item.intent = intent;
        item.deadline = deadline;
        item.target_turn = std::move(target_turn);
        items_.push_back(item);
        delivered = item;  // 锁外再广播,观察器不得回调本队列
    }
    if (observer_ && id != 0) {
        observer_(QueueChangeKind::Enqueued, delivered);
    }
    return id;
}

void SteeringQueue::SetChangeObserver(QueueChangeObserver observer) {
    std::lock_guard<std::mutex> lock(mutex_);
    observer_ = std::move(observer);
}

bool SteeringQueue::RestoreFromArchive(std::vector<QueuedMessage> items) {
    if (items.empty()) {
        return true;  // 存档里没有排队账,空手而归不算失败
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!items_.empty()) {
        return false;  // 本场已有自己的账,不拿旧档盖
    }
    QueueId max_id = 0;
    for (auto& item : items) {
        max_id = std::max(max_id, item.id);
        // 回还过的条目(attempts>0)照旧不自动重发:存档记的是"等用户处置"
        // 的状态,resume 不该偷偷把死循环闸拆了。
        // P3 断线对齐(§五.6):存档里仍是 Claimed 的条目 = 上次取走到落史
        // 之间断了线。committed 的证据(出队+dequeued 事件)没有,不算消费
        // ——归回 Queued 并记一笔,等用户处置;不重发已 committed 的(那些
        // 根本不会出现在存档里,取走销账时已出队)。
        if (item.state == QueueItemState::Claimed) {
            item.state = QueueItemState::Queued;
            item.note = "断线恢复:上次取走未落史,重新排队";
        }
        items_.push_back(std::move(item));
    }
    next_id_ = max_id + 1;  // 后续新条目不与恢复的 id 撞号
    return true;
}

std::vector<QueuedMessage> SteeringQueue::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return items_;
}

bool SteeringQueue::empty() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return items_.empty();
}

std::size_t SteeringQueue::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return items_.size();
}

std::size_t SteeringQueue::editable_size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::size_t>(std::count_if(items_.begin(), items_.end(), [](const QueuedMessage& item) {
        return !item.edit_open && item.state != QueueItemState::Claimed;
    }));
}

std::vector<QueuedMessage> SteeringQueue::TakeDeliverable(MessageTarget target) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<QueuedMessage> out;
    for (auto it = items_.begin(); it != items_.end();) {
        // 问题二:slash 条目在工具边界让路——不进注入批次,留在队列等
        // 轮末会话泵经 ProcessLine 本地执行。跳过不分目标(main 与子代理
        // 一致:本地命令哪边都不该喂模型;子代理目标的新提交已被提交门
        // 拦下,这里兜住旧档恢复进来的漏网)。
        if (IsQueuedSlashText(it->text)) {
            ++it;
            continue;
        }
        // P3 两条(与 ClaimDeliverable 同界):followup 不从工具边界走
        //(它等轮末泵另起新轮);带过期标注的 steer 不投(用户没点头)。
        // 生产注入路已迁 ClaimDeliverable,这里兜旧调用方与测试。
        if (it->intent == QueueIntent::Followup) {
            ++it;
            continue;
        }
        if (it->target == target && it_is_claimable(*it) && !it->edit_open) {
            out.push_back(std::move(*it));
            it = items_.erase(it);
            continue;
        }
        ++it;
    }
    return out;
}

std::optional<QueuedMessage> SteeringQueue::TakeFirstDeliverable(MessageTarget target) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = items_.begin(); it != items_.end(); ++it) {
        if (IsQueuedSlashText(it->text)) {
            continue;  // slash 让路,规矩与 TakeDeliverable 同款
        }
        if (it->intent == QueueIntent::Followup) {
            continue;  // P3:followup 不从工具边界走,规矩与 TakeDeliverable 同款
        }
        if (it->target == target && it_is_claimable(*it) && !it->edit_open) {
            std::optional<QueuedMessage> out = std::move(*it);
            items_.erase(it);
            return out;
        }
    }
    return std::nullopt;
}

void SteeringQueue::ReturnToFront(QueuedMessage item) {
    std::lock_guard<std::mutex> lock(mutex_);
    item.delivery_attempts += 1;
    // 状态归位:自动发送失败不是条目本身的病(TargetGone/Failed 才是),
    // 还回来的还是健康的 Queued,只是带上了"已试过一次"的账(returned
    // 的落账就是 attempts 这一位)。
    item.state = QueueItemState::Queued;
    item.edit_open = false;
    item.delivery = immediate_ ? DeliveryMode::Immediate : DeliveryMode::AfterNextToolBoundary;
    // P3:claim 流下条目还在队里(Claimed 窗口态)——原位翻回,不插副本
    //(插副本是"取走即出队"时代的语义,会造双份);旧 Take* 口取出的
    // 条目不在队里,照旧塞回队首。
    for (auto& existing : items_) {
        if (existing.id == item.id) {
            existing = std::move(item);
            return;
        }
    }
    items_.insert(items_.begin(), std::move(item));
}

std::optional<QueuedMessage> SteeringQueue::TakeFirstAutoSendable(MessageTarget target) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = items_.begin(); it != items_.end(); ++it) {
        if (it->intent == QueueIntent::Steer && it->deadline == QueueDeadline::NextStep &&
            !IsQueuedSlashText(it->text)) {
            continue;
        }
        if (it->target != target || !it_is_claimable(*it) || it->edit_open) {
            continue;
        }
        if (it->delivery_attempts >= kMaxAutoSendAttempts) {
            continue;  // 已试过一次、失败还回来的:不自动重发,留队等人
        }
        std::optional<QueuedMessage> out = std::move(*it);
        items_.erase(it);
        return out;
    }
    return std::nullopt;
}

bool SteeringQueue::HasDeliverable(MessageTarget target) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::any_of(items_.begin(), items_.end(), [&](const QueuedMessage& item) {
        // P3:Claimed(送达中)也算"还没送完"——Esc 立即送的状态旗不许在
        // 途中的条目上提前收掉;暂停/过期或自动重试已到顶的条目不算可自动送达,
        // 避免堵死后台子代理回流与跨会话来信。
        return item.target == target && IsQueuedItemAutoDeliverable(item);
    });
}

bool SteeringQueue::HasAnyDeliverable() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::any_of(items_.begin(), items_.end(), [](const QueuedMessage& item) {
        // Esc"打断并立即送"与空闲编辑提交只看真正排队待送(Queued)的条目;
        // 已被会话泵取走正在执行当前轮的 Claimed 条目本身就是正被打断的那一轮,不算待送后继。
        return item.state == QueueItemState::Queued && IsQueuedItemAutoDeliverable(item);
    });
}

std::vector<QueuedMessage> SteeringQueue::ClaimDeliverable(MessageTarget target) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<QueuedMessage> out;
    for (auto& item : items_) {
        // 与 TakeDeliverable 同规矩(slash 让路、Queued、非冻结),另加三条
        // P3 门槛:工具边界缝是 steer 的正门(followup 不从这走——它等轮末
        // 泵另起新轮);Claimed 不重取(在途);过期 steer 不投(用户没点头)。
        if (IsQueuedSlashText(item.text)) {
            continue;
        }
        if (item.intent != QueueIntent::Steer) {
            continue;
        }
        if (it_is_claimable(item) && item.target == target) {
            item.state = QueueItemState::Claimed;
            out.push_back(item);
        }
    }
    return out;
}

int SteeringQueue::MarkCommitted(const std::vector<QueueId>& ids) {
    std::lock_guard<std::mutex> lock(mutex_);
    int committed = 0;
    for (const QueueId id : ids) {
        for (auto it = items_.begin(); it != items_.end(); ++it) {
            if (it->id != id || it->state != QueueItemState::Claimed) {
                continue;
            }
            items_.erase(it);  // committed = 出队;dequeued 轨迹事件由调用方记
            ++committed;
            break;
        }
    }
    return committed;
}

bool SteeringQueue::MarkCommittedOne(QueueId id) {
    return MarkCommitted({id}) == 1;
}

std::optional<QueuedMessage> SteeringQueue::ClaimFirstAutoSendable(MessageTarget target) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& item : items_) {
        // 轮末会话泵取件范围:用户忙碌排队消息(Steer + TurnEnd)、排队的 slash
        // (本地命令,轮末必达)与显式 followup。仅编程面显式指定 NextStep 截止的
        // 非 slash steer 不从泵走(它在 Turn 终局打过期标注留待处置)。
        if (item.intent == QueueIntent::Steer && item.deadline == QueueDeadline::NextStep &&
            !IsQueuedSlashText(item.text)) {
            continue;
        }
        if (item.target != target || !it_is_claimable(item) || item.edit_open) {
            continue;
        }
        if (item.delivery_attempts >= kMaxAutoSendAttempts) {
            continue;  // 已试过一次、失败还回来的:不自动重发,留队等人
        }
        item.state = QueueItemState::Claimed;
        return item;
    }
    return std::nullopt;
}

std::vector<QueueId> SteeringQueue::MarkExpiredUnconsumedSteers(const std::string& note) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<QueueId> marked;
    for (auto& item : items_) {
        // 子代理目标不按主轮过期:它的门是任务 inbox(PumpSteeringToSubagents
        // 现投),截止跟着那只任务走,不跟主会话的 Step 走(§六.5 各记各账)。
        if (!item.target.is_main()) {
            continue;
        }
        // 只对显式要求 NextStep 截止的 steer 打过期;普通用户忙碌排队(TurnEnd)
        // 在无工具边界自然收尾后直接交由轮末会话泵自动发送,不打过期。
        if (item.intent != QueueIntent::Steer || item.deadline != QueueDeadline::NextStep ||
            item.state != QueueItemState::Queued) {
            continue;
        }
        if (IsQueuedSlashText(item.text) || !item.expiry_note.empty()) {
            continue;  // slash 是轮末账,不过期;已有标注的不重复打
        }
        item.expiry_note = note;
        marked.push_back(item.id);
    }
    return marked;
}

std::vector<QueueId> SteeringQueue::HoldUnconsumedOnCancel(const std::string& note) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<QueueId> held;
    for (auto& item : items_) {
        if (!item.target.is_main() || item.state != QueueItemState::Queued) {
            continue;
        }
        if (IsQueuedSlashText(item.text) || !item.expiry_note.empty()) {
            continue;  // 本地 slash 命令仍允许轮末执行;已有标注的不覆盖
        }
        item.expiry_note = note;
        held.push_back(item.id);
    }
    return held;
}

std::optional<SteeringQueue::EditHandle> SteeringQueue::BeginEditLatest() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = items_.rbegin(); it != items_.rend(); ++it) {
        if (!it->edit_open && it->state != QueueItemState::Claimed) {
            it->edit_open = true;
            EditHandle handle;
            handle.id = it->id;
            handle.version = it->version;
            handle.target = it->target;
            handle.text = it->text;
            return handle;
        }
    }
    return std::nullopt;
}

std::optional<SteeringQueue::EditHandle> SteeringQueue::BeginEdit(QueueId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& item : items_) {
        // P3:Claimed(送达中)冻编辑——一边送旧文一边改写就是两本账。
        if (item.id == id && !item.edit_open && item.state != QueueItemState::Claimed) {
            item.edit_open = true;
            EditHandle handle;
            handle.id = item.id;
            handle.version = item.version;
            handle.target = item.target;
            handle.text = item.text;
            return handle;
        }
    }
    return std::nullopt;
}

SteeringQueue::CommitStatus SteeringQueue::CommitEdit(const EditHandle& handle, std::string new_text) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& item : items_) {
        if (item.id != handle.id) {
            continue;
        }
        // 版本对不上 = 取出之后账被人动过(别的编辑事务已改写)。规格钉死:
        // 不可一边送旧文一边显示已保存——提交失败,调用方提示。
        if (!item.edit_open || item.version != handle.version) {
            return CommitStatus::Conflict;
        }
        item.text = std::move(new_text);
        ++item.version;
        item.edit_open = false;
        // 用户亲手改写过的就是一条新话:自动重试的旧账翻篇,终态标注一并
        // 作废(取走即消费单——不然失败/目标已结束的条目改完也永远不投
        // 递,死在队里)。P3:过期标注同废——改写就是用户"要去留"的明示,
        // 改完重新排队。目标本身没改(改目标是另一码事,面板处置键的事)。
        item.delivery_attempts = 0;
        item.state = QueueItemState::Queued;
        item.note.clear();
        item.expiry_note.clear();
        if (item.deadline == QueueDeadline::NextStep) {
            item.deadline = QueueDeadline::TurnEnd;  // 用户亲自确认重排后允许轮末/空闲泵直接送出
        }
        return CommitStatus::Ok;
    }
    return CommitStatus::NotFound;
}

SteeringQueue::CommitStatus SteeringQueue::CancelEdit(const EditHandle& handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& item : items_) {
        if (item.id != handle.id) {
            continue;
        }
        if (!item.edit_open) {
            return CommitStatus::Conflict;
        }
        item.edit_open = false;  // 原文从未被动过,解冻即还原
        return CommitStatus::Ok;
    }
    return CommitStatus::NotFound;
}

SteeringQueue::CommitStatus SteeringQueue::DeleteMessage(const EditHandle& handle) {
    QueuedMessage removed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = items_.begin(); it != items_.end(); ++it) {
            if (it->id != handle.id) {
                continue;
            }
            if (!it->edit_open) {
                return CommitStatus::Conflict;
            }
            removed = *it;
            items_.erase(it);
            break;
        }
    }
    if (removed.id == 0) {
        return CommitStatus::NotFound;
    }
    if (observer_) {
        observer_(QueueChangeKind::UserRemoved, removed);  // 锁外广播
    }
    return CommitStatus::Ok;
}

bool SteeringQueue::Remove(QueueId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = items_.begin(); it != items_.end(); ++it) {
        if (it->id == id) {
            items_.erase(it);
            return true;
        }
    }
    return false;
}

void SteeringQueue::MarkTargetGone(QueueId id, std::string note) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& item : items_) {
        if (item.id == id) {
            item.state = QueueItemState::TargetGone;
            item.note = std::move(note);
            return;
        }
    }
}

void SteeringQueue::MarkFailed(QueueId id, std::string note) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& item : items_) {
        if (item.id == id) {
            item.state = QueueItemState::Failed;
            item.note = std::move(note);
            return;
        }
    }
}

void SteeringQueue::RequestImmediateDelivery() {
    std::lock_guard<std::mutex> lock(mutex_);
    immediate_ = true;
    for (auto& item : items_) {
        if (item.state == QueueItemState::Queued) {
            item.delivery = DeliveryMode::Immediate;
        }
    }
}

bool SteeringQueue::immediate_delivery_requested() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return immediate_;
}

void SteeringQueue::ClearImmediateDelivery() {
    std::lock_guard<std::mutex> lock(mutex_);
    immediate_ = false;
}

std::vector<QueuedMessage> SteeringQueue::TakeAllForDisposal() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<QueuedMessage> out = std::move(items_);
    items_.clear();
    immediate_ = false;
    return out;
}

SteeringQueue& SessionSteeringQueue() {
    static SteeringQueue queue;
    return queue;
}

// ---------------------------------------------------------------------------
// 忙碌期排队的 slash 命令(问题二):身份判法、白名单、提交门
// ---------------------------------------------------------------------------

bool IsQueuedSlashText(const std::string& text) {
    // 与 ProcessLine 同一颗脑袋:ParseSlashCommand 只看"剥过空白后是否以
    // / 起头"。Unknown 也算——轮末 ProcessLine 对它走的是本地分派器
    // (打"不认得"/查 workflow alias),不是发模型,身份口径两边必须一致。
    return ParseSlashCommand(text).command != SlashCommand::NotSlash;
}

bool SlashCommandQueueableDuringBusy(SlashCommand command) {
    // 口径全文见 queue_model.hpp 的声明注释(审过 51 案):只读本地面板/
    // 清单 + 会话内维护,默认从严。
    switch (command) {
        case SlashCommand::Help:      // 帮助清单,只打印
        case SlashCommand::Context:   // 上下文占用面板/临时窗口档位,本会话内可逆
        case SlashCommand::Compact:   // 历史压缩,会话内维护(单子点名的可排队样例)
        case SlashCommand::Think:     // 看/改推理档位,下一请求生效,可逆
        case SlashCommand::Todos:     // 待办清单,只打印
        case SlashCommand::Skills:    // 技能清单,只打印
        case SlashCommand::Mcp:       // MCP 服务器状态,只打印
        case SlashCommand::Lsp:       // LSP 状态,只打印
        case SlashCommand::Plugins:   // 插件三路与警告,只打印
        case SlashCommand::Tools:     // 工具三态,只打印
        case SlashCommand::Background:  // 后台任务清单/详情/日志,只读为主(stop all 的确认就地收)
        case SlashCommand::Trace:     // 逐枚追踪账,只读
        case SlashCommand::Config:    // 配置诊断,只打印
        case SlashCommand::Package:   // Package 只读面(list/show/doctor)
        case SlashCommand::Evolve:    // 自进化观察账,只读
        case SlashCommand::Agents:    // Agent Catalog,只读
        case SlashCommand::Sessions:  // 会话存档列表,只读
        case SlashCommand::Title:     // 看/设会话标题,元数据无害
        case SlashCommand::Copy:      // 复制上一段答话到剪贴板,本地只读
            return true;
        default:
            // 菜单/向导类、换场/毁档类、起工作/发模型类、Unknown(含
            // workflow alias):一律不排队,提交门明拒(理由分类见头注释)。
            return false;
    }
}

bool QueueTextAdmittedDuringBusy(const std::string& text, MessageTarget target) {
    const ParsedSlashCommand parsed = ParseSlashCommand(text);
    if (parsed.command == SlashCommand::NotSlash) {
        return true;  // 普通排队文字:照旧在工具边界作 steering 送模型
    }
    // 本地命令只认 main 账本:子代理目标收不到本地执行,递过去只是喂模型。
    if (!target.is_main()) {
        return false;
    }
    return SlashCommandQueueableDuringBusy(parsed.command);
}

// -----------------------------------------------------------------------
// 显示成行
// -----------------------------------------------------------------------

namespace {

// 正文首行:截到第一个换行;多行正文尾巴补一枚省略号(全文在取回编辑器里
// 看,队列区只摆首行——可折叠,不丢数据)。
std::string FirstLineOf(const std::string& text) {
    const std::size_t cut = text.find('\n');
    std::string line = text.substr(0, cut);
    for (char& c : line) {
        if (c == '\r' || c == '\t') {
            c = ' ';
        }
    }
    if (cut != std::string::npos) {
        line += "\xe2\x80\xa6";  // "…"
    }
    return line;
}

}  // namespace

std::vector<std::string> BuildSteeringQueueRows(const std::vector<QueuedMessage>& items,
                                                const QueueViewOptions& options) {
    std::vector<std::string> rows;
    if (items.empty()) {
        // 本页目标一条没有:标题不画(规格);别页还有账时点一行,过滤不
        // 悄悄藏账(P3)。
        if (options.outside_target_count > 0) {
            rows.push_back("  " + trf("queue.other_target_count", options.outside_target_count));
        }
        return rows;
    }
    const std::string key_hint = options.key_hint.empty() ? QueueRecallHint() : options.key_hint;
    switch (options.title_mode) {
        case QueueTitleMode::Boundary:
            rows.push_back(trf("queue.title.boundary", key_hint));
            break;
        case QueueTitleMode::EndOfTurn:
            rows.push_back(trf("queue.title.end_of_turn", key_hint));
            break;
        case QueueTitleMode::Immediate:
            rows.push_back(tr("queue.title.immediate"));
            break;
        case QueueTitleMode::Editing:
            rows.push_back(tr("queue.title.editing"));
            break;
        case QueueTitleMode::Paused:
            rows.push_back(trf("queue.title.paused", key_hint));
            break;
    }

    const std::size_t count = items.size();
    const std::size_t cap = options.visible_cap == 0 ? count : options.visible_cap;
    std::size_t first = 0;
    std::size_t visible = count;
    if (count > cap) {
        visible = cap;
        // 超上限:围着正在编辑的条目开窗(没在编辑就摆最新的 cap 条)。
        std::size_t edit_index = count;  // "无"
        for (std::size_t i = 0; i < count; ++i) {
            if (items[i].edit_open) {
                edit_index = i;
                break;
            }
        }
        if (edit_index < count) {
            first = edit_index > cap / 2 ? edit_index - cap / 2 : 0;
            if (first + visible > count) {
                first = count - visible;
            }
        } else {
            first = count - visible;
        }
        rows.push_back(trf("input.queue_more", count - visible));
    }

    for (std::size_t i = first; i < first + visible; ++i) {
        const QueuedMessage& item = items[i];
        std::string prefix;
        switch (item.state) {
            case QueueItemState::TargetGone:
                prefix += tr("queue.mark.target_gone");
                break;
            case QueueItemState::Failed:
                prefix += tr("queue.mark.failed");
                break;
            case QueueItemState::Claimed:
                // P3:取走待注入的窗口态——条目还在队里,显示"送达中"。
                prefix += tr("queue.mark.claimed");
                break;
            case QueueItemState::Queued:
                if (item.target.is_main() && item.delivery_attempts >= SteeringQueue::kMaxAutoSendAttempts) {
                    prefix += tr("queue.mark.failed");
                }
                break;
        }
        if (!item.expiry_note.empty()) {
            if (item.expiry_note == "previous_turn_cancelled") {
                prefix += tr("queue.mark.paused_cancel");
            } else {
                prefix += tr("queue.mark.expired");
            }
        }
        if (!item.target.is_main()) {
            prefix += trf("queue.mark.target", item.target.task_id);
        }
        if (IsQueuedSlashText(item.text)) {
            // 问题二:排队 slash 的语义与普通文字不同(轮末本地执行,不送
            // 模型),队列区明说,不留"排的是本地命令、送的却是模型消息"的
            // 误会。
            prefix += tr("queue.mark.slash");
        }
        if (item.edit_open) {
            prefix += tr("queue.mark.editing");
        }
        rows.push_back("  \xE2\x86\xB3 " + prefix + FirstLineOf(item.text));  // "  ↳ "
    }
    // 别页的排队账(按代理状态投影单 P3):本页队列区只摆本页目标,别页的
    // 条数点一行——过滤不许变成"悄悄消失",切回那页自然看得见全账。
    if (options.outside_target_count > 0) {
        rows.push_back("  " + trf("queue.other_target_count", options.outside_target_count));
    }
    return rows;
}

std::vector<QueuedMessage> FilterQueueByTarget(const std::vector<QueuedMessage>& items,
                                               const MessageTarget& target) {
    std::vector<QueuedMessage> kept;
    kept.reserve(items.size());
    for (const QueuedMessage& item : items) {
        if (item.target == target) {
            kept.push_back(item);
        }
    }
    return kept;
}

std::size_t CountQueueOutsideTarget(const std::vector<QueuedMessage>& items, const MessageTarget& target) {
    std::size_t count = 0;
    for (const QueuedMessage& item : items) {
        if (!(item.target == target)) {
            ++count;
        }
    }
    return count;
}

// ---------------------------------------------------------------------------
// 清账告知成行(路径三)
// ---------------------------------------------------------------------------

namespace {

// 首条预览行:剥前导空白、截到第一个换行(全文用户自己排的,认得)。
std::string DisposalPreviewRow(const QueuedMessage& item) {
    std::string first_line = item.text;
    first_line.erase(0, first_line.find_first_not_of("\r\n\t "));
    const std::size_t cut = first_line.find('\n');
    if (cut != std::string::npos) {
        first_line.resize(cut);
    }
    return trf("queue.disposal_preview", item.target.short_label(), first_line);
}

}  // namespace

std::vector<std::string> BuildQueueDisposalRows(const std::vector<QueuedMessage>& discarded) {
    std::vector<std::string> rows;
    if (discarded.empty()) {
        return rows;  // 没倒掉东西就不吭声,与旧"空队列零输出"一致
    }
    rows.push_back(trf("queue.disposal_head", discarded.size()));
    rows.push_back(DisposalPreviewRow(discarded.front()));
    return rows;
}

std::vector<std::string> BuildQueueArchiveRows(const std::vector<QueuedMessage>& queued) {
    std::vector<std::string> rows;
    if (queued.empty()) {
        return rows;
    }
    rows.push_back(trf("queue.archive_head", queued.size()));
    rows.push_back(DisposalPreviewRow(queued.front()));
    return rows;
}

}  // namespace lubancode::cli
