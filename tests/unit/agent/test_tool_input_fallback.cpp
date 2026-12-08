// 工具入参兜底(开源模型坏 JSON 单)的 loop 层:FakeBackend 按脚本吐坏
// 入参,钉住——坏 JSON 与长度截断不执行、配对的 is_error 结果回喂模型、
// 终态栅栏照落;修补过的照执行且结果附注不静默;schema 浅检拦缺必填与
// 类型错,数字字符串宽容转换。

#include <doctest/doctest.h>

#include <atomic>
#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "agent/agent.hpp"
#include "agent/loop.hpp"
#include "agent/tool_trace.hpp"
#include "api/backend.hpp"
#include "api/tool_args_repair.hpp"
#include "api/types.hpp"
#include "platform/log_sink.hpp"
#include "tools/registry.hpp"
#include "tools/schema_check.hpp"
#include "tools/tool.hpp"

using namespace lubancode;

namespace {

// 按脚本吐事件的假后端(同 test_loop 的款,删去取消/序列化分支)。
class FakeBackend : public api::Backend {
public:
    std::vector<std::vector<api::StreamEvent>> scripts;
    std::vector<api::Request> captured_requests;

    std::expected<void, api::Error> send_stream(
        const api::Request& request,
        const std::function<void(const api::StreamEvent&)>& on_event,
        const std::atomic<bool>* /*cancel*/ = nullptr) override {
        captured_requests.push_back(request);
        const std::size_t idx = captured_requests.size() - 1;
        if (idx >= scripts.size()) {
            return std::unexpected(api::Error{api::ErrorKind::Api, "FakeBackend: 脚本用完了", 0});
        }
        for (const auto& event : scripts[idx]) {
            on_event(event);
        }
        return {};
    }
};

// 带 schema 的假写工具:path 必填 string,content string,timeout integer。
class SchemaTool : public tools::Tool {
public:
    std::string name() const override { return "write_file"; }
    std::string description() const override { return "fake write tool"; }
    nlohmann::json input_schema() const override {
        return nlohmann::json{
            {"type", "object"},
            {"properties",
             nlohmann::json{{"path", nlohmann::json{{"type", "string"}}},
                            {"content", nlohmann::json{{"type", "string"}}},
                            {"timeout", nlohmann::json{{"type", "integer"}}}}},
            {"required", nlohmann::json::array({"path"})},
        };
    }
    bool needs_confirm() const override { return false; }

    tools::Tool::Result execute(const nlohmann::json& input) override {
        ++call_count;
        last_input = input;
        return {"写好了", false};
    }

    int call_count = 0;
    nlohmann::json last_input;
};

std::vector<api::StreamEvent> ToolScript(const std::string& raw, const std::string& stop_reason = "tool_use") {
    return {
        api::MessageStart{"msg", "model"},
        api::ToolUseStart{0, "toolu_1", "write_file"},
        api::ToolUseInputDelta{0, raw},
        api::ContentBlockDone{0},
        api::MessageDone{stop_reason, api::Usage{}},
    };
}

std::vector<api::StreamEvent> TextOnlyScript(const std::string& text) {
    return {
        api::MessageStart{"msg", "model"},
        api::TextDelta{text},
        api::ContentBlockDone{0},
        api::MessageDone{"end_turn", api::Usage{}},
    };
}

struct Outcome {
    int call_count = 0;
    nlohmann::json last_input;
    std::optional<api::ToolResultBlock> result;
    std::size_t requests = 0;
    bool second_request_paired = false;  // 第二次请求带着同 id 的 tool_result
    std::vector<agent::ToolTraceEvent> finished;
};

// 跑一轮:坏入参一步,随后模型收口一句话。tool_result 从 history[2] 取。
Outcome RunWith(const std::string& raw, const std::string& stop_reason = "tool_use") {
    FakeBackend backend;
    backend.scripts = {ToolScript(raw, stop_reason), TextOnlyScript("收到")};
    tools::ToolRegistry registry;
    auto owned = std::make_unique<SchemaTool>();
    SchemaTool* tool = owned.get();
    registry.Register(std::move(owned));
    agent::Agent loop(backend, registry,
                      agent::AgentProfile{.request{.model = "test-model"}, .system_prompt = "system prompt"});
    Outcome outcome;
    agent::TurnWiring callbacks;
    callbacks.on_tool_trace = [&outcome](const agent::ToolTraceEvent& event) {
        if (event.kind == agent::ToolTraceEventKind::ExecutionFinished) {
            outcome.finished.push_back(event);
        }
    };
    const auto run = loop.Run("写个文件", callbacks);
    REQUIRE(run.has_value());
    outcome.call_count = tool->call_count;
    outcome.last_input = tool->last_input;
    outcome.requests = backend.captured_requests.size();
    REQUIRE(loop.history().size() >= 3);
    const auto& tool_result_msg = loop.history()[2];
    REQUIRE(tool_result_msg.content.size() == 1);
    REQUIRE(std::holds_alternative<api::ToolResultBlock>(tool_result_msg.content[0]));
    outcome.result = std::get<api::ToolResultBlock>(tool_result_msg.content[0]);
    if (backend.captured_requests.size() >= 2 && backend.captured_requests[1].messages.size() >= 3) {
        const auto& paired = backend.captured_requests[1].messages[2];
        for (const auto& block : paired.content) {
            if (const auto* r = std::get_if<api::ToolResultBlock>(&block); r != nullptr && r->tool_use_id == "toolu_1") {
                outcome.second_request_paired = true;
            }
        }
    }
    return outcome;
}

}  // namespace

TEST_CASE("入参兜底 loop:坏 JSON 不执行,配对 is_error 结果写清工具名、病因与原文片段") {
    const Outcome outcome = RunWith("{path: a.txt, content: hi}");
    CHECK(outcome.call_count == 0);
    REQUIRE(outcome.result.has_value());
    CHECK(outcome.result->tool_use_id == "toolu_1");
    CHECK(outcome.result->is_error);
    CHECK(outcome.result->content.find("write_file") != std::string::npos);
    CHECK(outcome.result->content.find("不是合法 JSON") != std::string::npos);
    CHECK(outcome.result->content.find("{path: a.txt") != std::string::npos);
    CHECK(outcome.second_request_paired);
    CHECK(outcome.requests == 2);
    // 终态栅栏照落:稳定码 tool.input.invalid_json,按 schema 拒(确定没执行)。
    REQUIRE(outcome.finished.size() == 1);
    CHECK(outcome.finished[0].error_code == api::kErrToolInputInvalidJson);
    CHECK(outcome.finished[0].outcome == agent::ToolOutcome::SchemaRejected);
}

TEST_CASE("入参兜底 loop:max_tokens 截断的半截写入不补齐执行,错误点明拆小分多次写") {
    const Outcome outcome = RunWith(R"({"path":"big.txt","content":"第一段内容……)", "max_tokens");
    CHECK(outcome.call_count == 0);
    REQUIRE(outcome.result.has_value());
    CHECK(outcome.result->is_error);
    CHECK(outcome.result->content.find("截断") != std::string::npos);
    CHECK(outcome.result->content.find("拆小分多次写") != std::string::npos);
    CHECK(outcome.second_request_paired);
    REQUIRE(outcome.finished.size() == 1);
    CHECK(outcome.finished[0].error_code == api::kErrToolInputTruncated);
}

TEST_CASE("入参兜底 loop:尾逗号修补后照执行,结果尾巴附注修了什么") {
    const Outcome outcome = RunWith(R"({"path":"a.txt","content":"hi",})");
    CHECK(outcome.call_count == 1);
    CHECK(outcome.last_input.at("path") == "a.txt");
    REQUIRE(outcome.result.has_value());
    CHECK_FALSE(outcome.result->is_error);
    CHECK(outcome.result->content.find("写好了") != std::string::npos);
    CHECK(outcome.result->content.find("[宿主附注]") != std::string::npos);
    CHECK(outcome.result->content.find("逗号") != std::string::npos);
}

TEST_CASE("入参兜底 loop:schema 预检缺必填字段,不执行并写明缺哪个、期望类型") {
    const Outcome outcome = RunWith(R"({"content":"hi"})");
    CHECK(outcome.call_count == 0);
    REQUIRE(outcome.result.has_value());
    CHECK(outcome.result->is_error);
    CHECK(outcome.result->content.find("缺少必填字段 path") != std::string::npos);
    CHECK(outcome.result->content.find("string") != std::string::npos);
    CHECK(outcome.second_request_paired);
    REQUIRE(outcome.finished.size() == 1);
    CHECK(outcome.finished[0].error_code == api::kErrToolInputSchemaInvalid);
}

TEST_CASE("入参兜底 loop:schema 预检类型明显错,不执行并写明期望类型") {
    const Outcome outcome = RunWith(R"({"path":42})");
    CHECK(outcome.call_count == 0);
    REQUIRE(outcome.result.has_value());
    CHECK(outcome.result->is_error);
    CHECK(outcome.result->content.find("path") != std::string::npos);
    CHECK(outcome.result->content.find("类型应是 string") != std::string::npos);
}

TEST_CASE("入参兜底 loop:integer 字段收到数字字符串宽容转数,照执行并附注") {
    const Outcome outcome = RunWith(R"({"path":"a.txt","timeout":"120"})");
    CHECK(outcome.call_count == 1);
    REQUIRE(outcome.last_input.contains("timeout"));
    CHECK(outcome.last_input.at("timeout").is_number_integer());
    CHECK(outcome.last_input.at("timeout") == 120);
    REQUIRE(outcome.result.has_value());
    CHECK_FALSE(outcome.result->is_error);
    CHECK(outcome.result->content.find("120") != std::string::npos);
    CHECK(outcome.result->content.find("[宿主附注]") != std::string::npos);
}

TEST_CASE("入参兜底 loop:integer 字段给非数字串照拒;可选字段给 null 不拦") {
    {
        const Outcome outcome = RunWith(R"({"path":"a.txt","timeout":"soon"})");
        CHECK(outcome.call_count == 0);
        REQUIRE(outcome.result.has_value());
        CHECK(outcome.result->content.find("类型应是 integer") != std::string::npos);
    }
    {
        const Outcome outcome = RunWith(R"({"path":"a.txt","timeout":null})");
        CHECK(outcome.call_count == 1);
        REQUIRE(outcome.result.has_value());
        CHECK_FALSE(outcome.result->is_error);
        CHECK(outcome.result->content.find("[宿主附注]") == std::string::npos);
    }
}

TEST_CASE("入参兜底 loop:严格合法的入参一字不动,结果不带附注") {
    const Outcome outcome = RunWith(R"({"path":"a.txt","content":"hi","timeout":5})");
    CHECK(outcome.call_count == 1);
    REQUIRE(outcome.result.has_value());
    CHECK(outcome.result->content == "写好了");
}

namespace {

// 与真实 edit_file 同 schema 的假编辑工具(免落盘,专验预检别名与报错提示)。
class FakeEditTool : public tools::Tool {
public:
    explicit FakeEditTool(std::string tool_name = "edit_file") : name_(std::move(tool_name)) {}

    std::string name() const override { return name_; }
    std::string description() const override { return "fake edit tool"; }
    nlohmann::json input_schema() const override {
        return nlohmann::json{
            {"type", "object"},
            {"properties",
             nlohmann::json{{"path", nlohmann::json{{"type", "string"}}},
                            {"old_string", nlohmann::json{{"type", "string"}}},
                            {"new_string", nlohmann::json{{"type", "string"}}},
                            {"replace_all", nlohmann::json{{"type", "boolean"}}}}},
            {"required", nlohmann::json::array({"path", "old_string", "new_string"})},
        };
    }
    bool needs_confirm() const override { return false; }

    tools::Tool::Result execute(const nlohmann::json& input) override {
        ++call_count;
        seen_inputs.push_back(input);
        return {"精确匹配,替换了 1 处", false};
    }

    int call_count = 0;
    std::vector<nlohmann::json> seen_inputs;

private:
    std::string name_;
};

struct LogGuard {
    std::vector<platform::LogRecord> records;
    LogGuard() {
        platform::LogSink::Instance().SetWriter([this](const platform::LogRecord& record) {
            records.push_back(record);
        });
    }
    ~LogGuard() { platform::LogSink::Instance().SetWriter(nullptr); }
};

}  // namespace

TEST_CASE("入参兜底 loop:缺必填字段时点名未识别字段,近似别名给出是否想用提示") {
    {
        const Outcome outcome = RunWith(R"({"file_path":"a.txt","content":"hi"})");
        CHECK(outcome.call_count == 0);
        REQUIRE(outcome.result.has_value());
        CHECK(outcome.result->is_error);
        CHECK(outcome.result->content.find("缺少必填字段 path(期望类型 string)") != std::string::npos);
        CHECK(outcome.result->content.find("收到未识别字段: file_path(是否想用 path?)") != std::string::npos);
    }
    {
        const Outcome outcome = RunWith(R"({"unrelated_key":"hi"})");
        CHECK(outcome.call_count == 0);
        REQUIRE(outcome.result.has_value());
        CHECK(outcome.result->is_error);
        CHECK(outcome.result->content.find("缺少必填字段 path(期望类型 string)") != std::string::npos);
        CHECK(outcome.result->content.find("收到未识别字段: unrelated_key") != std::string::npos);
        CHECK(outcome.result->content.find("是否想用") == std::string::npos);
    }
}

TEST_CASE("edit_file 窄别名兼容:同一消息并行三次 new_str 归一化为 new_string,附注并记日志") {
    LogGuard logs;
    FakeBackend backend;
    backend.scripts = {
        {
            api::MessageStart{"msg", "model"},
            api::ToolUseStart{0, "toolu_e1", "edit_file"},
            api::ToolUseInputDelta{0, R"({"path":"a.cpp","old_string":"x","new_str":"x1"})"},
            api::ContentBlockDone{0},
            api::ToolUseStart{1, "toolu_e2", "edit_file"},
            api::ToolUseInputDelta{1, R"({"path":"b.cpp","old_string":"y","new_str":"y1"})"},
            api::ContentBlockDone{1},
            api::ToolUseStart{2, "toolu_e3", "edit_file"},
            api::ToolUseInputDelta{2, R"({"path":"c.cpp","old_string":"z","new_str":""})"},
            api::ContentBlockDone{2},
            api::MessageDone{"tool_use", api::Usage{}},
        },
        TextOnlyScript("三处已改完"),
    };

    tools::ToolRegistry registry;
    auto owned = std::make_unique<FakeEditTool>();
    FakeEditTool* edit_tool = owned.get();
    registry.Register(std::move(owned));

    agent::Agent loop(backend, registry,
                      agent::AgentProfile{.request{.model = "test-model"}, .system_prompt = "system prompt"});
    const auto run = loop.Run("改三处", agent::TurnWiring{});
    REQUIRE(run.has_value());

    CHECK(edit_tool->call_count == 3);
    REQUIRE(edit_tool->seen_inputs.size() == 3);
    CHECK(edit_tool->seen_inputs[0].at("new_string") == "x1");
    CHECK_FALSE(edit_tool->seen_inputs[0].contains("new_str"));
    CHECK(edit_tool->seen_inputs[1].at("new_string") == "y1");
    CHECK_FALSE(edit_tool->seen_inputs[1].contains("new_str"));
    CHECK(edit_tool->seen_inputs[2].at("new_string") == "");
    CHECK_FALSE(edit_tool->seen_inputs[2].contains("new_str"));

    // history 里 assistant 原消息保持模型原始入参不动(可审计)。
    REQUIRE(loop.history().size() >= 3);
    const auto& assistant_msg = loop.history()[1];
    REQUIRE(assistant_msg.content.size() == 3);
    const auto& raw_first = std::get<api::ToolUseBlock>(assistant_msg.content[0]);
    CHECK(raw_first.input.contains("new_str"));
    CHECK_FALSE(raw_first.input.contains("new_string"));

    // 三枚结果均成功并带宿主附注提示下次改用 new_string。
    const auto& result_msg = loop.history()[2];
    REQUIRE(result_msg.content.size() == 3);
    for (std::size_t i = 0; i < 3; ++i) {
        const auto& block = std::get<api::ToolResultBlock>(result_msg.content[i]);
        CHECK_FALSE(block.is_error);
        CHECK(block.content.find("精确匹配,替换了 1 处") != std::string::npos);
        CHECK(block.content.find("[宿主附注]") != std::string::npos);
        CHECK(block.content.find("new_str") != std::string::npos);
        CHECK(block.content.find("new_string") != std::string::npos);
    }

    // 每次归一化各记一条 Info 日志,方便统计模型串写频率。
    int alias_log_count = 0;
    for (const auto& rec : logs.records) {
        if (rec.level == platform::LogLevel::Info && rec.component == "loop" &&
            rec.message.find("[tool-input-alias] tool=edit_file alias=new_str->new_string") != std::string::npos) {
            ++alias_log_count;
        }
    }
    CHECK(alias_log_count == 3);
}

TEST_CASE("edit_file 窄别名边界:new_string 与 new_str 并存直拒;非字符串不归一化;仅限 edit_file.new_str") {
    FakeEditTool edit_tool;
    const nlohmann::json schema = edit_tool.input_schema();

    // 1. 同时出现 new_string 与 new_str:直接报错,不静默二选一。
    {
        nlohmann::json both = {{"path", "a.cpp"}, {"old_string", "a"}, {"new_string", "b"}, {"new_str", "c"}};
        const auto precheck = tools::PrecheckModelToolInput(both, schema, "edit_file");
        REQUIRE(precheck.error.has_value());
        CHECK(precheck.error->find("new_string") != std::string::npos);
        CHECK(precheck.error->find("new_str") != std::string::npos);
    }

    // 2. new_str 类型不是 string:不归一化,按缺必填字段报错并提示是否想用 new_string。
    {
        nlohmann::json non_str = {{"path", "a.cpp"}, {"old_string", "a"}, {"new_str", 42}};
        const auto precheck = tools::PrecheckModelToolInput(non_str, schema, "edit_file");
        REQUIRE(precheck.error.has_value());
        CHECK(precheck.error->find("缺少必填字段 new_string(期望类型 string)") != std::string::npos);
        CHECK(precheck.error->find("收到未识别字段: new_str(是否想用 new_string?)") != std::string::npos);
        CHECK(precheck.alias_logs.empty());
    }

    // 3. 别的工具就算有 new_string 必填字段,也不享受 new_str 自动归一化(只给报错提示)。
    {
        nlohmann::json other_tool_in = {{"path", "a.cpp"}, {"old_string", "a"}, {"new_str", "b"}};
        const auto precheck = tools::PrecheckModelToolInput(other_tool_in, schema, "custom_editor");
        REQUIRE(precheck.error.has_value());
        CHECK(precheck.error->find("缺少必填字段 new_string(期望类型 string)") != std::string::npos);
        CHECK(precheck.error->find("收到未识别字段: new_str(是否想用 new_string?)") != std::string::npos);
        CHECK_FALSE(other_tool_in.contains("new_string"));
    }

    // 4. edit_file 的其他字段(如 old_str)不做静默别名归一化,走未识别字段提示。
    {
        nlohmann::json old_alias = {{"path", "a.cpp"}, {"old_str", "a"}, {"new_string", "b"}};
        const auto precheck = tools::PrecheckModelToolInput(old_alias, schema, "edit_file");
        REQUIRE(precheck.error.has_value());
        CHECK(precheck.error->find("缺少必填字段 old_string(期望类型 string)") != std::string::npos);
        CHECK(precheck.error->find("收到未识别字段: old_str(是否想用 old_string?)") != std::string::npos);
    }
}
