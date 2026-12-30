// server.hpp 的实现:装配方法表、thread 账、turn/start 的整回合驱动、
// 审批/ask_user 反向请求与 turn/interrupt 的接线(阶段 2)。
//
// 线程模型(阶段 2 起):
//   - 读线程(Run 所在线程):逐行读入站,请求法子大部分在读线程跑;
//   - 回合工作线程:turn/start 受理后把整回合挪进工作线程跑(handler
//     立即回 turnId,不堵读线程——审批悬停期间事件泵照常活,前端可以
//     随时发 interrupt/答复审批);
//   - 写线程:从 outbox 逐条 PopWait、写 stdout。
// 同一 thread 同拍两轮仍协议明拒(turn_running 的 CAS)。
#include "app_server/server.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "agent/agent.hpp"  // Agent/AgentProfile/AgentWiring(批四自立门户)
#include "agent/btw_snapshot.hpp"
#include "agent/context.hpp"  // ContextPressure:压力通报的形状
#include "agent/persistent_stop_gate.hpp"
#include "agent/prompt_assembler.hpp"
#include "agent/token_calibrator.hpp"  // DefaultTokenCalibrator:token 估算校准的进程级实例
#include "agent/turn_harness.hpp"
#include "config/config.hpp"  // HomeLubancodeDir:P0-1 身份裁决的全局件止步
#include "runtime/id_authority.hpp"
#include "runtime/async_tool_runtime.hpp"  // 异步工具 P2:AppServer/Detached 面接线(dormant)
#include "runtime/session_command_service.hpp"
#include "runtime/trajectory_history_view.hpp"  // 轨迹 v3 P3:thread/resume|read 的旧史投影(显示层不碰 reader.hpp)
#include "runtime/tool_trace_hub.hpp"
#include "runtime/scoped_turn_bindings.hpp"
#include "runtime/trajectory_session.hpp"  // P0-2:app-server 同一口接 Trajectory
#include "runtime/worktree.hpp"
#include "trajectory/session_index.hpp"    // P0-2:trace/query 冷回放的索引定位
#include "runtime/turn_event_adapter.hpp"
#include "runtime/turn_item.hpp"
#include <set>
#include "tools/agent_tool.hpp"
#include "tools/ask_user.hpp"
#include "tools/path_utils.hpp"
#include "tools/registry.hpp"
#include "tools/todo_tool.hpp"
#include "trajectory/session_manager.hpp"
#include "workspace/identity.hpp"  // P0-1:thread 面 workspace 身份裁决
#include "workspace/index.hpp"
#include "workspace/manifest.hpp"
#include "workspace/storage_contracts.hpp"
#include "workflow/frontend.hpp"
#include "workflow/journal.hpp"
#include "platform/sha256.hpp"  // P3:幂等键预查的规范载荷 hash
#include "platform/text_encoding.hpp"  // SanitizeExternalText:入站用户文本的编码关口
#include "trajectory/journal.hpp"      // P3:会话创建台账的 PowerLoss 落账

namespace lubancode::app_server {

namespace {

void Diagnose(const std::string& text) {
    std::fprintf(stderr, "[app-server] %s\n", text.c_str());
}

bool WaitForTurnCompletion(ThreadRecord& record, int deadline_ms) {
    std::unique_lock lock(record.turn_completion_mutex);
    const auto completed = [&record] { return record.turn_finished.load(); };
    if (deadline_ms <= 0) {
        record.turn_completion_cv.wait(lock, completed);
        return true;
    }
    return record.turn_completion_cv.wait_for(lock, std::chrono::milliseconds(deadline_ms), completed);
}

void MarkTurnFinished(ThreadRecord& record) {
    {
        std::lock_guard lock(record.turn_completion_mutex);
        record.turn_finished.store(true);
        record.turn_running.store(false);
    }
    record.turn_completion_cv.notify_all();
}

// ---------------------------------------------------------------------------
// 会话创建台账(应用Worker接入单 P3,GAP-05:thread/start 的幂等键)。
// 放 workspace 目录下(<workspaces_root>/<workspace_key>/session-creates
// .jsonl),去重作用域 = 主体 + workspace(owner 单 §4.2"会话创建使用主体
// 与 workspace 范围去重";app-server 首版单主体,主体即本进程)。行形状
// (append-only,schemaVersion=1):
//   {"kind":"session.create.requested","clientOperationId":...,
//    "payloadHash":...,"cwd":...,"requestedAtMs":...}
//   {"kind":"session.create.completed","clientOperationId":...,
//    "payloadHash":...,"sessionId":...,"sessionDir":...,"completedAtMs":...}
// 受理次序与输入台账同规(§4.2"先保存操作意图,再执行副作用"):requested
// 先落稳(落不稳不建场);completed 建场成功后补。崩溃在两行之间 → 重发
// 命中 requested 而无 completed → session_create_unknown,不建第二场,
// 客户端 thread/list 核对后自行处置。这是服务层账,不进轨迹主账。
// ---------------------------------------------------------------------------
class SessionCreateLedger {
public:
    struct Entry {
        std::string payload_hash;
        std::string cwd;
        std::string session_id;   // 空 = 只有 requested 没有 completed
        std::string session_dir;  // completed 行的审计冗余(查询定位走索引)
        bool failed = false;      // 有 failed 行:上次建场明败,重试不卡 unknown
    };

    explicit SessionCreateLedger(std::filesystem::path path) : path_(std::move(path)) {}

    // 全量装载(每次 thread/start 读一遍;行数 = 场数,量小)。坏行跳过
    // 不猜;completed 后到覆盖同键 requested 条目。文件不存在 = 空表。
    std::map<std::string, Entry> Load() const {
        std::map<std::string, Entry> entries;
        std::ifstream in(path_, std::ios::binary);
        if (!in.is_open()) {
            return entries;
        }
        std::string text;
        while (std::getline(in, text)) {
            if (text.empty()) {
                continue;
            }
            const nlohmann::json line =
                nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
            if (!line.is_object() || !line.contains("kind") || !line["kind"].is_string()) {
                continue;
            }
            const std::string kind = line["kind"].get<std::string>();
            if (kind != "session.create.requested" && kind != "session.create.completed" &&
                kind != "session.create.failed") {
                continue;
            }
            const auto get_string = [&](const char* key) {
                return line.contains(key) && line[key].is_string() ? line[key].get<std::string>()
                                                                   : std::string();
            };
            const std::string key = get_string("clientOperationId");
            if (key.empty()) {
                continue;
            }
            Entry& entry = entries[key];  // requested 先到建条,completed 后到补全
            entry.payload_hash = get_string("payloadHash");
            entry.cwd = get_string("cwd");
            if (kind == "session.create.completed") {
                entry.session_id = get_string("sessionId");
                entry.session_dir = get_string("sessionDir");
            } else if (kind == "session.create.failed") {
                entry.failed = true;
            }
        }
        return entries;
    }

    // requested 行落稳(PowerLoss 档;false = 落不稳,调用方不得继续建场)。
    bool AppendRequested(const std::string& client_operation_id, const std::string& payload_hash,
                         const std::string& cwd) {
        return Append(nlohmann::json{{"schemaVersion", 1},
                                     {"kind", "session.create.requested"},
                                     {"clientOperationId", client_operation_id},
                                     {"payloadHash", payload_hash},
                                     {"cwd", cwd},
                                     {"requestedAtMs", NowMs()}});
    }

    // completed 行落稳(建场成功后、回执前;false = 调用方按窄窗如实报错)。
    bool AppendCompleted(const std::string& client_operation_id, const std::string& payload_hash,
                         const std::string& session_id, const std::string& session_dir) {
        return Append(nlohmann::json{{"schemaVersion", 1},
                                     {"kind", "session.create.completed"},
                                     {"clientOperationId", client_operation_id},
                                     {"payloadHash", payload_hash},
                                     {"sessionId", session_id},
                                     {"sessionDir", session_dir},
                                     {"completedAtMs", NowMs()}});
    }

    // failed 行(建场明败:账开不出/装配拒绝)。重发命中 failed 不卡
    // unknown——上次意图没成,允许再试(落不稳也照样按失败上报)。
    bool AppendFailed(const std::string& client_operation_id, const std::string& payload_hash,
                      const std::string& reason) {
        return Append(nlohmann::json{{"schemaVersion", 1},
                                     {"kind", "session.create.failed"},
                                     {"clientOperationId", client_operation_id},
                                     {"payloadHash", payload_hash},
                                     {"reason", reason},
                                     {"failedAtMs", NowMs()}});
    }

private:
    static std::int64_t NowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }

    // 与 SessionService::OperationsFile 同手法:惰性开账、PowerLoss 档、
    // broken 后恒 false(写盘失败停止受理,不回成功语义)。差别一处:
    // 台账在 workspace 目录(不在场目录),本 workspace 首场受理时目录
    // 还没立——开账前先把父目录建出来(建不动则 Open 自然失败,broken
    // 照置位,不吞错)。
    bool Append(const nlohmann::json& line) {
        if (broken_) {
            return false;
        }
        if (!writer_.has_value()) {
            std::error_code ec;
            if (!path_.parent_path().empty()) {
                std::filesystem::create_directories(path_.parent_path(), ec);
            }
            auto opened =
                trajectory::JournalWriter::Open(path_, trajectory::JournalWriter::OpenMode::Append);
            if (!opened.has_value()) {
                broken_ = true;
                return false;
            }
            writer_.emplace(std::move(*opened));
        }
        if (!writer_->AppendLine(line.dump(), trajectory::Durability::PowerLoss)) {
            broken_ = true;
            writer_.reset();
            return false;
        }
        return true;
    }

    std::filesystem::path path_;
    std::optional<trajectory::JournalWriter> writer_;
    bool broken_ = false;
};

// 会话创建台账的路径(workspaces 根下的文件,按 workspace key 分文件;
// 裁决失败回空路径 = 台账不可用,创建去重如实跳过)。裁决与
// DefaultWorkspaceKey 同一颗 resolver、同一个 home 止步(StateRootDir)。
// 落点规矩:workspaces 树下的目录都是"门牌房"(各带 workspace.json
// manifest,ScanRooms 按自描述收账)——台账不造房,落根下文件
// (ScanRooms 对根下文件直接跳过,零干扰);一个 key 一份文件,保住
// "主体 + workspace 范围去重"的作用域。
std::filesystem::path SessionCreateLedgerPath(const std::string& workspaces_dir,
                                              const std::string& cwd_utf8) {
    if (workspaces_dir.empty()) {
        return std::filesystem::path();
    }
    const std::filesystem::path identity_cwd = tools::Utf8ToPath(cwd_utf8);
    const auto identity_home = config::StateRootDir();
    auto identity = workspace::ResolveWorkspaceIdentity(
        identity_cwd,
        identity_home.has_value() ? tools::Utf8ToPath(*identity_home) : std::filesystem::path());
    if (!identity.has_value()) {
        return std::filesystem::path();
    }
    const std::string file_name = "session-creates-" + identity->workspace_key + ".jsonl";
    return tools::Utf8ToPath(workspaces_dir) / tools::Utf8ToPath(file_name);
}

// usage 报告 -> 事件字段(五项原样,缺失字段前端自己看)。
nlohmann::json UsageToJson(const api::Usage& usage) {
    return nlohmann::json{{"inputTokens", usage.input_tokens},
                          {"outputTokens", usage.output_tokens},
                          {"cacheReadTokens", usage.cache_read_tokens},
                          {"cacheCreationTokens", usage.cache_creation_tokens},
                          {"outputReasoningTokens", usage.output_reasoning_tokens}};
}

// runtime::DiffTable -> 协议 JSON(阶段 3:diff 行表直转,零翻译——
// 行就是行,渲染归前端)。字段名 camelCase,kind 是 "context"/"del"/
// "add"(与 runtime::DiffRowKind 一一对应)。
nlohmann::json DiffTableToJson(const runtime::DiffTable& table) {
    nlohmann::json rows = nlohmann::json::array();
    for (const runtime::DiffRow& row : table.rows) {
        rows.push_back(nlohmann::json{
            {"kind", row.kind == runtime::DiffRowKind::Context
                         ? "context"
                         : (row.kind == runtime::DiffRowKind::Del ? "del" : "add")},
            {"text", row.text},
            {"oldNo", row.old_no},
            {"newNo", row.new_no},
        });
    }
    nlohmann::json diff;
    diff["path"] = table.path;
    diff["located"] = table.located;
    diff["replacedCount"] = table.replaced_count;
    diff["oldExists"] = table.old_exists;
    diff["addedLines"] = table.added_lines();
    diff["removedLines"] = table.removed_lines();
    diff["rows"] = std::move(rows);
    return diff;
}

// workflow 的 journal 事件 -> 协议事件形状(阶段 4:wf 线的事件出口)。
// wf 事件没有 turn/item 语义,不硬塞三层账;method 用专属的
// workflow/event。两枚序号各归各:
//   - eventSeq:journal 的 run 内单调号(快照的 lastSeq 对的就是它,
//     前端增量补账用它筛);
//   - seq:连接层统一盖的协议事件序号(所有事件都有,见 connection.cpp)。
nlohmann::json WorkflowEventToProtocol(const workflow::JournalEvent& event, const std::string& run_id) {
    nlohmann::json params;
    params["runId"] = run_id;
    params["eventSeq"] = event.seq;
    params["type"] = event.type;
    params["workflowId"] = event.workflow_id;
    if (!event.node_id.empty()) {
        params["nodeId"] = event.node_id;
    }
    if (event.attempt != 0) {
        params["attempt"] = event.attempt;
    }
    if (!event.data.is_null() && !event.data.empty()) {
        params["data"] = event.data;
    }
    return nlohmann::json{{"method", "workflow/event"}, {"params", std::move(params)}};
}

// 一回合聚合的 usage(各请求求和)。
api::Usage SumUsage(const std::vector<api::UsageReport>& reports) {
    api::Usage total;
    for (const api::UsageReport& report : reports) {
        total.input_tokens += report.usage.input_tokens;
        total.output_tokens += report.usage.output_tokens;
        total.cache_read_tokens += report.usage.cache_read_tokens;
        total.cache_creation_tokens += report.usage.cache_creation_tokens;
        total.output_reasoning_tokens += report.usage.output_reasoning_tokens;
    }
    return total;
}

// ---------------------------------------------------------------------------
// 轨迹 v3 P3 第二棒:thread/resume|thread/read 的只读旧史载荷。
// RestoredHistoryView(显示 DTO)→ 协议 JSON(camelCase);零模型调用、
// 零工具重跑(§5.1"只读 replay"行)。hidden 消息默认只回标志不回正文
//(§4.28"隐藏不等于删除,正文默认不发全"),includeHidden 显式要才带。
// ---------------------------------------------------------------------------

// api::Message 的内容块 → 协议 JSON。四角色投影后 role 只有 user/assistant
//(tool 结果由 user 消息携带 toolResult 块);块形状与 api::ImageBlock 的
// 现行 camelCase 口径对齐(images 不进旧史载荷,v3 blob 引用后续棒)。
nlohmann::json RestoredContentToJson(const api::Message& message) {
    nlohmann::json blocks = nlohmann::json::array();
    for (const auto& block : message.content) {
        if (const auto* text = std::get_if<api::TextBlock>(&block)) {
            blocks.push_back(nlohmann::json{{"type", "text"}, {"text", text->text}});
        } else if (const auto* thinking = std::get_if<api::ThinkingBlock>(&block)) {
            if (!thinking->text.empty()) {
                blocks.push_back(nlohmann::json{{"type", "thinking"}, {"text", thinking->text}});
            }
        } else if (const auto* use = std::get_if<api::ToolUseBlock>(&block)) {
            blocks.push_back(nlohmann::json{{"type", "tool_use"},
                                            {"id", use->id},
                                            {"name", use->name},
                                            {"input", use->input.is_object() ? use->input
                                                                             : nlohmann::json::object()}});
        } else if (const auto* result = std::get_if<api::ToolResultBlock>(&block)) {
            nlohmann::json item{{"type", "tool_result"},
                                {"toolUseId", result->tool_use_id},
                                {"isError", result->is_error},
                                {"content", result->content}};
            blocks.push_back(std::move(item));
        }
        // 图片等富媒体:旧史按需加载归 blob/artifact 引用(§4.10),首版
        // 不进载荷,不塞 base64。
    }
    return blocks;
}

// 时间线一格 → 协议条目(kind=message|compact_marker)。include_hidden
// 控 hidden 正文的去留(标志恒带)。
nlohmann::json RestoredItemToJson(const runtime::RestoredHistoryItem& item, bool include_hidden) {
    if (item.kind == runtime::RestoredHistoryItem::Kind::Compact) {
        return nlohmann::json{{"kind", "compact_marker"},
                              {"seq", item.seq},
                              {"timestamp", item.timestamp},
                              {"compactId", item.compact.compact_id},
                              {"eventId", item.compact.event_id},
                              {"contextTokensBefore", item.compact.context_tokens_before},
                              {"contextTokensAfter", item.compact.context_tokens_after},
                              {"removedMessageRefs", item.compact.removed_message_refs},
                              {"retainedMessageRefs", item.compact.retained_message_refs}};
    }
    nlohmann::json entry{{"kind", "message"},
                         {"seq", item.seq},
                         {"timestamp", item.timestamp},
                         {"messageId", item.message.message_id},
                         {"role", item.message.message.role == api::Role::Assistant
                                      ? "assistant"
                                      : "user"},
                         {"inCurrentContext", item.message.in_current_context},
                         {"replacedByDerivation", item.message.replaced_by_derivation},
                         {"removedByCompacts", item.message.removed_by_compacts},
                         {"hidden", item.message.hidden}};
    // hidden 正文默认省略:标志照发,前端知道"有这行、默认不显示"。
    if (!item.message.hidden || include_hidden) {
        entry["content"] = RestoredContentToJson(item.message.message);
    }
    return entry;
}

// ServerEvent -> app-server 协议事件的桥(骨架拆解批二:回合驱动的显示
// 回调整装切到 TurnEventAdapter,这只 sink 负责把 ServerEvent 翻成冻结的
// item/started、item/delta、item/completed、turn/usage 形状)。事件本体
// 不改写——id 从事件里原样取,次序照投递序,载荷按下表的口径对译:
//   ItemStarted   -> item/started(item.type 按 ItemKind,工具名 run_command
//                    折 command;diff 行表照旧在 started 时算)
//   ItemDelta     -> item/delta
//   ItemCompleted -> item/completed(正文/思考不带载荷;Cancelled 的工具
//                    带 isError=false+cancelled=true;其余带 result+isError)
//   UsageUpdated  -> turn/usage(五项 camelCase + model;顺带累进整轮
//                    usage 汇总,turn/completed 的账与事件同源)
// TurnStarted/TurnCompleted 不在桥上发——回合驱动自己按终态分型发,带
// status/usage 汇总/steps,口径比事件层全。
class ProtocolBridgeSink final : public runtime::EventSink {
public:
    using Emitter = std::function<void(std::string_view, const nlohmann::json&)>;

    ProtocolBridgeSink(Emitter emit, std::vector<api::UsageReport>& usage_out)
        : emit_(std::move(emit)), usage_out_(&usage_out) {}

    void Emit(const runtime::ServerEvent& event) override {
        const bool subordinate = event.payload.value("subordinate", false);
        switch (event.kind) {
            case runtime::ServerEventKind::ModelStepStarted: {
                if (subordinate && !active_subagent_item_id_.empty()) {
                    ++subagent_steps_;
                }
                break;
            }
            case runtime::ServerEventKind::ItemStarted: {
                const std::string tool_name = event.payload.value("tool_name", std::string());
                std::string_view item_type = kItemTypeTool;
                switch (event.item_kind) {
                    case runtime::ItemKind::Text:
                        item_type = kItemTypeText;
                        break;
                    case runtime::ItemKind::Thinking:
                        item_type = kItemTypeThinking;
                        break;
                    default:
                        item_type = tool_name == "run_command" ? kItemTypeCommand : kItemTypeTool;
                        break;
                }
                if (!subordinate &&
                    (tool_name == "agent" || event.item_kind == runtime::ItemKind::Subagent)) {
                    active_subagent_item_id_ = event.item_id;
                    subagent_steps_ = 0;
                    subagent_tools_ = 0;
                }
                nlohmann::json payload = nlohmann::json::object();
                if (subordinate) {
                    subordinate_item_ids_.insert(event.item_id);
                    payload["subordinate"] = true;
                    if (!active_subagent_item_id_.empty()) {
                        payload["parentItemId"] = active_subagent_item_id_;
                    }
                    if (!tool_name.empty()) {
                        ++subagent_tools_;
                        payload["subagentSteps"] = std::max(1, subagent_steps_);
                        payload["subagentTools"] = subagent_tools_;
                    }
                }
                if (!tool_name.empty()) {
                    payload["tool"] = tool_name;
                    const std::string tool_use_id = event.payload.value("tool_use_id", std::string());
                    if (!tool_use_id.empty()) {
                        payload["toolUseId"] = tool_use_id;
                    }
                    const nlohmann::json input =
                        event.payload.contains("input") ? event.payload["input"] : nlohmann::json::object();
                    if (input.is_object() && !input.empty()) {
                        payload["input"] = input;
                    }
                    if (const std::optional<runtime::DiffTable> table =
                            runtime::BuildDiffTable(tool_name, input)) {
                        payload["diff"] = DiffTableToJson(*table);
                    }
                }
                emit_(kEventItemStarted,
                      MakeItemStartedParams(event.envelope.thread_id, event.turn_id, event.item_id, item_type,
                                            std::move(payload)));
                break;
            }
            case runtime::ServerEventKind::ItemDelta: {
                nlohmann::json params =
                    MakeItemDeltaParams(event.envelope.thread_id, event.turn_id, event.item_id, event.text);
                if (subordinate || subordinate_item_ids_.count(event.item_id) > 0) {
                    params["subordinate"] = true;
                    if (!active_subagent_item_id_.empty()) {
                        params["parentItemId"] = active_subagent_item_id_;
                    }
                }
                emit_(kEventItemDelta, params);
                break;
            }
            case runtime::ServerEventKind::ItemCompleted: {
                const bool was_subordinate =
                    subordinate || (subordinate_item_ids_.erase(event.item_id) > 0);
                nlohmann::json payload = nlohmann::json::object();
                if (was_subordinate) {
                    payload["subordinate"] = true;
                    if (!active_subagent_item_id_.empty()) {
                        payload["parentItemId"] = active_subagent_item_id_;
                    }
                }
                if (event.item_kind == runtime::ItemKind::Text ||
                    event.item_kind == runtime::ItemKind::Thinking) {
                    // 正文/思考条目的收尾不带载荷(旧口径;subordinate 标除外)。
                } else if (event.outcome == runtime::Outcome::Cancelled) {
                    payload["isError"] = false;
                    payload["cancelled"] = true;
                } else {
                    payload["result"] = event.payload.value("result", std::string());
                    payload["isError"] = event.payload.value("is_error", false);
                    // 截图等富图片的 artifact 引用(可见调试单阶段 2):只递
                    // 元数据与 ArtifactRef,不带 base64——正文在会话 artifact
                    // 落盘处,前端凭 path/id 取。模型看的图与前端点开的图
                    // 指向同一 artifact,不许各说各话。
                    if (event.payload.contains("images") && event.payload["images"].is_array() &&
                        !event.payload["images"].empty()) {
                        payload["images"] = event.payload["images"];
                    }
                }
                if (!was_subordinate && !active_subagent_item_id_.empty() &&
                    event.item_id == active_subagent_item_id_) {
                    payload["subagentSteps"] = subagent_steps_;
                    payload["subagentTools"] = subagent_tools_;
                    active_subagent_item_id_.clear();
                }
                emit_(kEventItemCompleted,
                      MakeItemCompletedParams(event.envelope.thread_id, event.turn_id, event.item_id,
                                              std::move(payload)));
                break;
            }
            case runtime::ServerEventKind::UsageUpdated: {
                api::Usage usage;
                usage.input_tokens = event.payload.value("input_tokens", std::int64_t{0});
                usage.output_tokens = event.payload.value("output_tokens", std::int64_t{0});
                usage.cache_read_tokens = event.payload.value("cache_read_tokens", std::int64_t{0});
                usage.cache_creation_tokens = event.payload.value("cache_creation_tokens", std::int64_t{0});
                usage.output_reasoning_tokens = event.payload.value("reasoning_tokens", std::int64_t{0});
                const std::string model = event.payload.value("model", std::string());
                if (usage_out_ != nullptr) {
                    api::UsageReport report;
                    report.usage = usage;
                    report.model = model;
                    usage_out_->push_back(std::move(report));
                }
                emit_(kEventTurnUsage, MakeTurnUsageParams(event.envelope.thread_id, event.turn_id,
                                                           UsageToJson(usage), model));
                break;
            }
            default:
                break;  // thread/turn 层事件归回合驱动,不在桥上翻
        }
    }

private:
    Emitter emit_;
    std::vector<api::UsageReport>* usage_out_;
    std::string active_subagent_item_id_;
    int subagent_steps_ = 0;
    int subagent_tools_ = 0;
    std::set<std::string> subordinate_item_ids_;
};

}  // namespace

std::string PlatformId() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#elif defined(__linux__)
    return "linux";
#else
    return "unknown";
#endif
}

// 步数闸的配置解析(server.hpp 的合同):缺省(Default 来源)给协议宿主
// 自己的 32 防跑飞闸;用户在哪一级写了 max_steps_per_turn(env > 项目级 >
// 全局)就吃什么,含显式 0(不限)。
int ResolveMaxStepsPerTurn(const config::ConfigResult& config_result) {
    if (config_result.sources.max_steps_per_turn == config::Source::Default) {
        return kAppServerDefaultMaxStepsPerTurn;
    }
    return config_result.config.max_steps_per_turn;
}

Server::Server(ServerOptions options, BackendFactory backend_factory, RegistryFactory registry_factory)
    : options_(std::move(options)), backend_factory_(std::move(backend_factory)),
      registry_factory_(std::move(registry_factory)),
      workspaces_dir_(options_.workspaces_dir) {
    dispatcher_ = std::make_shared<Dispatcher>();
    dispatcher_->SetInitializeResultFactory([this]() {
        nlohmann::json result = MakeInitializeResult(options_.lubancode_version, PlatformId());
        // 助理模式扩展口(W0):宿主加 capabilities.mode/workLifetime 与自家
        // 方法名;空 = 基线原样,独立 app-server 语义零变化。
        if (options_.initialize_result_extender) {
            result = options_.initialize_result_extender(std::move(result));
        }
        return result;
    });
    // P9 收尾 + P0-2 换账:会话查询/搬删的执行体吃 workspace 新账
    //(索引投影 + 管理自由函数)。workspaces_dir 空(测试纯内存跑)= 没建,
    // list 给空表。scope=cwd 的默认 workspace 按服务 cwd 裁决。
    if (!workspaces_dir_.empty()) {
        runtime::SessionCommandService::Options service_options;
        service_options.workspaces_root = tools::Utf8ToPath(workspaces_dir_);
        service_options.workspace_key = DefaultWorkspaceKey();
        session_commands_ = std::make_unique<runtime::SessionCommandService>(service_options);
    }
    // 浏览器面(阶段 3):事件出水走连接层的统一出口(seq + 有界 + 溢出
    // 通报);审批口挂 thread 的悬起件(取消旗贯通到动作)。
    {
        BrowserServiceOptions browser_options;
        browser_options.sidecar_command = options_.browser_sidecar_command;
        browser_options.sidecar_args = options_.browser_sidecar_args;
        browser_options.artifact_dir = options_.browser_artifact_dir;
        if (options_.browser_screencast_queue_capacity > 0) {
            browser_options.screencast_queue_capacity = options_.browser_screencast_queue_capacity;
        }
        browser_ = std::make_unique<BrowserService>(
            std::move(browser_options),
            [this](std::string_view method, const nlohmann::json& params) {
                EmitEventSafe(method, params);
            });
        browser_->SetApprovalAsk(
            [this](const std::string& thread_id, const runtime::ApprovalRequest& request,
                   const std::atomic<bool>* cancel) -> std::optional<BrowserService::ApprovalTicket> {
                return HandleBrowserApproval(thread_id, request, cancel);
            });
    }
    RegisterMethods(*dispatcher_);
    // 助理模式扩展方法面(W0 接缝):stdio dispatcher 铸好后挂宿主方法。
    if (options_.extra_method_registrar) {
        options_.extra_method_registrar(*dispatcher_);
    }
}

// 服务进程默认 workspace 的 key:按 options_.cwd 四级裁决(P0-1 同一颗
// resolver);裁决不出给空(scope=cwd 的 list 就按空 key 拒,如实不冒充)。
std::string Server::DefaultWorkspaceKey() const {
    if (workspaces_dir_.empty()) {
        return std::string();
    }
    const std::filesystem::path identity_cwd = tools::Utf8ToPath(options_.cwd);
    // 身份裁决的 home = workspaces 树宿主根 = 状态根(应用Worker接入单
    // §4.2):应用根语义下 workspaces 在数据根,裁决跟着走;个人模式
    // 与从前同一处。
    const auto identity_home = lubancode::config::StateRootDir();
    auto identity = lubancode::workspace::ResolveWorkspaceIdentity(
        identity_cwd, identity_home.has_value() ? lubancode::tools::Utf8ToPath(*identity_home)
                                                : std::filesystem::path());
    if (!identity.has_value()) {
        return std::string();
    }
    return identity->workspace_key;
}

// browser 动作的审批:与工具审批同一套悬起件(permission/request 反向
// 请求 + 会话级放行账 + 打断/取消/超时的悬空收口)。turn_id 空——浏览器
// 动作不在回合里,悬起件按 thread 配对。
std::optional<BrowserService::ApprovalTicket> Server::HandleBrowserApproval(
    const std::string& thread_id, const runtime::ApprovalRequest& request, const std::atomic<bool>* cancel) {
    const std::shared_ptr<ThreadRecord> record = FindThread(thread_id);
    if (record == nullptr) {
        return std::nullopt;
    }
    if (record->interactions->IsSessionAllowed(request.tool_name)) {
        BrowserService::ApprovalTicket ticket;
        runtime::ApprovalResponse accepted;
        accepted.decision = runtime::InteractionDecision::Accept;
        ticket.future = std::make_shared<ReadyApprovalFuture>(std::move(accepted));
        return ticket;
    }
    auto future = std::static_pointer_cast<PendingFuture>(record->interactions->AskApproval(
        request, std::string(),
        [this](std::string_view method, const nlohmann::json& params) {
            // must_keep:审批丢了客户端不知道要答。EmitEvent 统一盖 seq
            // + 兜溢出通报。
            EmitEventSafe(method, params);
        }));
    if (options_.approval_timeout_ms > 0) {
        future->SetTimeout(std::chrono::milliseconds(options_.approval_timeout_ms));
    }
    // 动作自己的取消旗挂进打断路:browser/action/cancel、thread/stop、
    // turn/interrupt(CancelPending)都能把悬着的审批叫醒。
    if (cancel != nullptr) {
        future->WatchInterrupt(cancel);
    }
    BrowserService::ApprovalTicket ticket;
    ticket.future = future;
    // 悬空收口的擦账口:把这枚悬起件从 thread 的 pending 表里摘掉,
    // 迟到的答复按 stale 报(审批人没答的不许吞)。
    ticket.cancel = [record, tool_use_id = request.tool_use_id] {
        record->interactions->CancelPendingForToolUse(tool_use_id);
    };
    return ticket;
}

std::shared_ptr<ThreadRecord> Server::FindThread(const std::string& thread_id) {
    std::lock_guard<std::mutex> lock(threads_mutex_);
    const auto it = threads_.find(thread_id);
    return it == threads_.end() ? nullptr : it->second;
}

Server::~Server() {
    // 析构兜底:在跑的回合收口(与 Shutdown 同路),不能让 joinable 的
    // 工作线程把进程掀了(std::thread 析构时 joinable = terminate)。
    Shutdown();
}

void Server::RegisterMethods(Dispatcher& dispatcher) {
    // thread/start(P3 起:可选 clientOperationId 的幂等受理——同键同载荷
    // 重发回原身份,不建第二场;不带键 = 1.2 旧行为一字不动)。
    dispatcher.RegisterMethod(
        kMethodThreadStart, [this](const IncomingRequest& request, DispatchContext& context)
                           -> std::optional<nlohmann::json> {
            std::string error_code;
            // 参数表在 handler 内查(纯函数,错误码稳定);键版顺带折
            // clientOperationId 并校验形状(给了就非空字符串)。
            const ParamsCheck base = CheckThreadStartParams(request.params);
            if (!base.ok) {
                return MakeError(request.id, base.code, base.message);
            }
            const nlohmann::json result = HandleThreadStart(request.params, error_code);
            if (!error_code.empty()) {
                // 错误信封统一 P2 约定(应用Worker接入单 §7.2):稳定字符串码
                // 随 data.code 一并给(additive 字段,老前端不受影响)——
                // component_unavailable 一类码要能被程序认出,不只躺在
                // message 文本里。P3 的幂等受理码同轨。
                if (error_code == "operation_conflict") {
                    return MakeError(request.id, kErrInvalidParams,
                                     "thread/start: 同 clientOperationId 异载荷",
                                     nlohmann::json{{"code", "operation_conflict"}});
                }
                if (error_code == "session_create_unknown") {
                    // 创建意图已落账、结果未知(崩溃窄窗):不建第二场,
                    // 客户端稍后重试或 thread/list 核对(§9.2 unknown 口径)。
                    return MakeError(request.id, kErrInternalError,
                                     "thread/start: 创建意图已受理但结果未知,稍后重试或 thread/list 核对",
                                     nlohmann::json{{"code", "session_create_unknown"}});
                }
                return MakeError(request.id, kErrInternalError, "thread/start 失败: " + error_code,
                                 nlohmann::json{{"code", error_code}});
            }
            // duplicate 命中不再发 thread/started:那场早已 started,重发
            // 的应答是查询性的,不重放生命周期事件(前端也不该把它当
            // 新场开张)。
            if (!result.value("duplicate", false)) {
                // thread/started 事件在响应之前发:前端先见事件后见响应,顺眼
                // 也顺逻辑(threadId 是事件给出来的身份)。装配降级账(P1
                // "可选降级必须写结果")随事件一并可见。
                nlohmann::json started_params = MakeThreadStartedParams(
                    result.value("threadId", std::string()), result.value("cwd", std::string()));
                if (result.contains("degradedComponents")) {
                    started_params["degradedComponents"] = result["degradedComponents"];
                }
                context.emit_event(kEventThreadStarted, std::move(started_params), false);
            }
            return MakeResult(request.id, result);
        });

    // thread/list(P9:查询参数透传 SessionCommandService,server 不另写
    // 扫盘路。旧响应形状 {threads:[...]} 不变,新加 total)。
    dispatcher.RegisterMethod(
        kMethodThreadList, [this](const IncomingRequest& request, DispatchContext&)
                             -> std::optional<nlohmann::json> {
            const ParamsCheck base = CheckParamsIsObject(request.params, kMethodThreadList);
            if (!base.ok) {
                return MakeError(request.id, base.code, base.message);
            }
            // 协议缺省与旧口径对齐:全量 scope + active + updated;不截
            // (SessionCommandService 缺省 limit=20 是终端 picker 的口径,
            // 协议侧默认给全量,前端自己分页)。
            nlohmann::json query = request.params;
            if (!query.contains("scope")) {
                query["scope"] = "all";
            }
            if (!query.contains("limit")) {
                query["limit"] = 1000000; // 不截
            }
            return MakeResult(request.id, HandleThreadList(query));
        });

    // thread/archive|unarchive|delete(P9 收尾:SessionCommandService 执行,
    // 按命令分家——server 只折协议错误码)。
    const auto lifecycle_handler =
        [this](std::string_view method) -> MethodHandler {
        return [this, method](const IncomingRequest& request, DispatchContext& context)
            -> std::optional<nlohmann::json> {
            std::string thread_id;
            const ParamsCheck base = CheckThreadLifecycleParams(request.params, thread_id);
            if (!base.ok) {
                return MakeError(request.id, base.code, base.message);
            }
            std::string error_code;
            std::string error_message;
            std::string state;
            const nlohmann::json result =
                HandleThreadLifecycle(std::string(method), thread_id, request.params, error_code,
                                      error_message, state);
            if (!error_code.empty()) {
                // delete 没带 confirm 是"要确认"不是失败:kErrInvalidParams
                // 的口径太重,给参数错 + data 带 required=confirm,前端好
                // 画确认框。其余(not_found/io_error)按 invalid params 折
                // ——协议 v1 的错误码段还没有会话搬删专属码,拿 data 带
                // 稳定串补。
                return MakeError(request.id, kErrInvalidParams, error_message.empty()
                                                                   ? std::string(method) + " 失败: " + error_code
                                                                   : error_message,
                                 nlohmann::json{{"reason", error_code}});
            }
            if (method == kMethodThreadDelete) {
                context.emit_event("thread/deleted",
                                   nlohmann::json{{"threadId", thread_id}}, true);
            } else {
                context.emit_event("thread/updated",
                                   nlohmann::json{{"threadId", thread_id}, {"state", state}}, true);
            }
            return MakeResult(request.id, result);
        };
    };
    dispatcher.RegisterMethod(kMethodThreadArchive, lifecycle_handler(kMethodThreadArchive));
    dispatcher.RegisterMethod(kMethodThreadUnarchive, lifecycle_handler(kMethodThreadUnarchive));
    dispatcher.RegisterMethod(kMethodThreadDelete, lifecycle_handler(kMethodThreadDelete));

    // trace/query(逐枚追踪单第 5 期):断线补账与冷回放。事件从 session
    // 存档的 tool_trace_v1 行折叠——线程重启、app-server 重启后都有账可
    // 查(单子:"app-server 断线按 seq 补事件,必要时从 session trace
    // 冷回放")。lastSeq 是"客户端已见到的最大 seq",返回大于它的;缺省
    // 0 = 全量。脱敏是默认:正文只回 preview 摘要,不回 inline 原文
    // (单子"/trace 默认遮敏;--raw 须本机交互确认"——远端通道没有本机
    // 交互,一律走遮敏档)。
    dispatcher.RegisterMethod(
        kMethodTraceQuery, [this](const IncomingRequest& request, DispatchContext&)
                             -> std::optional<nlohmann::json> {
            std::string thread_id;
            std::uint64_t last_seq = 0;
            const ParamsCheck base = CheckTraceQueryParams(request.params, thread_id, last_seq);
            if (!base.ok) {
                return MakeError(request.id, base.code, base.message);
            }
            // P0-2:会话账在 workspace Journal——活 thread 从账本拿
            // main.jsonl;冷 thread 经索引跨 workspace 定位。折叠直接吃
            // tool.* 事件(唯一真账),不再读旧 tool_trace_v1 行。
            std::filesystem::path session_dir;
            {
                std::lock_guard<std::mutex> lock(threads_mutex_);
                const auto it = threads_.find(thread_id);
                if (it != threads_.end() && it->second->session_service != nullptr &&
                    it->second->session_service->trajectory() != nullptr) {
                    session_dir = it->second->session_service->trajectory()->session_dir();
                }
            }
            if (session_dir.empty() && !workspaces_dir_.empty()) {
                // 冷 thread:索引跨 workspace 定位(thread 的 cwd 各归各的
                // workspace,不能只按服务默认 key 找)。
                trajectory::SessionIndexQuery index_query;
                index_query.all_workspaces = true;
                const auto page = trajectory::QueryWorkspaceSessions(tools::Utf8ToPath(workspaces_dir_),
                                                                    index_query);
                for (const auto& summary : page.entries) {
                    if (summary.session_id == thread_id) {
                        session_dir = tools::Utf8ToPath(summary.session_dir);
                        break;
                    }
                }
            }
            if (session_dir.empty()) {
                return MakeError(request.id, kErrInvalidParams,
                                 "trace/query: 没有会话账(纯内存 thread 或未配置 workspaces 根)");
            }
            const auto folded = trajectory::FoldSessionToolExecutions(session_dir);

            // 可选过滤。
            const std::string filter_execution =
                request.params.value("executionId", std::string());
            const std::string filter_tool_use = request.params.value("toolUseId", std::string());
            const std::string filter_turn = request.params.value("turnId", std::string());
            const bool errors_only =
                request.params.value("errorsOnly", false);

            nlohmann::json executions = nlohmann::json::array();
            std::uint64_t max_seq = last_seq;
            for (const nlohmann::json& item : folded.executions) {
                // seq 过滤:lastSeq 之后的才回(断线补账的口径)。行的
                // seqScheduled 是该调用首枚事件(planned)的 seq,与旧
                // tool_trace_v1 的 seq_scheduled 同语义。
                if (item.value("seqScheduled", std::uint64_t{0}) <= last_seq) {
                    continue;
                }
                if (!filter_execution.empty() &&
                    item.value("executionId", std::string()) != filter_execution) {
                    continue;
                }
                if (!filter_tool_use.empty() && item.value("toolUseId", std::string()) != filter_tool_use) {
                    continue;
                }
                if (!filter_turn.empty() && item.value("turnId", std::string()) != filter_turn) {
                    continue;
                }
                if (errors_only && item.value("outcome", std::string()) == "succeeded") {
                    continue;
                }
                executions.push_back(item);
            }
            max_seq = std::max(max_seq, folded.max_seq);

            return MakeResult(request.id,
                              nlohmann::json{{"threadId", thread_id},
                                             {"lastSeq", max_seq},
                                             {"count", executions.size()},
                                             {"executions", std::move(executions)}});
        });

    // thread/resume|thread/read(轨迹 v3 P3 第二棒 + V3-GAP-04):只读旧史
    // 两法,骨架与 trace/query 同一条——活 thread 从账本拿 session_dir,冷
    // thread 经索引跨 workspace 定位;分页沿用 lastSeq 游标(回 seq 大于
    // 它的条目,缺省 0 = 全量)。缺省零模型调用、零工具重跑、零外部消息
    // 重发(§5.1"只读 replay"):这两法子只回 v3 显示投影,不推进任何执行。
    //   - thread/read:完整时间线(kind=message|compact_marker,含已压缩
    //     原文与降档原版,逐条带上下文状态标志);
    //   - thread/resume:恢复视图预览——只回当前上下文链上的消息
    //     (inCurrentContext)与压缩标记,外加"现在上下文多大"的摘要,
    //     前端画"resume 后模型看得到哪段"用。带 startExecution=true 时
    //     走真恢复执行(V3-GAP-04:经 SessionService 的 resume-at-launch,
    //     与 CLI --continue 同一条服务路,不另立恢复协议)——缺省仍是
    //     只读预览,老客户端行为一字不动。
    // v2 旧账没有四角色/上下文投影:如实回 sourceFormat="v2" + 空 items,
    // 不冒充(§4.10"源缺失时报告缺口,不假称齐全")。
    const auto thread_history_handler =
        [this](std::string_view method, bool resume_view) -> MethodHandler {
        return [this, method, resume_view](const IncomingRequest& request, DispatchContext& context)
                   -> std::optional<nlohmann::json> {
            std::lock_guard<std::recursive_mutex> dispatch_lock(rpc_dispatch_mutex_);
            std::string thread_id;
            std::uint64_t last_seq = 0;
            bool include_hidden = false;
            bool start_execution = false;
            const ParamsCheck base = CheckThreadHistoryParams(request.params, method, thread_id,
                                                               last_seq, include_hidden, start_execution);
            if (!base.ok) {
                return MakeError(request.id, base.code, base.message);
            }
            // V3-GAP-04:startExecution=true = 真恢复执行(参数检查已拒
            // thread/read 带参)。活场明拒——场还开着就续用 turn/start,
            // 恢复执行是冷场(进程重启/封口后)的接续路,不能悄悄让查询
            // 调用变成第二只 agent。
            std::string resumed_thread_id;
            bool forked_from_locked = false;
            if (start_execution) {
                bool fork_if_locked = true;
                if (request.params.contains("forkIfLocked") && !request.params["forkIfLocked"].is_null()) {
                    if (!request.params["forkIfLocked"].is_boolean()) {
                        return MakeError(request.id, kErrInvalidParams,
                                         std::string(method) + ": forkIfLocked 必须是布尔");
                    }
                    fork_if_locked = request.params["forkIfLocked"].get<bool>();
                }
                {
                    std::lock_guard<std::mutex> lock(threads_mutex_);
                    if (threads_.count(thread_id) > 0) {
                        return MakeError(request.id, kErrInvalidParams,
                                         std::string(method) +
                                             ": thread 还开着,续用 turn/start;恢复执行是冷场接续路",
                                         nlohmann::json{{"code", "active_thread"}});
                    }
                }
                if (workspaces_dir_.empty()) {
                    return MakeError(request.id, kErrInvalidParams,
                                     std::string(method) +
                                         ": 没有会话账(纯内存 thread 或未配置 workspaces 根)");
                }
                // 冷场定位(经索引,与 trace/query 同一条路):cwd 优先用源场
                // 账上的,若源场缺 launchCwd 或原目录已移动/失效,回落源场所属
                // workspace 账本登记的检出根并直接钉死源 workspace 身份——
                // 绝不因服务进程 cwd($HOME)乱迁导致源场找不到而误报拒绝。
                const std::filesystem::path workspaces_root = tools::Utf8ToPath(workspaces_dir_);
                std::optional<trajectory::WorkspaceSessionSummary> located_summary;
                {
                    trajectory::SessionIndexQuery index_query;
                    index_query.all_workspaces = true;
                    index_query.include_archived = true;
                    const auto page = trajectory::QueryWorkspaceSessions(workspaces_root, index_query);
                    for (const auto& summary : page.entries) {
                        if (summary.session_id == thread_id) {
                            located_summary = summary;
                            break;
                        }
                    }
                }
                if (!located_summary.has_value()) {
                    return MakeError(request.id, kErrInvalidParams,
                                     std::string(method) +
                                         ": 没有会话账(纯内存 thread 或未配置 workspaces 根)");
                }
                const auto room_dir = workspace::index::ResolveDirByWorkspaceKey(
                    workspaces_root, located_summary->workspace_key);
                if (located_summary->archived && room_dir.has_value()) {
                    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                            std::chrono::system_clock::now().time_since_epoch())
                                            .count();
                    (void)trajectory::UnarchiveSessionDir(*room_dir, thread_id, now_ms);
                }

                std::string effective_cwd = located_summary->cwd;
                std::optional<workspace::WorkspaceManifest> room_manifest;
                if (room_dir.has_value()) {
                    const auto manifest_read = workspace::ReadWorkspaceManifest(*room_dir);
                    if (manifest_read.status == workspace::ManifestRead::Status::Ok) {
                        room_manifest = manifest_read.manifest;
                    }
                }
                auto dir_exists = [](const std::string& path_utf8) {
                    if (path_utf8.empty()) return false;
                    std::error_code ec;
                    return std::filesystem::is_directory(tools::Utf8ToPath(path_utf8), ec) && !ec;
                };
                if (!dir_exists(effective_cwd) && room_manifest.has_value()) {
                    for (auto it = room_manifest->checkouts.rbegin();
                         it != room_manifest->checkouts.rend(); ++it) {
                        if (dir_exists(it->root)) {
                            effective_cwd = it->root;
                            break;
                        }
                    }
                    if (!dir_exists(effective_cwd) && dir_exists(room_manifest->identity_root)) {
                        effective_cwd = room_manifest->identity_root;
                    }
                }
                if (effective_cwd.empty()) {
                    effective_cwd = options_.cwd;
                }

                std::optional<workspace::WorkspaceIdentity> source_identity;
                if (!located_summary->workspace_key.empty()) {
                    const auto state_home = config::StateRootDir();
                    const std::filesystem::path home_path =
                        state_home.has_value() ? tools::Utf8ToPath(*state_home)
                                               : std::filesystem::path();
                    if (!effective_cwd.empty()) {
                        auto resolved = workspace::ResolveWorkspaceIdentity(
                            tools::Utf8ToPath(effective_cwd), home_path);
                        if (resolved.has_value() &&
                            resolved->workspace_key == located_summary->workspace_key) {
                            source_identity = std::move(*resolved);
                        }
                    }
                    if (!source_identity.has_value() && room_manifest.has_value() &&
                        !room_manifest->identity_root.empty()) {
                        workspace::WorkspaceIdentity pinned;
                        pinned.workspace_key = room_manifest->workspace_key;
                        pinned.display_name = room_manifest->display_name;
                        pinned.identity_kind = room_manifest->identity_kind;
                        pinned.identity_root = tools::Utf8ToPath(room_manifest->identity_root);
                        const std::string fallback_root =
                            !effective_cwd.empty()
                                ? effective_cwd
                                : (!room_manifest->checkouts.empty()
                                       ? room_manifest->checkouts.back().root
                                       : room_manifest->identity_root);
                        pinned.checkout_root = tools::Utf8ToPath(fallback_root);
                        pinned.project_root = pinned.checkout_root;
                        pinned.launch_cwd = pinned.checkout_root;
                        if (pinned.identity_kind ==
                            workspace::contracts::kIdentityKindGitCommon) {
                            pinned.git_common_dir = pinned.identity_root;
                        }
                        source_identity = std::move(pinned);
                    }
                }

                std::string error_code;
                std::string reject_reason;
                std::string reject_detail;
                const nlohmann::json resumed = HandleThreadResumeExecution(
                    thread_id, effective_cwd, source_identity, fork_if_locked, error_code,
                    reject_reason, reject_detail, forked_from_locked);
                if (!error_code.empty()) {
                    nlohmann::json err_data{{"code", error_code}};
                    std::string err_msg = std::string(method) + " 恢复失败: " + error_code;
                    if (!reject_reason.empty()) {
                        err_data["reasonCode"] = reject_reason;
                        if (reject_reason == "resume.source_locked") {
                            err_msg += " (会话正在其他终端/CLI 进程中占用)";
                        } else if (reject_reason == "resume.source_not_resumable") {
                            err_msg += " (单发会话不支持恢复续聊)";
                        } else if (!reject_detail.empty()) {
                            err_msg += " (" + reject_reason + ": " + reject_detail + ")";
                        } else {
                            err_msg += " (" + reject_reason + ")";
                        }
                    }
                    if (!reject_detail.empty()) {
                        err_data["detail"] = reject_detail;
                    }
                    return MakeError(request.id, kErrInvalidParams, err_msg, std::move(err_data));
                }
                // thread/started 先于响应出(与 thread/start 同口径):前端
                // 先见事件认识新场身份,再拿恢复视图对账。
                resumed_thread_id = resumed.value("threadId", std::string());
                context.emit_event(
                    kEventThreadStarted,
                    MakeThreadStartedParams(resumed_thread_id, resumed.value("cwd", std::string())),
                    false);
            }
            // 源定位:活 thread 从账本,冷 thread 经索引(与 trace/query
            // 同一条路,thread 的 cwd 各归各的 workspace)。恢复过的场此
            // 刻已是活 thread——从账本拿恢复后场的目录(同 id 续接 = 源
            // 场目录,迁移新场 = 新目录)。
            std::filesystem::path session_dir;
            {
                std::lock_guard<std::mutex> lock(threads_mutex_);
                const auto it = threads_.find(resumed_thread_id.empty() ? thread_id : resumed_thread_id);
                if (it != threads_.end() && it->second->session_service != nullptr &&
                    it->second->session_service->trajectory() != nullptr) {
                    session_dir = it->second->session_service->trajectory()->session_dir();
                }
            }
            if (session_dir.empty() && !workspaces_dir_.empty()) {
                trajectory::SessionIndexQuery index_query;
                index_query.all_workspaces = true;
                index_query.include_archived = true;
                const auto page = trajectory::QueryWorkspaceSessions(tools::Utf8ToPath(workspaces_dir_),
                                                                    index_query);
                for (const auto& summary : page.entries) {
                    if (summary.session_id == thread_id) {
                        session_dir = tools::Utf8ToPath(summary.session_dir);
                        break;
                    }
                }
            }
            if (session_dir.empty()) {
                return MakeError(request.id, kErrInvalidParams,
                                 std::string(method) + ": 没有会话账(纯内存 thread 或未配置 workspaces 根)");
            }
            // v3 旧史投影(经 runtime DTO 层,不碰 reader.hpp);v2 场如实
            // 报格式,空表不冒充。
            const auto v3_stream = runtime::FindV3HistoryStream(session_dir);
            if (!v3_stream.has_value()) {
                nlohmann::json result{{"threadId", thread_id},
                                      {"sourceFormat", "v2"},
                                      {"lastSeq", last_seq},
                                      {"count", 0},
                                      {"items", nlohmann::json::array()}};
                if (!resumed_thread_id.empty()) {
                    // v2 源恢复成的新场此刻仍无 v3 投影可读(开关关着时
                    // 迁移新场也是 v2):恢复事实照报,视图缺口如实,不冒充。
                    result["resumed"] = true;
                    result["resumedThreadId"] = resumed_thread_id;
                    if (forked_from_locked) {
                        result["forkedFromLocked"] = true;
                    }
                }
                return MakeResult(request.id, std::move(result));
            }
            const runtime::RestoredHistoryView view = runtime::ProjectRestoredHistory(*v3_stream);
            // V3-GAP-04 游标粒度对齐账行:合流时间线里祖先段与本场段的
            // seq 各自从 1 起(§4.10"seq 各段各自有效,不跨文件混排")。
            // 全局 max(seq) 会拿祖先段的高 seq 当水位,本场段后续低于它
            // 的新行会被增量过滤误滤——漏账。水位改取本场段:祖先段是
            // 静态前缀(resume 源文件不追加),合流序在最后;段界 = seq
            // 回落(段内严格递增)。祖先段 seq 高于水位的条目可能在增量
            // 页里重发——at-least-once,客户端按 messageId 去重,不漏账
            // 优先。
            std::size_t own_begin = 0;
            for (std::size_t i = 1; i < view.items.size(); ++i) {
                if (view.items[i].seq < view.items[i - 1].seq) {
                    own_begin = i;  // 最后一次回落点之后 = 本场段
                }
            }
            nlohmann::json items = nlohmann::json::array();
            std::uint64_t max_seq = last_seq;
            std::uint64_t in_context_messages = 0;
            std::uint64_t compact_count = 0;
            std::optional<std::uint64_t> latest_tokens_after;
            std::uint64_t estimated_in_context_tokens = 0;
            const auto estimate_msg_tokens = [](const api::Message& msg) -> std::uint64_t {
                std::uint64_t total = 8;
                for (const auto& block : msg.content) {
                    if (const auto* text = std::get_if<api::TextBlock>(&block)) {
                        total += agent::EstimateUtf8Tokens(text->text);
                    } else if (const auto* thinking = std::get_if<api::ThinkingBlock>(&block)) {
                        total += agent::EstimateUtf8Tokens(thinking->text);
                    } else if (const auto* use = std::get_if<api::ToolUseBlock>(&block)) {
                        total += agent::EstimateUtf8Tokens(use->name) +
                                 agent::EstimateUtf8Tokens(use->input.dump());
                    } else if (const auto* res = std::get_if<api::ToolResultBlock>(&block)) {
                        total += agent::EstimateUtf8Tokens(res->content);
                    }
                }
                return total;
            };
            for (std::size_t i = 0; i < view.items.size(); ++i) {
                const runtime::RestoredHistoryItem& item = view.items[i];
                if (i >= own_begin) {
                    max_seq = std::max(max_seq, item.seq);  // 水位只记本场段
                }
                if (item.kind == runtime::RestoredHistoryItem::Kind::Compact) {
                    ++compact_count;
                    latest_tokens_after = item.compact.context_tokens_after;
                } else if (item.message.in_current_context) {
                    ++in_context_messages;
                    estimated_in_context_tokens += estimate_msg_tokens(item.message.message);
                }
                if (resume_view &&
                    item.kind != runtime::RestoredHistoryItem::Kind::Compact &&
                    !item.message.in_current_context) {
                    continue;  // 恢复视图只回当前链上的消息(§4.59)
                }
                if (item.seq <= last_seq) {
                    continue;  // 增量口径:回大于 lastSeq 的条目
                }
                items.push_back(RestoredItemToJson(item, include_hidden));
            }
            nlohmann::json result{{"threadId", thread_id},
                                  {"sessionId", view.session_id},
                                  {"sourceFormat", "v3"},
                                  {"lastSeq", max_seq},
                                  {"count", items.size()},
                                  {"items", std::move(items)}};
            // 来源链亮给客户端(游标带会话来源的读面基础,§5.2"跨 resume
            // 来源链使用固定来源清单"):祖先在前、本场在后,单场单元素。
            {
                nlohmann::json source_sessions = nlohmann::json::array();
                for (const std::string& source : view.source_sessions) {
                    source_sessions.push_back(source);
                }
                result["sourceSessions"] = std::move(source_sessions);
            }
            if (!resumed_thread_id.empty()) {
                result["resumed"] = true;
                result["resumedThreadId"] = resumed_thread_id;
                if (forked_from_locked) {
                    result["forkedFromLocked"] = true;
                }
            }
            std::size_t window_tokens = config::kDefaultContextWindowTokens;
            if (options_.live_turn_policy) {
                const auto live = options_.live_turn_policy(std::string(), std::nullopt);
                if (live.context_window_tokens > 0) {
                    window_tokens = live.context_window_tokens;
                }
            }
            const std::uint64_t effective_used_tokens =
                latest_tokens_after.has_value() && *latest_tokens_after > estimated_in_context_tokens
                    ? *latest_tokens_after
                    : estimated_in_context_tokens;
            result["contextSummary"] = nlohmann::json{
                {"inContextMessages", in_context_messages},
                {"compacts", compact_count},
                {"contextTokensAfter", latest_tokens_after.has_value()
                                           ? nlohmann::json(*latest_tokens_after)
                                           : nlohmann::json()},
                {"estimatedContextTokens", effective_used_tokens},
                {"windowTokens", window_tokens}};
            return MakeResult(request.id, std::move(result));
        };
    };
    dispatcher.RegisterMethod(kMethodThreadRead, thread_history_handler(kMethodThreadRead, false));
    dispatcher.RegisterMethod(kMethodThreadResume, thread_history_handler(kMethodThreadResume, true));

    // workflow/query(wf 线的事件出口:LoadSnapshotFromDisk +
    // BuildIncrementalEvents,server 只折协议形状)。
    dispatcher.RegisterMethod(
        kMethodWorkflowQuery, [this](const IncomingRequest& request, DispatchContext& context)
                              -> std::optional<nlohmann::json> {
            std::string run_id;
            std::uint64_t last_seq = 0;
            const ParamsCheck base = CheckWorkflowQueryParams(request.params, run_id, last_seq);
            if (!base.ok) {
                return MakeError(request.id, base.code, base.message);
            }
            std::string error_code;
            std::string error_message;
            WorkflowQueryResult result =
                HandleWorkflowQuery(run_id, last_seq, error_code, error_message);
            if (!error_code.empty()) {
                return MakeError(request.id, kErrInvalidParams,
                                 error_message.empty() ? "workflow/query 失败: " + error_code
                                                       : error_message,
                                 nlohmann::json{{"reason", error_code}});
            }
            // 增量事件先出(emit_event),响应(快照)后出:前端先接事件
            // 后拿快照对账,与 thread/started 先于响应的口径一致。
            for (const nlohmann::json& event : result.events) {
                context.emit_event(event.value("method", std::string()),
                                   event.value("params", nlohmann::json::object()), false);
            }
            return MakeResult(request.id, result.snapshot);
        });

    // thread/stop
    dispatcher.RegisterMethod(
        kMethodThreadStop, [this](const IncomingRequest& request, DispatchContext& context)
                           -> std::optional<nlohmann::json> {
            std::string thread_id;
            const ParamsCheck base = CheckThreadStopParams(request.params, thread_id);
            if (!base.ok) {
                return MakeError(request.id, base.code, base.message);
            }
            std::string error_code;
            const nlohmann::json result = HandleThreadStop(thread_id, error_code);
            if (!error_code.empty()) {
                if (error_code == "thread.stop_pending" || error_code == "thread.close_failed") {
                    return MakeError(request.id, kErrInternalError, "thread/stop 失败: " + error_code,
                                     nlohmann::json{{"code", error_code}});
                }
                return MakeError(request.id, kErrInvalidParams, "thread/stop 失败: " + error_code);
            }
            context.emit_event(kEventThreadStopped, MakeThreadStoppedParams(thread_id), false);
            return MakeResult(request.id, result);
        });

    // thread/policy/set: live per-thread model, think effort, and approval/YOLO mode updates.
    dispatcher.RegisterMethod(
        "thread/policy/set",
        [this](const IncomingRequest& request, DispatchContext&) -> std::optional<nlohmann::json> {
            const nlohmann::json& params = request.params;
            if (!params.is_object() || !params.contains("threadId") ||
                !params["threadId"].is_string() || params["threadId"].get<std::string>().empty()) {
                return MakeError(request.id, kErrInvalidParams,
                                 "thread/policy/set: threadId 须是非空字符串");
            }
            TurnPolicyOverrides overrides;
            if (params.contains("model") && !params["model"].is_null()) {
                if (!params["model"].is_string()) {
                    return MakeError(request.id, kErrInvalidParams,
                                     "thread/policy/set: model 须是字符串");
                }
                overrides.model = params["model"].get<std::string>();
            }
            if (params.contains("reasoningEffort") && !params["reasoningEffort"].is_null()) {
                if (!params["reasoningEffort"].is_string()) {
                    return MakeError(request.id, kErrInvalidParams,
                                     "thread/policy/set: reasoningEffort 须是字符串");
                }
                overrides.reasoning_effort = params["reasoningEffort"].get<std::string>();
            }
            if (params.contains("approvalMode") && !params["approvalMode"].is_null()) {
                if (!params["approvalMode"].is_string()) {
                    return MakeError(request.id, kErrInvalidParams,
                                     "thread/policy/set: approvalMode 须是字符串");
                }
                const auto parsed = ParseApprovalMode(params["approvalMode"].get<std::string>());
                if (!parsed.has_value()) {
                    return MakeError(
                        request.id, kErrInvalidParams,
                        "thread/policy/set: approvalMode 仅支持 default|accept_edits|auto|dont_ask|yolo");
                }
                overrides.approval_mode = *parsed;
            }
            std::string error_code;
            nlohmann::json res =
                ApplyThreadPolicyOverrides(params["threadId"].get<std::string>(), overrides, error_code);
            if (!error_code.empty()) {
                return MakeError(request.id, kErrInvalidParams,
                                 "thread/policy/set 失败: " + error_code);
            }
            return MakeResult(request.id, std::move(res));
        });

    // turn/start(P3 起:可选 clientOperationId 的幂等受理——同键同载荷
    // 重发回原受理,不重跑;不带键 = 1.2 旧行为一字不动)。
    dispatcher.RegisterMethod(
        kMethodTurnStart, [this](const IncomingRequest& request, DispatchContext&)
                          -> std::optional<nlohmann::json> {
            std::string thread_id;
            std::string text;
            std::vector<nlohmann::json> images;
            std::string client_operation_id;
            const ParamsCheck base =
                CheckTurnStartParams(request.params, thread_id, text, images, client_operation_id);
            if (!base.ok) {
                return MakeError(request.id, base.code, base.message);
            }
            TurnPolicyOverrides overrides;
            bool has_overrides = false;
            if (request.params.contains("model") && !request.params["model"].is_null()) {
                if (!request.params["model"].is_string()) {
                    return MakeError(request.id, kErrInvalidParams, "turn/start: model 须是字符串");
                }
                overrides.model = request.params["model"].get<std::string>();
                has_overrides = true;
            }
            if (request.params.contains("reasoningEffort") &&
                !request.params["reasoningEffort"].is_null()) {
                if (!request.params["reasoningEffort"].is_string()) {
                    return MakeError(request.id, kErrInvalidParams,
                                     "turn/start: reasoningEffort 须是字符串");
                }
                overrides.reasoning_effort = request.params["reasoningEffort"].get<std::string>();
                has_overrides = true;
            }
            if (request.params.contains("approvalMode") &&
                !request.params["approvalMode"].is_null()) {
                if (!request.params["approvalMode"].is_string()) {
                    return MakeError(request.id, kErrInvalidParams,
                                     "turn/start: approvalMode 须是字符串");
                }
                const auto parsed =
                    ParseApprovalMode(request.params["approvalMode"].get<std::string>());
                if (!parsed.has_value()) {
                    return MakeError(
                        request.id, kErrInvalidParams,
                        "turn/start: approvalMode 仅支持 default|accept_edits|auto|dont_ask|yolo");
                }
                overrides.approval_mode = *parsed;
                has_overrides = true;
            }
            if (has_overrides) {
                std::string policy_err;
                (void)ApplyThreadPolicyOverrides(thread_id, overrides, policy_err);
                if (!policy_err.empty()) {
                    return MakeError(request.id, kErrInvalidParams, "turn/start 失败: " + policy_err);
                }
            }
            if (request.params.contains("collaborationMode") &&
                request.params["collaborationMode"].is_string()) {
                runtime::CollaborationMode parsed_mode = runtime::CollaborationMode::Default;
                if (runtime::ParseCollaborationMode(
                        request.params["collaborationMode"].get<std::string>(), parsed_mode)) {
                    if (const auto rec = FindThread(thread_id);
                        rec != nullptr && rec->session_service != nullptr &&
                        rec->session_service->runtime() != nullptr &&
                        !rec->turn_running.load()) {
                        rec->session_service->runtime()->SetCollaborationMode(parsed_mode,
                                                                              "turn_start");
                    }
                }
            }
            std::string error_code;
            const nlohmann::json accepted =
                AcceptTurnStart(thread_id, text, images, error_code, client_operation_id);
            if (!error_code.empty()) {
                if (error_code == "already_running") {
                    return MakeError(request.id, kErrTurnAlreadyRunning,
                                     "该 thread 已有回合在跑: " + thread_id);
                }
                if (error_code == "operation_conflict") {
                    return MakeError(request.id, kErrInvalidParams,
                                     "turn/start: 同 clientOperationId 异载荷",
                                     nlohmann::json{{"code", "operation_conflict"}});
                }
                if (error_code == "thread.stopping") {
                    return MakeError(request.id, kErrInvalidParams, "turn/start: thread 正在停场",
                                     nlohmann::json{{"code", "thread.stopping"}});
                }
                return MakeError(request.id, kErrInvalidParams, "turn/start 失败: " + error_code);
            }
            // 立即回 {threadId, turnId, operationId, inputId}:整回合在
            // 工作线程跑,终态走 turn/completed 事件(handler 不等回合结束
            // ——审批悬停期间读线程还得收前端的答复与 interrupt)。
            return MakeResult(request.id, accepted);
        });

    // operation/read(应用Worker接入单 P3,GAP-06):按 clientOperationId/
    // operationId 查受理、派发与终态的只读口。零副作用(GAP-07:查询不能
    // 变成续跑——不开写柄、不入队、不起回合、不触发模型);活场冷场同吃
    // 操作台账,重启后按原键找回终态与稳定结果正文(v3 投影解析)。
    dispatcher.RegisterMethod(
        kMethodOperationRead, [this](const IncomingRequest& request, DispatchContext&)
                              -> std::optional<nlohmann::json> {
            std::string thread_id;
            std::string client_operation_id;
            std::string operation_id;
            const ParamsCheck base =
                CheckOperationReadParams(request.params, thread_id, client_operation_id,
                                          operation_id);
            if (!base.ok) {
                return MakeError(request.id, base.code, base.message);
            }
            std::string error_code;
            const nlohmann::json result =
                HandleOperationRead(thread_id, client_operation_id, operation_id, error_code);
            if (!error_code.empty()) {
                return MakeError(request.id, kErrInvalidParams,
                                 "operation/read 失败: " + error_code,
                                 nlohmann::json{{"code", error_code}});
            }
            return MakeResult(request.id, result);
        });

    // turn/interrupt
    dispatcher.RegisterMethod(
        kMethodTurnInterrupt, [this](const IncomingRequest& request, DispatchContext&)
                              -> std::optional<nlohmann::json> {
            std::string thread_id;
            std::string turn_id;
            const ParamsCheck base = CheckTurnInterruptParams(request.params, thread_id, turn_id);
            if (!base.ok) {
                return MakeError(request.id, base.code, base.message);
            }
            std::string error_code;
            const nlohmann::json result = HandleTurnInterrupt(thread_id, turn_id, error_code);
            if (!error_code.empty()) {
                if (error_code == "stale") {
                    // 迟到的打断:回合不在跑(收口了/没这回合),不追旧账。
                    return MakeError(request.id, kErrStaleRequestId,
                                     "回合不在跑,打断不受理: " + thread_id + " " + turn_id);
                }
                return MakeError(request.id, kErrInvalidParams, "turn/interrupt 失败: " + error_code);
            }
            return MakeResult(request.id, result);
        });

    // thread/fork(会话控制三原语单 §7.3):按切点派生新 V3 会话分支,支持忙态源无阻塞分叉。
    dispatcher.RegisterMethod(
        kMethodThreadFork,
        [this](const IncomingRequest& request, DispatchContext& context)
            -> std::optional<nlohmann::json> {
            std::string source_thread_id;
            std::string cut_turn_spec;
            std::string title;
            bool use_worktree = false;
            const ParamsCheck base = CheckThreadForkParams(
                request.params, source_thread_id, cut_turn_spec, title, use_worktree);
            if (!base.ok) {
                return MakeError(request.id, base.code, base.message);
            }
            std::string error_code;
            std::string error_message;
            const nlohmann::json result = HandleThreadFork(
                source_thread_id, cut_turn_spec, title, use_worktree, error_code, error_message);
            if (!error_code.empty()) {
                return MakeError(
                    request.id, kErrInvalidParams,
                    error_message.empty() ? "thread/fork 失败: " + error_code : error_message,
                    nlohmann::json{{"code", error_code}});
            }
            context.emit_event(
                kEventThreadStarted,
                MakeThreadStartedParams(result.value("threadId", std::string()),
                                        result.value("cwd", std::string())),
                false);
            return MakeResult(request.id, result);
        });

    // turn/btw 与 turn/btw/cancel(会话控制三原语单 §7.3):豁免主轮单飞锁的旁路无痕问答。
    dispatcher.RegisterMethod(
        kMethodTurnBtw,
        [this](const IncomingRequest& request, DispatchContext&)
            -> std::optional<nlohmann::json> {
            std::string thread_id;
            std::string prompt;
            int timeout_secs = 90;
            const ParamsCheck base =
                CheckTurnBtwParams(request.params, thread_id, prompt, timeout_secs);
            if (!base.ok) {
                return MakeError(request.id, base.code, base.message);
            }
            std::string error_code;
            std::string error_message;
            const nlohmann::json result =
                HandleTurnBtw(thread_id, prompt, timeout_secs, error_code, error_message);
            if (!error_code.empty()) {
                return MakeError(
                    request.id, kErrInvalidParams,
                    error_message.empty() ? "turn/btw 失败: " + error_code : error_message,
                    nlohmann::json{{"code", error_code}});
            }
            return MakeResult(request.id, result);
        });

    dispatcher.RegisterMethod(
        kMethodTurnBtwCancel,
        [this](const IncomingRequest& request, DispatchContext&)
            -> std::optional<nlohmann::json> {
            std::string thread_id;
            std::string btw_id;
            const ParamsCheck base = CheckTurnBtwCancelParams(request.params, thread_id, btw_id);
            if (!base.ok) {
                return MakeError(request.id, base.code, base.message);
            }
            std::string error_code;
            const nlohmann::json result = HandleTurnBtwCancel(thread_id, btw_id, error_code);
            if (!error_code.empty()) {
                return MakeError(request.id, kErrInvalidParams,
                                 "turn/btw/cancel 失败: " + error_code,
                                 nlohmann::json{{"code", error_code}});
            }
            return MakeResult(request.id, result);
        });

    // goal/loop/plan 的 typed 命令面(goal 单合流批):一个 handler 吃
    // 全部十六枚方法——参数表与命令折算都在 HandleTypedDomainCommand,
    // 错误码走 data.reason 带稳定串(goal.*/loop.*/plan.*/confirmation_
    // required/stale_request_id),协议 v1 的错误码段没有这些专属号。
    const auto domain_handler = [this](const IncomingRequest& request, DispatchContext&)
                                     -> std::optional<nlohmann::json> {
        bool error = false;
        std::string error_code;
        std::string error_message;
        const nlohmann::json result =
            HandleTypedDomainCommand(request, error, error_code, error_message);
        if (error) {
            return MakeError(request.id, kErrInvalidParams,
                             error_message.empty() ? std::string(request.method) + " 失败: " + error_code
                                                   : error_message,
                             nlohmann::json{{"reason", error_code}});
        }
        return MakeResult(request.id, result);
    };
    dispatcher.RegisterMethod(kMethodGoalCreate, domain_handler);
    dispatcher.RegisterMethod(kMethodGoalGet, domain_handler);
    dispatcher.RegisterMethod(kMethodGoalEdit, domain_handler);
    dispatcher.RegisterMethod(kMethodGoalPause, domain_handler);
    dispatcher.RegisterMethod(kMethodGoalResume, domain_handler);
    dispatcher.RegisterMethod(kMethodGoalClear, domain_handler);
    dispatcher.RegisterMethod(kMethodLoopCreate, domain_handler);
    dispatcher.RegisterMethod(kMethodLoopList, domain_handler);
    dispatcher.RegisterMethod(kMethodLoopRead, domain_handler);
    dispatcher.RegisterMethod(kMethodLoopPause, domain_handler);
    dispatcher.RegisterMethod(kMethodLoopResume, domain_handler);
    dispatcher.RegisterMethod(kMethodLoopCancel, domain_handler);
    dispatcher.RegisterMethod(kMethodLoopRunNow, domain_handler);
    dispatcher.RegisterMethod(kMethodPlanSetMode, domain_handler);
    dispatcher.RegisterMethod(kMethodPlanReview, domain_handler);
    dispatcher.RegisterMethod(kMethodPlanReopen, domain_handler);

    // browser 面(阶段 3):方法表、事件转发、审批与取消都在
    // BrowserService 里,这里只递 dispatcher 与 thread 查找口。
    browser_->RegisterMethods(dispatcher, [this](const std::string& thread_id) {
        return FindThread(thread_id);
    });
}

std::size_t Server::active_thread_count() {
    std::lock_guard<std::mutex> lock(threads_mutex_);
    return threads_.size();
}

nlohmann::json Server::HandleThreadStart(const nlohmann::json& params, std::string& out_error_code) {
    std::lock_guard<std::recursive_mutex> dispatch_lock(rpc_dispatch_mutex_);
    out_error_code.clear();
    auto record = std::make_shared<ThreadRecord>(std::string());
    record->cwd = params.value("cwd", std::string());
    if (record->cwd.empty()) {
        record->cwd = options_.cwd;
    }

    // 应用Worker接入单 P3(GAP-05):会话创建的幂等受理。带 clientOperationId
    // 且 workspace 台账可用时,先意图后副作用——requested 行落不稳不建场
    // (受理持久化失败不得继续执行);同键同载荷已有 completed 回原身份
    // (duplicate,不建第二场、不重放 thread/started);同键异载荷明报
    // operation_conflict;requested 在而 completed 无 = 崩溃窄窗,报
    // session_create_unknown 也不建第二场(§9.2"查不到完整事实返回
    // unknown 及缺口")。台账不可用(纯内存测试无 workspaces 根、或
    // workspace 裁决失败)时创建去重如实跳过,键照旧进输入受理层——
    // 不冒充"已持久去重"。
    std::string client_operation_id;
    if (params.contains("clientOperationId") && !params["clientOperationId"].is_null()) {
        const ParamsCheck key_check = CheckThreadStartParams(params, client_operation_id);
        if (!key_check.ok) {
            out_error_code = "invalid_client_operation_id: " + key_check.message;
            return nlohmann::json();
        }
    }
    // 台账与载荷 hash 提到函数域:completed 行要等建场成功后用同一只
    // 句柄落(见函数尾)。
    std::unique_ptr<SessionCreateLedger> create_ledger;
    std::string create_payload_hash;
    if (!client_operation_id.empty()) {
        const std::filesystem::path ledger_path =
            SessionCreateLedgerPath(workspaces_dir_, record->cwd);
        if (ledger_path.empty()) {
            Diagnose("会话创建台账不可用(无 workspaces 根或 workspace 裁决失败),"
                     "创建去重跳过: " + client_operation_id);
        } else {
            create_ledger = std::make_unique<SessionCreateLedger>(ledger_path);
            create_payload_hash = platform::Sha256Hex(record->cwd);
            const auto entries = create_ledger->Load();
            const auto it = entries.find(client_operation_id);
            if (it != entries.end()) {
                if (it->second.payload_hash != create_payload_hash) {
                    out_error_code = "operation_conflict";
                    return nlohmann::json();
                }
                if (!it->second.session_id.empty()) {
                    // 回原身份:active 告诉客户端本场是否还在本进程活着
                    // (活着可直接续用;不活只读面可查,续跑须显式恢复——
                    // 1.x 面没有恢复执行方法,如实由 active=false 交代)。
                    return nlohmann::json{{"threadId", it->second.session_id},
                                          {"cwd", it->second.cwd},
                                          {"duplicate", true},
                                          {"active", FindThread(it->second.session_id) != nullptr}};
                }
                if (it->second.failed) {
                    // 上次建场明败(账开不出/装配拒):意图没成,允许重试
                    // ——requested 行已在,直接再走建场,不卡 unknown。
                    Diagnose("会话创建上次明败,同键重试建场: " + client_operation_id);
                } else {
                    // requested 在、completed/failed 都无:建场进行中或
                    // 完成后崩溃的窄窗,结果未知——不建第二场(§9.2)。
                    out_error_code = "session_create_unknown";
                    return nlohmann::json();
                }
            }
            if (!create_ledger->AppendRequested(client_operation_id, create_payload_hash,
                                                record->cwd)) {
                // 意图落不稳:不建场(先账后副作用,不回成功语义)。
                out_error_code = "operation.append_failed";
                return nlohmann::json();
            }
            // requested 已落稳,建场成功后在本函数尾部补 completed 行。
        }
    }

    // P0-2(Trajectory 升为唯一 Session):thread 的会话账走
    // SessionRuntime 的 TrajectorySessionLedger——thread_id 直接用 workspace
    // session id(与 CLI 同一命名空间,迁移器原样带入 legacy_import 场)。
    // 旧 SessionStore 不再开档(禁 dual-write)。
    //
    // goal 单合流批:typed 命令面的会话级状态按 thread 各起一本(goal/
    // loop 关着也建实例——命令面回稳定禁用码)。
    record->goal_coordinator = [this] {
        runtime::goal::GoalCoordinator::Options goal_options;
        goal_options.goals_enabled = options_.features_goal;
        return std::make_unique<runtime::goal::GoalCoordinator>(goal_options);
    }();
    {
        runtime::loop::LoopScheduler::Options loop_options;
        loop_options.enabled = options_.features_loop;
        record->loop_scheduler = std::make_unique<runtime::loop::LoopScheduler>(loop_options);
    }
    // AppServer 接 v3 第一棒:开张走 SessionService(终端/one-shot 同一条
    // 服务路)。P0-1 的身份裁决规则原样收进服务:thread 身份按前端指定的
    // cwd(record->cwd;空则 options_.cwd)四级裁决,不按 server 进程的
    // current_path——前端外壳在各项目里起 thread,server 进程 cwd 跟项目
    // 无关。
    {
        runtime::SessionLaunchRequest launch_request;
        launch_request.cwd_utf8 = record->cwd.empty() ? options_.cwd : record->cwd;
        launch_request.lubancode_version = options_.lubancode_version;
        if (!workspaces_dir_.empty()) {
            launch_request.workspaces_root = tools::Utf8ToPath(workspaces_dir_);
        }
        record->session_service = std::make_unique<runtime::SessionService>(std::move(launch_request));
    }
    const runtime::TrajectorySessionLedger* ledger = record->session_service->trajectory();
    if (ledger == nullptr) {
        // 开不出账 thread 明败,不回退旧写口(§十七失败合同)。
        Diagnose("会话账开张失败,thread 不开: " + record->session_service->launch_error());
        if (create_ledger != nullptr) {
            create_ledger->AppendFailed(client_operation_id, create_payload_hash,
                                        "trajectory.open_failed");
        }
        out_error_code = "trajectory.open_failed";
        return nlohmann::json();
    }
    record->thread_id = ledger->session_id();
    // V3-GAP-04:主账路径按场格式分派,不硬拼 main.jsonl——v3 场主账名是
    // <sessionId>.jsonl(504fddb1),旧场仍读 main.jsonl(两代兼容,不是
    // 只认新的)。v3_format() 按盘上主账识别,v3 开场即落首行 system,
    // 开张时刻即是真值。
    {
        const std::string main_file =
            record->session_service->v3_format() ? record->thread_id + ".jsonl"
                                                 : std::string("main.jsonl");
        record->session_main_path =
            (ledger->session_dir() / tools::Utf8ToPath(main_file)).generic_string();
    }

    // 工业化多协议接入单 P1(G01/G02):本场会话级运行材料一次装配——
    // backend、工具表、MCP 子进程、Agent 档案同场多轮复用。两档语义:
    //   - 显式装配工厂(生产 cli_app 递部署档计划;测试点名):缺授权/
    //     缺工具/依赖起服失败均在此明拒,不回退空表冒充已接好;
    //   - 未递工厂的旧注入形态(直驱单测):thread 开张不因装配拒(旧行
    //     为——工厂只在回合才被碰),回合驱动里走同一条 AssembleSession
    //     兜底,材料仍是一场一份。
    if (options_.assembly_factory) {
        SessionAssemblyResult assembled = options_.assembly_factory(record->cwd);
        if (assembled.assembly == nullptr) {
            Diagnose("会话装配失败,thread 不开: " + assembled.error);
            // P2(应用Worker接入单 §7.2):装配自带稳定码(component_unavailable
            // 一类)优先;空 = 通用装配失败。
            out_error_code = assembled.error_code.empty() ? "assembly.failed" : assembled.error_code;
            // P3:创建台账落 failed 行(重发同键不卡 unknown);reason 记
            // P2 的稳定码,比通用码可诊断。
            if (create_ledger != nullptr) {
                create_ledger->AppendFailed(client_operation_id, create_payload_hash,
                                            out_error_code);
            }
            return nlohmann::json();
        }
        record->assembly = std::move(assembled.assembly);
        // 应用Worker接入单 §五 134:v3 场把提示组合事实(次序/各段 hash/
        // 来源/快照 ID)落进会话账——部署档组合路才有这份记录,普通 CLI
        // 不经此门。落不住只记诊断不拦建场(可追溯记录写失败由账本健康
        // 面交代,不该把会话卡死;与 session.title.applied 同口径)。
        if (record->assembly->prompt_composition.has_value()) {
            trajectory::v3::V3Writer* v3_writer =
                record->session_service->trajectory()->v3_main_writer();
            if (v3_writer != nullptr) {
                trajectory::v3::EventDraft applied;
                applied.kind = trajectory::v3::EventKindV3::PromptCompositionApplied;
                applied.payload = *record->assembly->prompt_composition;
                const auto receipt =
                    v3_writer->AppendEvent(std::move(applied), trajectory::Durability::PowerLoss);
                if (receipt.status != trajectory::v3::WriteReceipt::Status::Committed) {
                    Diagnose("提示组合事实落账失败(不拦建场): " + receipt.error_code + " " +
                             receipt.error_message);
                }
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(threads_mutex_);
        // ledger 的 session_id 自带随机尾,理论不撞;真撞了(同秒同尾)按
        // 旧行为追加序号,审批/放行账不丢。
        if (threads_.count(record->thread_id) > 0) {
            std::string candidate = record->thread_id;
            const std::string base = candidate;
            for (int n = 2; threads_.count(candidate) > 0; ++n) {
                candidate = base + "-" + std::to_string(n);
            }
            record->thread_id = candidate;
        }
        threads_[record->thread_id] = record;
    }
    record->interactions = std::make_unique<InteractionLedger>(record->thread_id);
    if (params.contains("collaborationMode") && params["collaborationMode"].is_string()) {
        runtime::CollaborationMode parsed_mode = runtime::CollaborationMode::Default;
        if (runtime::ParseCollaborationMode(params["collaborationMode"].get<std::string>(),
                                            parsed_mode) &&
            record->session_service != nullptr && record->session_service->runtime() != nullptr) {
            record->session_service->runtime()->SetCollaborationMode(parsed_mode, "thread_start");
        }
    }
    Diagnose("thread 已建: " + record->thread_id);
    // 创建台账收尾(P3):场已建成,completed 行落稳才回成功回执——同键
    // 重发靠它找回原身份。落不稳如实报错(场已建、completed 无:重发会
    // 命中 requested→session_create_unknown,不建第二场;客户端 thread/
    // list 可核对到这场),不静默吞。
    if (create_ledger != nullptr &&
        !create_ledger->AppendCompleted(client_operation_id, create_payload_hash, record->thread_id,
                                        record->session_service->trajectory()->session_dir()
                                            .generic_string())) {
        out_error_code = "operation.append_failed";
        return nlohmann::json();
    }
    nlohmann::json result{{"threadId", record->thread_id}, {"cwd", record->cwd}};
    if (params.contains("collaborationMode") && record->session_service != nullptr &&
        record->session_service->runtime() != nullptr) {
        result["collaborationMode"] =
            runtime::ToString(record->session_service->runtime()->collaboration_mode());
    }
    // 应用Worker接入单 §八:启动冻结的连接快照随首场回执带回(additive
    // 字段;未冻结(老注入路/单测直设)不带,老前端零感知)。快照是
    // ServerOptions 里的冻结合同——同一 Worker 进程内的每一场都拿同一份,
    // 运行期改环境变量/配置文件不影响本进程(§八 178 只影响新 Worker)。
    if (options_.connection_snapshot.is_object() && !options_.connection_snapshot.empty()) {
        result["connection"] = options_.connection_snapshot;
    }
    // §六 冻结技能清单(components.skills 声明时才有):获准名、
    // required/optional、装载结果与依赖缺口,供客户端开场核对——清单、
    // 正文加载结果、实际工具面一致(additive 字段,未声明不出)。
    if (record->assembly != nullptr && !record->assembly->skills_manifest.empty()) {
        nlohmann::json entries = nlohmann::json::array();
        for (const SessionAssembly::SkillManifestEntry& entry :
             record->assembly->skills_manifest) {
            nlohmann::json item{{"name", entry.name},
                                {"requirement", entry.required ? "required" : "optional"},
                                {"status", entry.loaded ? "loaded" : "missing"}};
            if (!entry.requires_tools.empty()) {
                nlohmann::json declared_tools = nlohmann::json::array();
                for (const std::string& tool : entry.requires_tools) {
                    declared_tools.push_back(tool);
                }
                item["requiresTools"] = std::move(declared_tools);
            }
            if (!entry.missing_tools.empty()) {
                nlohmann::json missing = nlohmann::json::array();
                for (const std::string& tool : entry.missing_tools) {
                    missing.push_back(tool);
                }
                item["missingTools"] = std::move(missing);
            }
            entries.push_back(std::move(item));
        }
        result["skills"] = std::move(entries);
    }
    // 可选降级必须写结果(单子 P1):装配期跳过的可选组件(未被档的
    // tools.allow 引用、起服失败的 MCP)如实带回,Profile 决定降级能否
    // 继续——必需组件失败在装配层已整场拒绝,到这里的都是可选降级。
    if (record->assembly != nullptr && !record->assembly->degraded_components.empty()) {
        nlohmann::json degraded = nlohmann::json::array();
        for (const std::string& entry : record->assembly->degraded_components) {
            degraded.push_back(entry);
            Diagnose("会话装配降级: " + entry);
        }
        result["degradedComponents"] = std::move(degraded);
    }
    return result;
}

// thread/resume 的真恢复执行体(V3-GAP-04:startExecution=true 路)。与
// thread/start 的建场同形状(goal/loop 各一本、SessionService 开张、装配、
// threads_ 注册),差别一处:开张走 resume-at-launch——来源校验、写者
// 所有权、队列恢复(来源链种操作去重表、accepted 未派发的输入重排进
// pending)都在 SessionService 与账本侧,这里只递合同,不另立恢复协议。
// v3 源续接源场(同 id 续写,2026-09-19 拍板);v2 源开迁移新场。
nlohmann::json Server::HandleThreadResumeExecution(const std::string& source_thread_id,
                                                    const std::string& source_cwd,
                                                    std::string& out_error_code) {
    std::string unused_reason;
    std::string unused_detail;
    bool unused_forked = false;
    return HandleThreadResumeExecution(source_thread_id, source_cwd, std::nullopt,
                                       /*fork_if_locked=*/false, out_error_code, unused_reason,
                                       unused_detail, unused_forked);
}

nlohmann::json Server::HandleThreadResumeExecution(
    const std::string& source_thread_id, const std::string& source_cwd,
    const std::optional<workspace::WorkspaceIdentity>& source_identity, bool fork_if_locked,
    std::string& out_error_code, std::string& out_reject_reason, std::string& out_reject_detail,
    bool& out_forked_from_locked) {
    std::lock_guard<std::recursive_mutex> dispatch_lock(rpc_dispatch_mutex_);
    out_error_code.clear();
    out_reject_reason.clear();
    out_reject_detail.clear();
    out_forked_from_locked = false;
    auto record = std::make_shared<ThreadRecord>(std::string());
    record->cwd = source_cwd.empty() ? options_.cwd : source_cwd;

    // goal 单合流批:typed 命令面的会话级状态按 thread 各起一本(与
    // thread/start 同形状;关着也建实例——命令面回稳定禁用码)。
    record->goal_coordinator = [this] {
        runtime::goal::GoalCoordinator::Options goal_options;
        goal_options.goals_enabled = options_.features_goal;
        return std::make_unique<runtime::goal::GoalCoordinator>(goal_options);
    }();
    {
        runtime::loop::LoopScheduler::Options loop_options;
        loop_options.enabled = options_.features_loop;
        record->loop_scheduler = std::make_unique<runtime::loop::LoopScheduler>(loop_options);
    }
    // 真恢复路:SessionService 的 resume-at-launch 开张(CLI --continue
    // 同一条服务路)。
    {
        runtime::SessionLaunchRequest launch_request;
        launch_request.cwd_utf8 = record->cwd;
        launch_request.workspace_identity = source_identity;
        launch_request.lubancode_version = options_.lubancode_version;
        if (!workspaces_dir_.empty()) {
            launch_request.workspaces_root = tools::Utf8ToPath(workspaces_dir_);
        }
        launch_request.resume_at_launch = true;
        launch_request.resume_fork_if_locked = fork_if_locked;
        launch_request.resume_source_session_id = source_thread_id;
        record->session_service = std::make_unique<runtime::SessionService>(std::move(launch_request));
    }
    const runtime::TrajectorySessionLedger* ledger = record->session_service->trajectory();
    if (ledger == nullptr) {
        // 开不出账恢复明败,不回退普通开张(§十七失败合同)。
        Diagnose("恢复开张失败: " + record->session_service->launch_error());
        out_error_code = "trajectory.open_failed";
        return nlohmann::json();
    }
    if (!ledger->resumed_at_launch()) {
        // 点名的源场没接上(验不过/活锁/one_shot),服务侧按 --continue
        // 的 quiet_if_none 语义回落开了普通新场——这不是客户端要的恢复。
        // 关掉误开的场如实报 resume_source_rejected,不冒充恢复成功、不
        // 留挂羊头的空场。
        out_reject_reason = ledger->launch_resume_reject_code();
        out_reject_detail = ledger->launch_resume_reject_message();
        const auto closed = record->session_service->Close("thread_stop");
        if (!closed.error_code.empty()) {
            Diagnose("恢复回落场的封口失败(" + closed.error_code + "): " + ledger->session_id());
        }
        Diagnose("thread/resume 源场验不过,恢复拒绝: " + source_thread_id +
                 (out_reject_reason.empty() ? std::string() : " (" + out_reject_reason + ")"));
        out_error_code = "resume_source_rejected";
        return nlohmann::json();
    }
    out_forked_from_locked = ledger->launch_resumed_forked_from_locked();
    record->thread_id = ledger->session_id();
    // V3-GAP-04:主账路径按场格式分派(v3 场 <id>.jsonl,旧场 main.jsonl,
    // 与 thread/start 同一口)。
    {
        const std::string main_file =
            record->session_service->v3_format() ? record->thread_id + ".jsonl"
                                                 : std::string("main.jsonl");
        record->session_main_path =
            (ledger->session_dir() / tools::Utf8ToPath(main_file)).generic_string();
    }
    // 装配(两档语义与 thread/start 一致):显式工厂失败即恢复失败;未递
    // 工厂的老注入形态不因装配拒,回合驱动里走 AssembleSession 兜底。注:
    // prompt_composition 事实不落——那是 thread/start 部署档组合路的事实,
    // 恢复场没有这个组合动作,不伪造。
    if (options_.assembly_factory) {
        SessionAssemblyResult assembled = options_.assembly_factory(record->cwd);
        if (assembled.assembly == nullptr) {
            Diagnose("恢复场装配失败: " + assembled.error);
            out_error_code = assembled.error_code.empty() ? "assembly.failed" : assembled.error_code;
            return nlohmann::json();
        }
        record->assembly = std::move(assembled.assembly);
    }
    {
        std::lock_guard<std::mutex> lock(threads_mutex_);
        // v3 续接同 id:活场已在入口拒,这里理论不撞;真撞了(同秒同尾)
        // 按旧行为追加序号(与 thread/start 同款兜底)。
        if (threads_.count(record->thread_id) > 0) {
            std::string candidate = record->thread_id;
            const std::string base = candidate;
            for (int n = 2; threads_.count(candidate) > 0; ++n) {
                candidate = base + "-" + std::to_string(n);
            }
            record->thread_id = candidate;
        }
        threads_[record->thread_id] = record;
    }
    record->interactions = std::make_unique<InteractionLedger>(record->thread_id);
    Diagnose("thread 已恢复: " + record->thread_id + "(源: " + source_thread_id + ")");
    return nlohmann::json{{"threadId", record->thread_id}, {"cwd", record->cwd}, {"active", true}};
}

nlohmann::json Server::HandleThreadFork(const std::string& source_thread_id,
                                        const std::string& cut_turn_spec,
                                        const std::string& title, bool use_worktree,
                                        std::string& out_error_code,
                                        std::string& out_error_message) {
    std::lock_guard<std::recursive_mutex> dispatch_lock(rpc_dispatch_mutex_);
    out_error_code.clear();
    out_error_message.clear();

    const std::shared_ptr<ThreadRecord> live_source = FindThread(source_thread_id);
    std::string source_cwd;
    std::optional<workspace::WorkspaceIdentity> source_identity;

    if (live_source != nullptr) {
        if (live_source->stop_requested.load()) {
            out_error_code = "thread.stopping";
            out_error_message = "源 thread 正在停场";
            return nlohmann::json();
        }
        if (live_source->session_service == nullptr ||
            live_source->session_service->trajectory() == nullptr) {
            out_error_code = "fork.no_ledger";
            out_error_message = "源 thread 没有会话账";
            return nlohmann::json();
        }
        source_cwd = live_source->cwd.empty() ? options_.cwd : live_source->cwd;
    } else {
        if (workspaces_dir_.empty()) {
            out_error_code = "not_found";
            out_error_message = "不认识的源 threadId(未配置 workspaces 根): " + source_thread_id;
            return nlohmann::json();
        }
        const std::filesystem::path workspaces_root = tools::Utf8ToPath(workspaces_dir_);
        std::optional<trajectory::WorkspaceSessionSummary> located_summary;
        {
            trajectory::SessionIndexQuery index_query;
            index_query.all_workspaces = true;
            index_query.include_archived = true;
            const auto page = trajectory::QueryWorkspaceSessions(workspaces_root, index_query);
            for (const auto& summary : page.entries) {
                if (summary.session_id == source_thread_id) {
                    located_summary = summary;
                    break;
                }
            }
        }
        if (!located_summary.has_value()) {
            out_error_code = "not_found";
            out_error_message = "找不到源 thread 会话账: " + source_thread_id;
            return nlohmann::json();
        }
        const auto room_dir = workspace::index::ResolveDirByWorkspaceKey(
            workspaces_root, located_summary->workspace_key);
        source_cwd = located_summary->cwd;
        std::optional<workspace::WorkspaceManifest> room_manifest;
        if (room_dir.has_value()) {
            const auto manifest_read = workspace::ReadWorkspaceManifest(*room_dir);
            if (manifest_read.status == workspace::ManifestRead::Status::Ok) {
                room_manifest = manifest_read.manifest;
            }
        }
        auto dir_exists = [](const std::string& path_utf8) {
            if (path_utf8.empty()) return false;
            std::error_code ec;
            return std::filesystem::is_directory(tools::Utf8ToPath(path_utf8), ec) && !ec;
        };
        if (!dir_exists(source_cwd) && room_manifest.has_value()) {
            for (auto it = room_manifest->checkouts.rbegin();
                 it != room_manifest->checkouts.rend(); ++it) {
                if (dir_exists(it->root)) {
                    source_cwd = it->root;
                    break;
                }
            }
            if (!dir_exists(source_cwd) && dir_exists(room_manifest->identity_root)) {
                source_cwd = room_manifest->identity_root;
            }
        }
        if (source_cwd.empty()) {
            source_cwd = options_.cwd;
        }
        if (!located_summary->workspace_key.empty()) {
            const auto state_home = config::StateRootDir();
            const std::filesystem::path home_path =
                state_home.has_value() ? tools::Utf8ToPath(*state_home) : std::filesystem::path();
            if (!source_cwd.empty()) {
                auto resolved = workspace::ResolveWorkspaceIdentity(
                    tools::Utf8ToPath(source_cwd), home_path);
                if (resolved.has_value() &&
                    resolved->workspace_key == located_summary->workspace_key) {
                    source_identity = std::move(*resolved);
                }
            }
            if (!source_identity.has_value() && room_manifest.has_value() &&
                !room_manifest->identity_root.empty()) {
                workspace::WorkspaceIdentity pinned;
                pinned.workspace_key = room_manifest->workspace_key;
                pinned.display_name = room_manifest->display_name;
                pinned.identity_kind = room_manifest->identity_kind;
                pinned.identity_root = tools::Utf8ToPath(room_manifest->identity_root);
                const std::string fallback_root =
                    !source_cwd.empty()
                        ? source_cwd
                        : (!room_manifest->checkouts.empty() ? room_manifest->checkouts.back().root
                                                             : room_manifest->identity_root);
                pinned.checkout_root = tools::Utf8ToPath(fallback_root);
                pinned.project_root = pinned.checkout_root;
                pinned.launch_cwd = pinned.checkout_root;
                if (pinned.identity_kind == workspace::contracts::kIdentityKindGitCommon) {
                    pinned.git_common_dir = pinned.identity_root;
                }
                source_identity = std::move(pinned);
            }
        }
    }

    cli::ForkWorktree wt;
    if (use_worktree) {
        wt = cli::CreateDetachedForkWorktree(tools::Utf8ToPath(source_cwd));
        if (!wt.ok) {
            out_error_code = "fork.worktree_failed";
            out_error_message = wt.error.empty() ? "无法创建独立 git worktree" : wt.error;
            return nlohmann::json();
        }
    }

    const std::string target_cwd =
        use_worktree ? wt.room_path.generic_string() : source_cwd;

    trajectory::SessionManager::ForkRequest fork_req;
    fork_req.source_session_id = source_thread_id;
    fork_req.cut_turn_spec = cut_turn_spec;
    fork_req.title_override = title;
    fork_req.launch_cwd_override = use_worktree ? target_cwd : std::string();
    fork_req.switch_active = false;

    runtime::TrajectoryForkSummary summary;
    if (live_source != nullptr) {
        summary = live_source->session_service->trajectory()->ForkSession(std::move(fork_req));
    } else {
        runtime::TrajectorySessionLedger::Options cold_opts;
        if (!workspaces_dir_.empty()) {
            cold_opts.workspaces_root = tools::Utf8ToPath(workspaces_dir_);
        }
        if (source_identity.has_value()) {
            cold_opts.workspace_identity = *source_identity;
        }
        cold_opts.workspace_root = tools::Utf8ToPath(source_cwd);
        cold_opts.launch_cwd = target_cwd;
        cold_opts.lubancode_version = options_.lubancode_version;
        cold_opts.approval_mode = options_.permission_mode;
        summary = runtime::TrajectorySessionLedger::ForkColdSession(std::move(cold_opts),
                                                                    std::move(fork_req));
    }

    if (!summary.outcome.ok()) {
        if (use_worktree) {
            cli::RollbackDetachedForkWorktree(wt);
        }
        out_error_code = summary.outcome.error_code;
        out_error_message = summary.outcome.message;
        return nlohmann::json();
    }

    std::string resume_err;
    std::string reject_reason;
    std::string reject_detail;
    bool unused_forked = false;
    const nlohmann::json activated = HandleThreadResumeExecution(
        summary.outcome.new_session_id, target_cwd, source_identity, /*fork_if_locked=*/false,
        resume_err, reject_reason, reject_detail, unused_forked);
    if (!resume_err.empty()) {
        if (use_worktree) {
            cli::RollbackDetachedForkWorktree(wt);
        }
        out_error_code = resume_err;
        out_error_message =
            reject_detail.empty() ? ("分叉新场激活失败: " + resume_err) : reject_detail;
        return nlohmann::json();
    }

    const std::string forked_thread_id = activated.value("threadId", summary.outcome.new_session_id);
    if (live_source != nullptr) {
        if (const auto forked_rec = FindThread(forked_thread_id); forked_rec != nullptr) {
            {
                std::lock_guard<std::mutex> src_lock(live_source->policy_mutex);
                std::lock_guard<std::mutex> dst_lock(forked_rec->policy_mutex);
                forked_rec->model_override = live_source->model_override;
                forked_rec->reasoning_effort_override = live_source->reasoning_effort_override;
                forked_rec->approval_mode_override = live_source->approval_mode_override;
            }
            if (live_source->session_service != nullptr &&
                live_source->session_service->runtime() != nullptr &&
                forked_rec->session_service != nullptr &&
                forked_rec->session_service->runtime() != nullptr) {
                const auto src_mode = live_source->session_service->runtime()->collaboration_mode();
                if (src_mode != runtime::CollaborationMode::Default) {
                    forked_rec->session_service->runtime()->SetCollaborationMode(src_mode,
                                                                                 "thread_fork");
                }
            }
        }
    }

    nlohmann::json result{
        {"threadId", forked_thread_id},
        {"sourceThreadId", source_thread_id},
        {"cutTurnId", summary.outcome.cut_turn_id},
        {"turnsKept", summary.outcome.turns_kept},
        {"cwd", target_cwd},
        {"active", true},
        {"forkedGoalPaused", !summary.forked_goal_id.empty()},
    };
    if (!summary.forked_goal_id.empty()) {
        result["forkedGoalId"] = summary.forked_goal_id;
    }
    if (use_worktree) {
        result["worktreeBranch"] = wt.branch;
    }
    return result;
}

nlohmann::json Server::HandleTurnBtw(const std::string& thread_id, const std::string& prompt,
                                     int timeout_secs, std::string& out_error_code,
                                     std::string& out_error_message) {
    std::lock_guard<std::recursive_mutex> dispatch_lock(rpc_dispatch_mutex_);
    out_error_code.clear();
    out_error_message.clear();

    const std::shared_ptr<ThreadRecord> record = FindThread(thread_id);
    if (record == nullptr) {
        out_error_code = "not_found";
        out_error_message = "不认识的 threadId: " + thread_id;
        return nlohmann::json();
    }
    if (record->stop_requested.load()) {
        out_error_code = "thread.stopping";
        out_error_message = "thread 正在停场";
        return nlohmann::json();
    }
    if (record->btw_runner.Busy()) {
        out_error_code = "btw.busy";
        out_error_message = "该 thread 已有一条 /btw 旁路请求正在处理";
        return nlohmann::json();
    }
    if (!backend_factory_) {
        out_error_code = "backend_unavailable";
        out_error_message = "服务未配置独立采样后端工厂";
        return nlohmann::json();
    }
    std::unique_ptr<api::Backend> detached_backend = backend_factory_();
    if (detached_backend == nullptr) {
        out_error_code = "backend_unavailable";
        out_error_message = "独立采样后端构造失败";
        return nlohmann::json();
    }

    std::string model_override;
    std::optional<std::string> effort_override;
    {
        std::lock_guard<std::mutex> plock(record->policy_mutex);
        model_override = record->model_override;
        effort_override = record->reasoning_effort_override;
    }
    std::string effective_provider = options_.session_provider;
    std::string effective_wire = options_.session_wire;
    std::string effective_model = !model_override.empty() ? model_override : options_.session_model;
    if (options_.live_turn_policy) {
        const ServerOptions::LiveTurnPolicy live =
            options_.live_turn_policy(model_override, effort_override);
        if (!live.provider.empty()) effective_provider = live.provider;
        if (!live.wire.empty()) effective_wire = live.wire;
        if (!live.model.empty()) effective_model = live.model;
    }
    if (effective_model.empty()) {
        effective_model = "default";
    }

    api::Request base_req;
    {
        std::lock_guard<std::mutex> elock(record->execution_init_mutex);
        if (record->session_service != nullptr && record->session_service->execution() != nullptr) {
            std::string artifact_dir;
            if (record->session_service->trajectory() != nullptr) {
                artifact_dir = (record->session_service->trajectory()->session_dir() / "artifacts" /
                                "sha256")
                                   .generic_string();
            }
            base_req = record->session_service->execution()->agent().SnapshotBypassBaseRequest(
                artifact_dir, record->turn_running.load());
        } else {
            base_req.system = (record->assembly != nullptr &&
                               !record->assembly->agent_profile.system_prompt.empty())
                                  ? record->assembly->agent_profile.system_prompt
                                  : std::string(kAppServerDefaultSystemPrompt);
            if (record->session_service != nullptr &&
                record->session_service->trajectory() != nullptr) {
                base_req.prompt_cache_key =
                    "lubancode-" + record->session_service->trajectory()->session_id();
            }
        }
    }
    if (base_req.model.empty()) {
        base_req.model = effective_model;
    } else if (!model_override.empty()) {
        base_req.model = effective_model;
    }

    api::Request wire_req =
        agent::BuildBtwRequestFromBase(std::move(base_req), effective_wire, prompt);

    app::BtwRunner::Inputs inputs;
    inputs.backend = std::move(detached_backend);
    inputs.wire_request = std::move(wire_req);
    inputs.question = prompt;
    inputs.model = effective_model;
    inputs.provider = effective_provider;
    inputs.trajectory_wire = effective_wire;
    inputs.trajectory =
        record->session_service != nullptr ? record->session_service->trajectory() : nullptr;
    inputs.timeout_secs = timeout_secs > 0 ? timeout_secs : 90;
    inputs.max_tokens = 2048;
    inputs.on_finished = [this, thread_id](const app::BtwRunner::Outcome& outcome) {
        nlohmann::json payload{
            {"threadId", thread_id},
            {"btwId", outcome.btw_id},
            {"ok", outcome.ok},
            {"cancelled", outcome.cancelled},
            {"text", outcome.answer},
            {"cacheHit", outcome.cache_hit},
            {"durationMs", outcome.duration_ms},
            {"usageReported", outcome.usage_reported},
        };
        if (!outcome.error_message.empty()) {
            payload["error"] = outcome.error_message;
        }
        if (outcome.usage_reported) {
            payload["usage"] = UsageToJson(outcome.usage);
        }
        EmitEventSafe(kEventTurnBtwCompleted, payload);
    };

    const auto started = record->btw_runner.Start(std::move(inputs));
    if (!started.has_value()) {
        out_error_code = started.error();
        out_error_message = "turn/btw 启动失败: " + started.error();
        return nlohmann::json();
    }

    EmitEventSafe(kEventTurnBtwStarted,
                  nlohmann::json{{"threadId", thread_id}, {"btwId", *started}, {"prompt", prompt}});
    return nlohmann::json{{"threadId", thread_id}, {"btwId", *started}};
}

nlohmann::json Server::HandleTurnBtwCancel(const std::string& thread_id, const std::string& btw_id,
                                           std::string& out_error_code) {
    std::lock_guard<std::recursive_mutex> dispatch_lock(rpc_dispatch_mutex_);
    out_error_code.clear();

    const std::shared_ptr<ThreadRecord> record = FindThread(thread_id);
    if (record == nullptr) {
        out_error_code = "not_found";
        return nlohmann::json();
    }
    const auto cancelled_id = record->btw_runner.RequestCancel();
    return nlohmann::json{
        {"threadId", thread_id},
        {"cancelled", cancelled_id.has_value()},
        {"btwId", cancelled_id.value_or(btw_id)},
    };
}

// 测试直驱:一场 thread 的主账路径(V3-GAP-04 两代兼容断言用)。
std::string Server::ThreadMainPathForTest(const std::string& thread_id) {
    const std::shared_ptr<ThreadRecord> record = FindThread(thread_id);
    if (record == nullptr) {
        return std::string();
    }
    return record->session_main_path;
}

nlohmann::json Server::HandleThreadList(const nlohmann::json& params) {
    std::lock_guard<std::recursive_mutex> dispatch_lock(rpc_dispatch_mutex_);
    // P9 收尾:列举走 SessionCommandService(会话管理器单第六步)——与
    // 终端 picker 共吃一碗饭,同一查询给同一份 id/顺序/状态,server 不
    // 另写第二条扫盘路。
    if (session_commands_ == nullptr) {
        return MakeThreadListResult({});
    }
    const runtime::SessionCommandOutcome outcome = session_commands_->ListThreads(params);
    if (!outcome.accepted) {
        // ListThreads 现下不会拒(query 解析容错);防御给空表。
        Diagnose("thread/list 拒绝: " + outcome.error_code);
        return MakeThreadListResult({});
    }
    // 旧字段 startedAt 继续给(createdAt 同源),老前端不断;同时区分本进程
    // 活场与外部进程(如 CLI 终端)活锁场,供 Studio 自动刷新与状态标识。
    nlohmann::json result = outcome.payload;
    if (result.contains("threads") && result["threads"].is_array()) {
        std::lock_guard<std::mutex> lock(threads_mutex_);
        for (nlohmann::json& thread : result["threads"]) {
            if (thread.contains("createdAt")) {
                thread["startedAt"] = thread["createdAt"];
            }
            const std::string tid = thread.value("threadId", std::string());
            const bool in_this_server = !tid.empty() && threads_.count(tid) > 0;
            const bool locked = thread.value("locked", false);
            if (in_this_server) {
                thread["active"] = true;
                thread["externalActive"] = false;
            } else if (locked) {
                thread["externalActive"] = true;
            }
        }
    }
    return result;
}

nlohmann::json Server::HandleThreadLifecycle(const std::string& method, const std::string& thread_id,
                                             const nlohmann::json& params, std::string& out_error_code,
                                             std::string& out_error_message, std::string& out_state) {
    std::lock_guard<std::recursive_mutex> dispatch_lock(rpc_dispatch_mutex_);
    out_error_code.clear();
    out_error_message.clear();
    out_state.clear();
    if (session_commands_ == nullptr) {
        out_error_code = "not_found";
        out_error_message = "服务没有会话账根,搬删一律不可用";
        return nlohmann::json();
    }
    // 在跑的 thread 不许搬删(账本还持着独占锁,running 场也不进状态图
    // 的归档边;协议侧明拒,不留给 IO 层炸)。
    if (FindThread(thread_id) != nullptr) {
        out_error_code = "active_thread";
        out_error_message = "thread 还开着,先 thread/stop 再搬删";
        return nlohmann::json();
    }
    runtime::SessionCommandOutcome outcome;
    if (method == std::string(kMethodThreadArchive)) {
        outcome = session_commands_->ArchiveThread(thread_id);
        out_state = "archived";
    } else if (method == std::string(kMethodThreadUnarchive)) {
        outcome = session_commands_->UnarchiveThread(thread_id);
        out_state = "active";
    } else if (method == std::string(kMethodThreadDelete)) {
        outcome = session_commands_->DeleteThread(thread_id, params);
    } else {
        out_error_code = "invalid_request";
        out_error_message = "不认识的会话命令: " + method;
        return nlohmann::json();
    }
    if (!outcome.accepted) {
        out_error_code = outcome.error_code;
        out_error_message = outcome.error_message;
        out_state.clear();
        return nlohmann::json();
    }
    return MakeThreadLifecycleResult(thread_id, out_state);
}

Server::WorkflowQueryResult Server::HandleWorkflowQuery(const std::string& run_id,
                                                         std::uint64_t last_seq,
                                                         std::string& out_error_code,
                                                         std::string& out_error_message) {
    out_error_code.clear();
    out_error_message.clear();
    WorkflowQueryResult result;
    if (options_.workflow_runs_dir.empty()) {
        out_error_code = "no_workflow_dir";
        out_error_message = "服务没配 workflow run 账目录";
        return result;
    }
    const std::filesystem::path runs_root =
        tools::Utf8ToPath(options_.workflow_runs_dir);
    const std::filesystem::path run_dir = runs_root / tools::Utf8ToPath(run_id);
    std::error_code ec;
    if (!std::filesystem::exists(run_dir, ec)) {
        out_error_code = "not_found";
        out_error_message = "run 不存在: " + run_id;
        return result;
    }
    const std::optional<workflow::WorkflowRunSnapshot> snapshot =
        workflow::LoadSnapshotFromDisk(run_dir);
    if (!snapshot.has_value()) {
        out_error_code = "not_found";
        out_error_message = "run 账读不出(无事件账或损坏): " + run_id;
        return result;
    }
    // 快照折 camelCase(协议惯例:threadId/turnId/lastSeq 一路 camel;
    // snapshot 的 snake_case 是 wf 层存档口径,进协议转一层,字段一一
    // 对应不丢)。
    nlohmann::json raw = snapshot->ToJson();
    nlohmann::json shaped;
    shaped["runId"] = raw.value("run_id", std::string());
    shaped["workflowId"] = raw.value("workflow_id", std::string());
    shaped["workflowVersion"] = raw.value("workflow_version", std::string());
    shaped["contentHash"] = raw.value("content_hash", std::string());
    shaped["state"] = raw.value("state", std::string());
    shaped["errorCode"] = raw.value("error_code", std::string());
    shaped["errorMessage"] = raw.value("error_message", std::string());
    shaped["result"] = raw.value("result", nlohmann::json::object());
    shaped["durationMs"] = raw.value("duration_ms", std::int64_t{0});
    shaped["tokensUsed"] = raw.value("tokens_used", std::uint64_t{0});
    shaped["lastSeq"] = raw.value("last_seq", std::uint64_t{0});
    if (raw.contains("nodes")) {
        shaped["nodes"] = raw["nodes"];
    }
    result.snapshot = std::move(shaped);
    // 增量事件:journal 事件从 last_seq+1 起(0 = 全量),直接折协议形状。
    // 与 BuildIncrementalEvents 同一个筛法(单子口径:前端重连先取快照,
    // 再从 last_seq+1 接事件);这里不走 ServerEvent 中转——wf 事件没有
    // turn/item 语义,硬套三层账只会丢信息。
    for (const workflow::JournalEvent& event : workflow::ReadJournalEvents(run_dir)) {
        if (event.seq > last_seq) {
            result.events.push_back(WorkflowEventToProtocol(event, run_id));
        }
    }
    return result;
}

nlohmann::json Server::HandleThreadStop(const std::string& thread_id, std::string& out_error_code) {
    out_error_code.clear();
    // thread 名下在飞的浏览器动作先取消(审批悬着的也叫醒)。
    if (browser_ != nullptr) {
        browser_->CancelActionsForThread(thread_id, "thread/stop");
    }
    std::shared_ptr<ThreadRecord> record;
    bool need_wait = false;
    {
        std::lock_guard<std::recursive_mutex> dispatch_lock(rpc_dispatch_mutex_);
        {
            std::lock_guard<std::mutex> lock(threads_mutex_);
            const auto it = threads_.find(thread_id);
            if (it == threads_.end()) {
                out_error_code = "不认识的 threadId: " + thread_id;
                return nlohmann::json();
            }
            record = it->second;
        }
        record->stop_requested.store(true);
        record->interrupt_requested.store(true);
        record->interactions->CancelPending();
        (void)record->btw_runner.RequestCancel();
        if (record->session_service != nullptr) record->session_service->RequestExecutionShutdown();
        need_wait = record->turn_worker.joinable();
    }
    if (need_wait) {
        // A deadline limits this request, not the lifetime of an in-process
        // backend. Keep the busy record and ledger until the worker exits.
        // Do NOT hold rpc_dispatch_mutex_ while waiting/joining.
        record->interrupt_requested.store(true);
        record->interactions->CancelPending();
        (void)record->btw_runner.RequestCancel();
        if (!WaitForTurnCompletion(*record, options_.interrupt_hard_deadline_ms)) {
            Diagnose("thread 停场待回合退出,保留会话账: " + thread_id);
            out_error_code = "thread.stop_pending";
            return nlohmann::json();
        }
        std::lock_guard<std::recursive_mutex> dispatch_lock(rpc_dispatch_mutex_);
        if (record->turn_worker.joinable()) {
            record->turn_worker.join();
        }
    }
    std::lock_guard<std::recursive_mutex> dispatch_lock(rpc_dispatch_mutex_);
    // Only a joined worker permits closing the session's writer. A failed
    // close remains visible as a stopping record; never emit thread/stopped.
    {
        std::lock_guard<std::mutex> lock(threads_mutex_);
        const auto it = threads_.find(thread_id);
        if (it == threads_.end() || it->second != record) {
            out_error_code = "不认识的 threadId: " + thread_id;
            return nlohmann::json();
        }
    }
    if (record->session_service != nullptr) {
        const auto closed = record->session_service->Close("thread_stop");
        if (!closed.error_code.empty()) {
            Diagnose("thread 停场时会话封口失败(" + closed.error_code + "): " + thread_id);
            out_error_code = "thread.close_failed";
            return nlohmann::json();
        }
    }
    {
        std::lock_guard<std::mutex> lock(threads_mutex_);
        threads_.erase(thread_id);
    }
    Diagnose("thread 已停: " + thread_id);
    return MakeThreadStoppedResult();
}

nlohmann::json Server::AcceptTurnStart(const std::string& thread_id, const std::string& text,
                                       const std::vector<nlohmann::json>& images,
                                       std::string& out_error_code,
                                       const std::string& client_operation_id) {
    std::lock_guard<std::recursive_mutex> dispatch_lock(rpc_dispatch_mutex_);
    out_error_code.clear();

    const std::shared_ptr<ThreadRecord> record = FindThread(thread_id);
    if (record == nullptr) {
        out_error_code = "不认识的 threadId: " + thread_id;
        return nlohmann::json();
    }

    // AppServer 接 v3 第一棒:输入先过 SessionService 接纳(§4.1/§4.2:
    // 先账后回执、入队待泵)。协议 1.2 面没有 clientOperationId 的旧路:
    // 键留空,每发必纳。busy 的 CAS 拒收在接纳前——协议行为一字不动。
    runtime::SessionService::InputRequest input;
    input.client_operation_id = client_operation_id;
    input.text = text;
    input.images.reserve(images.size());
    for (const nlohmann::json& image : images) {
        api::ImageBlock block;
        block.media_type = image.value("mediaType", std::string());
        block.data = image.value("data", std::string());
        block.filename = image.value("filename", std::string());
        block.width = image.value("width", 0);
        block.height = image.value("height", 0);
        input.images.push_back(std::move(block));
    }

    // 应用Worker接入单 P3(GAP-05):带幂等键的受理先查重——在 busy CAS
    // 之前,同键重发是原操作的查询,不是新回合,不该吃 already_running。
    // 预查与 SubmitInput 锁内裁决吃同一本内存去重表(表从账面种来,重启
    // /resume 沿来源链重建,§9.1"不能只在内存 map 查重");hash 与
    // SubmitInput 内部同源(CanonicalInputPayload + SHA-256)。
    if (!client_operation_id.empty()) {
        const std::string payload_hash =
            platform::Sha256Hex(runtime::SessionService::CanonicalInputPayload(input));
        const auto lookup = record->session_service->LookupClientOperation(client_operation_id);
        if (lookup.found) {
            if (lookup.payload_hash == payload_hash) {
                // 同键同载荷:回原受理(§4.2"相同键相同 payload 返回原
                // 操作")。turnId 只在本进程受理过才有一致值;resume 链种
                // 来的旧键账面无 turnId,回 null 不猜。
                nlohmann::json accepted{{"threadId", thread_id},
                                        {"operationId", lookup.operation_id},
                                        {"inputId", lookup.input_id},
                                        {"duplicate", true}};
                const auto turn_it = record->operation_turns.find(client_operation_id);
                accepted["turnId"] = turn_it != record->operation_turns.end()
                                         ? nlohmann::json(turn_it->second)
                                         : nlohmann::json();
                return accepted;
            }
            out_error_code = "operation_conflict";
            return nlohmann::json();
        }
    }

    // A retry of an accepted id above is still a query while stopping. Only
    // new work is refused, before input admission and durable dispatch.
    if (record->stop_requested.load()) {
        out_error_code = "thread.stopping";
        return nlohmann::json();
    }
    // 同一 thread 同拍两轮:协议明拒(单子验收:规矩写死并有测试)。
    bool expected = false;
    if (!record->turn_running.compare_exchange_strong(expected, true)) {
        out_error_code = "already_running";
        return nlohmann::json();
    }

    const auto input_receipt = record->session_service->SubmitInput(input);
    if (input_receipt.duplicate) {
        // 并发窄窗(预查未命中、锁内命中——同键请求几乎同拍到达):回
        // 原受理,回合没起,CAS 翻回去。
        record->turn_running.store(false);
        nlohmann::json accepted{{"threadId", thread_id},
                                {"operationId", input_receipt.operation_id},
                                {"inputId", input_receipt.input_id},
                                {"duplicate", true}};
        accepted["turnId"] = nlohmann::json();
        return accepted;
    }
    if (!input_receipt.accepted) {
        record->turn_running.store(false);  // 接纳都失败,回合没起
        out_error_code = input_receipt.error_code.empty() ? "input_rejected" : input_receipt.error_code;
        return nlohmann::json();
    }
    // 派发面(V0 受理底线):dispatched 事实落稳才算取出;落不稳即停泵
    // 报错——写盘失败不得当作消费成功,也不得带空输入空跑一轮。
    const auto pop = record->session_service->PopPendingInput();
    if (pop.status == runtime::SessionService::PendingPop::Status::WriteFailed) {
        record->turn_running.store(false);
        out_error_code = "operation.append_failed";
        return nlohmann::json();
    }
    std::optional<lubancode::runtime::SessionService::QueuedInput> queued_input;
    if (pop.status == runtime::SessionService::PendingPop::Status::Ok) {
        queued_input = std::move(pop.input);
    }

    // P9(显示系统剥离单):统一发号换 runtime::ProcessIdAuthority——
    // id_authority.hpp 定过的规矩:只此一家,不许各处再造第二套。
    const std::string turn_id = runtime::ProcessIdAuthority().NextTurnId();
    record->turn_id = turn_id;
    record->running_operation_id = input_receipt.operation_id;
    record->interrupted_turn.clear();
    record->interrupt_requested.store(false);
    record->turn_finished.store(false);
    if (!client_operation_id.empty()) {
        // 受理回执的 turnId 记账(同键重发回原值;只归读线程读写)。
        record->operation_turns[client_operation_id] = turn_id;
    }
    if (record->turn_worker.joinable()) {
        record->turn_worker.join(); // 上一轮的尾巴(正常已收,防御)
    }
    record->turn_worker = std::thread([this, record, thread_id, turn_id,
                                       queued_input = std::move(queued_input)]() mutable {
        RunTurnToCompletion(record, thread_id, turn_id, std::move(queued_input));
    });
    return nlohmann::json{{"threadId", thread_id},
                          {"turnId", turn_id},
                          {"operationId", input_receipt.operation_id},
                          {"inputId", input_receipt.input_id}};
}

nlohmann::json Server::HandleTurnStart(const std::string& thread_id, const std::string& text,
                                       const std::vector<nlohmann::json>& images,
                                       std::string& out_error_code,
                                       const std::string& client_operation_id) {
    // 兼容直驱(单测与阶段 1 的口径):受理 + 等工作线程收尾,返回
    // turn/completed 的 params。协议路径(读线程)只调 AcceptTurnStart,
    // 立即回 turnId——这里给同步消费方留一条等完的路。
    const nlohmann::json accepted =
        AcceptTurnStart(thread_id, text, images, out_error_code, client_operation_id);
    if (!out_error_code.empty()) {
        return nlohmann::json();
    }
    if (accepted.value("duplicate", false)) {
        // 同键重发回原受理:没有新回合可等,原样交回(调用方按 duplicate
        // 与原 operationId/turnId 对账,不把它当新终态)。
        return accepted;
    }
    const std::shared_ptr<ThreadRecord> record = FindThread(thread_id);
    if (record == nullptr || !record->turn_worker.joinable()) {
        out_error_code = "回合工作线程没能立起";
        return nlohmann::json();
    }
    // This synchronous wait may time out without cancelling the operation.
    // The owning Server retains the joinable worker and its busy fence.
    if (WaitForTurnCompletion(*record, options_.interrupt_hard_deadline_ms)) {
        record->turn_worker.join();
        return record->last_completed;
    }
    Diagnose("同步等候回合超时,工作线程仍由服务持有: " + thread_id + " " + record->turn_id);
    out_error_code = "hard_deadline";
    return nlohmann::json();
}

// 整回合驱动:在工作线程跑。审批/ask_user 悬停期间读线程照常收前端的
// 答复(HandleInteractionResponse)与打断(HandleTurnInterrupt);悬停的
// future 靠 promise 被读线程唤醒,事件泵不堵。
void Server::RunTurnToCompletion(const std::shared_ptr<ThreadRecord>& record, const std::string& thread_id,
                                 const std::string& turn_id,
                                 std::optional<runtime::SessionService::QueuedInput> queued_input) {
    EmitEventSafe(kEventTurnStarted, MakeTurnStartedParams(thread_id, turn_id));

    // 用户消息:服务层接纳过的输入(AppServer 接 v3 第一棒)——text +
    // 图片(images 字段名与 api::ImageBlock 对齐,阶段 3 冻结;折算在
    // 接纳口完成,与本处旧内联转换逐字段同源)。图片原样入 history——
    // 下一轮、重放、会话恢复都带得上。
    runtime::SessionService::QueuedInput input =
        queued_input.value_or(runtime::SessionService::QueuedInput{});
    api::Message user_message;
    user_message.role = api::Role::User;
    // 入站用户文本:JSON parse 不校验 UTF-8,前端/代理可能带进坏串,
    // 进 history 前洗掉。
    user_message.content.push_back(api::TextBlock{platform::SanitizeExternalText(input.text)});
    for (const api::ImageBlock& block : input.images) {
        user_message.content.push_back(block);
    }

    // 事件账:P9 起条目 id 与事件序号都从 runtime::ProcessIdAuthority 发
    // (id_authority.hpp 的"只此一家"),旧 next_item_seq 回合内计数拆掉。
    // 本轮操作号留底(P1:终态账行按它对账;空 = 防御路径没经接纳)。
    const std::string operation_id = input.operation_id;
    nlohmann::json completed_params;
    bool hook_turn_succeeded = false;
    std::string hook_assistant_text;
    const auto publish_completion = [this, &record](const nlohmann::json& params) {
        // Publishing a terminal frame lets the client submit its next turn.
        // Commit the snapshot and release admission first. AcceptTurnStart
        // still joins this worker before launching the next one.
        record->last_completed = params;
        MarkTurnFinished(*record);
        EmitEventSafe(kEventTurnCompleted, params);
    };
    {
        // 工业化多协议接入单 P1(G02):backend/注册表/Agent 档案从本场
        // 会话材料(SessionAssembly)取——thread/start 装配一次,同场多轮
        // 复用,不再每轮重建注册表把旧 Tool 指针留给后台任务(冻结合同
        // §7 RuntimeBundle)。缺材料 = 防御路径(thread/start 必装配,老
        // 直驱单测在构造器兜的默认装配工厂也走同一口):显式空表,不崩。
        if (record->assembly == nullptr) {
            SessionAssemblyRequest fallback;
            fallback.cwd_utf8 = record->cwd;
            fallback.backend_factory = backend_factory_;
            fallback.registry_factory = registry_factory_;
            fallback.system_prompt = kAppServerDefaultSystemPrompt;
            fallback.max_steps_per_turn = options_.max_steps_per_turn;
            SessionAssemblyResult assembled = AssembleSession(std::move(fallback));
            record->assembly = std::move(assembled.assembly);
            if (record->assembly == nullptr) {
                // 装配兜底也失败(工厂缺失一类):回合按错误收口,不空跑。
                record->interactions->CancelPending();
                completed_params = MakeTurnCompletedParams(
                    thread_id, turn_id, kTurnStatusError, "会话运行材料缺失: " + assembled.error,
                    nlohmann::json(), 0, /*final_message_refs=*/{}, /*usage_reported=*/false,
                    /*result_envelope_persisted=*/false);
                publish_completion(completed_params);
                return;
            }
        }
        // Keep the actual ContextManager across turns. On process/session
        // recovery, seed it once from the existing V3 resume projection; do not
        // mistake a populated trajectory ledger for model-visible history.
        {
            std::lock_guard<std::mutex> elock(record->execution_init_mutex);
            if (record->session_service->execution() == nullptr) {
                // An explicit per-session assembly profile wins. Legacy injected
                // factories have no Config input, so use the host's supplied model.
                if (record->assembly->agent_profile.request.model.empty()) {
                    record->assembly->agent_profile.request.model = options_.session_model;
                }
                // 会话级 prompt_cache_key:取该线程的轨迹场 id,同线程多轮恒定。
                if (record->session_service != nullptr && record->session_service->trajectory() != nullptr &&
                    !record->assembly->agent_profile.prompt_cache_key_provider) {
                    record->assembly->agent_profile.prompt_cache_key_provider =
                        [key = "lubancode-" + record->session_service->trajectory()->session_id()]() { return key; };
                }
                try {
                    std::optional<std::vector<api::Message>> restored_history;
                    auto* trajectory = record->session_service->trajectory();
                    if (trajectory != nullptr && trajectory->resumed_at_launch()) {
                        restored_history = trajectory->LaunchResumeHistory();
                    }
                    record->session_service->InitializeExecution(std::move(record->assembly->resources),
                        std::move(record->assembly->agent_profile), std::move(restored_history));
                    // The consuming boundary clears template callbacks/resolver on
                    // success or failure, while retaining model metadata for turns.
                } catch (const std::exception& error) {
                    // Initialization can race a stop request. Never publish a new
                    // execution into a stopping session or escape its worker thread.
                    const std::string status = record->interrupt_requested.load()
                        ? std::string(kTurnStatusInterrupted) : std::string(kTurnStatusError);
                    record->stop_requested.store(true);
                    bool persisted = true;
                    if (!operation_id.empty()) {
                        persisted = record->session_service->RecordTurnFinal(
                            {operation_id, turn_id, status, {}, false});
                    }
                    completed_params = MakeTurnCompletedParams(thread_id, turn_id, status, error.what(),
                        nlohmann::json(), 0, {}, false, persisted);
                    record->interactions->CancelPending();
                    publish_completion(completed_params);
                    return;
                }
            }
        }
        auto& execution = *record->session_service->execution();
        tools::ToolRegistry& registry = execution.resources().registry();
        agent::Agent& loop = execution.agent();

        // Sync live model, reasoning effort, catalog dialect, and context window
        std::string model_override;
        std::optional<std::string> effort_override;
        {
            std::lock_guard<std::mutex> plock(record->policy_mutex);
            model_override = record->model_override;
            effort_override = record->reasoning_effort_override;
        }
        std::string effective_provider = options_.session_provider;
        std::string effective_wire = options_.session_wire;
        if (options_.live_turn_policy) {
            const ServerOptions::LiveTurnPolicy live =
                options_.live_turn_policy(model_override, effort_override);
            if (!live.provider.empty()) {
                effective_provider = live.provider;
            }
            if (!live.wire.empty()) {
                effective_wire = live.wire;
            }
            api::RequestProfile req = loop.request_profile();
            if (!live.model.empty()) {
                req.model = live.model;
            }
            req.reasoning_effort = live.reasoning_effort;
            req.reasoning = live.reasoning;
            loop.SetRequestProfile(std::move(req));
            loop.SetModelInstructions(live.model_instructions);
            if (live.context_window_tokens > 0) {
                loop.SetContextWindowTokens(live.context_window_tokens);
            }
        } else if (!model_override.empty() || effort_override.has_value()) {
            api::RequestProfile req = loop.request_profile();
            if (!model_override.empty()) {
                req.model = model_override;
            }
            if (effort_override.has_value()) {
                req.reasoning_effort = *effort_override;
            }
            loop.SetRequestProfile(std::move(req));
        }

        const auto resolve_effective_approval_mode = [this, record]() -> lubancode::ApprovalMode {
            {
                std::lock_guard<std::mutex> plock(record->policy_mutex);
                if (record->approval_mode_override.has_value()) {
                    return *record->approval_mode_override;
                }
            }
            if (options_.live_turn_policy) {
                return options_.live_turn_policy(std::string(), std::nullopt).approval_mode;
            }
            return options_.permission_mode;
        };

        // ---- 事件流(骨架拆解批二:整装切到 TurnEventAdapter) ----
        // 旧路在本地手拼 text/thinking 懒起条、open_tools 对账、收口补账,
        // 与适配器各养一份;现在显示回调全从适配器出,协议形状由
        // ProtocolBridgeSink 对译(id 照旧 ProcessIdAuthority 发,turn_id 用
        // AcceptTurnStart 发的那枚,行为与旧路逐事件对得上)。
        std::vector<api::UsageReport> usage_reports;
        ProtocolBridgeSink bridge(
            [this](std::string_view method, const nlohmann::json& params) {
                EmitEventSafe(method, params);
            },
            usage_reports);
        runtime::TurnEventAdapter turn_events(thread_id, runtime::ProcessIdAuthority());
        turn_events.Attach([&bridge](const runtime::ServerEvent& event) { bridge.Emit(event); });
        turn_events.Start(turn_id);
        // 批二余款:显示出水直连适配器(唯一出水口);控制口(审批)收在
        // TurnWiring,协议形状与旧手拼回调逐事件对得上。
        agent::TurnWiring wiring;
        wiring.events = &turn_events;
        wiring.turn_id = turn_id;
        // token 估算校准(token 估算校准单):app-server 会话与终端主会话
        // 共用进程级校准器,同一只 (provider,model) 桶。
        wiring.token_calibrator = &agent::DefaultTokenCalibrator();
        // 接线(批四·病十二):压力钩进 AgentWiring。
        agent::AgentWiring loop_wiring;
        loop_wiring.on_context_pressure = [this, &thread_id, &turn_id](
                                              const agent::ContextPressure& pressure) {
            // 上下文压力通报四相明确投影；最终预检不得冒充 hard trim,
            // provider 超窗(SendOverflow,T12-D)不冒充预检。
            nlohmann::json context;
            if (pressure.phase == agent::ContextPressure::Phase::PreRequest) {
                context["phase"] = "pre_request";
            } else if (pressure.phase == agent::ContextPressure::Phase::AfterHardTrim) {
                context["phase"] = "after_hard_trim";
            } else if (pressure.phase == agent::ContextPressure::Phase::SendOverflow) {
                context["phase"] = "send_overflow";
            } else {
                context["phase"] = "preflight_exceeded";
            }
            context["projectedTokens"] = pressure.projected_tokens;
            context["windowTokens"] = pressure.window_tokens;
            context["usedTokens"] = pressure.projected_tokens;
            context["limitTokens"] = pressure.window_tokens;
            context["ratio"] = pressure.window_tokens > 0
                                   ? static_cast<double>(pressure.projected_tokens) /
                                         static_cast<double>(pressure.window_tokens)
                                   : 0.0;
            context["projectedOverflow"] = pressure.projected_overflow;
            context["hardTruncatedResults"] = pressure.hard_truncated_results;
            if (pressure.phase == agent::ContextPressure::Phase::PreflightExceeded) {
                context["estimatedInputTokens"] = pressure.estimated_input_tokens;
                context["reservedOutputTokens"] = pressure.reserved_output_tokens;
                context["protocolHeadroomTokens"] = pressure.protocol_headroom_tokens;
                context["reserveClamped"] = pressure.reserve_clamped;
            }
            EmitEventSafe(kEventTurnContext,
                                   MakeTurnContextParams(thread_id, turn_id, std::move(context)));
        };
        std::optional<runtime::ToolTraceHub> trajectory_hub;
        std::unique_ptr<runtime::TrajectoryTurnBridge> trajectory_bridge;
        runtime::ScopedTurnBindings turn_bindings(loop);
        // Construct after the borrowed owners, before the first callback is
        // installed. Both normal return and exception unwind clear references
        // before those owners die; AskUser's handler must not retain record.
        struct ScopedToolTurnBindings {
            tools::AskUserTool* ask_user = nullptr;
            tools::AgentTool* agent_tool = nullptr;
            ~ScopedToolTurnBindings() {
                if (ask_user != nullptr) ask_user->SetHandler({});
                if (agent_tool != nullptr) agent_tool->SetHooks({});
            }
        } borrowed;
        loop.SetWiring(std::move(loop_wiring));

        // ---- 审批接线(阶段 2 核心) ----
        // needs_confirm 的工具:先查会话级放行账(acceptForSession 记过
        // 的免问),没放行就发 permission/request 反向请求,悬停等前端
        // 答复。悬停期间:
        //   - 读线程 HandleInteractionResponse 把答复 resolve 进 promise;
        //   - turn/interrupt 置旗 + CancelPending,future 按 cancel 醒;
        //   - 超时(选项给了时限)按"没人可答"悬空收口,不冒充用户拒绝。
        wiring.on_permission_evaluate =
            [this, record, resolve_effective_approval_mode](
                const std::string&, const std::string& name, tools::ApprovalClass approval_class,
                const nlohmann::json& input, const runtime::ToolHookDecision& pre) {
                runtime::PermissionContext context;
                context.mode = resolve_effective_approval_mode();
                context.auto_confirm = options_.auto_confirm;
                std::set<std::string> session_allowed;
                if (record->interactions->IsSessionAllowed(name)) {
                    session_allowed.insert(name);
                }
                context.always_allowed = &session_allowed;
                return runtime::EvaluatePermission(context, pre, approval_class, name, input);
            };
        wiring.on_tool_confirm_async =
            [this, record, turn_id, resolve_effective_approval_mode](
                const runtime::ApprovalRequest& request)
            -> std::shared_ptr<runtime::InteractionFuture> {
                // 会话级放行或 YOLO 全自动:免问直接放。
                if (record->interactions->IsSessionAllowed(request.tool_name) ||
                    resolve_effective_approval_mode() == lubancode::ApprovalMode::Yolo ||
                    options_.auto_confirm) {
                    runtime::ApprovalResponse accepted;
                    accepted.decision = runtime::InteractionDecision::Accept;
                    return std::make_shared<ReadyApprovalFuture>(std::move(accepted));
                }
                auto future = std::static_pointer_cast<PendingFuture>(record->interactions->AskApproval(
                    request, turn_id,
                    [this](std::string_view method, const nlohmann::json& params) {
                        // must_keep:审批丢了客户端不知道要答。EmitEvent
                        // 统一盖 seq + 兜溢出通报。
                        EmitEventSafe(method, params);
                    }));
                if (options_.approval_timeout_ms > 0) {
                    // 限时悬停:超时按悬空收口,悬停不偷跑。
                    future->SetTimeout(std::chrono::milliseconds(options_.approval_timeout_ms));
                }
                // 打断旗轮询贴在 future 上:CancelPending 收 promise 唤醒
                // Wait;旗先置位而 promise 未收(窗口极窄)由 future 的
                // 轮询兜底。
                future->WatchInterrupt(&record->interrupt_requested);
                return future;
            };
        // 悬空收口的拒绝文案:写明真因,不冒充用户拒绝(P2 工人接线
        // 注意 3)。interrupt 旗置位 = 打断;否则是超时/断线。
        wiring.on_tool_denial_text = [&record](const std::string& /*tool_use_id*/, const std::string& name) {
            if (record->interrupt_requested.load()) {
                return "回合被 turn/interrupt 打断," + name + " 的审批按取消收口,未执行。";
            }
            return "审批悬停超时(前端未在时限内答复)," + name + " 按取消收口,未执行。";
        };
        // 同步回落路不设:app-server 一律走 async(没有终端可问)。

        // ---- ask_user 接线(user/ask 反向请求,同一套悬起机制) ----
        // 工具表的 ask_user 工具(装配时注入的)经 SetHandler 换成悬起
        // 版:每题发一枚 user/ask,等前端 answers。
        if (tools::Tool* raw_ask = registry.Find("ask_user"); raw_ask != nullptr) {
            if (auto* ask_tool = dynamic_cast<tools::AskUserTool*>(raw_ask); ask_tool != nullptr) {
                borrowed.ask_user = ask_tool;
                ask_tool->SetHandler([this, record, turn_id](const tools::AskUserQuestion& question)
                                         -> std::expected<tools::AskUserResponse, std::string> {
                    runtime::QuestionRequest request;
                    request.header = question.header;
                    request.question = question.question;
                    request.multi_select = question.multi_select;
                    for (const tools::AskUserOption& option : question.options) {
                        request.options.push_back(runtime::QuestionOption{option.label, option.description});
                    }
                    auto future = record->interactions->AskQuestion(
                        request, turn_id,
                        [this](std::string_view method, const nlohmann::json& params) {
                            EmitEventSafe(method, params);
                        });
                    if (options_.approval_timeout_ms > 0) {
                        future->SetTimeout(std::chrono::milliseconds(options_.approval_timeout_ms));
                    }
                    future->WatchInterrupt(&record->interrupt_requested);
                    const std::optional<runtime::QuestionResponse> answer = future->WaitQuestion();
                    if (!answer.has_value()) {
                        // 悬空收口:打断/超时/断线。真因文案。
                        if (record->interrupt_requested.load()) {
                            return std::unexpected("回合被 turn/interrupt 打断,提问按取消收口");
                        }
                        return std::unexpected("提问悬停超时(前端未在时限内答复),按取消收口");
                    }
                    if (!answer->error.empty()) {
                        return std::unexpected(answer->error);
                    }
                    if (answer->answers.empty()) {
                        return std::unexpected("用户没有选择答案");
                    }
                    return tools::AskUserResponse::Answered(answer->answers);
                });
            }
        }

        // ---- 跑 ----
        // P0-2 轨迹:flag 开的 thread 接同一口——hub(工具栅栏 + 落盘关口)
        // 与轮次边界桥都挂上,与终端 RunTurn 同一形状(§15.5 app-server
        // 走同一 TrajectorySink)。flag 关不建 hub,app-server 行为零变。
        runtime::TrajectorySessionLedger* trajectory_ledger =
            record->session_service != nullptr ? record->session_service->trajectory() : nullptr;
        if (trajectory_ledger != nullptr) {
            // §八:provider 填真值(cli_app 折 BoundProviderName;空 = 注入
            // 路,账面照旧);连接快照三件(脱敏端点/密钥引用/配置版本)是
            // 进程级冻结件,经 identity 递给请求账,见 identity 注释。
            runtime::TrajectoryTurnBridge::Identity identity{effective_provider, effective_wire,
                                                             "app_server"};
            identity.connection = options_.connection_snapshot.is_object() &&
                                          !options_.connection_snapshot.empty()
                                      ? options_.connection_snapshot
                                      : nlohmann::json();
            trajectory_bridge = trajectory_ledger->NewTurnBridge(std::move(identity));
            if (trajectory_bridge != nullptr) {
                trajectory_hub.emplace(record->session_service->runtime()->ids());
                runtime::ScopedTurnBindings::Bindings bindings;
                bindings.hub = &*trajectory_hub;
                bindings.trajectory = trajectory_bridge.get();
                bindings.thread_id = thread_id;
                bindings.turn_id = turn_id;
                // 异步工具 P2(AppServer/Detached 面接线):会话级异步运行时
                // 挂进 SessionService 的 SessionRuntime(零策略 dormant,行为
                // 与从前一字不差);每轮钉桥 + 闸门/规划进 wiring。Detached 面
                // 的 job 跨连接存活由协调器的持久账保证(重启恢复走
                // RestoreFromLedger,P4 接 resume 调度)。
                if (runtime::AttachDefaultAsyncToolRuntime(*record->session_service->runtime(),
                                                           effective_wire)) {
                    runtime::AsyncToolRuntime* async_runtime =
                        record->session_service->runtime()->async_tool_runtime();
                    if (async_runtime != nullptr) {
                        bindings.async_runtime = async_runtime;
                        async_runtime->NoteModelIdentity(effective_provider,
                                                        loop.request_profile().model);
                    }
                }
                turn_bindings.Bind(wiring, std::move(bindings));
                trajectory_bridge->BeginTurn(turn_id, "external_user");
                trajectory_bridge->RecordInput(user_message);
            }
        }
        // ---- agent(子代理)工具接线 ----
        if (tools::Tool* raw_agent = registry.Find("agent"); raw_agent != nullptr) {
            if (auto* agent_tool = dynamic_cast<tools::AgentTool*>(raw_agent); agent_tool != nullptr) {
                borrowed.agent_tool = agent_tool;
                agent::AgentProfile sub_base_profile;
                sub_base_profile.provider = effective_provider;
                sub_base_profile.request = loop.request_profile();
                sub_base_profile.runtime = loop.runtime_profile();
                agent_tool->SetAgentProfile(std::move(sub_base_profile));
                agent_tool->SetContextWindowTokens(loop.runtime_profile().context_window_tokens);
                tools::AgentTool::Hooks sub_hooks;
                sub_hooks.events = &turn_events;
                sub_hooks.cancel = &record->interrupt_requested;
                sub_hooks.on_permission_evaluate = wiring.on_permission_evaluate;
                sub_hooks.on_tool_confirm =
                    [confirm_async = wiring.on_tool_confirm_async, record](
                        const std::string& tool_use_id, const std::string& name,
                        const nlohmann::json& input) -> bool {
                    if (!confirm_async) {
                        return false;
                    }
                    runtime::ApprovalRequest req;
                    req.tool_use_id = tool_use_id;
                    req.tool_name = name;
                    req.input = input;
                    auto fut = confirm_async(req);
                    if (!fut) {
                        return false;
                    }
                    const auto resp = fut->WaitApproval();
                    if (!resp.has_value()) {
                        return false;
                    }
                    if (resp->decision == runtime::InteractionDecision::AcceptForSession) {
                        record->interactions->AllowForSession(name);
                    }
                    return resp->decision == runtime::InteractionDecision::Accept ||
                           resp->decision == runtime::InteractionDecision::AcceptForSession;
                };
                if (trajectory_hub.has_value()) {
                    runtime::ToolTraceHub* hub = &*trajectory_hub;
                    sub_hooks.on_tool_trace = [hub](const agent::ToolTraceEvent& ev) {
                        hub->OnTrace(ev);
                    };
                    sub_hooks.parent_execution_id_getter = [hub]() {
                        return hub->current_agent_execution();
                    };
                    if (trajectory_ledger != nullptr && trajectory_bridge != nullptr) {
                        runtime::TrajectoryTurnBridge* main_bridge = trajectory_bridge.get();
                        sub_hooks.trajectory_spawn =
                            [trajectory_ledger, hub, main_bridge](
                                const std::string& task_label, const std::string& parent_run_id,
                                runtime::SubagentSpawnFailure* failure_out,
                                runtime::SubagentDispatchMode mode)
                            -> std::unique_ptr<runtime::TrajectorySubagentBridge> {
                            const std::string parent_call_id = hub->current_agent_call_id();
                            auto child = trajectory_ledger->SpawnSubagent(
                                parent_call_id, task_label, parent_run_id);
                            if (!child.has_value()) {
                                trajectory_ledger->NoteSubagentStartFailed(
                                    child.error(), parent_run_id, parent_call_id,
                                    main_bridge->current_turn_id());
                                if (failure_out != nullptr) {
                                    *failure_out = child.error();
                                }
                                return nullptr;
                            }
                            if (parent_run_id.empty() &&
                                mode == runtime::SubagentDispatchMode::Foreground &&
                                main_bridge->ManagesToolResultPreviews()) {
                                auto attached = main_bridge->AttachChildRun(
                                    parent_call_id, (*child)->run_id(), (*child)->ParentSpawn());
                                if (!attached) {
                                    runtime::SubagentSpawnFailure failure;
                                    failure.stage = "attach_parent";
                                    failure.error_code = attached.error();
                                    failure.detail = "父轮绑定未确认，孩子没有开跑";
                                    failure.reserved_run_id = (*child)->run_id();
                                    failure.cleanup_receipt = (*child)->Finish(
                                        runtime::SubagentExecutionOutcome::StartupRejected,
                                        attached.error());
                                    trajectory_ledger->NoteSubagentStartFailed(
                                        failure, parent_run_id, parent_call_id,
                                        main_bridge->current_turn_id());
                                    if (failure_out != nullptr) {
                                        *failure_out = std::move(failure);
                                    }
                                    return nullptr;
                                }
                            } else if (parent_run_id.empty() && !parent_call_id.empty() &&
                                       !main_bridge->ManagesToolResultPreviews()) {
                                (void)main_bridge->AttachChildRun(parent_call_id,
                                                                  (*child)->run_id());
                            }
                            return std::move(*child);
                        };
                        sub_hooks.trajectory_child_finished =
                            [child_reg = main_bridge->child_terminal_registry()](
                                const runtime::SubagentTerminalReceipt& receipt) {
                                child_reg->Store(receipt);
                            };
                    }
                }
                agent_tool->SetHooks(std::move(sub_hooks));
            }
        }

        // 可选回合前钩子(伴侣模式刷新人设与每轮动态上下文;缺省空无副作用)。
        if (options_.before_turn_hook) {
            try {
                options_.before_turn_hook(thread_id, record->cwd, input.text, loop);
            } catch (...) {
                // 钩子异常不拦主回合。
            }
        }
        // 图片走 Message 入口(与字符串入口同义,图片原样入 history)。
        // Persistent 模式(会话控制三原语单 §三/§7.3):走 DriveTurn + PersistentStopGate,
        // 在同一 canonical turn 内拦截未完成 todo / 写后未验证的早停并把宿主合成续跑行落 V3 链。
        const bool persistent_mode =
            record->session_service != nullptr && record->session_service->runtime() != nullptr &&
            record->session_service->runtime()->collaboration_mode() ==
                runtime::CollaborationMode::Persistent;
        std::expected<agent::RunOutcome, std::string> outcome;
        if (persistent_mode) {
            std::shared_ptr<tools::TodoListState> todo_state;
            if (tools::Tool* raw_todo = registry.Find("todo_write"); raw_todo != nullptr) {
                if (auto* todo_tool = dynamic_cast<tools::TodoWriteTool*>(raw_todo);
                    todo_tool != nullptr) {
                    todo_state = todo_tool->state();
                }
            }
            agent::PersistentGateOptions gate_opts;
            gate_opts.agent = &loop;
            gate_opts.todo_state = std::move(todo_state);
            gate_opts.history_turn_start = loop.history().size();
            gate_opts.max_nudges = agent::kDefaultMaxPersistentNudgesPerTurn;
            gate_opts.chinese = true;
            gate_opts.on_nudge = [trajectory_ledger](int /*nudge_index*/,
                                                     agent::PersistentGateReason /*reason*/,
                                                     const std::string& prompt) {
                if (trajectory_ledger != nullptr) {
                    (void)trajectory_ledger->RecordSyntheticTurnUserMessage(prompt);
                }
            };
            agent::DriveOptions drive_opts;
            drive_opts.cancel = &record->interrupt_requested;
            drive_opts.continuation =
                agent::BuildPersistentContinuationSource(std::move(gate_opts));
            const agent::DriveReport drive =
                agent::DriveTurn(loop, wiring, std::move(user_message), drive_opts);
            if (!drive.ok) {
                outcome = std::unexpected(drive.error);
            } else {
                agent::RunOutcome merged;
                merged.cancelled = drive.cancelled;
                merged.hit_step_limit = drive.hit_step_limit;
                merged.stop_reason = drive.stop_reason;
                merged.steps_used = drive.steps_used;
                if (drive.final_round.has_value()) {
                    merged.length_empty_output = drive.final_round->length_empty_output;
                    merged.output_budget = drive.final_round->output_budget;
                }
                outcome = std::move(merged);
            }
        } else {
            outcome = loop.Run(user_message, wiring, &record->interrupt_requested);
        }
        if (trajectory_bridge != nullptr) {
            trajectory_bridge->EndTurn(outcome.has_value(), outcome.has_value() && outcome->cancelled,
                                       outcome.has_value() ? std::string() : outcome.error());
        }
        hook_turn_succeeded = outcome.has_value() && !outcome->cancelled;
        if (options_.after_turn_hook) {
            const auto& hist = loop.history();
            for (auto it = hist.rbegin(); it != hist.rend(); ++it) {
                if (it->role != api::Role::Assistant) continue;
                for (const auto& block : it->content) {
                    if (const auto* text_block = std::get_if<api::TextBlock>(&block)) {
                        if (!hook_assistant_text.empty()) {
                            hook_assistant_text.push_back('\n');
                        }
                        hook_assistant_text += text_block->text;
                    }
                }
                if (!hook_assistant_text.empty()) break;
            }
        }
        turn_bindings.Reset();
        // 事件流收口:没收尾的条目(正文/思考/没终态的工具)由适配器统一
        // 按 Cancelled 补账——条目不悬空,前端好对账;终态分型随本地账。
        turn_events.Finish(!outcome.has_value() ? runtime::Outcome::Failed
                          : outcome->cancelled  ? runtime::Outcome::Cancelled
                                                : runtime::Outcome::Succeeded,
                           !outcome.has_value() ? outcome.error() : std::string());

        // acceptForSession 的放行记账在答复侧(HandleInteractionResponse)
        // 落,这里只收终态。
        std::string status;
        std::string error_message;
        if (!outcome.has_value()) {
            status = std::string(kTurnStatusError);
            error_message = outcome.error();
        } else if (record->interrupt_requested.load() && outcome->cancelled) {
            // 打断收场:interrupted 终态(单子口径:turn/interrupt 发
            // interrupted,ESC 语义的 cancelled 留给内部收线)。
            status = std::string(kTurnStatusInterrupted);
        } else if (outcome->cancelled) {
            status = std::string(kTurnStatusCancelled);
        } else {
            status = std::string(kTurnStatusSuccess);
        }
        const int steps_used = outcome.has_value() ? outcome->steps_used : 0;
        // ResultEnvelope 侧材料(工业化多协议接入单 P1,§12.3):最终消息
        // 引用由运行时选定(最近一条 assistant 文本条目),不把全部文本
        // 拼当答案;usage 缺报不默认零(usageReported=false 时 Make*
        // 省略 usage 字段)。
        std::vector<std::string> final_message_refs;
        if (!turn_events.last_text_item_id().empty()) {
            final_message_refs.push_back(turn_events.last_text_item_id());
        }
        const bool usage_reported = !usage_reports.empty();
        completed_params =
            MakeTurnCompletedParams(thread_id, turn_id, status, error_message,
                                    UsageToJson(SumUsage(usage_reports)), steps_used,
                                    final_message_refs, usage_reported,
                                    /*result_envelope_persisted=*/true);

        // 终态事实先提交,再通知订阅者(§12.3):operation.final 行按
        // PowerLoss 档落稳才发 turn/completed。落不稳不谎称"结果已可靠
        // 保存"——事件里如实标注 resultEnvelopePersisted=false。
        bool envelope_persisted = true;
        if (record->session_service != nullptr && !operation_id.empty()) {
            runtime::SessionService::TurnFinalRecord final_record;
            final_record.operation_id = operation_id;
            final_record.turn_id = turn_id;
            final_record.execution_status = status;
            final_record.final_message_refs = final_message_refs;
            final_record.usage_reported = usage_reported;
            envelope_persisted = record->session_service->RecordTurnFinal(final_record);
        }
        if (!envelope_persisted) {
            completed_params["resultEnvelopePersisted"] = false;
            Diagnose("回合终态账行落不稳,事件如实标注(resultEnvelopePersisted=false): " + turn_id);
        }
    }

    // 回合收口:清掉这一轮残留的悬起请求(理论到不了这——审批都是同步
    // Wait 的;防御:中断路径上 future 撤了 promise 没收的,这里兜底)。
    record->interactions->CancelPending();
    publish_completion(completed_params);
    if (options_.after_turn_hook) {
        try {
            options_.after_turn_hook(thread_id, record->cwd, turn_id, input.text,
                                     hook_assistant_text, hook_turn_succeeded);
        } catch (...) {
            // 钩子异常不炸回合线程。
        }
    }
}

nlohmann::json Server::HandleTurnInterrupt(const std::string& thread_id, const std::string& turn_id,
                                           std::string& out_error_code) {
    std::lock_guard<std::recursive_mutex> dispatch_lock(rpc_dispatch_mutex_);
    out_error_code.clear();
    const std::shared_ptr<ThreadRecord> record = FindThread(thread_id);
    if (record == nullptr) {
        out_error_code = "不认识的 threadId: " + thread_id;
        return nlohmann::json();
    }
    if (!record->turn_running.load()) {
        out_error_code = "stale"; // 回合不在跑:迟到打断,不受理
        return nlohmann::json();
    }
    if (!turn_id.empty() && turn_id != record->turn_id) {
        out_error_code = "stale"; // 点名了别的回合:旧账不追
        return nlohmann::json();
    }
    record->interrupt_requested.store(true);
    record->interrupted_turn = record->turn_id;
    // 审批悬停立即醒:pending 全按 cancel 收口(文案由 denial_text 写
    // "被 turn/interrupt 打断")。回合驱动在流式/工具边界看旗收场,终态
    // turn/completed(status=interrupted)照发。
    record->interactions->CancelPending();
    Diagnose("turn/interrupt 受理: " + thread_id + " " + record->turn_id);
    return nlohmann::json{{"threadId", thread_id}, {"turnId", record->turn_id}, {"accepted", true}};
}

nlohmann::json Server::HandleOperationRead(const std::string& thread_id,
                                           const std::string& client_operation_id,
                                           const std::string& operation_id,
                                           std::string& out_error_code) {
    std::lock_guard<std::recursive_mutex> dispatch_lock(rpc_dispatch_mutex_);
    out_error_code.clear();
    // 应用Worker接入单 P3(GAP-06/07):按操作身份查受理—终态的只读口。
    // 源定位与 thread/read、trace/query 同一条路:活 thread 从账本,冷
    // thread 经 workspaces 索引跨 workspace 找。零副作用:不开写柄、不
    // 入队、不起回合、不触发模型——查询不能变成续跑(§9.1)。
    std::filesystem::path session_dir;
    std::shared_ptr<ThreadRecord> live;
    {
        std::lock_guard<std::mutex> lock(threads_mutex_);
        const auto it = threads_.find(thread_id);
        if (it != threads_.end() && it->second->session_service != nullptr &&
            it->second->session_service->trajectory() != nullptr) {
            session_dir = it->second->session_service->trajectory()->session_dir();
            live = it->second;
        }
    }
    if (session_dir.empty() && !workspaces_dir_.empty()) {
        trajectory::SessionIndexQuery index_query;
        index_query.all_workspaces = true;
        const auto page =
            trajectory::QueryWorkspaceSessions(tools::Utf8ToPath(workspaces_dir_), index_query);
        for (const auto& summary : page.entries) {
            if (summary.session_id == thread_id) {
                session_dir = tools::Utf8ToPath(summary.session_dir);
                break;
            }
        }
    }
    if (session_dir.empty()) {
        out_error_code = "没有会话账(纯内存 thread 或未配置 workspaces 根)";
        return nlohmann::json();
    }

    // 台账读投影(纯读;活场并发追加的半截尾行由读侧跳过,下次读全)。
    const std::vector<runtime::SessionService::OperationFact> facts =
        runtime::SessionService::ReadOperationFacts(session_dir);

    // 定位 accepted 行:给了 operationId 按号直配,否则按 clientOperationId
    //(先到先得)。双键都给而键不一致 = 两枚身份指向不同操作,按账面
    // 事实报错,不猜哪枚为准。
    const runtime::SessionService::OperationFact* accepted = nullptr;
    for (const auto& fact : facts) {
        if (fact.kind != "operation.accepted") {
            continue;
        }
        const bool id_match = !operation_id.empty() && fact.operation_id == operation_id;
        const bool key_match =
            !client_operation_id.empty() && fact.client_operation_id == client_operation_id;
        if (id_match || key_match) {
            accepted = &fact;
            break;
        }
    }
    if (accepted != nullptr && !client_operation_id.empty() &&
        accepted->client_operation_id != client_operation_id) {
        out_error_code = "operation_id_mismatch(键与号指向不同操作)";
        return nlohmann::json();
    }

    nlohmann::json gaps = nlohmann::json::array();
    nlohmann::json result{{"threadId", thread_id},
                          {"sessionId", session_dir.filename().generic_string()},
                          {"gaps", gaps}};
    if (accepted == nullptr) {
        // 查无此操作不是错误:状态如实交代(客户端 typo/键记错自己核)。
        result["status"] = "not_found";
        result["gaps"].push_back("operation_not_found:本场账上没有这枚操作");
        return result;
    }

    result["operationId"] = accepted->operation_id;
    result["inputId"] = accepted->input_id;
    if (!accepted->client_operation_id.empty()) {
        result["clientOperationId"] = accepted->client_operation_id;
    }
    if (accepted->received_at_ms > 0) {
        result["receivedAtMs"] = accepted->received_at_ms;
    }

    // 派发与终态对账(同行散落三类,按 operationId 归并)。
    const runtime::SessionService::OperationFact* dispatched = nullptr;
    const runtime::SessionService::OperationFact* final_fact = nullptr;
    for (const auto& fact : facts) {
        if (fact.operation_id != accepted->operation_id) {
            continue;
        }
        if (fact.kind == "operation.dispatched" && dispatched == nullptr) {
            dispatched = &fact;
        } else if (fact.kind == "operation.final" && final_fact == nullptr) {
            final_fact = &fact;
        }
    }

    if (final_fact != nullptr) {
        // final 行在 = 终态事实已按 PowerLoss 档落稳(RecordTurnFinal 落
        // 不稳时行根本不在,不拿残存文本当正式终态——AW-16 口径)。
        result["status"] = "final";
        result["turnId"] = final_fact->turn_id;
        result["executionStatus"] = final_fact->execution_status;
        result["usageReported"] = final_fact->usage_reported;
        result["resultEnvelopePersisted"] = true;
        nlohmann::json refs = nlohmann::json::array();
        for (const std::string& ref : final_fact->final_message_refs) {
            refs.push_back(ref);
        }
        result["finalMessageRefs"] = std::move(refs);
        if (final_fact->finalized_at_ms > 0) {
            result["finalizedAtMs"] = final_fact->finalized_at_ms;
        }
        // 稳定正文(GAP-06):finalMessageRefs 是协议事件条目 id(进程内
        // 发号),跨进程取正文按 final 行的 turnId 从 v3 投影定位最终
        // assistant 文本——turnId 在受理发号、operation.final、v3 消息
        // 信封三处同源。只读投影,不改账、不重算。v2 场无投影,如实报
        // 缺口,不冒充。
        const auto v3_stream = runtime::FindV3HistoryStream(session_dir);
        if (!v3_stream.has_value()) {
            result["sourceFormat"] = "v2";
            result["gaps"].push_back(
                "v2_no_projection:旧账无 v3 投影,最终正文经 thread/read 旧史面查");
        } else if (final_fact->turn_id.empty()) {
            result["sourceFormat"] = "v3";
            result["gaps"].push_back("final_no_turn_id:终态行无 turnId,正文无从定位");
        } else {
            result["sourceFormat"] = "v3";
            const auto body = runtime::FindFinalAssistantText(*v3_stream, final_fact->turn_id);
            if (body.has_value()) {
                nlohmann::json entry{{"messageId", body->message_id},
                                     {"seq", body->seq},
                                     {"text", body->text},
                                     {"hidden", body->hidden}};
                if (!final_fact->final_message_refs.empty()) {
                    // ref 对事件流(item/*),messageId 对账——两个身份都给,
                    // 客户端两头都能对上。
                    entry["ref"] = final_fact->final_message_refs.front();
                }
                result["finalMessages"] = nlohmann::json::array({std::move(entry)});
            } else {
                result["gaps"].push_back(
                    "final_body_unavailable:账在写或验卷不过,正文稍后重查");
            }
        }
        return result;
    }

    if (dispatched != nullptr) {
        if (dispatched->dispatched_at_ms > 0) {
            result["dispatchedAtMs"] = dispatched->dispatched_at_ms;
        }
        // 已派发无终态:活场在跑(旗 + 操作号都对上)才报 running;
        // 其余(重启窗口/中断/卡死)一律 unknown——缺终态行不是"未执行",
        // 也不是"成功",客户端选择人工核对或显式恢复(§9.2,AW-14)。
        const bool running = live != nullptr && live->turn_running.load() &&
                             live->running_operation_id == accepted->operation_id;
        result["status"] = running ? "running" : "unknown";
        if (!running) {
            result["gaps"].push_back(
                "no_final_after_dispatch:已派发无终态(执行中断或进程重启),查询不触发执行");
        }
        return result;
    }

    // 受理未派发:排队中(重启后由账面重排,不丢意图)。
    result["status"] = "accepted";
    return result;
}

// goal/loop/plan 的 typed 命令执行体(goal 单合流批)。方法名 ->
// ClientCommandKind 的映射在这里;参数已由 schema 层查过,这里折
// ClientCommand 交 CommandService(执行体只有一份,终端与远端同吃)。
// 线程模型:读线程跑(与 turn 工作线程不并发碰 goal/loop 状态——turn
// 收口的续跑泵在终端那条线,app-server 的 goal 续跑属于会话泵线,本批
// 只接命令面,泵线另立)。
nlohmann::json Server::HandleTypedDomainCommand(const IncomingRequest& request, bool& out_error,
                                                std::string& out_error_code,
                                                std::string& out_error_message) {
    std::lock_guard<std::recursive_mutex> dispatch_lock(rpc_dispatch_mutex_);
    out_error = false;
    out_error_code.clear();
    out_error_message.clear();
    const std::string method = std::string(request.method);

    // 参数表分家:goal/loop/plan 三组各查各的。
    std::string thread_id;
    std::string text;
    std::string task_id;
    ParamsCheck base = CheckParamsIsObject(request.params, request.method);
    if (!base.ok) {
        out_error = true;
        out_error_code = "invalid_params";
        out_error_message = base.message;
        return nlohmann::json();
    }
    const bool is_goal = method.rfind("goal/", 0) == 0;
    const bool is_loop = method.rfind("loop/", 0) == 0;
    const bool is_plan = method.rfind("plan/", 0) == 0;
    if (is_goal) {
        base = CheckGoalMutationParams(request.params, request.method, thread_id, text);
    } else if (is_loop) {
        base = CheckLoopMutationParams(request.params, request.method, thread_id, task_id, text);
    } else if (is_plan) {
        base = CheckPlanMutationParams(request.params, request.method, thread_id);
    } else {
        out_error = true;
        out_error_code = "invalid_params";
        out_error_message = "不认识的域命令: " + method;
        return nlohmann::json();
    }
    if (!base.ok) {
        out_error = true;
        out_error_code = "invalid_params";
        out_error_message = base.message;
        return nlohmann::json();
    }

    const std::shared_ptr<ThreadRecord> record = FindThread(thread_id);
    if (record == nullptr) {
        out_error = true;
        out_error_code = "not_found";
        out_error_message = "不认识的 threadId: " + thread_id;
        return nlohmann::json();
    }

    // 协议方法名 -> ClientCommandKind(camelCase 参数 -> payload 字段)。
    runtime::ClientCommand command;
    command.thread_id = thread_id;
    command.text = text;
    command.value = task_id;
    if (method == std::string(kMethodGoalCreate)) {
        command.kind = runtime::ClientCommandKind::CreateGoal;
    } else if (method == std::string(kMethodGoalGet)) {
        command.kind = runtime::ClientCommandKind::GetGoal;
    } else if (method == std::string(kMethodGoalEdit)) {
        command.kind = runtime::ClientCommandKind::EditGoal;
        command.payload["expected_revision"] = request.params.value("expectedRevision", 0);
    } else if (method == std::string(kMethodGoalPause)) {
        command.kind = runtime::ClientCommandKind::PauseGoal;
    } else if (method == std::string(kMethodGoalResume)) {
        command.kind = runtime::ClientCommandKind::ResumeGoal;
        command.payload["expected_revision"] = request.params.value("expectedRevision", 0);
    } else if (method == std::string(kMethodGoalClear)) {
        command.kind = runtime::ClientCommandKind::ClearGoal;
        command.payload["confirm"] = request.params.value("confirm", false);
    } else if (method == std::string(kMethodLoopCreate)) {
        command.kind = runtime::ClientCommandKind::CreateLoopTask;
        command.payload["interval_ms"] = request.params.value("intervalMs", 0);
    } else if (method == std::string(kMethodLoopList)) {
        command.kind = runtime::ClientCommandKind::ListLoopTasks;
    } else if (method == std::string(kMethodLoopRead)) {
        command.kind = runtime::ClientCommandKind::ReadLoopTask;
    } else if (method == std::string(kMethodLoopPause)) {
        command.kind = runtime::ClientCommandKind::PauseLoopTask;
    } else if (method == std::string(kMethodLoopResume)) {
        command.kind = runtime::ClientCommandKind::ResumeLoopTask;
    } else if (method == std::string(kMethodLoopCancel)) {
        command.kind = runtime::ClientCommandKind::CancelLoopTask;
    } else if (method == std::string(kMethodLoopRunNow)) {
        command.kind = runtime::ClientCommandKind::RunLoopTaskNow;
    } else if (method == std::string(kMethodPlanSetMode)) {
        command.kind = runtime::ClientCommandKind::SetCollaborationMode;
        command.value = request.params.value("mode", std::string());
        command.payload["reason"] = request.params.value("reason", std::string("remote"));
        command.payload["permission_before_plan"] =
            request.params.value("permissionBeforePlan", std::string());
    } else if (method == std::string(kMethodPlanReview)) {
        command.kind = runtime::ClientCommandKind::ReviewPlan;
        command.payload["plan_id"] = request.params.value("planId", std::string());
        command.payload["plan_revision"] = request.params.value("planRevision", 0);
        command.payload["sha256"] = request.params.value("sha256", std::string());
        command.payload["decision"] = request.params.value("decision", std::string());
    } else if (method == std::string(kMethodPlanReopen)) {
        command.kind = runtime::ClientCommandKind::ReopenPlanReview;
    } else {
        out_error = true;
        out_error_code = "invalid_params";
        out_error_message = "不认识的域命令: " + method;
        return nlohmann::json();
    }

    // 执行:goal/loop/plan 交 SessionService(AppServer 接 v3 第一棒:
    // CommandService + 轨迹 command 包裹收进服务,与终端同一条路;实例按
    // thread 起,读线程单碰)。方法名透传做落账标签,轨迹 command 事件
    // 与旧实现逐字节同源。
    const auto now_ms = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }();
    const runtime::ClientReceipt receipt = record->session_service->ExecuteDomainCommand(
        method, command, record->goal_coordinator.get(), record->loop_scheduler.get(), record->cwd, now_ms);
    if (!receipt.accepted) {
        out_error = true;
        out_error_code = receipt.error_code;
        out_error_message = receipt.error_message;
        return nlohmann::json();
    }
    return receipt.payload;
}

InteractionResolution Server::HandleInteractionResponse(const IncomingResponse& response) {
    // requestId -> 哪场 thread:先扫各 thread 的悬起件(骨架期 thread 数
    // 少,线性可忍;TODO(seq/runtime P4)统一 id 后按 id 前缀直路由)。
    InteractionResolution result;
    result.error_code = runtime::kStaleRequestId;
    result.error_message = "没有在飞的请求配得上这条响应";
    {
        std::lock_guard<std::recursive_mutex> dispatch_lock(rpc_dispatch_mutex_);
        std::vector<std::shared_ptr<ThreadRecord>> records;
        {
            std::lock_guard<std::mutex> lock(threads_mutex_);
            for (const auto& [id, record] : threads_) {
                records.push_back(record);
            }
        }
        for (const std::shared_ptr<ThreadRecord>& record : records) {
            if (record->interactions->pending_count() == 0) {
                continue;
            }
            // 只有一场 thread 认领这条响应(其它场报 stale);认领成功即收。
            const InteractionResolution one = record->interactions->HandleIncomingResponse(response);
            if (one.ok || one.error_code == "invalid_params") {
                result = one;
                break;
            }
        }
    }
    if (result.ok) {
        std::string decision_str;
        if (result.kind == PendingInteraction::Kind::Approval) {
            switch (result.approval.decision) {
                case runtime::InteractionDecision::Accept:
                    decision_str = std::string(kDecisionAccept);
                    break;
                case runtime::InteractionDecision::AcceptForSession:
                    decision_str = std::string(kDecisionAcceptForSession);
                    break;
                case runtime::InteractionDecision::Decline:
                    decision_str = std::string(kDecisionDecline);
                    break;
                case runtime::InteractionDecision::Cancel:
                    decision_str = std::string(kDecisionCancel);
                    break;
            }
        } else {
            decision_str = result.question.error.empty() ? "answered" : "cancel";
        }
        EmitEventSafe("permission/resolved",
                      nlohmann::json{{"threadId", result.thread_id},
                                     {"requestId", result.request_id},
                                     {"kind", result.kind_name},
                                     {"decision", decision_str}});
    }
    return result;
}

nlohmann::json Server::GetActiveThreadsSnapshot() {
    std::lock_guard<std::recursive_mutex> dispatch_lock(rpc_dispatch_mutex_);
    std::vector<std::shared_ptr<ThreadRecord>> records;
    {
        std::lock_guard<std::mutex> lock(threads_mutex_);
        for (const auto& [id, record] : threads_) {
            (void)id;
            records.push_back(record);
        }
    }
    nlohmann::json threads_json = nlohmann::json::array();
    for (const std::shared_ptr<ThreadRecord>& record : records) {
        nlohmann::json pending_json = nlohmann::json::array();
        if (record->interactions != nullptr) {
            for (nlohmann::json& snap : record->interactions->ListPendingSnapshots()) {
                pending_json.push_back(std::move(snap));
            }
        }
        std::string model_ov;
        std::optional<std::string> effort_ov;
        std::optional<lubancode::ApprovalMode> approval_ov;
        {
            std::lock_guard<std::mutex> plock(record->policy_mutex);
            model_ov = record->model_override;
            effort_ov = record->reasoning_effort_override;
            approval_ov = record->approval_mode_override;
        }
        lubancode::ApprovalMode effective_approval = options_.permission_mode;
        if (approval_ov.has_value()) {
            effective_approval = *approval_ov;
        } else if (options_.live_turn_policy) {
            effective_approval = options_.live_turn_policy(std::string(), std::nullopt).approval_mode;
        }
        nlohmann::json entry{
            {"threadId", record->thread_id},
            {"cwd", record->cwd},
            {"turnRunning", record->turn_running.load()},
            {"turnId", record->turn_id},
            {"approvalMode", ApprovalModeMachineName(effective_approval)},
            {"pendingApprovals", std::move(pending_json)},
        };
        if (!model_ov.empty()) {
            entry["model"] = model_ov;
        }
        if (effort_ov.has_value()) {
            entry["reasoningEffort"] = *effort_ov;
        }
        threads_json.push_back(std::move(entry));
    }
    return nlohmann::json{{"threads", std::move(threads_json)}};
}

nlohmann::json Server::ApplyThreadPolicyOverrides(const std::string& thread_id,
                                                  const TurnPolicyOverrides& overrides,
                                                  std::string& out_error_code) {
    std::lock_guard<std::recursive_mutex> dispatch_lock(rpc_dispatch_mutex_);
    out_error_code.clear();
    const std::shared_ptr<ThreadRecord> record = FindThread(thread_id);
    if (record == nullptr) {
        out_error_code = "不认识的 threadId: " + thread_id;
        return nlohmann::json();
    }

    std::string model_val;
    std::optional<std::string> effort_val;
    std::optional<lubancode::ApprovalMode> approval_val;
    {
        std::lock_guard<std::mutex> plock(record->policy_mutex);
        if (overrides.model.has_value()) {
            record->model_override = *overrides.model;
        }
        if (overrides.reasoning_effort.has_value()) {
            record->reasoning_effort_override = *overrides.reasoning_effort;
        }
        if (overrides.approval_mode.has_value()) {
            record->approval_mode_override = *overrides.approval_mode;
        }
        model_val = record->model_override;
        effort_val = record->reasoning_effort_override;
        approval_val = record->approval_mode_override;
    }

    if (overrides.approval_mode.has_value() && record->session_service != nullptr &&
        record->session_service->trajectory() != nullptr && !record->turn_running.load()) {
        (void)record->session_service->trajectory()->UpdateApprovalMode(*overrides.approval_mode);
    }

    // If user switches an active thread to YOLO while tool approval prompts are
    // waiting, auto-accept those pending tool approvals immediately.
    if (overrides.approval_mode.has_value() &&
        *overrides.approval_mode == lubancode::ApprovalMode::Yolo &&
        record->interactions != nullptr) {
        const auto snaps = record->interactions->ListPendingSnapshots();
        for (const auto& snap : snaps) {
            if (snap.value("kind", std::string()) == "approval") {
                const std::string req_id = snap.value("requestId", std::string());
                if (!req_id.empty()) {
                    (void)RespondToInteraction(
                        nlohmann::json{{"requestId", req_id}, {"decision", "accept"}});
                }
            }
        }
    }

    lubancode::ApprovalMode effective_approval = options_.permission_mode;
    if (approval_val.has_value()) {
        effective_approval = *approval_val;
    } else if (options_.live_turn_policy) {
        effective_approval = options_.live_turn_policy(std::string(), std::nullopt).approval_mode;
    }

    return nlohmann::json{
        {"ok", true},
        {"threadId", thread_id},
        {"model", model_val},
        {"reasoningEffort", effort_val.value_or(std::string())},
        {"approvalMode", ApprovalModeMachineName(effective_approval)},
    };
}

InteractionResolution Server::RespondToInteraction(const nlohmann::json& result_payload) {
    IncomingResponse response;
    response.id = 0;
    response.is_error = false;
    response.result = result_payload;
    return HandleInteractionResponse(response);
}

std::function<std::string(const IncomingResponse&)> Server::MakeInteractionResolver() {
    return [this](const IncomingResponse& response) -> std::string {
        const InteractionResolution result = HandleInteractionResponse(response);
        if (result.ok) {
            return std::string();
        }
        return result.error_code.empty() ? std::string(runtime::kStaleRequestId) : result.error_code;
    };
}

int Server::Run() {
    // 两承载按需起一种(多前端外壳单阶段 A):配了 ws 走监听循环;stdio
    // 的"EOF 即进程收线"与 WS 的"断线只收连接、进程等重连"语义不同,
    // 并跑两头都拧巴,不并。
    if (options_.ws.has_value()) {
        return RunWsLoop();
    }
    connection_ = std::make_shared<StdioConnection>(
        dispatcher_,
        [](const std::string& line) {
            if (!WriteProtocolLine(line)) {
                Diagnose("stdout 写失败(断管),收线");
            }
        },
        []() { return ReadStdinChunk(); }, options_.outbox_capacity);
    // 身份章(阶段 B):stdio 宿主是拉起本进程的操作者本人——principal
    // 裁定 "user"(browser 面 owner 仲裁的内核真值,外壳报什么不算数)。
    connection_->SetPrincipal("user");
    connection_->SetInteractionResolver(MakeInteractionResolver());
    const int code = connection_->Run();
    Shutdown();
    return code;
}

// WS 承载主循环(阶段 D 起):专职 accept 线程一条一条接连接——升级的
// Session 进队等伺候(会话服务仍串行,阶段 A 语义不变),artifact GET 在
// accept 线程上就地应答。改动的由头:参考前端开着 WS 会话的同时要经
// HTTP 取截图/镜像帧的字节,accept 被在服务的会话堵死就两头死锁(写
// 参考前端时暴露的缝,单子 §五)。纯断线(Disconnected)接着等重连;
// 对端 exit/shutdown(ExitRequested)整场收线;监听收摊(ListenerStopped)
// 同样收线——监听层错没有自愈路,赖活着只会空转。
int Server::RunWsLoop() {
    // 阶段 D:artifact 字节口子与 WS 同端口——协议事件里截图/镜像帧只有
    // 引用(base64 永不进协议),Web 外壳凭 GET /artifact/<名> 取字节。
    // 目录与浏览器面同源(BrowserServiceOptions.artifact_dir 一处配置)。
    WsOptions ws_options = *options_.ws;
    ws_options.artifact_dir = options_.browser_artifact_dir;
    WsTransport transport(ws_options);
    if (!transport.Start()) {
        return 1;
    }
    std::mutex sessions_mutex;
    std::condition_variable sessions_cv;
    std::deque<std::unique_ptr<WsTransport::Session>> pending_sessions;
    bool acceptor_done = false;
    std::thread accept_thread([&] {
        while (true) {
            // artifact GET 在 Accept 里就地应答继续等;升级的 Session 交出去。
            std::unique_ptr<WsTransport::Session> session = transport.Accept();
            if (session == nullptr) {
                break; // 监听叫停/监听层错
            }
            {
                std::lock_guard<std::mutex> lock(sessions_mutex);
                pending_sessions.push_back(std::move(session));
            }
            sessions_cv.notify_one();
        }
        {
            std::lock_guard<std::mutex> lock(sessions_mutex);
            acceptor_done = true;
        }
        sessions_cv.notify_all();
    });
    WsServeOutcome outcome = WsServeOutcome::Disconnected;
    while (true) {
        std::unique_ptr<WsTransport::Session> session;
        {
            std::unique_lock<std::mutex> lock(sessions_mutex);
            sessions_cv.wait(lock, [&] { return acceptor_done || !pending_sessions.empty(); });
            if (pending_sessions.empty()) {
                break; // 收摊:没有后续连接了
            }
            session = std::move(pending_sessions.front());
            pending_sessions.pop_front();
        }
        outcome = ServeWsSession(std::move(session));
        if (outcome != WsServeOutcome::Disconnected) {
            break;
        }
    }
    transport.Stop(); // 叫停 accept 线程(等连接的那一趟 select 超时内回来)
    accept_thread.join();
    Shutdown();
    return 0;
}

Server::WsServeOutcome Server::ServeWsConnection(WsTransport& transport) {
    std::unique_ptr<WsTransport::Session> session = transport.Accept();
    if (session == nullptr) {
        return WsServeOutcome::ListenerStopped; // 监听叫停/监听层错:没有连接可服务
    }
    return ServeWsSession(std::move(session));
}

Server::WsServeOutcome Server::ServeWsSession(std::unique_ptr<WsTransport::Session> session) {
    return ServeWsSessionBorrowed(session);
}

Server::WsServeOutcome Server::ServeWsSessionBorrowed(std::unique_ptr<WsTransport::Session>& session) {
    // 每条连接新铸 dispatcher:握手状态机(先 initialize 才放业务)是
    // 连接级的,跨连接复用会把第二条连接卡死在 kErrNotInitialized 之外
    // 的所有岔路上。
    const std::shared_ptr<Dispatcher> dispatcher = MakeWsDispatcher();
    // Session 的生命周期:lambda 拿裸指针,连接对象(conn)在本函数栈上
    // 先于 session 析构,不悬空。writer 是写线程调,reader 是读线程调,
    // Session 自己线程安全(写锁 + 收件箱只归读线程)。
    WsTransport::Session* session_ptr = session.get();
    auto connection = std::make_shared<StdioConnection>(
        dispatcher,
        [session_ptr](const std::string& line) {
            if (!session_ptr->SendMessage(line)) {
                Diagnose("WS 写失败(断线),收线");
            }
        },
        [session_ptr]() -> std::string {
            const std::optional<std::string> message = session_ptr->ReadMessage();
            if (!message.has_value()) {
                return std::string(); // EOF:连接收线
            }
            // 一条 WS 文本帧 = 一行协议消息:补上换行喂给 LineFramer
            // (分帧由 WS 层扛,这里只借它的行纪律)。
            return *message + "\n";
        },
        options_.outbox_capacity);
    // 身份章(阶段 B):走到这儿的 WS 连接要么回环免鉴权(本机操作者)、
    // 要么过了 token 门(token 是操作者的秘密)——都裁定 "user"。没过
    // 门的连接在 Accept 里就断了,到不了方法面。内核内部发放的 agent
    // principal(回合驱动的浏览器工具、§4.4 的 agent 连接)不走这儿。
    connection->SetPrincipal("user");
    connection->SetInteractionResolver(MakeInteractionResolver());
    {
        std::lock_guard<std::mutex> lock(connection_mutex_);
        connection_ = connection;
    }
    connection->Run();
    const bool exit_requested = connection->close_requested();
    // 这条连接收线:按断线合同分两路(W0 冻结)。
    //   SessionBound(旧语义,缺省):打断还挂在它身上的回合(超时未退的
    //     工作线程仍由 Server 持有),thread 账与浏览器会话
    //     不动——重连的外壳凭 cursor(query 类方法)补账,老 threadId 还能
    //     继续用。"停止连接 = 停止工作"。
    //   Detached(助理模式):只撤订阅(下面 connection_.reset() 摘掉事件
    //     出口),已受理的回合照跑到终态、落账。停止任务是 turn/interrupt,
    //     停止助理是 shutdown——断线不是其中任何一个。重连/刷新走领域
    //     快照(thread/read、trace/query、operation/read)补账。
    if (options_.work_lifetime == ServerOptions::WorkLifetime::SessionBound) {
        InterruptRunningTurns();
    }
    {
        std::lock_guard<std::mutex> lock(connection_mutex_);
        connection_.reset();
    }
    return exit_requested ? WsServeOutcome::ExitRequested : WsServeOutcome::Disconnected;
}

Server::WsServeOutcome Server::ServeWsSessionMultiplexed(
    std::unique_ptr<WsTransport::Session>& session) {
    const std::shared_ptr<Dispatcher> dispatcher = MakeWsDispatcher();
    WsTransport::Session* session_ptr = session.get();
    auto connection = std::make_shared<StdioConnection>(
        dispatcher,
        [session_ptr](const std::string& line) {
            if (!session_ptr->SendMessage(line)) {
                Diagnose("WS 写失败(断线),收线");
            }
        },
        [session_ptr]() -> std::string {
            const std::optional<std::string> message = session_ptr->ReadMessage();
            if (!message.has_value()) {
                return std::string();
            }
            return *message + "\n";
        },
        options_.outbox_capacity);
    connection->SetPrincipal("user");
    connection->SetInteractionResolver(MakeInteractionResolver());
    {
        std::lock_guard<std::mutex> lock(connection_mutex_);
        multiplex_connections_.push_back(connection);
    }
    struct UnregisterGuard {
        Server* self;
        std::shared_ptr<StdioConnection> conn;
        bool active = true;
        bool any_remaining = false;
        void Release() {
            if (!active) return;
            active = false;
            std::lock_guard<std::mutex> lock(self->connection_mutex_);
            auto& list = self->multiplex_connections_;
            list.erase(std::remove(list.begin(), list.end(), conn), list.end());
            any_remaining = (self->connection_ != nullptr) || !list.empty();
        }
        ~UnregisterGuard() { Release(); }
    } guard{this, connection};
    connection->Run();
    const bool exit_requested = connection->close_requested();
    guard.Release();
    if (options_.work_lifetime == ServerOptions::WorkLifetime::SessionBound &&
        !guard.any_remaining) {
        InterruptRunningTurns();
    }
    return exit_requested ? WsServeOutcome::ExitRequested : WsServeOutcome::Disconnected;
}

std::shared_ptr<Dispatcher> Server::MakeWsDispatcher() {
    const std::shared_ptr<Dispatcher> dispatcher = std::make_shared<Dispatcher>();
    dispatcher->SetInitializeResultFactory([this]() {
        nlohmann::json result = MakeInitializeResult(options_.lubancode_version, PlatformId());
        if (options_.initialize_result_extender) {
            result = options_.initialize_result_extender(std::move(result));
        }
        return result;
    });
    RegisterMethods(*dispatcher);
    // 助理模式扩展方法面(W0 接缝):每条 WS 连接的 dispatcher 同样挂上。
    if (options_.extra_method_registrar) {
        options_.extra_method_registrar(*dispatcher);
    }
    return dispatcher;
}

void Server::EmitEventSafe(std::string_view method, const nlohmann::json& params) {
    std::shared_ptr<StdioConnection> connection;
    std::vector<std::shared_ptr<StdioConnection>> multiplexed;
    {
        std::lock_guard<std::mutex> lock(connection_mutex_);
        connection = connection_;
        multiplexed = multiplex_connections_;
    }
    if (connection != nullptr) {
        connection->EmitEvent(method, params);
    }
    for (const std::shared_ptr<StdioConnection>& conn : multiplexed) {
        if (conn != nullptr) {
            conn->EmitEvent(method, params);
        }
    }
}

void Server::EmitHostEvent(std::string_view method, const nlohmann::json& params) {
    EmitEventSafe(method, params);
}

void Server::InterruptRunningTurns(bool wait_for_completion) {
    std::vector<std::shared_ptr<ThreadRecord>> records;
    {
        std::lock_guard<std::mutex> lock(threads_mutex_);
        for (const auto& [id, record] : threads_) {
            records.push_back(record);
        }
    }
    // Signal every session before waiting for any of them. A cooperative
    // callback in A may be waiting for B to observe cancellation.
    for (const std::shared_ptr<ThreadRecord>& record : records) {
        if (wait_for_completion || record->turn_worker.joinable()) {
            record->interrupt_requested.store(true);
            record->interactions->CancelPending();
        }
        if (wait_for_completion) {
            (void)record->btw_runner.RequestCancel();
        }
    }
    if (wait_for_completion && browser_ != nullptr) {
        // Browser actions have their own cancellation flag. Signal that domain
        // too before waiting on any Agent that may be awaiting its completion.
        browser_->RequestShutdown();
    }
    for (const std::shared_ptr<ThreadRecord>& record : records) {
        if (wait_for_completion && record->session_service != nullptr) {
            record->session_service->RequestExecutionShutdown();
        }
    }
    for (const std::shared_ptr<ThreadRecord>& record : records) {
        if (record->turn_worker.joinable() &&
            (wait_for_completion || WaitForTurnCompletion(*record, options_.interrupt_hard_deadline_ms))) {
            // No threads/connection mutex is held here; callbacks may still
            // publish their final events before join returns.
            record->turn_worker.join();
        } else if (record->turn_worker.joinable()) {
            Diagnose("收线等候超时,工作线程仍由服务持有: " + record->thread_id);
        }
        if (wait_for_completion && record->session_service != nullptr) {
            record->session_service->ShutdownExecution();
        }
    }
}

void Server::Shutdown() {
    // In-process callbacks must cooperate with cancellation. A timeout cannot
    // free the Server while a worker still borrows this/options/event routing.
    InterruptRunningTurns(/*wait_for_completion=*/true);
    // Both turn and browser cancellation were signalled before the joins above.
    // Now reap browser workers and their sidecar process tree.
    if (browser_ != nullptr) {
        browser_->Shutdown();
    }
    // Finish any earlier thread/stop that returned pending. Live sessions not
    // explicitly stopped keep the existing shutdown/persistence semantics.
    std::vector<std::string> pending_stops;
    {
        std::lock_guard<std::mutex> lock(threads_mutex_);
        for (const auto& [id, record] : threads_) {
            if (record->stop_requested.load()) pending_stops.push_back(id);
        }
    }
    for (const auto& id : pending_stops) {
        std::string error_code;
        (void)HandleThreadStop(id, error_code);
    }
}

// 单测直驱用的连接装配:HandleTurnStart 要经 connection_ 发事件,测试里
// 先用假读写器把连接立起来,再直调 handler。resolver 一并接上,整线
// 直驱(Feed 响应信封)与生产同路。
void Server::AttachForTest(std::unique_ptr<StdioConnection> connection) {
    connection->SetInteractionResolver(MakeInteractionResolver());
    std::lock_guard<std::mutex> lock(connection_mutex_);
    connection_ = std::move(connection);
}

}  // namespace lubancode::app_server
