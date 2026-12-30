// v3 语义校验实现。
#include "trajectory/v3/schema3.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include "api/usage_json.hpp"

#include "trajectory/blob_store.hpp"  // BlobRef 形状(T11-C 环境快照引用)

namespace lubancode::trajectory::v3 {

namespace {

Schema3Error Err(std::string code, std::string message) {
    return Schema3Error{std::move(code), std::move(message)};
}

bool JsonIsNonNegativeInt(const nlohmann::json& value) {
    return value.is_number_unsigned() ||
           (value.is_number_integer() && value.get<std::int64_t>() >= 0);
}

// 按 kind 要求的身份字段(§2.2/§四):kind 前缀 → (信封字段, 是否必选)。
struct IdRequirement {
    const char* envelope_field;
    bool required;
};
std::optional<IdRequirement> IdRequirementForKind(EventKindV3 kind) {
    using K = EventKindV3;
    const auto in = [kind](std::initializer_list<K> ks) {
        for (K k : ks) {
            if (k == kind) return true;
        }
        return false;
    };
    if (in({K::CompactRequested, K::CompactPending, K::CompactStarted, K::CompactRangeRetreated,
            K::CompactValidationStarted, K::CompactValidationCompleted, K::CompactApplied,
            K::CompactFailed, K::CompactCancelled, K::CompactRejected})) {
        return IdRequirement{"compactId", true};
    }
    if (in({K::ModelResponseStarted, K::ModelResponseDelta, K::ModelResponseCompleted,
            K::ModelResponseFailed, K::ModelResponseCancelled, K::ModelRequestSent,
            K::ModelRequestFailed})) {
        return IdRequirement{"requestId", true};
    }
    if (kind == K::ModelRequestPrepared || kind == K::ModelUsageAppended || kind == K::ModelUsageObserved) {
        return IdRequirement{"requestId", true};
    }
    if (in({K::ToolExecutionPending, K::ToolExecutionStarted, K::ToolExecutionWaiting,
            K::ToolExecutionResumed, K::ToolExecutionFinished, K::ToolExecutionFailed,
            K::ToolExecutionCancelled, K::ToolExecutionRejected, K::ToolExecutionUnknown,
            K::ToolResultPersisted, K::ToolResultPersistFailed, K::ToolResultSelected, K::ToolResultSummaryFinished})) {
        return IdRequirement{"actionId", true};
    }
    // 异步工具族(单 P0):tool.job.* 挂发起/观察该 job 的 Action(同
    // subagent.* 挂父工具 Action 的口径);tool.delivery.* 挂被投递结果的
    // Action。jobId/deliveryId 走 payload(同 goalId 口径,不占信封身份
    // 字段族);targetRequestId 用信封 requestId(不拿 deliveryId 代替)。
    if (in({K::ToolJobRegistered, K::ToolJobAdopted, K::ToolJobDispatched, K::ToolJobObserved,
            K::ToolJobCancelRequested, K::ToolDeliveryPrepared,
            K::ToolDeliveryAcknowledged, K::ToolDeliveryUncertain})) {
        return IdRequirement{"actionId", true};
    }
    if (in({K::HookDispatchRequested, K::HookPending, K::HookStarted, K::HookCompleted,
            K::HookFailed, K::HookCancelled, K::HookUnknown, K::HookSkipped,
            K::HookEffectsApplied, K::HookEffectsRejected, K::HookOutputProposed,
            K::HookContinuationConsumed})) {
        return IdRequirement{"hookDispatchId", true};
    }
    if (in({K::CommandReceived, K::CommandPending, K::CommandStarted, K::CommandCompleted,
            K::CommandFailed, K::CommandRejected, K::CommandCancelled, K::CommandUnknown})) {
        return IdRequirement{"commandId", true};
    }
    if (in({K::TaskStarted, K::TaskPending, K::TaskCompleted, K::TaskFailed,
            K::TaskCancelled})) {
        return IdRequirement{"taskId", true};
    }
    // T11-A 标题来源分家:title.requested/extracted 属自动生成流,必带
    // titleGenerationId;session.title.applied 的 manual/local 来源没有生成
    // 身份,伪造即造假——该 kind 的 titleGenerationId 改为可选(生成的
    // adopted 行带,manual/local 不带)。老档(#52 一族 manual 行带伪造号)
    // 读取兼容:字段在即认,不拒卷。
    if (in({K::TitleRequested, K::TitleExtracted})) {
        return IdRequirement{"titleGenerationId", true};
    }
    // subagent.* 挂父工具 Action(§4.31:spawn/wait/send/cancel 各自成调用)。
    if (in({K::SubagentSpawnRequested, K::SubagentLinked, K::SubagentObserved,
            K::SubagentSpawnFailed})) {
        return IdRequirement{"actionId", true};
    }
    return std::nullopt;
}

}  // namespace

// ---------------------------------------------------------------------------
// 引用与链
// ---------------------------------------------------------------------------

bool IsValidRef(const nlohmann::json& ref) {
    if (ref.is_string()) {
        return !ref.get<std::string>().empty();
    }
    if (!ref.is_object()) {
        return false;
    }
    // 跨会话五键(§3.1):sessionId/runId/id 为 string,seq 为整数,hash 为
    // 64 位十六进制。
    return ref.contains("sessionId") && ref.contains("runId") && ref.contains("seq") &&
           ref.contains("id") && ref.contains("hash") && ref["sessionId"].is_string() &&
           ref["runId"].is_string() && ref["seq"].is_number_integer() && ref["id"].is_string() &&
           ref["hash"].is_string() && IsHex64(ref["hash"].get<std::string>());
}

std::optional<Schema3Error> CheckRefField(std::string_view context, const nlohmann::json& payload,
                                          const char* key, bool required) {
    auto it = payload.find(key);
    if (it == payload.end()) {
        if (required) {
            return Err("schema3.missing_field",
                       std::string(context) + " payload 缺引用字段: " + key);
        }
        return std::nullopt;
    }
    if (!IsValidRef(*it)) {
        return Err("schema3.bad_ref",
                   std::string(context) + " 引用格式错: " + key);
    }
    return std::nullopt;
}

std::optional<Schema3Error> ValidateContextChain(std::string_view context,
                                                 const std::vector<nlohmann::json>& chain) {
    if (chain.empty()) {
        return Err("schema3.empty_chain", std::string(context) + " 链不能为空");
    }
    std::unordered_set<std::string> refs;
    std::unordered_map<std::string, std::string> prev_of;  // ref -> prevMessageRef
    for (const auto& node : chain) {
        if (!node.is_object() || !node.contains("messageRef") ||
            !node["messageRef"].is_string() || !node.contains("prevMessageRef")) {
            return Err("schema3.bad_chain_node",
                       std::string(context) + " 链节点须为 {messageRef, prevMessageRef}");
        }
        const std::string ref = node["messageRef"].get<std::string>();
        if (ref.empty()) {
            return Err("schema3.bad_chain_node", std::string(context) + " messageRef 非空");
        }
        if (!node["prevMessageRef"].is_null() && !node["prevMessageRef"].is_string()) {
            return Err("schema3.bad_chain_node",
                       std::string(context) + " prevMessageRef 应为 string 或 null");
        }
        if (!refs.insert(ref).second) {
            return Err("schema3.duplicate_chain_node",
                       std::string(context) + " 链内 messageRef 重复: " + ref);
        }
        prev_of[ref] =
            node["prevMessageRef"].is_null() ? std::string() : node["prevMessageRef"].get<std::string>();
    }
    // 根唯一、根前驱 null、非根前驱在链内、邻接一致、无环、连通。
    std::string root;
    int root_count = 0;
    for (const auto& [ref, prev] : prev_of) {
        if (prev.empty()) {
            ++root_count;
            root = ref;
        } else if (prev_of.find(prev) == prev_of.end()) {
            return Err("schema3.dangling_prev",
                       std::string(context) + " 前驱不在链内: " + ref + " -> " + prev);
        }
    }
    if (root_count != 1) {
        return Err("schema3.bad_root",
                   std::string(context) + " 根节点应恰有一个,实得 " + std::to_string(root_count));
    }
    for (std::size_t i = 0; i + 1 < chain.size(); ++i) {
        // 数组按根到尾序列化,邻接项必须与 prevMessageRef 一致(§4.30)。
        const std::string expect_prev =
            chain[i + 1]["prevMessageRef"].is_null()
                ? std::string()
                : chain[i + 1]["prevMessageRef"].get<std::string>();
        if (expect_prev != chain[i]["messageRef"].get<std::string>()) {
            return Err("schema3.chain_order_mismatch",
                       std::string(context) + " 链数组邻接与 prevMessageRef 不一致");
        }
    }
    if (!chain.empty() && !chain[0]["prevMessageRef"].is_null()) {
        return Err("schema3.bad_root", std::string(context) + " 首节点前驱应为 null");
    }
    // 环检查:从根走一遍,须遍历全部节点。
    std::unordered_set<std::string> visited;
    std::string cursor = root;
    std::unordered_map<std::string, std::string> next_of;
    for (std::size_t i = 0; i + 1 < chain.size(); ++i) {
        next_of[chain[i]["messageRef"].get<std::string>()] =
            chain[i + 1]["messageRef"].get<std::string>();
    }
    while (visited.insert(cursor).second) {
        auto it = next_of.find(cursor);
        if (it == next_of.end()) {
            break;
        }
        cursor = it->second;
    }
    if (visited.size() != chain.size()) {
        return Err("schema3.chain_not_connected",
                   std::string(context) + " 链存在环或分叉,未全连通");
    }
    return std::nullopt;
}

std::optional<Schema3Error> ValidateAppendedChain(std::string_view context,
                                                  const std::vector<nlohmann::json>& chain) {
    if (chain.empty()) {
        return Err("schema3.empty_chain", std::string(context) + " 追加链不能为空");
    }
    std::unordered_set<std::string> refs;
    for (const auto& node : chain) {
        if (!node.is_object() || !node.contains("messageRef") ||
            !node["messageRef"].is_string() || !node.contains("prevMessageRef")) {
            return Err("schema3.bad_chain_node",
                       std::string(context) + " 追加链节点须为 {messageRef, prevMessageRef}");
        }
        if (!refs.insert(node["messageRef"].get<std::string>()).second) {
            return Err("schema3.duplicate_chain_node",
                       std::string(context) + " 追加链内 messageRef 重复");
        }
    }
    // 首节点前驱非 null:追加必接旧尾(§4.30"首节点接旧尾")。
    if (chain[0]["prevMessageRef"].is_null()) {
        return Err("schema3.bad_append_root",
                   std::string(context) + " 追加链首节点前驱应为旧尾,不为 null");
    }
    for (std::size_t i = 0; i + 1 < chain.size(); ++i) {
        const auto& expect = chain[i + 1]["prevMessageRef"];
        if (expect.is_null() ||
            chain[i]["messageRef"].get<std::string>() != expect.get<std::string>()) {
            return Err("schema3.chain_order_mismatch",
                       std::string(context) + " 追加链邻接与 prevMessageRef 不一致");
        }
    }
    return std::nullopt;
}

std::optional<Schema3Error> CheckContextChainField(std::string_view context,
                                                   const nlohmann::json& payload,
                                                   const char* key) {
    auto it = payload.find(key);
    if (it == payload.end()) {
        return Err("schema3.missing_field", std::string(context) + " payload 缺链字段: " + key);
    }
    if (!it->is_array()) {
        return Err("schema3.bad_type", std::string(context) + " " + key + " 应为数组");
    }
    return ValidateContextChain(context, it->get<std::vector<nlohmann::json>>());
}

std::optional<Schema3Error> ValidateUsage(const nlohmann::json& usage) {
    if (usage.is_null()) {
        return std::nullopt;
    }
    if (!usage.is_object()) {
        return Err("schema3.bad_type", "usage 应为 object 或 null");
    }
    static constexpr std::array<std::string_view, 5> kKnownKeys = {
        "inputTokens", "outputTokens", "reasoningTokens", "cacheReadTokens", "cacheWriteTokens",
    };
    const auto& fields = usage.get_ref<const nlohmann::json::object_t&>();
    for (const std::string_view key : kKnownKeys) {
        const auto it = std::find_if(fields.begin(), fields.end(),
                                     [key](const auto& kv) { return kv.first == key; });
        if (it == fields.end()) {
            continue;
        }
        if (!JsonIsNonNegativeInt(it->second)) {
            return Err("schema3.bad_usage", "usage." + it->first + " 应为非负整数");
        }
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// P1 其余域的工具函数(工具结果/hook/subagent/降档)
// ---------------------------------------------------------------------------

// artifactRef(§3.1 六键):{artifactId,kind,path,sha256,bytes,mediaType};
// kind ∈ result_metadata|stdout|stderr|combined|raw_payload|report|image|blob。
std::optional<Schema3Error> ValidateArtifactRef(std::string_view context,
                                                const nlohmann::json& ref) {
    static constexpr std::array<std::string_view, 8> kKinds = {
        "result_metadata", "stdout", "stderr", "combined", "raw_payload", "report", "image", "blob",
    };
    if (!ref.is_object()) {
        return Err("schema3.bad_ref", std::string(context) + " artifactRef 应为 object");
    }
    for (const auto* key : {"artifactId", "kind", "path", "sha256", "bytes", "mediaType"}) {
        if (!ref.contains(key)) {
            return Err("schema3.missing_field",
                       std::string(context) + " artifactRef 缺字段: " + key);
        }
    }
    if (!ref["artifactId"].is_string() || ref["artifactId"].get<std::string>().empty() ||
        !ref["path"].is_string() || ref["path"].get<std::string>().empty() ||
        !ref["mediaType"].is_string()) {
        return Err("schema3.bad_ref", std::string(context) + " artifactRef 字段类型错");
    }
    if (!ref["kind"].is_string() ||
        std::find(kKinds.begin(), kKinds.end(), std::string_view(ref["kind"].get_ref<const std::string&>())) == kKinds.end()) {
        return Err("schema3.bad_enum", std::string(context) + " artifactRef.kind 未知");
    }
    if (!ref["sha256"].is_string() || !IsHex64(ref["sha256"].get<std::string>())) {
        return Err("schema3.bad_ref", std::string(context) + " artifactRef.sha256 应为 64 位十六进制");
    }
    if (!JsonIsNonNegativeInt(ref["bytes"])) {
        return Err("schema3.bad_ref", std::string(context) + " artifactRef.bytes 应为非负整数");
    }
    return std::nullopt;
}

namespace {

// result_ref 数组(§4.16):固定数组;每项六键 artifactRef;同文件不重复。
std::optional<Schema3Error> CheckArtifactRefArray(std::string_view context,
                                                  const nlohmann::json& payload,
                                                  const char* key, bool allow_empty) {
    auto it = payload.find(key);
    if (it == payload.end()) {
        return Err("schema3.missing_field", std::string(context) + " payload 缺字段: " + key);
    }
    if (!it->is_array()) {
        return Err("schema3.bad_type", std::string(context) + " " + key + " 应为数组(空也写 [])");
    }
    if (it->empty() && !allow_empty) {
        return Err("schema3.empty_result_refs", std::string(context) + " " + key + " 不能为空");
    }
    std::unordered_set<std::string> seen;
    for (const auto& ref : *it) {
        if (auto error = ValidateArtifactRef(context, ref)) {
            return error;
        }
        if (!seen.insert(ref["path"].get<std::string>()).second) {
            return Err("schema3.duplicate_artifact",
                       std::string(context) + " 同一文件在 " + key + " 里只列一次");
        }
    }
    return std::nullopt;
}

// 引用数组(如 sourceResultEventRefs/hookEffectEventRefs):每项须合法引用。
std::optional<Schema3Error> CheckRefArray(std::string_view context,
                                          const nlohmann::json& payload, const char* key,
                                          bool allow_empty) {
    auto it = payload.find(key);
    if (it == payload.end()) {
        return Err("schema3.missing_field", std::string(context) + " payload 缺字段: " + key);
    }
    if (!it->is_array()) {
        return Err("schema3.bad_type", std::string(context) + " " + key + " 应为数组");
    }
    if (it->empty() && !allow_empty) {
        return Err("schema3.empty_refs", std::string(context) + " " + key + " 不能为空");
    }
    for (const auto& ref : *it) {
        if (!IsValidRef(ref)) {
            return Err("schema3.bad_ref", std::string(context) + " " + key + " 内引用格式错");
        }
    }
    return std::nullopt;
}

// 工具族公共:payload.tool_call_id == 信封 actionId(§4.15 映射必校);
// attempt 正整数。
std::optional<Schema3Error> CheckToolPayload(std::string_view context, const EventLine& line,
                                             bool require_attempt) {
    if (!line.action_id.has_value()) {
        return Err("schema3.missing_field", std::string(context) + " 信封缺 actionId");
    }
    if (!line.payload.contains("tool_call_id") || !line.payload["tool_call_id"].is_string() ||
        line.payload["tool_call_id"].get<std::string>() != *line.action_id) {
        return Err("schema3.tool_call_id_mismatch",
                   std::string(context) + " payload.tool_call_id 须等于信封 actionId(§4.15)");
    }
    if (require_attempt) {
        if (!line.payload.contains("attempt") ||
            !JsonIsNonNegativeInt(line.payload["attempt"]) ||
            line.payload["attempt"].get<std::uint64_t>() < 1) {
            return Err("schema3.bad_type",
                       std::string(context) + " payload.attempt 应为从 1 起的正整数(§4.15)");
        }
    }
    return std::nullopt;
}

// payload 取必选非空 string。
std::optional<Schema3Error> CheckStringField(std::string_view context,
                                             const nlohmann::json& payload, const char* key) {
    auto it = payload.find(key);
    if (it == payload.end()) {
        return Err("schema3.missing_field", std::string(context) + " payload 缺字段: " + key);
    }
    if (!it->is_string() || it->get<std::string>().empty()) {
        return Err("schema3.bad_type", std::string(context) + " " + key + " 应为非空 string");
    }
    return std::nullopt;
}

// 子会话引用(§4.31):{sessionId, runId, journalPath} 三键。
std::optional<Schema3Error> CheckChildSessionRef(std::string_view context,
                                                 const nlohmann::json& payload) {
    auto it = payload.find("childSessionRef");
    if (it == payload.end() || !it->is_object()) {
        return Err("schema3.missing_field",
                   std::string(context) + " payload.childSessionRef 应为 object");
    }
    for (const auto* key : {"sessionId", "runId", "journalPath"}) {
        if (!it->contains(key) || !(*it)[key].is_string() || (*it)[key].get<std::string>().empty()) {
            return Err("schema3.bad_ref",
                       std::string(context) + " childSessionRef." + std::string(key) +
                           " 应为非空 string(§4.31)");
        }
    }
    return std::nullopt;
}

// 子账检查点(§4.31):{sessionId, runId, seq, lineHash}——固定子账前缀。
std::optional<Schema3Error> CheckChildCheckpointRef(std::string_view context,
                                                    const nlohmann::json& payload) {
    auto it = payload.find("childCheckpointRef");
    if (it == payload.end() || !it->is_object()) {
        return Err("schema3.missing_field",
                   std::string(context) + " payload.childCheckpointRef 应为 object");
    }
    for (const auto* key : {"sessionId", "runId"}) {
        if (!it->contains(key) || !(*it)[key].is_string() || (*it)[key].get<std::string>().empty()) {
            return Err("schema3.bad_ref",
                       std::string(context) + " childCheckpointRef." + std::string(key) +
                           " 应为非空 string");
        }
    }
    if (!it->contains("seq") || !JsonIsNonNegativeInt((*it)["seq"])) {
        return Err("schema3.bad_ref", std::string(context) + " childCheckpointRef.seq 应为非负整数");
    }
    if (!it->contains("lineHash") || !(*it)["lineHash"].is_string() ||
        !IsHex64((*it)["lineHash"].get<std::string>())) {
        return Err("schema3.bad_ref",
                   std::string(context) + " childCheckpointRef.lineHash 应为 64 位十六进制");
    }
    return std::nullopt;
}

// ---- 异步工具族(单 P0;合同与 fixture 已验,生产未接) ----

// wireCallRef(单 §5):provider/wire/callId 非空 string + async 布尔(原生
// 调用的 async 标记);responseId/itemId 可选 string。native_deferred 的
// 原调用身份必带;job_handle 的来源调用可带。
std::optional<Schema3Error> CheckWireCallRef(std::string_view context,
                                             const nlohmann::json& payload, bool required) {
    auto it = payload.find("wireCallRef");
    if (it == payload.end()) {
        if (required) {
            return Err("schema3.missing_field",
                       std::string(context) + " payload 缺 wireCallRef(native_deferred 必带)");
        }
        return std::nullopt;
    }
    if (!it->is_object()) {
        return Err("schema3.bad_type", std::string(context) + " wireCallRef 应为 object");
    }
    for (const auto* key : {"provider", "wire", "callId"}) {
        if (!it->contains(key) || !(*it)[key].is_string() ||
            (*it)[key].get<std::string>().empty()) {
            return Err("schema3.bad_ref",
                       std::string(context) + " wireCallRef." + std::string(key) +
                           " 应为非空 string(单 §5)");
        }
    }
    if (!it->contains("async") || !(*it)["async"].is_boolean()) {
        return Err("schema3.bad_type",
                   std::string(context) + " wireCallRef.async 应为 boolean(原生 async 标记)");
    }
    for (const auto* key : {"responseId", "itemId"}) {
        if (it->contains(key) && !(*it)[key].is_string()) {
            return Err("schema3.bad_type",
                       std::string(context) + " wireCallRef." + std::string(key) +
                           " 应为 string");
        }
    }
    return std::nullopt;
}

// executionPolicy(单 §4:执行策略单独记;字段集拟议待 P1 确认,这里只钉
// 已知键的类型,不钉枚举——side_effect_class 等语义归 P1 定案)。
std::optional<Schema3Error> CheckExecutionPolicy(std::string_view context,
                                                 const nlohmann::json& payload) {
    auto it = payload.find("executionPolicy");
    if (it == payload.end()) {
        return std::nullopt;
    }
    if (!it->is_object()) {
        return Err("schema3.bad_type", std::string(context) + " executionPolicy 应为 object");
    }
    if (it->contains("allow_background") && !(*it)["allow_background"].is_boolean()) {
        return Err("schema3.bad_type", "executionPolicy.allow_background 应为 boolean");
    }
    for (const auto* key : {"side_effect_class", "retry_policy", "resume_policy"}) {
        if (it->contains(key) && (!(*it)[key].is_string() ||
                                  (*it)[key].get<std::string>().empty())) {
            return Err("schema3.bad_type",
                       std::string(context) + " executionPolicy." + std::string(key) +
                           " 应为非空 string");
        }
    }
    if (it->contains("resource_keys")) {
        if (!(*it)["resource_keys"].is_array()) {
            return Err("schema3.bad_type", "executionPolicy.resource_keys 应为数组");
        }
        for (const auto& key : (*it)["resource_keys"]) {
            if (!key.is_string() || key.get<std::string>().empty()) {
                return Err("schema3.bad_type", "executionPolicy.resource_keys 项应为非空 string");
            }
        }
    }
    for (const auto* key : {"deadline_ms", "max_output_bytes"}) {
        if (it->contains(key) && !JsonIsNonNegativeInt((*it)[key])) {
            return Err("schema3.bad_type",
                       std::string(context) + " executionPolicy." + std::string(key) +
                           " 应为非负整数");
        }
    }
    return std::nullopt;
}

// 能力快照 basis(单 §4):provider/wire/model 必带;endpoint/toolName/
// runtimeConfigRef 可选 string;toolDeclarationHash 可选 hex64。
std::optional<Schema3Error> CheckCapabilityBasis(std::string_view context,
                                                 const nlohmann::json& payload) {
    auto it = payload.find("basis");
    if (it == payload.end() || !it->is_object()) {
        return Err("schema3.missing_field",
                   std::string(context) + " payload.basis 应为 object(判定依据留档)");
    }
    for (const auto* key : {"provider", "wire", "model"}) {
        if (!it->contains(key) || !(*it)[key].is_string() ||
            (*it)[key].get<std::string>().empty()) {
            return Err("schema3.bad_type",
                       std::string(context) + " basis." + std::string(key) + " 应为非空 string");
        }
    }
    for (const auto* key : {"endpoint", "toolName", "runtimeConfigRef"}) {
        if (it->contains(key) && (!(*it)[key].is_string() ||
                                  (*it)[key].get<std::string>().empty())) {
            return Err("schema3.bad_type",
                       std::string(context) + " basis." + std::string(key) + " 应为非空 string");
        }
    }
    if (it->contains("toolDeclarationHash")) {
        if (!(*it)["toolDeclarationHash"].is_string() ||
            !IsHex64((*it)["toolDeclarationHash"].get<std::string>())) {
            return Err("schema3.bad_type",
                       "basis.toolDeclarationHash 应为 64 位十六进制");
        }
    }
    return std::nullopt;
}

// 能力快照 verdicts(单 §4 能力三态):非空 object;每项 {status:
// unknown|verified|unsupported, evidence?: string}。能力名不钉死枚举
//(native_deferred/job_handle/parallel_tool_calls 为已用名,新增随 P1)。
std::optional<Schema3Error> CheckCapabilityVerdicts(std::string_view context,
                                                    const nlohmann::json& payload) {
    auto it = payload.find("verdicts");
    if (it == payload.end() || !it->is_object() || it->empty()) {
        return Err("schema3.bad_type",
                   std::string(context) + " payload.verdicts 应为非空 object");
    }
    static constexpr std::array<std::string_view, 3> kStatuses = {
        "unknown", "verified", "unsupported"};
    for (auto verdict = it->begin(); verdict != it->end(); ++verdict) {
        if (!verdict.value().is_object() || !verdict.value().contains("status") ||
            !verdict.value()["status"].is_string() ||
            std::find(kStatuses.begin(), kStatuses.end(), std::string_view(verdict.value()["status"].get_ref<const std::string&>())) == kStatuses.end()) {
            return Err("schema3.bad_enum",
                       std::string(context) + " verdicts." + verdict.key() +
                           ".status 应为 unknown|verified|unsupported(单 §4)");
        }
        if (verdict.value().contains("evidence") &&
            (!verdict.value()["evidence"].is_string() ||
             verdict.value()["evidence"].get<std::string>().empty())) {
            return Err("schema3.bad_type",
                       std::string(context) + " verdicts." + verdict.key() +
                           ".evidence 应为非空 string");
        }
    }
    return std::nullopt;
}

// job 模式(单 §4 三种协议模式;inline 不注册 job——注册了就把"任务存在"
// 与"调用配对"搅浑,故枚举只收 job_handle|native_deferred)。
std::optional<Schema3Error> CheckJobMode(std::string_view context, const nlohmann::json& payload,
                                         std::string* mode_out = nullptr) {
    auto it = payload.find("mode");
    if (it == payload.end() || !it->is_string()) {
        return Err("schema3.missing_field",
                   std::string(context) + " payload.mode 应为 job_handle|native_deferred");
    }
    const std::string mode = it->get<std::string>();
    if (mode != "job_handle" && mode != "native_deferred") {
        return Err("schema3.bad_enum",
                   std::string(context) + " mode 应为 job_handle|native_deferred,inline 不注册 job");
    }
    if (mode_out != nullptr) {
        *mode_out = mode;
    }
    return std::nullopt;
}

// job 观测状态(单 §6 执行投影;unknown 是投影状态,不是信封 status)。
std::optional<Schema3Error> CheckObservedStatus(std::string_view context,
                                                const nlohmann::json& payload) {
    static constexpr std::array<std::string_view, 8> kStatuses = {
        "registered", "queued", "running", "succeeded", "failed", "cancelled", "unknown",
        "awaiting_approval"};
    auto it = payload.find("observedStatus");
    if (it == payload.end() || !it->is_string() ||
        std::find(kStatuses.begin(), kStatuses.end(), std::string_view(it->get_ref<const std::string&>())) == kStatuses.end()) {
        return Err("schema3.bad_enum",
                   std::string(context) + " payload.observedStatus 应为 registered|queued|"
                                          "running|succeeded|failed|cancelled|unknown|"
                                          "awaiting_approval(单 §6)");
    }
    return std::nullopt;
}

// 信封 requestId 必带(tool.delivery.*:targetRequestId 用信封字段,单 §5)。
std::optional<Schema3Error> CheckRequestIdEnvelope(std::string_view context,
                                                   const EventLine& line) {
    if (!line.request_id.has_value() || line.request_id->empty()) {
        return Err("schema3.missing_field",
                   std::string(context) + " 必带信封 requestId(targetRequestId,单 §5)");
    }
    return std::nullopt;
}

}  // namespace

// ---------------------------------------------------------------------------
// message 行
// ---------------------------------------------------------------------------

std::optional<Schema3Error> ValidateMessageLine(const MessageLine& line) {
    auto role = MessageRoleFromName(line.message.value("role", ""));
    if (!role.has_value()) {
        return Err("schema3.bad_role", "message.role 须为 system/user/assistant/tool");
    }
    switch (*role) {
        case MessageRole::System: {
            if (line.turn_id.has_value()) {
                return Err("schema3.system_turn_not_null", "system 消息 turnId 恒为 null");
            }
            if (!line.system_meta.has_value() || !line.system_meta->is_object()) {
                return Err("schema3.missing_field", "system 消息必带 systemMeta");
            }
            if (line.purpose != MessagePurpose::Conversation &&
                line.purpose != MessagePurpose::Compact &&
                line.purpose != MessagePurpose::GoalEvaluation &&
                line.purpose != MessagePurpose::ActionSummary &&
                line.purpose != MessagePurpose::MemoryExtract &&
                line.purpose != MessagePurpose::SideQuestion &&
                // T11-A(§4.34):自动起名的旁路 system(标题精炼提示词),
                // schema 纯追加放行;归首问主回合,不进 main 链。
                line.purpose != MessagePurpose::SessionTitle) {
                return Err("schema3.bad_purpose",
                           "system 消息 purpose 只能是 conversation/compact/goal_evaluation/action_summary/"
                           "memory_extract/side_question 或 session_title");
            }
            break;
        }
        case MessageRole::User: {
            if (line.purpose == MessagePurpose::ContextSummary) {
                if (line.turn_id.has_value()) {
                    return Err("schema3.summary_turn_not_null",
                               "注入摘要 turnId=null(§4.6),不冒充真人回合");
                }
                if (!line.source_message_ref.has_value()) {
                    return Err("schema3.missing_field",
                               "context_summary 摘要必带 sourceMessageRef 指回候选产物");
                }
            } else if (!line.turn_id.has_value()) {
                // compact prompt(user)归内部回合,turnId 必有值;session_title
                // prompt 归首 query 的 turn(§4.34)。
                return Err("schema3.missing_field", "user 消息 turnId 必填(摘要除外)");
            }
            break;
        }
        case MessageRole::Assistant: {
            if (!line.turn_id.has_value()) {
                return Err("schema3.missing_field", "assistant 消息 turnId 必填");
            }
            if (!line.request_id.has_value()) {
                return Err("schema3.missing_field", "assistant 必带 requestId(§4.44)");
            }
            if (!line.provider.has_value() || !line.wire.has_value() ||
                !line.model.has_value()) {
                return Err("schema3.missing_source",
                           "assistant 必带 provider/wire/model(§4.44)");
            }
            if (!line.response_model.has_value()) {
                return Err("schema3.missing_field",
                           "assistant 必带 responseModel 键(缺失实报为 null)");
            }
            if (!line.usage.has_value()) {
                return Err("schema3.missing_field",
                           "assistant 必带 usage 键(缺实报为 null,不补 0)");
            }
            if (auto error = ValidateUsage(*line.usage)) {
                return error;
            }
            break;
        }
        case MessageRole::Tool: {
            if (!line.turn_id.has_value() || !line.action_id.has_value()) {
                return Err("schema3.missing_field", "tool 消息必带 turnId 与 actionId");
            }
            if (!line.message.contains("tool_call_id") ||
                !line.message["tool_call_id"].is_string() ||
                line.message["tool_call_id"].get<std::string>() != *line.action_id) {
                return Err("schema3.tool_call_id_mismatch",
                           "message.tool_call_id 须等于信封 actionId(§4.15)");
            }
            // §1.2.1:tool content 为 string(模型可见的最终预览文本)。
            if (!line.message.contains("content") || !line.message["content"].is_string()) {
                return Err("schema3.bad_type", "tool 消息 content 应为 string(§1.2.1)");
            }
            break;
        }
    }
    // 降档派生消息(§4.38):同执行结果的更短预览版本,origin 固定
    // context_runtime,不冒充新执行、不增加工具次数。
    if (line.source_tool_message_ref.has_value() &&
        line.origin != MessageOrigin::ContextRuntime) {
        return Err("schema3.bad_origin",
                   "带 sourceToolMessageRef 的派生消息 origin 须为 context_runtime(§4.38)");
    }
    // 内部回合(compact)消息必带 compactId(§4.5)。
    if (line.purpose == MessagePurpose::Compact && !line.compact_id.has_value()) {
        return Err("schema3.missing_field", "purpose=compact 的消息必带 compactId");
    }
    if (line.purpose == MessagePurpose::ContextSummary && !line.compact_id.has_value()) {
        return Err("schema3.missing_field", "context_summary 摘要必带 compactId");
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// event 行
// ---------------------------------------------------------------------------

std::optional<Schema3Error> ValidateEventLine(const EventLine& line) {
    // kind ↔ status 固定映射(§2.2)。
    auto required_status = RequiredStatusForKind(line.kind);
    if (required_status.has_value()) {
        if (!line.status.has_value()) {
            return Err("schema3.missing_field",
                       std::string("kind ") + EventKindV3Name(line.kind) +
                           " 必带 status=" + OpStatusName(*required_status));
        }
        if (*line.status != *required_status) {
            return Err("schema3.status_kind_mismatch",
                       std::string("kind ") + EventKindV3Name(line.kind) + " 的 status 须为 " +
                           OpStatusName(*required_status) + ",实得 " +
                           OpStatusName(*line.status));
        }
    } else if (line.status.has_value()) {
        return Err("schema3.status_kind_mismatch",
                   std::string("kind ") + EventKindV3Name(line.kind) + " 不携带 status 字段");
    }
    // 按 kind 的必选身份字段。
    if (auto requirement = IdRequirementForKind(line.kind)) {
        const std::optional<std::string>* value = nullptr;
        std::string field = requirement->envelope_field;
        if (field == "compactId") value = &line.compact_id;
        else if (field == "requestId") value = &line.request_id;
        else if (field == "actionId") value = &line.action_id;
        else if (field == "hookDispatchId") value = &line.hook_dispatch_id;
        else if (field == "commandId") value = &line.command_id;
        else if (field == "taskId") value = &line.task_id;
        else if (field == "titleGenerationId") value = &line.title_generation_id;
        if (value != nullptr && requirement->required && !value->has_value()) {
            return Err("schema3.missing_field",
                       std::string("kind ") + EventKindV3Name(line.kind) + " 必带 " + field);
        }
    }
    using K = EventKindV3;
    const std::string kind_name = EventKindV3Name(line.kind);
    if (line.kind == K::CompactStarted || line.kind == K::CompactApplied) {
        if (auto scope = line.payload.find("stepScope"); scope != line.payload.end()) {
            if (!scope->is_object()) return Err("schema3.bad_type", "stepScope must be an object");
            if (!scope->empty()) {
                if (!scope->contains("turnId") || !(*scope)["turnId"].is_string() ||
                    (*scope)["turnId"].get<std::string>().empty() ||
                    !scope->contains("stepIds") || !(*scope)["stepIds"].is_array() ||
                    (*scope)["stepIds"].empty() || !scope->contains("prefixChanged") ||
                    !(*scope)["prefixChanged"].is_boolean() || !(*scope)["prefixChanged"].get<bool>())
                    return Err("schema3.bad_step_scope", "stepScope requires turn, steps and changed prefix");
                std::unordered_set<std::string> steps;
                for (const auto& id : (*scope)["stepIds"]) {
                    if (!id.is_string() || id.get<std::string>().empty() ||
                        !steps.insert(id.get<std::string>()).second)
                        return Err("schema3.bad_step_scope", "stepIds must be unique nonempty identities");
                }
            }
        }
    }
    // 关键 payload 子字段(§四;完整载荷表归领域层)。
    if (line.kind == K::ModelUsageObserved) {
        const auto& p = line.payload;
        const auto numbers = p.find("numbers"), id = p.find("providerResponseId");
        if (!line.turn_id || !line.step_id || !api::usage_json::Unsigned(api::usage_json::Member(p, "version"), 1) ||
            p["version"] != 1 ||
            numbers == p.end() || !numbers->is_array() || numbers->size() != 5 || id == p.end() ||
            !p.contains("reportedByProvider") || !p["reportedByProvider"].is_boolean() ||
            !p.contains("incomplete") || !p["incomplete"].is_boolean())
            return Err("schema3.bad_usage_observation", "usage observation shape differs");
        std::array<std::int64_t, 5> values{};
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (!api::usage_json::Signed(&(*numbers)[i])) return Err("schema3.bad_usage_observation", "usage observation number differs");
            values[i] = (*numbers)[i].get<std::int64_t>();
        }
        if (!id->is_null() && (!id->is_string() ||
            !api::usage_observation::TextFits(id->get_ref<const std::string&>(), ::lubancore::usage::v1::kMaxResponseIdBytes, true)))
            return Err("schema3.bad_usage_observation", "usage observation response ID differs");
        api::Usage selected; api::usage_aggregation::Assign(selected, values);
        if (p.contains("observation") && (p.contains("observationError") || !api::usage_json::Decode(p["observation"], selected)))
            return Err("schema3.bad_usage_observation", "usage observation material differs");
        if (p.contains("observationError") && (!p["incomplete"].get<bool>() || !p["observationError"].is_string() ||
            !api::usage_observation::TextFits(p["observationError"].get_ref<const std::string&>(), ::lubancore::usage::v1::kMaxPathBytes, true)))
            return Err("schema3.bad_usage_observation", "usage observation error differs");
    } else if (line.kind == K::ModelRequestPrepared) {
        for (const auto* key : {"contextId", "contextRevision", "systemMessageRef",
                                "inputMessageRefs", "readThroughSeq", "readThroughHash"}) {
            if (!line.payload.contains(key)) {
                return Err("schema3.missing_field",
                           "model.request.prepared payload 缺字段: " + std::string(key));
            }
        }
        if (!line.payload["inputMessageRefs"].is_array() ||
            !line.payload["contextRevision"].is_number_integer() ||
            !line.payload["readThroughSeq"].is_number_integer()) {
            return Err("schema3.bad_type",
                       "model.request.prepared 的 inputMessageRefs/contextRevision/"
                       "readThroughSeq 类型错");
        }
        for (const auto& ref : line.payload["inputMessageRefs"]) {
            if (!IsValidRef(ref)) {
                return Err("schema3.bad_ref", "inputMessageRefs 引用格式错");
            }
        }
        if (!line.turn_id.has_value() || !line.step_id.has_value()) {
            return Err("schema3.missing_field",
                       "model.request.prepared 必带 turnId 与 stepId(§4.4)");
        }
    } else if (line.kind == K::CompactRangeRetreated) {
        // §4.64 回退事件:计划修订号与本次退出的引用必须可追;退出引用
        // 不等于 removedMessageRefs,只有成功 applied 后被摘要替代的前缀
        // 才进 removed。
        for (const auto* key : {"planRevision", "retreatedMessageRefs"}) {
            if (!line.payload.contains(key)) {
                return Err("schema3.missing_field",
                           "compact.range.retreated payload 缺字段: " + std::string(key));
            }
        }
        if (!line.payload["planRevision"].is_number_integer() ||
            !line.payload["retreatedMessageRefs"].is_array()) {
            return Err("schema3.bad_type",
                       "compact.range.retreated 的 planRevision 应为整数、"
                       "retreatedMessageRefs 应为数组");
        }
    } else if (line.kind == K::CompactApplied) {
        for (const auto* key :
             {"sourceContextRevision", "newContextRevision", "oldStateHash", "newStateHash",
              "summaryMessageRef", "validationEventRef", "removedMessageRefs",
              "retainedMessageRefs", "protectedTurnIds", "contextId", "contextChain",
              "contextTokensBefore", "contextTokensAfter", "tokenMetric", "trigger"}) {
            if (!line.payload.contains(key)) {
                return Err("schema3.missing_field",
                           "compact.applied payload 缺字段: " + std::string(key));
            }
        }
        if (auto error = CheckContextChainField("compact.applied", line.payload)) {
            return error;
        }
        if (!line.payload["removedMessageRefs"].is_array() ||
            !line.payload["retainedMessageRefs"].is_array() ||
            !line.payload["protectedTurnIds"].is_array()) {
            return Err("schema3.bad_type", "compact.applied 清单字段应为数组");
        }
    } else if (line.kind == K::ContextInputApplied) {
        for (const auto* key :
             {"contextId", "beforeRevision", "afterRevision", "appendedChain",
              "addedMessageRefs"}) {
            if (!line.payload.contains(key)) {
                return Err("schema3.missing_field",
                           "context.input.applied payload 缺字段: " + std::string(key));
            }
        }
        // appendedChain 是追加片段(首节点接旧尾),不适用"根唯一"的全链
        // 校验;单独验非空/无重复/邻接一致。
        const auto& appended = line.payload.at("appendedChain");
        if (!appended.is_array()) {
            return Err("schema3.bad_type", "appendedChain 应为数组");
        }
        if (auto error = ValidateAppendedChain("context.input.applied",
                                               appended.get<std::vector<nlohmann::json>>())) {
            return error;
        }
        if (!line.payload["addedMessageRefs"].is_array()) {
            return Err("schema3.bad_type", "addedMessageRefs 应为数组");
        }
    } else if (line.kind == K::ContextSystemApplied) {
        for (const auto* key :
             {"contextId", "beforeRevision", "afterRevision", "rootMessageRef", "contextChain"}) {
            if (!line.payload.contains(key)) {
                return Err("schema3.missing_field",
                           "context.system.applied payload 缺字段: " + std::string(key));
            }
        }
        if (auto error = CheckContextChainField("context.system.applied", line.payload)) {
            return error;
        }
    } else if (line.kind == K::SessionStarted) {
        if (!line.payload.contains("context") || !line.payload["context"].is_object()) {
            return Err("schema3.missing_field", "session.started payload 缺 context(修订 1 链)");
        }
        const auto& context = line.payload["context"];
        for (const auto* key : {"contextId", "revision", "contextChain"}) {
            if (!context.contains(key)) {
                return Err("schema3.missing_field",
                           "session.started.context 缺字段: " + std::string(key));
            }
        }
        if (auto error = CheckContextChainField("session.started", context)) {
            return error;
        }
    } else if (line.kind == K::SystemChange) {
        for (const auto* key : {"cause", "oldSystemMessageRef", "settingsVersion",
                                "systemChanged"}) {
            if (!line.payload.contains(key)) {
                return Err("schema3.missing_field",
                           "system.change payload 缺字段: " + std::string(key));
            }
        }
        if (!line.payload["systemChanged"].is_boolean()) {
            return Err("schema3.bad_type", "system.change.systemChanged 应为布尔");
        }
    } else if (line.kind == K::ModelResponseDelta) {
        for (const auto* key : {"requestId", "streamId", "messageId", "sequence", "deltaType"}) {
            if (!line.payload.contains(key)) {
                return Err("schema3.missing_field",
                           "model.response.delta payload 缺字段: " + std::string(key));
            }
        }
        if (!line.payload["sequence"].is_number_integer()) {
            return Err("schema3.bad_type", "model.response.delta.sequence 应为整数");
        }
    } else if (line.kind == K::ModelResponseStarted) {
        for (const auto* key : {"requestId", "streamId", "messageId"}) {
            if (!line.payload.contains(key)) {
                return Err("schema3.missing_field",
                           "model.response.started payload 缺字段: " + std::string(key));
            }
        }
    } else if (line.kind == K::ToolExecutionPending) {
        if (line.payload.contains("preparedOnly") && !line.payload["preparedOnly"].is_boolean())
            return Err("schema3.bad_type", "tool.execution.pending.preparedOnly 应为 boolean");
        // §4.14:已接纳待执行,必须带 reason(queued/approval/dependency/backoff)。
        if (auto error = CheckToolPayload(kind_name, line, true)) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "reason")) {
            return error;
        }
    } else if (line.kind == K::ToolExecutionStarted) {
        // §4.15/§4.18:越过准入栅栏时 effective_args 已另存快照。
        if (auto error = CheckToolPayload(kind_name, line, true)) {
            return error;
        }
        if (auto error = CheckRefField(kind_name, line.payload, "effectiveArgsRef", true)) {
            return error;
        }
    } else if (line.kind == K::ToolExecutionWaiting) {
        // §2.2/§4.14:执行中等待外部条件,须带 reason 与可恢复等待引用。
        if (auto error = CheckToolPayload(kind_name, line, true)) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "reason")) {
            return error;
        }
        if (auto error = CheckRefField(kind_name, line.payload, "waitRef", true)) {
            return error;
        }
    } else if (line.kind == K::ToolExecutionResumed) {
        if (auto error = CheckToolPayload(kind_name, line, true)) {
            return error;
        }
    } else if (line.kind == K::ToolExecutionFinished) {
        if (auto error = CheckToolPayload(kind_name, line, true)) {
            return error;
        }
        // exit_code:进程工具为整数;非进程工具缺省;退出未知为 null(§4.16)。
        if (line.payload.contains("exit_code") && !line.payload["exit_code"].is_number_integer() &&
            !line.payload["exit_code"].is_null()) {
            return Err("schema3.bad_type", "tool.execution.finished.exit_code 应为整数或 null");
        }
    } else if (line.kind == K::ToolExecutionFailed) {
        if (auto error = CheckToolPayload(kind_name, line, true)) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "error_code")) {
            return error;
        }
    } else if (line.kind == K::ToolExecutionCancelled) {
        if (auto error = CheckToolPayload(kind_name, line, false)) {
            return error;
        }
        // §4.14:区分执行前取消与执行中取消。
        if (auto error = CheckStringField(kind_name, line.payload, "phase")) {
            return error;
        }
        if (line.payload["phase"].get_ref<const std::string&>() != "before_started" &&
            line.payload["phase"].get_ref<const std::string&>() != "during_execution") {
            return Err("schema3.bad_enum",
                       "cancelled.phase 应为 before_started|during_execution(§4.14)");
        }
    } else if (line.kind == K::ToolExecutionRejected) {
        // 参数/权限/准入拒绝:没有执行,不必带 attempt。
        if (auto error = CheckToolPayload(kind_name, line, false)) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "reason")) {
            return error;
        }
    } else if (line.kind == K::ToolExecutionUnknown) {
        if (auto error = CheckToolPayload(kind_name, line, true)) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "reason")) {
            return error;
        }
    } else if (line.kind == K::ToolResultPersisted) {
        if (auto error = CheckToolPayload(kind_name, line, true)) {
            return error;
        }
        if (auto error = CheckArtifactRefArray(kind_name, line.payload, "result_ref", false)) {
            return error;
        }
        if (auto error = CheckRefField(kind_name, line.payload, "executionEventRef", true)) {
            return error;
        }
    } else if (line.kind == K::ToolResultPersistFailed) {
        if (auto error = CheckToolPayload(kind_name, line, true)) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "reason")) {
            return error;
        }
    } else if (line.kind == K::ToolResultSummaryFinished) {
        if (auto error = CheckToolPayload(kind_name, line, false)) return error;
        if (auto error = CheckRefArray(kind_name, line.payload, "sourceResultEventRefs", false)) return error;
        if (auto error = CheckRefArray(kind_name, line.payload, "candidateMessageRefs", true)) return error;
        if (auto error = CheckStringField(kind_name, line.payload, "state")) return error;
        const auto state = line.payload.at("state").get<std::string>();
        if (state != "accepted" && state != "rejected" && state != "failed" && state != "cancelled") {
            return Err("schema3.bad_enum", "action summary state is invalid");
        }
        for (const char* key : {"sourceContextRevision", "modelCalls", "outputBytes", "budgetBytes"}) {
            if (!line.payload.contains(key) || !JsonIsNonNegativeInt(line.payload.at(key))) {
                return Err("schema3.bad_type", std::string("action summary missing integer: ") + key);
            }
        }
        if (state == "accepted") {
            if (line.payload.at("candidateMessageRefs").empty() ||
                line.payload.at("outputBytes").get<std::uint64_t>() > line.payload.at("budgetBytes").get<std::uint64_t>()) {
                return Err("schema3.invalid_summary_candidate", "accepted summary needs a bounded candidate");
            }
            if (auto error = CheckStringField(kind_name, line.payload, "previewSha256")) return error;
            if (!IsHex64(line.payload.at("previewSha256").get<std::string>())) {
                return Err("schema3.invalid_summary_hash", "accepted summary requires SHA-256 hex");
            }
        }
    } else if (line.kind == K::ToolResultSelected) {
        if (auto error = CheckToolPayload(kind_name, line, false)) {
            return error;
        }
        if (auto error = CheckRefArray(kind_name, line.payload, "sourceResultEventRefs", false)) {
            return error;
        }
        if (auto error = CheckRefArray(kind_name, line.payload, "hookEffectEventRefs", true)) {
            return error;
        }
        if (line.payload.contains("summaryEventRef")) {
            if (auto error = CheckRefField(kind_name, line.payload, "summaryEventRef", false)) return error;
        }
        // §4.23:最终有效结果;hook 替代与宿主配对错误各有名目。
        if (auto error = CheckStringField(kind_name, line.payload, "effectiveOutcome")) {
            return error;
        }
        const std::string outcome = line.payload["effectiveOutcome"].get<std::string>();
        if (outcome != "done" && outcome != "failed" && outcome != "substituted" &&
            outcome != "error") {
            return Err("schema3.bad_enum",
                       "effectiveOutcome 应为 done|failed|substituted|error(§4.23)");
        }
    } else if (line.kind == K::HookDispatchRequested) {
        if (auto error = CheckStringField(kind_name, line.payload, "hookPoint")) {
            return error;
        }
    } else if (line.kind == K::HookStarted) {
        for (const auto* key : {"hookInvocationId", "hookId", "handlerKind"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) {
                return error;
            }
        }
    } else if (line.kind == K::HookCompleted) {
        for (const auto* key : {"hookInvocationId", "hookId"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) {
                return error;
            }
        }
    } else if (line.kind == K::HookFailed) {
        if (auto error = CheckStringField(kind_name, line.payload, "error_code")) {
            return error;
        }
    } else if (line.kind == K::HookCancelled || line.kind == K::HookUnknown ||
               line.kind == K::HookSkipped) {
        if (auto error = CheckStringField(kind_name, line.payload, "reason")) {
            return error;
        }
    } else if (line.kind == K::HookEffectsApplied) {
        if (auto error = CheckStringField(kind_name, line.payload, "effectType")) {
            return error;
        }
    } else if (line.kind == K::HookEffectsRejected) {
        if (auto error = CheckStringField(kind_name, line.payload, "effectType")) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "reason")) {
            return error;
        }
    } else if (line.kind == K::HookOutputProposed) {
        // §7.1:候选先存(proposed),不冒充 handler 已完成。phase ∈
        // before_next/after_next/short_circuit;candidate 为候选正文(引用)。
        for (const auto* key : {"hookInvocationId", "phase"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) {
                return error;
            }
        }
        const std::string phase = line.payload["phase"].get<std::string>();
        if (phase != "before_next" && phase != "after_next" && phase != "short_circuit") {
            return Err("schema3.bad_enum",
                       "hook.output.proposed 的 phase 应为 before_next|after_next|short_circuit(§7.1)");
        }
    } else if (line.kind == K::HookContinuationConsumed) {
        // §7.1:一次性执行权消费;不以消费记录冒充下游真的执行或完成。
        if (auto error = CheckStringField(kind_name, line.payload, "hookInvocationId")) {
            return error;
        }
    } else if (line.kind == K::SubagentSpawnRequested) {
        if (auto error = CheckStringField(kind_name, line.payload, "taskId")) {
            return error;
        }
        if (auto error = CheckChildSessionRef(kind_name, line.payload)) {
            return error;
        }
        if (!line.payload.contains("attempt") ||
            !JsonIsNonNegativeInt(line.payload["attempt"]) ||
            line.payload["attempt"].get<std::uint64_t>() < 1) {
            return Err("schema3.bad_type", "subagent.spawn.requested.attempt 应为从 1 起(§4.32)");
        }
    } else if (line.kind == K::SubagentLinked) {
        if (auto error = CheckStringField(kind_name, line.payload, "taskId")) {
            return error;
        }
        if (auto error = CheckChildCheckpointRef(kind_name, line.payload)) {
            return error;
        }
    } else if (line.kind == K::SubagentObserved) {
        if (auto error = CheckStringField(kind_name, line.payload, "taskId")) {
            return error;
        }
        if (auto error = CheckChildCheckpointRef(kind_name, line.payload)) {
            return error;
        }
    } else if (line.kind == K::SubagentSpawnFailed) {
        if (auto error = CheckStringField(kind_name, line.payload, "taskId")) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "phase")) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "reason")) {
            return error;
        }
    } else if (line.kind == K::ContextToolPreviewsReduced) {
        // §4.38:独立上下文提交事件——源/新版本、旧/新档位、替换消息、
        // 完整新链、输入 hash 与前后估算、配对校验引用。
        for (const auto* key :
             {"contextId", "beforeRevision", "afterRevision", "oldPreviewBudget",
              "newPreviewBudget", "replacementRefs", "contextChain", "inputHash",
              "estimatedTokensBefore", "estimatedTokensAfter", "pairingCheckRefs"}) {
            if (!line.payload.contains(key)) {
                return Err("schema3.missing_field",
                           "context.tool_previews.reduced payload 缺字段: " + std::string(key));
            }
        }
        if (auto error = CheckContextChainField(kind_name, line.payload)) {
            return error;
        }
        if (!line.payload["replacementRefs"].is_array() ||
            line.payload["replacementRefs"].empty()) {
            return Err("schema3.bad_type", "replacementRefs 应为非空数组(§4.38)");
        }
        if (!line.payload["pairingCheckRefs"].is_array()) {
            return Err("schema3.bad_type", "pairingCheckRefs 应为数组");
        }
        if (!JsonIsNonNegativeInt(line.payload["oldPreviewBudget"]) ||
            !JsonIsNonNegativeInt(line.payload["newPreviewBudget"]) ||
            line.payload["newPreviewBudget"].get<std::uint64_t>() >=
                line.payload["oldPreviewBudget"].get<std::uint64_t>()) {
            return Err("schema3.bad_type",
                       "降档须 newPreviewBudget < oldPreviewBudget(§4.38 只降不升)");
        }
    } else if (line.kind == K::StateGoalApplied) {
        // §4.67 G0:goal 控制状态的唯一生效点。goalId 走 payload(goal 是
        // 控制状态,不占信封身份字段族);快照本体是不可变文件,本行只
        // 记提交锚(goalId/旧新 stateRevision/contractRevision/snapshotRef/
        // snapshotSha256/lifecycle + 可选 causeRef)。跨行语义(快照实存、
        // hash 对得上、revision 序列衔接)归读取侧投影与校验脚本。
        for (const auto* key :
             {"goalId", "fromStateRevision", "toStateRevision", "contractRevision",
              "snapshotRef", "snapshotSha256", "lifecycle"}) {
            if (!line.payload.contains(key)) {
                return Err("schema3.missing_field",
                           "state.goal.applied payload 缺字段: " + std::string(key));
            }
        }
        if (!line.payload["goalId"].is_string() ||
            line.payload["goalId"].get<std::string>().empty()) {
            return Err("schema3.bad_type", "state.goal.applied 的 goalId 应为非空 string");
        }
        if (!line.payload["snapshotRef"].is_string() ||
            line.payload["snapshotRef"].get<std::string>().empty()) {
            return Err("schema3.bad_type", "state.goal.applied 的 snapshotRef 应为非空 string");
        }
        if (!line.payload["snapshotSha256"].is_string() ||
            !IsHex64(line.payload["snapshotSha256"].get<std::string>())) {
            return Err("schema3.bad_type",
                       "state.goal.applied 的 snapshotSha256 应为 64 位十六进制");
        }
        for (const auto* key : {"fromStateRevision", "toStateRevision", "contractRevision"}) {
            if (!JsonIsNonNegativeInt(line.payload[key])) {
                return Err("schema3.bad_type",
                           std::string("state.goal.applied 的 ") + key + " 应为非负整数");
            }
        }
        if (line.payload["toStateRevision"].get<std::uint64_t>() !=
            line.payload["fromStateRevision"].get<std::uint64_t>() + 1) {
            return Err("schema3.bad_type",
                       "state.goal.applied 的 toStateRevision 应为 fromStateRevision + 1");
        }
        if (line.payload["contractRevision"].get<std::uint64_t>() < 1) {
            return Err("schema3.bad_type", "state.goal.applied 的 contractRevision 应 >= 1");
        }
        if (!line.payload["lifecycle"].is_string()) {
            return Err("schema3.bad_type", "state.goal.applied 的 lifecycle 应为 string");
        }
        const std::string lifecycle = line.payload["lifecycle"].get<std::string>();
        static constexpr std::array<std::string_view, 11> kGoalLifecycles = {
            "preparing", "active",    "waiting",        "paused",
            "awaiting_user", "blocked", "budget_exhausted", "suspended_by_policy",
            "achieved",  "cleared",   "failed"};
        if (std::find(kGoalLifecycles.begin(), kGoalLifecycles.end(), std::string_view(lifecycle)) == kGoalLifecycles.end()) {
            return Err("schema3.bad_enum",
                       "state.goal.applied 的 lifecycle 枚举不认得: " + lifecycle);
        }
        if (auto error = CheckRefField(kind_name, line.payload, "causeRef", /*required=*/false)) {
            return error;
        }
        // §4.67 G1:跨卷续接凭据(可选)。resume-as-new 后 goal 从来源卷接
        // 管,本卷首条 applied 的 fromStateRevision != 0,须带 adoptedFrom
        //{sessionId, stateRevision} 且 stateRevision == fromStateRevision
        //(接管时 revision);带了但 revision 不衔接 = 半路伪造,拒。
        if (line.payload.contains("adoptedFrom")) {
            const auto& adopted = line.payload["adoptedFrom"];
            if (!adopted.is_object() || !adopted.contains("sessionId") ||
                !adopted.at("sessionId").is_string() ||
                adopted.at("sessionId").get<std::string>().empty() ||
                !adopted.contains("stateRevision") ||
                !JsonIsNonNegativeInt(adopted.at("stateRevision"))) {
                return Err("schema3.bad_type",
                           "state.goal.applied 的 adoptedFrom 应为 object{sessionId:string, "
                           "stateRevision:非负整数}");
            }
            if (adopted.at("stateRevision").get<std::uint64_t>() !=
                line.payload["fromStateRevision"].get<std::uint64_t>()) {
                return Err("schema3.bad_type",
                           "state.goal.applied 的 adoptedFrom.stateRevision 应等于 "
                           "fromStateRevision(接管时 revision)");
            }
        }
    } else if (line.kind == K::GoalCheckpointRecorded) {
        // §4.67.6:收口 checkpoint 的事实行(不改活动 head)。synthesized
        // 必带(合成 checkpoint 不冒充模型自报);checkpoint 是整份对象。
        for (const auto* key : {"goalId", "iterationId", "checkpoint", "synthesized"}) {
            if (!line.payload.contains(key)) {
                return Err("schema3.missing_field",
                           "goal.checkpoint.recorded payload 缺字段: " + std::string(key));
            }
        }
        if (!line.payload["goalId"].is_string() ||
            line.payload["goalId"].get<std::string>().empty() ||
            !line.payload["iterationId"].is_string() ||
            line.payload["iterationId"].get<std::string>().empty()) {
            return Err("schema3.bad_type",
                       "goal.checkpoint.recorded 的 goalId/iterationId 应为非空 string");
        }
        if (!line.payload["checkpoint"].is_object()) {
            return Err("schema3.bad_type", "goal.checkpoint.recorded 的 checkpoint 应为 object");
        }
        if (!line.payload["synthesized"].is_boolean()) {
            return Err("schema3.bad_type", "goal.checkpoint.recorded 的 synthesized 应为 boolean");
        }
    } else if (line.kind == K::GoalEvidenceRecorded) {
        // §4.67.6:证据入账事实行。evidence 是一枚 GoalEvidenceRef(六键
        // 引用结构在领域层 ValidateEvidenceRef,这里只钉形状底)。
        for (const auto* key : {"goalId", "iterationId", "evidenceId", "evidence"}) {
            if (!line.payload.contains(key)) {
                return Err("schema3.missing_field",
                           "goal.evidence.recorded payload 缺字段: " + std::string(key));
            }
        }
        if (!line.payload["goalId"].is_string() ||
            line.payload["goalId"].get<std::string>().empty() ||
            !line.payload["evidenceId"].is_string() ||
            line.payload["evidenceId"].get<std::string>().empty()) {
            return Err("schema3.bad_type",
                       "goal.evidence.recorded 的 goalId/evidenceId 应为非空 string");
        }
        if (!line.payload["evidence"].is_object()) {
            return Err("schema3.bad_type", "goal.evidence.recorded 的 evidence 应为 object");
        }
    } else if (line.kind == K::GoalEvaluationRequested) {
        // §4.67.5/§4.67.6:发起验收——材料版本在此冻结。evidenceSetHash 是
        // 本次证据集的 hex64(迟到判词对账的锚);contractRevision >= 1。
        for (const auto* key :
             {"goalId", "iterationId", "evaluationId", "contractRevision", "evidenceSetHash"}) {
            if (!line.payload.contains(key)) {
                return Err("schema3.missing_field",
                           "goal.evaluation.requested payload 缺字段: " + std::string(key));
            }
        }
        for (const auto* key : {"goalId", "iterationId", "evaluationId"}) {
            if (!line.payload[key].is_string() || line.payload[key].get<std::string>().empty()) {
                return Err("schema3.bad_type",
                           std::string("goal.evaluation.requested 的 ") + key + " 应为非空 string");
            }
        }
        if (!JsonIsNonNegativeInt(line.payload["contractRevision"]) ||
            line.payload["contractRevision"].get<std::uint64_t>() < 1) {
            return Err("schema3.bad_type", "goal.evaluation.requested 的 contractRevision 应 >= 1");
        }
        if (!line.payload["evidenceSetHash"].is_string() ||
            !IsHex64(line.payload["evidenceSetHash"].get<std::string>())) {
            return Err("schema3.bad_type",
                       "goal.evaluation.requested 的 evidenceSetHash 应为 64 位十六进制");
        }
    } else if (line.kind == K::GoalEvaluationCompleted) {
        // §4.67.6:判词到手(completed 不等于目标已完成,采用与否看
        // state.goal.applied)。decision 四枚;evaluationMessageRef 回指判词
        // assistant;requestRefs 是本次评估实际发出的请求(逐次各记)。
        for (const auto* key :
             {"goalId", "evaluationId", "decision", "evaluationMessageRef", "requestRefs"}) {
            if (!line.payload.contains(key)) {
                return Err("schema3.missing_field",
                           "goal.evaluation.completed payload 缺字段: " + std::string(key));
            }
        }
        if (!line.payload["goalId"].is_string() ||
            line.payload["goalId"].get<std::string>().empty() ||
            !line.payload["evaluationId"].is_string() ||
            line.payload["evaluationId"].get<std::string>().empty()) {
            return Err("schema3.bad_type",
                       "goal.evaluation.completed 的 goalId/evaluationId 应为非空 string");
        }
        if (!line.payload["decision"].is_string()) {
            return Err("schema3.bad_type", "goal.evaluation.completed 的 decision 应为 string");
        }
        static constexpr std::array<std::string_view, 4> kDecisions = {
            "continue", "achieved", "blocked", "needs_user"};
        if (std::find(kDecisions.begin(), kDecisions.end(), std::string_view(line.payload["decision"].get_ref<const std::string&>())) == kDecisions.end()) {
            return Err("schema3.bad_enum",
                       "goal.evaluation.completed 的 decision 枚举不认得: " +
                           line.payload["decision"].get<std::string>());
        }
        if (!IsValidRef(line.payload["evaluationMessageRef"])) {
            return Err("schema3.bad_ref",
                       "goal.evaluation.completed 的 evaluationMessageRef 应为合法引用");
        }
        if (!line.payload["requestRefs"].is_array()) {
            return Err("schema3.bad_type", "goal.evaluation.completed 的 requestRefs 应为数组");
        }
        for (const auto& ref : line.payload["requestRefs"]) {
            if (!IsValidRef(ref)) {
                return Err("schema3.bad_ref", "goal.evaluation.completed 的 requestRefs 引用格式错");
            }
        }
    } else if (line.kind == K::GoalEvaluationRejected) {
        // §4.67.5:判词不合合同/二次失败——无效判词不采用,带原因暂停。
        for (const auto* key : {"goalId", "evaluationId", "reason"}) {
            if (!line.payload.contains(key)) {
                return Err("schema3.missing_field",
                           "goal.evaluation.rejected payload 缺字段: " + std::string(key));
            }
        }
        if (!line.payload["goalId"].is_string() ||
            line.payload["goalId"].get<std::string>().empty() ||
            !line.payload["evaluationId"].is_string() ||
            line.payload["evaluationId"].get<std::string>().empty()) {
            return Err("schema3.bad_type",
                       "goal.evaluation.rejected 的 goalId/evaluationId 应为非空 string");
        }
        if (!line.payload["reason"].is_string() || line.payload["reason"].get<std::string>().empty()) {
            return Err("schema3.bad_type", "goal.evaluation.rejected 的 reason 应为非空 string");
        }
    } else if (line.kind == K::GoalWaitRegistered) {
        // §4.67.7(轨迹 v3 §4.67 G3):goal 登记后台等待。taskRefs 至少一
        // 项(无关进程不进等待账);notifyDedupeKey 是通知合并去重键;
        // inspectionPlan 为巡检计划(次数入快照,重启不归零)。
        for (const auto* key : {"goalId", "taskRefs", "notifyDedupeKey", "inspectionPlan"}) {
            if (!line.payload.contains(key)) {
                return Err("schema3.missing_field",
                           "goal.wait.registered payload 缺字段: " + std::string(key));
            }
        }
        if (!line.payload["goalId"].is_string() ||
            line.payload["goalId"].get<std::string>().empty()) {
            return Err("schema3.bad_type", "goal.wait.registered 的 goalId 应为非空 string");
        }
        if (!line.payload["taskRefs"].is_array() || line.payload["taskRefs"].empty()) {
            return Err("schema3.bad_type", "goal.wait.registered 的 taskRefs 应为非空数组");
        }
        for (const auto& ref : line.payload["taskRefs"]) {
            if (!ref.is_string() || ref.get<std::string>().empty()) {
                return Err("schema3.bad_type", "goal.wait.registered 的 taskRefs 应为非空 string 项");
            }
        }
        if (!line.payload["notifyDedupeKey"].is_string() ||
            line.payload["notifyDedupeKey"].get<std::string>().empty()) {
            return Err("schema3.bad_type", "goal.wait.registered 的 notifyDedupeKey 应为非空 string");
        }
        const auto& plan = line.payload["inspectionPlan"];
        if (!plan.is_object()) {
            return Err("schema3.bad_type", "goal.wait.registered 的 inspectionPlan 应为 object");
        }
        for (const auto* key : {"pollsDone", "maxPolls", "nextDueMs"}) {
            if (!plan.contains(key) || !plan[key].is_number_integer()) {
                return Err("schema3.bad_type",
                           "goal.wait.registered 的 inspectionPlan." + std::string(key) +
                               " 应为整数");
            }
        }
        if (plan["pollsDone"].get<std::int64_t>() < 0 ||
            plan["maxPolls"].get<std::int64_t>() < 1 ||
            plan["nextDueMs"].get<std::int64_t>() < 0) {
            return Err("schema3.bad_type",
                       "goal.wait.registered 的 inspectionPlan 须 pollsDone>=0、maxPolls>=1、"
                       "nextDueMs>=0");
        }
    } else if (line.kind == K::GoalWaitResolved) {
        // §4.67.7:等待解除。deliveryKey 按 (sessionId,deliveryKey) 去重
        // ——同一交付只唤醒一次;迟到解除(clear/终态之后)只留账不改状态。
        for (const auto* key : {"goalId", "deliveryKey", "reason"}) {
            if (!line.payload.contains(key)) {
                return Err("schema3.missing_field",
                           "goal.wait.resolved payload 缺字段: " + std::string(key));
            }
        }
        for (const auto* key : {"goalId", "deliveryKey", "reason"}) {
            if (!line.payload[key].is_string() || line.payload[key].get<std::string>().empty()) {
                return Err("schema3.bad_type",
                           std::string("goal.wait.resolved 的 ") + key + " 应为非空 string");
            }
        }
    } else if (line.kind == K::GoalUsageRecorded) {
        // §4.67.7:逐 requestId 的 usage 归属。requestId 全局去重
        // ((sessionId,requestId) 不重复计费);source 标归属
        // (execution/evaluator/subagent/…);usage 为规范化计量对象。
        for (const auto* key : {"goalId", "requestId", "source", "usage"}) {
            if (!line.payload.contains(key)) {
                return Err("schema3.missing_field",
                           "goal.usage.recorded payload 缺字段: " + std::string(key));
            }
        }
        for (const auto* key : {"goalId", "requestId", "source"}) {
            if (!line.payload[key].is_string() || line.payload[key].get<std::string>().empty()) {
                return Err("schema3.bad_type",
                           std::string("goal.usage.recorded 的 ") + key + " 应为非空 string");
            }
        }
        const auto& usage = line.payload["usage"];
        if (!usage.is_object()) {
            return Err("schema3.bad_type", "goal.usage.recorded 的 usage 应为 object");
        }
        for (const auto* key : {"inputTokens", "outputTokens", "cacheReadTokens",
                                "cacheCreationTokens", "reasoningTokens", "requestCount",
                                "durationMs"}) {
            if (!usage.contains(key) || !usage[key].is_number_integer()) {
                return Err("schema3.bad_type",
                           "goal.usage.recorded 的 usage." + std::string(key) + " 应为整数");
            }
        }
        if (usage["inputTokens"].get<std::int64_t>() < 0 ||
            usage["outputTokens"].get<std::int64_t>() < 0 ||
            usage["requestCount"].get<std::int64_t>() < 0 ||
            usage["durationMs"].get<std::int64_t>() < 0) {
            return Err("schema3.bad_type", "goal.usage.recorded 的 usage 计量须非负");
        }
        if (!usage.contains("usageReported") || !usage["usageReported"].is_boolean()) {
            return Err("schema3.bad_type", "goal.usage.recorded 的 usage.usageReported 应为 boolean");
        }
    }
    // ---- Workflow 编排族(§四 workflow 条目):按 kind 的载荷合同 ----
    else if (line.kind == K::WorkflowDefinitionLoaded) {
        for (const auto* key : {"workflowId", "definitionHash"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) {
                return error;
            }
        }
        if (!IsHex64(line.payload["definitionHash"].get<std::string>())) {
            return Err("schema3.bad_type",
                       "workflow.definition.loaded.definitionHash 应为 64 位十六进制");
        }
    } else if (line.kind == K::WorkflowSegmentOpened) {
        if (auto error = CheckStringField(kind_name, line.payload, "segmentId")) {
            return error;
        }
        // 恢复段必须链接源水位:sourceRef 五键跨段引用(§3.1)。
        if (auto error = CheckRefField(kind_name, line.payload, "sourceRef", true)) {
            return error;
        }
    } else if (line.kind == K::WorkflowInputsCommitted) {
        for (const auto* key : {"inputsRef", "sha256"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) {
                return error;
            }
        }
        if (!IsHex64(line.payload["sha256"].get<std::string>())) {
            return Err("schema3.bad_type", "workflow.inputs.committed.sha256 应为 64 位十六进制");
        }
    } else if (line.kind == K::WorkflowNodeReserved || line.kind == K::WorkflowNodeDispatched) {
        for (const auto* key : {"nodeId", "nodeExecutionId"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) {
                return error;
            }
        }
        if (!line.payload.contains("attempt") || !JsonIsNonNegativeInt(line.payload["attempt"]) ||
            line.payload["attempt"].get<std::uint64_t>() < 1) {
            return Err("schema3.bad_type",
                       std::string(kind_name) + ".attempt 应为从 1 起的正整数");
        }
        // reserve 独有:输入快照内容寻址(§五 reserve 携带输入)。
        if (line.kind == K::WorkflowNodeReserved) {
            if (auto error = CheckStringField(kind_name, line.payload, "nodeKind")) {
                return error;
            }
            if (!line.payload.contains("inputHash") ||
                !line.payload["inputHash"].is_string() ||
                !IsHex64(line.payload["inputHash"].get<std::string>())) {
                return Err("schema3.bad_type",
                           "workflow.node.reserved.inputHash 应为 64 位十六进制(输入快照)");
            }
        }
    } else if (line.kind == K::WorkflowNodeWaiting) {
        for (const auto* key : {"nodeId", "waitKind"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) {
                return error;
            }
        }
    } else if (line.kind == K::WorkflowNodeRetrying) {
        for (const auto* key : {"nodeId", "nodeExecutionId"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) {
                return error;
            }
        }
    } else if (line.kind == K::WorkflowNodeCompleted) {
        for (const auto* key : {"nodeId", "nodeExecutionId", "outcome"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) {
                return error;
            }
        }
        const std::string outcome = line.payload["outcome"].get<std::string>();
        if (outcome != "success" && outcome != "empty") {
            return Err("schema3.bad_enum",
                       "workflow.node.completed.outcome 应为 success|empty(失败走 "
                       "workflow.node.failed,§五)");
        }
    } else if (line.kind == K::WorkflowNodeFailed || line.kind == K::WorkflowRunFailed) {
        if (auto error = CheckStringField(kind_name, line.payload, "errorCode")) {
            return error;
        }
        if (line.kind == K::WorkflowNodeFailed) {
            if (auto error = CheckStringField(kind_name, line.payload, "nodeExecutionId")) {
                return error;
            }
        }
    } else if (line.kind == K::WorkflowOutputCommitted) {
        for (const auto* key : {"nodeId", "nodeExecutionId", "outputId", "outputHash", "outputRef"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) {
                return error;
            }
        }
        if (!IsHex64(line.payload["outputHash"].get<std::string>())) {
            return Err("schema3.bad_type", "workflow.output.committed.outputHash 应为 64 位十六进制");
        }
        if (!line.payload.contains("validation") || !line.payload["validation"].is_object() ||
            !line.payload["validation"].contains("passed") ||
            !line.payload["validation"]["passed"].is_boolean()) {
            return Err("schema3.bad_type",
                       "workflow.output.committed.validation 应为 {passed:bool,...}(§五 产物合同)");
        }
    } else if (line.kind == K::WorkflowCheckpointCommitted) {
        for (const auto* key : {"checkpointId", "checkpointRef", "sha256"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) {
                return error;
            }
        }
        if (!IsHex64(line.payload["sha256"].get<std::string>())) {
            return Err("schema3.bad_type", "workflow.checkpoint.committed.sha256 应为 64 位十六进制");
        }
        if (!line.payload.contains("throughSeq") || !JsonIsNonNegativeInt(line.payload["throughSeq"])) {
            return Err("schema3.bad_type",
                       "workflow.checkpoint.committed.throughSeq 应为非负整数(已提交水位)");
        }
    } else if (line.kind == K::WorkflowBranchStarted) {
        if (auto error = CheckStringField(kind_name, line.payload, "nodeId")) {
            return error;
        }
        if (!line.payload.contains("branches") || !line.payload["branches"].is_array() ||
            line.payload["branches"].empty()) {
            return Err("schema3.bad_type", "workflow.branch.started.branches 应为非空数组");
        }
    } else if (line.kind == K::WorkflowJoinCompleted) {
        for (const auto* key : {"nodeId", "join"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) {
                return error;
            }
        }
    } else if (line.kind == K::WorkflowLoopIterationStarted ||
               line.kind == K::WorkflowLoopIterationCompleted) {
        if (auto error = CheckStringField(kind_name, line.payload, "nodeId")) {
            return error;
        }
        if (!line.payload.contains("iteration") || !JsonIsNonNegativeInt(line.payload["iteration"]) ||
            line.payload["iteration"].get<std::uint64_t>() < 1) {
            return Err("schema3.bad_type", std::string(kind_name) + ".iteration 应为从 1 起");
        }
    }
    // ---- 异步工具族(单 P0;全部 statusless 事实行)----
    else if (line.kind == K::ToolJobRegistered) {
        if (line.payload.contains("preparedOnly") && !line.payload["preparedOnly"].is_boolean())
            return Err("schema3.bad_type", "tool.job.registered.preparedOnly 应为 boolean");
        // job 注册落稳(单 §5:注册落稳前不派发)。attempt 从 1 起(注册
        // 挂发起 Action 的执行尝试);mode 只收 job_handle|native_deferred;
        // originRef 落信封 turnId/stepId + payload assistantMessageRef;
        // native_deferred 必带 wireCallRef(async 标记与原调用身份)。
        if (auto error = CheckToolPayload(kind_name, line, true)) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "jobId")) {
            return error;
        }
        std::string mode;
        if (auto error = CheckJobMode(kind_name, line.payload, &mode)) {
            return error;
        }
        if (!line.turn_id.has_value() || !line.step_id.has_value()) {
            return Err("schema3.missing_field",
                       std::string(kind_name) + " 必带 turnId 与 stepId(originRef,单 §5)");
        }
        if (auto error = CheckRefField(kind_name, line.payload, "assistantMessageRef", true)) {
            return error;
        }
        if (auto error = CheckWireCallRef(kind_name, line.payload,
                                          /*required=*/mode == "native_deferred")) {
            return error;
        }
        if (line.payload.contains("approvalRequired") &&
            !line.payload["approvalRequired"].is_boolean()) {
            return Err("schema3.bad_type", "tool.job.registered.approvalRequired 应为 boolean");
        }
        if (auto error = CheckExecutionPolicy(kind_name, line.payload)) {
            return error;
        }
    } else if (line.kind == K::SdkJobOperationBound) {
        if (auto error = CheckToolPayload(kind_name, line, true)) return error;
        if (!line.turn_id || !line.step_id || line.payload.at("attempt") != 1 ||
            line.request_id || line.parent_turn_id || line.compact_id || line.command_id ||
            line.hook_dispatch_id || line.task_id || line.title_generation_id || line.effects || line.effect_refs)
            return Err("schema3.bad_job_operation", "Job binding requires only business turn/step/action, attempt 1");
        if (line.payload.size() != 14 ||
            !lubancode::api::usage_json::MemberStringEquals(line.payload, "layout", "session_owned_job_operation_v1") ||
            !line.payload.contains("version") || !line.payload.at("version").is_number_integer() || line.payload.at("version") != 1)
            return Err("schema3.bad_job_operation", "unknown Job operation layout/version");
        if (auto error = CheckStringField(kind_name, line.payload, "jobId")) return error;
        for (const char* key : {"parentOperationRef", "assistantMessageRef", "sourcePendingEventRef", "sourceAdmissionEventRef",
                                "preparedPendingEventRef", "registeredEventRef", "adoptionEventRef"}) {
            const auto ref = line.payload.find(key);
            if (ref == line.payload.end() || !ref->is_object() || ref->size() != 5 || !IsValidRef(*ref) ||
                !ref->at("seq").is_number_integer() || ref->at("seq") <= 0 ||
                lubancode::api::usage_json::StringEquals(ref->at("sessionId"), "") ||
                lubancode::api::usage_json::StringEquals(ref->at("runId"), "") ||
                lubancode::api::usage_json::StringEquals(ref->at("id"), ""))
                return Err("schema3.bad_job_operation", "Job binding requires canonical native five-key references");
        }
        for (const char* key : {"originalInputSha256", "effectiveInputSha256"})
            if (!line.payload.contains(key) || !line.payload.at(key).is_string() ||
                !IsHex64(line.payload.at(key).get<std::string>()))
                return Err("schema3.bad_job_operation", "Job binding requires original/effective SHA256");
    } else if (line.kind == K::SdkOperationTurnBound) {
        if (!line.turn_id || line.step_id || line.action_id || line.request_id || line.parent_turn_id ||
            line.compact_id || line.command_id || line.hook_dispatch_id || line.task_id || line.title_generation_id ||
            line.effects || line.effect_refs)
            return Err("schema3.bad_operation_turn", "main operation anchor requires only a turn identity");
        if (line.turn_id->empty() || line.turn_id->size() > 200 || line.turn_id->find_first_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::string::npos)
            return Err("schema3.bad_operation_turn", "invalid main operation turn ID");
        if (line.payload.size() != 5 || !line.payload.contains("version") ||
            !line.payload.at("version").is_number_integer() || line.payload.at("version") != 1 ||
            !line.payload.contains("layout") ||
            !lubancode::api::usage_json::StringEquals(line.payload.at("layout"), "sdk_main_operation_turn_v1"))
            return Err("schema3.bad_operation_turn", "unknown main operation anchor layout or version");
        for (const char* key : {"operationId", "inputId"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) return error;
            const auto value = line.payload.at(key).get<std::string>();
            if (value.size() > 200 || value.find_first_not_of(
                    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::string::npos)
                return Err("schema3.bad_operation_turn", "invalid main operation anchor ID");
        }
        if (!line.payload.contains("payloadHash") || !line.payload.at("payloadHash").is_string() ||
            !IsHex64(line.payload.at("payloadHash").get<std::string>()))
            return Err("schema3.bad_operation_turn", "main operation anchor requires payload SHA256");
    } else if (line.kind == K::ToolJobAdopted) {
        if (auto error = CheckToolPayload(kind_name, line, true)) return error;
        if (line.payload.at("attempt") != 1 || !line.turn_id || !line.step_id)
            return Err("schema3.bad_owned_job", "owned Job requires business attempt 1 and turn/step");
        for (const char* key : {"layout", "jobId", "parentActionId", "provider_tool_call_id", "toolName"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) return error;
            if (line.payload.at(key).get<std::string>().find('\0') != std::string::npos)
                return Err("schema3.bad_owned_job", "owned Job text contains NUL");
        }
        if (!lubancode::api::usage_json::StringEquals(line.payload.at("layout"), "parent_admission_job_business_v1") ||
            !lubancode::api::usage_json::StringEquals(line.payload.at("toolName"), "run_command") ||
            line.payload.at("parentActionId") == *line.action_id)
            return Err("schema3.bad_owned_job", "unknown owned Job layout or action role");
        for (const char* key : {"assistantMessageRef", "sourcePendingEventRef", "sourceAdmissionEventRef",
                                "preparedPendingEventRef", "registeredEventRef"}) {
            if (auto error = CheckRefField(kind_name, line.payload, key, true)) return error;
            const auto& ref = line.payload.at(key);
            if (!ref.is_object() || ref.at("sessionId") != line.session_id || ref.at("runId") != line.run_id ||
                !JsonIsNonNegativeInt(ref.at("seq")) || ref.at("seq").get<std::uint64_t>() == 0 ||
                ref.at("id").get<std::string>().empty())
                return Err("schema3.bad_owned_job", "owned Job source must be a same-owner native five-key reference");
        }
        for (const char* key : {"originalInputSha256", "effectiveInputSha256"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) return error;
            if (!IsHex64(line.payload.at(key).get<std::string>()))
                return Err("schema3.bad_owned_job", "owned Job input digest must be hex64");
        }
        for (const char* key : {"effectiveInput", "preparedOwner", "toolIdentity", "executionPolicy", "commandLimits"}) {
            if (!line.payload.contains(key) || !line.payload.at(key).is_object())
                return Err("schema3.bad_owned_job", std::string("owned Job requires object: ") + key);
        }
        const auto& owner = line.payload.at("preparedOwner");
        for (const char* key : {"sessionId", "runId", "projectId", "cwd"}) {
            if (auto error = CheckStringField(kind_name, owner, key)) return error;
            if (owner.at(key).get<std::string>().find('\0') != std::string::npos)
                return Err("schema3.bad_owned_job", "owned Job owner text contains NUL");
        }
        if (owner.at("sessionId") != line.session_id || owner.at("runId") != line.run_id)
            return Err("schema3.bad_owned_job", "owned Job owner differs from envelope");
        for (const char* key : {"coordinatorId", "epoch"})
            if (!owner.contains(key) || !JsonIsNonNegativeInt(owner.at(key)) || owner.at(key).get<std::uint64_t>() == 0)
                return Err("schema3.bad_owned_job", "owned Job owner counter must be positive");
        const auto& identity = line.payload.at("toolIdentity");
        for (const char* key : {"logicalName", "registrationSource", "version", "executionScope"}) {
            if (auto error = CheckStringField(kind_name, identity, key)) return error;
            if (identity.at(key).get<std::string>().find('\0') != std::string::npos)
                return Err("schema3.bad_owned_job", "owned Job identity text contains NUL");
        }
        if (identity.at("logicalName") != line.payload.at("toolName") || identity.at("executionScope") != owner.at("cwd"))
            return Err("schema3.bad_owned_job", "owned Job tool identity differs from target");
        if (auto error = CheckExecutionPolicy(kind_name, line.payload)) return error;
        const auto& policy = line.payload.at("executionPolicy");
        if (!policy.contains("allow_background") || policy.at("allow_background") != true ||
            !policy.contains("retry_policy") ||
            !lubancode::api::usage_json::StringEquals(policy.at("retry_policy"), "none") ||
            !policy.contains("resume_policy") ||
            !lubancode::api::usage_json::StringEquals(policy.at("resume_policy"), "hold"))
            return Err("schema3.bad_owned_job", "owned Job policy must explicitly allow background with no retry and passive recovery");
        const auto& limits = line.payload.at("commandLimits");
        for (const char* key : {"timeout_ms", "max_output_bytes"})
            if (!limits.contains(key) || !JsonIsNonNegativeInt(limits.at(key)) || limits.at(key).get<std::uint64_t>() == 0)
                return Err("schema3.bad_owned_job", "owned command limits must be positive");
        if (limits.at("timeout_ms").get<std::uint64_t>() > 86400000 ||
            limits.at("max_output_bytes").get<std::uint64_t>() > 2097152)
            return Err("schema3.bad_owned_job", "owned command limits exceed supported range");
        if (!policy.contains("max_output_bytes") || !JsonIsNonNegativeInt(policy.at("max_output_bytes")) ||
            limits.at("max_output_bytes").get<std::uint64_t>() > policy.at("max_output_bytes").get<std::uint64_t>() ||
            (policy.contains("deadline_ms") && policy.at("deadline_ms").get<std::uint64_t>() != 0 &&
             limits.at("timeout_ms").get<std::uint64_t>() > policy.at("deadline_ms").get<std::uint64_t>()))
            return Err("schema3.bad_owned_job", "owned command limits broaden the frozen policy");
        const auto& input = line.payload.at("effectiveInput");
        if (!input.contains("cwd") || input.at("cwd") != owner.at("cwd") ||
            input.contains("max_runtime_ms") ||
            (input.contains("run_in_background") && input.at("run_in_background") != false))
            return Err("schema3.bad_owned_job", "owned command input must keep its target and synchronous execution");
    } else if (line.kind == K::ToolJobDispatched) {
        // 派发事实(不等于业务 job 已完成)。ownerEpoch 为当前执行/接管
        // 租约代号(单 §5;租约细节拟议待 P1 确认,这里只钉非空 string)。
        if (auto error = CheckToolPayload(kind_name, line, true)) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "jobId")) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "ownerEpoch")) {
            return error;
        }
    } else if (line.kind == K::ToolJobObserved) {
        // 执行观测(get/wait/巡检/完成信封共用)。observedStatus 是单 §6
        // 执行投影状态的来源——unknown 在这里与投影里,不进信封 status。
        // attempt 可缺:观测可由宿主发起,不必伴随一次工具执行尝试。
        if (auto error = CheckToolPayload(kind_name, line, false)) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "jobId")) {
            return error;
        }
        if (auto error = CheckObservedStatus(kind_name, line.payload)) {
            return error;
        }
        if (line.payload.contains("parentAdmission")) {
            const auto& admission = line.payload.at("parentAdmission");
            if (!admission.is_object() || admission.size() != 5)
                return Err("schema3.bad_owned_job", "observed parentAdmission requires five native references");
            for (const char* key : {"terminalEventRef", "persistedEventRef", "selectedEventRef", "toolMessageRef", "admissionEventRef"}) {
                if (auto error = CheckRefField(kind_name, admission, key, true)) return error;
                if (!admission.at(key).is_object())
                    return Err("schema3.bad_owned_job", "observed parentAdmission requires native provenance objects");
            }
        }
        if (line.payload.contains("commandNotInvoked")) {
            const auto& witness = line.payload.at("commandNotInvoked");
            if (!witness.is_object() || witness.size() != 2 ||
                !witness.contains("version") || !witness.at("version").is_number_integer() ||
                witness.at("version") != 1 || !witness.contains("reason") ||
                !witness.at("reason").is_string() ||
                witness.at("reason").get_ref<const std::string&>() != "registration_deadline_elapsed" ||
                !lubancode::api::usage_json::StringEquals(line.payload.at("observedStatus"), "cancelled") ||
                line.payload.contains("startupFailed") ||
                !line.payload.contains("parentAdmission") ||
                line.payload.contains("resultRef") || line.payload.contains("resultVersion") ||
                line.payload.contains("postEventRef"))
                return Err("schema3.bad_owned_job", "commandNotInvoked v1 requires deadline cancellation without raw/Post");
        }
        if (line.payload.contains("startupFailed")) {
            if (!line.payload.at("startupFailed").is_boolean())
                return Err("schema3.bad_owned_job", "startupFailed must be boolean");
            if (line.payload.at("startupFailed") == true &&
                (!lubancode::api::usage_json::StringEquals(line.payload.at("observedStatus"), "failed") ||
                 line.payload.contains("resultRef") || line.payload.contains("postEventRef")))
                return Err("schema3.bad_owned_job", "confirmed startup failure cannot claim raw or Post");
        }
        if (line.payload.contains("postEventRef")) {
            if (auto error = CheckRefField(kind_name, line.payload, "postEventRef", true)) return error;
            if (!line.payload.at("postEventRef").is_object())
                return Err("schema3.bad_owned_job", "owned Post requires native five-key provenance");
        }
        if (line.payload.contains("ownerEpoch")) {
            if (auto error = CheckStringField(kind_name, line.payload, "ownerEpoch")) {
                return error;
            }
        }
        // resultRef/resultVersion 成对出现或都不出现(单 §5:进度不占终态
        // 版本;只有终态观测才指向不可变结果及版本)。
        const bool has_ref = line.payload.contains("resultRef");
        const bool has_version = line.payload.contains("resultVersion");
        if (has_ref != has_version) {
            return Err("schema3.bad_type",
                       "tool.job.observed 的 resultRef 与 resultVersion 须成对出现(单 §5)");
        }
        if (has_ref) {
            if (auto error = CheckRefField(kind_name, line.payload, "resultRef", true)) {
                return error;
            }
            if (!JsonIsNonNegativeInt(line.payload["resultVersion"]) ||
                line.payload["resultVersion"].get<std::uint64_t>() < 1) {
                return Err("schema3.bad_type",
                           "tool.job.observed.resultVersion 应为从 1 起的正整数(单 §5)");
            }
        }
    } else if (line.kind == K::ToolJobCancelRequested) {
        // 取消请求(单 §8:回取消请求状态;不保证已终止,不冒充成功取消)。
        if (auto error = CheckToolPayload(kind_name, line, false)) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "jobId")) {
            return error;
        }
        if (line.payload.contains("reason")) {
            if (auto error = CheckStringField(kind_name, line.payload, "reason")) {
                return error;
            }
        }
    } else if (line.kind == K::ToolDeliveryPrepared) {
        // 投递预备(单 §5 持久顺序的"请求 prepared"前一环):deliveryId 是
        // resultVersion+目标分支+用途的稳定去重键;targetRequestId 落信封
        // requestId(一次发送尝试,不拿 deliveryId 代替)。
        if (auto error = CheckToolPayload(kind_name, line, false)) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "deliveryId")) {
            return error;
        }
        if (auto error = CheckRefField(kind_name, line.payload, "resultRef", true)) {
            return error;
        }
        if (!line.payload.contains("resultVersion") ||
            !JsonIsNonNegativeInt(line.payload["resultVersion"]) ||
            line.payload["resultVersion"].get<std::uint64_t>() < 1) {
            return Err("schema3.bad_type",
                       "tool.delivery.prepared.resultVersion 应为从 1 起的正整数(单 §5)");
        }
        if (auto error = CheckRequestIdEnvelope(kind_name, line)) {
            return error;
        }
        if (line.payload.contains("toolMessageRef")) {
            if (auto error = CheckRefField(kind_name, line.payload, "toolMessageRef", false)) {
                return error;
            }
        }
        if (line.payload.contains("branch") &&
            (!line.payload["branch"].is_string() ||
             line.payload["branch"].get<std::string>().empty())) {
            return Err("schema3.bad_type", "tool.delivery.prepared.branch 应为非空 string");
        }
    } else if (line.kind == K::ToolDeliveryAcknowledged) {
        // 远端接纳证据(只表示服务端接纳了这条续接链,不证明模型理解了
        // 结果,单 §6)。evidenceRef 必带——没有证据不许宣称 acknowledged。
        if (auto error = CheckToolPayload(kind_name, line, false)) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "deliveryId")) {
            return error;
        }
        if (auto error = CheckRefField(kind_name, line.payload, "evidenceRef", true)) {
            return error;
        }
        if (auto error = CheckRequestIdEnvelope(kind_name, line)) {
            return error;
        }
    } else if (line.kind == K::ToolDeliveryUncertain) {
        // 回执丢失/无法证明(单 §6:不把重试当 exactly-once)。必带 reason;
        // 投影暂停自动分叉续跑的判据。
        if (auto error = CheckToolPayload(kind_name, line, false)) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "deliveryId")) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "reason")) {
            return error;
        }
        if (auto error = CheckRequestIdEnvelope(kind_name, line)) {
            return error;
        }
    } else if (line.kind == K::ToolCapabilityRecorded) {
        // 能力快照(单 §4):判定依据(basis)与逐能力三态判定(verdicts)
        // 一并留档;纯合同+fixture,生产未接真探针。
        if (auto error = CheckCapabilityBasis(kind_name, line.payload)) {
            return error;
        }
        if (auto error = CheckCapabilityVerdicts(kind_name, line.payload)) {
            return error;
        }
    }
    // ---- Gateway 常驻总装 V0(总装单 §五/§六/§九;statusless 事实行,
    // 合同与 fixture 先行、生产装配归 V1)----
    else if (line.kind == K::GatewayWorkBound) {
        // work↔turn 关联事实:开轮前把预留 turn 身份绑定 workId。恢复器扫
        // V3 流凭 workId 反查原轮(§六窗口"V3 已开轮,work 还没记 turnRef"),
        // 不另派新轮。workId/sourceId 全局带域(§5.2,不收会话局部号);
        // ownerEpoch 拦旧 worker 迟到提交;attempt 从 1 起(重派计)。
        for (const auto* key : {"workId", "sourceKind", "sourceId", "ownerEpoch"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) {
                return error;
            }
        }
        if (!line.payload.contains("attempt") || !JsonIsNonNegativeInt(line.payload["attempt"]) ||
            line.payload["attempt"].get<std::uint64_t>() < 1) {
            return Err("schema3.bad_type",
                       "gateway.work.bound.attempt 应为从 1 起的正整数(重派计数)");
        }
        if (!line.turn_id.has_value()) {
            return Err("schema3.missing_field",
                       "gateway.work.bound 必带 turnId(预留 turn 身份,恢复反查的锚)");
        }
        // inputRef 可选(§5.1:接纳前正文在 durable input artifact;进 V3 后
        // 用 inputRef/messageRef 对照):带则须为合法引用格式。
        if (auto error = CheckRefField(kind_name, line.payload, "inputRef", false)) {
            return error;
        }
    } else if (line.kind == K::ReplySelectionCommitted) {
        // 回复选择提交(§九合同):原件先落稳、选择事实后提交;selectionId
        // 恢复后不变——resume 不重新散列投递身份,否则 resume 一次便多送
        // 一次。artifactRef 六键指最终正文原件(§3.1);sourceMessageRef 指
        // 选定的来源 message;completedEventRef 可选指 turn 终态事件
        // (选择事实引用对应 V3 终态);ordinal 从 1 起(同轮多段回复的次序)。
        for (const auto* key : {"selectionId", "deliveryTarget", "formatVersion"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) {
                return error;
            }
        }
        if (!line.payload.contains("ordinal") || !JsonIsNonNegativeInt(line.payload["ordinal"]) ||
            line.payload["ordinal"].get<std::uint64_t>() < 1) {
            return Err("schema3.bad_type",
                       "reply.selection.committed.ordinal 应为从 1 起的正整数(同轮次序)");
        }
        if (auto error = CheckRefField(kind_name, line.payload, "sourceMessageRef", true)) {
            return error;
        }
        if (!line.payload.contains("artifactRef") || !line.payload["artifactRef"].is_object()) {
            return Err("schema3.missing_field",
                       "reply.selection.committed payload 缺 artifactRef(最终正文原件)");
        }
        if (auto error = ValidateArtifactRef(kind_name, line.payload["artifactRef"])) {
            return error;
        }
        if (auto error = CheckRefField(kind_name, line.payload, "completedEventRef", false)) {
            return error;
        }
        if (!line.turn_id.has_value()) {
            return Err("schema3.missing_field",
                       "reply.selection.committed 必带 turnId(回复属哪一轮)");
        }
    }
    // ---- 提示组合事实(应用Worker接入单 §五 134;statusless)----
    else if (line.kind == K::PromptCompositionApplied) {
        // promptSnapshotId:最终拼装正文全文 SHA-256(快照 ID);agentRef:
        // 部署档点名(空串合法=未点名走默认人格);segments:逐段来源账
        //(order 从 0 连续、refPath 非空、origin 非空、contentSha256 hex64,
        // source 磁盘层为路径、嵌入/现填段为空串)。
        if (!line.payload.contains("promptSnapshotId") || !line.payload["promptSnapshotId"].is_string() ||
            !IsHex64(line.payload["promptSnapshotId"].get<std::string>())) {
            return Err("schema3.bad_type",
                       "prompt.composition.applied.promptSnapshotId 应为 64 位十六进制的快照 ID");
        }
        if (!line.payload.contains("agentRef") || !line.payload["agentRef"].is_string()) {
            return Err("schema3.missing_field",
                       "prompt.composition.applied payload 缺 agentRef(空串=未点名)");
        }
        if (!line.payload.contains("segments") || !line.payload["segments"].is_array()) {
            return Err("schema3.missing_field",
                       "prompt.composition.applied payload 缺 segments(逐段来源账)");
        }
        std::uint64_t expect_order = 0;
        for (const auto& segment : line.payload["segments"]) {
            if (!segment.is_object()) {
                return Err("schema3.bad_type", "prompt.composition.applied.segments 项须为对象");
            }
            for (const auto* key : {"order", "refPath", "origin", "source", "contentSha256"}) {
                if (!segment.contains(key)) {
                    return Err("schema3.missing_field",
                               "prompt.composition.applied.segments 项缺字段: " + std::string(key));
                }
            }
            if (!JsonIsNonNegativeInt(segment["order"]) || segment["order"].get<std::uint64_t>() != expect_order) {
                return Err("schema3.bad_type",
                           "prompt.composition.applied.segments.order 须从 0 起连续(组合次序稳定)");
            }
            ++expect_order;
            if (!segment["refPath"].is_string() || segment["refPath"].get<std::string>().empty()) {
                return Err("schema3.bad_type", "prompt.composition.applied.segments.refPath 须为非空串");
            }
            if (!segment["origin"].is_string() || segment["origin"].get<std::string>().empty()) {
                return Err("schema3.bad_type", "prompt.composition.applied.segments.origin 须为非空串");
            }
            if (!segment["source"].is_string()) {
                return Err("schema3.bad_type", "prompt.composition.applied.segments.source 须为串(嵌入段为空)");
            }
            if (!segment["contentSha256"].is_string() ||
                !IsHex64(segment["contentSha256"].get<std::string>())) {
                return Err("schema3.bad_type",
                           "prompt.composition.applied.segments.contentSha256 应为 64 位十六进制");
            }
        }
    }
    // ---- 渠道远端审批(QQ 接入单 Q6;statusless 事实行)----
    else if (line.kind == K::ChannelApprovalRequested) {
        // 宿主发出的审批卡事实:token 只入 hash(不透明凭证不入账);工具
        // 名与规范参数 hash 钉住"批的是什么"(参数变化须重新申请,hash 是
        // 对账锚);身份摘要带渠道/账号/会话/操作者;期限(deadlineMs)供
        // 迟到裁决对账。turnId 是信封字段(与 gateway.work.bound 同款锚)。
        for (const auto* key : {"tokenHash", "tool", "argsSha256", "channelId", "accountId",
                                "conversationId", "operatorId"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) {
                return error;
            }
        }
        if (!IsHex64(line.payload["tokenHash"].get<std::string>())) {
            return Err("schema3.bad_type",
                       "channel.approval.requested.tokenHash 应为 64 位十六进制");
        }
        if (!IsHex64(line.payload["argsSha256"].get<std::string>())) {
            return Err("schema3.bad_type",
                       "channel.approval.requested.argsSha256 应为 64 位十六进制");
        }
        if (!line.payload.contains("deadlineMs") ||
            !JsonIsNonNegativeInt(line.payload["deadlineMs"])) {
            return Err("schema3.bad_type", "channel.approval.requested.deadlineMs 应为非负整数");
        }
        if (!line.turn_id.has_value()) {
            return Err("schema3.missing_field",
                       "channel.approval.requested 必带 turnId(审批属哪一轮)");
        }
    } else if (line.kind == K::ChannelApprovalResolved) {
        // 裁决事实:tokenHash 与 requested 对账;decision ∈ approved/declined/
        // timeout/cancelled/card_failed(by=操作者 id 或收口原因的稳定串);
        // interactionId 是平台回调身份(宿主裁决的原料,幂等对账用)。
        for (const auto* key : {"tokenHash", "decision", "by"}) {
            if (auto error = CheckStringField(kind_name, line.payload, key)) {
                return error;
            }
        }
        if (!IsHex64(line.payload["tokenHash"].get<std::string>())) {
            return Err("schema3.bad_type",
                       "channel.approval.resolved.tokenHash 应为 64 位十六进制");
        }
        const std::string decision = line.payload["decision"].get<std::string>();
        if (decision != "approved" && decision != "declined" && decision != "timeout" &&
            decision != "cancelled" && decision != "card_failed") {
            return Err("schema3.bad_type",
                       "channel.approval.resolved.decision 须为 approved/declined/timeout/"
                       "cancelled/card_failed 之一");
        }
    }
    // ---- T11 / V3-GAP-06 五域遗漏事实(Session v3 旧设计清理单)----
    else if (line.kind == K::SessionTitleApplied) {
        // 来源分家(T11-A):source ∈ manual(/title)/local(首问启发式)/
        // generated(模型精炼,信封带真 titleGenerationId)/inherited(resume
        // 继承源场已采用标题,载荷带 inheritedFrom)。title 必填非空;
        // oldTitle 可空(首枚)。generated 行的生成身份由信封
        // titleGenerationId 承载(必填,见 IdRequirementForKind 之外的
        // 此处强校验),manual/local 不伪造——老档 manual 带伪造号的行读取
        // 兼容,不在此拒卷。
        if (auto error = CheckStringField(kind_name, line.payload, "title")) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "source")) {
            return error;
        }
        const std::string source = line.payload["source"].get<std::string>();
        if (source != "manual" && source != "local" && source != "generated" &&
            source != "inherited") {
            return Err("schema3.bad_type",
                       "session.title.applied.source 须为 manual/local/generated/inherited 之一");
        }
        if (source == "generated" && !line.title_generation_id.has_value()) {
            return Err("schema3.missing_field",
                       "session.title.applied(source=generated) 必带 titleGenerationId(生成身份)");
        }
        if (source == "inherited") {
            if (auto error = CheckRefField(kind_name, line.payload, "inheritedFrom", false)) {
                return error;
            }
            if (!line.payload.contains("inheritedFrom")) {
                return Err("schema3.missing_field",
                           "session.title.applied(source=inherited) 必带 inheritedFrom 指源场事件");
            }
        }
    } else if (line.kind == K::SessionContextWindowApplied) {
        // 上下文预算单(P1):窗口预算的事实提交。contextWindow 必填
        // 正整数(token 数);oldContextWindow 可空(首枚/未变更不写)。
        // provider/model 是"这份预算给谁"的身份——恢复裁决靠它防拿模型
        // A 的预算套给模型 B,可空(旧档/单测的最小写入),空按身份不明
        // 读,不猜。source ∈ manual(/context 与面板)/initial(开场快照)/
        // resumed(恢复裁决落账),可空按 manual 读(老行为不分来源)。
        if (!line.payload.contains("contextWindow") ||
            !JsonIsNonNegativeInt(line.payload["contextWindow"])) {
            return Err("schema3.bad_type",
                       "session.context_window.applied.contextWindow 应为非负整数(token 数)");
        }
        if (line.payload.contains("contextWindow") &&
            line.payload["contextWindow"].get<std::uint64_t>() == 0) {
            return Err("schema3.bad_type",
                       "session.context_window.applied.contextWindow 应为正整数(0 不是有效预算)");
        }
        if (line.payload.contains("oldContextWindow") && !line.payload["oldContextWindow"].is_null() &&
            !JsonIsNonNegativeInt(line.payload["oldContextWindow"])) {
            return Err("schema3.bad_type",
                       "session.context_window.applied.oldContextWindow 应为非负整数或省略");
        }
        for (const auto* key : {"provider", "model", "source"}) {
            if (line.payload.contains(key) && !line.payload[key].is_string()) {
                return Err("schema3.bad_type",
                           std::string("session.context_window.applied.") + key + " 应为 string");
            }
        }
        if (line.payload.contains("source")) {
            const std::string source = line.payload["source"].get<std::string>();
            if (!source.empty() && source != "manual" && source != "initial" && source != "resumed") {
                return Err("schema3.bad_type",
                           "session.context_window.applied.source 须为 manual/initial/resumed 之一");
            }
        }
    } else if (line.kind == K::TitleExtracted) {
        // 自动生成流的"判词到手"事实(T11-A):提取出的标题非空;迟到生成
        // 也照记(是否采用看 session.title.applied 有无,不在本行裁决)。
        if (auto error = CheckStringField(kind_name, line.payload, "title")) {
            return error;
        }
    } else if (line.kind == K::SessionEnvironmentCaptured) {
        // 环境快照事实(T11-C):完整快照在 blob,事件只带引用 + 重现等级
        // + 取材缺口;configRedacted 明说脱敏已做(快照里的配置件是调用方
        // 脱敏后的,脱敏合同在装配层)。没采集的场没有本行,读取侧
        // 按缺件处理,不从当前环境补造。
        const auto snapshot = line.payload.find("snapshotRef");
        if (snapshot == line.payload.end() || !snapshot->is_object() ||
            !trajectory::BlobRef::MatchesShape(*snapshot)) {
            return Err("schema3.bad_ref",
                       "session.environment.captured.snapshotRef 应为 BlobRef 五键形状(§8.2)");
        }
        if (auto error = CheckStringField(kind_name, line.payload, "replayLevel")) {
            return error;
        }
        const auto gaps = line.payload.find("gaps");
        if (gaps == line.payload.end() || !gaps->is_array() ||
            !std::all_of(gaps->begin(), gaps->end(),
                         [](const nlohmann::json& item) { return item.is_string(); })) {
            return Err("schema3.bad_type", "session.environment.captured.gaps 应为 string 数组");
        }
        const auto redacted = line.payload.find("configRedacted");
        if (redacted == line.payload.end() || !redacted->is_boolean()) {
            return Err("schema3.bad_type",
                       "session.environment.captured.configRedacted 应为 boolean");
        }
    } else if (line.kind == K::ApprovalModeApplied) {
        // 审批档位事实(T11-B):档位变更与单次审批分家(单次审批走 channel
        // .approval.* / 确认门)。mode 用共享机器名(default/accept_edits/
        // yolo/auto/dont_ask);source 分 launch/user_toggle/resume_recomputed/
        // inherited;policyVersion 钉裁决语义版本(档位枚举 + 宽严序)。
        // 账不裁决:生效值在宿主审批档内存态,恢复按当前策略重算。
        if (auto error = CheckStringField(kind_name, line.payload, "mode")) {
            return error;
        }
        const std::string mode = line.payload["mode"].get<std::string>();
        if (mode != "default" && mode != "accept_edits" && mode != "yolo" && mode != "auto" &&
            mode != "dont_ask") {
            return Err("schema3.bad_type",
                       "approval.mode.applied.mode 须为 default/accept_edits/yolo/auto/dont_ask");
        }
        if (auto error = CheckStringField(kind_name, line.payload, "source")) {
            return error;
        }
        const std::string fact_source = line.payload["source"].get<std::string>();
        if (fact_source != "launch" && fact_source != "user_toggle" &&
            fact_source != "resume_recomputed" && fact_source != "inherited") {
            return Err("schema3.bad_type",
                       "approval.mode.applied.source 须为 launch/user_toggle/resume_recomputed/"
                       "inherited 之一");
        }
        if (auto error = CheckStringField(kind_name, line.payload, "policyVersion")) {
            return error;
        }
        const auto old_mode = line.payload.find("oldMode");
        if (old_mode != line.payload.end() && old_mode->is_string() &&
            !old_mode->get<std::string>().empty()) {
            const std::string old = old_mode->get<std::string>();
            if (old != "default" && old != "accept_edits" && old != "yolo" && old != "auto" &&
                old != "dont_ask") {
                return Err("schema3.bad_type",
                           "approval.mode.applied.oldMode 须为合法档位机器名");
            }
        }
    } else if (line.kind == K::ToolVerificationRecorded) {
        // 验证事实(T11-D):关联工具走信封 actionId(可空——非工具锚的
        // 验证点不硬塞);产物与版本按需带(artifactRefs 数组 /
        // subjectVersion 字符串)。passed 只写真值;producer 说谁验的。
        if (auto error = CheckStringField(kind_name, line.payload, "verificationId")) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "kind")) {
            return error;
        }
        const auto passed = line.payload.find("passed");
        if (passed == line.payload.end() || !passed->is_boolean()) {
            return Err("schema3.bad_type", "tool.verification.recorded.passed 应为 boolean");
        }
        if (auto error = CheckStringField(kind_name, line.payload, "producer")) {
            return error;
        }
        const auto artifacts = line.payload.find("artifactRefs");
        if (artifacts != line.payload.end()) {
            if (!artifacts->is_array()) {
                return Err("schema3.bad_type",
                           "tool.verification.recorded.artifactRefs 应为数组");
            }
        }
    } else if (line.kind == K::ToolVerificationInvalidated) {
        // 失效事实(T11-D):只记观察,不改旧 verification.recorded 行,也
        // 不触发工具重做。reason 说为什么失效(subject_modified 等)。
        if (auto error = CheckStringField(kind_name, line.payload, "verificationId")) {
            return error;
        }
        if (auto error = CheckStringField(kind_name, line.payload, "reason")) {
            return error;
        }
    } else if (line.kind == K::ToolObservationLate) {
        // 迟到响应观察(T11-D):终态已提交后来到的响应事实。绝不改旧终态
        // (tool.execution.* 终态唯一),也不触发重做。cause 用稳定码
        //(mcp_timeout_dropped 等);jsonrpcRequestId 可选(非 JSON-RPC 路
        // 没有)。
        if (auto error = CheckStringField(kind_name, line.payload, "cause")) {
            return error;
        }
        const auto jsonrpc = line.payload.find("jsonrpcRequestId");
        if (jsonrpc != line.payload.end() && !JsonIsNonNegativeInt(*jsonrpc)) {
            return Err("schema3.bad_type",
                       "tool.observation.late.jsonrpcRequestId 应为非负整数");
        }
    } else if (line.kind == K::RecoveryNoteRecorded) {
        // 恢复注记(T11-D):恢复侧补的 append-only 观察(未知副作用、四档
        // 恢复结论的缘由),不改旧行。
        if (auto error = CheckStringField(kind_name, line.payload, "note")) {
            return error;
        }
    } else if (line.kind == K::ContextPressureRecorded) {
        // 容量压力与预算裁决(T11-E):发送前的判定事实。verdict ∈
        // reserve_clamped(应急收窄放行)/exceeded_denied(拒发)/
        // max_tokens_degraded(优雅降级);四项数字账与 v2 同名事件同口径;
        // remainingTokens 是窗口减三项后的余量。禁携带 usage 一类累计用量
        // 字段——用量唯一可累计事实是 assistant message 的 usage owner(§五),
        // 本行不得成为第二份账。
        if (auto error = CheckStringField(kind_name, line.payload, "phase")) {
            return error;
        }
        if (line.payload["phase"].get<std::string>() != "preflight") {
            return Err("schema3.bad_type",
                       "context.pressure.recorded.phase 现只认 preflight");
        }
        if (auto error = CheckStringField(kind_name, line.payload, "verdict")) {
            return error;
        }
        const std::string verdict = line.payload["verdict"].get<std::string>();
        if (verdict != "reserve_clamped" && verdict != "exceeded_denied" &&
            verdict != "max_tokens_degraded") {
            return Err("schema3.bad_type",
                       "context.pressure.recorded.verdict 须为 reserve_clamped/exceeded_denied/"
                       "max_tokens_degraded 之一");
        }
        for (const auto* key : {"estimatedInputTokens", "reservedOutputTokens",
                                "protocolHeadroomTokens", "windowTokens"}) {
            const auto value = line.payload.find(key);
            if (value == line.payload.end() || !JsonIsNonNegativeInt(*value)) {
                return Err("schema3.bad_type",
                           std::string("context.pressure.recorded.") + key + " 应为非负整数");
            }
        }
        const auto remaining = line.payload.find("remainingTokens");
        if (remaining != line.payload.end() && !JsonIsNonNegativeInt(*remaining)) {
            return Err("schema3.bad_type",
                       "context.pressure.recorded.remainingTokens 应为非负整数");
        }
        if (line.payload.contains("usage") || line.payload.contains("cumulativeUsageTokens")) {
            return Err("schema3.bad_type",
                       "context.pressure.recorded 禁携带累计用量字段(usage 唯一 owner 在 "
                       "assistant message,§五)");
        }
    }
    // pending 类必须带 reason(§4.14)。
    if (line.status == OpStatus::Pending && !line.payload.contains("reason")) {
        return Err("schema3.missing_field",
                   std::string(kind_name) + " pending 必须带 payload.reason(§4.14)");
    }
    return std::nullopt;
}

}  // namespace lubancode::trajectory::v3
