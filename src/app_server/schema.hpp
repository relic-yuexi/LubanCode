// app-server 报文形状与校验(纯函数):一行 JSON 进来,先折成三种信封
// 之一——请求(带 id/method/params)、通知(只带 method/params)、响应
// (带 id,二选一带 result 或 error)。坏报文折不成,给出稳定错误码与
// 一句人话,交回连接层去回错、退线。
//
// 校验只查信封与各方法的参数表,不执行任何业务。jsonrpc:"2.0" 字段
// 已冻结(阶段 3):入站一律不校验(带不带都认),出站不带
// (kEmitJsonRpcField = false,翻它 = 协议破坏,须 bump 版本)。
//
// 测试不许把整条黄金报文写死成字符串比对:所有断言都 parse 之后逐字段
// 查,给字段增减留活口。
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "app_server/protocol.hpp"

namespace lubancode::app_server {

// ---------------------------------------------------------------------------
// 出站信封
// ---------------------------------------------------------------------------

// 一条事件(notification 形状,出站的主体):
//   {"method":"item/delta","params":{...}}
// jsonrpc 字段按 kEmitJsonRpcField 决定带不带。
nlohmann::json MakeEvent(std::string_view method, nlohmann::json params);

// 一条响应(成功):{"id":N,"result":{...}}。
nlohmann::json MakeResult(std::int64_t id, nlohmann::json result);

// 一条响应(失败):{"id":N,"error":{"code":C,"message":M,"data":D?}}。
// id 已知必须原样回;彻底解不出 id 的入站消息(parse 失败)回 null id。
// data 可给可不给,给了塞进 error 对象。
nlohmann::json MakeError(std::int64_t id, int code, std::string_view message,
                         const nlohmann::json& data = nlohmann::json());

// id 为 null 的错误响应(入站整行不是 JSON 时唯一能回的东西)。
nlohmann::json MakeErrorForUnparseable(int code, std::string_view message);

// 折好的出站信封 -> 一行 UTF-8 JSON(不带换行)。走 platform::
// DumpJsonSanitized 兜底,树里万一混进坏 UTF-8 也绝不抛异常——出站行
// 必须永远可解析。
std::string SerializeMessage(const nlohmann::json& message);

// ---------------------------------------------------------------------------
// 入站信封
// ---------------------------------------------------------------------------

// 入站消息折出来的形状。三种互斥:
//   Request    —— 带数字 id 与 method,要回响应;
//   Notification —— 只带 method,不回;
//   Response   —— 带 id 与 result/error 二选一:前端对服务端反向请求
//                 (审批/ask_user,骨架期只留位)的答复走这个形状进来。
struct IncomingRequest {
    std::int64_t id = 0;
    std::string method;
    nlohmann::json params = nlohmann::json::object(); // 缺省空对象
};

struct IncomingNotification {
    std::string method;
    nlohmann::json params = nlohmann::json::object();
};

struct IncomingResponse {
    std::int64_t id = 0;
    bool is_error = false;
    nlohmann::json result = nlohmann::json(); // 成功:result;失败:error 对象
};

// 折不成任何合法信封时的错。code 是稳定错误码(见 protocol.hpp),
// message 给人看。
struct EnvelopeError {
    int code = kErrInvalidRequest;
    std::string message;
    // 坏消息里如果还捞得出数字 id,带上——响应好对上号;捞不出用
    // has_id=false,回 null id。
    bool has_id = false;
    std::int64_t id = 0;
};

// 折好的入站消息。
struct IncomingMessage {
    enum class Kind { Request, Notification, Response };
    Kind kind = Kind::Notification;
    // 三种形状按 kind 取用,其余的保持默认值。
    IncomingRequest request;
    IncomingNotification notification;
    IncomingResponse response;
};

// 一行 JSON -> 入站信封。合法折出 Kind;不合法给 EnvelopeError:
//   - 整行不是 JSON(或不是对象)→ kErrParseError,id 无从谈起;
//   - 带数字 id 但没有 method(有 result/error 任一)→ Response;
//   - 带数字 id 与 method(字符串)→ Request;
//   - 只带 method(字符串)→ Notification;
//   - id 类型不对(字符串/浮点/布尔)、method 不是字符串、既没 method
//     又没 result/error → kErrInvalidRequest。
// 空 params 视为合法(方法自己的参数表再查)。
std::optional<IncomingMessage> ParseIncoming(const std::string& line, EnvelopeError& out_error);

// ---------------------------------------------------------------------------
// 各方法参数表(骨架期接线的四个:initialize/thread/start/turn/start,
// 外加 initialized/shutdown/thread/stop/thread/list 这些轻量法子)
// ---------------------------------------------------------------------------

struct InitializeParams {
    std::string client_name;    // 可选,给日志看
    std::string client_version; // 可选
};

struct ThreadStartParams {
    std::string cwd; // 可选:本场会话的工作目录(空 = 服务进程当前目录)
};

struct TurnStartParams {
    std::string thread_id;   // 必填
    std::string text;        // 必填(空串不合法;只发图片也得带一句说明文字)
    // 图片输入(阶段 3 冻结):images 数组,元素形状对齐 api::ImageBlock——
    // mediaType/data(不带 data URL 前缀的 base64)/可选 filename/width/
    // height。不传或空数组 = 纯文本。
    std::vector<nlohmann::json> images;
};

// 参数校验结果。ok=false 时 code/message 直接进错误响应。
struct ParamsCheck {
    bool ok = true;
    int code = kErrInvalidParams;
    std::string message;
};

// params 是不是对象(所有方法的底线)。不是对象直接 kErrInvalidParams。
ParamsCheck CheckParamsIsObject(const nlohmann::json& params, std::string_view method);

// initialize:无必填字段。
ParamsCheck CheckInitializeParams(const nlohmann::json& params);

// thread/start:无必填字段(cwd 可选)。
ParamsCheck CheckThreadStartParams(const nlohmann::json& params);

// thread/start 的幂等键版(应用Worker接入单 P3,1.3 additive):额外折
// 可选 clientOperationId(给了就必须是非空字符串;空串/类型不对报参数
// 错,不静默当无键)。不带 = 旧行为。
ParamsCheck CheckThreadStartParams(const nlohmann::json& params, std::string& out_client_operation_id);

// turn/start:threadId(字符串)、text(字符串)两个必填;images 数组
// 可选(元素须是对象,mediaType/data 是字符串——宽松校验,深校验归执行链)。
ParamsCheck CheckTurnStartParams(const nlohmann::json& params, std::string& out_thread_id,
                                 std::string& out_text, std::vector<nlohmann::json>& out_images);

// turn/start 的幂等键版(应用Worker接入单 P3,1.3 additive):额外折
// 可选 clientOperationId,校验口径同 thread/start 的键版。
ParamsCheck CheckTurnStartParams(const nlohmann::json& params, std::string& out_thread_id,
                                 std::string& out_text, std::vector<nlohmann::json>& out_images,
                                 std::string& out_client_operation_id);

// operation/read(应用Worker接入单 P3,只读核对口):threadId 必填;
// clientOperationId 与 operationId 至少给一枚(都给时按 operationId 定位、
// clientOperationId 用于一致性核对,不一致由执行链按账面事实报)。
ParamsCheck CheckOperationReadParams(const nlohmann::json& params, std::string& out_thread_id,
                                      std::string& out_client_operation_id, std::string& out_operation_id);

// thread/stop:threadId(字符串)必填。
ParamsCheck CheckThreadStopParams(const nlohmann::json& params, std::string& out_thread_id);

// thread/archive|unarchive|delete 共用:threadId(字符串)必填(delete 另
// 带 confirm 布尔,执行链查)。
ParamsCheck CheckThreadLifecycleParams(const nlohmann::json& params, std::string& out_thread_id);

// workflow/query:runId(字符串)必填;lastSeq 可选(0 = 全量)。
ParamsCheck CheckWorkflowQueryParams(const nlohmann::json& params, std::string& out_run_id,
                                     std::uint64_t& out_last_seq);

// trace/query(逐枚追踪单):threadId(字符串)必填;lastSeq 可选
// (0 = 全量);executionId/toolUseId/turnId 可选过滤;errorsOnly 可选
// 布尔(只回明确失败与 unknown)。
ParamsCheck CheckTraceQueryParams(const nlohmann::json& params, std::string& out_thread_id,
                                   std::uint64_t& out_last_seq);

// thread/resume|thread/read(轨迹 v3 P3 第二棒,只读旧史两法):threadId
// 必填;lastSeq 可选(0 = 全量,回 seq 大于它的条目——与 trace/query 同
// 口径);includeHidden 可选(缺省 false:hidden 消息只回 hidden 标志,
// 正文省略,§4.28"隐藏不等于删除,正文默认不发全")。startExecution 仅
// thread/resume 认(V3-GAP-04:缺省 false = 只读预览,行为一字不动;true
// 经 SessionService 走 resume-as-new/续接源场的真恢复执行路);thread/
// read 带它即拒——读面不许被误当恢复口。
ParamsCheck CheckThreadHistoryParams(const nlohmann::json& params, std::string_view method,
                                     std::string& out_thread_id, std::uint64_t& out_last_seq,
                                     bool& out_include_hidden, bool& out_start_execution);

// turn/interrupt:threadId(字符串)必填;turnId 可选(空 = 打断该 thread
// 当前在跑的回合)。
ParamsCheck CheckTurnInterruptParams(const nlohmann::json& params, std::string& out_thread_id,
                                     std::string& out_turn_id);

// goal/create|edit:threadId 与 text(objective 正文)必填;edit 另带
// 可选 expectedRevision(数字,0 = 不比)。goal/pause|resume|clear 共用:
// threadId 必填;clear 的 confirm 布尔由执行链查(没带回
// confirmation_required)。goal/get 只查 threadId。
ParamsCheck CheckGoalMutationParams(const nlohmann::json& params, std::string_view method,
                                    std::string& out_thread_id, std::string& out_text);

// loop/create:threadId 必填,text(prompt,空 = loop.md/内置源)可选,
// intervalMs 可选(非负,0 = 默认 10m)。loop/list 只查 threadId;
// loop/read|pause|resume|cancel|run 共用:threadId 与 taskId 必填(run
// 不收 "all" 由执行链查)。
ParamsCheck CheckLoopMutationParams(const nlohmann::json& params, std::string_view method,
                                    std::string& out_thread_id, std::string& out_task_id,
                                    std::string& out_text);

// plan/review:threadId 必填;planId(字符串)/planRevision(正整数)/
// sha256(字符串)/decision(四枚之一)必填。plan/set_mode:threadId 与
// mode("plan"/"default"/"persistent")必填。plan/reopen 只查 threadId。
ParamsCheck CheckPlanMutationParams(const nlohmann::json& params, std::string_view method,
                                    std::string& out_thread_id);

// thread/fork:sourceThreadId 必填;cutTurnId/title/useWorktree 可选。
ParamsCheck CheckThreadForkParams(const nlohmann::json& params, std::string& out_source_thread_id,
                                  std::string& out_cut_turn_spec, std::string& out_title,
                                  bool& out_use_worktree);

// turn/btw:threadId 与 prompt 必填;timeoutSecs 可选正整数(缺省 90)。
ParamsCheck CheckTurnBtwParams(const nlohmann::json& params, std::string& out_thread_id,
                               std::string& out_prompt, int& out_timeout_secs);

// turn/btw/cancel:threadId 必填;btwId 可选(空 = 取消当前在飞的旁路问答)。
ParamsCheck CheckTurnBtwCancelParams(const nlohmann::json& params, std::string& out_thread_id,
                                     std::string& out_btw_id);

// ---------------------------------------------------------------------------
// browser 参数表(阶段 3)。方法分两档:异步动作面(受理即回 actionId)
// 与同步查询面。owner("agent"|"user",缺省 user)与 threadId(owner=agent
// 必填)的仲裁校验在 browser_service 的受理皮里,这里只管字段形状。
// ---------------------------------------------------------------------------

// browser/start:全可选(engine/headed/profile/profileName/viewport/
// journalCap/timeoutMs)。给了的须对型:engine 只认 chromium|webkit;
// profile 只认 persistent|ephemeral;viewport 是 {width,height} 正整数;
// journalCap/timeoutMs 正整数。
ParamsCheck CheckBrowserStartParams(const nlohmann::json& params);

// browser/stop:无必填。
ParamsCheck CheckBrowserStopParams(const nlohmann::json& params);

// browser/page/open:url 必填(字符串)。
ParamsCheck CheckBrowserPageOpenParams(const nlohmann::json& params, std::string& out_url);

// browser/page/navigate:pageId 与 url 必填。
ParamsCheck CheckBrowserPageNavigateParams(const nlohmann::json& params, std::string& out_page_id,
                                           std::string& out_url);

// browser/page/select|close|back|forward|reload 共用:pageId 必填。
ParamsCheck CheckBrowserPageTargetParams(const nlohmann::json& params, std::string_view method,
                                         std::string& out_page_id);

// browser/console|network/query 共用:pageId 必填;sinceSeq 可选(非负
// 整数,断线补账的 cursor);level/limit/urlContains/status/failedOnly
// 可选(执行链再细查)。
ParamsCheck CheckBrowserJournalQueryParams(const nlohmann::json& params, std::string_view method,
                                           std::string& out_page_id, std::uint64_t& out_since_seq);

// browser/action:kind 必填(click|type|select|wait);click/select 须 ref;
// type 须 ref+text;wait 须 forText/urlContains/ms 至少一样。
ParamsCheck CheckBrowserActionParams(const nlohmann::json& params, std::string& out_kind);

// browser/action/cancel:actionId 必填。
ParamsCheck CheckBrowserActionCancelParams(const nlohmann::json& params, std::string& out_action_id);

// browser/screencast/start(阶段 C):全可选。pageId(字符串,缺省活动
// 页);fps(正整数,sidecar 再夹 [1,30]);format(jpeg|png);quality(正
// 整数,sidecar 再夹 [1,100]);maxWidth/maxHeight(正整数)。
ParamsCheck CheckBrowserScreencastStartParams(const nlohmann::json& params);

// browser/screencast/stop:pageId 可选(缺省活动页)。
ParamsCheck CheckBrowserScreencastStopParams(const nlohmann::json& params);

// ---------------------------------------------------------------------------
// 出站事件参数的拼装助手(一处拼、处处用,字段名冻结前不许散着抄)
// ---------------------------------------------------------------------------

// thread/started 的 params。session_id 是远端 SessionStore 立出来的会话 id
// (文件名安全 slug,前端拿它当 threadId 用)。cwd 回实际工作目录。
nlohmann::json MakeThreadStartedParams(const std::string& thread_id, const std::string& cwd);

// thread/stopped 的 params。
nlohmann::json MakeThreadStoppedParams(const std::string& thread_id);

// turn/started 的 params。
nlohmann::json MakeTurnStartedParams(const std::string& thread_id, const std::string& turn_id);

// turn/completed 的 params。status 见 protocol.hpp 的 kTurnStatus*。
// error_message 只在 status=error 时给(别的终态给空串,不落字段)。
//
// ResultEnvelope 侧字段(工业化多协议接入单 P1,§12.3 拟议形状的最小
// 落地):executionStatus 与 status 同源,只报执行收口,不替调用方判断
// 业务成败;final_message_refs 由运行时选定(最终 assistant 文本条目
// 引用;空数组 = 本回合无文本输出,如实报);usage_reported=false 时
// usage 字段省略——provider 没报 usage 就不拿全零冒充实测。result_
// envelope_persisted=false 表示终态账行落不稳(禁止宣称"结果已可靠
// 保存");true 不另发字段。
nlohmann::json MakeTurnCompletedParams(const std::string& thread_id, const std::string& turn_id,
                                       std::string_view status, const std::string& error_message,
                                       const nlohmann::json& usage, int steps_used,
                                       const std::vector<std::string>& final_message_refs = {},
                                       bool usage_reported = true,
                                       bool result_envelope_persisted = true);

// item/started 的 params。item_type 见 protocol.hpp 的 kItemType*;
// item_id 由回合驱动器派发(回合内单调);payload 装条目自己的字段
// (工具名、路径、diff 之类)。
nlohmann::json MakeItemStartedParams(const std::string& thread_id, const std::string& turn_id,
                                     const std::string& item_id, std::string_view item_type,
                                     nlohmann::json payload);

// item/delta 的 params。delta_text 是这次追加的正文/思考/输出增量。
nlohmann::json MakeItemDeltaParams(const std::string& thread_id, const std::string& turn_id,
                                   const std::string& item_id, std::string_view delta_text);

// item/completed 的 params。payload 装条目的收尾字段(工具结果摘要、
// is_error、diff、usage 之类)。
nlohmann::json MakeItemCompletedParams(const std::string& thread_id, const std::string& turn_id,
                                       const std::string& item_id, nlohmann::json payload);

// queue/overflow 的 params。dropped 是这次丢掉的条目数;coalesced 是
// 靠合并省下的条目数(阶段 3 起真算)。
nlohmann::json MakeQueueOverflowParams(const std::string& thread_id, const std::string& turn_id,
                                       std::uint64_t dropped, std::uint64_t coalesced);

// turn/usage 的 params。usage 是五项 camelCase(与 turn/completed 同形)。
nlohmann::json MakeTurnUsageParams(const std::string& thread_id, const std::string& turn_id,
                                   const nlohmann::json& usage, const std::string& model);

// turn/context 的 params(上下文压力通报,字段见 ContextPressure)。
nlohmann::json MakeTurnContextParams(const std::string& thread_id, const std::string& turn_id,
                                     const nlohmann::json& context);

// thread/archive|unarchive|delete 的结果。
nlohmann::json MakeThreadLifecycleResult(const std::string& thread_id, const std::string& state);

// ---------------------------------------------------------------------------
// initialize 结果(能力表)
// ---------------------------------------------------------------------------

// 骨架期能力表:报出协议版本、LubanCode 版本、平台、以及已接线/留位的
// 方法面。前端拿它决定能调什么——不许口头宣称兼容,能做的就是接了线的。
nlohmann::json MakeInitializeResult(std::string_view lubancode_version, std::string_view platform);

// thread/list 的结果:一场一条 {threadId,startedAt,cwd,title,firstUserText,
// messageCount}。
nlohmann::json MakeThreadListResult(const std::vector<nlohmann::json>& entries);

// thread/stop 的结果。
nlohmann::json MakeThreadStoppedResult();

}  // namespace lubancode::app_server
