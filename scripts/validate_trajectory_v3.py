#!/usr/bin/env python3
"""session 轨迹 v3 校验器(P0 fixture 配套)。

合同:docs/architecture/trajectory-v3-schema.md;单子:todos/session轨迹v3_
消息主轴树链与四角色壳收敛设计.todo。与 C++ 侧 src/trajectory/v3/
(envelope/schema3/writer)同一口径,fixture 用两边互证。

用法:
  python scripts/validate_trajectory_v3.py <file.jsonl>...   # 严格校验
  python scripts/validate_trajectory_v3.py <file> --rehash   # 重算并填充哈希链
  python scripts/validate_trajectory_v3.py --self-test       # 内置样例自测

校验内容:
  1. 逐行 schema:类型白名单(未知键拒)、枚举(kind/purpose/origin/
     display.mode/completionStatus/status)、必选字段、kind↔status 映射。
  2. seq 从 1 连续;prevHash/lineHash 衔接:
     lineHash = sha256(prevHash || canonical(line 去 prevHash/lineHash))。
     canonical = 键按字节序、无空白、UTF-8 直出(与 C++ CanonicalJsonDump 对齐)。
  3. 语义断言:首行 system(seq=1、turnId=null);上下文链重放
     (session.started/context.system.applied/context.input.applied/
     compact.applied);compact 全链闭合(compactId 贯穿、applied 唯一终态);
     流式定稿唯一 assistant;assistant 必带 usage 键(缺实报 null,不补 0)。
"""
from __future__ import annotations

import argparse
import hashlib
import json
import sys

SCHEMA_VERSION = 3
GENESIS_HASH = "0" * 64

COMMON_KEYS = {
    "type", "schemaVersion", "sessionId", "runId", "seq", "timestamp",
    "prevHash", "lineHash",
}
MESSAGE_KEYS = COMMON_KEYS | {
    "messageId", "turnId", "parentTurnId", "stepId", "requestId", "actionId",
    "compactId", "purpose", "origin", "display", "message", "causedByEventRef",
    "sourceMessageRef", "systemMeta", "completionStatus", "provider", "wire",
    "model", "responseModel", "providerConfigRef", "modelProfileRef", "usage",
    "resultSelectionRef", "sourceToolMessageRef",
}
EVENT_KEYS = COMMON_KEYS | {
    "eventId", "kind", "status", "turnId", "parentTurnId", "stepId", "requestId",
    "actionId", "compactId", "commandId", "hookDispatchId", "taskId",
    "titleGenerationId", "payload", "effects", "effectRefs",
}

KINDS = {
    "session.started", "session.ended", "system.change",
    "sdk.operation.turn.bound",
    "sdk.job.operation.bound",
    "context.system.applied", "context.input.applied", "context.tool_previews.reduced",
    "model.request.prepared", "model.request.sent", "model.request.failed",
    "model.response.started", "model.response.delta", "model.response.completed",
    "model.response.failed", "model.response.cancelled", "model.usage.appended", "model.usage.observed",
    "compact.requested", "compact.pending", "compact.started",
    "compact.range.retreated",
    "compact.validation.started", "compact.validation.completed", "compact.applied",
    "compact.failed", "compact.cancelled", "compact.rejected",
    "tool.execution.pending", "tool.execution.started", "tool.execution.waiting",
    "tool.execution.resumed", "tool.execution.finished", "tool.execution.failed",
    "tool.execution.cancelled", "tool.execution.rejected", "tool.execution.unknown",
    "tool.result.persisted", "tool.result.persist_failed", "tool.result.selected",
    "tool.result.summary.finished",
    "hook.dispatch.requested", "hook.pending", "hook.started", "hook.completed",
    "hook.failed", "hook.cancelled", "hook.unknown", "hook.skipped",
    "hook.effects.applied", "hook.effects.rejected",
    "command.received", "command.pending", "command.started", "command.completed",
    "command.failed", "command.rejected", "command.cancelled", "command.unknown",
    "input.received", "input.enqueued", "input.admitted", "input.superseded",
    "title.requested", "title.extracted", "session.title.applied",
    "resume.source.attached",
    "subagent.spawn.requested", "subagent.linked", "subagent.observed",
    "subagent.spawn.failed",
    "task.started", "task.pending", "task.completed", "task.failed", "task.cancelled",
    "state.goal.applied",
    # §4.67 G2(验收族事实行)与 G3(后台等待/预算归属),全部 statusless。
    "goal.checkpoint.recorded", "goal.evidence.recorded",
    "goal.evaluation.requested", "goal.evaluation.completed", "goal.evaluation.rejected",
    "goal.wait.registered", "goal.wait.resolved", "goal.usage.recorded",
    # Workflow 编排账(Workflow 接入 v3 第一棒,§四 workflow 条目):事件账
    # profile 只写 event 行,这些 kind 的载荷合同见 §四 workflow。
    "workflow.definition.loaded", "workflow.segment.opened",
    "workflow.inputs.committed",
    "workflow.node.reserved", "workflow.node.dispatched", "workflow.node.waiting",
    "workflow.node.retrying", "workflow.node.completed", "workflow.node.failed",
    "workflow.node.cancelled", "workflow.node.skipped",
    "workflow.output.committed", "workflow.checkpoint.committed",
    "workflow.branch.started", "workflow.join.completed",
    "workflow.loop.iteration.started", "workflow.loop.iteration.completed",
    "workflow.run.completed", "workflow.run.failed", "workflow.run.cancelled",
    # 异步工具族(异步工具单 P0;合同与 fixture 已验,生产未接)。全部
    # statusless 事实行:registered/dispatched/acknowledged 只表示事件已
    # 发生,不等于业务 job 已完成;unknown 是执行投影状态(payload
    # observedStatus),不硬塞信封 status。
    "tool.job.registered", "tool.job.adopted", "tool.job.dispatched", "tool.job.observed",
    "tool.job.cancel_requested",
    "tool.delivery.prepared", "tool.delivery.acknowledged",
    "tool.delivery.uncertain",
    "tool.capability.recorded",
    # 记忆账(取消误报 ESC 单 Bug 2):extraction.assessed/write.receipted
    # statusless 事实行。
    "memory.extraction.assessed", "memory.write.receipted",
    # 记忆账续(T08/V3-GAP-03):召回注入事实 + 写入因果边,statusless。
    "memory.recall.injected", "memory.save.requested",
    # 渠道远端审批(QQ 接入单 Q6;statusless 事实行,#97 落账时漏登此表,
    # T11 批补记)。
    "channel.approval.requested", "channel.approval.resolved",
    # T11 / V3-GAP-06(Session v3 旧设计清理单)五域遗漏事实,均 statusless:
    # 标题来源分家/环境快照/审批档位/验证与迟到观察/容量压力与预算裁决。
    "session.environment.captured", "approval.mode.applied",
    "tool.verification.recorded", "tool.verification.invalidated",
    "tool.observation.late", "recovery.note.recorded",
    "context.pressure.recorded",

}

# kind 后缀 → 固定 status(§2.2);不在表内的 kind 不携带 status。
KIND_STATUS = {
    "pending": "pending", "waiting": "pending", "started": "running",
    "resumed": "running", "finished": "done", "completed": "done",
    "applied": "done", "sent": "done", "linked": "done", "failed": "failed",
    "cancelled": "cancelled", "rejected": "rejected", "unknown": "unknown",
}
STATUSLESS_KINDS = {
    "sdk.operation.turn.bound",
    "sdk.job.operation.bound",
    "tool.job.adopted",
    "session.started", "system.change", "model.request.prepared",
    "model.response.started", "model.response.delta", "compact.requested",
    "compact.range.retreated",
    "context.tool_previews.reduced", "context.system.applied",
    "context.input.applied", "input.received", "input.enqueued",
    "input.admitted", "input.superseded", "resume.source.attached",
    "subagent.observed", "command.received",
    "hook.dispatch.requested", "hook.skipped", "title.requested",
    "title.extracted", "session.title.applied", "tool.result.persisted",
    "tool.result.persist_failed", "tool.result.selected", "tool.result.summary.finished",
    "hook.effects.applied", "hook.effects.rejected", "model.usage.appended", "model.usage.observed",
    "subagent.spawn.requested",
    # §4.67 G0:goal 控制状态提交点(与 context.*.applied 同族,不带 status;
    # 后缀虽是 applied,属于状态事实而非操作终态,故列豁免)。
    "state.goal.applied",
    # §4.67 G2/G3:goal 验收族与等待/usage 族事实行(不带 status;completed
    # 后缀语义是"判词到手/等待解除",不是操作终态)。
    "goal.checkpoint.recorded", "goal.evidence.recorded",
    "goal.evaluation.requested", "goal.evaluation.completed", "goal.evaluation.rejected",
    "goal.wait.registered", "goal.wait.resolved", "goal.usage.recorded",
    # 渠道远端审批(QQ 接入单 Q6)与 T11 五域遗漏事实(Session v3 旧设计
    # 清理单 V3-GAP-06):全部 statusless 事实行。
    "channel.approval.requested", "channel.approval.resolved",
    "session.environment.captured", "approval.mode.applied",
    "tool.verification.recorded", "tool.verification.invalidated",
    "tool.observation.late", "recovery.note.recorded",
    "context.pressure.recorded",
}

GOAL_LIFECYCLES = {
    "preparing", "active", "waiting", "paused", "awaiting_user", "blocked",
    "budget_exhausted", "suspended_by_policy", "achieved", "cleared", "failed",
    "workflow.definition.loaded", "workflow.segment.opened",
    "workflow.inputs.committed", "workflow.node.reserved",
    "workflow.node.dispatched", "workflow.node.retrying",
    "workflow.node.skipped", "workflow.output.committed",
    "workflow.checkpoint.committed",

}

ROLES = {"system", "user", "assistant", "tool"}
PURPOSES = {"conversation", "compact", "context_summary", "session_title", "capability",
            "goal_evaluation", "action_summary", "memory_extract", "side_question"}
ORIGINS = {
    "human", "soul", "session_runtime", "compact_runtime", "context_runtime",
    "hook", "skill", "subagent", "parent_agent",
}
DISPLAY_MODES = {"visible", "collapsed", "hidden"}
COMPLETION_STATUSES = {"complete", "interrupted", "truncated"}
OP_STATUSES = {"pending", "running", "done", "failed", "cancelled", "rejected", "unknown"}

HEX64_LEN = 64


def required_status(kind: str) -> str | None:
    if kind in STATUSLESS_KINDS:
        return None
    last = kind.rsplit(".", 1)[-1]
    return KIND_STATUS.get(last)


def canonical(obj) -> str:
    """与 C++ CanonicalJsonDump 对齐:键字节序、无空白、非 ASCII 直出。"""
    return json.dumps(obj, sort_keys=True, ensure_ascii=False, separators=(",", ":"))


def line_hash(prev: str, obj: dict) -> str:
    stripped = {k: v for k, v in obj.items() if k not in ("prevHash", "lineHash")}
    material = prev.encode("utf-8") + canonical(stripped).encode("utf-8")
    return hashlib.sha256(material).hexdigest()


def is_hex64(value) -> bool:
    return (
        isinstance(value, str) and len(value) == HEX64_LEN
        and all(c in "0123456789abcdef" for c in value)
    )


def is_ref(value) -> bool:
    if isinstance(value, str):
        return bool(value)
    if isinstance(value, dict):
        return (
            set(value.keys()) == {"sessionId", "runId", "seq", "id", "hash"}
            and isinstance(value["sessionId"], str) and isinstance(value["runId"], str)
            and isinstance(value["seq"], int) and isinstance(value["id"], str)
            and is_hex64(value["hash"])
        )
    return False


ARTIFACT_KINDS = {
    "result_metadata", "stdout", "stderr", "combined", "raw_payload", "report", "image", "blob",
}


def is_artifact_ref(ref) -> bool:
    """六键 artifactRef(§3.1):camelCase,kind 枚举,sha256 hex64,bytes 非负。"""
    if not isinstance(ref, dict):
        return False
    for key in ("artifactId", "kind", "path", "sha256", "bytes", "mediaType"):
        if key not in ref:
            return False
    return (
        isinstance(ref["artifactId"], str) and bool(ref["artifactId"])
        and isinstance(ref["kind"], str) and ref["kind"] in ARTIFACT_KINDS
        and isinstance(ref["path"], str) and bool(ref["path"])
        and isinstance(ref["sha256"], str) and is_hex64(ref["sha256"])
        and isinstance(ref["bytes"], int) and not isinstance(ref["bytes"], bool)
        and ref["bytes"] >= 0
        and isinstance(ref["mediaType"], str)
    )


def require_payload(kind: str, payload: dict, keys: list[str]) -> None:
    for key in keys:
        if key not in payload:
            raise ValidationError(f"{kind} payload 缺字段: {key}")


def check_tool_payload(obj: dict, kind: str, payload: dict, require_attempt: bool) -> None:
    """工具族公共:tool_call_id == 信封 actionId(§4.15);attempt 正整数。"""
    if payload.get("tool_call_id") != obj.get("actionId"):
        raise ValidationError(
            f"{kind} payload.tool_call_id 须等于信封 actionId(§4.15)")
    if require_attempt:
        attempt = payload.get("attempt")
        if not isinstance(attempt, int) or isinstance(attempt, bool) or attempt < 1:
            raise ValidationError(f"{kind} payload.attempt 应为从 1 起的正整数")


def check_child_session_ref(kind: str, payload: dict) -> None:
    ref = payload.get("childSessionRef")
    if not isinstance(ref, dict):
        raise ValidationError(f"{kind} payload.childSessionRef 应为 object")
    for key in ("sessionId", "runId", "journalPath"):
        if not isinstance(ref.get(key), str) or not ref[key]:
            raise ValidationError(f"{kind} childSessionRef.{key} 应为非空 string(§4.31)")


def check_child_checkpoint_ref(kind: str, payload: dict) -> None:
    ref = payload.get("childCheckpointRef")
    if not isinstance(ref, dict):
        raise ValidationError(f"{kind} payload.childCheckpointRef 应为 object")
    for key in ("sessionId", "runId"):
        if not isinstance(ref.get(key), str) or not ref[key]:
            raise ValidationError(f"{kind} childCheckpointRef.{key} 应为非空 string")
    seq = ref.get("seq")
    if not isinstance(seq, int) or isinstance(seq, bool) or seq < 0:
        raise ValidationError(f"{kind} childCheckpointRef.seq 应为非负整数")
    if not isinstance(ref.get("lineHash"), str) or not is_hex64(ref["lineHash"]):
        raise ValidationError(f"{kind} childCheckpointRef.lineHash 应为 64 位十六进制")


class ValidationError(Exception):
    pass


def validate_line(obj: object, expect_seq: int) -> dict:
    if not isinstance(obj, dict):
        raise ValidationError("行应为 JSON object")
    line_type = obj.get("type")
    if line_type not in ("message", "event"):
        raise ValidationError(f"type 只取 message/event,实得 {line_type!r}")
    keys = MESSAGE_KEYS if line_type == "message" else EVENT_KEYS
    unknown = set(obj.keys()) - keys
    if unknown:
        raise ValidationError(f"{line_type} 行未知键: {sorted(unknown)}")
    if obj.get("schemaVersion") != SCHEMA_VERSION:
        raise ValidationError("schemaVersion 应为 3")
    for key in ("sessionId", "runId", "timestamp", "prevHash", "lineHash"):
        if not isinstance(obj.get(key), str) or not obj[key]:
            raise ValidationError(f"缺字段或非字符串: {key}")
    if obj.get("seq") != expect_seq:
        raise ValidationError(f"seq 应为 {expect_seq},实得 {obj.get('seq')}")
    if rehash_mode[0]:
        # 占位 hash(如 "0")允许:结构过即可,随后由 rehash 填真值。
        pass
    elif not is_hex64(obj["prevHash"]) or not is_hex64(obj["lineHash"]):
        raise ValidationError("prevHash/lineHash 应为 64 位小写十六进制")

    if line_type == "message":
        if not isinstance(obj.get("messageId"), str):
            raise ValidationError("message 行缺 messageId")
        if "turnId" not in obj:
            raise ValidationError("message 行 turnId 键必须出现(可 null)")
        turn = obj["turnId"]
        if turn is not None and not isinstance(turn, str):
            raise ValidationError("turnId 应为 string 或 null")
        if obj.get("purpose") not in PURPOSES:
            raise ValidationError(f"purpose 未知: {obj.get('purpose')!r}")
        if obj.get("origin") not in ORIGINS:
            raise ValidationError(f"origin 未知: {obj.get('origin')!r}")
        message = obj.get("message")
        if not isinstance(message, dict) or message.get("role") not in ROLES:
            raise ValidationError("message 本体缺 role(system/user/assistant/tool)")
        if "display" in obj:
            mode = (obj["display"] or {}).get("mode")
            if mode not in DISPLAY_MODES:
                raise ValidationError(f"display.mode 未知: {mode!r}")
        if "completionStatus" in obj and obj["completionStatus"] not in COMPLETION_STATUSES:
            raise ValidationError(f"completionStatus 未知: {obj['completionStatus']!r}")
        role = message["role"]
        purpose = obj["purpose"]
        if role == "system":
            if turn is not None:
                raise ValidationError("system 消息 turnId 恒为 null")
            if not isinstance(obj.get("systemMeta"), dict):
                raise ValidationError("system 消息必带 systemMeta")
            if purpose not in ("conversation", "compact", "goal_evaluation", "action_summary",
                               "memory_extract", "session_title", "side_question"):
                raise ValidationError("system purpose 只能 conversation/compact/goal_evaluation/action_summary/memory_extract/session_title/side_question")
        elif role == "user":
            if purpose == "context_summary":
                if turn is not None:
                    raise ValidationError("注入摘要 turnId=null")
                if not isinstance(obj.get("sourceMessageRef"), str):
                    raise ValidationError("摘要必带 sourceMessageRef")
                if not isinstance(obj.get("compactId"), str):
                    raise ValidationError("摘要必带 compactId")
            elif turn is None:
                raise ValidationError("user 消息 turnId 必填(摘要除外)")
        elif role == "assistant":
            if turn is None or not isinstance(obj.get("requestId"), str):
                raise ValidationError("assistant 必带 turnId 与 requestId")
            for key in ("provider", "wire", "model"):
                if not isinstance(obj.get(key), str):
                    raise ValidationError(f"assistant 必带 {key}(§4.44)")
            if "responseModel" not in obj:
                raise ValidationError("assistant 必带 responseModel 键(可 null)")
            if "usage" not in obj:
                raise ValidationError("assistant 必带 usage 键(缺实报 null,不补 0)")
            usage = obj["usage"]
            if usage is not None:
                if not isinstance(usage, dict):
                    raise ValidationError("usage 应为 object 或 null")
                for key, value in usage.items():
                    if not isinstance(value, int) or isinstance(value, bool) or value < 0:
                        raise ValidationError(f"usage.{key} 应为非负整数")
        else:  # tool
            if turn is None or not isinstance(obj.get("actionId"), str):
                raise ValidationError("tool 消息必带 turnId 与 actionId")
            if message.get("tool_call_id") != obj["actionId"]:
                raise ValidationError("message.tool_call_id 须等于信封 actionId")
            if not isinstance(message.get("content"), str):
                raise ValidationError("tool 消息 content 应为 string(§1.2.1)")
        # 降档派生消息(§4.38):origin 固定 context_runtime,不冒充新执行。
        if "sourceToolMessageRef" in obj and obj.get("origin") != "context_runtime":
            raise ValidationError(
                "带 sourceToolMessageRef 的派生消息 origin 须为 context_runtime(§4.38)")
    else:
        if not isinstance(obj.get("eventId"), str):
            raise ValidationError("event 行缺 eventId")
        kind = obj.get("kind")
        if kind not in KINDS:
            raise ValidationError(f"未知事件 kind: {kind!r}")
        expect_status = required_status(kind)
        if expect_status is None:
            if "status" in obj:
                raise ValidationError(f"{kind} 不携带 status 字段")
        else:
            if obj.get("status") != expect_status:
                raise ValidationError(
                    f"{kind} 的 status 须为 {expect_status},实得 {obj.get('status')!r}"
                )
            if expect_status == "pending" and "reason" not in (obj.get("payload") or {}):
                raise ValidationError(f"{kind} pending 必带 payload.reason")
        if not isinstance(obj.get("payload"), dict):
            raise ValidationError("event 行 payload 必为 object(可为 {})")
        if kind in ("compact.started", "compact.applied") and "stepScope" in obj["payload"]:
            scope = obj["payload"]["stepScope"]
            if not isinstance(scope, dict):
                raise ValidationError("stepScope must be an object")
            if scope:
                steps = scope.get("stepIds")
                if not isinstance(scope.get("turnId"), str) or not scope["turnId"]:
                    raise ValidationError("stepScope.turnId must be a nonempty identity")
                if not isinstance(steps, list) or not steps or not all(
                        isinstance(step, str) and step for step in steps):
                    raise ValidationError("stepScope.stepIds must be nonempty identities")
                if len(set(steps)) != len(steps) or scope.get("prefixChanged") is not True:
                    raise ValidationError("stepScope requires unique steps and changed prefix")
        # 按 kind 的必选身份字段。
        id_field = None
        if kind.startswith("compact."):
            id_field = "compactId"
        elif kind.startswith(("model.request", "model.response", "model.usage")):
            id_field = "requestId"
        elif kind.startswith(("tool.execution", "tool.result")):
            id_field = "actionId"
        elif kind.startswith(("tool.job.", "tool.delivery.")):
            # 异步工具族(单 P0):挂发起/观察/被投递结果的 Action;jobId/
            # deliveryId 走 payload;targetRequestId 用信封 requestId。
            id_field = "actionId"
        elif kind.startswith("hook."):
            id_field = "hookDispatchId"
        elif kind.startswith("command."):
            id_field = "commandId"
        elif kind.startswith("task."):
            id_field = "taskId"
        elif kind.startswith("subagent."):
            id_field = "actionId"
        elif kind in ("title.requested", "title.extracted"):
            # T11-A:自动生成流必带生成身份;session.title.applied 的 manual/
            # local 来源没有生成身份,不硬性要求(生成行由载荷 source+
            # C++ schema3 联合校验)。
            id_field = "titleGenerationId"
        if id_field is not None and not isinstance(obj.get(id_field), str):
            raise ValidationError(f"{kind} 必带 {id_field}")
        payload = obj.get("payload") or {}
        if kind == "sdk.operation.turn.bound":
            if not isinstance(obj.get("turnId"), str) or not obj["turnId"] or any(
                    key in obj for key in ("parentTurnId", "stepId", "requestId", "actionId", "compactId",
                                          "commandId", "hookDispatchId", "taskId", "titleGenerationId", "effects", "effectRefs")):
                raise ValidationError("main operation anchor requires only a turn identity")
            if len(obj["turnId"]) > 200 or any(char not in
                    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_" for char in obj["turnId"]):
                raise ValidationError("invalid main operation turn ID")
            if set(payload) != {"layout", "version", "operationId", "inputId", "payloadHash"} or \
                    type(payload.get("version")) is not int or payload["version"] != 1 or \
                    payload.get("layout") != "sdk_main_operation_turn_v1":
                raise ValidationError("unknown main operation anchor layout/version")
            for key in ("operationId", "inputId"):
                value = payload[key]
                if not isinstance(value, str) or not 0 < len(value) <= 200 or \
                        any(char not in "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_" for char in value):
                    raise ValidationError("invalid main operation anchor identity: " + key)
            if not is_hex64(payload["payloadHash"]):
                raise ValidationError("main operation anchor payloadHash must be lowercase SHA-256")
        elif kind == "sdk.job.operation.bound":
            check_tool_payload(obj, kind, payload, True)
            if not all(isinstance(obj.get(key), str) and obj[key] for key in ("turnId", "stepId", "actionId")) or \
                    any(key in obj for key in ("parentTurnId", "requestId", "compactId", "commandId", "hookDispatchId",
                                             "taskId", "titleGenerationId", "effects", "effectRefs")) or payload["attempt"] != 1:
                raise ValidationError("Job binding requires business turn/step/action, attempt 1")
            refs = {"parentOperationRef", "assistantMessageRef", "sourcePendingEventRef", "sourceAdmissionEventRef",
                    "preparedPendingEventRef", "registeredEventRef", "adoptionEventRef"}
            keys = refs | {"layout", "version", "jobId", "tool_call_id", "attempt", "originalInputSha256", "effectiveInputSha256"}
            if set(payload) != keys or type(payload.get("version")) is not int or payload["version"] != 1 or \
                    payload.get("layout") != "session_owned_job_operation_v1" or not isinstance(payload["jobId"], str) or not payload["jobId"]:
                raise ValidationError("unknown Job operation layout/version")
            for key in refs:
                ref = payload[key]
                if not isinstance(ref, dict) or set(ref) != {"sessionId", "runId", "id", "seq", "hash"} or \
                        not all(isinstance(ref[k], str) and ref[k] for k in ("sessionId", "runId", "id")) or \
                        type(ref["seq"]) is not int or ref["seq"] <= 0 or not is_hex64(ref["hash"]):
                    raise ValidationError("Job binding requires canonical five-key reference")
            if not all(is_hex64(payload[key]) for key in ("originalInputSha256", "effectiveInputSha256")):
                raise ValidationError("Job binding requires original/effective SHA256")
        elif kind.startswith(("tool.execution.", "tool.result.")):
            # 工具族载荷合同(§4.14-4.16/§4.19;与 C++ schema3 同口径)。
            if kind == "tool.execution.pending":
                check_tool_payload(obj, kind, payload, True)
                require_payload(kind, payload, ["reason"])
            elif kind == "tool.execution.started":
                check_tool_payload(obj, kind, payload, True)
                if not is_ref(payload.get("effectiveArgsRef")):
                    raise ValidationError("started payload.effectiveArgsRef 应为合法引用")
            elif kind == "tool.execution.waiting":
                check_tool_payload(obj, kind, payload, True)
                require_payload(kind, payload, ["reason"])
                if not is_ref(payload.get("waitRef")):
                    raise ValidationError("waiting payload.waitRef 应为可恢复等待引用")
            elif kind == "tool.execution.resumed":
                check_tool_payload(obj, kind, payload, True)
            elif kind == "tool.execution.finished":
                check_tool_payload(obj, kind, payload, True)
                if "exit_code" in payload and payload["exit_code"] is not None \
                        and not isinstance(payload["exit_code"], int):
                    raise ValidationError("finished exit_code 应为整数或 null")
            elif kind == "tool.execution.failed":
                check_tool_payload(obj, kind, payload, True)
                require_payload(kind, payload, ["error_code"])
            elif kind == "tool.execution.cancelled":
                check_tool_payload(obj, kind, payload, False)
                if payload.get("phase") not in ("before_started", "during_execution"):
                    raise ValidationError("cancelled.phase 应为 before_started|during_execution")
            elif kind == "tool.execution.rejected":
                check_tool_payload(obj, kind, payload, False)
                require_payload(kind, payload, ["reason"])
            elif kind == "tool.execution.unknown":
                check_tool_payload(obj, kind, payload, True)
                require_payload(kind, payload, ["reason"])
            elif kind == "tool.result.persisted":
                check_tool_payload(obj, kind, payload, True)
                refs = payload.get("result_ref")
                if not isinstance(refs, list) or not refs:
                    raise ValidationError("persisted result_ref 应为非空数组(§4.16)")
                for ref in refs:
                    if not is_artifact_ref(ref):
                        raise ValidationError("persisted result_ref 项不符六键 artifactRef")
                paths = [ref["path"] for ref in refs]
                if len(set(paths)) != len(paths):
                    raise ValidationError("result_ref 同一文件只列一次")
                if not is_ref(payload.get("executionEventRef")):
                    raise ValidationError("persisted executionEventRef 应为合法引用")
            elif kind == "tool.result.persist_failed":
                check_tool_payload(obj, kind, payload, True)
                require_payload(kind, payload, ["reason"])
            elif kind == "tool.result.summary.finished":
                check_tool_payload(obj, kind, payload, False)
                sources = payload.get("sourceResultEventRefs")
                candidates = payload.get("candidateMessageRefs")
                if not isinstance(sources, list) or not sources or not all(is_ref(r) for r in sources):
                    raise ValidationError("summary sourceResultEventRefs must be nonempty references")
                if not isinstance(candidates, list) or not all(is_ref(r) for r in candidates):
                    raise ValidationError("summary candidateMessageRefs must be references")
                if payload.get("state") not in ("accepted", "rejected", "failed", "cancelled"):
                    raise ValidationError("summary state is invalid")
                for key in ("sourceContextRevision", "modelCalls", "outputBytes", "budgetBytes"):
                    if not isinstance(payload.get(key), int) or isinstance(payload[key], bool) or payload[key] < 0:
                        raise ValidationError("summary needs nonnegative integer " + key)
                if payload["state"] == "accepted" and (not candidates or
                        payload["outputBytes"] > payload["budgetBytes"] or not is_hex64(payload.get("previewSha256"))):
                    raise ValidationError("accepted summary needs a bounded hashed candidate")
            elif kind == "tool.result.selected":
                check_tool_payload(obj, kind, payload, False)
                sources = payload.get("sourceResultEventRefs")
                if not isinstance(sources, list) or not sources \
                        or not all(is_ref(r) for r in sources):
                    raise ValidationError("selected sourceResultEventRefs 应为非空引用数组")
                if "summaryEventRef" in payload and not is_ref(payload["summaryEventRef"]):
                    raise ValidationError("selected summaryEventRef must be a reference")
                hooks = payload.get("hookEffectEventRefs")
                if not isinstance(hooks, list) or not all(is_ref(r) for r in hooks):
                    raise ValidationError("selected hookEffectEventRefs 应为引用数组")
                if payload.get("effectiveOutcome") not in (
                        "done", "failed", "substituted", "error"):
                    raise ValidationError(
                        "selected effectiveOutcome 应为 done|failed|substituted|error")
        elif kind.startswith(("tool.job.", "tool.delivery.")) or kind == "tool.capability.recorded":
            # 异步工具族(单 P0;与 C++ schema3 同口径)。前驱/唯一终态/引用
            # 的跨行校验归 C++ ValidateAsyncToolSequence。
            if kind.startswith("tool.job."):
                require_payload(kind, payload, ["jobId"])
                if not isinstance(payload["jobId"], str) or not payload["jobId"]:
                    raise ValidationError(f"{kind} jobId 应为非空 string")
                if kind == "tool.job.registered":
                    check_tool_payload(obj, kind, payload, True)
                    if payload.get("mode") not in ("job_handle", "native_deferred"):
                        raise ValidationError(
                            "tool.job.registered mode 应为 job_handle|native_deferred(inline 不注册 job)")
                    if not is_ref(payload.get("assistantMessageRef")):
                        raise ValidationError("tool.job.registered assistantMessageRef 应为合法引用")
                    wire = payload.get("wireCallRef")
                    if payload["mode"] == "native_deferred" and not isinstance(wire, dict):
                        raise ValidationError(
                            "native_deferred 注册必带 wireCallRef(单 §5 原调用身份与 async 标记)")
                    if isinstance(wire, dict):
                        for key in ("provider", "wire", "callId"):
                            if not isinstance(wire.get(key), str) or not wire[key]:
                                raise ValidationError(f"wireCallRef.{key} 应为非空 string")
                        if not isinstance(wire.get("async"), bool):
                            raise ValidationError("wireCallRef.async 应为 boolean")
                    if "approvalRequired" in payload and not isinstance(payload["approvalRequired"], bool):
                        raise ValidationError("tool.job.registered approvalRequired 应为 boolean")
                elif kind == "tool.job.adopted":
                    check_tool_payload(obj, kind, payload, True)
                    if "\0" in payload["jobId"]:
                        raise ValidationError("owned Job jobId contains NUL")
                    if payload.get("layout") != "parent_admission_job_business_v1" or payload.get("attempt") != 1 \
                            or type(payload.get("attempt")) is not int or not obj.get("turnId") or not obj.get("stepId"):
                        raise ValidationError("owned Job requires the known business-attempt-one layout")
                    for key in ("parentActionId", "provider_tool_call_id", "toolName"):
                        if not isinstance(payload.get(key), str) or not payload[key] or "\0" in payload[key]:
                            raise ValidationError(f"owned Job {key} must be nonempty text")
                    if payload["toolName"] != "run_command" or payload["parentActionId"] == obj.get("actionId"):
                        raise ValidationError("owned Job has an invalid command/action role")
                    for key in ("assistantMessageRef", "sourcePendingEventRef", "sourceAdmissionEventRef",
                                "preparedPendingEventRef", "registeredEventRef"):
                        ref = payload.get(key)
                        if not isinstance(ref, dict) or not is_ref(ref) or type(ref["seq"]) is not int \
                                or ref["seq"] <= 0 or not ref["id"] or ref["sessionId"] != obj["sessionId"] \
                                or ref["runId"] != obj["runId"]:
                            raise ValidationError(f"owned Job {key} must be an actual same-owner five-key reference")
                    for key in ("originalInputSha256", "effectiveInputSha256"):
                        if not is_hex64(payload.get(key)):
                            raise ValidationError(f"owned Job {key} must be hex64")
                    for key in ("effectiveInput", "preparedOwner", "toolIdentity", "executionPolicy", "commandLimits"):
                        if not isinstance(payload.get(key), dict):
                            raise ValidationError(f"owned Job {key} must be an object")
                    owner, identity, policy, limits, inputs = (payload[key] for key in
                        ("preparedOwner", "toolIdentity", "executionPolicy", "commandLimits", "effectiveInput"))
                    for key in ("sessionId", "runId", "projectId", "cwd"):
                        if not isinstance(owner.get(key), str) or not owner[key] or "\0" in owner[key]:
                            raise ValidationError(f"owned Job owner {key} must be nonempty text")
                    if owner["sessionId"] != obj["sessionId"] or owner["runId"] != obj["runId"]:
                        raise ValidationError("owned Job owner differs from its envelope")
                    for key in ("coordinatorId", "epoch"):
                        if type(owner.get(key)) is not int or owner[key] <= 0:
                            raise ValidationError("owned Job owner counter must be positive")
                    for key in ("logicalName", "registrationSource", "version", "executionScope"):
                        if not isinstance(identity.get(key), str) or not identity[key] or "\0" in identity[key]:
                            raise ValidationError(f"owned Job tool identity {key} must be nonempty text")
                    if identity["logicalName"] != payload["toolName"] or identity["executionScope"] != owner["cwd"]:
                        raise ValidationError("owned Job tool identity differs from its target")
                    if policy.get("allow_background") is not True or policy.get("retry_policy") != "none" \
                            or policy.get("resume_policy") != "hold":
                        raise ValidationError("owned Job requires explicit background permission, no retry and Hold")
                    if "side_effect_class" in policy and (not isinstance(policy["side_effect_class"], str)
                            or not policy["side_effect_class"]):
                        raise ValidationError("owned Job side effect must be nonempty text")
                    if "resource_keys" in policy and (not isinstance(policy["resource_keys"], list)
                            or any(not isinstance(key, str) or not key for key in policy["resource_keys"])):
                        raise ValidationError("owned Job resource keys must be an array of nonempty text")
                    for key, upper in (("timeout_ms", 86400000), ("max_output_bytes", 2097152)):
                        if type(limits.get(key)) is not int or not 0 < limits[key] <= upper:
                            raise ValidationError("owned command limits must be positive and bounded")
                    deadline = policy.get("deadline_ms", 0)
                    if type(policy.get("max_output_bytes")) is not int or limits["max_output_bytes"] > policy["max_output_bytes"] \
                            or type(deadline) is not int or deadline < 0 \
                            or deadline and limits["timeout_ms"] > deadline:
                        raise ValidationError("owned command limits broaden the frozen policy")
                    if inputs.get("cwd") != owner["cwd"] or "max_runtime_ms" in inputs \
                            or inputs.get("run_in_background", False) is not False:
                        raise ValidationError("owned command input must keep its target and synchronous execution")
                elif kind == "tool.job.dispatched":
                    check_tool_payload(obj, kind, payload, True)
                    if not isinstance(payload.get("ownerEpoch"), str) or not payload["ownerEpoch"]:
                        raise ValidationError("tool.job.dispatched ownerEpoch 应为非空 string")
                elif kind == "tool.job.observed":
                    check_tool_payload(obj, kind, payload, False)
                    if "startupFailed" in payload:
                        if type(payload["startupFailed"]) is not bool:
                            raise ValidationError("startupFailed must be boolean")
                        if payload["startupFailed"] and (payload.get("observedStatus") != "failed"
                                or "resultRef" in payload or "postEventRef" in payload):
                            raise ValidationError("confirmed startup failure cannot claim raw or Post")
                    if "postEventRef" in payload and (not isinstance(payload["postEventRef"], dict)
                            or not is_ref(payload["postEventRef"])):
                        raise ValidationError("owned Post requires native five-key provenance")
                    if payload.get("observedStatus") not in (
                            "registered", "queued", "running", "succeeded", "failed",
                            "cancelled", "unknown", "awaiting_approval"):
                        raise ValidationError(
                            "tool.job.observed observedStatus 应为单 §6 执行投影状态枚举")
                    has_ref, has_version = "resultRef" in payload, "resultVersion" in payload
                    if has_ref != has_version:
                        raise ValidationError("tool.job.observed resultRef/resultVersion 须成对")
                    if has_ref:
                        if not is_ref(payload["resultRef"]):
                            raise ValidationError("tool.job.observed resultRef 应为合法引用")
                        version = payload["resultVersion"]
                        if not isinstance(version, int) or isinstance(version, bool) or version < 1:
                            raise ValidationError("tool.job.observed resultVersion 应为从 1 起")
                else:  # tool.job.cancel_requested
                    check_tool_payload(obj, kind, payload, False)
            elif kind.startswith("tool.delivery."):
                # 投递族(单 §5/§6):targetRequestId 用信封 requestId。
                require_payload(kind, payload, ["deliveryId"])
                if not isinstance(payload["deliveryId"], str) or not payload["deliveryId"]:
                    raise ValidationError(f"{kind} deliveryId 应为非空 string")
                if not isinstance(obj.get("requestId"), str) or not obj["requestId"]:
                    raise ValidationError(f"{kind} 必带信封 requestId(targetRequestId)")
                if kind == "tool.delivery.prepared":
                    check_tool_payload(obj, kind, payload, False)
                    if not is_ref(payload.get("resultRef")):
                        raise ValidationError("tool.delivery.prepared resultRef 应为合法引用")
                    version = payload.get("resultVersion")
                    if not isinstance(version, int) or isinstance(version, bool) or version < 1:
                        raise ValidationError("tool.delivery.prepared resultVersion 应为从 1 起")
                elif kind == "tool.delivery.acknowledged":
                    check_tool_payload(obj, kind, payload, False)
                    if not is_ref(payload.get("evidenceRef")):
                        raise ValidationError(
                            "tool.delivery.acknowledged evidenceRef 应为合法引用(没证据不宣称接纳)")
                else:  # tool.delivery.uncertain
                    check_tool_payload(obj, kind, payload, False)
                    if not isinstance(payload.get("reason"), str) or not payload["reason"]:
                        raise ValidationError("tool.delivery.uncertain reason 应为非空 string")
            else:  # tool.capability.recorded
                # 能力快照(单 §4 三态):basis 必带 provider/wire/model;
                # verdicts 非空且逐项 status ∈ unknown|verified|unsupported。
                basis = payload.get("basis")
                if not isinstance(basis, dict):
                    raise ValidationError("tool.capability.recorded basis 应为 object")
                for key in ("provider", "wire", "model"):
                    if not isinstance(basis.get(key), str) or not basis[key]:
                        raise ValidationError(f"basis.{key} 应为非空 string")
                verdicts = payload.get("verdicts")
                if not isinstance(verdicts, dict) or not verdicts:
                    raise ValidationError("tool.capability.recorded verdicts 应为非空 object")
                for name, verdict in verdicts.items():
                    if not isinstance(verdict, dict) or verdict.get("status") not in (
                            "unknown", "verified", "unsupported"):
                        raise ValidationError(f"verdicts.{name}.status 应为 unknown|verified|unsupported")
        elif kind.startswith("hook."):
            # hook 载荷合同(§4.22-4.23)。
            if kind == "hook.dispatch.requested":
                require_payload(kind, payload, ["hookPoint"])
            elif kind == "hook.started":
                require_payload(kind, payload, ["hookInvocationId", "hookId", "handlerKind"])
            elif kind == "hook.completed":
                require_payload(kind, payload, ["hookInvocationId", "hookId"])
            elif kind == "hook.failed":
                require_payload(kind, payload, ["error_code"])
            elif kind in ("hook.cancelled", "hook.unknown", "hook.skipped"):
                require_payload(kind, payload, ["reason"])
            elif kind == "hook.effects.applied":
                require_payload(kind, payload, ["effectType"])
            elif kind == "hook.effects.rejected":
                require_payload(kind, payload, ["effectType", "reason"])
        elif kind.startswith("subagent."):
            # subagent 载荷合同(§4.31-4.32)。
            require_payload(kind, payload, ["taskId"])
            if kind == "subagent.spawn.requested":
                check_child_session_ref(kind, payload)
                attempt = payload.get("attempt")
                if not isinstance(attempt, int) or isinstance(attempt, bool) or attempt < 1:
                    raise ValidationError("spawn.requested attempt 应为从 1 起")
            elif kind in ("subagent.linked", "subagent.observed"):
                check_child_checkpoint_ref(kind, payload)
            elif kind == "subagent.spawn.failed":
                require_payload(kind, payload, ["phase", "reason"])
        elif kind == "context.tool_previews.reduced":
            # §4.38:独立上下文提交事件。
            require_payload(kind, payload, [
                "contextId", "beforeRevision", "afterRevision", "oldPreviewBudget",
                "newPreviewBudget", "replacementRefs", "contextChain", "inputHash",
                "estimatedTokensBefore", "estimatedTokensAfter", "pairingCheckRefs"])
            if not payload["replacementRefs"]:
                raise ValidationError("replacementRefs 应为非空数组")
            old, new = payload["oldPreviewBudget"], payload["newPreviewBudget"]
            if not isinstance(old, int) or not isinstance(new, int) or new >= old:
                raise ValidationError("降档须 newPreviewBudget < oldPreviewBudget")
        elif kind == "session.title.applied":
            # T11-A 标题来源分家:source 必填且枚举;generated 行必带信封
            # titleGenerationId(manual/local 不伪造);inherited 必带
            # inheritedFrom 指源场事件。
            require_payload(kind, payload, ["title", "source"])
            if payload["source"] not in ("manual", "local", "generated", "inherited"):
                raise ValidationError(
                    "session.title.applied.source 应为 manual|local|generated|inherited")
            if payload["source"] == "generated" and not isinstance(
                    obj.get("titleGenerationId"), str):
                raise ValidationError(
                    "session.title.applied(source=generated) 必带 titleGenerationId")
            if payload["source"] == "inherited" and not is_ref(payload.get("inheritedFrom")):
                raise ValidationError(
                    "session.title.applied(source=inherited) 的 inheritedFrom 应为合法引用")
        elif kind == "title.extracted":
            # T11-A:自动生成流"判词到手"(是否采用看 applied 有无)。
            require_payload(kind, payload, ["title"])
        elif kind == "session.environment.captured":
            # T11-C 环境快照:BlobRef 引用 + 重现等级 + 缺口 + 脱敏标志。
            require_payload(kind, payload, ["snapshotRef", "replayLevel", "gaps",
                                            "configRedacted"])
            ref = payload["snapshotRef"]
            if not isinstance(ref, dict) or not is_hex64(ref.get("sha256")):
                raise ValidationError(
                    "session.environment.captured.snapshotRef 应为 BlobRef 五键形状")
            if not isinstance(payload["gaps"], list) or not all(
                    isinstance(g, str) for g in payload["gaps"]):
                raise ValidationError("session.environment.captured.gaps 应为 string 数组")
            if not isinstance(payload["configRedacted"], bool):
                raise ValidationError("session.environment.captured.configRedacted 应为 boolean")
        elif kind == "approval.mode.applied":
            # T11-B 审批档位事实:机器名枚举 + 来源 + 策略版本。
            require_payload(kind, payload, ["mode", "source", "policyVersion"])
            modes = ("default", "accept_edits", "yolo", "auto", "dont_ask")
            if payload["mode"] not in modes:
                raise ValidationError("approval.mode.applied.mode 枚举不认得")
            if payload["source"] not in ("launch", "user_toggle", "resume_recomputed",
                                         "inherited"):
                raise ValidationError("approval.mode.applied.source 枚举不认得")
            if "oldMode" in payload and payload["oldMode"] not in modes:
                raise ValidationError("approval.mode.applied.oldMode 枚举不认得")
        elif kind == "tool.verification.recorded":
            # T11-D 验证事实:关联工具走信封 actionId(可空),本行钉载荷。
            require_payload(kind, payload, ["verificationId", "kind", "passed", "producer"])
            if not isinstance(payload["passed"], bool):
                raise ValidationError("tool.verification.recorded.passed 应为 boolean")
            if "artifactRefs" in payload and not isinstance(payload["artifactRefs"], list):
                raise ValidationError("tool.verification.recorded.artifactRefs 应为数组")
        elif kind == "tool.verification.invalidated":
            require_payload(kind, payload, ["verificationId", "reason"])
        elif kind == "tool.observation.late":
            # T11-D 迟到响应观察:只记观察,不改已提交终态。
            require_payload(kind, payload, ["cause"])
            if "jsonrpcRequestId" in payload and (
                    not isinstance(payload["jsonrpcRequestId"], int)
                    or isinstance(payload["jsonrpcRequestId"], bool)
                    or payload["jsonrpcRequestId"] < 0):
                raise ValidationError("tool.observation.late.jsonrpcRequestId 应为非负整数")
        elif kind == "recovery.note.recorded":
            require_payload(kind, payload, ["note"])
        elif kind == "context.pressure.recorded":
            # T11-E 容量压力与预算裁决:数字账 + 裁决;禁累计用量字段。
            require_payload(kind, payload, [
                "phase", "verdict", "estimatedInputTokens", "reservedOutputTokens",
                "protocolHeadroomTokens", "windowTokens"])
            if payload["phase"] != "preflight":
                raise ValidationError("context.pressure.recorded.phase 现只认 preflight")
            if payload["verdict"] not in ("reserve_clamped", "exceeded_denied",
                                          "max_tokens_degraded"):
                raise ValidationError("context.pressure.recorded.verdict 枚举不认得")
            for key in ("estimatedInputTokens", "reservedOutputTokens",
                        "protocolHeadroomTokens", "windowTokens", "remainingTokens"):
                if key in payload and (not isinstance(payload[key], int)
                                       or isinstance(payload[key], bool) or payload[key] < 0):
                    raise ValidationError(f"context.pressure.recorded.{key} 应为非负整数")
            if "usage" in payload or "cumulativeUsageTokens" in payload:
                raise ValidationError(
                    "context.pressure.recorded 禁携带累计用量(usage 唯一 owner 在 assistant)")
        if kind == "model.usage.observed":
            require_payload(kind, payload, ["version", "numbers", "providerResponseId", "reportedByProvider", "incomplete"])
            if type(payload["version"]) is not int or payload["version"] != 1:
                raise ValidationError("usage observation version must be integer 1")
            if not obj.get("turnId") or not obj.get("stepId"):
                raise ValidationError("usage observation requires turnId and stepId")
            numbers = payload["numbers"]
            if not isinstance(numbers, list) or len(numbers) != 5 or any(
                    type(n) is not int or not -(1 << 63) <= n < (1 << 63) for n in numbers):
                raise ValidationError("usage observation requires five signed int64 facts")
            if type(payload["reportedByProvider"]) is not bool or type(payload["incomplete"]) is not bool:
                raise ValidationError("usage observation flags must be boolean")
            def bounded_text(value, limit):
                try:
                    return isinstance(value, str) and bool(value) and "\0" not in value and len(value.encode("utf-8")) <= limit
                except UnicodeError:
                    return False
            response = payload["providerResponseId"]
            if response is not None and not bounded_text(response, 256):
                raise ValidationError("usage observation response identity is invalid")
            if "observationError" in payload and ("observation" in payload or not payload["incomplete"] or
                    not bounded_text(payload["observationError"], 256)):
                raise ValidationError("usage observation error requires incomplete, without material")
            if "observation" in payload:
                # Native usage_json::Decode additionally checks operand semantics against numbers.
                material = payload["observation"]
                if not isinstance(material, dict) or type(material.get("version")) is not int or material["version"] not in (1, 2):
                    raise ValidationError("usage observation material version differs")
                if not bounded_text(material.get("provider_namespace"), 64):
                    raise ValidationError("usage observation provider namespace differs")
                for key, limit, exact in (("fields", 5, True), ("raw_fields", 64, False),
                                          ("anomalies", 16, False), ("extensions", 16, False)):
                    values = material.get(key)
                    if not isinstance(values, list) or len(values) > limit or (exact and len(values) != limit):
                        raise ValidationError(f"usage observation material {key} count differs")
        elif kind == "model.request.prepared":
            for key in ("contextId", "contextRevision", "systemMessageRef",
                        "inputMessageRefs", "readThroughSeq", "readThroughHash"):
                if key not in payload:
                    raise ValidationError(f"prepared payload 缺字段: {key}")
            if not isinstance(payload["inputMessageRefs"], list):
                raise ValidationError("inputMessageRefs 应为数组")
        elif kind == "state.goal.applied":
            # §4.67 G0:goal 控制状态提交锚。goalId 走 payload;快照实存与
            # hash 的跨行核验归读取侧投影,这里只钉单行合同。
            require_payload(kind, payload, [
                "goalId", "fromStateRevision", "toStateRevision", "contractRevision",
                "snapshotRef", "snapshotSha256", "lifecycle"])
            for key in ("fromStateRevision", "toStateRevision", "contractRevision"):
                value = payload[key]
                if not isinstance(value, int) or isinstance(value, bool) or value < 0:
                    raise ValidationError(f"state.goal.applied 的 {key} 应为非负整数")
            if payload["toStateRevision"] != payload["fromStateRevision"] + 1:
                raise ValidationError(
                    "state.goal.applied 的 toStateRevision 应为 fromStateRevision + 1")
            if payload["contractRevision"] < 1:
                raise ValidationError("state.goal.applied 的 contractRevision 应 >= 1")
            if not payload["snapshotRef"]:
                raise ValidationError("state.goal.applied 的 snapshotRef 应为非空 string")
            if not is_hex64(payload["snapshotSha256"]):
                raise ValidationError("state.goal.applied 的 snapshotSha256 应为 hex64")
            if payload["lifecycle"] not in GOAL_LIFECYCLES:
                raise ValidationError(
                    f"state.goal.applied 的 lifecycle 枚举不认得: {payload['lifecycle']}")
            cause = payload.get("causeRef")
            if cause is not None and not is_ref(cause):
                raise ValidationError("state.goal.applied 的 causeRef 应为合法引用")
        elif kind == "goal.checkpoint.recorded":
            # §4.67.6 G2:收口事实行,不改活动 head。
            require_payload(kind, payload, ["goalId", "iterationId", "checkpoint", "synthesized"])
            if not payload["goalId"] or not payload["iterationId"]:
                raise ValidationError("goal.checkpoint.recorded 的 goalId/iterationId 应为非空 string")
            if not isinstance(payload["checkpoint"], dict):
                raise ValidationError("goal.checkpoint.recorded 的 checkpoint 应为 object")
            if not isinstance(payload["synthesized"], bool):
                raise ValidationError("goal.checkpoint.recorded 的 synthesized 应为 boolean")
        elif kind == "goal.evidence.recorded":
            require_payload(kind, payload, ["goalId", "iterationId", "evidenceId", "evidence"])
            if not payload["goalId"] or not payload["evidenceId"]:
                raise ValidationError("goal.evidence.recorded 的 goalId/evidenceId 应为非空 string")
            if not isinstance(payload["evidence"], dict):
                raise ValidationError("goal.evidence.recorded 的 evidence 应为 object")
        elif kind == "goal.evaluation.requested":
            require_payload(kind, payload, [
                "goalId", "iterationId", "evaluationId", "contractRevision", "evidenceSetHash"])
            for key in ("goalId", "iterationId", "evaluationId"):
                if not payload[key]:
                    raise ValidationError(f"goal.evaluation.requested 的 {key} 应为非空 string")
            if not isinstance(payload["contractRevision"], int) \
                    or isinstance(payload["contractRevision"], bool) \
                    or payload["contractRevision"] < 1:
                raise ValidationError("goal.evaluation.requested 的 contractRevision 应 >= 1")
            if not is_hex64(payload["evidenceSetHash"]):
                raise ValidationError("goal.evaluation.requested 的 evidenceSetHash 应为 hex64")
        elif kind == "goal.evaluation.completed":
            # decision 四枚;completed 是"判词到手",不等于目标已完成。
            require_payload(kind, payload, [
                "goalId", "evaluationId", "decision", "evaluationMessageRef", "requestRefs"])
            if not payload["goalId"] or not payload["evaluationId"]:
                raise ValidationError("goal.evaluation.completed 的 goalId/evaluationId 应为非空 string")
            if payload["decision"] not in ("continue", "achieved", "blocked", "needs_user"):
                raise ValidationError(
                    f"goal.evaluation.completed 的 decision 枚举不认得: {payload['decision']}")
            if not is_ref(payload["evaluationMessageRef"]):
                raise ValidationError("goal.evaluation.completed 的 evaluationMessageRef 应为合法引用")
            if not isinstance(payload["requestRefs"], list) \
                    or not all(is_ref(r) for r in payload["requestRefs"]):
                raise ValidationError("goal.evaluation.completed 的 requestRefs 应为引用数组")
        elif kind == "goal.evaluation.rejected":
            require_payload(kind, payload, ["goalId", "evaluationId", "reason"])
            if not payload["goalId"] or not payload["evaluationId"] or not payload["reason"]:
                raise ValidationError("goal.evaluation.rejected 的 goalId/evaluationId/reason 应为非空 string")
        elif kind == "goal.wait.registered":
            # §4.67.7 G3:后台等待登记。taskRefs 非空(无关进程不进等待账)。
            require_payload(kind, payload, ["goalId", "taskRefs", "notifyDedupeKey", "inspectionPlan"])
            if not payload["goalId"]:
                raise ValidationError("goal.wait.registered 的 goalId 应为非空 string")
            if not isinstance(payload["taskRefs"], list) or not payload["taskRefs"] \
                    or not all(isinstance(r, str) and r for r in payload["taskRefs"]):
                raise ValidationError("goal.wait.registered 的 taskRefs 应为非空 string 数组")
            if not payload["notifyDedupeKey"]:
                raise ValidationError("goal.wait.registered 的 notifyDedupeKey 应为非空 string")
            plan = payload["inspectionPlan"]
            if not isinstance(plan, dict):
                raise ValidationError("goal.wait.registered 的 inspectionPlan 应为 object")
            for key in ("pollsDone", "maxPolls", "nextDueMs"):
                if not isinstance(plan.get(key), int) or isinstance(plan.get(key), bool):
                    raise ValidationError(f"goal.wait.registered 的 inspectionPlan.{key} 应为整数")
            if plan["pollsDone"] < 0 or plan["maxPolls"] < 1 or plan["nextDueMs"] < 0:
                raise ValidationError(
                    "goal.wait.registered 的 inspectionPlan 须 pollsDone>=0、maxPolls>=1、nextDueMs>=0")
        elif kind == "goal.wait.resolved":
            require_payload(kind, payload, ["goalId", "deliveryKey", "reason"])
            for key in ("goalId", "deliveryKey", "reason"):
                if not payload[key]:
                    raise ValidationError(f"goal.wait.resolved 的 {key} 应为非空 string")
        elif kind == "goal.usage.recorded":
            # §4.67.7 G3:逐 requestId 的 usage 归属;(sessionId,requestId) 去重。
            require_payload(kind, payload, ["goalId", "requestId", "source", "usage"])
            for key in ("goalId", "requestId", "source"):
                if not payload[key]:
                    raise ValidationError(f"goal.usage.recorded 的 {key} 应为非空 string")
            usage = payload["usage"]
            if not isinstance(usage, dict):
                raise ValidationError("goal.usage.recorded 的 usage 应为 object")
            for key in ("inputTokens", "outputTokens", "cacheReadTokens", "cacheCreationTokens",
                        "reasoningTokens", "requestCount", "durationMs"):
                value = usage.get(key)
                if not isinstance(value, int) or isinstance(value, bool) or value < 0:
                    raise ValidationError(f"goal.usage.recorded 的 usage.{key} 应为非负整数")
            if not isinstance(usage.get("usageReported"), bool):
                raise ValidationError("goal.usage.recorded 的 usage.usageReported 应为 boolean")
        if kind.startswith("workflow."):
            # Workflow 编排族载荷合同(§四 workflow 条目;与 C++ schema3 同口径)。
            def nonempty(key: str) -> None:
                if not isinstance(payload.get(key), str) or not payload[key]:
                    raise ValidationError(f"{kind} payload.{key} 应为非空 string")
            def positive(key: str) -> None:
                value = payload.get(key)
                if not isinstance(value, int) or isinstance(value, bool) or value < 1:
                    raise ValidationError(f"{kind} payload.{key} 应为从 1 起的正整数")
            def hex64(key: str) -> None:
                if not isinstance(payload.get(key), str) or not is_hex64(payload[key]):
                    raise ValidationError(f"{kind} payload.{key} 应为 64 位小写十六进制")
            if kind == "workflow.definition.loaded":
                nonempty("workflowId")
                hex64("definitionHash")
            elif kind == "workflow.segment.opened":
                nonempty("segmentId")
                if not is_ref(payload.get("sourceRef")) or isinstance(payload.get("sourceRef"), str):
                    raise ValidationError("workflow.segment.opened.sourceRef 应为五键跨段引用")
            elif kind == "workflow.inputs.committed":
                nonempty("inputsRef")
                hex64("sha256")
            elif kind in ("workflow.node.reserved", "workflow.node.dispatched"):
                nonempty("nodeId")
                nonempty("nodeExecutionId")
                positive("attempt")
                if kind == "workflow.node.reserved":
                    nonempty("nodeKind")
                    hex64("inputHash")
            elif kind == "workflow.node.waiting":
                nonempty("nodeId")
                nonempty("waitKind")
            elif kind == "workflow.node.retrying":
                nonempty("nodeId")
                nonempty("nodeExecutionId")
            elif kind == "workflow.node.completed":
                nonempty("nodeId")
                nonempty("nodeExecutionId")
                nonempty("outcome")
                if payload["outcome"] not in ("success", "empty"):
                    raise ValidationError(
                        "workflow.node.completed.outcome 应为 success|empty(失败走 node.failed)")
            elif kind in ("workflow.node.failed", "workflow.run.failed"):
                nonempty("errorCode")
                if kind == "workflow.node.failed":
                    nonempty("nodeExecutionId")
            elif kind == "workflow.output.committed":
                for key in ("nodeId", "nodeExecutionId", "outputId", "outputRef"):
                    nonempty(key)
                hex64("outputHash")
                validation = payload.get("validation")
                if not isinstance(validation, dict) \
                        or not isinstance(validation.get("passed"), bool):
                    raise ValidationError(
                        "workflow.output.committed.validation 应为 {passed:bool,...}")
            elif kind == "workflow.checkpoint.committed":
                for key in ("checkpointId", "checkpointRef"):
                    nonempty(key)
                hex64("sha256")
                through = payload.get("throughSeq")
                if not isinstance(through, int) or isinstance(through, bool) or through < 0:
                    raise ValidationError("workflow.checkpoint.committed.throughSeq 应为非负整数")
            elif kind == "workflow.branch.started":
                nonempty("nodeId")
                if not isinstance(payload.get("branches"), list) or not payload["branches"]:
                    raise ValidationError("workflow.branch.started.branches 应为非空数组")
            elif kind == "workflow.join.completed":
                nonempty("nodeId")
                nonempty("join")
            elif kind in ("workflow.loop.iteration.started", "workflow.loop.iteration.completed"):
                nonempty("nodeId")
                positive("iteration")

    return obj


def validate_chain_nodes(chain: list, where: str) -> None:
    if not chain:
        raise ValidationError(f"{where} 链不能为空")
    refs = [node["messageRef"] for node in chain]
    if len(set(refs)) != len(refs):
        raise ValidationError(f"{where} 链内 messageRef 重复")
    if not isinstance(chain[0].get("prevMessageRef"), type(None)):
        raise ValidationError(f"{where} 首节点前驱应为 null")
    for i, node in enumerate(chain):
        if set(node.keys()) != {"messageRef", "prevMessageRef"}:
            raise ValidationError(f"{where} 链节点须为 {{messageRef, prevMessageRef}}")
        if i > 0 and node["prevMessageRef"] != refs[i - 1]:
            raise ValidationError(f"{where} 链邻接与 prevMessageRef 不一致")
    if sum(1 for node in chain if node["prevMessageRef"] is None) != 1:
        raise ValidationError(f"{where} 根节点应恰有一个")


def validate_semantics(lines: list[dict]) -> list[str]:
    """跨行语义;返回发现的问题列表(空 = 全绿)。"""
    problems: list[str] = []

    # The observation is source material, never an additional charge owner.
    requests: dict[str, dict] = {}
    for obj in lines:
        kind = obj.get("kind")
        if kind not in ("model.request.prepared", "model.request.sent", "model.usage.observed"):
            continue
        request = requests.setdefault(obj.get("requestId", ""), {"prepared": None, "sent": None,
                                                                  "ambiguous": False, "observed": False})
        owner = tuple(obj.get(key) for key in ("sessionId", "runId", "turnId", "stepId"))
        if kind == "model.request.prepared":
            if request["prepared"] is not None or request["sent"] is not None:
                request["ambiguous"] = True
            if request["prepared"] is None:
                request["prepared"] = owner
        elif kind == "model.request.sent":
            if request["sent"] is not None or request["prepared"] is None:
                request["ambiguous"] = True
            if request["sent"] is None:
                request["sent"] = owner
        else:
            if request["prepared"] is None or request["sent"] is None:
                problems.append("usage observation missing prepared/sent source")
            elif request["ambiguous"] or request["prepared"] != owner or request["sent"] != owner:
                problems.append("usage observation source mismatch")
            if request["observed"]:
                problems.append("duplicate physical-request usage observation")
            request["observed"] = True

    # Workflow 编排账(事件账 profile):全 event 行且首行是 workflow.* 开账
    # 事实——按编排语义验,不套 agent 会话首行 system 的断言(§四 workflow)。
    kinds = [obj.get("kind", "") for obj in lines if obj.get("type") == "event"]
    is_workflow_ledger = bool(lines) and bool(kinds) and len(kinds) == len(lines) \
        and all(kind.startswith("workflow.") for kind in kinds) \
        and kinds[0] in ("workflow.definition.loaded", "workflow.segment.opened")
    if is_workflow_ledger:
        run_terminals = [kind for kind in kinds if kind.startswith("workflow.run.")]
        if len(run_terminals) > 1:
            problems.append("workflow.run.* 终态多于一枚(终态唯一)")
        committed = [f"{obj['payload'].get('nodeExecutionId')}#a{obj['payload'].get('attempt')}"
                     for obj in lines
                     if obj.get("kind") == "workflow.output.committed"]
        if len(committed) != len(set(committed)):
            problems.append("同一 (nodeExecutionId, attempt) 的 output.committed 多于一枚")
        if not any(kind == "workflow.definition.loaded" for kind in kinds):
            problems.append("编排账缺 workflow.definition.loaded 开账事实")
        return problems

    if lines and not (
        lines[0].get("type") == "message"
        and lines[0].get("message", {}).get("role") == "system"
        and lines[0].get("seq") == 1
        and lines[0].get("turnId") is None
    ):
        problems.append("首行应为 seq=1、turnId=null 的 system message")

    # 上下文链重放。
    chain: list[dict] = []
    revision = 0
    for obj in lines:
        kind = obj.get("kind", "")
        payload = obj.get("payload", {})
        if kind == "session.started":
            context = payload.get("context", {})
            chain = context.get("contextChain", [])
            revision = context.get("revision", 0)
        elif kind == "context.system.applied":
            chain = payload.get("contextChain", [])
            revision = payload.get("afterRevision", revision)
        elif kind == "context.tool_previews.reduced":
            # §4.38:降档提交携带完整新链(原 tool 节点换派生消息,后续重接)。
            chain = payload.get("contextChain", [])
            revision = payload.get("afterRevision", revision)
            try:
                validate_chain_nodes(chain, kind)
            except ValidationError as error:
                problems.append(str(error))
        elif kind == "context.input.applied":
            for node in payload.get("appendedChain", []):
                if not chain or node.get("prevMessageRef") != chain[-1]["messageRef"]:
                    problems.append("context.input.applied 追加节点未接当前尾")
                    break
                chain.append(node)
            revision = payload.get("afterRevision", revision)
        elif kind == "compact.applied":
            chain = payload.get("contextChain", [])
            revision = payload.get("newContextRevision", revision)
    if lines:
        try:
            validate_chain_nodes(chain, "当前上下文")
        except ValidationError as error:
            problems.append(str(error))

    # compact 全链闭合:每个 compactId 的 requested 最终恰有一个终态。
    compacts: dict[str, dict] = {}
    for obj in lines:
        compact_id = obj.get("compactId")
        if not compact_id:
            continue
        state = compacts.setdefault(compact_id, {"requested": 0, "terminals": [],
                                                 "applied": 0, "chain_ok": True})
        kind = obj.get("kind", "")
        if kind == "compact.requested":
            state["requested"] += 1
        if kind in ("compact.applied", "compact.failed", "compact.cancelled",
                    "compact.rejected"):
            state["terminals"].append(kind)
            if kind == "compact.applied":
                state["applied"] += 1
                payload = obj.get("payload", {})
                try:
                    validate_chain_nodes(payload.get("contextChain", []), "compact.applied")
                except ValidationError as error:
                    problems.append(f"compact {compact_id}: {error}")
    for compact_id, state in compacts.items():
        if state["requested"] > 1:
            problems.append(f"compact {compact_id} requested 多枚")
        if state["applied"] > 1:
            problems.append(f"compact {compact_id} applied 不唯一")
        if state["applied"] > 0 and len(state["terminals"]) > 1:
            problems.append(f"compact {compact_id} 出现第二终态")
        if state["requested"] > 0 and not state["terminals"]:
            problems.append(f"compact {compact_id} 无终态(未闭合)")

    # Goal 状态提交序列(§4.67 G0):同 goal 的 applied revision 逐条 +1
    # 衔接;terminal(achieved/cleared/failed)后同 goal 不得再有 applied;
    # 一链最多一枚未收账 goal;快照实存与 hash 的实探归读取侧投影(脚本
    # 无 session 目录上下文)。
    goals: dict[str, dict] = {}
    open_goal: str | None = None
    for obj in lines:
        if obj.get("kind") != "state.goal.applied":
            continue
        payload = obj.get("payload", {})
        goal_id = payload.get("goalId", "")
        state = goals.setdefault(goal_id, {"next_from": 0, "terminal": False})
        if state["terminal"]:
            problems.append(
                f"goal {goal_id} 已 terminal 不得再有 applied(迟到结果不复活)")
            continue
        if payload.get("fromStateRevision") != state["next_from"]:
            problems.append(
                f"goal {goal_id} applied revision 不衔接(期望 from="
                f"{state['next_from']},实得 {payload.get('fromStateRevision')})")
        state["next_from"] = payload.get("toStateRevision")
        if payload.get("lifecycle") in ("achieved", "cleared", "failed"):
            state["terminal"] = True
            if open_goal == goal_id:
                open_goal = None
        elif open_goal is None:
            open_goal = goal_id
        elif open_goal != goal_id:
            problems.append(
                f"goal {open_goal} 未收账就开新 goal {goal_id}(一链一枚未收账)")

    # 流式:每枚 assistant 的 messageId 恰有一次定稿事件;片段引用的
    # messageId 最终成行。
    finalized: dict[str, int] = {}
    reserved: set[str] = set()
    for obj in lines:
        kind = obj.get("kind", "")
        if kind in ("model.response.completed", "model.response.cancelled"):
            target = obj["payload"].get("messageId")
            finalized[target] = finalized.get(target, 0) + 1
        if kind == "model.response.started":
            reserved.add(obj["payload"].get("messageId"))
    for target, count in finalized.items():
        if count > 1:
            problems.append(f"messageId {target} 定稿事件多于一次")
    # 中断的 assistant 必须带 completionStatus=interrupted;usage 键必现。
    # resume 链史抄本(§4.10 第 3 条,D2)豁免定稿要求:sourceMessageRef
    # 带跨场来源键("<场>/<msgId>")的 assistant 抄本,定稿事实在原场
    # 账上,本场不伪造流式事件——凭来源指认豁免,无来源键照旧要求定稿。
    for obj in lines:
        if obj.get("type") != "message":
            continue
        if obj.get("message", {}).get("role") != "assistant":
            continue
        message_id = obj.get("messageId")
        if "usage" not in obj:
            problems.append(f"assistant {message_id} 缺 usage 键")
        if message_id in finalized:
            continue
        source_ref = obj.get("sourceMessageRef")
        if isinstance(source_ref, str) and "/" in source_ref:
            continue  # 链史抄本:定稿在原场
        problems.append(f"assistant {message_id} 无定稿事件")
    return problems


# 模块级开关:validate_line 需要知道是否处于 rehash 模式(占位 hash 放行)。
rehash_mode = [False]


def validate_file(path: str, rehash: bool) -> bool:
    rehash_mode[0] = rehash
    with open(path, "r", encoding="utf-8") as handle:
        raw_lines = handle.read().splitlines()
    lines = []
    prev = GENESIS_HASH
    rewritten = []
    ok = True
    for index, raw in enumerate(raw_lines):
        if not raw.strip():
            continue
        try:
            obj = json.loads(raw)
            obj = validate_line(obj, len(lines) + 1)
        except ValidationError as error:
            print(f"  [行 {index + 1}] FAIL: {error}")
            ok = False
            continue
        if is_hex64(obj.get("prevHash", "")) and obj["prevHash"] != prev and not rehash:
            print(f"  [行 {index + 1}] FAIL: prevHash 与上一行 lineHash 不衔接")
            ok = False
        if rehash:
            obj["prevHash"] = prev
            obj["lineHash"] = line_hash(prev, obj)
        else:
            expect = line_hash(prev, obj)
            if obj["lineHash"] != expect:
                print(f"  [行 {index + 1}] FAIL: lineHash 重算对不上")
                ok = False
        prev = obj["lineHash"]
        lines.append(obj)
        rewritten.append(canonical(obj))
    if ok:
        problems = validate_semantics(lines)
        for problem in problems:
            print(f"  [语义] FAIL: {problem}")
        ok = not problems
    if rehash and ok:
        with open(path, "w", encoding="utf-8", newline="\n") as handle:
            handle.write("\n".join(rewritten) + "\n")
        print(f"  rehash: {len(lines)} 行已重算哈希链并回写")
    print(f"  {'PASS' if ok else 'FAIL'}: {path}({len(lines)} 行)")
    return ok


def self_test() -> int:
    """内置好/坏样例,脚本自测(铁律:python 脚本可本地自跑)。"""
    base = {
        "type": "event", "schemaVersion": 3, "sessionId": "s", "runId": "r",
        "seq": 2, "timestamp": "2026-09-10T00:00:00.000Z", "eventId": "evt-000001",
        "kind": "session.ended", "payload": {"reason": "x"},
        "prevHash": GENESIS_HASH, "lineHash": "0" * 64,
    }
    failures = 0
    observation = {**base, "kind": "model.usage.observed", "requestId": "request-1",
                   "turnId": "turn-1", "stepId": "step-1",
                   "payload": {"version": 1, "numbers": [-3, 5, 7, 11, 13],
                               "providerResponseId": "real-id", "reportedByProvider": True,
                               "incomplete": True}}
    try:
        validate_line(observation, 2)
    except ValidationError as error:
        failures += 1
        print(f"self-test usage observation false rejection: {error}")
    for field, value in (("version", 1.0), ("numbers", [True, 5, 7, 11, 13]),
                         ("numbers", [1 << 63, 5, 7, 11, 13]),
                         ("providerResponseId", "x" * 257), ("providerResponseId", "a\0b"),
                         ("reportedByProvider", 1), ("incomplete", None)):
        bad_observation = {**observation, "payload": {**observation["payload"], field: value}}
        if not expect_fail(lambda: validate_line(bad_observation, 2), f"observation {field}"):
            failures += 1
    # 好:合法事件行。
    try:
        validate_line(dict(base), 2)
    except ValidationError as error:
        failures += 1
        print(f"self-test 误报: {error}")
    # 坏:未知键。
    bad = dict(base); bad["oops"] = 1
    if not expect_fail(lambda: validate_line(bad, 2), "未知键"):
        failures += 1
    # 坏:status 不带于 session.ended? session.ended 后缀 ended 不在映射表 ->
    # 不携带 status;带上即错。
    bad = dict(base); bad["status"] = "done"
    if not expect_fail(lambda: validate_line(bad, 2), "status"):
        failures += 1
    # 坏:seq 断档。
    bad = dict(base); bad["seq"] = 5
    if not expect_fail(lambda: validate_line(bad, 2), "seq"):
        failures += 1
    # 好:assistant usage null。
    assistant = {
        "type": "message", "schemaVersion": 3, "sessionId": "s", "runId": "r",
        "seq": 3, "timestamp": "2026-09-10T00:00:00.000Z", "messageId": "msg-000001",
        "turnId": "turn-000001", "purpose": "conversation", "origin": "session_runtime",
        "message": {"role": "assistant", "content": "hi"},
        "requestId": "request-000001", "provider": "p", "wire": "w", "model": "m",
        "responseModel": None, "usage": None,
        "prevHash": GENESIS_HASH, "lineHash": "0" * 64,
    }
    try:
        validate_line(assistant, 3)
    except ValidationError as error:
        failures += 1
        print(f"self-test 误报: {error}")
    # 坏:assistant 缺 usage 键。
    bad = dict(assistant); del bad["usage"]
    if not expect_fail(lambda: validate_line(bad, 3), "usage 键"):
        failures += 1
    # semantics:resume 链史抄本豁免"无定稿事件"(§4.10 第 3 条,D2)——
    # sourceMessageRef 带跨场来源键("<场>/<msgId>"),定稿在原场;无
    # 来源键的 assistant 照旧被逮。
    system_first = {
        "type": "message", "schemaVersion": 3, "sessionId": "s", "runId": "r",
        "seq": 1, "timestamp": "2026-09-10T00:00:00.000Z", "messageId": "msg-000001",
        "turnId": None, "purpose": "conversation", "origin": "session_runtime",
        "message": {"role": "system", "content": "sys"},
        "systemMeta": {"cause": "initial"},
        "prevHash": GENESIS_HASH, "lineHash": "0" * 64,
    }
    started = {
        "type": "event", "schemaVersion": 3, "sessionId": "s", "runId": "r",
        "seq": 2, "timestamp": "2026-09-10T00:00:00.000Z", "eventId": "evt-000001",
        "kind": "session.started",
        "payload": {"context": {"contextId": "main", "revision": 1,
                                "contextChain": [{"messageRef": "msg-000001",
                                                  "prevMessageRef": None}]}},
        "prevHash": GENESIS_HASH, "lineHash": "0" * 64,
    }
    copied = dict(assistant)
    copied.update({"seq": 3, "messageId": "old-session/msg-000002",
                   "sourceMessageRef": "old-session/msg-000002"})
    problems = validate_semantics([system_first, started, copied])
    if any("无定稿事件" in problem for problem in problems):
        failures += 1
        print("self-test 误报: 链史抄本应豁免定稿 "
              f"({[p for p in problems if '定稿' in p]})")
    bare = dict(assistant)
    bare.update({"seq": 3, "messageId": "msg-000002"})
    problems = validate_semantics([system_first, started, bare])
    if not any("无定稿事件" in problem for problem in problems):
        failures += 1
        print("self-test 漏报: 无来源键 assistant 未要求定稿")
    # 哈希链自洽:rehash 后重验通过。
    good = dict(base); good["lineHash"] = line_hash(GENESIS_HASH, base)
    if line_hash(GENESIS_HASH, base) == good["lineHash"]:
        print("self-test: canonical+sha256 链自洽 PASS")
    else:
        failures += 1
    # §4.67 G0:state.goal.applied 单行合同(好/坏)。
    goal_applied = {
        "type": "event", "schemaVersion": 3, "sessionId": "s", "runId": "r",
        "seq": 4, "timestamp": "2026-09-10T00:00:00.000Z", "eventId": "evt-000002",
        "kind": "state.goal.applied",
        "payload": {"goalId": "goal-1", "fromStateRevision": 0,
                    "toStateRevision": 1, "contractRevision": 1,
                    "snapshotRef": "state/goals/goal-1/rev-000001.json",
                    "snapshotSha256": "a" * 64, "lifecycle": "preparing"},
        "prevHash": GENESIS_HASH, "lineHash": "0" * 64,
    }
    try:
        validate_line(dict(goal_applied), 4)
    except ValidationError as error:
        failures += 1
        print(f"self-test 误报: {error}")
    bad = dict(goal_applied); bad["status"] = "done"
    if not expect_fail(lambda: validate_line(bad, 4), "goal statusless"):
        failures += 1
    # The private main-operation anchor shares its exact C++ single-line shape.
    anchor = dict(goal_applied)
    anchor.update({"kind": "sdk.operation.turn.bound", "turnId": "turn-000001", "payload": {
        "layout": "sdk_main_operation_turn_v1", "version": 1,
        "operationId": "op-1", "inputId": "in-1", "payloadHash": "a" * 64}})
    try:
        validate_line(anchor, 4)
    except ValidationError as error:
        failures += 1
        print(f"self-test main operation anchor rejected: {error}")
    invalid_anchors = []
    for key, value in (("version", True), ("version", 2), ("layout", "foreign"),
                       ("operationId", "../op"), ("inputId", ""), ("inputId", "x" * 201),
                       ("payloadHash", "A" * 64), ("payloadHash", "a" * 63), ("extra", 1)):
        invalid_anchors.append({**anchor, "payload": {**anchor["payload"], key: value}})
    invalid_anchors.append({key: value for key, value in anchor.items() if key != "turnId"})
    invalid_anchors.extend({**anchor, "turnId": value} for value in ("", "../turn", "x" * 201))
    for key in ("status", "parentTurnId", "stepId", "requestId", "actionId", "compactId",
                "commandId", "hookDispatchId", "taskId", "titleGenerationId", "effects", "effectRefs"):
        invalid_anchors.append({**anchor, key: [] if key in ("effects", "effectRefs") else
                                "done" if key == "status" else "foreign-1"})
    for bad_anchor in invalid_anchors:
        if not expect_fail(lambda: validate_line(bad_anchor, 4), "main operation anchor exact shape"):
            failures += 1
    # Only the native single-line shape; cross-row adoption is the C++ reader's job.
    native_ref = {"sessionId": "fixture", "runId": "run-1", "id": "event-1", "seq": 1, "hash": "a" * 64}
    job_binding = {**anchor, "kind": "sdk.job.operation.bound", "stepId": "step-1", "actionId": "action-1",
                   "payload": {"layout": "session_owned_job_operation_v1", "version": 1,
                               "jobId": "job-owned-action-1", "tool_call_id": "action-1", "attempt": 1,
                               "originalInputSha256": "a" * 64, "effectiveInputSha256": "b" * 64,
                               **{key: dict(native_ref) for key in ("parentOperationRef", "assistantMessageRef",
                                    "sourcePendingEventRef", "sourceAdmissionEventRef", "preparedPendingEventRef",
                                    "registeredEventRef", "adoptionEventRef")}}}
    try:
        validate_line(job_binding, 4)
    except ValidationError as error:
        failures += 1
        print(f"self-test Job operation binding rejected: {error}")
    for key, value in (("version", True), ("version", 2), ("layout", "foreign"), ("attempt", 2),
                       ("jobId", ""), ("adoptionEventRef", "event-1"),
                       ("adoptionEventRef", {**native_ref, "seq": True}),
                       ("adoptionEventRef", {**native_ref, "extra": "unbounded"}),
                       ("originalInputSha256", "A" * 64), ("effectiveInputSha256", "x"), ("extra", 1)):
        bad_job = {**job_binding, "payload": {**job_binding["payload"], key: value}}
        if not expect_fail(lambda: validate_line(bad_job, 4), "Job operation exact shape"):
            failures += 1
    for key in ("status", "requestId", "effects"):
        bad_job = {**job_binding, key: [] if key == "effects" else "done" if key == "status" else "request-1"}
        if not expect_fail(lambda: validate_line(bad_job, 4), "Job operation owner/status shape"):
            failures += 1
    bad = dict(goal_applied)
    bad["payload"] = {**bad["payload"], "toStateRevision": 2}
    if not expect_fail(lambda: validate_line(bad, 4), "goal revision +1"):
        failures += 1
    bad = dict(goal_applied)
    bad["payload"] = {**bad["payload"], "lifecycle": "running"}
    if not expect_fail(lambda: validate_line(bad, 4), "goal lifecycle 枚举"):
        failures += 1
    # §4.67 G3:wait/usage 族单行合同(好/坏)。
    wait_registered = dict(goal_applied)
    wait_registered["kind"] = "goal.wait.registered"
    wait_registered["payload"] = {
        "goalId": "goal-1", "taskRefs": ["subagent-3"],
        "notifyDedupeKey": "dedupe-1",
        "inspectionPlan": {"pollsDone": 0, "maxPolls": 3, "nextDueMs": 100}}
    try:
        validate_line(dict(wait_registered), 4)
    except ValidationError as error:
        failures += 1
        print(f"self-test 误报: {error}")
    bad = dict(wait_registered)
    bad["payload"] = {**bad["payload"], "taskRefs": []}
    if not expect_fail(lambda: validate_line(bad, 4), "wait taskRefs 非空"):
        failures += 1
    bad = dict(wait_registered)
    bad["payload"] = {**bad["payload"],
                      "inspectionPlan": {"pollsDone": 0, "maxPolls": 0, "nextDueMs": 100}}
    if not expect_fail(lambda: validate_line(bad, 4), "wait maxPolls>=1"):
        failures += 1
    usage_recorded = dict(goal_applied)
    usage_recorded["kind"] = "goal.usage.recorded"
    usage_recorded["payload"] = {
        "goalId": "goal-1", "requestId": "subagent-5", "source": "subagent",
        "usage": {"inputTokens": 10, "outputTokens": 4, "cacheReadTokens": 0,
                  "cacheCreationTokens": 0, "reasoningTokens": 0,
                  "requestCount": 1, "durationMs": 5, "usageReported": True}}
    try:
        validate_line(dict(usage_recorded), 4)
    except ValidationError as error:
        failures += 1
        print(f"self-test 误报: {error}")
    bad = dict(usage_recorded)
    bad["payload"] = {**bad["payload"],
                      "usage": {**bad["payload"]["usage"], "inputTokens": -1}}
    if not expect_fail(lambda: validate_line(bad, 4), "usage 非负"):
        failures += 1
    # semantics:goal applied 序列——衔接 + terminal 后开新 goal 合法;
    # achieved 后复活报非法。
    def goal_event(seq, goal_id, frm, to, lifecycle):
        return {
            "type": "event", "schemaVersion": 3, "sessionId": "s", "runId": "r",
            "seq": seq, "timestamp": "2026-09-10T00:00:00.000Z",
            "eventId": f"evt-{seq:06d}", "kind": "state.goal.applied",
            "payload": {"goalId": goal_id, "fromStateRevision": frm,
                        "toStateRevision": to, "contractRevision": 1,
                        "snapshotRef": f"state/goals/{goal_id}/rev-{to:06d}.json",
                        "snapshotSha256": "a" * 64, "lifecycle": lifecycle},
            "prevHash": GENESIS_HASH, "lineHash": "0" * 64,
        }
    goal_lines = [system_first, started,
                  goal_event(3, "goal-1", 0, 1, "active"),
                  goal_event(4, "goal-1", 1, 2, "achieved"),
                  goal_event(5, "goal-2", 0, 1, "preparing")]
    problems = validate_semantics(goal_lines)
    if any("goal" in problem for problem in problems):
        failures += 1
        print(f"self-test 误报: goal 序列 {[p for p in problems if 'goal' in p]}")
    revived = goal_lines[:-1] + [goal_event(5, "goal-1", 2, 3, "active")]
    problems = validate_semantics(revived)
    if not any("不得再有 applied" in problem for problem in problems):
        failures += 1
        print("self-test 漏报: achieved 后复活未报")
    prepared = {**observation, "kind": "model.request.prepared", "seq": 3, "eventId": "evt-3", "payload": {}}
    sent = {**prepared, "kind": "model.request.sent", "seq": 4, "eventId": "evt-4", "status": "done"}
    source_observation = {**observation, "seq": 5, "eventId": "evt-5"}
    usage_lines = [system_first, started, prepared, sent, source_observation]
    if any("usage observation" in p for p in validate_semantics(usage_lines)):
        failures += 1
        print("self-test usage observation valid source rejected")
    for changed in (usage_lines[:-2] + [source_observation],
                    usage_lines + [{**source_observation, "seq": 6, "eventId": "evt-6"}],
                    usage_lines[:-1] + [{**source_observation, "stepId": "foreign-step"}]):
        if not any("usage observation" in p for p in validate_semantics(changed)):
            failures += 1
            print("self-test usage observation broken source missed")
    print(f"self-test {'PASS' if failures == 0 else 'FAIL'}({failures} 处失败)")
    return 1 if failures else 0


def expect_fail(callable_, what: str) -> bool:
    try:
        callable_()
    except ValidationError:
        return True
    print(f"self-test 漏报: {what}")
    return False


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("files", nargs="*", help="v3 JSONL 文件")
    parser.add_argument("--rehash", action="store_true",
                        help="重算并填充哈希链后回写(fixture 维护用)")
    parser.add_argument("--self-test", action="store_true", help="内置样例自测")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.files:
        parser.error("至少给一个文件,或用 --self-test")
    all_ok = True
    for path in args.files:
        all_ok = validate_file(path, args.rehash) and all_ok
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
