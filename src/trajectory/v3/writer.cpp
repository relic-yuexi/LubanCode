// v3 会话写者实现。
#include "trajectory/v3/writer.hpp"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <mutex>
#include <new>
#include <unordered_map>
#include <unordered_set>

#include "trajectory/canonical_json.hpp"
#include "trajectory/journal.hpp"
#include "trajectory/session_recovery_view.hpp"

namespace lubancode::trajectory::v3 {

namespace {

// ISO-8601 UTC 毫秒:YYYY-MM-DDTHH:MM:SS.mmmZ。
std::string IsoTimestamp(std::int64_t wall_ms) {
    std::int64_t secs = wall_ms / 1000;
    int millis = static_cast<int>(wall_ms % 1000);
    if (millis < 0) {  // 防御:负毫秒向下借一秒
        millis += 1000;
        secs -= 1;
    }
    std::int64_t days = secs / 86400;
    std::int64_t tod = secs % 86400;
    // civil-from-days(Howard Hinnant 算法)。
    days += 719468;
    std::int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    std::int64_t doe = days - era * 146097;
    std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    std::int64_t y = yoe + era * 400;
    std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    std::int64_t mp = (5 * doy + 2) / 153;
    std::int64_t d = doy - (153 * mp + 2) / 5 + 1;
    std::int64_t m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2);
    char buffer[40];
    std::snprintf(buffer, sizeof(buffer), "%04lld-%02lld-%02lldT%02lld:%02lld:%02lld.%03dZ",
                  static_cast<long long>(y), static_cast<long long>(m),
                  static_cast<long long>(d), static_cast<long long>(tod / 3600),
                  static_cast<long long>((tod / 60) % 60), static_cast<long long>(tod % 60),
                  millis);
    return buffer;
}

std::optional<ChainNode> ChainNodeFromJson(const nlohmann::json& node) {
    if (!node.is_object() || !node.contains("messageRef") || !node["messageRef"].is_string() ||
        !node.contains("prevMessageRef")) {
        return std::nullopt;
    }
    ChainNode parsed;
    parsed.message_ref = node["messageRef"].get<std::string>();
    if (!node["prevMessageRef"].is_null()) {
        if (!node["prevMessageRef"].is_string()) {
            return std::nullopt;
        }
        parsed.prev_message_ref = node["prevMessageRef"].get<std::string>();
    }
    return parsed;
}

std::vector<nlohmann::json> ChainToJson(const std::vector<ChainNode>& chain) {
    std::vector<nlohmann::json> nodes;
    nodes.reserve(chain.size());
    for (const auto& node : chain) {
        nodes.push_back(node.ToJson());
    }
    return nodes;
}

}  // namespace

std::int64_t V3Clock::WallMs() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// 前置:Impl::AppendLineLocked 落稳事件后统一重放视图(定义在重放节)。
std::string ApplyCommitEventToView(ContextView& view, const EventLine& line);

namespace {
// Legacy requests need not contain observations. Once an observation is present,
// its single physical request must have an unambiguous committed source boundary.
// Payloads stay in the journal; only boundary identity is retained here.
class UsageObservationSequence {
    struct Owner {
        std::string session, run;
        std::optional<std::string> turn, step;
        bool Matches(const EventLine& event) const {
            return session == event.session_id && run == event.run_id &&
                   turn == event.turn_id && step == event.step_id;
        }
    };
    struct Request {
        std::optional<Owner> prepared, sent;
        bool ambiguous = false;
        bool observed = false;
    };
    std::unordered_map<std::string, Request> requests_;
public:
    std::optional<Schema3Error> Check(const EventLine& event) const {
        if (event.kind != EventKindV3::ModelUsageObserved) return std::nullopt;
        const auto found = event.request_id ? requests_.find(*event.request_id) : requests_.end();
        if (found == requests_.end() || !found->second.prepared || !found->second.sent)
            return Schema3Error{"v3writer.usage_source_missing", "usage observation requires prepared and sent boundaries"};
        const auto& source = found->second;
        if (source.ambiguous || !source.prepared->Matches(event) || !source.sent->Matches(event))
            return Schema3Error{"v3writer.usage_source_mismatch", "usage observation source boundary differs"};
        if (source.observed)
            return Schema3Error{"v3writer.usage_observation_duplicate", "physical request already has a usage observation"};
        return std::nullopt;
    }
    void Record(const EventLine& event) {
        if (!event.request_id) return;
        if (event.kind != EventKindV3::ModelRequestPrepared &&
            event.kind != EventKindV3::ModelRequestSent &&
            event.kind != EventKindV3::ModelUsageObserved) return;
        auto& source = requests_[*event.request_id];
        if (event.kind == EventKindV3::ModelRequestPrepared) {
            if (source.prepared || source.sent) source.ambiguous = true;
            if (!source.prepared) source.prepared = Owner{event.session_id, event.run_id, event.turn_id, event.step_id};
        } else if (event.kind == EventKindV3::ModelRequestSent) {
            if (source.sent || !source.prepared) source.ambiguous = true;
            if (!source.sent) source.sent = Owner{event.session_id, event.run_id, event.turn_id, event.step_id};
        } else source.observed = true;
    }
};
} // namespace

struct V3Writer::Impl {
    std::mutex mutex;
    JournalOwner journal;
    std::string session_id;
    std::string run_id;
    std::uint64_t next_seq = 1;
    std::string last_hash{std::string(kGenesisHash)};
    // msg/evt/turn/step/req/stream/compact/action/hookdispatch/task
    std::uint64_t id_counters[10] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    ContextView context;
    std::unordered_set<std::string> message_ids;
    UsageObservationSequence usage_observations;
    // Values belong to committed system messages. Only the effective root may
    // supply bindings to a later switch; an unadopted system cannot replace it.
    std::unordered_map<std::string, nlohmann::json> system_host_bindings;
    bool broken = false;
    bool closed = false;
    std::optional<std::expected<void, std::string>> first_close_result;
    V3WriterOptions options;
    const V3Clock* clock = nullptr;
    V3Clock owned_clock;  // 无注入时的默认钟

    const V3Clock& Clock() const { return clock != nullptr ? *clock : owned_clock; }

    std::string NextId(const char* prefix, int slot) {
        ++id_counters[slot];
        char buffer[32];
        std::snprintf(buffer, sizeof(buffer), "%s-%06llu", prefix,
                      static_cast<unsigned long long>(id_counters[slot]));
        return buffer;
    }

    // 锁内接纳:构造 appendedChain 并提交 context.input.applied。
    WriteReceipt AdmitLocked(const std::vector<std::string>& ids, Durability durability) {
        for (const auto& id : ids) {
            if (this->message_ids.count(id) == 0) {
                return WriteReceipt{WriteReceipt::Status::Rejected, "", 0, "",
                                    "v3writer.dangling_ref", "接纳引用未落稳: " + id};
            }
        }
        std::vector<ChainNode> appended;
        std::string prev =
            context.chain.empty() ? std::string() : context.chain.back().message_ref;
        nlohmann::json added = nlohmann::json::array();
        for (const auto& id : ids) {
            appended.push_back(ChainNode{
                id, prev.empty() ? std::nullopt : std::optional<std::string>(prev)});
            prev = id;
            added.push_back(id);
        }
        EventDraft draft;
        draft.kind = EventKindV3::ContextInputApplied;
        draft.payload = nlohmann::json::object(
            {{"contextId", context.context_id},
             {"beforeRevision", context.revision},
             {"afterRevision", context.revision + 1},
             {"appendedChain", ChainToJson(appended)},
             {"addedMessageRefs", added}});
        return CommitEvent(std::move(draft), durability);
    }

    // 单写者提交一枚 message 行:校验 -> 发号 -> 哈希 -> 落盘 -> 更新状态。
    // 调用方已持锁。失败不动状态(IoFailed 时置 broken)。
    WriteReceipt CommitMessage(MessageDraft draft, Durability durability) {
        WriteReceipt receipt;
        // 预留 id(§4.43):沿用调用方预留;已占用拒收,不留重复行身份。
        if (draft.message_id_override.has_value()) {
            if (message_ids.count(*draft.message_id_override) > 0) {
                receipt.error_code = "v3writer.duplicate_id";
                receipt.error_message = "预留 messageId 已被占用: " + *draft.message_id_override;
                return receipt;
            }
        }
        MessageLine line;
        line.session_id = session_id;
        line.run_id = run_id;
        line.seq = next_seq;
        line.timestamp = IsoTimestamp(Clock().WallMs());
        line.message_id = draft.message_id_override.has_value() ? *draft.message_id_override
                                                                : NextId("msg", 0);
        line.turn_id = std::move(draft.turn_id);
        line.parent_turn_id = std::move(draft.parent_turn_id);
        line.step_id = std::move(draft.step_id);
        line.request_id = std::move(draft.request_id);
        line.action_id = std::move(draft.action_id);
        line.compact_id = std::move(draft.compact_id);
        line.purpose = draft.purpose;
        line.origin = draft.origin;
        line.display = draft.display;
        line.message = std::move(draft.message);
        line.caused_by_event_ref = std::move(draft.caused_by_event_ref);
        line.source_message_ref = std::move(draft.source_message_ref);
        line.result_selection_ref = std::move(draft.result_selection_ref);
        line.source_tool_message_ref = std::move(draft.source_tool_message_ref);
        line.system_meta = std::move(draft.system_meta);
        line.completion_status = draft.completion_status;
        line.provider = std::move(draft.provider);
        line.wire = std::move(draft.wire);
        line.model = std::move(draft.model);
        line.response_model = std::move(draft.response_model);
        line.provider_config_ref = std::move(draft.provider_config_ref);
        line.model_profile_ref = std::move(draft.model_profile_ref);
        line.usage = std::move(draft.usage);
        if (auto error = ValidateMessageLine(line)) {
            receipt.error_code = error->code;
            receipt.error_message = error->message;
            return receipt;
        }
        return AppendLineLocked(line.ToJson(), line.message_id, durability);
    }

    WriteReceipt CommitEvent(EventDraft draft, Durability durability) {
        WriteReceipt receipt;
        EventLine line;
        line.session_id = session_id;
        line.run_id = run_id;
        line.seq = next_seq;
        line.timestamp = IsoTimestamp(Clock().WallMs());
        line.event_id = NextId("evt", 1);
        line.kind = draft.kind;
        line.status = draft.status;
        line.turn_id = std::move(draft.turn_id);
        line.parent_turn_id = std::move(draft.parent_turn_id);
        line.step_id = std::move(draft.step_id);
        line.request_id = std::move(draft.request_id);
        line.action_id = std::move(draft.action_id);
        line.compact_id = std::move(draft.compact_id);
        line.command_id = std::move(draft.command_id);
        line.hook_dispatch_id = std::move(draft.hook_dispatch_id);
        line.task_id = std::move(draft.task_id);
        line.title_generation_id = std::move(draft.title_generation_id);
        line.payload = std::move(draft.payload);
        line.effects = std::move(draft.effects);
        line.effect_refs = std::move(draft.effect_refs);
        if (auto error = ValidateEventLine(line)) {
            receipt.error_code = error->code;
            receipt.error_message = error->message;
            return receipt;
        }
        if (auto error = usage_observations.Check(line)) {
            receipt.error_code = error->code;
            receipt.error_message = error->message;
            return receipt;
        }
        return AppendLineLocked(line.ToJson(), line.event_id, durability);
    }

    // 落一行(哈希填好、canonical dump、追加、状态前移)。
    WriteReceipt AppendLineLocked(nlohmann::json json, std::string id, Durability durability) {
        WriteReceipt receipt;
        if (closed) {
            receipt.status = WriteReceipt::Status::Rejected;
            receipt.error_code = "v3writer.closed";
            receipt.error_message = "写句柄已关闭,停止提交";
            return receipt;
        }
        json.erase("prevHash");
        json.erase("lineHash");
        auto canonical = CanonicalJsonDump(json);
        if (!canonical.has_value()) {
            receipt.error_code = "v3writer.canonical_failed";
            receipt.error_message = canonical.error();
            return receipt;
        }
        const std::string line_hash = ComputeLineHash(last_hash, *canonical);
        json["prevHash"] = last_hash;
        json["lineHash"] = line_hash;
        auto final_line = CanonicalJsonDump(json);
        if (!final_line.has_value()) {
            receipt.error_code = "v3writer.canonical_failed";
            receipt.error_message = final_line.error();
            return receipt;
        }
        if (options.inject_io_failure && options.inject_io_failure()) {
            broken = true;
            receipt.error_code = "v3writer.injected";
            receipt.error_message = "注入的提交失败(测试)";
            return receipt;
        }
        // Own event decoding before native I/O. A decode allocation refusal
        // must not strand an already returned usage fact behind a broken writer.
        const bool message_line = json.at("type").get<std::string>() == "message";
        std::optional<EventLine> prepared_event;
        if (!message_line) {
            std::string error_code, error_message;
            prepared_event = EventLine::FromJsonStrict(json, &error_code, &error_message);
            if (!prepared_event) {
                receipt.error_code = std::move(error_code);
                receipt.error_message = std::move(error_message);
                return receipt;
            }
        }
        // All returned identity and diagnostic storage belongs to this call
        // before actual I/O. The lease keeps the owner gate through every
        // allocating V3 view update, then freezes before that gate is released.
        receipt.id = std::move(id);
        receipt.seq = next_seq;
        receipt.line_hash = line_hash;
        receipt.error_code.reserve(96);
        receipt.error_message.reserve(160);
        JournalAppendIdentity identity{receipt.id, receipt.seq, receipt.line_hash, final_line->size()};
        auto lease = journal.AppendLine(*final_line, durability, std::move(identity));
        receipt.journal_append = lease.native();
        if (receipt.journal_append->status != JournalAppendStatus::Committed) {
            broken = true;
            receipt.id.clear(); receipt.seq = 0; receipt.line_hash.clear();
            receipt.error_code = "v3writer.io_failed";
            receipt.error_message = "追加落盘失败,句柄已断";
            return receipt;
        }
        try {
            if (options.after_native_append) options.after_native_append();
            if (message_line) {
                message_ids.insert(json.at("messageId").get<std::string>());
                if (json.at("message").value("role", std::string()) == "system" &&
                    json.contains("systemMeta") && json["systemMeta"].contains("hostBindings")) {
                    system_host_bindings[json.at("messageId").get<std::string>()] =
                        json["systemMeta"]["hostBindings"];
                }
            } else {
                // 事件落稳后统一重放内存视图(链/版本),便利 API 不各自手工维护。
                ApplyCommitEventToView(context, *prepared_event);
                usage_observations.Record(*prepared_event);
            }
            ++next_seq;
            last_hash = line_hash;
            lease.Complete();
            receipt.status = WriteReceipt::Status::Committed;
        } catch (...) {
            broken = true;
            lease.UnconfirmSemantic();
            receipt.status = WriteReceipt::Status::IoFailed;
            receipt.error_code = "v3writer.completion_unconfirmed";
            receipt.error_message = "日志已追加,V3 内存更新未确认;停止提交";
            // Keep the actual committed native witness and row identity. Do not
            // relabel as not-written or dispatch the same canonical row again.
        }
        return receipt;
    }
};

V3Writer::V3Writer() = default;
V3Writer::V3Writer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
V3Writer::V3Writer(V3Writer&&) noexcept = default;
V3Writer& V3Writer::operator=(V3Writer&&) noexcept = default;
V3Writer::~V3Writer() = default;

std::expected<void, std::string> V3Writer::Close() {
    if (impl_ == nullptr) return {};
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->first_close_result) return *impl_->first_close_result;
    impl_->closed = true;
    if (!impl_->journal.Close()) {
        impl_->broken = true;
        impl_->first_close_result.emplace(std::unexpected(
            std::string("v3writer.close_failed: 日志写句柄关闭失败或已有写入错误")));
        return *impl_->first_close_result;
    }
    if (impl_->journal.semantic_unconfirmed()) {
        impl_->broken = true;
        impl_->first_close_result.emplace(std::unexpected(std::string("v3writer.completion_unconfirmed")));
        return *impl_->first_close_result;
    }
    if (impl_->options.inject_close_failure) {
        if (const auto injected = impl_->options.inject_close_failure()) {
            impl_->broken = true;
            impl_->first_close_result.emplace(std::unexpected(*injected));
            return *impl_->first_close_result;
        }
    }
    impl_->first_close_result.emplace();
    return *impl_->first_close_result;
}

// ---------------------------------------------------------------------------
// Start
// ---------------------------------------------------------------------------

std::expected<V3Writer, std::string> V3Writer::Start(const std::filesystem::path& jsonl_path,
                                                     std::string_view session_id,
                                                     std::string_view run_id,
                                                     std::string_view system_content,
                                                     nlohmann::json system_extra,
                                                     V3WriterOptions options,
                                                     const V3Clock* clock) {
    auto journal = JournalOwner::CreateNew(jsonl_path, options.journal_native_io_probe);
    if (!journal.has_value()) {
        return std::unexpected(journal.error());
    }
    auto impl = std::make_unique<Impl>();
    impl->journal = std::move(*journal);
    impl->session_id = std::string(session_id);
    impl->run_id = std::string(run_id);
    impl->options = std::move(options);
    impl->clock = clock;

    V3Writer writer(std::move(impl));
    std::lock_guard<std::mutex> lock(writer.impl_->mutex);
    // 行 1:首行 system(seq=1、turnId=null、自带 session/run/schema 身份,§1.2)。
    nlohmann::json system_meta = nlohmann::json::object(
        {{"cause", "initial"}, {"changeEventRef", nullptr}, {"systemChanged", false}});
    for (auto it = system_extra.begin(); it != system_extra.end(); ++it) {
        system_meta[it.key()] = it.value();
    }
    MessageDraft system_draft;
    system_draft.purpose = MessagePurpose::Conversation;
    system_draft.origin = MessageOrigin::SessionRuntime;
    system_draft.system_meta = system_meta;
    system_draft.message =
        nlohmann::json::object({{"role", "system"}, {"content", std::string(system_content)}});
    WriteReceipt receipt =
        writer.impl_->CommitMessage(std::move(system_draft), Durability::PowerLoss);
    if (receipt.status != WriteReceipt::Status::Committed) {
        return std::unexpected("v3writer.start_system_failed: " + receipt.error_code + " " +
                               receipt.error_message);
    }
    // 内存链先立(供 session.started 引用)。
    writer.impl_->context = ContextView{};
    writer.impl_->context.revision = 1;
    writer.impl_->context.chain.push_back(ChainNode{receipt.id, std::nullopt});
    writer.impl_->context.system_message_ref = receipt.id;
    // 行 2:session.started(revision 1 单节点链)。会话级事实
    //(launchCwd/runKind,R2)随行落账——空不写键,老档缺键读作"未知"。
    EventDraft started;
    started.kind = EventKindV3::SessionStarted;
    started.payload = nlohmann::json::object(
        {{"writerVersion", writer.impl_->options.writer_version},
         {"context",
          nlohmann::json::object({{"contextId", "main"},
                                  {"revision", 1},
                                  {"contextChain", ChainToJson(writer.impl_->context.chain)}})}});
    if (!writer.impl_->options.launch_cwd.empty()) {
        started.payload["launchCwd"] = writer.impl_->options.launch_cwd;
    }
    if (!writer.impl_->options.run_kind.empty()) {
        started.payload["runKind"] = writer.impl_->options.run_kind;
    }
    WriteReceipt started_receipt =
        writer.impl_->CommitEvent(std::move(started), Durability::PowerLoss);
    if (started_receipt.status != WriteReceipt::Status::Committed) {
        return std::unexpected("v3writer.start_event_failed: " + started_receipt.error_code +
                               " " + started_receipt.error_message);
    }
    return writer;
}

// ---------------------------------------------------------------------------
// 重放(Continue/VerifyV3File 共用)
// ---------------------------------------------------------------------------

// 重放一枚提交事件到视图(Impl 与 VerifyV3File 共用)。返回错误码或空串。
std::string ApplyCommitEventToView(ContextView& view, const EventLine& line) {
    using K = EventKindV3;
    auto set_chain_from = [&](const nlohmann::json& chain_json, std::uint64_t revision) {
        std::vector<ChainNode> chain;
        for (const auto& node : chain_json) {
            auto parsed = ChainNodeFromJson(node);
            if (!parsed.has_value()) {
                return std::string("v3writer.bad_chain_node");
            }
            chain.push_back(std::move(*parsed));
        }
        if (chain.empty()) {
            return std::string("v3writer.empty_chain");
        }
        view.chain = std::move(chain);
        view.revision = revision;
        view.system_message_ref = view.chain.front().message_ref;
        return std::string();
    };
    switch (line.kind) {
        case K::SessionStarted: {
            const auto& context = line.payload.at("context");
            view.context_id = context.at("contextId").get<std::string>();
            return set_chain_from(context.at("contextChain"),
                                  context.at("revision").get<std::uint64_t>());
        }
        case K::ContextSystemApplied:
            return set_chain_from(line.payload.at("contextChain"),
                                  line.payload.at("afterRevision").get<std::uint64_t>());
        case K::ContextToolPreviewsReduced: {
            // §4.38:降档提交携带完整新链(原 tool 节点换派生消息,后续重接);
            // 档位随之取事件里的新值,普通后续请求不自动回升。
            std::string error = set_chain_from(
                line.payload.at("contextChain"),
                line.payload.at("afterRevision").get<std::uint64_t>());
            if (!error.empty()) {
                return error;
            }
            if (line.payload.contains("newPreviewBudget") &&
                line.payload.at("newPreviewBudget").is_number_unsigned()) {
                view.preview_budget_bytes =
                    line.payload.at("newPreviewBudget").get<std::uint64_t>();
            }
            return std::string();
        }
        case K::CompactApplied: {
            std::string error = set_chain_from(
                line.payload.at("contextChain"),
                line.payload.at("newContextRevision").get<std::uint64_t>());
            if (!error.empty()) {
                return error;
            }
            if (line.compact_id.has_value()) {
                std::erase(view.open_compact_ids, *line.compact_id);
            }
            return std::string();
        }
        case K::ContextInputApplied: {
            for (const auto& node : line.payload.at("appendedChain")) {
                auto parsed = ChainNodeFromJson(node);
                if (!parsed.has_value()) {
                    return std::string("v3writer.bad_chain_node");
                }
                if (view.chain.empty() ||
                    view.chain.back().message_ref != parsed->prev_message_ref.value_or("")) {
                    return std::string("v3writer.append_mismatch");
                }
                view.chain.push_back(std::move(*parsed));
            }
            view.revision = line.payload.at("afterRevision").get<std::uint64_t>();
            return std::string();
        }
        case K::CompactRequested:
            if (line.compact_id.has_value()) {
                view.open_compact_ids.push_back(*line.compact_id);
            }
            return std::string();
        case K::CompactFailed:
        case K::CompactCancelled:
        case K::CompactRejected:
            if (line.compact_id.has_value()) {
                std::erase(view.open_compact_ids, *line.compact_id);
            }
            return std::string();
        default:
            return std::string();
    }
}

// 读全部行(检测尾行截断)。返回 nullopt = 读不开。
std::optional<std::vector<std::string>> ReadRawLines(const std::filesystem::path& path,
                                                     bool* truncated_tail) {
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        return std::nullopt;
    }
    std::string data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start < data.size()) {
        std::size_t end = data.find('\n', start);
        if (end == std::string::npos) {
            *truncated_tail = true;  // 尾段无换行 = 崩溃截断,明报(§4.60)
            break;
        }
        if (end > start) {
            lines.emplace_back(data.substr(start, end - start));
        }
        start = end + 1;
    }
    return lines;
}

void RestoreIdCounters(std::uint64_t (&counters)[10], const std::vector<nlohmann::json>& lines) {
    struct Prefix {
        const char* prefix;
        int slot;
    };
    static const Prefix kPrefixes[] = {
        {"msg-", 0},          {"evt-", 1},        {"turn-", 2},        {"step-", 3},
        {"request-", 4},      {"stream-", 5},     {"compact-", 6},     {"action-", 7},
        {"hookdispatch-", 8}, {"task-", 9},       {"compact-turn-", 2},
        {"memory-turn-", 2}};
    auto bump = [&](const std::string& id) {
        for (const auto& p : kPrefixes) {
            if (id.rfind(p.prefix, 0) != 0) {
                continue;
            }
            std::uint64_t value = 0;
            bool ok = true;
            for (std::size_t i = std::string(p.prefix).size(); i < id.size(); ++i) {
                char c = id[i];
                if (c < '0' || c > '9') {
                    ok = false;
                    break;
                }
                value = value * 10 + static_cast<std::uint64_t>(c - '0');
            }
            if (ok && value > counters[p.slot]) {
                counters[p.slot] = value;
            }
            return;
        }
    };
    for (const auto& line : lines) {
        for (const char* key :
             {"messageId", "eventId", "turnId", "parentTurnId", "stepId", "requestId",
              "compactId", "actionId", "hookDispatchId", "taskId"}) {
            auto it = line.find(key);
            if (it != line.end() && it->is_string()) {
                bump(it->get<std::string>());
            }
        }
    }
}

V3VerifyReport VerifyV3File(const std::filesystem::path& path) {
    V3VerifyReport report;
    bool truncated = false;
    auto lines = ReadRawLines(path, &truncated);
    if (!lines.has_value()) {
        report.error_code = "v3writer.open_failed";
        report.message = "v3 卷读不开";
        return report;
    }
    if (truncated) {
        report.truncated_tail = true;
        report.error_code = "v3writer.truncated_tail";
        report.message = "尾行缺换行(崩溃截断);删尾修复归 §4.60,写入侧不偷偷裁";
        return report;
    }
    return VerifyV3Lines(*lines);
}

namespace {

std::optional<Schema3Error> VerifyLineInternal(const nlohmann::json& line, std::string_view prev_hash,
                                               std::uint64_t expect_seq,
                                               std::optional<MessageLine>* out_message,
                                               std::optional<EventLine>* out_event) {
    std::string error_code, error_message;
    if (!line.is_object() || !line.contains("type") || !line.at("type").is_string()) {
        return Schema3Error{"v3writer.bad_type", "行缺 type"};
    }
    const std::string& type = line.at("type").get_ref<const std::string&>();
    if (type == "message") {
        auto parsed = MessageLine::FromJsonStrict(line, &error_code, &error_message);
        if (!parsed.has_value()) {
            return Schema3Error{error_code, error_message};
        }
        if (auto error = ValidateMessageLine(*parsed)) {
            return *error;
        }
        if (out_message) *out_message = std::move(*parsed);
    } else if (type == "event") {
        auto parsed = EventLine::FromJsonStrict(line, &error_code, &error_message);
        if (!parsed.has_value()) {
            return Schema3Error{error_code, error_message};
        }
        if (auto error = ValidateEventLine(*parsed)) {
            return *error;
        }
        if (out_event) *out_event = std::move(*parsed);
    } else {
        return Schema3Error{"v3writer.bad_type", "type 只取 message/event"};
    }
    if (!line.contains("seq") || !line.at("seq").is_number_unsigned() ||
        line.at("seq").get<std::uint64_t>() != expect_seq) {
        return Schema3Error{"v3writer.seq_gap", "seq 应为 " + std::to_string(expect_seq)};
    }
    if (!line.contains("prevHash") || !line.at("prevHash").is_string() ||
        line.at("prevHash").get_ref<const std::string&>() != prev_hash) {
        return Schema3Error{"v3writer.hash_chain_broken", "prevHash 与上一行 lineHash 不衔接"};
    }
    auto canonical = CanonicalJsonDumpWithoutLineHashes(line);
    if (!canonical.has_value()) {
        return Schema3Error{"v3writer.canonical_failed", canonical.error()};
    }
    const std::string recomputed = ComputeLineHash(prev_hash, *canonical);
    if (!line.contains("lineHash") || !line.at("lineHash").is_string() ||
        line.at("lineHash").get_ref<const std::string&>() != recomputed) {
        return Schema3Error{"v3writer.hash_mismatch", "lineHash 重算对不上"};
    }
    return std::nullopt;
}

VerifiedV3ParsedLines VerifyV3LinesImpl(const std::vector<std::string>& lines, bool retain_parsed) {
    VerifiedV3ParsedLines out;
    UsageObservationSequence usage_observations;
    std::string prev_hash{std::string(kGenesisHash)};
    ContextView view;
    if (retain_parsed) {
        out.is_message.reserve(lines.size());
    }
    for (std::size_t i = 0; i < lines.size(); ++i) {
        nlohmann::json line_json = nlohmann::json::parse(lines[i], nullptr, false);
        if (line_json.is_discarded()) {
            out.report.error_code = "v3writer.bad_json";
            out.report.message = "第 " + std::to_string(i + 1) + " 行不是合法 JSON";
            return out;
        }
        std::optional<MessageLine> parsed_message;
        std::optional<EventLine> parsed_event;
        auto error = VerifyLineInternal(
            line_json, prev_hash, static_cast<std::uint64_t>(i + 1),
            retain_parsed ? &parsed_message : nullptr, &parsed_event);
        if (error.has_value()) {
            out.report.error_code = error->code;
            out.report.message = "第 " + std::to_string(i + 1) + " 行: " + error->message;
            return out;
        }
        if (parsed_event.has_value()) {
            if (auto sequence_error = usage_observations.Check(*parsed_event)) {
                out.report.error_code = sequence_error->code;
                out.report.message = "line " + std::to_string(i + 1) + ": " + sequence_error->message;
                return out;
            }
            usage_observations.Record(*parsed_event);
            std::string apply_error = ApplyCommitEventToView(view, *parsed_event);
            if (!apply_error.empty()) {
                out.report.error_code = apply_error;
                out.report.message = "第 " + std::to_string(i + 1) + " 行: 链重放失败";
                return out;
            }
            if (retain_parsed) {
                if (out.session_id.empty()) {
                    out.session_id = parsed_event->session_id;
                    out.run_id = parsed_event->run_id;
                }
                out.events.push_back(std::move(*parsed_event));
                out.is_message.push_back(false);
            }
        } else if (retain_parsed && parsed_message.has_value()) {
            if (out.session_id.empty()) {
                out.session_id = parsed_message->session_id;
                out.run_id = parsed_message->run_id;
            }
            out.messages.push_back(std::move(*parsed_message));
            out.is_message.push_back(true);
        }
        prev_hash = line_json.at("lineHash").get_ref<const std::string&>();
    }
    out.report.lines = lines.size();
    out.report.context = std::move(view);
    out.report.ok = !lines.empty();
    if (!out.report.ok) {
        out.report.error_code = "v3writer.empty";
        out.report.message = "空卷";
    }
    return out;
}

} // namespace

V3VerifyReport VerifyV3Lines(const std::vector<std::string>& lines) {
    return VerifyV3LinesImpl(lines, false).report;
}

VerifiedV3ParsedLines VerifyAndParseV3Lines(const std::vector<std::string>& lines) {
    return VerifyV3LinesImpl(lines, true);
}

std::optional<Schema3Error> VerifyLine(const nlohmann::json& line, std::string_view prev_hash,
                                       std::uint64_t expect_seq) {
    return VerifyLineInternal(line, prev_hash, expect_seq, nullptr, nullptr);
}

std::expected<V3Writer, std::string> V3Writer::Continue(const std::filesystem::path& jsonl_path,
                                                        V3WriterOptions options,
                                                        const V3Clock* clock) {
    if (options.journal_native_io_probe)
        return std::unexpected("v3writer.native_probe_resume_unsupported");
    V3VerifyReport report = VerifyV3File(jsonl_path);
    if (!report.ok) {
        return std::unexpected("v3writer.continue_not_clean: " + report.error_code + " " +
                               report.message);
    }
    auto journal = JournalOwner::ContinueFile(jsonl_path);
    if (!journal.has_value()) {
        return std::unexpected(journal.error());
    }
    auto impl = std::make_unique<Impl>();
    impl->journal = std::move(*journal);
    impl->options = std::move(options);
    impl->clock = clock;
    impl->next_seq = report.lines + 1;
    impl->context = std::move(report.context);
    // 身份、尾 hash、id 计数器、messageId 集合从重放行恢复。
    bool truncated = false;
    auto raw_lines = ReadRawLines(jsonl_path, &truncated);
    std::vector<nlohmann::json> lines;
    std::string last_hash;
    for (const auto& raw : *raw_lines) {
        auto line = nlohmann::json::parse(raw, nullptr, false);
        if (line.is_discarded()) {
            continue;  // VerifyV3File 已保证不会走到这
        }
        lines.push_back(line);
        last_hash = line.at("lineHash").get<std::string>();
        if (line.at("type").get<std::string>() == "message") {
            impl->message_ids.insert(line.at("messageId").get<std::string>());
            if (line.at("message").value("role", std::string()) == "system" &&
                line.contains("systemMeta") && line["systemMeta"].contains("hostBindings")) {
                impl->system_host_bindings[line.at("messageId").get<std::string>()] =
                    line["systemMeta"]["hostBindings"];
            }
        } else {
            std::string ec, message;
            if (auto event = EventLine::FromJsonStrict(line, &ec, &message))
                impl->usage_observations.Record(*event);
        }
    }
    impl->last_hash = last_hash;
    if (!lines.empty()) {
        impl->session_id = lines.front().at("sessionId").get<std::string>();
        impl->run_id = lines.front().at("runId").get<std::string>();
    }
    RestoreIdCounters(impl->id_counters, lines);
    return V3Writer(std::move(impl));
}

std::expected<V3Writer, std::string> V3Writer::ContinueOwnedPrefix(const std::filesystem::path& jsonl_path,
    std::string_view prefix, const JournalFileAnchor& anchor, V3WriterOptions options, const V3Clock* clock) {
    return ContinueOwnedMaterial(jsonl_path, prefix, anchor, nullptr, std::move(options), clock);
}
std::expected<V3Writer, std::string> V3Writer::ContinueOwnedMaterial(
    const std::filesystem::path& jsonl_path, std::string_view prefix, const JournalFileAnchor& anchor,
    const JournalReadHandle* capture, V3WriterOptions options, const V3Clock* clock) {
    if (options.journal_native_io_probe)
        return std::unexpected("v3writer.native_probe_resume_unsupported");
    auto raw_lines = RecoveryStreamLines(prefix, std::nullopt, true);
    if (!raw_lines) return std::unexpected(raw_lines.error());
    V3VerifyReport report = VerifyV3Lines(*raw_lines);
    if (!report.ok) {
        return std::unexpected("v3writer.continue_not_clean: " + report.error_code + " " +
                               report.message);
    }
    auto journal = capture ? JournalOwner::ContinueCaptured(*capture)
                           : JournalOwner::ContinueOwnedPrefix(jsonl_path, prefix, anchor);
    if (!journal.has_value()) {
        return std::unexpected(journal.error());
    }
    auto impl = std::make_unique<Impl>();
    impl->journal = std::move(*journal);
    impl->options = std::move(options);
    impl->clock = clock;
    impl->next_seq = report.lines + 1;
    impl->context = std::move(report.context);
    // 身份、尾 hash、id 计数器、messageId 集合从重放行恢复。
    std::vector<nlohmann::json> lines;
    std::string last_hash;
    for (const auto& raw : *raw_lines) {
        auto line = nlohmann::json::parse(raw, nullptr, false);
        if (line.is_discarded()) {
            continue;  // VerifyV3Lines 已保证不会走到这
        }
        lines.push_back(line);
        last_hash = line.at("lineHash").get<std::string>();
        if (line.at("type").get<std::string>() == "message") {
            impl->message_ids.insert(line.at("messageId").get<std::string>());
            if (line.at("message").value("role", std::string()) == "system" &&
                line.contains("systemMeta") && line["systemMeta"].contains("hostBindings")) {
                impl->system_host_bindings[line.at("messageId").get<std::string>()] =
                    line["systemMeta"]["hostBindings"];
            }
        } else {
            std::string ec, message;
            if (auto event = EventLine::FromJsonStrict(line, &ec, &message))
                impl->usage_observations.Record(*event);
        }
    }
    impl->last_hash = last_hash;
    if (!lines.empty()) {
        impl->session_id = lines.front().at("sessionId").get<std::string>();
        impl->run_id = lines.front().at("runId").get<std::string>();
    }
    RestoreIdCounters(impl->id_counters, lines);
    return V3Writer(std::move(impl));
}

std::expected<V3Writer, std::string> V3Writer::ContinueCaptured(
    const JournalReadHandle& capture, V3WriterOptions options, const V3Clock* clock) {
    if (options.journal_native_io_probe)
        return std::unexpected("v3writer.native_probe_resume_unsupported");
    const auto anchor = capture.native_anchor();
    if (!capture || !anchor) return std::unexpected("recovery.anchor_missing");
    return ContinueOwnedMaterial(capture.path(), capture.bytes(), *anchor, &capture, std::move(options), clock);
}
std::expected<JournalReadHandle, std::string> V3Writer::CaptureJournal(
    std::optional<std::size_t> max_bytes) const {
    if (!impl_) return std::unexpected("recovery.anchor_missing");
    std::lock_guard lock(impl_->mutex);
    return impl_->journal.Capture(max_bytes);
}

// ---------------------------------------------------------------------------
// 两类行与领域便利
// ---------------------------------------------------------------------------

WriteReceipt V3Writer::AppendMessage(MessageDraft draft, Durability durability) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->broken) {
        return WriteReceipt{WriteReceipt::Status::IoFailed, "", 0, "", "v3writer.broken",
                            "句柄已断,停止提交"};
    }
    return impl_->CommitMessage(std::move(draft), durability);
}

WriteReceipt V3Writer::AppendEvent(EventDraft draft, Durability durability) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->broken) {
        return WriteReceipt{WriteReceipt::Status::IoFailed, "", 0, "", "v3writer.broken",
                            "句柄已断,停止提交"};
    }
    return impl_->CommitEvent(std::move(draft), durability);
}

std::optional<WriteReceipt> V3Writer::AppendPreparedEvent(EventDraftFactory prepare, void* context,
                                                         Durability durability) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->broken) {
        return WriteReceipt{WriteReceipt::Status::IoFailed, "", 0, "", "v3writer.broken",
                            "句柄已断,停止提交"};
    }
    for (unsigned attempt = 0; ; ++attempt) {
        try {
            auto draft = prepare(context);
            if (!draft) return std::nullopt;
            // CommitEvent catches every exception after native append and returns
            // its owned witness. Only pre-I/O bad_alloc can escape to this catch.
            auto receipt = impl_->CommitEvent(std::move(*draft), durability);
            // Never copy allocating receipt strings after a real append.
            return std::optional<WriteReceipt>{std::in_place, std::move(receipt)};
        } catch (const std::bad_alloc&) {
            if (attempt != 0) throw;
        }
    }
}

WriteReceipt V3Writer::AdmitMessages(std::vector<std::string> message_ids,
                                     Durability durability) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->broken) {
        return WriteReceipt{WriteReceipt::Status::IoFailed, "", 0, "", "v3writer.broken",
                            "句柄已断,停止提交"};
    }
    // 锁内构造追加链并提交;落稳后 CommitEvent 统一重放内存视图。
    return impl_->AdmitLocked(message_ids, durability);
}

V3Writer::ReduceToolPreviewsResult V3Writer::ReduceToolPreviews(
    std::uint64_t new_budget_bytes, std::string_view input_hash,
    std::uint64_t estimated_tokens_before, std::uint64_t estimated_tokens_after,
    const std::vector<PreviewReplacement>& replacements,
    const std::vector<std::string>& pairing_check_refs, Durability durability) {
    ReduceToolPreviewsResult result;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->broken) {
        result.reduced_event = WriteReceipt{WriteReceipt::Status::IoFailed, "", 0, "",
                                            "v3writer.broken", "句柄已断,停止提交"};
        return result;
    }
    if (replacements.empty()) {
        result.error = "v3reducer.empty_replacements: 至少替换一条 tool 消息";
        return result;
    }
    if (new_budget_bytes >= impl_->context.preview_budget_bytes) {
        result.error = "v3reducer.not_a_reduction: 新档位须低于当前档位(只降不升,§4.38)";
        return result;
    }
    // 源链上的原消息:从账上取身份(须为已在当前链上的 tool 消息),不凭
    // 调用方复述——身份对不上宁可拒收,不造错链。
    std::unordered_map<std::string, nlohmann::json> originals;
    {
        auto capture = impl_->journal.Capture();
        if (!capture) {
            result.error = "v3reducer.read_failed: 原账读不齐";
            return result;
        }
        auto raw_lines = RecoveryStreamLines(capture->bytes(), std::nullopt, true);
        const auto closed = capture->Close();
        if (!raw_lines || !closed) {
            result.error = "v3reducer.read_failed: 原账读不齐";
            return result;
        }
        for (const auto& raw : *raw_lines) {
            auto line = nlohmann::json::parse(raw, nullptr, false);
            if (line.is_discarded() || line.at("type").get<std::string>() != "message") {
                continue;
            }
            std::string ec, msg;
            auto parsed = MessageLine::FromJsonStrict(line, &ec, &msg);
            if (parsed.has_value() &&
                parsed->message.value("role", "") == "tool") {
                originals.emplace(line.at("messageId").get<std::string>(), line);
            }
        }
    }
    std::unordered_set<std::string> in_chain;
    for (const auto& node : impl_->context.chain) {
        in_chain.insert(node.message_ref);
    }
    // 1. 派生消息先落稳(不接纳;接纳由降档提交事件换链完成)。
    std::vector<std::string> replacement_ids;
    for (const auto& replacement : replacements) {
        auto it = originals.find(replacement.original_message_id);
        if (it == originals.end()) {
            result.error = "v3reducer.original_not_tool: 原消息不在账上或不是 tool 消息: " +
                           replacement.original_message_id;
            return result;
        }
        if (in_chain.count(replacement.original_message_id) == 0) {
            result.error = "v3reducer.original_not_in_chain: 原消息不在当前上下文链上: " +
                           replacement.original_message_id;
            return result;
        }
        const auto& original = it->second;
        MessageDraft derived;
        // 保留原 turnId/stepId/actionId/tool_call_id 与结果选用引用(§4.38)。
        if (original.contains("turnId") && original.at("turnId").is_string()) {
            derived.turn_id = original.at("turnId").get<std::string>();
        }
        if (original.contains("stepId") && original.at("stepId").is_string()) {
            derived.step_id = original.at("stepId").get<std::string>();
        }
        if (original.contains("actionId") && original.at("actionId").is_string()) {
            derived.action_id = original.at("actionId").get<std::string>();
        }
        derived.purpose = MessagePurpose::Conversation;
        derived.origin = MessageOrigin::ContextRuntime;  // 派生展示版本,非新执行
        derived.message = nlohmann::json::object(
            {{"role", "tool"},
             {"tool_call_id", derived.action_id.value_or(std::string())},
             {"content", replacement.new_content}});
        derived.caused_by_event_ref = replacement.caused_by_event_ref;
        derived.source_tool_message_ref = replacement.original_message_id;
        if (original.contains("resultSelectionRef") &&
            original.at("resultSelectionRef").is_string()) {
            derived.result_selection_ref = original.at("resultSelectionRef").get<std::string>();
        }
        WriteReceipt receipt = impl_->CommitMessage(std::move(derived), durability);
        if (receipt.status != WriteReceipt::Status::Committed) {
            result.replacement_messages.push_back(receipt);
            result.error = "v3reducer.message_failed: " + receipt.error_code + " " +
                           receipt.error_message;
            return result;
        }
        result.replacement_messages.push_back(receipt);
        replacement_ids.push_back(receipt.id);
    }
    // 2. 新链:原消息节点换派生消息,后续节点重接(§4.38 示例链)。
    std::vector<ChainNode> new_chain;
    std::unordered_map<std::string, std::string> swap;
    for (std::size_t i = 0; i < replacements.size(); ++i) {
        swap[replacements[i].original_message_id] = replacement_ids[i];
    }
    std::optional<std::string> prev;
    for (const auto& node : impl_->context.chain) {
        std::string ref = node.message_ref;
        auto swapped = swap.find(ref);
        if (swapped != swap.end()) {
            ref = swapped->second;
        }
        new_chain.push_back(ChainNode{ref, prev});
        prev = ref;
    }
    nlohmann::json replacement_refs = nlohmann::json::array();
    for (const auto& id : replacement_ids) {
        replacement_refs.push_back(id);
    }
    nlohmann::json pairing = nlohmann::json::array();
    for (const auto& ref : pairing_check_refs) {
        pairing.push_back(ref);
    }
    // 3. 原子提交 context.tool_previews.reduced(完整新链,revision +1)。
    EventDraft draft;
    draft.kind = EventKindV3::ContextToolPreviewsReduced;
    draft.payload = nlohmann::json::object(
        {{"contextId", impl_->context.context_id},
         {"beforeRevision", impl_->context.revision},
         {"afterRevision", impl_->context.revision + 1},
         {"oldPreviewBudget", impl_->context.preview_budget_bytes},
         {"newPreviewBudget", new_budget_bytes},
         {"replacementRefs", replacement_refs},
         {"contextChain", ChainToJson(new_chain)},
         {"inputHash", std::string(input_hash)},
         {"estimatedTokensBefore", estimated_tokens_before},
         {"estimatedTokensAfter", estimated_tokens_after},
         {"pairingCheckRefs", pairing}});
    result.reduced_event = impl_->CommitEvent(std::move(draft), durability);
    result.ok = result.reduced_event.status == WriteReceipt::Status::Committed;
    if (!result.ok) {
        result.error = "v3reducer.commit_failed: " + result.reduced_event.error_code + " " +
                       result.reduced_event.error_message;
    }
    return result;
}

V3Writer::SwitchSystemResult V3Writer::SwitchSystem(std::string_view new_system_content,
                                                    nlohmann::json change_payload,
                                                    MessageOrigin origin, Durability durability) {
    // 调用方已持锁由各步内部自理;三步各自独立提交,失败即停。
    SwitchSystemResult result;
    std::optional<nlohmann::json> inherited_bindings;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->broken) {
            result.change_event = WriteReceipt{WriteReceipt::Status::IoFailed, "", 0, "",
                                               "v3writer.broken", "句柄已断,停止提交"};
            return result;
        }
        // 1. system.change:缘由、旧 system 引用、目标设置版本(§4.3)。
        if (!change_payload.contains("cause") || !change_payload.contains("settingsVersion")) {
            result.change_event = WriteReceipt{WriteReceipt::Status::Rejected, "", 0, "",
                                               "v3writer.missing_change_cause",
                                               "change_payload 须含 cause 与 settingsVersion"};
            return result;
        }
        nlohmann::json payload = change_payload;
        if (const auto binding = impl_->system_host_bindings.find(impl_->context.system_message_ref);
            binding != impl_->system_host_bindings.end()) {
            inherited_bindings = binding->second;
            payload["hostBindings"] = *inherited_bindings;
        }
        payload["oldSystemMessageRef"] = impl_->context.system_message_ref;
        if (!payload.contains("systemChanged")) {
            payload["systemChanged"] = true;
        }
        EventDraft change;
        change.kind = EventKindV3::SystemChange;
        change.payload = std::move(payload);
        result.change_event = impl_->CommitEvent(std::move(change), durability);
        if (result.change_event.status != WriteReceipt::Status::Committed) {
            return result;
        }
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        // 2. 新 system 消息:完整拼装正文,回指变更事件(§4.3)。
        MessageDraft system_draft;
        system_draft.purpose = MessagePurpose::Conversation;
        system_draft.origin = origin;
        system_draft.system_meta = nlohmann::json::object(
            {{"cause", change_payload.value("cause", std::string("settings_changed"))},
             {"changeEventRef", result.change_event.id},
             {"settingsVersion", change_payload.value("settingsVersion", nlohmann::json(0))},
             {"systemChanged", change_payload.value("systemChanged", true)}});
        if (inherited_bindings) (*system_draft.system_meta)["hostBindings"] = *inherited_bindings;
        system_draft.message = nlohmann::json::object(
            {{"role", "system"}, {"content", std::string(new_system_content)}});
        result.system_message = impl_->CommitMessage(std::move(system_draft), durability);
        if (result.system_message.status != WriteReceipt::Status::Committed) {
            return result;
        }
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        // 3. context.system.applied:链根换新 system,后续节点重接(§4.30)。
        std::vector<ChainNode> new_chain;
        new_chain.push_back(
            ChainNode{result.system_message.id, std::nullopt});
        for (std::size_t i = 1; i < impl_->context.chain.size(); ++i) {
            new_chain.push_back(ChainNode{impl_->context.chain[i].message_ref,
                                          new_chain.back().message_ref});
        }
        const std::uint64_t before = impl_->context.revision;
        EventDraft apply;
        apply.kind = EventKindV3::ContextSystemApplied;
        apply.payload = nlohmann::json::object(
            {{"contextId", impl_->context.context_id},
             {"beforeRevision", before},
             {"afterRevision", before + 1},
             {"rootMessageRef", result.system_message.id},
             {"contextChain", ChainToJson(new_chain)}});
        if (inherited_bindings) apply.payload["hostBindings"] = *inherited_bindings;
        result.apply_event = impl_->CommitEvent(std::move(apply), durability);
        // 落稳后 CommitEvent 统一重放视图:链根已换新 system、revision 前移。
    }
    return result;
}

WriteReceipt V3Writer::PrepareRequest(std::string_view request_id, std::string_view turn_id,
                                      std::string_view step_id, std::string_view purpose,
                                      std::string_view system_message_ref,
                                      const std::vector<std::string>& input_message_refs,
                                      nlohmann::json provider_snapshot,
                                      std::optional<std::string> compact_id,
                                      Durability durability,
                                      std::optional<std::string> parent_turn_id) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->broken) {
        return WriteReceipt{WriteReceipt::Status::IoFailed, "", 0, "", "v3writer.broken",
                            "句柄已断,停止提交"};
    }
    // 引用先落稳才许发(§4.4):空数组、找不到的引用不能"从历史猜一份"。
    if (impl_->message_ids.count(std::string(system_message_ref)) == 0) {
        return WriteReceipt{WriteReceipt::Status::Rejected, "", 0, "", "v3writer.dangling_ref",
                            "systemMessageRef 未落稳: " + std::string(system_message_ref)};
    }
    nlohmann::json inputs = nlohmann::json::array();
    for (const auto& id : input_message_refs) {
        if (impl_->message_ids.count(id) == 0) {
            return WriteReceipt{WriteReceipt::Status::Rejected, "", 0, "",
                                "v3writer.dangling_ref", "inputMessageRefs 未落稳: " + id};
        }
        inputs.push_back(id);
    }
    EventDraft draft;
    draft.kind = EventKindV3::ModelRequestPrepared;
    draft.turn_id = std::string(turn_id);
    draft.parent_turn_id = std::move(parent_turn_id);
    draft.step_id = std::string(step_id);
    draft.request_id = std::string(request_id);
    draft.compact_id = compact_id;
    draft.payload = nlohmann::json::object(
        {{"purpose", std::string(purpose)},
         {"contextId", impl_->context.context_id},
         {"contextRevision", impl_->context.revision},
         {"systemMessageRef", std::string(system_message_ref)},
         {"inputMessageRefs", inputs},
         {"readThroughSeq", impl_->next_seq - 1},
         {"readThroughHash", impl_->last_hash}});
    for (auto it = provider_snapshot.begin(); it != provider_snapshot.end(); ++it) {
        draft.payload[it.key()] = it.value();
    }
    return impl_->CommitEvent(std::move(draft), durability);
}

WriteReceipt V3Writer::BeginStreamResponse(std::string_view request_id,
                                           std::string_view stream_id, std::string_view turn_id,
                                           std::string_view step_id,
                                           std::string_view reserved_message_id,
                                           Durability durability) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->broken) {
        return WriteReceipt{WriteReceipt::Status::IoFailed, "", 0, "", "v3writer.broken",
                            "句柄已断,停止提交"};
    }
    EventDraft draft;
    draft.kind = EventKindV3::ModelResponseStarted;
    draft.turn_id = std::string(turn_id);
    draft.step_id = std::string(step_id);
    draft.request_id = std::string(request_id);
    draft.payload = nlohmann::json::object(
        {{"requestId", std::string(request_id)},
         {"streamId", std::string(stream_id)},
         {"messageId", std::string(reserved_message_id)}});
    return impl_->CommitEvent(std::move(draft), durability);
}

WriteReceipt V3Writer::AppendStreamDelta(std::string_view request_id, std::string_view stream_id,
                                         std::string_view message_id, std::uint64_t sequence,
                                         std::string_view delta_type, nlohmann::json content,
                                         Durability durability) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->broken) {
        return WriteReceipt{WriteReceipt::Status::IoFailed, "", 0, "", "v3writer.broken",
                            "句柄已断,停止提交"};
    }
    EventDraft draft;
    draft.kind = EventKindV3::ModelResponseDelta;
    draft.request_id = std::string(request_id);
    draft.payload = nlohmann::json::object(
        {{"requestId", std::string(request_id)},
         {"streamId", std::string(stream_id)},
         {"messageId", std::string(message_id)},
         {"sequence", sequence},
         {"deltaType", std::string(delta_type)},
         {"content", std::move(content)}});
    return impl_->CommitEvent(std::move(draft), durability);
}

WriteReceipt V3Writer::CompleteStreamResponse(
    std::string_view request_id, std::string_view stream_id, std::string_view turn_id,
    std::string_view step_id, std::string_view message_id, nlohmann::json message,
    std::string_view provider, std::string_view wire, std::string_view model,
    nlohmann::json response_model, nlohmann::json usage, std::string_view finish_reason,
    MessagePurpose purpose, std::optional<std::string> compact_id,
    std::optional<CompletionStatus> completion_status, Durability durability,
    std::string* completed_event_id) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->broken) {
        return WriteReceipt{WriteReceipt::Status::IoFailed, "", 0, "", "v3writer.broken",
                            "句柄已断,停止提交"};
    }
    // 1. 终态事件:协议终态及片段范围已落稳(§4.43)。
    {
        EventDraft done;
        done.kind = EventKindV3::ModelResponseCompleted;
        done.status = OpStatus::Done;
        done.turn_id = std::string(turn_id);
        done.step_id = std::string(step_id);
        done.request_id = std::string(request_id);
        done.payload = nlohmann::json::object(
            {{"requestId", std::string(request_id)},
             {"streamId", std::string(stream_id)},
             {"messageId", std::string(message_id)},
             {"finishReason", std::string(finish_reason)}});
        WriteReceipt receipt = impl_->CommitEvent(std::move(done), durability);
        if (receipt.status != WriteReceipt::Status::Committed) {
            return receipt;
        }
        if (completed_event_id != nullptr) {
            *completed_event_id = receipt.id;
        }
    }
    // 2. 完整 assistant(预留 id 成行;来源与 usage 自带,§4.44/§4.12)。
    {
        MessageDraft assistant;
        assistant.message_id_override = std::string(message_id);  // 预留 id 成行
        assistant.turn_id = std::string(turn_id);
        assistant.step_id = std::string(step_id);
        assistant.request_id = std::string(request_id);
        assistant.compact_id = compact_id;
        assistant.purpose = purpose;
        assistant.origin = MessageOrigin::SessionRuntime;
        assistant.display = purpose == MessagePurpose::Conversation
                                ? std::optional<DisplayMode>(DisplayMode::Visible)
                                : std::optional<DisplayMode>(DisplayMode::Hidden);
        assistant.message = std::move(message);
        assistant.completion_status = completion_status;
        assistant.provider = std::string(provider);
        assistant.wire = std::string(wire);
        assistant.model = std::string(model);
        assistant.response_model = std::move(response_model);
        assistant.usage = std::move(usage);
        WriteReceipt receipt = impl_->CommitMessage(std::move(assistant), durability);
        if (receipt.status != WriteReceipt::Status::Committed) {
            return receipt;
        }
        // 3. 接纳进当前上下文(compact 内部回复不进 main 链,§4.8)。
        // 返回 message 回执;接纳失败时带回接纳错误。
        if (purpose == MessagePurpose::Conversation) {
            WriteReceipt admit = impl_->AdmitLocked({receipt.id}, durability);
            if (admit.status != WriteReceipt::Status::Committed) {
                return admit;
            }
        }
        return receipt;
    }
}

WriteReceipt V3Writer::InterruptStreamResponse(
    std::string_view request_id, std::string_view stream_id, std::string_view turn_id,
    std::string_view step_id, std::string_view message_id, nlohmann::json message,
    std::string_view provider, std::string_view wire, std::string_view model,
    std::uint64_t received_through, std::optional<nlohmann::json> usage, MessagePurpose purpose,
    std::optional<std::string> compact_id, Durability durability) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->broken) {
        return WriteReceipt{WriteReceipt::Status::IoFailed, "", 0, "", "v3writer.broken",
                            "句柄已断,停止提交"};
    }
    // 1. 定稿事件:固定接收水位(§4.63)。
    {
        EventDraft cancelled;
        cancelled.kind = EventKindV3::ModelResponseCancelled;
        cancelled.status = OpStatus::Cancelled;
        cancelled.turn_id = std::string(turn_id);
        cancelled.step_id = std::string(step_id);
        cancelled.request_id = std::string(request_id);
        cancelled.payload = nlohmann::json::object(
            {{"requestId", std::string(request_id)},
             {"streamId", std::string(stream_id)},
             {"messageId", std::string(message_id)},
             {"receivedThrough", received_through}});
        WriteReceipt receipt = impl_->CommitEvent(std::move(cancelled), durability);
        if (receipt.status != WriteReceipt::Status::Committed) {
            return receipt;
        }
    }
    // 2. 已收到内容组装成正式 interrupted assistant(§1.28/§4.63):
    // 正文保留,未收齐的调用/签名不伪造完整;usage 缺实报为 null 不补 0。
    {
        MessageDraft assistant;
        assistant.message_id_override = std::string(message_id);  // 预留 id 成行
        assistant.turn_id = std::string(turn_id);
        assistant.step_id = std::string(step_id);
        assistant.request_id = std::string(request_id);
        assistant.compact_id = compact_id;
        assistant.purpose = purpose;
        assistant.origin = MessageOrigin::SessionRuntime;
        assistant.display = purpose == MessagePurpose::Conversation
                                ? std::optional<DisplayMode>(DisplayMode::Visible)
                                : std::optional<DisplayMode>(DisplayMode::Hidden);
        assistant.message = std::move(message);
        assistant.completion_status = CompletionStatus::Interrupted;
        assistant.provider = std::string(provider);
        assistant.wire = std::string(wire);
        assistant.model = std::string(model);
        assistant.response_model = nlohmann::json(nullptr);
        assistant.usage = usage.has_value() ? std::move(*usage) : nlohmann::json(nullptr);
        WriteReceipt receipt = impl_->CommitMessage(std::move(assistant), durability);
        if (receipt.status != WriteReceipt::Status::Committed) {
            return receipt;
        }
        if (purpose == MessagePurpose::Conversation) {
            WriteReceipt admit = impl_->AdmitLocked({receipt.id}, durability);
            if (admit.status != WriteReceipt::Status::Committed) {
                return admit;
            }
        }
        return receipt;
    }
}

std::string V3Writer::NewMessageId() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->NextId("msg", 0);
}
std::string V3Writer::NewEventId() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->NextId("evt", 1);
}
std::string V3Writer::NewTurnId() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->NextId("turn", 2);
}
std::string V3Writer::NewCompactTurnId() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->NextId("compact-turn", 2);
}
std::string V3Writer::NewGoalEvalTurnId() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->NextId("goaleval-turn", 2);
}
std::string V3Writer::NewMemoryTurnId() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    // 记忆抽取旁路的内部回合号(取消误报 ESC 单 Bug 2):与 turn/
    // compact-turn/goaleval-turn 共用号池,前缀互不撞名(§4.6 同款纪律)。
    return impl_->NextId("memory-turn", 2);
}
std::string V3Writer::NewBtwTurnId() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->NextId("btw-turn", 2);
}
std::string V3Writer::NewStepId() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->NextId("step", 3);
}
std::string V3Writer::NewRequestId() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->NextId("request", 4);
}
std::string V3Writer::NewStreamId() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->NextId("stream", 5);
}
std::string V3Writer::NewCompactId() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->NextId("compact", 6);
}
std::string V3Writer::NewActionId() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->NextId("action", 7);
}
std::string V3Writer::NewHookDispatchId() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->NextId("hookdispatch", 8);
}
std::string V3Writer::NewTaskId() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->NextId("task", 9);
}

const std::filesystem::path& V3Writer::path() const { return impl_->journal.path(); }
std::uint64_t V3Writer::next_seq() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->next_seq;
}
std::string V3Writer::last_line_hash() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->last_hash;
}
void V3Writer::CloseFile() { (void)Close(); }

bool V3Writer::broken() const { return impl_->broken; }
bool V3Writer::closed() const {
    if (impl_ == nullptr) return true;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->closed;
}
std::optional<trajectory::JournalAppendReceipt> V3Writer::first_unconfirmed_journal_append() const {
    if (impl_ == nullptr) return std::nullopt;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->journal.first_unconfirmed_append();
}
std::optional<trajectory::JournalOwnerUnconfirmed> V3Writer::first_unconfirmed_journal_completion() const {
    if (impl_ == nullptr) return std::nullopt;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto first = impl_->journal.first_unconfirmed();
    if (!first || first->phase != JournalOwnerUnconfirmed::Phase::SemanticCompletion) return std::nullopt;
    return first;
}
const ContextView& V3Writer::context() const { return impl_->context; }
bool V3Writer::HasMessageId(std::string_view message_id) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->message_ids.count(std::string(message_id)) > 0;
}
const std::string& V3Writer::session_id() const { return impl_->session_id; }
const std::string& V3Writer::run_id() const { return impl_->run_id; }

}  // namespace lubancode::trajectory::v3
