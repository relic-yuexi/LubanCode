// UI-B(0.12.0):工具条目化渲染的纯函数单测——FormatTranscriptItem 的
// 五种状态 × 彩色/plain、超宽截断、多行摘要缩进、子代理条目缩进,以及
// 各工具的参数摘要(BuildToolTitle)和结果摘要(run_command 退出码+耗时、
// write/edit 的 +N -M、错误前 5 行截断……)生成逻辑。

#include <doctest/doctest.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "cli/theme.hpp"
#include "cli/tool_display.hpp"
#include "cli/transcript.hpp"
#include "cli/turn_renderer.hpp"  // RenderTurnView(主面板路径的间距收口)
#include "cli/line_editor.hpp"  // DisplayWidthUtf8
#include "runtime/turn_view.hpp"

using lubancode::cli::AgentDoneSummary;
using lubancode::cli::BlockRole;
using lubancode::cli::BuildToolTitle;
using lubancode::cli::BuiltinTheme;
using lubancode::cli::CountLines;
using lubancode::cli::ErrorSummaryLines;
using lubancode::cli::PlanFileDiffPreviewPresentation;
using lubancode::cli::FormatRestoredHistory;
using lubancode::cli::FormatTranscriptItem;
using lubancode::cli::FormatUserPromptBlock;
using lubancode::cli::GapBetween;
using lubancode::cli::LayoutUserPromptBlock;
using lubancode::cli::ParseRunCommandExitCode;
using lubancode::cli::ReadFileDoneSummary;
using lubancode::cli::RunCommandDoneSummary;
using lubancode::cli::SearchDoneSummary;
using lubancode::cli::TranscriptItem;
using lubancode::cli::TranscriptKind;
using lubancode::cli::TranscriptStatus;
using lubancode::cli::TranscriptStatusWord;
using lubancode::cli::TruncateUtf8Bytes;
using lubancode::cli::TruncateUtf8Codepoints;
using lubancode::cli::WriteDiffSummary;

TEST_CASE("文件 diff 预览占位:自动路零滚屏,确认路留预览实高加确认区") {
    const auto automatic = PlanFileDiffPreviewPresentation(/*preview_rows=*/17, /*automatic=*/true);
    CHECK_FALSE(automatic.paint_preview);
    CHECK(automatic.reserve_rows == 0);

    const auto confirmation = PlanFileDiffPreviewPresentation(/*preview_rows=*/17, /*automatic=*/false);
    CHECK(confirmation.paint_preview);
    CHECK(confirmation.reserve_rows == 17 + lubancode::cli::kConfirmInteractionReserveRows);

    const auto defensive = PlanFileDiffPreviewPresentation(/*preview_rows=*/-4, /*automatic=*/false);
    CHECK(defensive.reserve_rows == lubancode::cli::kConfirmInteractionReserveRows);
}

namespace {

constexpr const char* kDot = "\xE2\x97\x8F";    // ●
constexpr const char* kElbow = "\xE2\x8E\xBF";  // ⎿

TranscriptItem MakeItem(TranscriptStatus status, TranscriptKind kind = TranscriptKind::Tool) {
    TranscriptItem item;
    item.id = 1;
    item.kind = kind;
    item.tool_name = "run_command";
    item.title = "run_command(git log --oneline -3)";
    item.summary_lines = {"Done · 退出码 0 · 1.2s"};
    item.status = status;
    return item;
}

}  // namespace

// ---- 用户输入背景块(终端用户输入背景块单) --------------------------------

TEST_CASE("LayoutUserPromptBlock: plain 主题一行输入铺「> 正文」,无 ANSI") {
    const auto layout = LayoutUserPromptBlock("你好", BuiltinTheme("plain"), 80);
    REQUIRE(layout.rows.size() == 1);
    CHECK(layout.rows[0].text == "> 你好");
    CHECK(layout.block_width == 79);
}

TEST_CASE("LayoutUserPromptBlock: 彩色主题整行铺背景,每行开/关,不只染字") {
    const auto dark = BuiltinTheme("dark");
    const auto layout = LayoutUserPromptBlock("两行输入", dark, 80);
    REQUIRE(layout.rows.size() == 1);
    const std::string& line = layout.rows[0].text;
    CHECK(line.find(dark.surface_user_bg) == 0);        // 行首开背景
    // 提示符在底色上:bg + marker + "> "(marker 自带前景色,不另起背景)。
    CHECK(line.find(dark.surface_user_marker + "> ") != std::string::npos);
    CHECK(line.find(dark.surface_user_bg + dark.surface_user_fg + "两行输入") != std::string::npos);
    CHECK(line.find("\x1b[0m") != std::string::npos);   // 有关色
    CHECK(line.find("\x1b[0m") != line.size() - 4);     // 关色之后还有 padding 收尾
    // 整行铺满到 block_width:去掉 ANSI 后的可见字符数(空格也算)应到 79 列。
    std::string visible;
    bool in_esc = false;
    for (const char c : line) {
        if (c == '\x1b') {
            in_esc = true;
            continue;
        }
        if (in_esc) {
            if (c == 'm') {
                in_esc = false;
            }
            continue;
        }
        visible += c;
    }
    CHECK(lubancode::cli::DisplayWidthUtf8(visible) == 79U);
}

TEST_CASE("LayoutUserPromptBlock: 多行逐行补齐,末行也补齐;空白 prompt 无色块") {
    const auto layout = LayoutUserPromptBlock("第一行\n第二行", BuiltinTheme("plain"), 80);
    REQUIRE(layout.rows.size() == 2);
    CHECK(layout.rows[0].text == "> 第一行");
    CHECK(layout.rows[1].text == "  第二行");  // 续行缩进两格(composer 同款)

    // 全空白输入:不生成空色块。
    CHECK(LayoutUserPromptBlock("  \n \t", BuiltinTheme("plain"), 80).rows.empty());
    CHECK(LayoutUserPromptBlock("", BuiltinTheme("plain"), 80).rows.empty());
}

TEST_CASE("LayoutUserPromptBlock: CJK 长行按显示宽折行,不切半个宽字") {
    const std::string long_line(60, 'A');  // 60 列 ASCII,75 列容量内不折
    const auto single = LayoutUserPromptBlock(long_line, BuiltinTheme("plain"), 80);
    REQUIRE(single.rows.size() == 1);
    CHECK(single.content_width == 75);  // 79 - padding*2 - 提示符 2

    // 80 个"好"(UTF-8 各 3 字节) = 160 显示列,必折。原先写成
    // std::string(80, U'好')——char 拿 char32_t 初始化被逼窄成 '}',
    // 从没真测过宽字,GCC -Woverflow 抓了正着。
    std::string wide;
    for (int i = 0; i < 80; ++i) {
        wide += "好";
    }
    const auto layout = LayoutUserPromptBlock(wide, BuiltinTheme("plain"), 80);
    REQUIRE(layout.rows.size() >= 2);
    // 每行 "> " 或 "  " 前缀(各两列) + 正文,正文显示宽不超容量。
    for (const auto& row : layout.rows) {
        REQUIRE(row.text.size() >= 2);
        const std::string body = row.text.substr(2);
        CHECK(lubancode::cli::DisplayWidthUtf8(body) <= layout.content_width);
    }
    // 拼回去一个字不少(折行不丢字)。
    std::string joined;
    for (std::size_t i = 0; i < layout.rows.size(); ++i) {
        joined += layout.rows[i].text.substr(2);
    }
    CHECK(joined == wide);
}

TEST_CASE("LayoutUserPromptBlock: plain 无一个转义字节;彩色多行每行各自开背景") {
    const auto dark = BuiltinTheme("dark");
    const auto layout = LayoutUserPromptBlock("甲\n乙", dark, 80);
    REQUIRE(layout.rows.size() == 2);
    for (const auto& row : layout.rows) {
        CHECK(row.text.find(dark.surface_user_bg) != std::string::npos);
        CHECK(row.text.find("\x1b[0m") != std::string::npos);
    }
    const auto plain_layout = LayoutUserPromptBlock("甲\n乙", BuiltinTheme("plain"), 80);
    for (const auto& row : plain_layout.rows) {
        CHECK(row.text.find('\x1b') == std::string::npos);
    }
}

TEST_CASE("FormatUserPromptBlock: 每行以换行收尾,块后不多垫空行") {
    const std::string text = FormatUserPromptBlock("问\n答", BuiltinTheme("plain"), 80);
    CHECK(text == "> 问\n  答\n");
}

TEST_CASE("GapBetween: 间距表——子项贴父项 0,其余留一口气 1") {
    CHECK(GapBetween(BlockRole::Tool, BlockRole::SubTool) == 0);
    CHECK(GapBetween(BlockRole::SubTool, BlockRole::SubTool) == 0);
    CHECK(GapBetween(BlockRole::UserPrompt, BlockRole::Thinking) == 1);
    CHECK(GapBetween(BlockRole::UserPrompt, BlockRole::Tool) == 1);
    CHECK(GapBetween(BlockRole::UserPrompt, BlockRole::AssistantText) == 1);
    CHECK(GapBetween(BlockRole::Tool, BlockRole::Tool) == 1);
    CHECK(GapBetween(BlockRole::Tool, BlockRole::AssistantText) == 1);
    CHECK(GapBetween(BlockRole::AssistantText, BlockRole::Tool) == 1);
    CHECK(GapBetween(BlockRole::Error, BlockRole::AssistantText) == 1);
    CHECK(GapBetween(BlockRole::AssistantText, BlockRole::TurnFooter) == 1);
}


// ---- FormatTranscriptItem:五种状态 × 彩色/plain ---------------------------

TEST_CASE("FormatTranscriptItem: plain 主题下五种状态各自的文字状态灯") {
    const auto theme = BuiltinTheme("plain");
    const struct {
        TranscriptStatus status;
        const char* word;
    } cases[] = {
        {TranscriptStatus::Running, "[RUNNING]"},   {TranscriptStatus::Ok, "[OK]"},
        {TranscriptStatus::Error, "[ERROR]"},       {TranscriptStatus::Cancelled, "[CANCELLED]"},
        {TranscriptStatus::Interrupted, "[INTERRUPTED]"},
    };
    for (const auto& c : cases) {
        const std::string out = FormatTranscriptItem(MakeItem(c.status), theme, 120);
        CHECK(out.find(c.word) == 0);  // 状态词在行首
        CHECK(out.find("run_command(git log --oneline -3)") != std::string::npos);
        CHECK(out.find("\x1b") == std::string::npos);  // plain 不夹任何 ANSI
        CHECK(out.find(kDot) == std::string::npos);    // plain 不用 ● 字符
    }
    // 待确认态(plain)是 [CONFIRM]
    const std::string pending = FormatTranscriptItem(MakeItem(TranscriptStatus::Pending), theme, 120);
    CHECK(pending.find("[CONFIRM]") == 0);
    CHECK(TranscriptStatusWord(TranscriptStatus::Pending) == "[CONFIRM]");
}

TEST_CASE("FormatTranscriptItem: 彩色主题只染状态灯,正文参数不染色") {
    const auto theme = BuiltinTheme("dark");
    const struct {
        TranscriptStatus status;
        std::string color;
    } cases[] = {
        // 排版批 6:状态灯走语义档——成功 table_pass、拒绝 table_skip、
        // 打断 row_muted(旧路裸写 "\x1b[2m"+tool_line 拼 dim,已收进语义
        // 档,全仓再无硬编码 ANSI)。
        {TranscriptStatus::Running, theme.tool_line},    // 执行中:黄
        {TranscriptStatus::Pending, theme.tool_line},    // 待确认:黄
        {TranscriptStatus::Ok, theme.table_pass},        // 成功:绿
        {TranscriptStatus::Error, theme.error},          // 失败:红
        {TranscriptStatus::Cancelled, theme.table_skip}, // 拒绝:灰
        {TranscriptStatus::Interrupted, theme.row_muted},  // 打断:淡灰
    };
    for (const auto& c : cases) {
        const std::string out = FormatTranscriptItem(MakeItem(c.status), theme, 120);
        // 状态灯:颜色 + ● + reset,紧跟一个空格,然后是不着色的正文
        const std::string light = c.color + kDot + theme.reset + " ";
        CHECK(out.find(light) == 0);
        // 正文(工具名)出现在 reset 之后——只染灯,不染参数
        CHECK(out.find("run_command(git log --oneline -3)") > out.find(theme.reset));
    }
}

TEST_CASE("FormatTranscriptItem: 摘要行缩进——⎿ 开头,续行再缩两空格") {
    const auto theme = BuiltinTheme("plain");
    TranscriptItem item = MakeItem(TranscriptStatus::Error);
    item.summary_lines = {"Error: 服务器未响应(超时 30s)", "连接在 tools/call 后关闭"};
    const std::string out = FormatTranscriptItem(item, theme, 120);
    CHECK(out.find("\n  " + std::string(kElbow) + " Error: 服务器未响应(超时 30s)\n") != std::string::npos);
    CHECK(out.find("\n    连接在 tools/call 后关闭\n") != std::string::npos);
}

TEST_CASE("FormatTranscriptItem: 子代理条目整体再缩四空格") {
    const auto theme = BuiltinTheme("plain");
    TranscriptItem item = MakeItem(TranscriptStatus::Ok, TranscriptKind::SubTool);
    item.summary_lines = {"读取 12 行", "第二行"};
    const std::string out = FormatTranscriptItem(item, theme, 120);
    CHECK(out.find("    [OK] ") == 0);
    CHECK(out.find("\n      " + std::string(kElbow) + " 读取 12 行\n") != std::string::npos);
    CHECK(out.find("\n        第二行\n") != std::string::npos);
}

TEST_CASE("FormatTranscriptItem: 首行超宽按终端宽截断加 ...") {
    const auto theme = BuiltinTheme("plain");
    TranscriptItem item = MakeItem(TranscriptStatus::Ok);
    item.title = "run_command(" + std::string(200, 'x') + ")";
    const int width = 40;
    const std::string out = FormatTranscriptItem(item, theme, width);
    const std::string first_line = out.substr(0, out.find('\n'));
    CHECK(first_line.size() <= static_cast<std::size_t>(width));  // 纯 ASCII,字节数即显示宽
    CHECK(first_line.find("...") != std::string::npos);
    // 宽度富余时不截断
    const std::string wide = FormatTranscriptItem(item, theme, 500);
    CHECK(wide.find(item.title) != std::string::npos);
}

TEST_CASE("FormatTranscriptItem: width<=0 不截断") {
    const auto theme = BuiltinTheme("plain");
    TranscriptItem item = MakeItem(TranscriptStatus::Ok);
    item.title = "run_command(" + std::string(300, 'y') + ")";
    const std::string out = FormatTranscriptItem(item, theme, 0);
    CHECK(out.find(item.title) != std::string::npos);
}

// ---- BuildToolTitle:各工具的参数摘要 --------------------------------------

TEST_CASE("BuildToolTitle: run_command 显示命令,read 显示路径与分页,write/edit 显示路径") {
    CHECK(BuildToolTitle("run_command", {{"command", "git status"}}) == "run_command(git status)");
    CHECK(BuildToolTitle("read_file", {{"path", "src/main.cpp"}}) == "read_file(src/main.cpp)");
    CHECK(BuildToolTitle("read_file", {{"path", "src/main.cpp"}, {"offset", 60}}) ==
          "read_file(src/main.cpp, offset=60)");
    CHECK(BuildToolTitle("read_file", {{"path", "src/main.cpp"}, {"limit", 80}}) ==
          "read_file(src/main.cpp, limit=80)");
    CHECK(BuildToolTitle("read_file", {{"path", "src/main.cpp"}, {"offset", 60}, {"limit", 80}}) ==
          "read_file(src/main.cpp, offset=60, limit=80)");
    CHECK(BuildToolTitle("write_file", {{"path", "a.txt"}, {"content", "xxx"}}) == "write_file(a.txt)");
    CHECK(BuildToolTitle("edit_file", {{"path", "b.txt"}, {"old_string", "o"}, {"new_string", "n"}}) ==
          "edit_file(b.txt)");
}

TEST_CASE("BuildToolTitle: agent 只认真正短 title,不拿 prompt 片段冒充") {
    const std::string long_prompt(100, 'p');
    const std::string title = BuildToolTitle("agent", {{"title", "项目记忆升级"}, {"prompt", long_prompt}});
    CHECK(title == "agent(项目记忆升级)");
    CHECK(title.find('p') == std::string::npos);  // prompt 一个字都不上标题
}

TEST_CASE("BuildToolTitle: ask_user 显示第一道问题,不把整份参数糊上屏") {
    const nlohmann::json input = {
        {"questions", nlohmann::json::array({{{"question", "你想选哪一种实现?"},
                                               {"options", nlohmann::json::array()}}})},
    };
    CHECK(BuildToolTitle("ask_user", input) == "ask_user(你想选哪一种实现?)");
}

TEST_CASE("BuildToolTitle: web_search 显示查询词，起点参数未到时不画空对象") {
    CHECK(BuildToolTitle("web_search", nlohmann::json::object()) == "web_search()");
    CHECK(BuildToolTitle("web_search", {{"type", "search"}, {"query", "LLM 强化学习 OPD"}}) ==
          "web_search(LLM 强化学习 OPD)");
    CHECK(BuildToolTitle("web_search", {{"queries", nlohmann::json::array({"a", "b"})}}) ==
          "web_search(2 queries)");
}

TEST_CASE("FormatRestoredHistory: 重放用户背景块、助手 Markdown 与配对工具，不把结果消息画成用户") {
    std::vector<lubancode::api::Message> messages;
    messages.push_back({lubancode::api::Role::User, {lubancode::api::TextBlock{"帮我读文件"}}});
    lubancode::api::Message assistant;
    assistant.role = lubancode::api::Role::Assistant;
    assistant.content.push_back(lubancode::api::TextBlock{"**正在查看**"});
    assistant.content.push_back(
        lubancode::api::ToolUseBlock{"call_1", "read_file", nlohmann::json{{"path", "a.txt"}}});
    messages.push_back(assistant);
    messages.push_back({lubancode::api::Role::User,
                        {lubancode::api::ToolResultBlock{"call_1", "第一行\n第二行\n", false}}});
    messages.push_back(
        {lubancode::api::Role::Assistant, {lubancode::api::TextBlock{"看完了。"}}});

    const std::string out = FormatRestoredHistory(messages, BuiltinTheme("plain"), 120, {2});
    // 用户消息铺成背景块:"> " 提示符 + 正文(与 live/Ctrl+L 同一颗
    // FormatUserPromptBlock),不再印 "> 你" 标头。
    CHECK(out.find("> 帮我读文件") != std::string::npos);
    CHECK(out.find("帮我读文件") != std::string::npos);
    CHECK(out.find("● 助手") != std::string::npos);
    CHECK(out.find("正在查看") != std::string::npos);
    CHECK(out.find("read_file(a.txt)") != std::string::npos);
    CHECK(out.find("第一行") != std::string::npos);
    CHECK(out.find("另有 1 行") != std::string::npos);
    CHECK(out.find("上下文压缩") != std::string::npos);
    CHECK(out.find("看完了") != std::string::npos);

    std::size_t user_headers = 0;
    for (std::size_t pos = out.find("> 帮我读文件"); pos != std::string::npos;
         pos = out.find("> 帮我读文件", pos + 1)) {
        ++user_headers;
    }
    CHECK(user_headers == 1);
}

TEST_CASE("BuildToolTitle: MCP 工具显示参数紧凑 JSON,换行压成空格") {
    const nlohmann::json input = {{"a", 17}, {"b", 25}};
    CHECK(BuildToolTitle("mcp__test__add", input) == "mcp__test__add(" + input.dump() + ")");
    const std::string multi = BuildToolTitle("run_command", {{"command", "echo a\necho b"}});
    CHECK(multi.find('\n') == std::string::npos);
}

TEST_CASE("BuildToolTitle: todo_write 显示几项") {
    const nlohmann::json input = {{"items", nlohmann::json::array({{{"content", "a"}}, {{"content", "b"}}})}};
    CHECK(BuildToolTitle("todo_write", input) == "todo_write(2 项)");
    CHECK(BuildToolTitle("todo_update", input) == "todo_update(2 项)");
}

// ---- 行统计、退出码解析 ----------------------------------------------------

TEST_CASE("CountLines: 空串 0 行,末尾没换行的最后一截也算一行") {
    CHECK(CountLines("") == 0);
    CHECK(CountLines("a") == 1);
    CHECK(CountLines("a\n") == 1);
    CHECK(CountLines("a\nb") == 2);
    CHECK(CountLines("a\nb\nc\n") == 3);
}

TEST_CASE("ParseRunCommandExitCode: 认 [退出码 N] 前缀") {
    CHECK(ParseRunCommandExitCode("[退出码 0]\nok") == 0);
    CHECK(ParseRunCommandExitCode("[退出码 3]\n") == 3);
    CHECK(ParseRunCommandExitCode("[退出码 -1]\n") == -1);
    CHECK_FALSE(ParseRunCommandExitCode("随便什么").has_value());
    CHECK_FALSE(ParseRunCommandExitCode("[退出码 x]").has_value());
    CHECK_FALSE(ParseRunCommandExitCode("").has_value());
}

// ---- 各工具的结果摘要 ------------------------------------------------------

TEST_CASE("RunCommandDoneSummary: 退出码 + 耗时") {
    CHECK(RunCommandDoneSummary("[退出码 0]\nxxx", 1.23) == "Done · 退出码 0 · 1.2s");
    // 解析不出退出码就省掉那一节
    CHECK(RunCommandDoneSummary("没有退出码前缀", 0.5) == "Done · 0.5s");
}

TEST_CASE("ReadFileDoneSummary: 只数源码行,不把截断提示算进去") {
    CHECK(ReadFileDoneSummary("     1\ta\n     2\tb\n") == "读取 2 行");
    CHECK(ReadFileDoneSummary("    60\ta\n    61\tb\n[内容过长已截断,只读到第 61 行;继续读请用 offset=62]\n") ==
          "读取 2 行");
    CHECK(ReadFileDoneSummary("(空文件)") == "读取 0 行");
    CHECK(ReadFileDoneSummary("(offset 超过了文件总行数 10)") == "读取 0 行");
}

TEST_CASE("WriteDiffSummary: 新增 N 行,删除 M 行;新文件只有新增") {
    CHECK(WriteDiffSummary(39, 36) == "新增 39 行,删除 36 行");
    CHECK(WriteDiffSummary(5, std::nullopt) == "新增 5 行");
    CHECK(WriteDiffSummary(0, 3) == "新增 0 行,删除 3 行");
}

TEST_CASE("SearchDoneSummary: 命中数,没搜到算 0,截断提示行不计") {
    CHECK(SearchDoneSummary("a.cpp:1:hit\nb.cpp:2:hit\n") == "命中 2 处");
    CHECK(SearchDoneSummary("没搜到匹配的内容") == "命中 0 处");
    CHECK(SearchDoneSummary("没找到匹配的文件") == "命中 0 处");
    CHECK(SearchDoneSummary("a.cpp:1:hit\n……(结果超过 100 条,已截断,建议缩小 pattern 或 path 范围)\n") ==
          "命中 1 处");
}

TEST_CASE("AgentDoneSummary: 子代理步数和工具次数") {
    CHECK(AgentDoneSummary(3, 5) == "子代理 3 步 · 5 次工具");
}

TEST_CASE("ErrorSummaryLines: 首行固定 Error:,最多前 5 行,超长带截断标注") {
    // 普通错误:首行 Error: + 原首行
    const auto short_err = ErrorSummaryLines("mcp__test__add", "服务器未响应(超时 30s)\n连接在 tools/call 后关闭");
    REQUIRE(short_err.size() == 2);
    CHECK(short_err[0] == "Error: 服务器未响应(超时 30s)");
    CHECK(short_err[1] == "连接在 tools/call 后关闭");

    // 长错误:只留前 5 行,追加截断标注
    std::string long_err;
    for (int i = 1; i <= 9; ++i) {
        long_err += "line" + std::to_string(i) + "\n";
    }
    const auto lines = ErrorSummaryLines("write_file", long_err);
    REQUIRE(lines.size() == 6);
    CHECK(lines[0] == "Error: line1");
    CHECK(lines[4] == "line5");
    CHECK(lines[5].find("共 9 行") != std::string::npos);
    CHECK(lines[5].find("Ctrl+E") != std::string::npos);

    // run_command 失败:首行改写成 "Error: 退出码 N"
    const auto run_err = ErrorSummaryLines("run_command", "[退出码 3]\n命令输出第一行");
    REQUIRE(run_err.size() == 2);
    CHECK(run_err[0] == "Error: 退出码 3");
    CHECK(run_err[1] == "命令输出第一行");

    // 空输出兜底
    const auto empty_err = ErrorSummaryLines("read_file", "");
    REQUIRE(empty_err.size() == 1);
    CHECK(empty_err[0] == "Error: (无输出)");
}

// ---- UTF-8 截断 ------------------------------------------------------------

TEST_CASE("TruncateUtf8Bytes: 不劈开多字节字符") {
    std::string cjk = "汉字汉字";  // 12 字节
    CHECK(TruncateUtf8Bytes(cjk, 12) == cjk);
    CHECK(TruncateUtf8Bytes(cjk, 11) == "汉字汉");  // 第 11 字节落在"字"中间,退到 9
    CHECK(TruncateUtf8Bytes(cjk, 7) == "汉字");
    CHECK(TruncateUtf8Bytes("abc", 2) == "ab");
}

TEST_CASE("TruncateUtf8Codepoints: 按码点截,超长加 ...") {
    CHECK(TruncateUtf8Codepoints("abcdef", 6) == "abcdef");
    CHECK(TruncateUtf8Codepoints("abcdef", 3) == "abc...");
    CHECK(TruncateUtf8Codepoints("汉字汉字", 2) == "汉字...");
    CHECK(TruncateUtf8Codepoints("", 5) == "");
}

// ---- UI-D(0.16.0):展开版 + 焦点标记 --------------------------------------

TEST_CASE("FormatTranscriptItem expanded: 完整参数 JSON + full_output 全文逐行铺") {
    const auto theme = BuiltinTheme("plain");
    TranscriptItem item = MakeItem(TranscriptStatus::Ok);
    item.input_json = R"({"command":"git status"})";
    item.full_output = "[退出码 0]\nline1\nline2\nline3";
    const std::string out = FormatTranscriptItem(item, theme, 120, /*expanded=*/true);
    // 紧凑部分原样在前(状态灯 + 标题 + 摘要)。
    CHECK(out.find("[OK] run_command(git log --oneline -3)") == 0);
    CHECK(out.find("Done · 退出码 0 · 1.2s") != std::string::npos);
    // 展开部分:左侧 │ 引导线 + 参数一行 + 输出标题行 + 正文逐行。
    CHECK(out.find("\n  \xE2\x94\x82 参数: {\"command\":\"git status\"}\n") != std::string::npos);
    CHECK(out.find("完整输出(4 行)") != std::string::npos);
    CHECK(out.find("\n  \xE2\x94\x82 [退出码 0]\n") != std::string::npos);
    CHECK(out.find("\n  \xE2\x94\x82 line1\n") != std::string::npos);
    CHECK(out.find("\n  \xE2\x94\x82 line3\n") != std::string::npos);
    // 紧凑版(expanded=false)一个展开痕迹都不该有。
    const std::string compact = FormatTranscriptItem(item, theme, 120);
    CHECK(compact.find("参数:") == std::string::npos);
    CHECK(compact.find("完整输出") == std::string::npos);
    CHECK(compact.find("line1") == std::string::npos);
}

TEST_CASE("FormatTranscriptItem expanded: full_output 为空补一行占位") {
    const auto theme = BuiltinTheme("plain");
    TranscriptItem item = MakeItem(TranscriptStatus::Running);
    item.summary_lines = {"Running..."};
    const std::string out = FormatTranscriptItem(item, theme, 120, /*expanded=*/true);
    CHECK(out.find("(无完整输出)") != std::string::npos);
    // 没有入参 JSON 就不出参数行。
    CHECK(out.find("参数:") == std::string::npos);
}

TEST_CASE("FormatTranscriptItem expanded: diff 全文跟在工具结果后一起铺出") {
    const auto theme = BuiltinTheme("plain");
    TranscriptItem item = MakeItem(TranscriptStatus::Ok);
    item.tool_name = "edit_file";
    item.title = "edit_file(a.txt)";
    item.summary_lines = {"新增 1 行,删除 1 行"};
    // full_output 的存法跟 main.cpp FinalizeItem 一致:结果 + 空行 + 完整 diff。
    item.full_output = "成功替换 1 处\n\ndiff:\n   1    ctx\n   2  - old\n   2  + new";
    const std::string out = FormatTranscriptItem(item, theme, 0, /*expanded=*/true);
    CHECK(out.find("- old") != std::string::npos);
    CHECK(out.find("+ new") != std::string::npos);
    CHECK(out.find("成功替换 1 处") != std::string::npos);
}

TEST_CASE("FormatTranscriptItem expanded: width>0 时展开行按显示宽软折行不截断,width<=0 不折") {
    const auto theme = BuiltinTheme("plain");
    TranscriptItem item = MakeItem(TranscriptStatus::Ok);
    item.full_output = std::string(200, 'z');
    const int width = 40;
    const std::string wrapped = FormatTranscriptItem(item, theme, width, /*expanded=*/true);
    // 每一行显示宽度都不超过终端宽(物理折行会毁掉原地改写的行数记账),
    // 且展开正文不加 "..." 截断、200 个 z 全部保留。
    std::size_t z_count = 0;
    std::size_t pos = 0;
    while (pos < wrapped.size()) {
        std::size_t nl = wrapped.find('\n', pos);
        if (nl == std::string::npos) {
            nl = wrapped.size();
        }
        const std::string row = wrapped.substr(pos, nl - pos);
        CHECK(lubancode::cli::DisplayWidthUtf8(row) <= static_cast<std::size_t>(width));
        if (row.find("z") != std::string::npos) {
            CHECK(row.find("...") == std::string::npos);
            for (const char c : row) {
                if (c == 'z') {
                    ++z_count;
                }
            }
        }
        pos = nl + 1;
    }
    CHECK(z_count == 200);
    // width=0(Ctrl+E 聚焦查看):全文单行如实,不折。
    const std::string full = FormatTranscriptItem(item, theme, 0, /*expanded=*/true);
    CHECK(full.find(std::string(200, 'z')) != std::string::npos);
}

TEST_CASE("FormatTranscriptItem expanded: 多行 JSON 参数结构化展开,不吐转义 \\n 汤") {
    const auto theme = BuiltinTheme("plain");
    TranscriptItem item = MakeItem(TranscriptStatus::Ok);
    item.tool_name = "run_command";
    item.input_json = R"({"command":"echo first\necho second","timeout":30})";
    item.full_output = "first\nsecond";
    const std::string out = FormatTranscriptItem(item, theme, 80, /*expanded=*/true);
    CHECK(out.find("\\n") == std::string::npos);
    CHECK(out.find("\n  \xE2\x94\x82 参数:\n") != std::string::npos);
    CHECK(out.find("\n  \xE2\x94\x82   command:\n") != std::string::npos);
    CHECK(out.find("\n  \xE2\x94\x82     echo first\n") != std::string::npos);
    CHECK(out.find("\n  \xE2\x94\x82     echo second\n") != std::string::npos);
    CHECK(out.find("\n  \xE2\x94\x82   timeout: 30\n") != std::string::npos);
    CHECK(out.find("完整输出(2 行)") != std::string::npos);
}

TEST_CASE("FormatTranscriptItem focused: 首行加 ► 前缀,plain/彩色都认") {
    const auto plain = BuiltinTheme("plain");
    TranscriptItem item = MakeItem(TranscriptStatus::Ok);
    const std::string out = FormatTranscriptItem(item, plain, 120, /*expanded=*/false, /*focused=*/true);
    CHECK(out.rfind("\xE2\x96\xBA [OK] ", 0) == 0);  // "► [OK] " 打头
    // 摘要行不带标记。
    CHECK(out.find("\n\xE2\x96\xBA") == std::string::npos);

    const auto dark = BuiltinTheme("dark");
    const std::string colored = FormatTranscriptItem(item, dark, 120, false, true);
    CHECK(colored.rfind("\xE2\x96\xBA ", 0) == 0);  // 彩色主题同样 ► 打头,标记不上色

    // 不聚焦时一个 ► 都没有。
    const std::string unfocused = FormatTranscriptItem(item, plain, 120);
    CHECK(unfocused.find("\xE2\x96\xBA") == std::string::npos);
}

TEST_CASE("FormatTranscriptItem focused+expanded: 子代理条目缩进不乱") {
    const auto theme = BuiltinTheme("plain");
    TranscriptItem item = MakeItem(TranscriptStatus::Ok, TranscriptKind::SubTool);
    item.input_json = "{\"path\":\"a.txt\"}";
    item.full_output = "内容";
    const std::string out = FormatTranscriptItem(item, theme, 120, /*expanded=*/true, /*focused=*/true);
    CHECK(out.rfind("\xE2\x96\xBA     [OK] ", 0) == 0);  // ► + 子代理四空格缩进
    CHECK(out.find("\n      \xE2\x94\x82 参数: ") != std::string::npos);  // 4 + 2 + │ 缩进
    CHECK(out.find("\n      \xE2\x94\x82 内容\n") != std::string::npos);
}

TEST_CASE("FormatTranscriptItems: Ctrl+O 详细档铺子工具全文,紧凑档收掉子工具") {
    const auto theme = BuiltinTheme("plain");
    TranscriptItem parent = MakeItem(TranscriptStatus::Running);
    parent.tool_name = "agent";
    parent.title = "agent(查文件)";
    parent.input_json = R"({"prompt":"查文件"})";

    TranscriptItem child = MakeItem(TranscriptStatus::Ok, TranscriptKind::SubTool);
    child.tool_name = "read_file";
    child.title = "read_file(a.txt)";
    child.input_json = R"({"path":"a.txt"})";
    child.full_output = "第一行\n第二行";

    const std::vector<TranscriptItem> items{parent, child};
    const std::string compact = FormatTranscriptItems(items, theme, 120, /*expanded=*/false);
    CHECK(compact.find("agent(查文件)") != std::string::npos);
    CHECK(compact.find("read_file(a.txt)") == std::string::npos);
    CHECK(compact.find("第一行") == std::string::npos);

    const std::string expanded = FormatTranscriptItems(items, theme, 120, /*expanded=*/true);
    CHECK(expanded.find("参数: {\"prompt\":\"查文件\"}") != std::string::npos);
    CHECK(expanded.find("read_file(a.txt)") != std::string::npos);
    CHECK(expanded.find("参数: {\"path\":\"a.txt\"}") != std::string::npos);
    CHECK(expanded.find("第一行") != std::string::npos);
}

// ---- 思考折叠块:Ctrl+O 就地展开(收定全文 + 进行中快照) --------------------

TEST_CASE("CountUtf8Codepoints: ASCII/汉字/emoji 各按码点计") {
    using lubancode::cli::CountUtf8Codepoints;
    CHECK(CountUtf8Codepoints("") == 0);
    CHECK(CountUtf8Codepoints("abc") == 3);
    CHECK(CountUtf8Codepoints("汉字") == 2);
    CHECK(CountUtf8Codepoints("a汉\xF0\x9F\x9A\x80") == 3);  // 🚀 算一个码点
}

TEST_CASE("FormatTranscriptItem 思考条目:紧凑档一行,收起档给展开提示,正文不露") {
    const auto theme = BuiltinTheme("plain");
    TranscriptItem item = MakeItem(TranscriptStatus::Ok, TranscriptKind::Thinking);
    item.tool_name = "thinking";
    item.title = "思考 3.2s";
    item.summary_lines.clear();
    item.full_output = "先想第一步\n再想第二步";
    const std::string out = FormatTranscriptItem(item, theme, 120);
    CHECK(out.find("思考 3.2s") != std::string::npos);
    CHECK(out.find("(Ctrl+O 展开)") != std::string::npos);  // 收起档提示展开(渲染层按档生成)
    CHECK(out.find("Ctrl+O 收起") == std::string::npos);
    CHECK(out.find("先想第一步") == std::string::npos);
    CHECK(out.find("· ") == std::string::npos);  // 字数标注只在展开档出现
}

TEST_CASE("FormatTranscriptItem 思考条目展开(收定):标题带收起提示与「· N 字」,正文全文铺,不限行") {
    const auto theme = BuiltinTheme("plain");
    TranscriptItem item = MakeItem(TranscriptStatus::Ok, TranscriptKind::Thinking);
    item.tool_name = "thinking";
    item.title = "思考 3.2s";
    item.summary_lines.clear();
    item.full_output = "line1\nline2";
    const std::string out = FormatTranscriptItem(item, theme, 120, /*expanded=*/true);
    CHECK(out.find("思考 3.2s") != std::string::npos);
    CHECK(out.find("(Ctrl+O 收起)") != std::string::npos);  // 展开档提示收起(截图单:不再写"展开")
    CHECK(out.find("Ctrl+O 展开") == std::string::npos);
    CHECK(out.find("· 11 字") != std::string::npos);  // 换行也算一个码点
    CHECK(out.find("完整输出") == std::string::npos);  // 思考卡不套用工具的 "── 完整输出 ──" 分隔线
    CHECK(out.find("\n  \xE2\x94\x82 line1\n") != std::string::npos);
    CHECK(out.find("\n  \xE2\x94\x82 line2\n") != std::string::npos);
    CHECK(out.find("看全文") == std::string::npos);  // 收定后不截断,无需收口行
}

TEST_CASE("FormatTranscriptItem 思考条目展开:渲染 Markdown(去反引号与星号)且长行软折不截断") {
    const auto plain = BuiltinTheme("plain");
    TranscriptItem item = MakeItem(TranscriptStatus::Ok, TranscriptKind::Thinking);
    item.tool_name = "thinking";
    item.title = "思考 0.3s";
    item.summary_lines.clear();
    item.full_output =
        "Inspect `t_main_agent_log` and verify the responses format using an \"input\" field with role=developer "
        "across all endpoints without losing the trailing token.\n\n*\xF0\x9F\x92\xAD 287 tokens*";
    const std::string out = FormatTranscriptItem(item, plain, 60, /*expanded=*/true);
    CHECK(out.find("完整输出") == std::string::npos);
    CHECK(out.find("`t_main_agent_log`") == std::string::npos);
    CHECK(out.find("t_main_agent_log") != std::string::npos);
    CHECK(out.find("*\xF0\x9F\x92\xAD 287 tokens*") == std::string::npos);
    CHECK(out.find("\xF0\x9F\x92\xAD 287 tokens") != std::string::npos);
    CHECK(out.find("trailing token.") != std::string::npos);
    CHECK(out.find("...") == std::string::npos);

    const auto dark = BuiltinTheme("dark");
    const std::string colored = FormatTranscriptItem(item, dark, 60, /*expanded=*/true);
    CHECK(colored.find("完整输出") == std::string::npos);
    CHECK(colored.find("\x1b[7mt_main_agent_log\x1b[27m") != std::string::npos);
    CHECK(colored.find("\x1b[3m\xF0\x9F\x92\xAD 287 tokens\x1b[23m") != std::string::npos);
}

TEST_CASE("FormatTranscriptItem 思考条目展开:逐行统一暗灰斜体,内部 Markdown reset 后立即补回外层样式") {
    const auto dark = BuiltinTheme("dark");
    TranscriptItem item = MakeItem(TranscriptStatus::Running, TranscriptKind::Thinking);
    item.tool_name = "thinking";
    item.title = "思考中… 1.2s";
    item.thinking_phase = lubancode::cli::ThinkingPhase::ExplicitExpandedRunning;
    item.summary_lines.clear();
    item.full_output =
        "*Yes, this* matches the template.\n"
        "Check **bold** followed by plain tail.\n"
        "> Quoted thinking line.";

    const std::string colored = FormatTranscriptItem(item, dark, 100, /*expanded=*/false);
    // 每行正文开头统一包裹 thinking_text(dim + italic)
    CHECK(colored.find(dark.thinking_text + "\x1b[3mYes, this\x1b[23m" + dark.thinking_text +
                       " matches the template." + dark.reset) != std::string::npos);
    // 行内粗体结束的 \x1b[22m 会清掉 dim,后续正文必须立即补回 thinking_text
    CHECK(colored.find(dark.thinking_text + "Check \x1b[1mbold\x1b[22m" + dark.thinking_text +
                       " followed by plain tail." + dark.reset) != std::string::npos);
    // 引用行竖线后的 \x1b[0m 会全复位,后续正文必须立即补回 thinking_text
    CHECK(colored.find(dark.reset + dark.thinking_text + " Quoted thinking line." + dark.reset) !=
          std::string::npos);

    // plain 主题下零 ANSI 字节
    const auto plain = BuiltinTheme("plain");
    const std::string plain_out = FormatTranscriptItem(item, plain, 100, /*expanded=*/false);
    CHECK(plain_out.find('\x1b') == std::string::npos);
    CHECK(plain_out.find("Yes, this matches the template.") != std::string::npos);
}

TEST_CASE("FormatTranscriptItem 思考条目:用户显式展开过的收定条目,全局紧凑下也保持展开") {
    const auto theme = BuiltinTheme("plain");
    TranscriptItem item = MakeItem(TranscriptStatus::Ok, TranscriptKind::Thinking);
    item.tool_name = "thinking";
    item.title = "思考 7.7s";
    item.summary_lines.clear();
    item.full_output = "留给下一轮的推理";
    item.thinking_phase = lubancode::cli::ThinkingPhase::ExplicitExpandedDone;
    const std::string out = FormatTranscriptItem(item, theme, 120, /*expanded=*/false);
    CHECK(out.find("(Ctrl+O 收起)") != std::string::npos);  // 有效档=展开:提示收起
    CHECK(out.find("Ctrl+O 展开") == std::string::npos);
    CHECK(out.find("留给下一轮的推理") != std::string::npos);  // 不因收定/重打收折
}

TEST_CASE("FormatTranscriptItem 思考条目展开(进行中,短):已到正文全铺,无收口行") {
    const auto theme = BuiltinTheme("plain");
    TranscriptItem item = MakeItem(TranscriptStatus::Running, TranscriptKind::Thinking);
    item.tool_name = "thinking";
    item.title = "思考中…";
    item.summary_lines.clear();
    item.full_output = "abc";
    const std::string out = FormatTranscriptItem(item, theme, 120, /*expanded=*/true);
    CHECK(out.find("思考中…") != std::string::npos);
    CHECK(out.find("(Ctrl+O 收起)") != std::string::npos);  // 有正文的运行中条目同样按档提示
    CHECK(out.find("· 3 字") != std::string::npos);
    CHECK(out.find("\n  \xE2\x94\x82 abc\n") != std::string::npos);
    CHECK(out.find("看全文") == std::string::npos);
}

TEST_CASE("FormatTranscriptItem 思考条目展开(进行中,空):正文没到,占位行也不铺") {
    const auto theme = BuiltinTheme("plain");
    TranscriptItem item = MakeItem(TranscriptStatus::Running, TranscriptKind::Thinking);
    item.tool_name = "thinking";
    item.title = "思考中…";
    item.summary_lines.clear();
    const std::string out = FormatTranscriptItem(item, theme, 120, /*expanded=*/true);
    CHECK(out.find("(无完整输出)") == std::string::npos);
    CHECK(out.find("· ") == std::string::npos);
    CHECK(out.find("Ctrl+O") == std::string::npos);  // 没正文可展开,不挂提示
}

TEST_CASE("FormatTranscriptItem 思考条目展开(进行中,超长):全文随流续画,不再设行帽") {
    const auto theme = BuiltinTheme("plain");
    TranscriptItem item = MakeItem(TranscriptStatus::Running, TranscriptKind::Thinking);
    item.tool_name = "thinking";
    item.title = "思考中…";
    item.summary_lines.clear();
    item.thinking_phase = lubancode::cli::ThinkingPhase::ExplicitExpandedRunning;
    std::string body;
    for (int i = 1; i <= 40; ++i) {
        body += "L" + std::string(i < 10 ? "0" : "") + std::to_string(i) + "\n";
    }
    item.full_output = body;
    const std::string out = FormatTranscriptItem(item, theme, 120, /*expanded=*/false);
    CHECK(out.find("完整输出") == std::string::npos);
    CHECK(out.find("\n  \xE2\x94\x82 L01\n") != std::string::npos);
    CHECK(out.find("\n  \xE2\x94\x82 L31\n") != std::string::npos);  // 用户展开:不设帽,全文随流续画
    CHECK(out.find("\n  \xE2\x94\x82 L40\n") != std::string::npos);
    CHECK(out.find("看全文") == std::string::npos);  // 快门收口行随行帽一并退役
    // 同一条目收定后展开:照旧全文。
    item.status = TranscriptStatus::Ok;
    item.title = "思考 9.9s";
    const std::string done = FormatTranscriptItem(item, theme, 120, /*expanded=*/true);
    CHECK(done.find("\n  \xE2\x94\x82 L31\n") != std::string::npos);
    CHECK(done.find("\n  \xE2\x94\x82 L40\n") != std::string::npos);
    CHECK(done.find("看全文") == std::string::npos);
}

// ---- ToolDisplay 思考快照通道:进行中 Ctrl+O 能看到已到正文 ------------------

TEST_CASE("ToolDisplay 思考进行中:已到正文走 transcript_snapshot_ 通道,Ctrl+O 文本可见") {
    std::vector<TranscriptItem> transcript;
    const auto theme = BuiltinTheme("plain");
    lubancode::cli::ToolDisplay display(transcript, theme, /*console=*/false,
                                         /*todo=*/nullptr, /*cancel=*/nullptr);
    display.OnThinkingDelta("思路第一段\n");
    display.OnThinkingDelta("思路第二段\n");
    REQUIRE(display.HasActiveThinking());
    std::string live;
    {
        std::lock_guard<std::mutex> lock(lubancode::cli::StdoutWriteMutex());
        live = display.FormatSnapshotForToggleLocked(/*expanded=*/true);
    }
    CHECK(live.find("思路第一段") != std::string::npos);
    CHECK(live.find("思路第二段") != std::string::npos);

    // 收定:标题换「思考 Xs」,快照带全文;紧凑档一行,正文不露。
    display.OnThinkingDone();
    std::string done_expanded;
    std::string done_compact;
    {
        std::lock_guard<std::mutex> lock(lubancode::cli::StdoutWriteMutex());
        done_expanded = display.FormatSnapshotForToggleLocked(/*expanded=*/true);
        done_compact = display.FormatSnapshotForToggleLocked(/*expanded=*/false);
    }
    CHECK(done_expanded.find("思考 ") != std::string::npos);
    CHECK(done_expanded.find("思路第二段") != std::string::npos);
    CHECK(done_compact.find("思路第二段") == std::string::npos);
}

TEST_CASE("ToolDisplay 思考快照:并发收 delta 与读快照,锁规约下不崩不串") {
    std::vector<TranscriptItem> transcript;
    const auto theme = BuiltinTheme("plain");
    lubancode::cli::ToolDisplay display(transcript, theme, /*console=*/false,
                                         /*todo=*/nullptr, /*cancel=*/nullptr);
    display.OnThinkingDelta("起头\n");  // 条目在主线程建好,后台只追加
    std::atomic<bool> stop{false};
    std::thread writer([&] {
        while (!stop.load()) {
            display.OnThinkingDelta("流水行\n");
        }
    });
    for (int i = 0; i < 200; ++i) {
        std::lock_guard<std::mutex> lock(lubancode::cli::StdoutWriteMutex());
        const std::string out = display.FormatSnapshotForToggleLocked(/*expanded=*/true);
        CHECK(!out.empty());
    }
    stop.store(true);
    writer.join();
    CHECK(display.thinking_buffer.empty() == false);  // 攒着的正文还在
    display.OnThinkingDone();
    CHECK(display.HasActiveThinking() == false);
}

// ---------------------------------------------------------------------------
// 主/Subagent 面板工具调用同构渲染单:
//   - FormatTranscriptItems 的条目间距改由间距表唯一决定(两枚顶层 Tool
//     留一口气;父 Tool 与 SubTool、同父批次紧排;SubTool 批后下一枚顶层
//     Tool 重新留间隔)——Main 的 Ctrl+O 整组重打与 Subagent 查看页同一张表;
//   - MakeAgentTaskToolItem 的 kind 归调用方按"当前查看根"定,不再无条件
//     SubTool;摘要行与 Main 重放同口径(结果首行 + "+N 行");
//   - RenderSessionBlocks:会话块列表 -> 行组的共用入口(块间空白走
//     GapBetween,Items 块吃同一颗紧凑/详细开关)。
// ---------------------------------------------------------------------------

TEST_CASE("FormatTranscriptItems 间距:顶层 Tool 之间恰一口,Tool->SubTool 紧排,SubTool 批后重留间隔") {
    const auto theme = BuiltinTheme("plain");
    TranscriptItem first = MakeItem(TranscriptStatus::Ok);
    TranscriptItem parent = MakeItem(TranscriptStatus::Ok);
    parent.tool_name = "agent";
    parent.title = "agent(查文件)";
    TranscriptItem child = MakeItem(TranscriptStatus::Ok, TranscriptKind::SubTool);
    child.tool_name = "read_file";
    child.title = "read_file(a.txt)";
    TranscriptItem second = MakeItem(TranscriptStatus::Ok);
    second.title = "run_command(git status)";

    // 紧凑档:SubTool 被收掉,但两枚顶层 Tool 之间仍恰一枚空行——被收掉的
    // 子项不参与间距计算。
    const std::string compact = FormatTranscriptItems({first, parent, child, second}, theme, 120, false);
    // first 带 ⎿ 摘要行:间隔垫在摘要行与下一枚顶层卡之间。
    CHECK(compact.find("1.2s\n\n[OK] run_command(git status)") != std::string::npos);
    CHECK(compact.find("read_file(a.txt)") == std::string::npos);

    // 详细档:parent -> child 紧排(0),child -> second 重新留一口(1)。
    const std::string expanded = FormatTranscriptItems({parent, child, second}, theme, 120, true);
    const std::size_t parent_at = expanded.find("agent(查文件)");
    const std::size_t child_at = expanded.find("read_file(a.txt)");
    const std::size_t second_at = expanded.find("run_command(git status)");
    REQUIRE(parent_at != std::string::npos);
    REQUIRE(child_at != std::string::npos);
    REQUIRE(second_at != std::string::npos);
    CHECK(expanded.substr(parent_at, child_at - parent_at).find("\n\n") == std::string::npos);  // 紧排
    CHECK(expanded.substr(child_at, second_at - child_at).find("\n\n") != std::string::npos);  // 留一口
}

TEST_CASE("MakeAgentTaskToolItem:kind 归调用方按查看根定,摘要行与 Main 重放同口径") {
    const auto theme = BuiltinTheme("plain");
    // 查看根自己的工具:Tool,不缩四格。
    const TranscriptItem own = lubancode::cli::MakeAgentTaskToolItem(
        1, "run_command", R"({"command":"git log"})", /*done=*/true, /*is_error=*/false,
        "[退出码 0]\n第一行\n第二行", TranscriptKind::Tool);
    CHECK(own.kind == TranscriptKind::Tool);
    const std::string own_text = FormatTranscriptItem(own, theme, 120);
    CHECK(own_text.find("[RUNNING]") == std::string::npos);  // 终态卡
    CHECK(own_text.find("    [OK]") == std::string::npos);  // 不带 SubTool 的四格缩进
    CHECK(own_text.find("[OK] run_command(git log)") != std::string::npos);
    // ⎿ 摘要:结果首行 + "另有 N 行"(与 FormatRestoredHistory 同款)。
    CHECK(own_text.find("\xE2\x8E\xBF" " [退出码 0] · 另有 2 行") != std::string::npos);

    // Main 面板视角:子代理内层工具才是 SubTool(四格缩进)。
    const TranscriptItem inner = lubancode::cli::MakeAgentTaskToolItem(
        2, "read_file", R"({"path":"a.txt"})", true, false, "1  hi\n2  bye", TranscriptKind::SubTool);
    CHECK(inner.kind == TranscriptKind::SubTool);
    const std::string inner_text = FormatTranscriptItem(inner, theme, 120);
    CHECK(inner_text.find("    [OK] read_file(a.txt)") != std::string::npos);

    // Running 卡:没有摘要行,done=false。
    const TranscriptItem running = lubancode::cli::MakeAgentTaskToolItem(
        3, "search", R"({"query":"x"})", false, false, std::string(), TranscriptKind::Tool);
    CHECK(running.status == TranscriptStatus::Running);
    CHECK(running.summary_lines.empty());
}

TEST_CASE("RenderSessionBlocks:块间空白走 GapBetween,Items 块吃同一颗展开开关") {
    const auto theme = BuiltinTheme("plain");
    std::vector<TranscriptItem> items;
    {
        TranscriptItem tool = MakeItem(TranscriptStatus::Ok);
        tool.input_json = R"({"command":"git log"})";
        items.push_back(tool);
    }
    lubancode::cli::SessionBlock items_block;
    items_block.kind = lubancode::cli::SessionBlock::Kind::Items;
    items_block.role = BlockRole::Tool;
    items_block.items = items;

    lubancode::cli::SessionBlock text_block;
    text_block.kind = lubancode::cli::SessionBlock::Kind::Markdown;
    text_block.role = BlockRole::AssistantText;
    text_block.header = "● 助手";
    text_block.body = "结论一行";

    lubancode::cli::SessionBlock notice_block;
    notice_block.kind = lubancode::cli::SessionBlock::Kind::Notice;
    notice_block.role = BlockRole::SystemNotice;
    notice_block.line = "── 历史已压缩 ──";

    const std::vector<lubancode::cli::SessionBlock> blocks{items_block, text_block, notice_block};

    // 紧凑档:参数 JSON 不露;块与块之间恰一枚空行(Tool->AssistantText=1,
    // AssistantText->SystemNotice=1)。工具卡自带 ⎿ 摘要行,随后的空行才是
    // 块间距。
    const auto compact = RenderSessionBlocks(blocks, theme, 100, false);
    REQUIRE(compact.size() >= 6);
    CHECK(compact[0].find("run_command(git log --oneline -3)") != std::string::npos);
    CHECK(compact[2].empty());  // Tool -> AssistantText 留一口
    CHECK(compact[3] == "● 助手");
    CHECK(compact[4] == "结论一行");
    CHECK(compact[5].empty());  // AssistantText -> SystemNotice 留一口
    CHECK(compact[6].find("压缩") != std::string::npos);
    bool saw_params = false;
    for (const auto& line : compact) {
        if (line.find("参数:") != std::string::npos) {
            saw_params = true;
        }
    }
    CHECK_FALSE(saw_params);

    // 详细档:同一份块,参数 JSON 铺出——工具与思考受同一颗开关统管。
    const auto expanded = RenderSessionBlocks(blocks, theme, 100, true);
    bool saw_params_expanded = false;
    for (const auto& line : expanded) {
        if (line.find("参数: {\"command\":\"git log\"}") != std::string::npos) {
            saw_params_expanded = true;
        }
    }
    CHECK(saw_params_expanded);

    // 空块跳过:全空输入产零行;单项空 Notice 不产空行。
    CHECK(RenderSessionBlocks({}, theme, 80, false).empty());
    lubancode::cli::SessionBlock empty_notice;
    empty_notice.kind = lubancode::cli::SessionBlock::Kind::Notice;
    empty_notice.role = BlockRole::SystemNotice;
    CHECK(RenderSessionBlocks({empty_notice}, theme, 80, false).empty());
}

// ---------------------------------------------------------------------------
// RenderTurnView 间距(主面板路径,底栏键贴场景单 P1-1):主面板的条目间距
// 与 FormatTranscriptItems/Subagent 查看页同一张 GapBetween 表——思考与
// 下一条之间、同 step 的工具与工具之间都要留一口,两层一个气口。
// ---------------------------------------------------------------------------

namespace {

lubancode::runtime::TurnItemView MakeViewItem(const std::string& id, lubancode::runtime::TurnItemViewKind kind,
                                              lubancode::runtime::TurnItemViewState status,
                                              const std::string& tool_name, const nlohmann::json& input,
                                              const std::string& result_text) {
    lubancode::runtime::TurnItemView item;
    item.item_id = id;
    item.step_id = "s0";
    item.kind = kind;
    item.status = status;
    item.tool_name = tool_name;
    item.input = input;
    item.result_text = result_text;
    item.started_at_ms = 1000;
    item.ended_at_ms = kind == lubancode::runtime::TurnItemViewKind::Thinking ? 2800 : 3200;
    return item;
}

}  // namespace

TEST_CASE("RenderTurnView 间距:思考 -> 工具 与 工具 -> 工具 都留一口(与 FormatTranscriptItems 同表)") {
    const auto theme = BuiltinTheme("plain");
    lubancode::runtime::TurnView view;
    view.turn_id = "t1";
    view.items.push_back(MakeViewItem("i1", lubancode::runtime::TurnItemViewKind::Thinking,
                                      lubancode::runtime::TurnItemViewState::Succeeded, "thinking",
                                      nlohmann::json::object(), "琢磨了一下"));
    view.items.push_back(MakeViewItem("i2", lubancode::runtime::TurnItemViewKind::Tool,
                                      lubancode::runtime::TurnItemViewState::Succeeded, "run_command",
                                      nlohmann::json{{"command", "git log"}}, "[退出码 0]\nok"));
    view.items.push_back(MakeViewItem("i3", lubancode::runtime::TurnItemViewKind::Tool,
                                      lubancode::runtime::TurnItemViewState::Succeeded, "read_file",
                                      nlohmann::json{{"path", "a.txt"}}, "1  hi"));
    view.steps.push_back(lubancode::runtime::ModelStepView{"s0", 0, {"i1", "i2", "i3"}, true});

    lubancode::cli::TurnRenderOptions options;
    options.width = 100;
    options.plain = true;
    options.include_user = false;
    options.include_footer = false;
    const std::vector<std::string> lines = lubancode::cli::RenderTurnView(view, theme, options);

    // 思考行(「思考 1s」)的下一行须是空行——思考不再紧贴工具卡。
    std::size_t thinking_at = std::string::npos;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].find("思考 ") != std::string::npos) {
            thinking_at = i;
            break;
        }
    }
    REQUIRE(thinking_at != std::string::npos);
    REQUIRE(thinking_at + 2 < lines.size());
    CHECK(lines[thinking_at + 1].empty());  // Thinking -> Tool 恰一口

    // 同 step 的两枚工具之间也恰一口(Tool -> Tool = 1,与 Subagent 查看页
    // 同表);且只垫一口,不双打。
    std::size_t tool1_at = std::string::npos;
    std::size_t tool2_at = std::string::npos;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].find("run_command(git log)") != std::string::npos) {
            tool1_at = i;
        }
        if (lines[i].find("read_file(a.txt)") != std::string::npos) {
            tool2_at = i;
        }
    }
    REQUIRE(tool1_at != std::string::npos);
    REQUIRE(tool2_at != std::string::npos);
    REQUIRE(tool2_at > tool1_at + 1);
    CHECK(lines[tool1_at + 1].find("退出码") != std::string::npos);  // tool1 自带 ⎿ 摘要行
    CHECK(lines[tool2_at - 1].empty());  // 摘要行之后、下一枚卡之前恰一口
}

TEST_CASE("RenderTurnView 单条展开档:expanded_index 只展开对应条目(Ctrl+L/resize 保最近一条)") {
    const auto theme = BuiltinTheme("plain");
    lubancode::runtime::TurnView view;
    view.turn_id = "t1";
    view.items.push_back(MakeViewItem("i1", lubancode::runtime::TurnItemViewKind::Thinking,
                                      lubancode::runtime::TurnItemViewState::Succeeded, "thinking",
                                      nlohmann::json::object(), "琢磨了一下"));
    view.items.push_back(MakeViewItem("i2", lubancode::runtime::TurnItemViewKind::Tool,
                                      lubancode::runtime::TurnItemViewState::Succeeded, "run_command",
                                      nlohmann::json{{"command", "git log"}}, "[退出码 0]\nok"));
    view.steps.push_back(lubancode::runtime::ModelStepView{"s0", 0, {"i1", "i2"}, true});

    lubancode::cli::TurnRenderOptions options;
    options.width = 100;
    options.plain = true;
    options.include_user = false;
    options.include_footer = false;

    // 全紧凑基线:参数与思考正文都不铺。
    {
        const std::vector<std::string> compact = lubancode::cli::RenderTurnView(view, theme, options);
        bool saw_params = false;
        bool saw_thinking = false;
        for (const auto& line : compact) {
            if (line.find("参数:") != std::string::npos) saw_params = true;
            if (line.find("琢磨了一下") != std::string::npos) saw_thinking = true;
        }
        CHECK_FALSE(saw_params);
        CHECK_FALSE(saw_thinking);
    }

    // 单条展开档:expanded_index = 0(思考),只有它铺全文并提示收起;
    // 工具条目照紧凑(参数不出现)。
    options.expanded_index = 0;
    {
        const std::vector<std::string> lines = lubancode::cli::RenderTurnView(view, theme, options);
        bool saw_thinking = false;
        bool saw_collapse_hint = false;
        bool saw_params = false;
        for (const auto& line : lines) {
            if (line.find("琢磨了一下") != std::string::npos) saw_thinking = true;
            if (line.find("(Ctrl+O 收起)") != std::string::npos) saw_collapse_hint = true;
            if (line.find("参数:") != std::string::npos) saw_params = true;
        }
        CHECK(saw_thinking);
        CHECK(saw_collapse_hint);
        CHECK_FALSE(saw_params);
    }

    // expanded_index = 1(run_command):参数铺出,思考回紧凑(提示展开,正文不露)。
    options.expanded_index = 1;
    {
        const std::vector<std::string> lines = lubancode::cli::RenderTurnView(view, theme, options);
        bool saw_params = false;
        bool saw_thinking = false;
        bool saw_expand_hint = false;
        for (const auto& line : lines) {
            if (line.find("参数: {\"command\":\"git log\"}") != std::string::npos) saw_params = true;
            if (line.find("琢磨了一下") != std::string::npos) saw_thinking = true;
            if (line.find("(Ctrl+O 展开)") != std::string::npos) saw_expand_hint = true;
        }
        CHECK(saw_params);
        CHECK(saw_thinking == false);
        CHECK(saw_expand_hint);
    }
}
