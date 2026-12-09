// v3 compact 运行时接线测试(compact 全链单):RunV3Compact 全链——
// manual/auto 触发与 reason 落档、空闲手动不伪造 protected turn、turn 中途
// 主 turn 不变、连续两次压缩旧摘要入料(§4.41)、只有旧摘要可重压与收益
// 不足拒收、usage 缺失不补 0、§4.64 撞窗整轮回退(8k 目标/不拆整轮/参考
// 尾部移出)与退空拒绝(不空调模型)、no_eligible_history、busy、applied
// 写盘失败的恢复账(候选可查、旧上下文仍有效、未 applied 不生效)。
// 崩溃注入只做到事件账与恢复逻辑;真进程注入跑法留验收单。
#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include <nlohmann/json.hpp>

#include "runtime/v3_compact_runtime.hpp"
#include "trajectory/v3/compact.hpp"
#include "trajectory/v3/tool_action.hpp"
#include "trajectory/v3/result_store.hpp"
#include "trajectory/v3/reader.hpp"
#include "trajectory/v3/writer.hpp"

using namespace lubancode::trajectory::v3;
using lubancode::runtime::V3CompactModelClient;
using lubancode::runtime::V3CompactModelReply;
using lubancode::runtime::V3CompactProfile;
using lubancode::runtime::V3CompactRunInput;
using lubancode::runtime::V3CompactRunResult;

namespace {

class FixedClock : public V3Clock {
public:
    std::int64_t WallMs() const override { return 1759468800000LL; }
};

// 压缩模型桩:回什么、截断与否、usage 给不给都听测试的。
class StubClient : public V3CompactModelClient {
public:
    int calls = 0;
    std::vector<nlohmann::json> last_messages;
    std::function<V3CompactModelReply()> respond = [] {
        return V3CompactModelReply{};
    };

    V3CompactModelReply Send(const std::string& system,
                             const std::vector<nlohmann::json>& messages) override {
        (void)system;
        ++calls;
        last_messages = messages;
        return respond();
    }
};

// 合格摘要回复:正文 + 末尾 manifest 围栏(与缺省校验清单同形)。
std::string ManifestReply(const std::string& body, const std::vector<std::string>& open_items,
                          nlohmann::json actions = nlohmann::json::array()) {
    nlohmann::json manifest = nlohmann::json::object(
        {{"goal", "把会话接下去"}, {"constraints", nlohmann::json::array({"不许动旧档"})},
         {"open_items", open_items}, {"next_action", "继续干活"}});
    if (!actions.empty()) manifest["executed_actions"] = std::move(actions);
    return body + "\n```json\n" + manifest.dump() + "\n```\n";
}

struct Harness {
    FixedClock clock;
    std::filesystem::path jsonl;

    explicit Harness(const char* tag) {
        std::filesystem::path dir = std::filesystem::temp_directory_path() /
                                    ("lubancode-v3-compact-runtime-" + std::string(tag));
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
        jsonl = dir / "session.jsonl";
    }

    std::optional<V3Writer> Start(V3WriterOptions options = V3WriterOptions{}) {
        auto writer = V3Writer::Start(jsonl, "20260910-120000-AAAAAA", "run-000001",
                                      "你是 LubanCode。", nlohmann::json::object(), options,
                                      &clock);
        if (!writer.has_value()) {
            return std::nullopt;
        }
        return std::move(*writer);
    }

    // 一轮完整对话(user + assistant)接纳进链,返回两枚消息 id。
    std::pair<std::string, std::string> SeedTurn(V3Writer& writer, const std::string& turn_id,
                                                 const std::string& user_text,
                                                 const std::string& assistant_text = "收到。") {
        MessageDraft user;
        user.turn_id = turn_id;
        user.purpose = MessagePurpose::Conversation;
        user.origin = MessageOrigin::Human;
        user.message = nlohmann::json::object({{"role", "user"}, {"content", user_text}});
        WriteReceipt user_receipt = writer.AppendMessage(std::move(user), Durability::PowerLoss);
        REQUIRE(user_receipt.status == WriteReceipt::Status::Committed);

        MessageDraft assistant;
        assistant.turn_id = turn_id;
        assistant.request_id = "request-seed";
        assistant.provider = "moonshot";
        assistant.wire = "openai-chat-completions";
        assistant.model = "kimi-k2.6";
        assistant.response_model = nlohmann::json("kimi-k2.6");
        assistant.usage = nlohmann::json::object({{"inputTokens", 10}, {"outputTokens", 5}});
        assistant.origin = MessageOrigin::SessionRuntime;
        assistant.message =
            nlohmann::json::object({{"role", "assistant"}, {"content", assistant_text}});
        WriteReceipt assistant_receipt =
            writer.AppendMessage(std::move(assistant), Durability::PowerLoss);
        REQUIRE(assistant_receipt.status == WriteReceipt::Status::Committed);

        REQUIRE(writer.AdmitMessages({user_receipt.id, assistant_receipt.id}).status ==
                WriteReceipt::Status::Committed);
        return {user_receipt.id, assistant_receipt.id};
    }

    // 一轮带工具对的对话:assistant(tool_calls) + tool 消息同 turn 接纳。
    std::pair<std::string, std::string> SeedToolTurn(V3Writer& writer, const std::string& turn_id,
                                                     const std::string& action_id) {
        MessageDraft user;
        user.turn_id = turn_id;
        user.purpose = MessagePurpose::Conversation;
        user.origin = MessageOrigin::Human;
        user.message = nlohmann::json::object({{"role", "user"}, {"content", "查一下"}});
        WriteReceipt user_receipt = writer.AppendMessage(std::move(user), Durability::PowerLoss);
        REQUIRE(user_receipt.status == WriteReceipt::Status::Committed);

        MessageDraft declaration;
        declaration.turn_id = turn_id;
        declaration.action_id = action_id;
        declaration.request_id = "request-seed";
        declaration.provider = "moonshot";
        declaration.wire = "openai-chat-completions";
        declaration.model = "kimi-k2.6";
        declaration.response_model = nlohmann::json(nullptr);
        declaration.usage = nlohmann::json(nullptr);
        declaration.origin = MessageOrigin::SessionRuntime;
        declaration.message = nlohmann::json::object(
            {{"role", "assistant"},
             {"tool_calls", nlohmann::json::array({nlohmann::json::object(
                                {{"id", action_id},
                                 {"function", nlohmann::json::object({{"name", "search"},
                                                                      {"arguments", "{}"}})}})})}});
        WriteReceipt declaration_receipt =
            writer.AppendMessage(std::move(declaration), Durability::PowerLoss);
        REQUIRE(declaration_receipt.status == WriteReceipt::Status::Committed);

        MessageDraft tool;
        tool.turn_id = turn_id;
        tool.action_id = action_id;
        tool.origin = MessageOrigin::SessionRuntime;
        tool.message = nlohmann::json::object(
            {{"role", "tool"}, {"tool_call_id", action_id}, {"content", "结果正文"}});
        WriteReceipt tool_receipt = writer.AppendMessage(std::move(tool), Durability::PowerLoss);
        REQUIRE(tool_receipt.status == WriteReceipt::Status::Committed);

        REQUIRE(writer.AdmitMessages({user_receipt.id, declaration_receipt.id, tool_receipt.id})
                    .status == WriteReceipt::Status::Committed);
        return {user_receipt.id, tool_receipt.id};
    }
};

std::vector<nlohmann::json> ReadJsonLines(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    std::vector<nlohmann::json> lines;
    std::string line;
    while (std::getline(file, line)) {
        if (!line.empty()) {
            lines.push_back(nlohmann::json::parse(line));
        }
    }
    return lines;
}

V3CompactProfile BaseProfile() {
    V3CompactProfile profile;
    profile.provider = "moonshot";
    profile.wire = "openai-chat-completions";
    profile.model = "kimi-k2.6";
    profile.main_provider = "moonshot";
    profile.main_wire = "openai-chat-completions";
    profile.main_model = "kimi-k2.6";
    profile.compact_window_tokens = 0;  // 门禁关:成功链路不掺容量变量
    return profile;
}

V3CompactRunInput ManualInput() {
    V3CompactRunInput input;
    input.trigger = "manual";
    input.reason = "user_command";
    return input;
}

// 大块正文:摘要 + manifest 围栏天然有百余 token 的底,迷你史压了反而
// 涨(收益校验会正当拦下);材料给足体量,压缩才有得赚。
std::string BigText(std::size_t bytes, char fill = 'x') { return std::string(bytes, fill); }

// 找指定 kind 的事件行(全部)。
std::vector<const nlohmann::json*> EventsOf(const std::vector<nlohmann::json>& lines,
                                            const std::string& kind) {
    std::vector<const nlohmann::json*> found;
    for (const auto& line : lines) {
        if (line.value("kind", "") == kind) {
            found.push_back(&line);
        }
    }
    return found;
}

}  // namespace

// ---------------------------------------------------------------------------
// §5.1 验收行:一次 compact 成功(requested、完整 prompt、回复、校验、
// 摘要、applied 引用可闭合)+ 手动空闲不伪造 protected turn + marker 字段。
// ---------------------------------------------------------------------------
TEST_CASE("手动空闲 compact 全链一次成功:八类行闭合,marker 字段落全") {
    Harness harness("full");
    std::string turn1_user, turn1_assistant, turn2_user, turn2_assistant;
    {
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        std::tie(turn1_user, turn1_assistant) =
            harness.SeedTurn(*writer, "turn-000001", BigText(600));
        std::tie(turn2_user, turn2_assistant) =
            harness.SeedTurn(*writer, "turn-000002", BigText(600, 'y'));

        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply("# 交接摘要\n- 用户定了方案又改了方案", {"继续干活"});
            reply.usage = nlohmann::json::object({{"inputTokens", 500}, {"outputTokens", 40}});
            return reply;
        };
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), ManualInput());
        REQUIRE(result.applied);
        CHECK(result.began);
        CHECK(result.terminal_kind == "applied");
        CHECK(result.model_calls == 1);
        CHECK(result.tokens_before > result.tokens_after);
        CHECK(result.tokens_after > 0);
        // 空闲手动:protectedTurnIds 空,不伪造未完成 turn(§4.9)。
        CHECK(writer->context().chain.size() == 2);  // system + 摘要
        CHECK(writer->context().open_compact_ids.empty());
        CHECK(client.last_messages.size() == 5);  // 4 条材料 + 1 条指令
        CHECK(client.last_messages.back().value("role", "") == "user");
    }
    // resume:applied 后从新链重建;候选/内部问答不进链(§4.9)。
    auto continued = V3Writer::Continue(harness.jsonl, V3WriterOptions{});
    REQUIRE(continued.has_value());
    CHECK(continued->context().chain.size() == 2);

    auto lines = ReadJsonLines(harness.jsonl);
    REQUIRE(EventsOf(lines, "compact.requested").size() == 1);
    REQUIRE(EventsOf(lines, "compact.started").size() == 1);
    REQUIRE(EventsOf(lines, "model.request.prepared").size() == 1);
    REQUIRE(EventsOf(lines, "compact.validation.started").size() == 1);
    REQUIRE(EventsOf(lines, "compact.validation.completed").size() == 1);
    REQUIRE(EventsOf(lines, "compact.applied").size() == 1);

    // 候选三件套(D1 延伸):started/completed 恰各一,零 delta 批,
    // 定稿 messageId 与候选 assistant 成行同一枚。
    REQUIRE(EventsOf(lines, "model.response.started").size() == 1);
    REQUIRE(EventsOf(lines, "model.response.completed").size() == 1);
    CHECK(EventsOf(lines, "model.response.delta").empty());
    {
        const auto& started_row = *EventsOf(lines, "model.response.started").front();
        const auto& completed_row = *EventsOf(lines, "model.response.completed").front();
        CHECK(started_row["payload"]["messageId"] == completed_row["payload"]["messageId"]);
        CHECK(completed_row["payload"]["finishReason"] == "end_turn");
        bool candidate_finalized = false;
        const std::string finalized_id = completed_row["payload"]["messageId"].get<std::string>();
        for (const auto& line : lines) {
            if (line.value("type", "") == "message" &&
                line["message"].value("role", "") == "assistant" &&
                line.value("purpose", "") == "compact") {
                candidate_finalized = line.value("messageId", "") == finalized_id;
            }
        }
        CHECK(candidate_finalized);
    }

    const auto& requested = *EventsOf(lines, "compact.requested").front();
    CHECK(requested["payload"]["trigger"] == "manual");
    CHECK(requested["payload"]["reason"] == "user_command");
    CHECK(requested["payload"].contains("requirementsSnapshot"));
    CHECK(requested["turnId"].get<std::string>().rfind("compact-turn-", 0) == 0);
    // 空闲手动:parentTurnId 不假称挂主 turn(§4.6)。
    CHECK((!requested.contains("parentTurnId") || requested["parentTurnId"].is_null()));

    const auto& prepared = *EventsOf(lines, "model.request.prepared").front();
    CHECK(prepared["payload"]["purpose"] == "compact");
    CHECK(prepared["payload"]["inputMessageRefs"].size() == 5);
    // systemMessageRef 指压缩专用 system,不是会话 system(§4.3)。
    bool found_special_system = false;
    std::string special_system_id;
    for (const auto& line : lines) {
        if (line.value("type", "") == "message" && line["message"].value("role", "") == "system" &&
            line.value("purpose", "") == "compact") {
            found_special_system = true;
            special_system_id = line["messageId"];
            CHECK(line.value("origin", "") == "compact_runtime");
        }
    }
    REQUIRE(found_special_system);
    CHECK(prepared["payload"]["systemMessageRef"] == special_system_id);

    // 候选 assistant:usage 原样归属压缩模型,provider/wire/model 齐。
    bool found_candidate = false;
    for (const auto& line : lines) {
        if (line.value("type", "") == "message" && line["message"].value("role", "") == "assistant" &&
            line.value("purpose", "") == "compact") {
            found_candidate = true;
            CHECK(line["usage"]["inputTokens"] == 500);
            CHECK(line.value("provider", "") == "moonshot");
        }
    }
    CHECK(found_candidate);

    const auto& applied = *EventsOf(lines, "compact.applied").front();
    // removed 盖住两轮;retained/protected 空;marker 字段(显示侧压缩
    // 分界线吃的两枚 token 数)必须落全(§4.11)。
    CHECK(applied["payload"]["removedMessageRefs"].size() == 4);
    CHECK(applied["payload"]["removedMessageRefs"][0] == turn1_user);
    CHECK(applied["payload"]["removedMessageRefs"][1] == turn1_assistant);
    CHECK(applied["payload"]["removedMessageRefs"][2] == turn2_user);
    CHECK(applied["payload"]["removedMessageRefs"][3] == turn2_assistant);
    CHECK(applied["payload"]["retainedMessageRefs"].size() == 0);
    CHECK(applied["payload"]["protectedTurnIds"].size() == 0);
    CHECK(applied["payload"]["contextTokensBefore"].is_number_unsigned());
    CHECK(applied["payload"]["contextTokensAfter"].is_number_unsigned());
    CHECK(applied["payload"]["contextTokensAfter"] <
          applied["payload"]["contextTokensBefore"]);
    CHECK(applied["payload"]["tokenMetric"]["estimator"] == "utf8_bytes_div4");
    CHECK(applied["payload"]["trigger"] == "manual");

    // 校验详情留档(§4.8:失败项带详情;通过项也有 checks)。
    const auto& validation = *EventsOf(lines, "compact.validation.completed").front();
    CHECK(validation["payload"]["passed"] == true);
    CHECK(validation["payload"]["checks"].size() >= 6);

    // 读取侧:压缩标记(marker)吃 applied 持久字段(§4.10/§4.11)。
    auto ledger = ReadV3Ledger(harness.jsonl);
    REQUIRE(ledger.has_value());
    const HistoryTimeline timeline = ProjectHistoryTimeline(*ledger);
    REQUIRE(timeline.compact_items.size() == 1);
    const auto& marker =
        timeline.items[timeline.compact_items.begin()->second].compact;
    CHECK(marker.context_tokens_before == applied["payload"]["contextTokensBefore"]);
    CHECK(marker.context_tokens_after == applied["payload"]["contextTokensAfter"]);
    CHECK(marker.removed_message_refs.size() == 4);
    CHECK(marker.trigger == "manual");

    CHECK(VerifyV3File(harness.jsonl).ok);
}

// ---------------------------------------------------------------------------
// §5.1 验收行:turn 中途自动 compact,主 turn ID 不变,内部 turn 不冒充
// 真人回合;protectedTurnIds 如实记主 turn。
// ---------------------------------------------------------------------------
TEST_CASE("turn 中途自动 compact:主 turn 保留,内部回合挂 parentTurnId") {
    Harness harness("midturn");
    std::string open_user, open_assistant;
    {
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-000001", BigText(600));
        std::tie(open_user, open_assistant) =
            harness.SeedTurn(*writer, "turn-000002", BigText(600, 'y'));

        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply("# 摘要\n- 旧一轮已并入", {});
            reply.usage = nlohmann::json(nullptr);  // provider usage 缺失
            return reply;
        };
        V3CompactRunInput input;
        input.trigger = "auto";
        input.reason = "pre_send_overflow";
        input.parent_turn_id = "turn-000002";
        input.protected_turn_ids = {"turn-000002"};
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), std::move(input));
        REQUIRE(result.applied);

        // 主 turn 的消息原样保留在新链尾,ID 不变;摘要接 system。
        REQUIRE(writer->context().chain.size() == 4);
        CHECK(writer->context().chain[1].message_ref != open_user);   // 摘要在前
        CHECK(writer->context().chain[2].message_ref == open_user);   // 主 turn 原序
        CHECK(writer->context().chain[3].message_ref == open_assistant);
    }
    auto lines = ReadJsonLines(harness.jsonl);
    const auto& requested = *EventsOf(lines, "compact.requested").front();
    CHECK(requested["payload"]["trigger"] == "auto");
    CHECK(requested["payload"]["reason"] == "pre_send_overflow");
    CHECK(requested["parentTurnId"] == "turn-000002");
    const auto& applied = *EventsOf(lines, "compact.applied").front();
    CHECK(applied["payload"]["protectedTurnIds"].size() == 1);
    CHECK(applied["payload"]["protectedTurnIds"][0] == "turn-000002");
    CHECK(applied["payload"]["retainedMessageRefs"].size() == 2);
    CHECK(applied["payload"]["removedMessageRefs"].size() == 2);
    // usage 缺失:候选 assistant 的 usage 键为 null,不补 0(§5.1)。
    for (const auto& line : lines) {
        if (line.value("type", "") == "message" && line["message"].value("role", "") == "assistant" &&
            line.value("purpose", "") == "compact") {
            REQUIRE(line.contains("usage"));
            CHECK(line["usage"].is_null());
        }
    }
    CHECK(VerifyV3File(harness.jsonl).ok);
}

// ---------------------------------------------------------------------------
// §5.1 验收行:连续两次 compact——第二次请求读入当前旧摘要并合并后续
// 可压缩历史;成功后新摘要替换旧摘要,链上只有一份生效摘要;两处标记
// 各有数字与范围。
// ---------------------------------------------------------------------------
TEST_CASE("连续两次 compact:旧摘要入料,新摘要替换,不叠摘要") {
    Harness harness("twice");
    std::string summary1_id;
    std::string turn3_user;
    {
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-000001", BigText(600));
        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply("# 第一份摘要\n- 第一轮已并入", {});
            return reply;
        };
        const V3CompactRunResult first =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), ManualInput());
        REQUIRE(first.applied);
        summary1_id = writer->context().chain[1].message_ref;

        // 新增一轮,再压第二次:请求材料必须包含 Q1(§4.41)。
        std::tie(turn3_user, std::ignore) =
            harness.SeedTurn(*writer, "turn-000002", BigText(600, 'y'));
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply("# 第二份摘要\n- 合并了第一份摘要与新历史", {});
            return reply;
        };
        const V3CompactRunResult second =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), ManualInput());
        REQUIRE(second.applied);

        // 链上:system + 新摘要(只此一份);旧摘要退出链。
        REQUIRE(writer->context().chain.size() == 2);
        CHECK(writer->context().chain[1].message_ref != summary1_id);
    }
    auto lines = ReadJsonLines(harness.jsonl);
    // 第二次的 prepared:inputMessageRefs 包含旧摘要 id 与新增历史
    //(材料清单里,Q1 无永久保留特权)。
    const auto prepared_all = EventsOf(lines, "model.request.prepared");
    REQUIRE(prepared_all.size() == 2);
    bool second_reads_q1 = false;
    bool second_reads_new_turn = false;
    for (const auto ref : prepared_all[1]->at("payload").at("inputMessageRefs")) {
        if (ref.is_string() && ref.get<std::string>() == summary1_id) {
            second_reads_q1 = true;
        }
        if (ref.is_string() && ref.get<std::string>() == turn3_user) {
            second_reads_new_turn = true;
        }
    }
    CHECK(second_reads_q1);
    CHECK(second_reads_new_turn);
    // 第二次的 applied:removed 含旧摘要;两枚 applied 各有 token 数字。
    const auto applied_all = EventsOf(lines, "compact.applied");
    REQUIRE(applied_all.size() == 2);
    bool removed_q1 = false;
    for (const auto ref : applied_all[1]->at("payload").at("removedMessageRefs")) {
        if (ref.is_string() && ref.get<std::string>() == summary1_id) {
            removed_q1 = true;
        }
    }
    CHECK(removed_q1);
    CHECK(applied_all[0]->at("payload").contains("contextTokensBefore"));
    CHECK(applied_all[1]->at("payload").contains("contextTokensBefore"));
    // 读取侧:两处压缩标记,各有数字(§4.11 多次压缩各显示各次)。
    auto ledger = ReadV3Ledger(harness.jsonl);
    REQUIRE(ledger.has_value());
    const HistoryTimeline timeline = ProjectHistoryTimeline(*ledger);
    CHECK(timeline.compact_items.size() == 2);
    CHECK(VerifyV3File(harness.jsonl).ok);
}

// ---------------------------------------------------------------------------
// §5.1 验收行:只有旧摘要可压缩——不误报无材料,可评估重压;收益不足
// 则拒收停止,不反复空转。
// ---------------------------------------------------------------------------
TEST_CASE("只有旧摘要可压缩:重压资格与收益不足拒收") {
    SUBCASE("更短的新摘要 -> 重压成功,removed 只有旧摘要") {
        Harness harness("resummarize");
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-000001", BigText(600));
        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply(
                "# 摘要\n- 冗长的一大段内容,压过一次之后还是留了不少细节,"
                "足以让第二次压缩有明确的收益空间", {});
            return reply;
        };
        REQUIRE(lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), ManualInput())
                    .applied);
        const std::string q1 = writer->context().chain[1].message_ref;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply("# 更短的摘要", {});
            return reply;
        };
        const V3CompactRunResult second =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), ManualInput());
        REQUIRE(second.applied);  // 不是 no_eligible_history(§4.41)
        CHECK(second.model_calls == 1);
        auto lines = ReadJsonLines(harness.jsonl);
        const auto& applied = *EventsOf(lines, "compact.applied").back();
        REQUIRE(applied["payload"]["removedMessageRefs"].size() == 1);
        CHECK(applied["payload"]["removedMessageRefs"][0] == q1);
    }
    SUBCASE("压不小 -> 收益不足拒收,不空转") {
        Harness harness("nogain");
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-000001", BigText(600));
        StubClient client;
        const std::string long_reply = ManifestReply(
            "# 摘要\n- 这一版摘要写得非常长,几乎追平原始对话的体量,"
            "压了等于没压,还占地方,应当被收益校验拦下来", {});
        client.respond = [&long_reply] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = long_reply;
            return reply;
        };
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), ManualInput());
        REQUIRE(result.applied);
        // 第二次同一副牌重洗:候选没变小 -> benefit 不过 -> rejected。
        // 后缀要压过旧摘要落档时的 JSON 外壳开销,收益账才一定为负。
        client.respond = [&long_reply] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = long_reply + BigText(200, 'n');
            return reply;
        };
        const V3CompactRunResult second =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), ManualInput());
        REQUIRE(!second.applied);
        CHECK(second.terminal_kind == "rejected");
        CHECK(second.reason == "validation_failed");
        // 校验详情里能看到 benefit 没过与数字(§4.8 失败项带证据)。
        auto lines = ReadJsonLines(harness.jsonl);
        const auto& validation = *EventsOf(lines, "compact.validation.completed").back();
        bool benefit_failed_with_detail = false;
        for (const auto& check : validation["payload"]["checks"]) {
            if (check["code"] == "benefit" && !check["passed"].get<bool>() &&
                check.contains("detail")) {
                benefit_failed_with_detail = true;
            }
        }
        CHECK(benefit_failed_with_detail);
        // 旧上下文仍有效:链没换。
        CHECK(writer->context().chain.size() == 2);
    }
}

// ---------------------------------------------------------------------------
// §4.64:撞窗整轮回退——本地预检不过先移出仅供参考的保留尾部,再从
// 可压缩历史最新一轮起整轮移出(8k 目标可退出多轮);不拆工具组;
// 回退事件落档;退空仍不过则 rejected,一次模型都不调。
// ---------------------------------------------------------------------------
TEST_CASE("撞窗整轮回退:8k 目标退出多轮,整轮不拆,事件落档") {
    Harness harness("retreat");
    std::string turn1_user, turn2_user, turn3_user;
    {
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        // 三轮各 ~8 KiB 正文(粗估 ~2k token):8192 的目标要退出两轮才够。
        const std::string chunk(8192, 'x');
        std::tie(turn1_user, std::ignore) =
            harness.SeedTurn(*writer, "turn-000001", chunk, chunk);
        std::tie(turn2_user, std::ignore) =
            harness.SeedTurn(*writer, "turn-000002", chunk, chunk);
        std::tie(turn3_user, std::ignore) =
            harness.SeedTurn(*writer, "turn-000003", chunk, chunk);

        V3CompactProfile profile = BaseProfile();
        profile.compact_window_tokens = 6000;  // 全量输入装不下;退两轮后装得下
        profile.compact_output_reserve_tokens = 64;
        profile.compact_margin_tokens = 64;

        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply("# 摘要\n- 前两轮已并入", {});
            return reply;
        };
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, profile, ManualInput());
        REQUIRE(result.applied);
        CHECK(result.retreat_steps == 1);  // 一步修订退出多轮(单轮不足 8k)
        CHECK(result.gate_checked);
    }
    auto lines = ReadJsonLines(harness.jsonl);
    const auto retreated = EventsOf(lines, "compact.range.retreated");
    REQUIRE(retreated.size() == 1);
    const auto& event = *retreated.front();
    CHECK(event["payload"]["planRevision"] == 1);
    CHECK(event["payload"]["lastFailedRequestId"].is_null());  // 本地预检
    CHECK(event["payload"]["estimatedInputTokensAfter"] <
          event["payload"]["estimatedInputTokensBefore"]);
    CHECK(event["payload"]["retreatTargetTokens"] == 8192);
    // 整轮退出:turn-3 与 turn-2 各自的全部消息都在退出清单里,不拆轮。
    REQUIRE(event["payload"]["retreatedTurnIds"].size() == 2);
    CHECK(event["payload"]["retreatedTurnIds"][0] == "turn-000003");
    CHECK(event["payload"]["retreatedTurnIds"][1] == "turn-000002");
    CHECK(event["payload"]["retreatedMessageRefs"].size() == 4);
    // started 与 applied 的口径一致:removed 只剩第一轮,退出者进 retained。
    const auto& applied = *EventsOf(lines, "compact.applied").front();
    CHECK(applied["payload"]["removedMessageRefs"].size() == 2);
    CHECK(applied["payload"]["removedMessageRefs"][0] == turn1_user);
    CHECK(applied["payload"]["retainedMessageRefs"].size() == 4);
    CHECK(applied["payload"]["retainedMessageRefs"][0] == turn2_user);
    CHECK(applied["payload"]["retainedMessageRefs"][2] == turn3_user);
    // 回退先行:retreated 在 started 之前(seq 序)。
    const auto& started = *EventsOf(lines, "compact.started").front();
    CHECK(retreated.front()->at("seq").get<std::uint64_t>() < started["seq"].get<std::uint64_t>());
    CHECK(VerifyV3File(harness.jsonl).ok);
}

TEST_CASE("撞窗回退:保留尾部先移出参考,工具组不拆") {
    Harness harness("retreat-tool");
    std::string tool_user, tool_result, open_user;
    {
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-000001", BigText(600));
        std::tie(tool_user, tool_result) =
            harness.SeedToolTurn(*writer, "turn-000002", "action-000001");
        std::tie(open_user, std::ignore) =
            harness.SeedTurn(*writer, "turn-000003", std::string(4096, 'y'));

        V3CompactProfile profile = BaseProfile();
        // turn-000003 是受保护的开放轮:先作参考尾部进输入,撞窗后整段
        // 移出参考(§4.64 第一步);移出后装得下——工具轮不参与回退,
        // 配对整轮留在压缩材料里。
        profile.compact_window_tokens = 1500;
        profile.compact_output_reserve_tokens = 64;
        profile.compact_margin_tokens = 64;
        profile.min_retreat_tokens = 64;

        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply("# 摘要\n- 旧一轮与工具轮已并入", {});
            return reply;
        };
        V3CompactRunInput input = ManualInput();
        input.protected_turn_ids = {"turn-000003"};
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, profile, std::move(input));
        REQUIRE(result.applied);
        CHECK(result.retreat_steps == 1);
    }
    auto lines = ReadJsonLines(harness.jsonl);
    // 回退事件:参考移出(无 turn 退出、参考清单清空),估算确实变小。
    const auto retreated = EventsOf(lines, "compact.range.retreated");
    REQUIRE(retreated.size() == 1);
    CHECK(retreated.front()->at("payload").at("retreatedTurnIds").size() == 0);
    CHECK(retreated.front()->at("payload").at("retreatedMessageRefs").size() == 0);
    CHECK(retreated.front()->at("payload").at("referenceMessageRefs").size() == 0);
    CHECK(retreated.front()->at("payload").at("estimatedInputTokensAfter") <
          retreated.front()->at("payload").at("estimatedInputTokensBefore"));
    const auto& applied = *EventsOf(lines, "compact.applied").front();
    // removed 覆盖旧一轮 + 整个工具轮(声明与结果同侧,不拆组)。
    const auto removed = applied["payload"]["removedMessageRefs"];
    CHECK(removed.size() == 5);
    bool removed_tool_user = false;
    bool removed_tool_result = false;
    for (const auto& ref : removed) {
        if (ref == tool_user) removed_tool_user = true;
        if (ref == tool_result) removed_tool_result = true;
    }
    CHECK(removed_tool_user);
    CHECK(removed_tool_result);
    // 开放轮原样保留(retained = 参考移出后仍在链尾),消息 ID 不变。
    CHECK(applied["payload"]["retainedMessageRefs"].size() == 2);
    CHECK(applied["payload"]["retainedMessageRefs"][0] == open_user);
    CHECK(applied["payload"]["protectedTurnIds"].size() == 1);
    CHECK(VerifyV3File(harness.jsonl).ok);
}

TEST_CASE("退空仍装不下:rejected 收场,一次模型都不调") {
    Harness harness("exhausted");
    auto writer = harness.Start();
    REQUIRE(writer.has_value());
    harness.SeedTurn(*writer, "turn-000001", std::string(8192, 'z'), std::string(8192, 'z'));

    V3CompactProfile profile = BaseProfile();
    profile.compact_window_tokens = 64;  // 怎么退都装不下
    profile.compact_output_reserve_tokens = 0;
    profile.compact_margin_tokens = 0;

    StubClient client;
    const V3CompactRunResult result =
        lubancode::runtime::RunV3Compact(*writer, client, profile, ManualInput());
    REQUIRE(!result.applied);
    CHECK(result.terminal_kind == "rejected");
    CHECK(((result.reason == "input_capacity_exceeded") ||
           (result.reason == "retreat_budget_exhausted")));
    CHECK(result.model_calls == 0);  // 不发请求碰运气(§4.64)
    auto lines = ReadJsonLines(harness.jsonl);
    CHECK(EventsOf(lines, "model.request.prepared").empty());
    // 终态落档:requested + retreated(s) + rejected,链没换。
    CHECK(EventsOf(lines, "compact.rejected").size() == 1);
    CHECK(writer->context().chain.size() == 3);  // system + user + assistant
    CHECK(VerifyV3File(harness.jsonl).ok);
}

// ---------------------------------------------------------------------------
// §4.9/§5.1:无可压缩历史(空链/全是受保护 turn)明确拒绝,不调模型。
// ---------------------------------------------------------------------------
TEST_CASE("空历史与全受保护:no_eligible_history,不空调模型") {
    SUBCASE("只有 system") {
        Harness harness("empty");
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        StubClient client;
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), ManualInput());
        CHECK(!result.applied);
        CHECK(result.terminal_kind == "rejected");
        CHECK(result.reason == "no_eligible_history");
        CHECK(result.model_calls == 0);
    }
    SUBCASE("唯一一轮是受保护 turn") {
        Harness harness("all-protected");
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-000001", "唯一且开放的一轮。");
        V3CompactRunInput input = ManualInput();
        input.protected_turn_ids = {"turn-000001"};
        StubClient client;
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), std::move(input));
        CHECK(result.terminal_kind == "rejected");
        CHECK(result.reason == "no_eligible_history");
        CHECK(result.model_calls == 0);
    }
}

// ---------------------------------------------------------------------------
// 摘要缺必需字段(§5.1):校验失败有详情;不 applied、不改链;截断候选
// 标 incomplete 也不 applied(§4.39)。
// ---------------------------------------------------------------------------
TEST_CASE("校验失败:缺 manifest 有详情;截断候选不采用") {
    SUBCASE("缺 manifest 围栏 -> content_structure 不过") {
        Harness harness("badfence");
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-000001", "一轮。");
        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = "一段没有围栏的摘要正文,长度倒是足够,可机器合同缺席,该拒。";
            return reply;
        };
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), ManualInput());
        CHECK(!result.applied);
        CHECK(result.terminal_kind == "rejected");
        CHECK(result.reason == "validation_failed");
        auto lines = ReadJsonLines(harness.jsonl);
        const auto& validation = *EventsOf(lines, "compact.validation.completed").front();
        CHECK(validation["payload"]["passed"] == false);
        bool structure_detail = false;
        for (const auto& check : validation["payload"]["checks"]) {
            if (check["code"] == "content_structure" && !check["passed"].get<bool>() &&
                check.contains("detail")) {
                structure_detail = true;
            }
        }
        CHECK(structure_detail);
        // 候选在档可查;没有 applied;链没换(§5.1"不 applied、不改内存")。
        CHECK(EventsOf(lines, "compact.applied").empty());
        CHECK(writer->context().chain.size() == 3);
    }
    SUBCASE("输出截断 -> 候选标 truncated,不采用") {
        Harness harness("truncated");
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-000001", "一轮。");
        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.truncated = true;  // finish_reason=length
            reply.text = ManifestReply("# 半份摘要", {});
            return reply;
        };
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), ManualInput());
        CHECK(!result.applied);
        auto lines = ReadJsonLines(harness.jsonl);
        // 候选留档且标 incomplete(§4.39:保存原始部分回复,标 incomplete)。
        bool found_truncated_candidate = false;
        for (const auto& line : lines) {
            if (line.value("type", "") == "message" && line["message"].value("role", "") == "assistant" &&
                line.value("purpose", "") == "compact") {
                REQUIRE(line.contains("completionStatus"));
                CHECK(line["completionStatus"] == "truncated");
                found_truncated_candidate = true;
            }
        }
        CHECK(found_truncated_candidate);
        const auto& validation = *EventsOf(lines, "compact.validation.completed").front();
        bool output_limit_failed = false;
        for (const auto& check : validation["payload"]["checks"]) {
            if (check["code"] == "output_limit" && !check["passed"].get<bool>()) {
                output_limit_failed = true;
            }
        }
        CHECK(output_limit_failed);
        CHECK(EventsOf(lines, "compact.applied").empty());
    }
    SUBCASE("空正文 -> 不造空 assistant") {
        Harness harness("emptybody");
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-000001", "一轮。");
        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;  // HTTP 200 后无响应正文一类
            reply.text = " ";
            return reply;
        };
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), ManualInput());
        CHECK(result.terminal_kind == "failed");
        CHECK(result.reason == "empty_compact_response");
        auto lines = ReadJsonLines(harness.jsonl);
        int compact_assistants = 0;
        for (const auto& line : lines) {
            if (line.value("type", "") == "message" && line["message"].value("role", "") == "assistant" &&
                line.value("purpose", "") == "compact") {
                ++compact_assistants;
            }
        }
        CHECK(compact_assistants == 0);  // 只记错误终态,不造空 assistant
    }
}

// ---------------------------------------------------------------------------
// busy(§4.6 一次只运行一个 compact)与模型请求失败(§4.5 failed 态)。
// ---------------------------------------------------------------------------
TEST_CASE("busy 拒收与模型请求失败分型") {
    SUBCASE("已有进行中的 compact -> 不再开场") {
        Harness harness("busy");
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-000001", "一轮。");
        auto open = CompactSession::Begin(*writer, "auto", "threshold", std::nullopt,
                                          nlohmann::json::object({}));
        REQUIRE(open.info.began);
        StubClient client;
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), ManualInput());
        CHECK(!result.began);
        CHECK(result.terminal_kind == "busy");
        CHECK(result.model_calls == 0);
        open.session->Fail(*writer, CompactSession::FailKind::Cancelled, "test_cleanup");
    }
    SUBCASE("模型请求失败 -> compact.failed,候选缺席") {
        Harness harness("providerfail");
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-000001", "一轮。");
        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = false;
            reply.error_code = "provider_error";
            reply.error_detail = "HTTP 200 后 SSE 报错";
            return reply;
        };
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), ManualInput());
        CHECK(!result.applied);
        CHECK(result.terminal_kind == "failed");
        CHECK(result.reason == "provider_error");
        auto lines = ReadJsonLines(harness.jsonl);
        CHECK(EventsOf(lines, "compact.failed").size() == 1);
        // HTTP 200 后 SSE 报错:只记错误终态,不造空 assistant。
        int compact_assistants = 0;
        for (const auto& line : lines) {
            if (line.value("type", "") == "message" && line["message"].value("role", "") == "assistant" &&
                line.value("purpose", "") == "compact") {
                ++compact_assistants;
            }
        }
        CHECK(compact_assistants == 0);
        CHECK(writer->context().chain.size() == 3);
        CHECK(VerifyV3File(harness.jsonl).ok);
    }
}

// ---------------------------------------------------------------------------
// §5.1 崩溃行(事件账与恢复逻辑级,真注入跑法留验收单):applied 写盘
// 失败 -> 旧内存视图不被替换;resume 后候选可查、未 applied 不生效、
// 场上仍有未收口 compact(再来一次 busy)。
// ---------------------------------------------------------------------------
TEST_CASE("applied 写盘失败:摘要在档不生效,恢复后旧上下文仍有效") {
    Harness harness("iofail");
    V3WriterOptions fail_options;
    int commits = 0;
    // 1 system,2 session.started,3 user,4 assistant,5 admit,6 requested,
    // 7 started,8 专用 system,9 prompt,10 prepared,11 response.started,
    // 12 response.completed,13 candidate,14 validation.started,
    // 15 validation.completed,16 摘要,17 applied(注入失败)。
    //(候选走流式三件套,D1 延伸:11-13 三笔。)
    fail_options.inject_io_failure = [&commits]() -> std::optional<std::string> {
        ++commits;
        return commits >= 17 ? std::optional<std::string>("io.injected") : std::nullopt;
    };
    {
        auto writer = harness.Start(fail_options);
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-000001", BigText(600));
        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply("# 摘要\n- 已通过校验", {});
            return reply;
        };
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), ManualInput());
        REQUIRE(!result.applied);
        CHECK(result.reason.rfind("v3writer.injected", 0) == 0);
        // 旧内存视图未被新摘要替换(§4.8:applied 写盘失败不得发布新视图)。
        CHECK(writer->context().chain.size() == 3);
        CHECK(writer->broken());
    }
    // resume:候选与摘要在档可查;没有 applied,旧上下文仍有效。
    auto continued = V3Writer::Continue(harness.jsonl, V3WriterOptions{});
    REQUIRE(continued.has_value());
    CHECK(continued->context().chain.size() == 3);
    REQUIRE(continued->context().open_compact_ids.size() == 1);
    auto ledger = ReadV3Ledger(harness.jsonl);
    REQUIRE(ledger.has_value());
    const ModelContext context = ProjectModelContext(*ledger);
    CHECK(context.open_compact_ids.size() == 1);
    CHECK(context.inputs.size() == 2);  // 旧上下文:user + assistant
    // 候选可查(时间线里 purpose=compact 的 assistant 在档)。
    const HistoryTimeline timeline = ProjectHistoryTimeline(*ledger);
    bool candidate_visible = false;
    for (const auto& item : timeline.items) {
        if (item.kind == HistoryTimeline::Item::Kind::Message &&
            item.message.purpose == MessagePurpose::Compact &&
            item.message.role == MessageRole::Assistant) {
            candidate_visible = true;
        }
    }
    CHECK(candidate_visible);
    // 场上仍有未收口 compact:再来一次 busy(§4.6 恢复边界)。
    StubClient client;
    const V3CompactRunResult retry =
        lubancode::runtime::RunV3Compact(*continued, client, BaseProfile(), ManualInput());
    CHECK(retry.terminal_kind == "busy");
}

namespace {
std::string AppendCurrentUserFixture(V3Writer& writer,
                                     const std::string& text = "Never rerun side effects") {
    MessageDraft draft;
    draft.turn_id = "turn-long";
    draft.origin = MessageOrigin::Human;
    draft.message = {{"role", "user"}, {"content", text}};
    const auto receipt = writer.AppendMessage(std::move(draft), Durability::PowerLoss);
    REQUIRE(receipt.status == WriteReceipt::Status::Committed);
    REQUIRE(writer.AdmitMessages({receipt.id}).status == WriteReceipt::Status::Committed);
    return receipt.id;
}
std::string AppendStepFixture(V3Writer& writer, const std::string& step,
                              bool open_call = false) {
    MessageDraft draft;
    draft.turn_id = "turn-long";
    draft.step_id = step;
    draft.request_id = "request-" + step;
    draft.provider = "test";
    draft.wire = "openai-chat-completions";
    draft.model = "test";
    draft.response_model = nlohmann::json(nullptr);
    draft.usage = nlohmann::json(nullptr);
    draft.origin = MessageOrigin::SessionRuntime;
    draft.message = {{"role", "assistant"}, {"content", BigText(5000)}};
    if (open_call) draft.message["tool_calls"] = nlohmann::json::array({
        {{"id", "action-open"}, {"function", {{"name", "write"}, {"arguments", "{}"}}}}});
    auto receipt = writer.AppendMessage(std::move(draft), Durability::PowerLoss);
    REQUIRE(receipt.status == WriteReceipt::Status::Committed);
    REQUIRE(writer.AdmitMessages({receipt.id}).status == WriteReceipt::Status::Committed);
    return receipt.id;
}
// 带签名/原生 item 的 thinking 块按生产写侧形态落账(trajectory_session
// 主桥的形状:type/text/signature/responses_item),返回消息 id。旧册的
// 签名块误用了 wire 形状(thinking 键),与写侧不符,新册一律走这只。
std::string AppendSignedThinkingMessage(V3Writer& writer, const std::string& turn_id,
                                        std::string signature = "opaque-sig",
                                        nlohmann::json responses_item = nlohmann::json(nullptr)) {
    MessageDraft draft;
    draft.turn_id = turn_id;
    draft.request_id = "request-signed";
    draft.provider = "test";
    draft.wire = "openai-chat-completions";
    draft.model = "test";
    draft.response_model = nlohmann::json(nullptr);
    draft.usage = nlohmann::json(nullptr);
    draft.origin = MessageOrigin::SessionRuntime;
    nlohmann::json content = nlohmann::json::array(
        {{{"type", "thinking"}, {"text", BigText(5000)}, {"signature", std::move(signature)},
          {"responses_item", std::move(responses_item)}},
         {{"type", "text"}, {"text", "带思考的回答"}}});
    draft.message = {{"role", "assistant"}, {"content", std::move(content)}};
    auto receipt = writer.AppendMessage(std::move(draft), Durability::PowerLoss);
    REQUIRE(receipt.status == WriteReceipt::Status::Committed);
    REQUIRE(writer.AdmitMessages({receipt.id}).status == WriteReceipt::Status::Committed);
    return receipt.id;
}
bool NotesStartWith(const V3CompactRunResult& result, const std::string& prefix) {
    for (const auto& note : result.notes) {
        if (note.rfind(prefix, 0) == 0) {
            return true;
        }
    }
    return false;
}
V3CompactRunInput LongTurnInput() {
    auto input = ManualInput();
    input.trigger = "auto";
    input.reason = "pre_send_overflow";
    input.parent_turn_id = "turn-long";
    input.allow_closed_step_compaction = true;
    return input;
}
StubClient StepSummaryClient(nlohmann::json actions = nlohmann::json::array()) {
    StubClient client;
    client.respond = [actions] {
        V3CompactModelReply reply;
        reply.ok = true;
        reply.text = ManifestReply(BigText(200, 's'), {"continue"}, actions);
        return reply;
    };
    return client;
}
}

TEST_CASE("closed old steps retain user input and latest step across resume") {
    Harness harness("closed-steps");
    std::vector<std::string> expected;
    {
        auto writer = harness.Start();
        REQUIRE(writer);
        // Non-numeric identities make sequence-based step arithmetic impossible.
        const auto user = AppendCurrentUserFixture(*writer);
        const auto first = AppendStepFixture(*writer, "step-z");
        const auto second = AppendStepFixture(*writer, "step-a");
        const auto latest = AppendStepFixture(*writer, "step-q");
        auto client = StepSummaryClient();
        auto result = lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), LongTurnInput());
        REQUIRE(result.applied);
        for (const auto& node : writer->context().chain) expected.push_back(node.message_ref);
        CHECK(std::find(expected.begin(), expected.end(), user) != expected.end());
        CHECK(std::find(expected.begin(), expected.end(), latest) != expected.end());
        CHECK(std::find(expected.begin(), expected.end(), first) == expected.end());
        CHECK(std::find(expected.begin(), expected.end(), second) == expected.end());
        const auto lines = ReadJsonLines(harness.jsonl);
        const auto applied = EventsOf(lines, "compact.applied");
        REQUIRE(applied.size() == 1);
        CHECK((*applied.front())["payload"]["stepScope"]["stepIds"] ==
              nlohmann::json::array({"step-z", "step-a"}));
        auto ledger = ReadV3Ledger(harness.jsonl);
        REQUIRE(ledger);
        CHECK(ledger->FindMessage(first) != nullptr);
        CHECK(ledger->FindMessage(second) != nullptr);
    }
    auto resumed = V3Writer::Continue(harness.jsonl, V3WriterOptions{});
    REQUIRE(resumed);
    std::vector<std::string> actual;
    for (const auto& node : resumed->context().chain) actual.push_back(node.message_ref);
    CHECK(actual == expected);
}

TEST_CASE("open tool group stops the old-step prefix without inventing replies") {
    Harness harness("open-step");
    auto writer = harness.Start();
    REQUIRE(writer);
    AppendCurrentUserFixture(*writer);
    const auto old = AppendStepFixture(*writer, "step-old");
    const auto open = AppendStepFixture(*writer, "step-open", true);
    const auto latest = AppendStepFixture(*writer, "step-latest");
    auto client = StepSummaryClient();
    const auto result = lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), LongTurnInput());
    REQUIRE(result.applied);
    std::vector<std::string> refs;
    for (const auto& node : writer->context().chain) refs.push_back(node.message_ref);
    CHECK(std::find(refs.begin(), refs.end(), old) == refs.end());
    CHECK(std::find(refs.begin(), refs.end(), open) != refs.end());
    CHECK(std::find(refs.begin(), refs.end(), latest) != refs.end());
    REQUIRE(!client.last_messages.empty());
    CHECK(client.last_messages.front().value("role", "") == "user");
    for (const auto& message : client.last_messages) CHECK_FALSE(message.contains("tool_calls"));
}

// ---------------------------------------------------------------------------
// 签名/加密思考载荷按阶段分流(修复合同 A/B):可压范围只进摘要材料投影
//(签名/原生 item 不出网、原始账本字节不动);保留尾部按适配层三态——
// 能力未知放行保真回放并如实标注,适配层明证不可才拒(原子性与旧册同
// 款:一次模型都不调、revision 不动)。业务 JSON 的同名键不误报。
// ---------------------------------------------------------------------------
TEST_CASE("签名仅在可压范围:材料投影剥载荷,原始账本保真") {
    Harness harness("signed-material");
    auto writer = harness.Start();
    REQUIRE(writer);
    harness.SeedTurn(*writer, "turn-old", BigText(600));
    const std::string signed_id = AppendSignedThinkingMessage(
        *writer, "turn-old", "opaque-sig",
        nlohmann::json{{"id", "rs_1"}, {"type", "reasoning.encrypted"}, {"encrypted_content", "payload"}});
    auto client = StepSummaryClient();
    const auto result = lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), ManualInput());
    REQUIRE(result.applied);
    // 摘要请求材料:签名/原生 item 不出网;可读思考正文按普通材料留。
    REQUIRE(client.last_messages.size() >= 3);
    bool saw_projected_thinking = false;
    for (const auto& message : client.last_messages) {
        const std::string dump = message.dump();
        CHECK(dump.find("opaque-sig") == std::string::npos);
        CHECK(dump.find("responses_item") == std::string::npos);
        CHECK(dump.find("encrypted_content") == std::string::npos);
        saw_projected_thinking =
            saw_projected_thinking || dump.find("[历史思考记录]") != std::string::npos;
    }
    CHECK(saw_projected_thinking);
    CHECK_FALSE(result.retained_prefix_bound_payload);
    CHECK(NotesStartWith(result, "compact.material.payload_projected"));
    // 原始账本:签名/原生 item 原样在档,一个字节没动。
    auto ledger = ReadV3Ledger(harness.jsonl);
    REQUIRE(ledger);
    const auto* line = ledger->FindMessage(signed_id);
    REQUIRE(line != nullptr);
    CHECK(line->message["content"][0]["signature"] == "opaque-sig");
    CHECK(line->message["content"][0]["responses_item"]["id"] == "rs_1");
    CHECK(line->message["content"][0]["responses_item"]["encrypted_content"] == "payload");
}

TEST_CASE("签名在保留尾部:按适配层裁决分流") {
    bool adapter_refuses = false;
    SUBCASE("能力未知:保真回放并如实标注,不报成不兼容") { adapter_refuses = false; }
    SUBCASE("适配层明证不可:调摘要模型前拒绝") { adapter_refuses = true; }
    Harness harness("signed-retained");
    auto writer = harness.Start();
    REQUIRE(writer);
    harness.SeedTurn(*writer, "turn-old", BigText(900));
    harness.SeedTurn(*writer, "turn-keep", BigText(600, 'y'));
    const std::string signed_id = AppendSignedThinkingMessage(*writer, "turn-keep", "opaque-sig");
    auto input = ManualInput();
    input.protected_turn_ids = {"turn-keep"};
    if (adapter_refuses) {
        input.replay_support = lubancode::runtime::V3CompactReplaySupport::Unsupported;
    }
    const auto revision = writer->context().revision;
    auto client = StepSummaryClient();
    const auto result = lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), input);
    CHECK(result.retained_prefix_bound_payload);
    if (adapter_refuses) {
        CHECK(result.replay_support == lubancode::runtime::V3CompactReplaySupport::Unsupported);
        CHECK_FALSE(result.applied);
        CHECK(result.terminal_kind == "rejected");
        CHECK(result.reason == "compact.replay_prefix_incompatible");
        CHECK(client.calls == 0);
        CHECK(writer->context().revision == revision);
        return;
    }
    CHECK(result.replay_support == lubancode::runtime::V3CompactReplaySupport::Unknown);
    REQUIRE(result.applied);
    CHECK(NotesStartWith(result, "compact.replay.unverified"));
    // 保留尾部进参考材料时同样被投影:签名不出网。
    for (const auto& message : client.last_messages) {
        CHECK(message.dump().find("opaque-sig") == std::string::npos);
    }
    // 原始账本:保留尾部的签名原样在档(保真续接)。
    auto ledger = ReadV3Ledger(harness.jsonl);
    REQUIRE(ledger);
    const auto* line = ledger->FindMessage(signed_id);
    REQUIRE(line != nullptr);
    CHECK(line->message["content"][0]["signature"] == "opaque-sig");
}

TEST_CASE("业务 JSON 的 signature/encrypted_content 键不当思考签名") {
    Harness harness("business-signature");
    auto writer = harness.Start();
    REQUIRE(writer);
    {
        MessageDraft user;
        user.turn_id = "turn-old";
        user.purpose = MessagePurpose::Conversation;
        user.origin = MessageOrigin::Human;
        user.message = nlohmann::json::object({{"role", "user"}, {"content", BigText(900)}});
        const WriteReceipt user_receipt = writer->AppendMessage(std::move(user), Durability::PowerLoss);
        REQUIRE(user_receipt.status == WriteReceipt::Status::Committed);
        MessageDraft declaration;
        declaration.turn_id = "turn-old";
        declaration.request_id = "request-biz";
        declaration.provider = "test";
        declaration.wire = "openai-chat-completions";
        declaration.model = "test";
        declaration.response_model = nlohmann::json(nullptr);
        declaration.usage = nlohmann::json(nullptr);
        declaration.origin = MessageOrigin::SessionRuntime;
        // 工具入参对象里的同名业务键(含空值):旧递归键名扫描会误报。
        declaration.message = nlohmann::json::object(
            {{"role", "assistant"},
             {"tool_calls", nlohmann::json::array({nlohmann::json::object(
                                {{"id", "action-biz"},
                                 {"function", nlohmann::json::object({
                                     {"name", "verify"},
                                     {"arguments", nlohmann::json::object({{"signature", "business-sig"},
                                                                           {"encrypted_content", "xx"},
                                                                           {"empty_signature", ""}})}})}})})}});
        const WriteReceipt declaration_receipt =
            writer->AppendMessage(std::move(declaration), Durability::PowerLoss);
        REQUIRE(declaration_receipt.status == WriteReceipt::Status::Committed);
        MessageDraft tool;
        tool.turn_id = "turn-old";
        tool.action_id = "action-biz";
        tool.origin = MessageOrigin::SessionRuntime;
        tool.message = nlohmann::json::object(
            {{"role", "tool"}, {"tool_call_id", "action-biz"}, {"content", "结果正文"}});
        const WriteReceipt tool_receipt = writer->AppendMessage(std::move(tool), Durability::PowerLoss);
        REQUIRE(tool_receipt.status == WriteReceipt::Status::Committed);
        REQUIRE(writer->AdmitMessages({user_receipt.id, declaration_receipt.id, tool_receipt.id}).status ==
                WriteReceipt::Status::Committed);
    }
    auto client = StepSummaryClient();
    const auto result =
        lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), ManualInput());
    REQUIRE(result.applied);
    CHECK_FALSE(result.retained_prefix_bound_payload);
    CHECK_FALSE(NotesStartWith(result, "compact.material.payload_projected"));
    // 业务参数是材料的一部分,投影不碰:参数原样进摘要请求。
    bool saw_business_key = false;
    for (const auto& message : client.last_messages) {
        saw_business_key = saw_business_key || message.dump().find("business-sig") != std::string::npos;
    }
    CHECK(saw_business_key);
}

// ---------------------------------------------------------------------------
// 工具配对投影:写侧双号落账(assistant.tool_calls[].id 带 provider 原生
// 号、tool 结果消息 tool_call_id 带内部 action 号)是 §4.15/§4.18 的既定
// 形态,配对靠 FoldToolActions 的 providerToolCallId 桥换算——主对话内存
// 组装与压缩后换账(EffectiveConversationFromV3)各做了换算,compact 摘要
// 材料的账本回放漏了,role:"tool" 按内部号原样出网,provider 端查无此号
//(案发 2026-09-22 真机 /compact:"tool result's tool id(action-000001)
// not found",凡带工具调用的会话全链不可用)。三验:双号换算保真、孤儿
// 按文本兜底、同号直配一字不投影。
// ---------------------------------------------------------------------------
TEST_CASE("compact 材料工具配对:双号换算保真,孤儿按文本投影,直配零投影") {
    // 案发轮复刻:user + assistant(thinking/text + tool_calls 带 provider
    // 号)+ 收口 action 桥(provider 号留档)+ tool 结果消息(内部号)。
    const auto seed_dual_number_turn = [](V3Writer& writer) {
        MessageDraft user;
        user.turn_id = "turn-old";
        user.origin = MessageOrigin::Human;
        user.message = {{"role", "user"}, {"content", BigText(600)}};
        const auto user_receipt = writer.AppendMessage(std::move(user), Durability::PowerLoss);
        REQUIRE(user_receipt.status == WriteReceipt::Status::Committed);
        MessageDraft declaration;
        declaration.turn_id = "turn-old";
        declaration.step_id = "step-dual";
        declaration.request_id = "request-dual";
        declaration.provider = "deepseek";
        declaration.wire = "openai-chat-completions";
        declaration.model = "deepseek-chat";
        declaration.response_model = nlohmann::json(nullptr);
        declaration.usage = nlohmann::json(nullptr);
        declaration.origin = MessageOrigin::SessionRuntime;
        // 生产写侧形态(trajectory_turn_bridge §4.42):provider 原生号随
        // 调用块留档,thinking 块同块在 content 里。
        declaration.message = nlohmann::json::object(
            {{"role", "assistant"},
             {"content", nlohmann::json::array(
                              {nlohmann::json{{"type", "thinking"}, {"text", BigText(200, 't')}},
                               nlohmann::json{{"type", "text"}, {"text", "我去查一下"}}})},
             {"tool_calls", nlohmann::json::array({nlohmann::json::object(
                                {{"id", "call_prov_dual"},
                                 {"type", "function"},
                                 {"function", nlohmann::json{{"name", "search"},
                                                             {"arguments", "{\"q\":\"tui\"}"}}}})})}});
        const auto declaration_receipt =
            writer.AppendMessage(std::move(declaration), Durability::PowerLoss);
        REQUIRE(declaration_receipt.status == WriteReceipt::Status::Committed);
        REQUIRE(writer.AdmitMessages({user_receipt.id, declaration_receipt.id}).status ==
                WriteReceipt::Status::Committed);
        // action 桥:tool 消息 tool_call_id 用内部号,providerToolCallId
        // 留 provider 号(案发档 evt 形态)。
        auto action = ToolActionSession::Admit(writer, "turn-old", "step-dual", "action-dual",
                                               "queued", declaration_receipt.id, "call_prov_dual");
        REQUIRE(action.Start(writer, "args-ref", ToolIdentity{"search", "builtin", "1", "test"})
                    .status == WriteReceipt::Status::Committed);
        REQUIRE(action.Finish(writer, 0).status == WriteReceipt::Status::Committed);
        const auto persisted = action.PersistedResult(
            writer,
            {MakeArtifactRef("res-dual", "result_metadata", "artifacts/res-dual.json",
                             std::string(64, '1'), 412, "application/json")},
            action.last_event_id());
        REQUIRE(persisted.status == WriteReceipt::Status::Committed);
        REQUIRE(action.SelectResult(writer, {persisted.id}, {}, "done").status ==
                WriteReceipt::Status::Committed);
        REQUIRE(action.AppendToolMessage(writer, BigText(5000), action.selected_event_id()).status ==
                WriteReceipt::Status::Committed);
    };

    SUBCASE("双号落账:材料投影换算回 provider 号,配对闭环出网") {
        Harness harness("tool-pairing-dual");
        auto writer = harness.Start();
        REQUIRE(writer);
        seed_dual_number_turn(*writer);
        harness.SeedTurn(*writer, "turn-keep", BigText(600, 'y'));
        auto client = StepSummaryClient();
        auto input = ManualInput();
        input.protected_turn_ids = {"turn-keep"};
        const auto result =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), input);
        REQUIRE(result.applied);
        bool saw_bridged_tool = false;
        bool saw_provider_declaration = false;
        for (const auto& message : client.last_messages) {
            if (message.value("role", std::string()) == "tool") {
                // 换算后与材料内声明同号,正文一字不动。
                CHECK(message.value("tool_call_id", std::string()) == "call_prov_dual");
                CHECK(message.value("content", std::string()) == BigText(5000));
                saw_bridged_tool = true;
            }
            if (message.value("role", std::string()) == "assistant" &&
                message.contains("tool_calls")) {
                REQUIRE(message["tool_calls"].is_array());
                REQUIRE(message["tool_calls"].size() == 1);
                CHECK(message["tool_calls"][0].value("id", std::string()) == "call_prov_dual");
                // thinking 块照旧按文本投影(先例口径),签名不冒充。
                const auto& content = message["content"];
                REQUIRE(content.is_array());
                for (const auto& part : content) {
                    if (part.is_object()) {
                        CHECK(part.value("type", std::string()) != "thinking");
                    }
                }
                saw_provider_declaration = true;
            }
        }
        REQUIRE(saw_bridged_tool);
        REQUIRE(saw_provider_declaration);
        CHECK(NotesStartWith(result, "compact.material.tool_call_id_bridged"));
        CHECK(VerifyV3File(harness.jsonl).ok);
    }

    SUBCASE("孤儿 tool 消息:按普通文本投影,零 role:tool 孤儿形态出网") {
        Harness harness("tool-pairing-orphan");
        auto writer = harness.Start();
        REQUIRE(writer);
        seed_dual_number_turn(*writer);
        // 旧档残缺形态:无 action 桥、无配对声明的孤儿 tool 消息。
        MessageDraft orphan;
        orphan.turn_id = "turn-old";
        orphan.action_id = "action-ghost";
        orphan.origin = MessageOrigin::SessionRuntime;
        orphan.message = {{"role", "tool"}, {"tool_call_id", "action-ghost"},
                          {"content", "孤儿结果"}};
        const auto orphan_receipt =
            writer->AppendMessage(std::move(orphan), Durability::PowerLoss);
        REQUIRE(orphan_receipt.status == WriteReceipt::Status::Committed);
        REQUIRE(writer->AdmitMessages({orphan_receipt.id}).status == WriteReceipt::Status::Committed);
        harness.SeedTurn(*writer, "turn-keep", BigText(600, 'y'));
        auto client = StepSummaryClient();
        auto input = ManualInput();
        input.protected_turn_ids = {"turn-keep"};
        const auto result =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), input);
        REQUIRE(result.applied);
        bool saw_orphan_text = false;
        for (const auto& message : client.last_messages) {
            const std::string role = message.value("role", std::string());
            if (role == "tool") {
                // 出网的 tool 消息只许是配对过的(双号换算后的那条)。
                CHECK(message.value("tool_call_id", std::string()) != "action-ghost");
                continue;
            }
            if (role != "user") {
                continue;  // assistant 的 content 是块数组,不当字符串取
            }
            const std::string content = message.value("content", std::string());
            if (content.rfind("[工具结果 ", 0) == 0 &&
                content.find("action-ghost") != std::string::npos &&
                content.find("孤儿结果") != std::string::npos) {
                saw_orphan_text = true;
            }
        }
        REQUIRE(saw_orphan_text);
        CHECK(NotesStartWith(result, "compact.material.orphan_tool_projected"));
        CHECK(VerifyV3File(harness.jsonl).ok);
    }

    SUBCASE("同号直配:配对完整的工具对原样保真,一字不投影") {
        Harness harness("tool-pairing-direct");
        auto writer = harness.Start();
        REQUIRE(writer);
        harness.SeedToolTurn(*writer, "turn-old", "action-direct");
        // 直配轮体量补足(SeedToolTurn 本体小,压了没收益)。
        MessageDraft filler;
        filler.turn_id = "turn-old";
        filler.origin = MessageOrigin::Human;
        filler.message = {{"role", "user"}, {"content", BigText(800, 'z')}};
        const auto filler_receipt =
            writer->AppendMessage(std::move(filler), Durability::PowerLoss);
        REQUIRE(filler_receipt.status == WriteReceipt::Status::Committed);
        REQUIRE(writer->AdmitMessages({filler_receipt.id}).status == WriteReceipt::Status::Committed);
        harness.SeedTurn(*writer, "turn-keep", BigText(600, 'y'));
        auto client = StepSummaryClient();
        auto input = ManualInput();
        input.protected_turn_ids = {"turn-keep"};
        const auto result =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), input);
        REQUIRE(result.applied);
        bool saw_tool_pair = false;
        for (const auto& message : client.last_messages) {
            if (message.value("role", std::string()) == "tool") {
                // 同号直配:role/tool_call_id/正文逐字原样。
                CHECK(message.value("tool_call_id", std::string()) == "action-direct");
                CHECK(message.value("content", std::string()) == "结果正文");
                saw_tool_pair = true;
            }
            if (message.value("role", std::string()) == "assistant" &&
                message.contains("tool_calls")) {
                REQUIRE(message["tool_calls"].size() == 1);
                CHECK(message["tool_calls"][0].value("id", std::string()) == "action-direct");
            }
        }
        REQUIRE(saw_tool_pair);
        CHECK_FALSE(NotesStartWith(result, "compact.material.orphan_tool_projected"));
        CHECK_FALSE(NotesStartWith(result, "compact.material.tool_call_id_bridged"));
        CHECK(VerifyV3File(harness.jsonl).ok);
    }
}

TEST_CASE("干跑与实跑同一份回放判定") {
    Harness harness("signed-dryrun");
    auto writer = harness.Start();
    REQUIRE(writer);
    harness.SeedTurn(*writer, "turn-old", BigText(900));
    harness.SeedTurn(*writer, "turn-keep", BigText(600, 'y'));
    AppendSignedThinkingMessage(*writer, "turn-keep", "opaque-sig");
    auto input = ManualInput();
    input.protected_turn_ids = {"turn-keep"};
    input.dry_run = true;
    auto client = StepSummaryClient();
    const auto result = lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), input);
    CHECK(result.terminal_kind == "dry_run");
    CHECK(result.retained_prefix_bound_payload);
    CHECK(result.replay_support == lubancode::runtime::V3CompactReplaySupport::Unknown);
    CHECK(NotesStartWith(result, "compact.replay.unverified"));
    CHECK(client.calls == 0);
    // 干跑不落任何事件、不碰链。
    auto lines = ReadJsonLines(harness.jsonl);
    CHECK(EventsOf(lines, "compact.requested").empty());
    CHECK(EventsOf(lines, "compact.failed").empty());
}

TEST_CASE("closed tool step removes declaration and selected result together") {
    Harness harness("closed-tool-step");
    auto writer = harness.Start();
    REQUIRE(writer);
    AppendCurrentUserFixture(*writer);
    const auto declaration = AppendStepFixture(*writer, "step-tool", true);
    auto action = ToolActionSession::Admit(*writer, "turn-long", "step-tool", "action-open",
                                          "queued", declaration, "provider-call");
    REQUIRE(action.Start(*writer, "args-ref", ToolIdentity{"write", "builtin", "1", "test"}).status ==
            WriteReceipt::Status::Committed);
    REQUIRE(action.Finish(*writer, 0).status == WriteReceipt::Status::Committed);
    const auto persisted = action.PersistedResult(*writer,
        {MakeArtifactRef("res-test", "result_metadata", "artifacts/res-test.json",
                         std::string(64, '1'), 412, "application/json")}, action.last_event_id());
    REQUIRE(persisted.status == WriteReceipt::Status::Committed);
    REQUIRE(action.SelectResult(*writer, {persisted.id}, {}, "done").status == WriteReceipt::Status::Committed);
    REQUIRE(action.AppendToolMessage(*writer, BigText(5000), action.selected_event_id()).status ==
            WriteReceipt::Status::Committed);
    const auto tool_ref = writer->context().chain.back().message_ref;
    AppendStepFixture(*writer, "step-latest");
    bool omit_execution_record = false;
    SUBCASE("keep operation status and evidence") {}
    SUBCASE("omitting executed operation refuses adoption") { omit_execution_record = true; }
    auto client = StepSummaryClient(nlohmann::json::array({
        {{"actionId", "action-open"}, {"executionStatus", "done"}, {"resultOutcome", "done"},
         {"operation", {{"name", "write"}, {"arguments", "{}"}}},
         {"evidenceRefs", nlohmann::json::array({tool_ref})}}}));
    if (omit_execution_record) client = StepSummaryClient();
    const auto result = lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), LongTurnInput());
    if (omit_execution_record) {
        CHECK_FALSE(result.applied);
        CHECK(result.reason == "validation_failed");
        CHECK(writer->context().chain.size() == 5);
        return;
    }
    REQUIRE(result.applied);
    for (const auto& node : writer->context().chain) {
        CHECK(node.message_ref != declaration);
        CHECK(node.message_ref != tool_ref);
    }
    const auto ledger = ReadV3Ledger(harness.jsonl);
    REQUIRE(ledger);
    CHECK(ledger->FindMessage(declaration) != nullptr);
    CHECK(ledger->FindMessage(tool_ref) != nullptr);
}

TEST_CASE("closed tool step matches provider_tool_call_id on assistant tool_calls") {
    Harness harness("closed-tool-provider-id");
    auto writer = harness.Start();
    REQUIRE(writer);
    AppendCurrentUserFixture(*writer);
    // 复刻生产双号落账:assistant.tool_calls[].id 放 provider 原生调用号,
    // FoldToolActions 的 tool_call_id 是内部 action 号,provider_tool_call_id
    // 保存原生调用号。
    MessageDraft decl;
    decl.turn_id = "turn-long";
    decl.step_id = "step-dual";
    decl.request_id = "req-dual";
    decl.provider = "test";
    decl.wire = "anthropic-messages";
    decl.model = "test-model";
    decl.response_model = nlohmann::json(nullptr);
    decl.usage = nlohmann::json(nullptr);
    decl.origin = MessageOrigin::SessionRuntime;
    decl.message = nlohmann::json::object(
        {{"role", "assistant"},
         {"content", "先读一下文件"},
         {"tool_calls", nlohmann::json::array({nlohmann::json::object(
                            {{"id", "toolu_provider_01"},
                             {"type", "function"},
                             {"function", nlohmann::json::object(
                                              {{"name", "read_file"}, {"arguments", "{}"}})}})})}});
    const auto decl_receipt = writer->AppendMessage(std::move(decl), Durability::PowerLoss);
    REQUIRE(decl_receipt.status == WriteReceipt::Status::Committed);
    REQUIRE(writer->AdmitMessages({decl_receipt.id}).status == WriteReceipt::Status::Committed);

    auto action = ToolActionSession::Admit(*writer, "turn-long", "step-dual", "action-000001",
                                           "queued", decl_receipt.id, "toolu_provider_01");
    REQUIRE(action.Start(*writer, "args-ref", ToolIdentity{"read_file", "builtin", "1", "test"})
                .status == WriteReceipt::Status::Committed);
    REQUIRE(action.Finish(*writer, 0).status == WriteReceipt::Status::Committed);
    const auto persisted = action.PersistedResult(
        *writer,
        {MakeArtifactRef("res-dual", "result_metadata", "artifacts/res-dual.json",
                         std::string(64, '2'), 512, "application/json")},
        action.last_event_id());
    REQUIRE(persisted.status == WriteReceipt::Status::Committed);
    REQUIRE(action.SelectResult(*writer, {persisted.id}, {}, "done").status ==
            WriteReceipt::Status::Committed);
    REQUIRE(action.AppendToolMessage(*writer, BigText(5000), action.selected_event_id()).status ==
            WriteReceipt::Status::Committed);
    const auto tool_ref = writer->context().chain.back().message_ref;
    const auto latest = AppendStepFixture(*writer, "step-latest");

    auto client = StepSummaryClient(nlohmann::json::array({
        {{"actionId", "action-000001"},
         {"executionStatus", "done"},
         {"resultOutcome", "done"},
         {"operation", {{"name", "read_file"}, {"arguments", "{}"}}},
         {"evidenceRefs", nlohmann::json::array({tool_ref})}}}));
    const auto result =
        lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), LongTurnInput());
    REQUIRE(result.applied);
    std::vector<std::string> refs;
    for (const auto& node : writer->context().chain) refs.push_back(node.message_ref);
    CHECK(std::find(refs.begin(), refs.end(), decl_receipt.id) == refs.end());
    CHECK(std::find(refs.begin(), refs.end(), tool_ref) == refs.end());
    CHECK(std::find(refs.begin(), refs.end(), latest) != refs.end());
    const auto lines = ReadJsonLines(harness.jsonl);
    const auto applied = EventsOf(lines, "compact.applied");
    REQUIRE(applied.size() == 1);
    CHECK((*applied.front())["payload"]["stepScope"]["stepIds"] ==
          nlohmann::json::array({"step-dual"}));
    CHECK(VerifyV3File(harness.jsonl).ok);
}

TEST_CASE("tiny delegation turn does not block closed-step compaction on long current turn") {
    Harness harness("tiny-delegation-turn");
    auto writer = harness.Start();
    REQUIRE(writer);
    // 复刻子代理 BootstrapChild 写入的极短委派头(turn-000001):不应挡住
    // 当前长轮(turn-long)进入闭合旧步压缩。
    MessageDraft delegation;
    delegation.turn_id = "turn-000001";
    delegation.origin = MessageOrigin::ParentAgent;
    delegation.message = nlohmann::json::object({{"role", "user"}, {"content", "排查日志"}});
    const auto delegation_receipt =
        writer->AppendMessage(std::move(delegation), Durability::PowerLoss);
    REQUIRE(delegation_receipt.status == WriteReceipt::Status::Committed);
    REQUIRE(writer->AdmitMessages({delegation_receipt.id}).status ==
            WriteReceipt::Status::Committed);

    const auto user = AppendCurrentUserFixture(*writer);
    const auto first = AppendStepFixture(*writer, "step-one");
    const auto second = AppendStepFixture(*writer, "step-two");
    const auto latest = AppendStepFixture(*writer, "step-latest");

    auto profile = BaseProfile();
    profile.main_window_tokens = 256000;
    auto client = StepSummaryClient();
    const auto result = lubancode::runtime::RunV3Compact(*writer, client, profile, LongTurnInput());
    REQUIRE(result.applied);
    std::vector<std::string> refs;
    for (const auto& node : writer->context().chain) refs.push_back(node.message_ref);
    CHECK(std::find(refs.begin(), refs.end(), delegation_receipt.id) == refs.end());
    CHECK(std::find(refs.begin(), refs.end(), first) == refs.end());
    CHECK(std::find(refs.begin(), refs.end(), second) == refs.end());
    CHECK(std::find(refs.begin(), refs.end(), user) != refs.end());
    CHECK(std::find(refs.begin(), refs.end(), latest) != refs.end());
    const auto lines = ReadJsonLines(harness.jsonl);
    const auto applied = EventsOf(lines, "compact.applied");
    REQUIRE(applied.size() == 1);
    CHECK((*applied.front())["payload"]["stepScope"]["stepIds"] ==
          nlohmann::json::array({"step-one", "step-two"}));
    CHECK(VerifyV3File(harness.jsonl).ok);
}

TEST_CASE("old turns with sufficient capacity leave current steps unchanged") {
    Harness harness("prefer-old-turns");
    auto writer = harness.Start();
    REQUIRE(writer);
    harness.SeedTurn(*writer, "turn-old", BigText(10000));
    AppendCurrentUserFixture(*writer);
    const auto first = AppendStepFixture(*writer, "step-one");
    const auto latest = AppendStepFixture(*writer, "step-two");
    auto client = StepSummaryClient();
    auto profile = BaseProfile();
    profile.main_window_tokens = 100000;
    const auto result = lubancode::runtime::RunV3Compact(*writer, client, profile, LongTurnInput());
    REQUIRE(result.applied);
    std::vector<std::string> refs;
    for (const auto& node : writer->context().chain) refs.push_back(node.message_ref);
    CHECK(std::find(refs.begin(), refs.end(), first) != refs.end());
    CHECK(std::find(refs.begin(), refs.end(), latest) != refs.end());
    const auto lines = ReadJsonLines(harness.jsonl);
    const auto applied = EventsOf(lines, "compact.applied");
    REQUIRE(applied.size() == 1);
    CHECK((*applied.front())["payload"]["stepScope"].empty());
}

TEST_CASE("protected old turn stays verbatim while current turn steps still compact") {
    Harness harness("protected-old-turn");
    auto writer = harness.Start();
    REQUIRE(writer);
    // 受保护旧 turn:后台工具只准入未收口(folded=pending),整轮保护。
    MessageDraft user;
    user.turn_id = "turn-prot";
    user.origin = MessageOrigin::Human;
    user.message = {{"role", "user"}, {"content", "后台慢慢跑"}};
    const auto user_receipt = writer->AppendMessage(std::move(user), Durability::PowerLoss);
    REQUIRE(user_receipt.status == WriteReceipt::Status::Committed);
    MessageDraft declaration;
    declaration.turn_id = "turn-prot";
    declaration.step_id = "step-prot";
    declaration.request_id = "request-prot";
    declaration.provider = "test";
    declaration.wire = "test";
    declaration.model = "test-model";
    declaration.response_model = nlohmann::json(nullptr);  // 缺实报为 null(§4.44)
    declaration.usage = nlohmann::json(nullptr);
    declaration.origin = MessageOrigin::SessionRuntime;
    declaration.message = nlohmann::json::object(
        {{"role", "assistant"},
         {"tool_calls", nlohmann::json::array({nlohmann::json::object(
                            {{"id", "action-prot"},
                             {"function", nlohmann::json::object({{"name", "search"},
                                                                  {"arguments", "{}"}})}})})}});
    const auto declaration_receipt =
        writer->AppendMessage(std::move(declaration), Durability::PowerLoss);
    REQUIRE(declaration_receipt.status == WriteReceipt::Status::Committed);
    REQUIRE(writer->AdmitMessages({user_receipt.id, declaration_receipt.id}).status ==
            WriteReceipt::Status::Committed);
    ToolActionSession::Admit(*writer, "turn-prot", "step-prot", "action-prot", "queued",
                             declaration_receipt.id, "provider-call");
    // 超长当前 turn:两个已闭合旧 step + 最新 step。
    AppendCurrentUserFixture(*writer);
    const auto first = AppendStepFixture(*writer, "step-one");
    const auto second = AppendStepFixture(*writer, "step-two");
    const auto latest = AppendStepFixture(*writer, "step-latest");
    auto client = StepSummaryClient();
    const auto result =
        lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), LongTurnInput());
    REQUIRE(result.applied);
    std::vector<std::string> refs;
    for (const auto& node : writer->context().chain) refs.push_back(node.message_ref);
    // 受保护旧 turn 原块保留;当前 turn 的闭合旧 step 退出链,最新 step 留守。
    CHECK(std::find(refs.begin(), refs.end(), user_receipt.id) != refs.end());
    CHECK(std::find(refs.begin(), refs.end(), declaration_receipt.id) != refs.end());
    CHECK(std::find(refs.begin(), refs.end(), first) == refs.end());
    CHECK(std::find(refs.begin(), refs.end(), second) == refs.end());
    CHECK(std::find(refs.begin(), refs.end(), latest) != refs.end());
    // step 压缩真的发生:stepScope 非空且点名两枚闭合旧 step。
    auto applied_lines = ReadJsonLines(harness.jsonl);
    const auto applied = EventsOf(applied_lines, "compact.applied");
    REQUIRE(applied.size() == 1);
    CHECK((*applied.front())["payload"]["stepScope"]["stepIds"] ==
          nlohmann::json::array({"step-one", "step-two"}));
    // 压缩请求材料含选中闭合 step 的正文(材料里唯一的 assistant 角色),
    // 受保护旧 turn 的声明块不入材料。
    REQUIRE(client.calls == 1);
    bool selected_step_in_material = false;
    bool protected_declaration_in_material = false;
    for (const auto& message : client.last_messages) {
        if (message.value("role", std::string()) == "assistant") selected_step_in_material = true;
        if (message.dump().find("action-prot") != std::string::npos) {
            protected_declaration_in_material = true;
        }
    }
    CHECK(selected_step_in_material);
    CHECK_FALSE(protected_declaration_in_material);
}

TEST_CASE("closed-step write failures never publish candidate context") {
    // setup 收笔后第 N 次提交的注入点:8=候选 assistant 落盘、
    // 11=摘要 user 消息落盘、12=compact.applied 事件落盘。
    constexpr int kCandidateAppend = 8;
    constexpr int kSummaryAppend = 11;
    constexpr int kAppliedAppend = 12;
    for (const int failing_phase : {kCandidateAppend, kSummaryAppend, kAppliedAppend}) {
        Harness harness(("step-failure-" + std::to_string(failing_phase)).c_str());
        int commits = 0;
        int fail_at = 0;
        V3WriterOptions options;
        options.inject_io_failure = [&]() -> std::optional<std::string> {
            ++commits;
            return fail_at && commits >= fail_at ? std::optional<std::string>("step.injected") : std::nullopt;
        };
        std::vector<std::string> original;
        {
            auto writer = harness.Start(options);
            REQUIRE(writer);
            AppendCurrentUserFixture(*writer);
            AppendStepFixture(*writer, "step-old");
            AppendStepFixture(*writer, "step-latest");
            for (const auto& node : writer->context().chain) original.push_back(node.message_ref);
            fail_at = commits + failing_phase; // candidate, summary or applied append
            auto client = StepSummaryClient();
            const auto result = lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), LongTurnInput());
            CHECK_FALSE(result.applied);
            std::vector<std::string> refs;
            for (const auto& node : writer->context().chain) refs.push_back(node.message_ref);
            CHECK(refs == original);
        }
        auto resumed = V3Writer::Continue(harness.jsonl, V3WriterOptions{});
        REQUIRE(resumed);
        std::vector<std::string> refs;
        for (const auto& node : resumed->context().chain) refs.push_back(node.message_ref);
        CHECK(refs == original);
        const auto projection = ProjectResume(harness.jsonl);
        REQUIRE(projection);
        CHECK(projection->model_context.inputs.size() + 1 == original.size());
        CHECK(projection->compact_markers.empty());
    }
}

TEST_CASE("closed-step source change during model call rejects adoption") {
    Harness harness("step-source-conflict");
    auto writer = harness.Start();
    REQUIRE(writer);
    AppendCurrentUserFixture(*writer);
    const auto old = AppendStepFixture(*writer, "step-old");
    AppendStepFixture(*writer, "step-latest");
    auto client = StepSummaryClient();
    const auto response = client.respond;
    std::string queued_input;
    client.respond = [&] {
        queued_input = AppendCurrentUserFixture(*writer);
        return response();
    };
    const auto result = lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), LongTurnInput());
    CHECK_FALSE(result.applied);
    // 实际路径:校验 7.7 source_revision 先拦下(revision 已变),不到
    // Apply 层的 compact.source_conflict;终态须是这把尺,不许被更弱的
    // 失败方式(如收益/结构检查)蒙混过关。
    CHECK(result.terminal_kind == "rejected");
    CHECK(result.reason == "validation_failed");
    // 先接住 lines 再取指针:EventsOf 返回的是指向入参 vector 元素的
    // 指针,套在 ReadJsonLines 临时量上即悬垂(1330 行当年就是这么翻的)。
    auto completed_lines = ReadJsonLines(harness.jsonl);
    const auto completed =
        EventsOf(completed_lines, "compact.validation.completed");
    REQUIRE(completed.size() == 1);
    bool source_revision_failed = false;
    if ((*completed.front()).contains("payload") &&
        (*completed.front())["payload"].contains("checks")) {
        for (const auto& check : (*completed.front())["payload"]["checks"]) {
            source_revision_failed = source_revision_failed ||
                (check.value("code", std::string()) == "source_revision" &&
                 !check.value("passed", true));
        }
    }
    CHECK(source_revision_failed);
    const auto ledger = ReadV3Ledger(harness.jsonl);
    REQUIRE(ledger);
    const auto projection = ProjectModelContext(*ledger);
    std::vector<std::string> refs;
    for (const auto& item : projection.inputs) refs.push_back(item.message_id);
    CHECK(std::find(refs.begin(), refs.end(), old) != refs.end());
    CHECK(std::find(refs.begin(), refs.end(), queued_input) != refs.end());
    CHECK(EventsOf(ReadJsonLines(harness.jsonl), "compact.applied").empty());
}

TEST_CASE("provider capacity failure cannot resend the same summary input after resume") {
    Harness harness("failed-input-repeat");
    {
        auto writer = harness.Start();
        REQUIRE(writer);
        AppendCurrentUserFixture(*writer);
        AppendStepFixture(*writer, "step-old");
        AppendStepFixture(*writer, "step-latest");
        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.error_code = "input_context_overflow";
            return reply;
        };
        const auto first = lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), LongTurnInput());
        CHECK(first.reason == "input_context_overflow");
        CHECK(client.calls == 1);
    }
    auto writer = V3Writer::Continue(harness.jsonl, V3WriterOptions{});
    REQUIRE(writer);
    auto client = StepSummaryClient();
    const auto retry = lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), LongTurnInput());
    CHECK_FALSE(retry.applied);
    CHECK(retry.reason == "compact.failed_input_not_smaller");
    CHECK(client.calls == 0);
    const auto lines = ReadJsonLines(harness.jsonl);
    const auto prepared = EventsOf(lines, "model.request.prepared");
    REQUIRE(prepared.size() == 1);
    CHECK((*prepared.front())["payload"]["inputFingerprint"].get<std::string>().size() == 64);
}

TEST_CASE("cancelled old-step summary records cancellation without adopting context") {
    Harness harness("step-cancelled");
    auto writer = harness.Start();
    REQUIRE(writer);
    AppendCurrentUserFixture(*writer);
    AppendStepFixture(*writer, "step-old");
    AppendStepFixture(*writer, "step-latest");
    const auto revision = writer->context().revision;
    StubClient client;
    client.respond = [] {
        V3CompactModelReply reply;
        reply.error_code = "cancelled";
        return reply;
    };
    const auto result = lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), LongTurnInput());
    CHECK(result.terminal_kind == "cancelled");
    CHECK_FALSE(result.applied);
    CHECK(writer->context().revision == revision);
    const auto lines = ReadJsonLines(harness.jsonl);
    CHECK(EventsOf(lines, "compact.cancelled").size() == 1);
    CHECK(EventsOf(lines, "compact.failed").empty());
    CHECK(EventsOf(lines, "compact.applied").empty());
}

TEST_CASE("compact freeze rejects a forged scope that removes the latest step") {
    Harness harness("forged-latest-step");
    auto writer = harness.Start();
    REQUIRE(writer);
    const auto user = AppendCurrentUserFixture(*writer);
    const auto latest = AppendStepFixture(*writer, "step-latest");
    auto session = CompactSession::Begin(*writer, "auto", "pre_send_overflow", "turn-long", {});
    REQUIRE(session.info.began);
    const auto frozen = session.session->Freeze(*writer, {latest}, {user}, {},
        Durability::ProcessCrash,
        {{"turnId", "turn-long"}, {"stepIds", nlohmann::json::array({"step-latest"})},
         {"prefixChanged", true}});
    CHECK_FALSE(frozen.eligible);
    CHECK(frozen.error == "invalid_step_scope");
    CHECK(writer->context().chain.size() == 3);
}

// ---------------------------------------------------------------------------
// T12-B(V3-GAP-07):/compact --dry-run——同一候选范围与容量规划器只算
// 不压。零请求、零事件、零消息(账一字不长);数字面与随后的真跑同一
// 副牌;门禁回退按同一只梯子模拟,不落 compact.range.retreated。
// ---------------------------------------------------------------------------
TEST_CASE("T12-B 干跑:零请求零写入,候选范围与真跑一致") {
    Harness harness("dryrun");
    std::string turn1_user, turn2_assistant;
    std::size_t lines_before = 0;
    {
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        std::tie(turn1_user, std::ignore) = harness.SeedTurn(*writer, "turn-000001", BigText(600));
        std::tie(std::ignore, turn2_assistant) =
            harness.SeedTurn(*writer, "turn-000002", BigText(600, 'y'));
        lines_before = ReadJsonLines(harness.jsonl).size();

        StubClient client;  // 干跑绝不调;被调即测试失败
        V3CompactRunInput input = ManualInput();
        input.dry_run = true;
        const V3CompactRunResult dry =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), std::move(input));
        CHECK(dry.dry_run);
        CHECK(dry.terminal_kind == "dry_run");
        CHECK(dry.model_calls == 0);
        CHECK(client.calls == 0);
        // 结构数字:同一把尺(bytes/4);不编造摘要实际 token(after 恒 0)。
        CHECK(dry.tokens_after == 0);
        CHECK(dry.removed_messages == 4);
        CHECK(dry.retained_messages == 0);
        CHECK(dry.removed_turns.size() == 2);
        CHECK(dry.removed_turns[0] == "turn-000001");
        CHECK(dry.removed_turns[1] == "turn-000002");
        CHECK(dry.tokens_before > dry.removed_tokens);  // 含 system(同尺)
        // 零写入:行数一字不长,没有任何 compact 事件,链未动。
        CHECK(ReadJsonLines(harness.jsonl).size() == lines_before);
        auto lines = ReadJsonLines(harness.jsonl);
        CHECK(EventsOf(lines, "compact.requested").empty());
        CHECK(EventsOf(lines, "compact.range.retreated").empty());

        // 同一副牌真跑:applied 的 removedMessageRefs 与干跑的可压范围一致,
        // tokens_before 同一枚数字(同一把尺的可核面)。
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply("# 摘要\n- 两轮并成一轮", {});
            reply.usage = nlohmann::json::object({{"inputTokens", 90}, {"outputTokens", 9}});
            return reply;
        };
        const V3CompactRunResult real =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), ManualInput());
        REQUIRE(real.applied);
        CHECK(real.tokens_before == dry.tokens_before);
        auto real_lines = ReadJsonLines(harness.jsonl);
        const auto applied_rows = EventsOf(real_lines, "compact.applied");
        REQUIRE(applied_rows.size() == 1);
        const nlohmann::json& applied = *applied_rows.front();
        REQUIRE(applied["payload"]["removedMessageRefs"].size() == dry.removed_messages);
        CHECK(applied["payload"]["removedMessageRefs"][0] == turn1_user);
        CHECK(applied["payload"]["removedMessageRefs"][3] == turn2_assistant);
    }
    CHECK(VerifyV3File(harness.jsonl).ok);
}

TEST_CASE("T12-B 干跑撞窗:回退按同一只梯子模拟,不落任何事件") {
    Harness harness("dryrun-gate");
    std::size_t lines_before = 0;
    {
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-000001", BigText(600));
        harness.SeedTurn(*writer, "turn-000002", BigText(600, 'y'));
        lines_before = ReadJsonLines(harness.jsonl).size();

        // 小窗:材料装不下,先移参考尾部再整轮回退;退到只剩一轮仍不过
        // 即拒(input_capacity_exceeded)。
        V3CompactProfile profile = BaseProfile();
        profile.compact_window_tokens = 500;
        profile.compact_output_reserve_tokens = 100;
        profile.compact_margin_tokens = 100;
        StubClient client;
        V3CompactRunInput input = ManualInput();
        input.dry_run = true;
        const V3CompactRunResult dry =
            lubancode::runtime::RunV3Compact(*writer, client, profile, std::move(input));
        CHECK(dry.dry_run);
        CHECK(dry.terminal_kind == "rejected");
        CHECK(dry.reason == "input_capacity_exceeded");
        CHECK(dry.model_calls == 0);
        CHECK(dry.retreat_steps >= 1);          // 模拟回退发生过
        CHECK(dry.estimated_input_tokens > 0);  // 门禁数字在
        CHECK(dry.gate_budget_tokens == 300);
        CHECK_FALSE(dry.fits_budget);
        // 零写入:干跑的模拟回退不落 compact.range.retreated,行数不变。
        CHECK(ReadJsonLines(harness.jsonl).size() == lines_before);
        auto lines = ReadJsonLines(harness.jsonl);
        CHECK(EventsOf(lines, "compact.range.retreated").empty());
        CHECK(EventsOf(lines, "compact.requested").empty());

        // 对照:真跑同一副牌在同样的地方收场,但回退事件落账(行为分账)。
        const V3CompactRunResult real =
            lubancode::runtime::RunV3Compact(*writer, client, profile, ManualInput());
        CHECK_FALSE(real.applied);
        CHECK(real.reason == "input_capacity_exceeded");
        CHECK(real.retreat_steps == dry.retreat_steps);
        auto real_lines = ReadJsonLines(harness.jsonl);
        CHECK(EventsOf(real_lines, "compact.range.retreated").size() == real.retreat_steps);
        CHECK(client.calls == 0);  // 拒在路上:一次模型都不调
    }
    CHECK(VerifyV3File(harness.jsonl).ok);
}

TEST_CASE("T12-B 干跑空链:如实报 no_eligible_history,零写入") {
    Harness harness("dryrun-empty");
    {
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        StubClient client;
        V3CompactRunInput input = ManualInput();
        input.dry_run = true;
        const V3CompactRunResult dry =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), std::move(input));
        CHECK(dry.dry_run);
        CHECK(dry.terminal_kind == "rejected");
        CHECK(dry.reason == "no_eligible_history");
        CHECK(dry.model_calls == 0);
        CHECK(dry.removed_messages == 0);
        auto lines = ReadJsonLines(harness.jsonl);
        CHECK(EventsOf(lines, "compact.requested").empty());
    }
    CHECK(VerifyV3File(harness.jsonl).ok);
}

// ---------------------------------------------------------------------------
// T12-C(V3-GAP-07):回合关联——真实 main turnId 递进,内部回合独立;
// idle 手动按实际无活动主轮表达(不伪造 parent,无 parent 不做 step
// 压缩);user steer 与中途压缩竞争:源变化拒收,主链与 steer 原样保留,
// 重试把 steer 收进材料。
// ---------------------------------------------------------------------------
TEST_CASE("T12-C idle 手动:parentTurnId 落 null,无 parent 不伪造 step 压缩") {
    Harness harness("idle-noparent");
    {
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        // 造一个带闭合旧 step 的长轮(旧路会从链上猜 parent 顶包)。
        AppendCurrentUserFixture(*writer);
        AppendStepFixture(*writer, "step-old");
        AppendStepFixture(*writer, "step-latest");

        V3CompactRunInput input = ManualInput();  // idle 手动:parent 空
        input.allow_closed_step_compaction = true;  // 即便开了也不许凭空猜
        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply(BigText(200, 's'), {"continue"});
            return reply;
        };
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), std::move(input));
        REQUIRE(result.applied);
        auto lines = ReadJsonLines(harness.jsonl);
        const auto requested = EventsOf(lines, "compact.requested");
        REQUIRE(requested.size() == 1);
        CHECK((!requested.front()->contains("parentTurnId") ||
               (*requested.front())["parentTurnId"].is_null()));
        // 无真实 parent:当前轮闭合旧 step 不动(不伪造范围)。
        const auto applied = EventsOf(lines, "compact.applied");
        REQUIRE(applied.size() == 1);
        CHECK((*applied.front())["payload"]["stepScope"].empty());
    }
    CHECK(VerifyV3File(harness.jsonl).ok);
}

TEST_CASE("T12-C user steer 与中途压缩竞争:源变化拒收,steer 原样保留") {
    Harness harness("steer-race");
    {
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        AppendCurrentUserFixture(*writer);
        AppendStepFixture(*writer, "step-old");
        AppendStepFixture(*writer, "step-latest");

        // 中途压缩:真实主轮号递进(接线层从 OpenMainTurnId 拿,这里按
        // 合同显式递——"turn-long" 是在场主轮)。
        StubClient client;
        const auto normal_reply = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply(BigText(200, 's'), {"continue"});
            return reply;
        };
        std::string steer_id;
        client.respond = [&]() {
            // 压缩模型在飞的当口,user steer 落账:revision 变了。
            steer_id = AppendCurrentUserFixture(*writer, "user steer text mid-compact");
            return normal_reply();
        };
        const V3CompactRunResult raced =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), LongTurnInput());
        CHECK_FALSE(raced.applied);
        CHECK(raced.terminal_kind == "rejected");
        CHECK(raced.reason == "validation_failed");  // source_revision 先拦
        // compact.requested 挂真实主轮,内部回合独立(compact-turn-*)。
        {
            auto lines = ReadJsonLines(harness.jsonl);
            const auto requested = EventsOf(lines, "compact.requested");
            REQUIRE(requested.size() == 1);
            CHECK((*requested.front())["parentTurnId"] == "turn-long");
            CHECK((*requested.front())["turnId"].get<std::string>().rfind("compact-turn-", 0) == 0);
        }
        // 主链原样:闭合旧 step、最新 step、steer 全在;applied 不存在。
        {
            auto ledger = ReadV3Ledger(harness.jsonl);
            REQUIRE(ledger.has_value());
            const auto projection = ProjectModelContext(*ledger);
            std::vector<std::string> refs;
            for (const auto& item : projection.inputs) refs.push_back(item.message_id);
            CHECK(std::find(refs.begin(), refs.end(), steer_id) != refs.end());
            CHECK(EventsOf(ReadJsonLines(harness.jsonl), "compact.applied").empty());
        }
        // 竞争收场后的重试:steer 已在链上,进材料,正常 applied。
        client.respond = normal_reply;
        const V3CompactRunResult retry =
            lubancode::runtime::RunV3Compact(*writer, client, BaseProfile(), LongTurnInput());
        REQUIRE(retry.applied);
        bool steer_in_material = false;
        for (const auto& message : client.last_messages) {
            if (message.value("role", std::string()) == "user" &&
                message.value("content", std::string()).find("user steer text") != std::string::npos) {
                steer_in_material = true;
            }
        }
        CHECK(steer_in_material);
    }
    CHECK(VerifyV3File(harness.jsonl).ok);
}

// ---------------------------------------------------------------------------
// AR-10(采用门禁核完整主请求):旧门禁只核 bytes/4 的部分请求(system +
// 摘要 + 保留尾部),工具定义/最终 system 叠层/输出上限覆盖全不在账——
// 摘要本身虽小,完整主请求装不下时照样 applied,下一主请求又被预检拦下。
// 本组册钉新合同:门禁吃完整主请求评估口(input.main_request_budget)的
// 数字;口吃到真实候选快照(新摘要 + 保留尾部原样载荷);口失败 fail
// closed(候选保留、链一字不动);FD-02 最终快照的 outputReserveTokens
// 压过 profile 缺省;未注口的调用方走旧路,行为一字不变。
// ---------------------------------------------------------------------------
namespace {

// compact.validation.completed 的 checks 里按 code 找一枚;找不到给 nullptr。
const nlohmann::json* FindValidationCheck(const std::vector<nlohmann::json>& lines,
                                          const std::string& code) {
    for (const nlohmann::json* event : EventsOf(lines, "compact.validation.completed")) {
        const auto payload_it = event->find("payload");
        if (payload_it == event->end() || !payload_it->is_object()) {
            continue;
        }
        const auto checks_it = payload_it->find("checks");
        if (checks_it == payload_it->end() || !checks_it->is_array()) {
            continue;
        }
        for (const auto& check : *checks_it) {
            if (check.value("code", std::string()) == code) {
                return &check;
            }
        }
    }
    return nullptr;
}

// 固定数字的完整主请求评估口桩:记录快照、回指定 estimatedInputTokens
//(可选带 outputReserveTokens 与 estimator 名)。
class StubMainRequestBudget {
public:
    std::vector<nlohmann::json> snapshots;
    std::function<std::expected<nlohmann::json, std::string>()> answer = [] {
        return std::expected<nlohmann::json, std::string>(
            nlohmann::json{{"estimator", "stub-main-v1"}, {"estimatedInputTokens", 0}});
    };

    std::expected<nlohmann::json, std::string> operator()(const nlohmann::json& snapshot) {
        snapshots.push_back(snapshot);
        return answer();
    }
};

}  // namespace

TEST_CASE("AR-10 完整主请求不合格不得 applied:摘要虽小,工具占窗照样拦") {
    Harness harness("ar10-tools-window");
    {
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-one", BigText(600));
        harness.SeedTurn(*writer, "turn-two", BigText(600));
        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply(BigText(200, 's'), {"continue"});
            return reply;
        };
        V3CompactProfile profile = BaseProfile();
        profile.main_window_tokens = 200000;
        profile.main_output_reserve_tokens = 8192;
        StubMainRequestBudget port;
        port.answer = [] {
            // 工具定义占主要窗口的形状:完整主请求(工具 schema + system
            // 叠层 + 候选历史)195000 tokens,结构尺的 tokens_after 远小于此。
            return std::expected<nlohmann::json, std::string>(nlohmann::json{
                {"estimator", "stub-main-v9"}, {"estimatedInputTokens", 195000}});
        };
        V3CompactRunInput input = ManualInput();
        input.main_request_budget = [&port](const nlohmann::json& snapshot) {
            return port(snapshot);
        };
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, profile, std::move(input));
        // 旧尺本来会放行:结构口径的 tokens_after + 预留远在窗口内。病就
        // 病在这——部分请求合格被当成完整主请求合格。
        REQUIRE(!result.applied);
        CHECK(result.tokens_after + profile.main_output_reserve_tokens <=
              profile.main_window_tokens);
        CHECK(result.terminal_kind == "rejected");
        CHECK(result.reason == "validation_failed");
        const auto lines = ReadJsonLines(harness.jsonl);
        const nlohmann::json* check = FindValidationCheck(lines, "post_compact_budget");
        REQUIRE(check != nullptr);
        CHECK(!check->value("passed", false));
        const std::string detail = check->value("detail", std::string());
        CHECK(detail.find("195000") != std::string::npos);
        CHECK(detail.find("主请求评估口 stub-main-v9") != std::string::npos);
        // 失败保留候选且不改 context 链:applied 不存在,链上五枚(1 system
        // + 两轮各两条)原样。
        CHECK(EventsOf(lines, "compact.applied").empty());
        CHECK(writer->context().chain.size() == 5);
        auto ledger = ReadV3Ledger(harness.jsonl);
        REQUIRE(ledger.has_value());
        const HistoryTimeline timeline = ProjectHistoryTimeline(*ledger);
        bool candidate_visible = false;
        for (const auto& item : timeline.items) {
            if (item.kind == HistoryTimeline::Item::Kind::Message &&
                item.message.purpose == MessagePurpose::Compact &&
                item.message.role == MessageRole::Assistant) {
                candidate_visible = true;
            }
        }
        CHECK(candidate_visible);
    }
    CHECK(VerifyV3File(harness.jsonl).ok);
}

TEST_CASE("AR-10 门禁吃评估口的数字:边界值一分不差,快照是真候选") {
    // 边界:estimatedInputTokens = window - reserve 恰好放行,+1 拒收——
    // 门禁必须逐字消费口的数字(替换估算器后采用门禁同版本)。
    {
        Harness harness("ar10-boundary-fit");
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-one", BigText(600));
        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply(BigText(200, 's'), {"continue"});
            return reply;
        };
        V3CompactProfile profile = BaseProfile();
        profile.main_window_tokens = 100000;
        profile.main_output_reserve_tokens = 8192;
        StubMainRequestBudget port;
        port.answer = [] {
            return std::expected<nlohmann::json, std::string>(
                nlohmann::json{{"estimator", "stub-main-v9"}, {"estimatedInputTokens", 91808}});
        };
        V3CompactRunInput input = ManualInput();
        input.main_request_budget = [&port](const nlohmann::json& snapshot) { return port(snapshot); };
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, profile, std::move(input));
        REQUIRE(result.applied);
        const auto lines = ReadJsonLines(harness.jsonl);
        const auto applied = EventsOf(lines, "compact.applied");
        REQUIRE(applied.size() == 1);
        // 两笔统计分开标注:结构尺照旧进 estimator/tokenMetric,budgetGate
        // 单列完整主请求口径(估算名/输入/预留/窗口)。
        const nlohmann::json& metric = (*applied.front())["payload"]["tokenMetric"];
        CHECK(metric.value("estimator", std::string()) == "utf8_bytes_div4");
        REQUIRE(metric.contains("budgetGate"));
        CHECK(metric["budgetGate"].value("estimator", std::string()) == "stub-main-v9");
        CHECK(metric["budgetGate"].value("estimatedInputTokens", std::uint64_t{0}) == 91808);
        REQUIRE(result.post_compact_input_tokens.has_value());
        CHECK(*result.post_compact_input_tokens == 91808);
        CHECK(metric["budgetGate"].value("outputReserveTokens", std::uint64_t{0}) == 8192);
        CHECK(metric["budgetGate"].value("windowTokens", std::uint64_t{0}) == 100000);
        CHECK(VerifyV3File(harness.jsonl).ok);
    }
    {
        Harness harness("ar10-boundary-over");
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-one", BigText(600));
        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply(BigText(200, 's'), {"continue"});
            return reply;
        };
        V3CompactProfile profile = BaseProfile();
        profile.main_window_tokens = 100000;
        profile.main_output_reserve_tokens = 8192;
        StubMainRequestBudget port;
        port.answer = [] {
            return std::expected<nlohmann::json, std::string>(
                nlohmann::json{{"estimatedInputTokens", 91809}});
        };
        V3CompactRunInput input = ManualInput();
        input.main_request_budget = [&port](const nlohmann::json& snapshot) { return port(snapshot); };
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, profile, std::move(input));
        CHECK(!result.applied);
        CHECK(result.terminal_kind == "rejected");
        const auto lines = ReadJsonLines(harness.jsonl);
        const nlohmann::json* check = FindValidationCheck(lines, "post_compact_budget");
        REQUIRE(check != nullptr);
        CHECK(!check->value("passed", false));
        CHECK(VerifyV3File(harness.jsonl).ok);
    }
}

TEST_CASE("AR-10 快照合同:ASCII/CJK/图片/工具结果全用真实输入快照") {
    Harness harness("ar10-real-snapshot");
    {
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-one", BigText(600));
        // 保留尾部:受保护轮装 CJK 用户输入、带图片块的 assistant、工具结果。
        MessageDraft keep_user;
        keep_user.turn_id = "turn-keep";
        keep_user.origin = MessageOrigin::Human;
        keep_user.message = {{"role", "user"}, {"content", "看看这张图,再查一下旧档。"}};
        const WriteReceipt keep_user_receipt =
            writer->AppendMessage(std::move(keep_user), Durability::PowerLoss);
        REQUIRE(keep_user_receipt.status == WriteReceipt::Status::Committed);
        MessageDraft keep_assistant;
        keep_assistant.turn_id = "turn-keep";
        keep_assistant.request_id = "request-keep";
        keep_assistant.provider = "test";
        keep_assistant.wire = "test";
        keep_assistant.model = "test-model";
        keep_assistant.response_model = nlohmann::json(nullptr);
        keep_assistant.usage = nlohmann::json(nullptr);
        keep_assistant.origin = MessageOrigin::SessionRuntime;
        keep_assistant.message = nlohmann::json::object(
            {{"role", "assistant"},
             {"content", nlohmann::json::array(
                              {nlohmann::json{{"type", "image"},
                                              {"source", nlohmann::json{{"type", "base64"},
                                                                        {"media_type", "image/png"},
                                                                        {"data", "aGVsbG8gc2NhcHNob3Q="}}}},
                               nlohmann::json{{"type", "text"}, {"text", "图里是登录页"}}})}});
        const WriteReceipt keep_assistant_receipt =
            writer->AppendMessage(std::move(keep_assistant), Durability::PowerLoss);
        REQUIRE(keep_assistant_receipt.status == WriteReceipt::Status::Committed);
        MessageDraft tool_result;
        tool_result.turn_id = "turn-keep";
        tool_result.action_id = "action-keep";
        tool_result.origin = MessageOrigin::SessionRuntime;
        tool_result.message = {{"role", "tool"}, {"tool_call_id", "action-keep"},
                               {"content", "旧档查到三份,路径见上。"}};
        const WriteReceipt tool_result_receipt =
            writer->AppendMessage(std::move(tool_result), Durability::PowerLoss);
        REQUIRE(tool_result_receipt.status == WriteReceipt::Status::Committed);
        // 三枚都接纳进链(链序:user -> assistant(图片) -> tool)。
        REQUIRE(writer
                    ->AdmitMessages({keep_user_receipt.id, keep_assistant_receipt.id,
                                     tool_result_receipt.id})
                    .status == WriteReceipt::Status::Committed);
        StubClient client;
        const std::string summary_text = ManifestReply(BigText(200, 's'), {"continue"});
        client.respond = [&summary_text] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = summary_text;
            return reply;
        };
        V3CompactProfile profile = BaseProfile();
        profile.main_window_tokens = 100000;
        profile.main_output_reserve_tokens = 8192;
        StubMainRequestBudget port;
        port.answer = [] {
            return std::expected<nlohmann::json, std::string>(
                nlohmann::json{{"estimator", "stub-main-v9"}, {"estimatedInputTokens", 50000}});
        };
        V3CompactRunInput input = ManualInput();
        input.protected_turn_ids = {"turn-keep"};
        input.main_request_budget = [&port](const nlohmann::json& snapshot) { return port(snapshot); };
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, profile, std::move(input));
        REQUIRE(result.applied);
        REQUIRE(port.snapshots.size() == 1);
        const nlohmann::json& snapshot = port.snapshots.front();
        // system 是账本根的主 system(压缩专用 system 不得混进来)。
        CHECK(snapshot.value("system", std::string()) == "你是 LubanCode。");
        const auto messages_it = snapshot.find("messages");
        REQUIRE(messages_it != snapshot.end());
        REQUIRE(messages_it->is_array());
        REQUIRE(messages_it->size() == 4);  // 摘要 + user + assistant(图片) + tool
        // 链头新摘要:applied 同形(user 携带正文,逐字)。
        CHECK((*messages_it)[0].value("role", std::string()) == "user");
        CHECK((*messages_it)[0].value("content", std::string()) == summary_text);
        // 保留尾部按链序原样:CJK 文本逐字在场。
        CHECK((*messages_it)[1].value("content", std::string()) == "看看这张图,再查一下旧档。");
        // 图片块与文字块保真(真实输入快照,不是合成字节数)。
        const nlohmann::json& assistant_content = (*messages_it)[2]["content"];
        REQUIRE(assistant_content.is_array());
        REQUIRE(assistant_content.size() == 2);
        CHECK(assistant_content[0].value("type", std::string()) == "image");
        CHECK(assistant_content[0]["source"].value("data", std::string()) == "aGVsbG8gc2NhcHNob3Q=");
        CHECK(assistant_content[1].value("text", std::string()) == "图里是登录页");
        // 工具结果原样:tool_call_id 与正文逐字。
        CHECK((*messages_it)[3].value("role", std::string()) == "tool");
        CHECK((*messages_it)[3].value("tool_call_id", std::string()) == "action-keep");
        CHECK((*messages_it)[3].value("content", std::string()) == "旧档查到三份,路径见上。");
    }
    CHECK(VerifyV3File(harness.jsonl).ok);
}

TEST_CASE("AR-10 评估口失败:fail closed,候选保留,链一字不动") {
    const auto run_with = [&](const char* tag,
                              std::function<std::expected<nlohmann::json, std::string>()> answer,
                              const std::string& expect_detail_fragment) {
        Harness harness(tag);
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-one", BigText(600));
        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply(BigText(200, 's'), {"continue"});
            return reply;
        };
        V3CompactProfile profile = BaseProfile();
        profile.main_window_tokens = 100000;
        profile.main_output_reserve_tokens = 8192;
        StubMainRequestBudget port;
        port.answer = std::move(answer);
        V3CompactRunInput input = ManualInput();
        input.main_request_budget = [&port](const nlohmann::json& snapshot) { return port(snapshot); };
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, profile, std::move(input));
        CHECK(!result.applied);
        CHECK(result.terminal_kind == "rejected");
        CHECK(result.reason == "validation_failed");
        const auto lines = ReadJsonLines(harness.jsonl);
        const nlohmann::json* check = FindValidationCheck(lines, "post_compact_budget");
        REQUIRE(check != nullptr);
        CHECK(!check->value("passed", false));
        CHECK(check->value("detail", std::string()).find(expect_detail_fragment) !=
              std::string::npos);
        CHECK(EventsOf(lines, "compact.applied").empty());
        CHECK(writer->context().chain.size() == 3);  // system + 一轮两条,原样
        CHECK(VerifyV3File(harness.jsonl).ok);
    };
    // 槽报错(用户估算器失败):错误原样进 check,不回落旧尺假装核过。
    run_with("ar10-port-error",
             [] {
                 return std::expected<nlohmann::json, std::string>(
                     std::unexpected(std::string("compact.estimate_failed: 用户估算器炸了")));
             },
             "compact.estimate_failed: 用户估算器炸了");
    // 形状不合:缺 estimatedInputTokens。
    run_with("ar10-port-shape",
             [] {
                 return std::expected<nlohmann::json, std::string>(
                     nlohmann::json{{"estimator", "stub-main-v9"}});
             },
             "compact.estimate_bad_shape");
    // 形状不合:负数。
    run_with("ar10-port-negative",
             [] {
                 return std::expected<nlohmann::json, std::string>(
                     nlohmann::json{{"estimatedInputTokens", -5}});
             },
             "compact.estimate_bad_shape");
}

TEST_CASE("AR-10 最终快照的预留压过 profile:FD-02 接缝") {
    // profile 预留 8192:口报 95000 时按 profile 必超(103192 > 100000),
    // 按 FD-02 最终出站快照的真预留 4000 则放行(99000 <= 100000)。
    {
        Harness harness("ar10-reserve-override");
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-one", BigText(600));
        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply(BigText(200, 's'), {"continue"});
            return reply;
        };
        V3CompactProfile profile = BaseProfile();
        profile.main_window_tokens = 100000;
        profile.main_output_reserve_tokens = 8192;
        StubMainRequestBudget port;
        port.answer = [] {
            return std::expected<nlohmann::json, std::string>(nlohmann::json{
                {"estimatedInputTokens", 95000}, {"outputReserveTokens", 4000}});
        };
        V3CompactRunInput input = ManualInput();
        input.main_request_budget = [&port](const nlohmann::json& snapshot) { return port(snapshot); };
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, profile, std::move(input));
        REQUIRE(result.applied);
        const auto lines = ReadJsonLines(harness.jsonl);
        const auto applied = EventsOf(lines, "compact.applied");
        REQUIRE(applied.size() == 1);
        const nlohmann::json& metric = (*applied.front())["payload"]["tokenMetric"];
        REQUIRE(metric.contains("budgetGate"));
        CHECK(metric["budgetGate"].value("outputReserveTokens", std::uint64_t{0}) == 4000);
        CHECK(VerifyV3File(harness.jsonl).ok);
    }
    // 镜像:口带窄输入但真预留大(95000 + 6000 > 100000)照样拦。
    {
        Harness harness("ar10-reserve-over");
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-one", BigText(600));
        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply(BigText(200, 's'), {"continue"});
            return reply;
        };
        V3CompactProfile profile = BaseProfile();
        profile.main_window_tokens = 100000;
        profile.main_output_reserve_tokens = 4000;
        StubMainRequestBudget port;
        port.answer = [] {
            return std::expected<nlohmann::json, std::string>(nlohmann::json{
                {"estimatedInputTokens", 95000}, {"outputReserveTokens", 6000}});
        };
        V3CompactRunInput input = ManualInput();
        input.main_request_budget = [&port](const nlohmann::json& snapshot) { return port(snapshot); };
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, profile, std::move(input));
        CHECK(!result.applied);
        const auto lines = ReadJsonLines(harness.jsonl);
        const nlohmann::json* check = FindValidationCheck(lines, "post_compact_budget");
        REQUIRE(check != nullptr);
        CHECK(!check->value("passed", false));
        CHECK(VerifyV3File(harness.jsonl).ok);
    }
}

TEST_CASE("AR-10 未注口:旧路一字不变") {
    // 没注 main_request_budget 的调用方:门禁走旧结构尺(失败文案不带
    // "主请求评估口"),applied 的 tokenMetric 不带 budgetGate 键。
    {
        Harness harness("ar10-legacy-fail");
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-one", BigText(600));
        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply(BigText(200, 's'), {"continue"});
            return reply;
        };
        V3CompactProfile profile = BaseProfile();
        profile.main_window_tokens = 50;  // 结构尺就装不下
        profile.main_output_reserve_tokens = 8192;
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, profile, ManualInput());
        CHECK(!result.applied);
        CHECK(result.reason == "validation_failed");
        const auto lines = ReadJsonLines(harness.jsonl);
        const nlohmann::json* check = FindValidationCheck(lines, "post_compact_budget");
        REQUIRE(check != nullptr);
        const std::string detail = check->value("detail", std::string());
        CHECK(detail.find("压缩后上下文") != std::string::npos);
        CHECK(detail.find("主请求评估口") == std::string::npos);
        CHECK(VerifyV3File(harness.jsonl).ok);
    }
    {
        Harness harness("ar10-legacy-pass");
        auto writer = harness.Start();
        REQUIRE(writer.has_value());
        harness.SeedTurn(*writer, "turn-one", BigText(600));
        StubClient client;
        client.respond = [] {
            V3CompactModelReply reply;
            reply.ok = true;
            reply.text = ManifestReply(BigText(200, 's'), {"continue"});
            return reply;
        };
        V3CompactProfile profile = BaseProfile();
        profile.main_window_tokens = 100000;
        const V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, client, profile, ManualInput());
        REQUIRE(result.applied);
        const auto lines = ReadJsonLines(harness.jsonl);
        const auto applied = EventsOf(lines, "compact.applied");
        REQUIRE(applied.size() == 1);
        const nlohmann::json& metric = (*applied.front())["payload"]["tokenMetric"];
        CHECK_FALSE(metric.contains("budgetGate"));
        CHECK(metric.value("estimator", std::string()) == "utf8_bytes_div4");
        CHECK(VerifyV3File(harness.jsonl).ok);
    }
}

TEST_CASE("SerializeV3CompactMaterialPrompt: 序列化历史工具与思考为单条纯文本,不残留结构块") {
    const std::vector<nlohmann::json> material = {
        nlohmann::json::object({{"role", "user"}, {"content", "排查 OCA4MM 压缩报错"}}),
        nlohmann::json::object(
            {{"role", "assistant"},
             {"content", nlohmann::json::array(
                             {nlohmann::json{{"type", "text"}, {"text", "[历史思考记录]\n先看日志"}},
                              nlohmann::json{{"type", "text"}, {"text", "我来搜索 compact 事件"}}})},
             {"tool_calls",
              nlohmann::json::array({nlohmann::json::object(
                  {{"id", "toolu_01"},
                   {"type", "function"},
                   {"function",
                    nlohmann::json{{"name", "search"}, {"arguments", "{\"q\":\"compact\"}"}}}})})}}),
        nlohmann::json::object(
            {{"role", "tool"}, {"tool_call_id", "toolu_01"}, {"content", "命中 3 条记录"}}),
        nlohmann::json::object(
            {{"role", "user"}, {"content", "请把以下材料压缩成交接摘要,输出末尾 JSON manifest。"}}),
    };
    const std::string prompt = lubancode::runtime::SerializeV3CompactMaterialPrompt(material);
    CHECK(prompt.find("<conversation_material>") != std::string::npos);
    CHECK(prompt.find("</conversation_material>") != std::string::npos);
    CHECK(prompt.find("排查 OCA4MM 压缩报错") != std::string::npos);
    CHECK(prompt.find("[历史思考记录]\n先看日志") != std::string::npos);
    CHECK(prompt.find("[工具调用 search (id=toolu_01)]") != std::string::npos);
    CHECK(prompt.find("{\"q\":\"compact\"}") != std::string::npos);
    CHECK(prompt.find("[消息 3 | tool_result id=toolu_01]") != std::string::npos);
    CHECK(prompt.find("命中 3 条记录") != std::string::npos);
    CHECK(prompt.rfind("请把以下材料压缩成交接摘要,输出末尾 JSON manifest。") >
          prompt.find("</conversation_material>"));
}

TEST_CASE("EstimateV3CurrentChainTokens 与失败时 tokens_before 同尺落值") {
    Harness harness("chain-tokens-fail");
    auto writer = harness.Start();
    REQUIRE(writer.has_value());
    harness.SeedTurn(*writer, "turn-1", BigText(800, 'a'));
    harness.SeedTurn(*writer, "turn-2", BigText(800, 'b'));
    const std::uint64_t live_chain_tokens =
        lubancode::runtime::EstimateV3CurrentChainTokens(*writer);
    CHECK(live_chain_tokens > 0);

    StubClient fail_client;
    fail_client.respond = [] {
        V3CompactModelReply reply;
        reply.ok = false;
        reply.error_code = "provider_error";
        reply.error_detail = "Upstream returned an empty response. Please retry.";
        return reply;
    };
    const V3CompactRunResult failed =
        lubancode::runtime::RunV3Compact(*writer, fail_client, BaseProfile(), ManualInput());
    CHECK_FALSE(failed.applied);
    CHECK(failed.tokens_before == live_chain_tokens);
}
