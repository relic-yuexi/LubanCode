// v3 compact 运行时接线(compact 全链唯一驱动者):把已落库的
// v3::CompactSession 状态机接进会话运行时——触发(manual/auto)、范围
// 冻结、发送前容量门禁与整轮回退(§4.64)、压缩请求组装(压缩专用
// system + 材料清单 + 指令,§4.6)、模型采样、候选留档、必需内容校验
// (§4.8)、compact.applied 原子提交。单子
// todos/session轨迹v3_消息主轴树链与四角色壳收敛设计.todo §4.6-4.10/
// §4.37-4.41/§4.64。
//
// 分层:本件只依赖 trajectory/v3 库(writer/compact/reader)与 nlohmann,
// 不认 api::Backend——压缩模型经 V3CompactModelClient 抽象口递进
// (生产侧适配在 app 层用 agent::SampleModel 铸,单测喂桩)。token 估算
// 首版 bytes/4(§1.14:ceil(utf8Bytes/4));§4.36 的"估算=内置 hook"切换
// 等 LuaHook P0-B,本棒不接中间件。
//
// 触发语义(§1.15/§4.37):顶层 trigger 只分 manual/auto;auto 的 reason
// 分 threshold(水位触发)/pre_send_overflow(发送前容量门禁不通过)/
// context_overflow(provider 报输入超窗)。
//
// 撞窗回退(§4.64):本地预检 Ic+Oc+Mc<=Cc 不过时,先把保留尾部(R)中
// 仅供参考的整轮移出摘要输入;仍不足从可压缩历史(H)最新一轮起整轮移出
// 组成连续保留尾部 K——目标一次回退至少让出 minRetreatTokens(首版
// 8192),整轮较大允许超出,不拆工具原子组;每步落 compact.range.
// retreated。回退不发明知超限的请求;H 退空仍不过则 rejected 收场。
//
// 崩溃边界(§4.6/§4.8):applied 落稳前一切只是候选,resume 仍用旧上下文
// (writer::Continue 重放 open_compact_ids);applied 落稳后 resume 从
// applied 重建新链。本运行时不另造恢复路径,只保证每步先落账再动手。
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "trajectory/v3/writer.hpp"

namespace lubancode::runtime {

// ---------------------------------------------------------------------------
// 压缩模型客户端抽象(生产接 api::Backend,测试喂桩)
// ---------------------------------------------------------------------------

// 一次压缩请求的回复。ok=false 时其余字段只在有料时填。
struct V3CompactModelReply {
    bool ok = false;
    // 稳定失败码:provider_error / sse_error / empty_response /
    // input_context_overflow(服务端确认输入超窗)……
    std::string error_code;
    std::string error_detail;  // 人话(原始错误摘要,不进事件 payload 正文)
    std::string text;          // assistant 正文(成功时;空正文按失败收)
    // finish_reason=length 一类:候选按 truncated 留档,不 applied(§4.39)。
    bool truncated = false;
    // Fork 缓存复用因模型意外返回 tool_use 而降级回纯文本投影重试时置真(诊断对账用)。
    bool fell_back_to_projected = false;
    // provider 实报 usage;缺失给 nullopt——usage 唯一 owner,缺实报不补 0
    // (§4.12/§5.1"provider usage 缺失不补 0")。
    std::optional<nlohmann::json> usage;
};

class V3CompactModelClient {
public:
    virtual ~V3CompactModelClient() = default;
    // system:压缩专用 system 正文;messages:摘要材料投影视图(
    // BuildCompactMaterialView 的产出,链序)+ 末尾一条压缩指令。视图里
    // 规范 thinking 块的 signature/responses_item 与不透明思考块已剥离:
    // 可读思考正文按普通文本材料重放,不冒充摘要模型的新思考。适配端只读
    // 视图,不回写账本——原始消息一字不动。同步;永不抛。
    virtual V3CompactModelReply Send(const std::string& system,
                                     const std::vector<nlohmann::json>& messages) = 0;

    // 同 provider+model 前缀压缩的 Fork 缓存复用能力探测:
    // 当本次材料恰好是链头前 prefix_chain_messages 条连续消息(共 total_chain_messages 条,
    // 且未做 step_scope 抽段)时,客户端若确认主会话请求基座(tools + system + 原生消息前缀)
    // 协议完备、可直接追加压缩指令命中上游前缀缓存,返回 true。默认 false(所有桩客户端与
    // 跨模型路由维持纯文本投影路径)。
    virtual bool CanForkLivePrefix(std::size_t prefix_chain_messages,
                                   std::size_t total_chain_messages,
                                   bool has_step_scope) const {
        (void)prefix_chain_messages;
        (void)total_chain_messages;
        (void)has_step_scope;
        return false;
    }

    // 不能 Fork 时的首条原因(空串=可 Fork 或客户端不支持);仅用于 compact notes 诊断。
    virtual std::string ForkRejectReason(std::size_t prefix_chain_messages,
                                         std::size_t total_chain_messages,
                                         bool has_step_scope) const {
        (void)prefix_chain_messages;
        (void)total_chain_messages;
        (void)has_step_scope;
        return {};
    }

    // Fork 缓存复用路径的完整请求估算快照(含 tools + 主会话 system + 原生消息前缀 +
    // 末尾压缩指令,剥离不计费防重放签名元数据以防 bytes/4 虚高)。返回 nullopt 时回退材料估算。
    virtual std::optional<nlohmann::json> BuildForkedEstimateSnapshot(
        std::size_t prefix_chain_messages, const std::string& special_system,
        const std::string& instruction) const {
        (void)prefix_chain_messages;
        (void)special_system;
        (void)instruction;
        return std::nullopt;
    }

    // 执行 Fork 缓存复用采样;若模型违背纯文本禁令意外返回 tool_use,实现可回退至
    // Send(special_system, fallback_projected_messages) 并置 fell_back_to_projected=true。
    virtual V3CompactModelReply SendForkedLivePrefix(
        std::size_t prefix_chain_messages, const std::string& special_system,
        const std::string& instruction,
        const std::vector<nlohmann::json>& fallback_projected_messages) {
        (void)prefix_chain_messages;
        (void)instruction;
        return Send(special_system, fallback_projected_messages);
    }
};

// ---------------------------------------------------------------------------
// B 阶段(压缩后主模型回放)兼容裁决三态
// ---------------------------------------------------------------------------

// "摘要 + 保留尾部"换掉前缀后,保留尾部里的签名/加密 reasoning/原生 item
// 能否继续回放,由协议适配层(方言/能力声明)裁决;本运行时不按模型名猜,
// 也不把未声明报成已确认不兼容。三态:
//   Unsupported——适配层明证不可回放:拒绝压缩(阶段 B),报模型与范围;
//   Unknown——能力未声明(当前生产装配的缺省):放行,保留尾部按原样
//             保真回放(签名/加密字节不动),结果与 notes 如实标注未证实;
//   Supported——适配层明证可回放:放行,notes 记已证实。
enum class V3CompactReplaySupport {
    Unsupported,
    Unknown,
    Supported,
};

// 三态的账面名(prepared 快照/结果/诊断共用;测试与接线可对表)。
inline const char* V3CompactReplaySupportName(V3CompactReplaySupport support) {
    switch (support) {
        case V3CompactReplaySupport::Supported:
            return "supported";
        case V3CompactReplaySupport::Unsupported:
            return "unsupported";
        case V3CompactReplaySupport::Unknown:
            break;
    }
    return "unknown";
}

// ---------------------------------------------------------------------------
// 容量与策略(§4.40/§4.64)
// ---------------------------------------------------------------------------

struct V3CompactProfile {
    // Cc:压缩模型上下文窗口(token)。0 = 未知——门禁不做,结果里明说
    // "窗口未知未校验",不假装核过(与 v2 CompactBudget 同口径)。
    std::uint64_t compact_window_tokens = 0;
    // Oc:压缩请求的有效输出预留(模型有效 max_tokens,§1.18)。
    std::uint64_t compact_output_reserve_tokens = 4096;
    // Mc:显式安全余量(协议头/估算误差边)。
    std::uint64_t compact_margin_tokens = 2048;
    // 主模型窗口/输出预留:applied 前的第二道门禁(S+Q新+K+O主<=C主,
    // §4.64"前后两道容量门禁")。窗口 0 = 不做,如实标注。AR-10 起:注入
    // 了 V3CompactRunInput::main_request_budget 时,这道门禁吃完整主请求
    // 评估口的数字(工具定义/最终 system/输出预留都在口的闭包与快照里);
    // 预留可被口的 outputReserveTokens 压过(FD-02 最终出站快照)。
    std::uint64_t main_window_tokens = 0;
    std::uint64_t main_output_reserve_tokens = 0;
    // 一次回退至少让出的 token(§4.64 首版建议 8192)。
    std::uint64_t min_retreat_tokens = 8192;
    // 同一恢复操作的回退(计划修订)上限;超限或退空仍不过则 rejected。
    int max_retreat_steps = 3;
    // 压缩模型身份(candidate 落档与请求快照用)。
    std::string provider;
    std::string wire;
    std::string model;
    // 主模型身份(B 阶段回放判定的报错/诊断点名用;空 = 调用方未给,
    // 诊断降级为不点名,不猜)。B 阶段回放的是"摘要+保留尾部"续接,
    // 责任模型是主模型,不是压缩路由。
    std::string main_provider;
    std::string main_wire;
    std::string main_model;
    // 估算口径名(进 tokenMetric 与回退事件)。
    std::string estimator = "utf8_bytes_div4";
};

// ---------------------------------------------------------------------------
// 一次压缩的入参与结果
// ---------------------------------------------------------------------------

struct V3CompactRunInput {
    std::string trigger;  // manual | auto(§1.15 顶层只此两值)
    std::string reason;   // user_command | threshold | pre_send_overflow | context_overflow
    // turn 中途自动压缩挂主 turn(T12-C:只认调用方递进的真实主轮号,
    // 接线层从账本 OpenMainTurnId 取,运行时不从链上猜);空闲手动为
    // nullopt(§4.6:不假称上一轮仍在运行)。
    std::optional<std::string> parent_turn_id;
    // 校验清单快照(§4.8 内容结构)。认得的键:
    //   schema(版本串)、requiredStringFields[](非空 string)、
    //   requiredArrayFields[](在场的数组)、requiredOpenItems[](逐字守恒)、
    //   minSummaryChars(正文最短码点数,缺省 40)
    // 空对象/缺键按缺省合同(与 v2 manifest 同形:goal/next_action 非空串,
    // constraints/open_items 数组,末尾 ```json 围栏)。
    nlohmann::json requirements_snapshot = nlohmann::json::object();
    // 调用方钉死的整轮保留(未完成主 turn 等);运行时另把工具动作未收口
    // 的 turn 并进保护集(§4.8"工具配对"行:未完成 turn 保留完整消息结构)。
    std::vector<std::string> protected_turn_ids;
    // Capacity recovery may summarize closed old steps of parent_turn_id.
    // Explicitly protected other turns remain indivisible.
    bool allow_closed_step_compaction = false;
    // 压缩专用 system 正文(§4.3:另存实际内容,不替换会话 system)。
    // 空串 = 用本运行时的缺省模板。
    std::string special_system;
    // /compact <重点>:重点保留一段(进指令,不进校验清单)。
    std::string focus;

    // P1-C(compact 旁路请求切槽,§4.36/§7.2):压缩请求的输入估算经宿主
    // 的 PreRequest/estimate 槽位——用户同名替换的估算器对 compact 请求同
    // 样生效,旁路不再自带第二份公式。入参 = 模型输入快照({system,
    // messages, instruction});出参 = EST1 形状(须含 estimatedInputTokens)。
    // 空 = 旧路(消息级 bytes/4 合成;未接槽的调用方行为一字不变)。
    // 槽失败 → 本次压缩按 estimate_failed 收口,不回落内置公式假装核过
    //(§4.36 fail closed)。生产装配见 session_commands 的
    // runtime::EstimateBypassRequestTokens。
    std::function<std::expected<nlohmann::json, std::string>(const nlohmann::json&)> estimate;

    // AR-10(采用门禁核完整主请求):applied 前第二道门禁(7.9
    // post_compact_budget)的完整主请求预算评估口。病灶:压缩前输入允许
    // 宿主 estimate 槽替换,旧门禁却绕回 bytes/4 的部分请求——system +
    // 摘要 + 保留尾部,没有工具定义、没有最终 system 叠层、没有输出上限
    // 覆盖;候选可能记为预算通过并 applied,下一主请求又因完整输入超窗
    // 被挡,形成额外压缩或反复回退。本口补这一课:
    //   入参 = 候选主请求快照(链序 JSON):
    //     system —— 会话主 system(账本根消息正文;最终叠层由槽的闭包
    //               持有真值,可覆盖这份基座);
    //     messages —— 候选历史:链头新摘要(role=user 携带摘要正文,与
    //               compact.applied 落账同形)+ 保留尾部账本原样消息
    //              (签名/加密载荷保真——B 阶段回放的就是这份);
    //   出参 = EST1 形状:estimatedInputTokens 必填(完整主请求的输入
    //     估算——同一份工具定义、最终 system、输出预留都在槽的闭包里,
    //     本运行时不重复解释,FD-02 的最终出站快照在接线层消费);可选
    //     outputReserveTokens(最终快照的真预留),给了就压过
    //     profile.main_output_reserve_tokens(最终事实只此一份)。
    // 空 = 旧路(tokens_after bytes/4 + profile 预留),未接线调用方行为
    // 一字不变。槽失败/形状不合 → post_compact_budget 落 failed(fail
    // closed):候选保留、链一字不动,不假装核过。benefit(7.8)仍是
    // 结构收益尺(bytes/4 前后对照),与这道门禁的真实下一请求口径分开
    // 标注,不混一笔。
    std::function<std::expected<nlohmann::json, std::string>(const nlohmann::json&)>
        main_request_budget;

    // T12-B(V3-GAP-07,SessionV3 旧设计清理单):/compact --dry-run 的干跑位。
    // 同一候选范围与容量规划器只算不压:不开场(compact.requested 不落)、
    // 不写任何事件(含 compact.range.retreated)、不发模型、不碰 context;
    // 门禁回退按同一只梯子模拟。干跑经同一入参(含 estimate 槽——估算器
    // 是容量规划器本体,纯函数;副作用 Hook 的调用归 CLI 装配层避免,不在
    // 这里)。结果只报结构可回收量与门禁数字,不编造摘要实际 token
    //(tokens_after 恒 0)。
    bool dry_run = false;

    // B 阶段(压缩后主模型回放)的兼容裁决来源:协议适配层对"签名/加密
    // reasoning/原生 item 在拟议前缀下能否原样回放"的声明。默认 Unknown
    // ——当前生产装配没有已接线的适配层证据(方言只声明"签名必须随块
    // 回传"的义务,不声明"前缀替换后仍有效"),拿不到就如实交未知,
    // 不按模型名猜,也不把未知报成已确认不兼容。接线层将来接通方言/
    // 能力真证时在此填写。
    V3CompactReplaySupport replay_support = V3CompactReplaySupport::Unknown;
};

struct V3CompactRunResult {
    bool began = false;      // false = 没开成场(busy/账读不了)
    bool applied = false;    // compact.applied 落稳
    std::string compact_id;  // 贯穿身份(began 时非空)
    std::string turn_id;     // 内部回合(compact-turn-*)
    // 终态:applied / failed / cancelled / rejected / busy / not_begun
    std::string terminal_kind;
    // 终态 reason(拒绝/失败的稳定码:validation_failed / no_eligible_
    // history / input_capacity_exceeded / retreat_budget_exhausted /
    // source_conflict / provider_error / empty_compact_response /
    // compact.replay_prefix_incompatible(保留尾部含签名/加密载荷且适配层
    // 明证不可回放)/ …)
    std::string reason;
    // 同一口径(bytes/4)的前后上下文数字;applied 时即 applied 事件里的
    // contextTokensBefore/After(显示侧压缩分界线吃这两枚,§4.11)。
    std::optional<std::uint64_t> post_compact_input_tokens;  // 完整候选请求估算，不含输出预留
    std::uint64_t tokens_before = 0;
    std::uint64_t tokens_after = 0;
    int model_calls = 0;       // no_eligible_history/容量拒绝时为 0(不空调模型)
    int retreat_steps = 0;     // 实际发生的计划修订次数
    bool gate_checked = false;  // Cc>0 时做过发送前门禁
    bool window_unknown = false;  // Cc=0:门禁没做,如实标注
    std::vector<std::string> notes;  // 人话进度(终端/日志用,不进事件账)

    // ---- T12-B 干跑面(仅 dry_run=true 时填;真跑除注明外不填)----
    bool dry_run = false;          // 本次是干跑(terminal_kind="dry_run" = 算完了)
    std::size_t removed_messages = 0;   // 可压范围消息数
    std::size_t retained_messages = 0;  // 保留尾部消息数
    std::uint64_t removed_tokens = 0;   // 可压范围 token(bytes/4;结构估算)
    std::uint64_t retained_tokens = 0;  // 保留尾部 token(bytes/4;结构估算)
    std::vector<std::string> removed_turns;    // 可压范围轮号;游离段(旧摘要)记 "(旧摘要)"
    std::vector<std::string> protected_turns;  // 受保护轮(不进可压范围)
    nlohmann::json step_scope = nlohmann::json::object();  // 容量恢复动当前轮闭合旧 step 的范围
    std::uint64_t estimated_input_tokens = 0;  // 门禁最后一算(含回退后;真跑也填);无门禁 = 0
    std::uint64_t gate_budget_tokens = 0;      // Cc-Oc-Mc(真跑也填);无门禁 = 0
    bool fits_budget = false;                  // 估算输入装得下预算(含回退后)

    // ---- 签名/加密思考载荷的兼容决策面(P0 诊断;dry-run 与实跑同填,
    // 与窗口未知是两笔账)----
    // 保留尾部(压缩后主模型续接的部分)是否含签名/加密思考载荷——只认
    // 规范消息块与协议元数据,业务 JSON 里的同名键不误报。
    bool retained_prefix_bound_payload = false;
    // 本次 B 阶段判定依据的三态裁决(入参透传,决策来源可追溯)。
    V3CompactReplaySupport replay_support = V3CompactReplaySupport::Unknown;
};

// ---------------------------------------------------------------------------
// 主入口
// ---------------------------------------------------------------------------

// 跑一次 v3 compact 全链(单发、同步):Begin -> 范围计划 -> 发送前门禁与
// 整轮回退 -> Freeze -> 压缩专用 system + 指令 -> prepared -> 采样 ->
// 候选(截断标 truncated) -> 校验 -> applied / 失败三态。
// writer 是会话 v3 主账的唯一写者;同一主上下文一次只运行一个 compact
// (已有进行中的 compact 时返回 busy,不另开场)。
// input.dry_run=true(T12-B):同一候选范围与容量规划器只算不压——不开场、
// 不落任何事件、不调 client;结果 terminal_kind="dry_run" 携结构数字,
// tokens_after 恒 0(不编造摘要实际 token)。
V3CompactRunResult RunV3Compact(trajectory::v3::V3Writer& writer,
                                V3CompactModelClient& client, const V3CompactProfile& profile,
                                V3CompactRunInput input);

// 估算口径(§1.14 首版):ceil(utf8 字节数 / 4)。公开给测试与显示侧对表。
std::uint64_t EstimateV3TokensUtf8Div4(std::string_view utf8);

// 压缩材料纯文本序列化:把 BuildCompactMaterialView 产出的历史消息视图与末尾
// 压缩指令拼成单条 user 纯文本提示词,彻底避免无 tools 声明时携带 tool_use /
// tool_result 结构块、相邻同角色消息与签名思考块引发的上游协议拒绝或空响应。
std::string SerializeV3CompactMaterialPrompt(const std::vector<nlohmann::json>& messages);

// 当前 v3 主链(system + 链上有效消息)的 bytes/4 估算总和,与 RunV3Compact 的
// tokens_before / tokens_after 同尺;读账失败返回 0。供自动压缩滞回判定对账。
std::uint64_t EstimateV3CurrentChainTokens(const trajectory::v3::V3Writer& writer);

}  // namespace lubancode::runtime
