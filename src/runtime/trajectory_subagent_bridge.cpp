// 轨迹子代理桥的实现与开账装配(AR-12 机械拆分:自 trajectory_session.cpp
// 按桥类边界拆出,方法体一字未动)。TrajectorySubagentBridge 的实现桥与
// TrajectorySessionLedger::SpawnSubagent/SpawnSubagentV3/NoteSubagentStart
// Failed/ChildTerminalHash 住此件;账本面合同见 trajectory_session.hpp 与
// trajectory_subagent_bridge.hpp。

#include "runtime/trajectory_session.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <exception>
#include <limits>
#include <mutex>
#include <utility>

#include "agent/prompt_assembler.hpp"
#include "agent/sample_model.hpp"
#include "api/model_request_recovery.hpp"
#include "platform/log_sink.hpp"
#include "platform/paths.hpp"
#include "platform/text_encoding.hpp"  // SanitizeExternalText:子账 payload 账前兜底(UTF-8 清洗门单)
#include "runtime/trajectory_session_impl.hpp"
#include "runtime/trajectory_subagent_bridge.hpp"
#include "runtime/v3_compact_runtime.hpp"
#include "trajectory/directory.hpp"          // GenerateSessionId/DiscardUncommittedStream
#include "trajectory/session_manager.hpp"    // EffectiveConversationFromV3
#include "trajectory/v3/reader.hpp"          // ReadV3Ledger/ProjectModelContext
#include "trajectory/v3/subagent.hpp"        // 接线点 1:子账五步

namespace lubancode::runtime {

// trajectory v3 简称(本件内 v3:: 一律指 trajectory::v3;runtime 命名空间
// 下裸写 v3:: 解析不到 trajectory::v3)。
namespace v3 = ::lubancode::trajectory::v3;

// 原实现文件顶部的类型简称集随段迁移(与主桥同款)。
namespace {

using trajectory::Actor;
using trajectory::Durability;
using trajectory::EventKind;
using trajectory::EventLinks;
using trajectory::EventScope;
using trajectory::Origin;
using trajectory::RecordReceipt;
using trajectory::TrainingPolicy;
using trajectory::Visibility;

}  // namespace

namespace {

// Preserve the native status even when a broken V3 writer returned Rejected.
void ObserveAppend(SubagentTerminalReceipt& out, trajectory::RecordReceipt native, bool broken) {
    out.broken_after_append = broken;
    out.append_error_code = native.error_code;
    out.append_error_message = native.error_message;
    if (native.status == trajectory::RecordReceipt::Status::Committed) {
        out.confirmation = SubagentAppendConfirmation::Committed;
        out.terminal = SubagentTerminalRef{out.session_id, out.run_id, native.event_id, native.seq,
                                          native.event_hash};
    } else {
        out.confirmation = broken || native.status == trajectory::RecordReceipt::Status::IoFailed
            ? SubagentAppendConfirmation::DurabilityUnconfirmed
            : SubagentAppendConfirmation::RejectedBeforeCommit;
    }
    out.append = std::move(native);
}

void ObserveAppend(SubagentTerminalReceipt& out, v3::WriteReceipt native, bool broken) {
    out.broken_after_append = broken;
    out.append_error_code = native.error_code;
    out.append_error_message = native.error_message;
    if (native.status == v3::WriteReceipt::Status::Committed) {
        out.confirmation = SubagentAppendConfirmation::Committed;
        out.terminal = SubagentTerminalRef{out.session_id, out.run_id, native.id, native.seq,
                                          native.line_hash};
    } else {
        out.confirmation = broken || native.status == v3::WriteReceipt::Status::IoFailed
            ? SubagentAppendConfirmation::DurabilityUnconfirmed
            : SubagentAppendConfirmation::RejectedBeforeCommit;
    }
    out.append = std::move(native);
}

std::string ErrorCode(const std::string& error) {
    const auto end = error.find(':');
    const auto code = error.substr(0, end);
    if (code.starts_with("io.") || code.starts_with("v3writer.")) return code;
    return "trajectory.child_seal_failed";
}

// The bridge owns native writers; registry ownership alone does not extend
// borrowed parent callbacks/error sinks. Finish is one serialized attempt.
class SubagentBridgeImpl final : public TrajectorySubagentBridge {
public:
    SubagentBridgeImpl(std::unique_ptr<trajectory::TrajectoryRecorder> recorder,
                       std::unique_ptr<TrajectoryTurnBridge> bridge,
                       std::shared_ptr<SubagentTerminalRegistry> registry)
        : recorder_(std::move(recorder)), bridge_(std::move(bridge)),
          run_id_(recorder_->base_scope().run_id), registry_(std::move(registry)) {}
    const std::string& run_id() const override { return run_id_; }
    TrajectoryTurnBridge& turn_bridge() override { return *bridge_; }
    SubagentTerminalReceipt Finish(SubagentExecutionOutcome execution,
                                   const std::string& reason) override {
        std::lock_guard lock(finish_mutex_);
        if (finished_) return *finished_;
        finished_.emplace();
        auto& out = *finished_;
        out.format = SubagentJournalFormat::V2;
        out.session_id = recorder_->base_scope().session_id;
        out.run_id = run_id_;
        out.execution = execution;
        out.reason = reason;
        const auto kind = execution == SubagentExecutionOutcome::Succeeded
            ? trajectory::EventKind::RunCompleted
            : execution == SubagentExecutionOutcome::Cancelled
                ? trajectory::EventKind::RunCancelled : trajectory::EventKind::RunFailed;
        out.terminal_kind = std::string(trajectory::EventKindName(kind));
        try {
            const auto native = recorder_->FinishRun(kind, reason, trajectory::Durability::PowerLoss);
            ObserveAppend(out, native, recorder_->broken());
        } catch (const std::exception& error) {
            out.append_error_code = "trajectory.child_terminal_exception";
            out.append_error_message = error.what();
            out.broken_after_append = recorder_->broken();
        } catch (...) {
            out.append_error_code = "trajectory.child_terminal_exception";
            out.broken_after_append = recorder_->broken();
        }
        try {
            const auto closed = recorder_->Close();
            out.seal = closed ? SubagentSealState::Closed : SubagentSealState::CloseFailed;
            if (closed) out.journal_sha256 = *closed;
            else {
                out.close_error_code = ErrorCode(closed.error());
                out.close_error_message = closed.error();
            }
        } catch (const std::exception& error) {
            out.seal = SubagentSealState::CloseFailed;
            out.close_error_code = "trajectory.child_close_exception";
            out.close_error_message = error.what();
        } catch (...) {
            out.seal = SubagentSealState::CloseFailed;
            out.close_error_code = "trajectory.child_close_exception";
        }
        out.broken_after_close = recorder_->broken();
        if (registry_) registry_->Store(out);
        return out;
    }
private:
    std::unique_ptr<trajectory::TrajectoryRecorder> recorder_;
    std::unique_ptr<TrajectoryTurnBridge> bridge_;
    std::string run_id_;
    std::shared_ptr<SubagentTerminalRegistry> registry_;
    std::mutex finish_mutex_;
    std::optional<SubagentTerminalReceipt> finished_;
};

// 子代理 v3 compact 采样适配器:与主会话纯文本投影路径同口径——待压缩材料序列化进
// 单条 user 纯文本消息,adaptive-only 模型显式传 low 防止回落上游默认 high,其余禁思考。
class SubagentV3CompactClient : public V3CompactModelClient {
public:
    SubagentV3CompactClient(api::Backend& backend, std::string model, int output_limit,
                            api::ReasoningConfig reasoning)
        : backend_(backend),
          model_(std::move(model)),
          output_limit_(output_limit),
          reasoning_(std::move(reasoning)) {}

    V3CompactModelReply Send(const std::string& system,
                             const std::vector<nlohmann::json>& messages) override {
        agent::SampleRequest sample;
        sample.model = model_;
        sample.max_tokens = output_limit_;
        sample.enforce_output_limit = true;
        agent::ApplyCompactPlainTextReasoning(sample, /*explicit_route_effort=*/std::string(),
                                              reasoning_);
        sample.system = system;
        api::Message user_message;
        user_message.role = api::Role::User;
        user_message.content.push_back(api::TextBlock{SerializeV3CompactMaterialPrompt(messages)});
        sample.messages.push_back(std::move(user_message));
        const agent::SampleResult sampled = agent::SampleModel(backend_, sample);
        V3CompactModelReply reply;
        reply.ok = sampled.ok;
        if (!sampled.ok) {
            reply.error_code = sampled.error.kind == api::ErrorKind::Cancelled ? "cancelled"
                                                                               : "provider_error";
            if (api::IsInputContextOverflowCode(sampled.error.api_code)) {
                reply.error_code = "input_context_overflow";
            }
            reply.error_detail = sampled.error.message;
            return reply;
        }
        reply.text = sampled.text;
        reply.truncated = sampled.stop_reason == "length" || sampled.stop_reason == "max_tokens" ||
                          sampled.stop_reason == "max_output_tokens";
        if (sampled.usage_reported) {
            reply.usage = nlohmann::json::object(
                {{"inputTokens", sampled.usage.input_tokens + sampled.usage.cache_read_tokens +
                                     sampled.usage.cache_creation_tokens},
                 {"outputTokens", sampled.usage.output_tokens},
                 {"reasoningTokens", sampled.usage.output_reasoning_tokens},
                 {"cacheReadTokens", sampled.usage.cache_read_tokens},
                 {"cacheWriteTokens", sampled.usage.cache_creation_tokens}});
        }
        return reply;
    }

private:
    api::Backend& backend_;
    std::string model_;
    int output_limit_;
    api::ReasoningConfig reasoning_;
};

// 接线点 1 的 v3 子代理桥:持子账 V3Writer(sessions/<parent>/subagents/
// <childSessionId>/<childSessionId>.jsonl),Finish 落 session.ended 并回
// 末行 hash(父侧对账用,与 v2 桥同一只口)。子轮桥是 v3 模式桥,绑子
// 账自己的共享账(system 继承父场当前版,结果仓开在子目录)。
class SubagentBridgeV3Impl : public TrajectorySubagentBridge {

class SubagentBridgeV3Impl final : public TrajectorySubagentBridge {
public:
    SubagentBridgeV3Impl(std::unique_ptr<v3::V3Writer> writer,
                         std::unique_ptr<V3SessionBooks> books,
                         std::unique_ptr<TrajectoryTurnBridge> bridge,
                         std::shared_ptr<SubagentTerminalRegistry> registry,
                         std::optional<SubagentSpawnProvenance> provenance)
        : writer_(std::move(writer)), books_(std::move(books)), bridge_(std::move(bridge)),
          run_id_(writer_->run_id()), session_id_(writer_->session_id()),
          registry_(std::move(registry)), provenance_(std::move(provenance)) {}
    const std::string& run_id() const override { return run_id_; }
    const std::string& session_id() const override { return session_id_; }
    TrajectoryTurnBridge& turn_bridge() override { return *bridge_; }
    std::optional<SubagentSpawnProvenance> ParentSpawn() const override { return provenance_; }
    std::optional<ChildApprovalParent> approval_parent() const override {
        // One immutable producer snapshot supplies both observation and scope.
        // V2, legacy provider-ID fallback and an unconfirmed spawn have no
        // strict parent declaration, even if their diagnostic strings exist.
        if (!provenance_) return std::nullopt;
        const auto& source = *provenance_;
        const auto& parent = source.parent_action;
        const auto& native = source.native_spawn;
        if (native.status != v3::WriteReceipt::Status::Committed || native.seq == 0 ||
            native.id.empty() || native.line_hash.empty() ||
            source.spawn.session_id != parent.session_id || source.spawn.run_id != parent.run_id ||
            source.spawn.event_id != native.id || source.spawn.seq != native.seq ||
            source.spawn.hash != native.line_hash ||
            source.child.session_id != writer_->session_id() || source.child.run_id != run_id_ ||
            parent.session_id.empty() || parent.run_id.empty() || parent.turn_id.empty() ||
            parent.step_id.empty() || parent.action_id.empty() || parent.declared_message_ref.empty())
            return std::nullopt;
        return ChildApprovalParent{parent.session_id, parent.run_id, parent.turn_id,
                                   parent.action_id, parent.declared_message_ref};
    }
    SubagentTerminalReceipt Finish(SubagentExecutionOutcome execution,
                                   const std::string& reason) override {
        std::lock_guard lock(finish_mutex_);
        if (finished_) return *finished_;
        finished_.emplace();
        auto& out = *finished_;
        out.format = SubagentJournalFormat::V3;
        out.session_id = writer_->session_id();
        out.run_id = run_id_;
        out.terminal_kind = "session.ended";
        out.execution = execution;
        out.reason = reason;
        try {
            const bool ok = execution == SubagentExecutionOutcome::Succeeded;
            v3::EventDraft ended;
            ended.kind = v3::EventKindV3::SessionEnded;
            ended.payload = nlohmann::json{
                {"reason", reason.empty() ? (ok ? "completed" : "failed") : reason},
                {"closeQuality", ok ? "clean" : "incomplete"}};
            const auto native = writer_->AppendEvent(std::move(ended), trajectory::Durability::PowerLoss);
            ObserveAppend(out, native, writer_->broken());
        } catch (const std::exception& error) {
            out.append_error_code = "trajectory.child_terminal_exception";
            out.append_error_message = error.what();
            out.broken_after_append = writer_->broken();
        } catch (...) {
            out.append_error_code = "trajectory.child_terminal_exception";
            out.broken_after_append = writer_->broken();
        }
        try {
            const auto closed = writer_->Close();
            out.seal = closed ? SubagentSealState::Closed : SubagentSealState::CloseFailed;
            if (!closed) {
                out.close_error_code = ErrorCode(closed.error());
                out.close_error_message = closed.error();
            }
        } catch (const std::exception& error) {
            out.seal = SubagentSealState::CloseFailed;
            out.close_error_code = "trajectory.child_close_exception";
            out.close_error_message = error.what();
        } catch (...) {
            out.seal = SubagentSealState::CloseFailed;
            out.close_error_code = "trajectory.child_close_exception";
        }
        out.broken_after_close = writer_->broken();
        if (registry_) registry_->Store(out);
        return out;
    }

    SubagentCompactOutcome CompactV3(const SubagentCompactRequest& request) override {
        SubagentCompactOutcome outcome;
        outcome.supported = true;
        if (writer_ == nullptr || request.backend == nullptr) {
            outcome.terminal_kind = "not_begun";
            outcome.reason = "subagent.compact.invalid_input";
            return outcome;
        }
        std::unique_lock<std::recursive_mutex> shared_lock;
        if (bridge_ != nullptr && bridge_->v3_shared_mutex() != nullptr) {
            shared_lock = std::unique_lock<std::recursive_mutex>(*bridge_->v3_shared_mutex());
        }

        const std::uint64_t window = static_cast<std::uint64_t>(request.window_tokens);
        const bool sub_thinking_active = agent::IsAdaptiveOmitOffReasoning(request.reasoning);
        std::uint64_t compact_output =
            (window > 0 && window < 16384) ? std::max<std::uint64_t>(512, window / 4) : 4096;
        if (sub_thinking_active && (window == 0 || window >= 65536) && compact_output < 16384) {
            compact_output = 16384;
        }
        const std::uint64_t compact_margin =
            (window > 0 && window < 16384) ? std::min<std::uint64_t>(512, window / 8) : 2048;
        const std::uint64_t min_retreat =
            (window > 0 && window < 32768) ? std::max<std::uint64_t>(256, window / 8) : 8192;

        V3CompactProfile profile;
        profile.provider = request.provider.empty() ? "subagent" : request.provider;
        profile.wire = request.wire.empty() ? "subagent" : request.wire;
        profile.model = request.model.empty() ? "subagent" : request.model;
        profile.main_provider = profile.provider;
        profile.main_wire = profile.wire;
        profile.main_model = profile.model;
        profile.compact_window_tokens = window;
        profile.compact_output_reserve_tokens = compact_output;
        profile.compact_margin_tokens = compact_margin;
        profile.main_window_tokens = window;
        profile.main_output_reserve_tokens = static_cast<std::uint64_t>(request.output_reserve_tokens);
        profile.min_retreat_tokens = min_retreat;

        V3CompactRunInput run_input;
        run_input.trigger = "auto";
        run_input.reason = request.reason.empty() ? "pre_send_overflow" : request.reason;
        if (bridge_ != nullptr && !bridge_->current_turn_id().empty()) {
            run_input.parent_turn_id = bridge_->current_turn_id();
        }
        run_input.allow_closed_step_compaction = true;
        {
            std::string special =
                agent::ModuleTextByPath(request.prompts_dir, "features/compact-handoff.md");
            special +=
                "\n\n交接摘要正文之后,另起一行输出一枚 JSON 代码块(```json 围栏),键名逐字照写:\n"
                "```json\n"
                "{\"goal\": \"当前任务目标一句话\", \"constraints\": [\"用户明示的约束或禁止\"], "
                "\"open_items\": [\"未完成事项\"], \"next_action\": \"下一步该做的具体动作\"}\n"
                "```\n"
                "goal 与 open_items 不许为空数组/空串;constraints 没有就给空数组,元素必须是字符串;"
                "next_action 不许缺席或为空串。JSON 必须能直接解析,不要加注释。";
            run_input.special_system = std::move(special);
        }

        const int output_limit =
            compact_output > static_cast<std::uint64_t>((std::numeric_limits<int>::max)())
                ? (std::numeric_limits<int>::max)()
                : static_cast<int>(compact_output);
        SubagentV3CompactClient client(*request.backend, request.model, output_limit,
                                       request.reasoning);
        const V3CompactRunResult run = RunV3Compact(*writer_, client, profile, std::move(run_input));
        outcome.terminal_kind = run.terminal_kind;
        outcome.reason = run.reason;
        outcome.tokens_before = run.tokens_before;
        outcome.tokens_after = run.tokens_after;
        if (!run.applied) {
            return outcome;
        }
        const auto ledger = v3::ReadV3Ledger(writer_->path());
        if (!ledger.has_value()) {
            outcome.terminal_kind = "failed";
            outcome.reason = "compact.swap.ledger_unreadable: " + ledger.error();
            if (books_ != nullptr && !books_->execution_blocked) {
                books_->execution_blocked = true;
                books_->execution_block_reason = outcome.reason;
                books_->execution_block_revision = writer_->context().revision;
            }
            return outcome;
        }
        const v3::ModelContext projected_ctx = v3::ProjectModelContext(*ledger);
        trajectory::ReplayState projection_state;
        projection_state.effective_conversation =
            trajectory::EffectiveConversationFromV3(*ledger, projected_ctx);
        outcome.new_history = ProjectHistoryFromReplay(projection_state);
        if (!projected_ctx.inputs.empty() && projected_ctx.inputs.front().message.is_object()) {
            const auto& first = projected_ctx.inputs.front().message;
            if (first.contains("content") && first["content"].is_string()) {
                outcome.archive_text = first["content"].get<std::string>();
            }
        }
        outcome.applied = true;
        return outcome;
    }

    }
private:
    std::unique_ptr<v3::V3Writer> writer_;
    std::unique_ptr<V3SessionBooks> books_;
    std::unique_ptr<TrajectoryTurnBridge> bridge_;
    std::string run_id_;
    std::string session_id_;
    std::shared_ptr<SubagentTerminalRegistry> registry_;
    std::mutex finish_mutex_;
    std::optional<SubagentTerminalReceipt> finished_;
    std::optional<SubagentSpawnProvenance> provenance_;
};

}  // namespace

std::unique_ptr<TrajectorySubagentBridge> TrajectorySubagentBridge::OwnV2(
    std::unique_ptr<trajectory::TrajectoryRecorder> recorder,
    std::unique_ptr<TrajectoryTurnBridge> bridge,
    std::shared_ptr<SubagentTerminalRegistry> registry) {
    return std::make_unique<SubagentBridgeImpl>(std::move(recorder), std::move(bridge), std::move(registry));
}

std::unique_ptr<TrajectorySubagentBridge> TrajectorySubagentBridge::OwnV3(
    std::unique_ptr<v3::V3Writer> writer, std::unique_ptr<V3SessionBooks> books,
    std::unique_ptr<TrajectoryTurnBridge> bridge,
    std::shared_ptr<SubagentTerminalRegistry> registry,
    std::optional<SubagentSpawnProvenance> provenance) {
    return std::make_unique<SubagentBridgeV3Impl>(std::move(writer), std::move(books),
                                               std::move(bridge), std::move(registry), std::move(provenance));
}

// 子代理五步用的子会话 id:YYYYMMDD-HHMMSS-XXXXXX 形状(单段名可过目录
// 门),尾缀 S+计数防同秒撞号。
std::string MintChildSessionId(std::uint64_t counter) {
    const std::time_t now = std::time(nullptr);
    std::tm parts{};
#ifdef _WIN32
    gmtime_s(&parts, &now);
#else
    gmtime_r(&now, &parts);
#endif
    char suffix[16];
    std::snprintf(suffix, sizeof(suffix), "S%06llu",
                  static_cast<unsigned long long>(counter % 1000000));
    return trajectory::GenerateSessionId(parts.tm_year + 1900, parts.tm_mon + 1, parts.tm_mday,
                                         parts.tm_hour, parts.tm_min, parts.tm_sec, suffix);
}

std::expected<std::unique_ptr<TrajectorySubagentBridge>, SubagentSpawnFailure>
TrajectorySessionLedger::SpawnSubagentV3(const std::string& parent_call_id,
                                         const std::string& task_label,
                                         const std::string& parent_run_id) {
    SubagentSpawnFailure failure;
    failure.stage = "reserve_stream";
    const auto fail_out = [this, &failure](std::string stage, std::string code, std::string detail,
                                           bool retryable) {
        failure.stage = std::move(stage);
        failure.error_code = std::move(code);
        failure.detail = std::move(detail);
        failure.retryable = retryable;
        io_errors_->Append("subagent.start_failed:" + failure.stage + ":" + failure.error_code);
        platform::LogSink::Instance().Error(
            "trajectory", "v3 子账开张失败[" + failure.stage + "]: " + failure.error_code +
                              (failure.detail.empty() ? std::string() : " (" + failure.detail + ")"));
        return std::unexpected(std::move(failure));
    };
    const std::string agent_run_id =
        "agent-" + std::to_string(++impl_->subagent_counter) + "-" + impl_->main_run_id;
    failure.reserved_run_id = agent_run_id;
    // 账前兜底与 v2 路同一份合同:payload 字符串入账前再洗一道。
    const std::string clean_label = platform::SanitizeExternalText(task_label);
    const std::string clean_parent_call_id = platform::SanitizeExternalText(parent_call_id);
    const std::string clean_parent_run_id = platform::SanitizeExternalText(parent_run_id);

    v3::V3Writer& parent = *impl_->v3_books->writer;
    const std::uint64_t seq_before = parent.next_seq();
    // ---- 步 1:父账 subagent.spawn.requested(持久预留 taskId/子会话引用/
    // parentActionRef/任务参数)。parentActionRef 查共享账的声明表:provider
    // 调用号 -> v3 actionId;没声明的调用如实记 provider 号,不冒充。
    const auto declared_it = impl_->v3_books->declared_actions.find(clean_parent_call_id);
    const bool declared = declared_it != impl_->v3_books->declared_actions.end();
    v3::ParentActionRef parent_ref;
    parent_ref.session_id = impl_->active->session_id();
    parent_ref.run_id = clean_parent_run_id.empty() ? impl_->main_run_id : clean_parent_run_id;
    parent_ref.turn_id = declared ? declared_it->second.turn_id : std::string();
    parent_ref.step_id = declared ? declared_it->second.step_id : std::string();
    parent_ref.action_id = declared ? declared_it->second.action_id : clean_parent_call_id;
    parent_ref.declared_message_ref = declared ? declared_it->second.message_id : std::string();

    const std::string child_session_id = MintChildSessionId(impl_->subagent_counter);
    v3::ChildSessionRef child_ref;
    child_ref.session_id = child_session_id;
    child_ref.run_id = agent_run_id;
    child_ref.journal_path = "subagents/" + child_session_id + "/" + child_session_id + ".jsonl";

    auto spawn = v3::SubagentSpawn::Request(
        parent, parent_ref.action_id, parent_ref.turn_id, parent_ref.step_id,
        parent.NewTaskId(), child_ref, parent_ref,
        nlohmann::json{{"taskLabel", clean_label}}, nlohmann::json{{"parentRunKind", "main"}},
        trajectory::Durability::PowerLoss);
    if (parent.broken() || parent.next_seq() != seq_before + 1) {
        return fail_out("reserve_stream", "trajectory.subagent_v3_request",
                        "父账 subagent.spawn.requested 落不了", /*retryable=*/true);
    }
    // ---- 步 2:建子目录开子账(首行 system 带派生来源 + 委派 user +
    // task.started)。落稳才返检查点;此前不执行任何副作用。
    const std::string child_system = impl_->v3_books->system_content;
    auto bootstrapped = spawn.BootstrapChild(parent, agent_run_id, child_system, clean_label,
                                             trajectory::Durability::PowerLoss,
                                             impl_->subagent_close_fault);
    if (!bootstrapped.error.empty()) {
        (void)spawn.Fail(parent, "child_init", bootstrapped.error, trajectory::Durability::PowerLoss);
        return fail_out("recorder_start", "trajectory.subagent_v3_bootstrap", bootstrapped.error,
                        /*retryable=*/true);
    }
    // ---- 步 3:父账 subagent.linked(引用子账检查点);关联落稳后子账
    // 才开始执行。
    const auto linked = spawn.Link(parent, bootstrapped.checkpoint, trajectory::Durability::PowerLoss);
    if (linked.status != v3::WriteReceipt::Status::Committed) {
        (void)spawn.Fail(parent, "link", linked.error_code + " " + linked.error_message,
                         trajectory::Durability::PowerLoss);
        return fail_out("run_started", "trajectory.subagent_v3_link",
                        linked.error_message.empty() ? linked.error_code : linked.error_message,
                        /*retryable=*/true);
    }
    // 子轮桥:v3 模式,绑子账自己的共享账(system 继承父场当前版,结果仓
    // 开在子 session 目录)。先把子写者落进 owner(桥只认稳定地址),
    // 再建桥——optional 里那份 move 之后只剩空壳,桥指过去必悬。
    auto child_writer_owner =
        std::make_unique<v3::V3Writer>(std::move(*bootstrapped.child_writer));
    auto child_books = std::make_unique<V3SessionBooks>();
    child_books->system_content = child_system;
    child_books->settings_version = 1;
    trajectory::EventScope identity_scope;
    identity_scope.workspace_key = impl_->active->manifest.workspace_key;
    identity_scope.session_id = child_session_id;
    identity_scope.run_id = agent_run_id;
    TrajectoryTurnBridge::Identity identity;
    identity.provider = "subagent";
    identity.wire = "subagent";
    identity.channel = "subagent";
    auto child_bridge = std::make_unique<TrajectoryTurnBridge>(
        child_writer_owner.get(), child_books.get(), std::move(identity_scope),
        std::move(identity));
    child_bridge->SetErrorSink(io_errors_);
    if (impl_->telemetry_wake != nullptr) {
        child_bridge->SetCommitWake(impl_->telemetry_wake, child_ref.journal_path);
    }
    SubagentSpawnProvenance provenance;
    provenance.parent_action = spawn.parent_action();
    provenance.child = spawn.child();
    provenance.task_id = spawn.task_id();
    const auto& requested = spawn.requested_receipt();
    provenance.native_spawn = requested;
    provenance.spawn = {parent.session_id(), parent.run_id(), requested.id, requested.seq,
                        requested.line_hash};
    provenance.parent_journal = parent.path();
    return TrajectorySubagentBridge::OwnV3(
        std::move(child_writer_owner), std::move(child_books), std::move(child_bridge),
        impl_->child_terminals, std::move(provenance));
}

std::expected<std::unique_ptr<TrajectorySubagentBridge>, SubagentSpawnFailure>
TrajectorySessionLedger::SpawnSubagent(const std::string& parent_call_id, const std::string& task_label,
                                       const std::string& parent_run_id) {
    if (impl_ == nullptr || impl_->active == nullptr) {
        SubagentSpawnFailure failure;
        failure.stage = "reserve_stream";
        failure.error_code = "trajectory.no_active_session";
        failure.detail = "会话账未开,子账无处落";
        return std::unexpected(std::move(failure));
    }
    // 接线点 1:父会话是 v3 场 → 子账走 v3::SubagentSpawn 五步
    //(§4.32:requested → 建子目录开卷 → linked → 子账独立 → 终态先落子
    // 账)。子账跟随父会话,不单独读开关。v2 父场走下方原路一字不动。
    if (impl_->active->is_v3()) {
        return SpawnSubagentV3(parent_call_id, task_label, parent_run_id);
    }
    const std::string agent_run_id =
        "agent-" + std::to_string(++impl_->subagent_counter) + "-" + impl_->main_run_id;
    SubagentSpawnFailure failure;
    failure.reserved_run_id = agent_run_id;
    // 本轮失败共同收尾:recorder 先放干净(Windows 攥着句柄删不掉文件),
    // 再按所有权凭据清未提交的 0 字节残留(路径=本次预留名、大小=0)。
    const auto fail_out = [this, &failure](std::string stage, std::string code, std::string detail,
                                           bool retryable) {
        failure.stage = std::move(stage);
        failure.error_code = std::move(code);
        failure.detail = std::move(detail);
        failure.retryable = retryable;
        if (impl_ != nullptr && impl_->active != nullptr) {
            const auto stream_path = impl_->active->directory.ReserveSubagentStream(failure.reserved_run_id);
            if (stream_path.has_value()) {
                (void)trajectory::DiscardUncommittedStream(*stream_path);
            }
        }
        io_errors_->Append("subagent.start_failed:" + failure.stage + ":" + failure.error_code);
        platform::LogSink::Instance().Error(
            "trajectory", "子账开张失败[" + failure.stage + "]: " + failure.error_code +
                              (failure.detail.empty() ? std::string() : " (" + failure.detail + ")"));
        return std::unexpected(std::move(failure));
    };
    auto stream = impl_->active->directory.ReserveSubagentStream(agent_run_id);
    if (!stream.has_value()) {
        return fail_out("reserve_stream", "trajectory.subagent_stream", stream.error(),
                        /*retryable=*/false);
    }
    trajectory::EventScope scope = impl_->active->main->base_scope();
    scope.run_id = agent_run_id;
    scope.run_kind = trajectory::RunKind::Subagent;
    scope.turn_id.reset();
    scope.request_id.reset();
    scope.call_id.reset();
    scope.visibility = {Visibility::HostOnly};
    scope.training_policy = impl_->training_policy;
    // P0-C:子账走延迟开卷——正式 .jsonl 在首枚 run.started 提交事务里独占
    // 创建;开不成/写不进都不会留下 0 字节正式 stream。
    trajectory::RecorderOptions recorder_options = impl_->recorder_options;
    recorder_options.defer_stream_create = true;
    if (impl_->subagent_start_fault != nullptr) {
        recorder_options.inject_submit_reject = [hook = impl_->subagent_start_fault](
                                                     trajectory::EventKind kind)
                                                     -> std::optional<std::string> {
            if (kind == trajectory::EventKind::RunStarted && hook != nullptr) {
                return hook();
            }
            return std::nullopt;
        };
    }
    auto recorder = trajectory::TrajectoryRecorder::Start(*stream, impl_->active->directory.artifacts_root(),
                                                          scope, std::move(recorder_options));
    if (!recorder.has_value()) {
        return fail_out("recorder_start", "trajectory.subagent_recorder", recorder.error(),
                        /*retryable=*/false);
    }
    // 账前兜底(UTF-8 清洗门单):入口消毒在 AgentTool::ExecuteDispatch,这里
    // 写 run.started 前对进 payload 的字符串再洗一道——防别的调用方
    //(workflow/peer 派工路)绕过工具入口带坏字节直灌,账层只认不洗,坏字节
    // 会把整场 spawn 拒成 fail closed。与入口同一份合同(platform::
    // SanitizeExternalText),幂等:入口洗过的合法串这里零成本原样放行。
    // parent_run_id/parent_call_id 是宿主发的 id,照洗是保险,不另外出声。
    const std::string clean_label = platform::SanitizeExternalText(task_label);
    const std::string clean_parent_call_id = platform::SanitizeExternalText(parent_call_id);
    const std::string clean_parent_run_id = platform::SanitizeExternalText(parent_run_id);
    if (clean_label != task_label) {
        platform::LogSink::Instance().Warn(
            "trajectory", "子账 task_label 含 " +
                              std::to_string(platform::CountInvalidUtf8Sites(task_label)) +
                              " 处非法 UTF-8,入账前已消毒(调用方绕过了工具入口的清洗门)");
    }
    // 先把 recorder 落到堆上再让桥引用它——expected 里的值 move 走之后,
    // 引用会悬在 moved-from 壳上(桥的 recorder_ 是裸引用)。
    auto recorder_owner = std::make_unique<trajectory::TrajectoryRecorder>(std::move(*recorder));
    // run.started:父子边界(§3.5/§6.3)——relations 带 parent_run_id 与
    // parent_call_id,正文只有任务标签,不带父会话细账。writer_version/
    // min_reader_version 由 WriteRunStarted 统一落(P0-6 收口,不再手填)。
    nlohmann::json payload = nlohmann::json{{"run_kind", "subagent"},
                                            {"start_reason", "agent_tool_dispatch"}};
    if (!clean_label.empty()) {
        payload["task_ref"] = clean_label;
    }
    trajectory::EventLinks links;
    // 嵌套轨迹边(递归派工单 P1-2):parent_run_id 非空 = 嵌套派工——它的
    // 父亲是派出它的那只子代理自己的 run,不是 main;空串(main 直派)按
    // 从前行为落回本场 main_run_id。
    links.parent_run_id = clean_parent_run_id.empty() ? impl_->main_run_id : clean_parent_run_id;
    if (!clean_parent_call_id.empty()) {
        links.parent_call_id = clean_parent_call_id;
    }
    const auto started = recorder_owner->WriteRunStarted(std::move(payload),
                                                          trajectory::Durability::PowerLoss,
                                                          std::move(links));
    if (started.status != trajectory::RecordReceipt::Status::Committed) {
        const bool io_failure = started.status == trajectory::RecordReceipt::Status::IoFailed;
        // recorder 攥着已开卷的句柄:先放掉再清残留。
        recorder_owner.reset();
        return fail_out("run_started",
                        "trajectory.subagent_run_started: " + started.error_code,
                        started.error_message, /*retryable=*/io_failure);
    }

    TrajectoryTurnBridge::Identity identity;
    identity.provider = "subagent";
    identity.wire = "subagent";
    identity.channel = "subagent";
    auto bridge = std::make_unique<TrajectoryTurnBridge>(*recorder_owner, scope, identity);
    // T1 committed wake:子账 stream 也投(subagents/<run>.jsonl,§14.3 多
    // stream 各自 cursor)。
    if (impl_->telemetry_wake != nullptr) {
        bridge->SetCommitWake(impl_->telemetry_wake,
                              "subagents/" + std::filesystem::path(*stream).filename().generic_string());
    }
    return TrajectorySubagentBridge::OwnV2(
        std::move(recorder_owner), std::move(bridge), impl_->child_terminals);
}

void TrajectorySessionLedger::NoteSubagentStartFailed(const SubagentSpawnFailure& failure,
                                                      const std::string& parent_run_id,
                                                      const std::string& parent_call_id,
                                                      const std::string& turn_id) {
    trajectory::TrajectoryRecorder* recorder = main();
    if (recorder == nullptr) {
        return;  // main 都没了,诊断只能进 io_errors(fail_out 那侧已记)
    }
    // 持有者与 SpawnSubagent 的 relations 同一口径:main 直派(空串)记
    // main_run_id;嵌套派工记派工者自己的 run。
    const std::string owner_run_id =
        parent_run_id.empty() ? impl_->main_run_id : parent_run_id;
    trajectory::RecordRequest request;
    request.kind = trajectory::EventKind::SubagentRunStartFailed;
    request.scope = recorder->base_scope();
    request.scope.actor = trajectory::Actor::Tool;
    request.scope.origin = trajectory::Origin::SubagentTool;
    request.scope.visibility = {Visibility::HostOnly};
    // 子账开张失败是宿主侧诊断事实,不进训练集。
    request.scope.training_policy = trajectory::TrainingPolicy::Exclude;
    request.scope.turn_id = turn_id.empty() ? std::optional<std::string>() : std::optional<std::string>(turn_id);
    request.scope.call_id =
        parent_call_id.empty() ? std::optional<std::string>() : std::optional<std::string>(parent_call_id);
    nlohmann::json payload = nlohmann::json{{"stage", failure.stage},
                                            {"error_code", failure.error_code},
                                            {"parent_run_id", owner_run_id}};
    if (!failure.detail.empty()) {
        // 事件只记稳定码与引用,不抄敏感绝对路径:io 细节里的会话目录
        // 原文换占位符。
        std::string detail = failure.detail;
        if (impl_ != nullptr && impl_->active != nullptr) {
            const std::string session_root =
                platform::PathToUtf8(impl_->active->directory.session_dir());
            const auto pos = detail.find(session_root);
            if (pos != std::string::npos) {
                detail.replace(pos, session_root.size(), "<session_dir>");
            }
        }
        payload["detail"] = std::move(detail);
    }
    if (!parent_call_id.empty()) {
        payload["parent_call_id"] = parent_call_id;
    }
    if (!failure.reserved_run_id.empty()) {
        payload["reserved_run_id"] = failure.reserved_run_id;
    }
    // stream_ref:session 相对引用(subagents/<file>.jsonl),不写绝对路径。
    if (!failure.reserved_run_id.empty() && impl_ != nullptr && impl_->active != nullptr) {
        payload["stream_ref"] = "subagents/" + failure.reserved_run_id + ".jsonl";
    }
    payload["retryable"] = failure.retryable;
    request.payload = std::move(payload);
    const auto receipt = recorder->Record(std::move(request), trajectory::Durability::PowerLoss);
    if (receipt.status != trajectory::RecordReceipt::Status::Committed) {
        const std::string note =
            "subagent.run.start_failed:" + receipt.error_code +
            (receipt.error_message.empty() ? std::string() : " (" + receipt.error_message + ")");
        io_errors_->Append(note);
        platform::LogSink::Instance().Error("trajectory", "子账开张失败事件落不了: " + note);
        return;
    }
    NotifyCommitted_();
}

std::optional<SubagentTerminalReceipt> TrajectorySessionLedger::ChildTerminalReceipt(
    const std::string& agent_run_id) const {
    return impl_->child_terminals->Find(agent_run_id);
}

std::optional<std::string> TrajectorySessionLedger::ChildTerminalHash(const std::string& agent_run_id) const {
    const auto receipt = ChildTerminalReceipt(agent_run_id);
    if (!receipt) return std::nullopt;
    // Legacy projection only: an incomplete finalization has no durable handoff.
    return receipt->durable() ? receipt->terminal->hash : std::string();
}

}  // namespace lubancode::runtime
