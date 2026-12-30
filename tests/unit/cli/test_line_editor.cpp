// LineEditorCore 是逐键输入编辑器的核心层,吃抽象 KeyEvent、吐 RenderState,
// 不碰任何 Win32 API / 真实控制台——这里全部喂 KeyEvent 序列断言
// RenderState,一步都不碰控制台,能在任何环境下跑。

#include <doctest/doctest.h>

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include "cli/console_input.hpp"  // BuildSlashCompletionCandidates(候选唯一转换口)
#include "cli/i18n.hpp"  // SetLanguage:五档文案逐字断言按语言钉死
#include "cli/line_editor.hpp"
#include "cli/slash_commands.hpp"  // AllSlashCommands

using namespace lubancode::cli;

namespace {

std::vector<CompletionCandidate> SampleCandidates() {
    return {
        {"/help", "列出所有命令"},
        {"/model", "拉模型列表"},
        {"/config", "打印当前配置"},
        {"/clear", "清空对话历史"},
        {"/exit", "退出"},
    };
}

void TypeString(LineEditorCore& editor, const std::string& ascii_text) {
    for (char c : ascii_text) {
        editor.HandleKey(KeyEvent::Char(static_cast<char32_t>(static_cast<unsigned char>(c))));
    }
}

}  // namespace

TEST_CASE("LineEditorCore: 千字以内多行 paste 直接显示并按原文提交") {
    LineEditorCore editor;
    editor.BeginLine(true);

    const auto pasted = editor.HandleKey(KeyEvent::Paste("first\nsecond"));
    REQUIRE(pasted.lines.size() == 2);
    CHECK(Utf32ToUtf8(pasted.lines[0]) == "first");
    CHECK(Utf32ToUtf8(pasted.lines[1]) == "second");
    CHECK(Utf32ToUtf8(pasted.line) == "first\nsecond");

    const auto submitted = editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    CHECK(submitted.submitted);
    CHECK(Utf32ToUtf8(submitted.line) == "first\nsecond");
    REQUIRE(submitted.lines.size() == 2);
    CHECK(Utf32ToUtf8(submitted.lines[0]) == "first");
    CHECK(Utf32ToUtf8(submitted.lines[1]) == "second");

    editor.BeginLine(true);
    const auto history = editor.HandleKey(KeyEvent::Simple(KeyKind::Up));
    REQUIRE(history.lines.size() == 2);
    CHECK(Utf32ToUtf8(history.lines[0]) == "first");
    CHECK(Utf32ToUtf8(history.lines[1]) == "second");
}

TEST_CASE("LineEditorCore: 单行 bracketed paste 仍按普通文本编辑") {
    LineEditorCore editor;
    editor.BeginLine(true);
    const auto state = editor.HandleKey(KeyEvent::Paste("plain text"));
    REQUIRE(state.lines.size() == 1);
    CHECK(Utf32ToUtf8(state.lines[0]) == "plain text");
    CHECK(Utf32ToUtf8(state.line) == "plain text");
}

TEST_CASE("LineEditorCore: 超过千字才折叠且提交回显展开全文") {
    LineEditorCore editor;
    editor.BeginLine(true);

    const std::string large(kLargePasteCharThreshold + 1, 'x');
    auto state = editor.HandleKey(KeyEvent::Paste(large));
    REQUIRE(state.lines.size() == 1);
    const std::string placeholder = Utf32ToUtf8(state.lines[0]);
    CHECK(placeholder.find("1001") != std::string::npos);
    CHECK(placeholder.find("xxx") == std::string::npos);

    const auto submitted = editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    CHECK(submitted.submitted);
    CHECK(Utf32ToUtf8(submitted.line) == large);
    REQUIRE(submitted.lines.size() == 1);
    CHECK(Utf32ToUtf8(submitted.lines[0]) == large);
}

TEST_CASE("LineEditorCore: 一千字边界直接显示,一千零一字折叠") {
    LineEditorCore editor;
    editor.BeginLine(true);

    const std::string boundary(kLargePasteCharThreshold, 'a');
    auto state = editor.HandleKey(KeyEvent::Paste(boundary));
    CHECK(Utf32ToUtf8(state.lines[0]) == boundary);

    editor.BeginLine(true);
    const std::string over(kLargePasteCharThreshold + 1, 'b');
    state = editor.HandleKey(KeyEvent::Paste(over));
    CHECK(Utf32ToUtf8(state.lines[0]).find("1001") != std::string::npos);
}

TEST_CASE("LineEditorCore: 紧邻的大 paste 片段合成一枚占位且提交原文不乱") {
    LineEditorCore editor;
    editor.BeginLine(true);

    const std::string first(kLargePasteCharThreshold + 1, 'x');
    auto state = editor.HandleKey(KeyEvent::Paste(first));
    state = editor.HandleKey(KeyEvent::Paste("tail"));
    REQUIRE(state.lines.size() == 1);
    const std::string merged_placeholder = Utf32ToUtf8(state.lines[0]);
    CHECK(merged_placeholder.find("1005") != std::string::npos);
    CHECK(std::count(merged_placeholder.begin(), merged_placeholder.end(), '[') == 1);
    CHECK(Utf32ToUtf8(state.line) == first + "tail");

    const auto submitted = editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    CHECK(submitted.submitted);
    CHECK(Utf32ToUtf8(submitted.line) == first + "tail");
    REQUIRE(submitted.lines.size() == 1);
    CHECK(Utf32ToUtf8(submitted.lines[0]) == first + "tail");
}

TEST_CASE("LineEditorCore: 紧邻的短 paste 片段仍按多行明文显示") {
    LineEditorCore editor;
    editor.BeginLine(true);

    auto state = editor.HandleKey(KeyEvent::Paste("alpha"));
    CHECK(Utf32ToUtf8(state.lines[0]) == "alpha");

    state = editor.HandleKey(KeyEvent::Paste("\nbeta"));
    REQUIRE(state.lines.size() == 2);
    CHECK(Utf32ToUtf8(state.lines[0]) == "alpha");
    CHECK(Utf32ToUtf8(state.lines[1]) == "beta");
    CHECK(Utf32ToUtf8(state.line) == "alpha\nbeta");

    const auto submitted = editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    CHECK(Utf32ToUtf8(submitted.line) == "alpha\nbeta");
}

TEST_CASE("LineEditorCore: ConPTY 已露出的 paste 首行可原位换成完整明文") {
    LineEditorCore editor;
    editor.BeginLine(true);
    TypeString(editor, "for i in range(len(nums)):");

    const std::string full =
        "for i in range(len(nums)):\n"
        "    for j in range(i+1,len(nums)):\n"
        "        return [i,j]";
    const auto state = editor.HandleKey(KeyEvent::Paste(full, 26));
    REQUIRE(state.lines.size() == 3);
    CHECK(Utf32ToUtf8(state.lines[0]) == "for i in range(len(nums)):");
    CHECK(Utf32ToUtf8(state.line) == full);

    const auto submitted = editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    CHECK(submitted.submitted);
    CHECK(Utf32ToUtf8(submitted.line) == full);
}

TEST_CASE("LineEditorCore: 编辑键截断 paste 合并且退格整枚删除占位") {
    LineEditorCore editor;
    editor.BeginLine(true);

    const std::string large(kLargePasteCharThreshold + 1, 'x');
    const std::string other(kLargePasteCharThreshold + 2, 'y');
    editor.HandleKey(KeyEvent::Paste(large));
    auto state = editor.HandleKey(KeyEvent::Simple(KeyKind::Backspace));
    CHECK(Utf32ToUtf8(state.lines[0]).empty());
    CHECK(Utf32ToUtf8(state.line).empty());

    editor.HandleKey(KeyEvent::Paste(large));
    editor.HandleKey(KeyEvent::Char(U' '));
    state = editor.HandleKey(KeyEvent::Paste(other));
    const std::string display = Utf32ToUtf8(state.lines[0]);
    CHECK(std::count(display.begin(), display.end(), '[') == 2);
    CHECK(Utf32ToUtf8(state.line) == large + " " + other);
}

TEST_CASE("LineEditorCore: 敲字符会插到光标位置,光标跟着往后走") {
    LineEditorCore editor;
    editor.BeginLine();
    TypeString(editor, "abc");
    RenderState state = editor.CurrentRenderState();
    CHECK(state.line == U"abc");
    CHECK(state.cursor == 3);

    // 光标移到中间插入,验证不是简单地往末尾追加。
    editor.HandleKey(KeyEvent::Simple(KeyKind::Left));
    state = editor.HandleKey(KeyEvent::Char(U'X'));
    CHECK(state.line == U"abXc");
    CHECK(state.cursor == 3);
}

TEST_CASE("LineEditorCore: 退格删光标前一个字符") {
    LineEditorCore editor;
    editor.BeginLine();
    TypeString(editor, "abc");
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Backspace));
    CHECK(state.line == U"ab");
    CHECK(state.cursor == 2);

    // 光标在行首退格,什么都不发生。
    editor.HandleKey(KeyEvent::Simple(KeyKind::Home));
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Backspace));
    CHECK(state.line == U"ab");
    CHECK(state.cursor == 0);
}

TEST_CASE("LineEditorCore: 左右方向键、Home/End 移动光标,不越界") {
    LineEditorCore editor;
    editor.BeginLine();
    TypeString(editor, "ab");

    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Left));
    CHECK(state.cursor == 1);
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Left));
    CHECK(state.cursor == 0);
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Left));  // 已经在行首,不再往前
    CHECK(state.cursor == 0);

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::End));
    CHECK(state.cursor == 2);
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Right));  // 已经在行尾,不再往后
    CHECK(state.cursor == 2);

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Home));
    CHECK(state.cursor == 0);
}

TEST_CASE("LineEditorCore: Enter 提交当前行,提交后行缓冲清空") {
    LineEditorCore editor;
    editor.BeginLine();
    TypeString(editor, "hello");
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    CHECK(state.submitted);
    CHECK(state.line == U"hello");
    CHECK(editor.history_size() == 1);

    const RenderState after = editor.CurrentRenderState();
    CHECK(after.line.empty());
}

TEST_CASE("LineEditorCore: 空行 Enter 不计入历史") {
    LineEditorCore editor;
    editor.BeginLine();
    editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    CHECK(editor.history_size() == 0);
}

TEST_CASE("LineEditorCore: 输入历史只留最近 100 条") {
    LineEditorCore editor;
    for (int i = 0; i < 101; ++i) {
        editor.BeginLine();
        TypeString(editor, "entry-" + std::to_string(i));
        editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    }
    CHECK(editor.history_size() == 100);

    editor.BeginLine();
    for (int i = 100; i >= 1; --i) {
        const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Up));
        CHECK(Utf32ToUtf8(state.line) == "entry-" + std::to_string(i));
    }

    // 再往上已到头；最老的 entry-0 已经淘汰，不能翻回来。
    const RenderState oldest = editor.HandleKey(KeyEvent::Simple(KeyKind::Up));
    CHECK(oldest.line == U"entry-1");
}

TEST_CASE("LineEditorCore: 历史上下键翻,翻到最老一条不越界,翻回底部还原草稿") {
    LineEditorCore editor;
    editor.BeginLine();
    TypeString(editor, "first");
    editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    editor.BeginLine();
    TypeString(editor, "second");
    editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));

    editor.BeginLine();
    TypeString(editor, "draft");  // 还没提交、正在敲的这一行

    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Up));
    CHECK(state.line == U"second");  // 最近一条

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Up));
    CHECK(state.line == U"first");  // 再往前翻到最老一条

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Up));
    CHECK(state.line == U"first");  // 已经是最老一条,再翻不动

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Down));
    CHECK(state.line == U"second");

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Down));
    CHECK(state.line == U"draft");  // 翻回底部,还原成刚才没提交的草稿
}

TEST_CASE("LineEditorCore: 翻到一半开始编辑,落回底部,再按 Up 重新从最新一条开始翻") {
    LineEditorCore editor;
    editor.BeginLine();
    TypeString(editor, "first");
    editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    editor.BeginLine();
    TypeString(editor, "second");
    editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));

    editor.BeginLine();
    editor.HandleKey(KeyEvent::Simple(KeyKind::Up));  // 翻到 "second"
    RenderState state = editor.HandleKey(KeyEvent::Char(U'!'));
    CHECK(state.line == U"second!");  // 就地编辑历史记录

    // 再按 Up,应该重新从最新一条("second")开始翻,不是接着刚才那条继续走。
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Up));
    CHECK(state.line == U"second");

    // 翻到底部应该恢复成刚才编辑出来的 "second!",不是空草稿。
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Down));
    CHECK(state.line == U"second!");
}

TEST_CASE("LineEditorCore: Tab 补全,没有匹配的候选,行内容不变") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine();
    TypeString(editor, "/zzz");
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/zzz");
    CHECK(state.hint_lines.empty());  // 没有候选匹配,提示区跟着清空
}

TEST_CASE("LineEditorCore: Tab 补全,唯一匹配直接补全整名 + 空格") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine();
    TypeString(editor, "/he");
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/help ");
    CHECK(state.cursor == state.line.size());
}

namespace {

// 找出 hint_lines 里以 "> " 开头的那一行(轮转当前选中的标记行),
// 断言"恰好一行被标中",顺带把这一行内容吐出来核对候选名对不对。
std::string FindMarkedHintLine(const std::vector<std::string>& hint_lines) {
    std::string marked;
    int marked_count = 0;
    for (const auto& line : hint_lines) {
        if (line.rfind("> ", 0) == 0) {
            marked = line;
            ++marked_count;
        }
    }
    CHECK(marked_count == 1);
    return marked;
}

}  // namespace

TEST_CASE("LineEditorCore: Tab 补全,多个匹配先补公共前缀,再按 Tab 轮转候选") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine();
    TypeString(editor, "/c");  // 匹配 /config、/clear,公共前缀就是 "/c" 本身

    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    // 公共前缀跟当前输入一样长,没法再往前补,直接进入轮转,给出第一个候选。
    const bool first_is_config_or_clear = (state.line == U"/config ") || (state.line == U"/clear ");
    CHECK(first_is_config_or_clear);
    const std::u32string first_candidate = state.line;
    // 轮转会话开始了,两个候选都还在提示区里,当前选中那个行首标 "> "。
    REQUIRE(state.hint_lines.size() == 2);
    std::string marked = FindMarkedHintLine(state.hint_lines);
    CHECK(marked.find(Utf32ToUtf8(first_candidate.substr(0, first_candidate.size() - 1))) != std::string::npos);

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line != first_candidate);  // 轮转到另一个候选
    const bool second_is_config_or_clear = (state.line == U"/config ") || (state.line == U"/clear ");
    CHECK(second_is_config_or_clear);
    REQUIRE(state.hint_lines.size() == 2);
    marked = FindMarkedHintLine(state.hint_lines);
    // 标记跟着轮转换到了当前选中的候选那一行,不是停在原地。
    CHECK(marked.find(Utf32ToUtf8(state.line.substr(0, state.line.size() - 1))) != std::string::npos);

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == first_candidate);  // 只有两个候选,转一圈回到第一个
}

TEST_CASE("LineEditorCore: Tab 补全,公共前缀比已输入的还长时,第一下先补到公共前缀,不直接进入轮转") {
    // 用一组公共前缀比已输入前缀更长的候选("/foobar" "/foobaz" 共同前缀是
    // "/fooba",比已输入的 "/fo" 长),验证"先补公共前缀、再按 Tab 才轮转"
    // 这两步是分开的,不是一次 Tab 就跳进轮转。
    std::vector<CompletionCandidate> candidates = {
        {"/foobar", "候选一"},
        {"/foobaz", "候选二"},
    };
    LineEditorCore editor(std::move(candidates));
    editor.BeginLine();
    TypeString(editor, "/fo");

    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/fooba");  // 只补到公共前缀,没有直接选中某个候选
    // 两个候选都列出来了,但还没真正选中任何一个,不该有 "> " 标记。
    REQUIRE(state.hint_lines.size() == 2);
    CHECK(state.hint_lines[0].rfind("> ", 0) != 0);
    CHECK(state.hint_lines[1].rfind("> ", 0) != 0);
    CHECK(state.hint_lines[0].rfind("  ", 0) == 0);
    CHECK(state.hint_lines[1].rfind("  ", 0) == 0);

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    const bool is_first_candidate = (state.line == U"/foobar ") || (state.line == U"/foobaz ");
    CHECK(is_first_candidate);  // 再按一下 Tab,才真正开始轮转
    // 这下真正选中了,该有恰好一行标 "> " 了。
    REQUIRE(state.hint_lines.size() == 2);
    const int marked_count = static_cast<int>(state.hint_lines[0].rfind("> ", 0) == 0) +
                              static_cast<int>(state.hint_lines[1].rfind("> ", 0) == 0);
    CHECK(marked_count == 1);
}

TEST_CASE("LineEditorCore: 敲字符会打断正在进行的 Tab 轮转会话") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine();
    TypeString(editor, "/c");
    editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));  // 进入轮转
    editor.HandleKey(KeyEvent::Char(U'!'));             // 打断
    // 这次 Tab 应该是全新的一次补全(以当前整行作为词),而不是接着上次轮转。
    // 当前行内容形如 "/config !" 或 "/clear !",不是 slash 命令词开头匹配,
    // 所以 Tab 不会有任何候选、行内容不变。
    const std::u32string before = editor.CurrentRenderState().line;
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == before);
}

TEST_CASE("LineEditorCore: 不以 / 开头,Tab 什么都不做,也没有提示行") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine();
    TypeString(editor, "hello");
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"hello");
    CHECK(state.hint_lines.empty());
}

TEST_CASE("LineEditorCore: 行以 / 开头时,提示区一行一个候选,列出匹配的命令") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine();
    TypeString(editor, "/c");
    const RenderState state = editor.CurrentRenderState();
    REQUIRE(state.hint_lines.size() == 2);  // 匹配 /config、/clear
    const std::string joined = state.hint_lines[0] + "\n" + state.hint_lines[1];
    CHECK(joined.find("/config") != std::string::npos);
    CHECK(joined.find("/clear") != std::string::npos);
    // 一行一个候选:任何单独一行不该同时出现两个候选名。
    CHECK_FALSE((state.hint_lines[0].find("/config") != std::string::npos &&
                 state.hint_lines[0].find("/clear") != std::string::npos));
    CHECK_FALSE((state.hint_lines[1].find("/config") != std::string::npos &&
                 state.hint_lines[1].find("/clear") != std::string::npos));
    // 还没开始 Tab 轮转,不该有选中标记。
    CHECK(state.hint_lines[0].rfind("  ", 0) == 0);
    CHECK(state.hint_lines[1].rfind("  ", 0) == 0);
}

TEST_CASE("LineEditorCore: 退格删到不再以 / 开头,提示区清空") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine();
    TypeString(editor, "/c");
    CHECK_FALSE(editor.CurrentRenderState().hint_lines.empty());

    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Backspace));  // "/"
    CHECK(state.line == U"/");
    // "/" 本身不匹配任何完整候选前缀过滤? 匹配规则是前缀匹配,"/" 匹配全部候选。
    CHECK_FALSE(state.hint_lines.empty());

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Backspace));  // 删掉 "/"
    CHECK(state.line.empty());
    CHECK(state.hint_lines.empty());  // 不再以 / 开头,提示区清空
}

TEST_CASE("LineEditorCore: 敲一个不匹配任何候选的 / 命令词,提示区清空") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine();
    TypeString(editor, "/z");
    const RenderState state = editor.CurrentRenderState();
    CHECK(state.hint_lines.empty());  // /z 不匹配任何候选
}

TEST_CASE("LineEditorCore: 只有 1 个候选匹配,提示区只有 1 行,没有汇总行") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine();
    TypeString(editor, "/mo");  // 只有 /model 匹配
    const RenderState state = editor.CurrentRenderState();
    REQUIRE(state.hint_lines.size() == 1);
    CHECK(state.hint_lines[0].find("/model") != std::string::npos);
}

TEST_CASE("LineEditorCore: 候选恰好 6 个,提示区正好 6 行,不加汇总行") {
    std::vector<CompletionCandidate> candidates;
    for (int i = 0; i < 6; ++i) {
        candidates.push_back(CompletionCandidate{"/a" + std::to_string(i), "候选说明 " + std::to_string(i)});
    }
    LineEditorCore editor(std::move(candidates));
    editor.BeginLine();
    TypeString(editor, "/a");  // 恰好 6 个候选全匹配

    const RenderState state = editor.CurrentRenderState();
    REQUIRE(state.hint_lines.size() == 6);  // 没有超过上限,不加汇总行
    for (int i = 0; i < 6; ++i) {
        CHECK(state.hint_lines[static_cast<std::size_t>(i)].find("/a" + std::to_string(i)) != std::string::npos);
    }
}

TEST_CASE("LineEditorCore: 候选超过 6 个,提示区最多 6 行 + 一行汇总") {
    std::vector<CompletionCandidate> candidates;
    for (int i = 0; i < 8; ++i) {
        candidates.push_back(CompletionCandidate{"/a" + std::to_string(i), "候选说明 " + std::to_string(i)});
    }
    LineEditorCore editor(std::move(candidates));
    editor.BeginLine();
    TypeString(editor, "/a");  // 8 个候选全匹配

    const RenderState state = editor.CurrentRenderState();
    REQUIRE(state.hint_lines.size() == 7);  // 6 行候选 + 1 行汇总
    for (int i = 0; i < 6; ++i) {
        CHECK(state.hint_lines[static_cast<std::size_t>(i)].find("/a" + std::to_string(i)) != std::string::npos);
    }
    const std::string& summary = state.hint_lines[6];
    CHECK(summary.find("8") != std::string::npos);  // 汇总行报出总数
    CHECK(summary.find("/a6") == std::string::npos);  // 第 7、8 个候选没有单独一行
    CHECK(summary.find("/a7") == std::string::npos);
}

// ---------------------------------------------------------------------------
// 忙碌排队输入框(TurnInputListener 的本地编辑器)的 Tab 补全:候选同样来自
// BuildSlashCompletionCandidates(),提示直接读 RenderState(接线层不再另算
// StreamSlashHintLines 那份平行账)。这里用与监听线程同款构造钉死编辑器侧
// 语义;监听线程"空正文 Tab 明拦 no-op"的接线在 console_input_turn_listener.cpp。
// ---------------------------------------------------------------------------

TEST_CASE("BuildSlashCompletionCandidates: 与 AllSlashCommands 逐条对齐,/think /effort 都在") {
    const auto candidates = BuildSlashCompletionCandidates();
    const auto& commands = AllSlashCommands();
    REQUIRE(candidates.size() == commands.size());
    for (std::size_t i = 0; i < commands.size(); ++i) {
        CHECK(candidates[i].name == commands[i].name);          // 顺序一致
        CHECK(candidates[i].description == commands[i].description);  // 说明同源
    }
    bool has_think = false;
    bool has_effort = false;
    for (const auto& cand : candidates) {
        has_think = has_think || cand.name == "/think";
        has_effort = has_effort || cand.name == "/effort";
    }
    CHECK(has_think);
    CHECK(has_effort);
}

TEST_CASE("BuildSlashCompletionCandidates: 会话可追加并清空 workflow alias") {
    SetAdditionalSlashCompletionCandidates({{"/sansheng-liubu", "Workflow · 三省六部"}});
    auto candidates = BuildSlashCompletionCandidates();
    const auto found = std::find_if(candidates.begin(), candidates.end(), [](const auto& candidate) {
        return candidate.name == "/sansheng-liubu";
    });
    REQUIRE(found != candidates.end());
    CHECK(found->description.find("三省六部") != std::string::npos);

    SetAdditionalSlashCompletionCandidates({});
    candidates = BuildSlashCompletionCandidates();
    CHECK(std::none_of(candidates.begin(), candidates.end(), [](const auto& candidate) {
        return candidate.name == "/sansheng-liubu";
    }));
}

TEST_CASE("忙碌路同款 editor: /eff 出提示,Tab 一补成 /effort ,该命令用法行留住") {
    LineEditorCore editor(BuildSlashCompletionCandidates());
    editor.BeginLine(/*composer=*/true);
    TypeString(editor, "/eff");
    const RenderState before = editor.CurrentRenderState();
    REQUIRE(before.hint_lines.size() == 1);  // 看得见:唯一命中 /effort
    CHECK(before.hint_lines[0].find("/effort") != std::string::npos);

    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/effort ");  // 按得着:一下补成整名 + 空格
    CHECK(state.cursor == state.line.size());
    // 补全进参数区,用法行不收:命令词整词命中,单行提示还挂在下面。
    REQUIRE(state.hint_lines.size() == 1);
    CHECK(state.hint_lines[0].find("/effort") != std::string::npos);
    CHECK(state.hint_lines[0].rfind("  ", 0) == 0);  // 非轮转/菜单态,无 "> " 标记

    // 继续敲参数,提示行一直在——不用退格删空格才能看一眼用法。
    const RenderState typing = editor.HandleKey(KeyEvent::Char(U'x'));
    CHECK(typing.line == U"/effort x");
    REQUIRE(typing.hint_lines.size() == 1);
    CHECK(typing.hint_lines[0].find("/effort") != std::string::npos);
}

TEST_CASE("忙碌路同款 editor: 大小写不敏感,候选名写回规范小写") {
    LineEditorCore editor(BuildSlashCompletionCandidates());
    editor.BeginLine(/*composer=*/true);
    TypeString(editor, "/EFF");
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/effort ");
    CHECK(state.cursor == state.line.size());
}

TEST_CASE("忙碌路同款 editor: 三枚同前缀,公共前缀 → 连续轮转 → 选中标记跟随") {
    std::vector<CompletionCandidate> candidates = {
        {"/alpha", "甲"},
        {"/alpine", "乙"},
        {"/alphabet", "丙"},
    };
    LineEditorCore editor(std::move(candidates));
    editor.BeginLine(/*composer=*/true);
    TypeString(editor, "/al");

    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/alp");  // 第一下只补最长公共前缀,不进轮转
    REQUIRE(state.hint_lines.size() == 3);
    for (const auto& line : state.hint_lines) {
        CHECK(line.rfind("  ", 0) == 0);  // 没选中任何候选,不出 "> "
    }

    auto marked_name = [](const RenderState& s) {
        for (const auto& line : s.hint_lines) {
            if (line.rfind("> ", 0) == 0) {
                return line;
            }
        }
        return std::string();
    };
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/alpha ");  // 第二下开始轮转,第一枚候选
    REQUIRE(state.hint_lines.size() == 3);
    CHECK(marked_name(state).find("/alpha") != std::string::npos);  // 标记跟着走

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/alpine ");
    CHECK(marked_name(state).find("/alpine") != std::string::npos);

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/alphabet ");
    CHECK(marked_name(state).find("/alphabet") != std::string::npos);

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/alpha ");  // 转一圈回来

    state = editor.HandleKey(KeyEvent::Char(U'x'));  // 打字打断轮转会话
    CHECK(state.line == U"/alpha x");
    REQUIRE(state.hint_lines.size() == 1);  // 命令词 /alpha 整词命中,用法行还在
    CHECK(state.hint_lines[0].find("/alpha") != std::string::npos);
    CHECK(state.hint_lines[0].find("/alpine") == std::string::npos);  // 不再列同前缀兄弟
    const std::u32string frozen = state.line;
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == frozen);  // 光标在参数区,旧轮转会话已失效,不乱补
}

TEST_CASE("忙碌路同款 editor: 先空输入 Tab,再键入 /eff,第一下 Tab 仍补全") {
    LineEditorCore editor(BuildSlashCompletionCandidates());
    editor.BeginLine(/*composer=*/true);
    // 空正文 Tab 若真喂进编辑器,会进焦点态(监听线程在真路径上明拦 no-op,
    // 见 console_input_turn_listener.cpp);这里故意喂一下,钉死"即便留下焦点态,打字也会
    // 把它退干净,后续补全不受暗状态祸害"。
    const RenderState focus = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(focus.focus_active);
    CHECK(focus.focus_move == 1);

    TypeString(editor, "/eff");
    const RenderState typing = editor.CurrentRenderState();
    CHECK_FALSE(typing.focus_active);  // 打字退出焦点态
    REQUIRE(typing.hint_lines.size() == 1);

    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/effort ");  // 仍只需一下
    CHECK(state.cursor == state.line.size());
}

TEST_CASE("忙碌路同款 editor: 参数区、普通正文、多行、未知前缀,Tab 均不误改") {
    LineEditorCore editor(BuildSlashCompletionCandidates());
    editor.set_menu_selection_enabled(false);  // 监听线程同款构造:关方向键直选
    editor.BeginLine(/*composer=*/true);

    TypeString(editor, "/eff xhigh");
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/eff xhigh");  // 光标在参数区,不补命令词
    CHECK(state.hint_lines.empty());

    editor.BeginLine(/*composer=*/true);
    TypeString(editor, "hello world");
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"hello world");  // 普通正文
    CHECK(state.hint_lines.empty());

    editor.BeginLine(/*composer=*/true);
    TypeString(editor, "/eff");
    editor.HandleKey(KeyEvent::Simple(KeyKind::NewLine));
    TypeString(editor, "x");
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(Utf32ToUtf8(state.line) == "/eff\nx");  // 多行里 / 是正文
    CHECK(state.hint_lines.empty());

    editor.BeginLine(/*composer=*/true);
    TypeString(editor, "/zzz");
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/zzz");  // 未知前缀
    CHECK(state.hint_lines.empty());
}

TEST_CASE("忙碌路同款 editor: 关掉方向键直选后,Down 不进候选菜单,Up/Down 不抢") {
    LineEditorCore editor(BuildSlashCompletionCandidates());
    editor.set_menu_selection_enabled(false);
    editor.BeginLine(/*composer=*/true);
    TypeString(editor, "/eff");

    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Down));
    CHECK(state.selected_index == -1);  // 没进菜单,没有选中标记
    CHECK(state.line == U"/eff");       // 行内容不动
    REQUIRE(state.hint_lines.size() == 1);
    CHECK(state.hint_lines[0].rfind("  ", 0) == 0);  // 仍是普通提示行,不带 "> "
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Up));
    CHECK(state.selected_index == -1);
    CHECK(state.line == U"/eff");
}

TEST_CASE("空闲路默认仍开方向键直选:set_menu_selection_enabled 只关忙碌那只") {
    LineEditorCore editor(SampleCandidates());
    editor.set_menu_selection_enabled(false);
    editor.set_menu_selection_enabled(true);  // 关了再开,回到默认
    editor.BeginLine(/*composer=*/true);
    TypeString(editor, "/mo");
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Down));
    CHECK(state.selected_index == 0);  // 照常进菜单、选中第一条
    REQUIRE(state.hint_lines.size() == 1);
    CHECK(state.hint_lines[0].rfind("> ", 0) == 0);
}

TEST_CASE("LineEditorCore: ShiftTab 循环切换审批模式,五档循环") {
    LineEditorCore editor;
    CHECK(editor.confirm_mode() == ConfirmMode::Confirm);

    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::ShiftTab));
    CHECK(state.mode_changed);
    CHECK(state.mode == ConfirmMode::AcceptEdits);
    CHECK(editor.confirm_mode() == ConfirmMode::AcceptEdits);

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::ShiftTab));
    CHECK(state.mode == ConfirmMode::Yolo);
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::ShiftTab));
    CHECK(state.mode == ConfirmMode::Auto);
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::ShiftTab));
    CHECK(state.mode == ConfirmMode::DontAsk);
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::ShiftTab));
    CHECK(state.mode == ConfirmMode::Confirm);
}

TEST_CASE("LineEditorCore: ShiftTab 不影响正在编辑的行内容") {
    LineEditorCore editor;
    editor.BeginLine();
    TypeString(editor, "abc");
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::ShiftTab));
    CHECK(state.line == U"abc");
    CHECK(state.cursor == 3);
}

TEST_CASE("NextConfirmMode: 五档顺序循环,不依赖 LineEditorCore") {
    CHECK(NextConfirmMode(ConfirmMode::Confirm) == ConfirmMode::AcceptEdits);
    CHECK(NextConfirmMode(ConfirmMode::AcceptEdits) == ConfirmMode::Yolo);
    CHECK(NextConfirmMode(ConfirmMode::Yolo) == ConfirmMode::Auto);
    CHECK(NextConfirmMode(ConfirmMode::Auto) == ConfirmMode::DontAsk);
    CHECK(NextConfirmMode(ConfirmMode::DontAsk) == ConfirmMode::Confirm);
}

TEST_CASE("ConfirmMode: 五档机读值往返且兼容 confirm") {
    const std::vector<ConfirmMode> modes{ConfirmMode::Confirm, ConfirmMode::AcceptEdits,
                                         ConfirmMode::Yolo, ConfirmMode::Auto, ConfirmMode::DontAsk};
    for (const auto mode : modes) {
        REQUIRE(ParseConfirmMode(ConfirmModeMachineName(mode)).has_value());
        CHECK(*ParseConfirmMode(ConfirmModeMachineName(mode)) == mode);
    }
    CHECK(*ParseConfirmMode("confirm") == ConfirmMode::Confirm);
    CHECK_FALSE(ParseConfirmMode("unknown").has_value());
}

// ---------------------------------------------------------------------------
// 五档展示合同(单子 §一/§2.1/§九 9.1):中英文五行与说明行逐字断言——
// 默认档标签只在"下一档提示/帮助/诊断"出现,UI 不叫"确认模式";键名恒
// "Shift+Tab"(大写 S/T);中文提示尾不加"模式",不得出现"自动模式模式"
// 这类撞词。钉在这里,改文案的人先过这一关。
// ---------------------------------------------------------------------------

TEST_CASE("PresentApprovalMode: 中文五行与说明行逐字,键名大小写与'模式'撞词钉死") {
    SetLanguage("zh-CN");
    struct Row {
        ConfirmMode mode;
        const char* label;
        const char* next_label;
        const char* notice;
    };
    const std::vector<Row> rows{
        {ConfirmMode::Confirm, "默认", "接受编辑", "默认：需要授权的操作会先询问你。"},
        {ConfirmMode::AcceptEdits, "接受编辑", "YOLO",
         "接受编辑：文件创建与改写自动允许；其他操作仍会询问。"},
        {ConfirmMode::Yolo, "YOLO", "自动模式", "YOLO：允许所有工具，无需确认。"},
        {ConfirmMode::Auto, "自动模式", "不询问",
         "自动模式：文件编辑与安全命令自动允许；其余操作仍会询问。"},
        {ConfirmMode::DontAsk, "不询问", "默认",
         "不询问：已授权的操作照常执行；需要询问的操作直接拒绝。"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.label);
        const ModePresentation presentation = PresentApprovalMode(row.mode);
        CHECK(presentation.current_label == row.label);
        CHECK(presentation.next_label == row.next_label);
        CHECK(presentation.notice == row.notice);
        // 中文说明尾不加"模式":整句不得出现"模式模式"撞词。
        CHECK(presentation.notice.find("模式模式") == std::string::npos);
        // 旧叫法不得回潮:"确认模式"不是档名,"无需询问"会叫人误会成放行。
        CHECK(presentation.current_label != "确认模式");
        CHECK(presentation.current_label != "无需询问");
    }
    // 切换提示的键名恒 "Shift+Tab"(大写 S/T,单子 §一),且中文提示以
    // "切换到"收尾不带"模式"后缀。
    const std::string hint = trf("status.mode_switch_hint", "接受编辑");
    CHECK(hint.rfind("Shift+Tab ", 0) == 0);
    CHECK(hint.find("shift+tab") == std::string::npos);
    CHECK(hint == "Shift+Tab 切换到接受编辑");
}

TEST_CASE("PresentApprovalMode: 英文五行与说明行逐字") {
    SetLanguage("en");
    struct Row {
        ConfirmMode mode;
        const char* label;
        const char* next_label;
        const char* notice;
    };
    const std::vector<Row> rows{
        {ConfirmMode::Confirm, "Default", "Accept Edits",
         "Default: asks before operations that need approval."},
        {ConfirmMode::AcceptEdits, "Accept Edits", "YOLO",
         "Accept Edits: allows file creation and edits; asks for other operations."},
        {ConfirmMode::Yolo, "YOLO", "Auto Mode", "YOLO: allows all tools without approval."},
        {ConfirmMode::Auto, "Auto Mode", "Don't Ask",
         "Auto Mode: allows file edits and safe commands; asks for the rest."},
        {ConfirmMode::DontAsk, "Don't Ask", "Default",
         "Don't Ask: runs pre-approved operations and denies anything that would need a prompt."},
    };
    for (const auto& row : rows) {
        CAPTURE(row.label);
        const ModePresentation presentation = PresentApprovalMode(row.mode);
        CHECK(presentation.current_label == row.label);
        CHECK(presentation.next_label == row.next_label);
        CHECK(presentation.notice == row.notice);
    }
    SetLanguage("zh-CN");
}

// ---------------------------------------------------------------------------
// 起手档四源合议(单子 §七):--yes > env > project > builtin;confirm 别名
// 弃用提示;非法值回 default 给警告,不悄悄落宽档。
// ---------------------------------------------------------------------------

TEST_CASE("ResolveApprovalModeStart: 四源优先级、confirm 别名弃用与非法值警告") {
    using Source = ApprovalModeSource;
    std::vector<std::string> warnings;

    // --yes 恒 Yolo,压过一切(单子 §四:显式全放,优先级照旧)。
    warnings.clear();
    ApprovalModeStart start = ResolveApprovalModeStart(
        /*cli_yes=*/true, std::optional<std::string>{"auto"}, std::optional<std::string>{"dont_ask"}, &warnings);
    CHECK(start.mode == ConfirmMode::Yolo);
    CHECK(start.source == Source::Cli);
    CHECK(start.raw_value == "--yes");
    CHECK(warnings.empty());

    // env 压过 project;合法值直取。
    start = ResolveApprovalModeStart(false, std::optional<std::string>{"accept_edits"},
                                     std::optional<std::string>{"dont_ask"}, &warnings);
    CHECK(start.mode == ConfirmMode::AcceptEdits);
    CHECK(start.source == Source::Env);
    CHECK(start.raw_value == "accept_edits");

    // project 兜住(env 没配)。
    start = ResolveApprovalModeStart(false, std::nullopt, std::optional<std::string>{"auto"}, &warnings);
    CHECK(start.mode == ConfirmMode::Auto);
    CHECK(start.source == Source::Project);
    CHECK(start.raw_value == "auto");

    // 什么都没配:builtin default。
    start = ResolveApprovalModeStart(false, std::nullopt, std::nullopt, &warnings);
    CHECK(start.mode == ConfirmMode::Confirm);
    CHECK(start.source == Source::Builtin);
    CHECK(start.raw_value.empty());

    // 旧 confirm 别名:default + 弃用提示(读侧提示,不静默)。
    warnings.clear();
    start = ResolveApprovalModeStart(false, std::optional<std::string>{"confirm"}, std::nullopt, &warnings);
    CHECK(start.mode == ConfirmMode::Confirm);
    CHECK(start.source == Source::Env);
    REQUIRE(warnings.size() == 1);
    CHECK(warnings[0].find("confirm") != std::string::npos);
    CHECK(warnings[0].find("default") != std::string::npos);

    // 非法值:回 default + 警告,绝不悄悄当 YOLO(单子 §七)。
    warnings.clear();
    start = ResolveApprovalModeStart(false, std::optional<std::string>{"yolo-all-the-time"}, std::nullopt,
                                     &warnings);
    CHECK(start.mode == ConfirmMode::Confirm);
    CHECK(start.source == Source::Env);
    REQUIRE(warnings.size() == 1);
    CHECK(warnings[0].find("yolo-all-the-time") != std::string::npos);

    // project 里的非法值同样有警告;env 设了空串按显式设置裁决(压过
    // project,与 0.26.x 起手解析旧语义一致)。
    warnings.clear();
    start = ResolveApprovalModeStart(false, std::nullopt, std::optional<std::string>{"maybe"}, &warnings);
    CHECK(start.mode == ConfirmMode::Confirm);
    CHECK(start.source == Source::Project);
    REQUIRE(warnings.size() == 1);
    warnings.clear();
    start = ResolveApprovalModeStart(false, std::optional<std::string>{""},
                                     std::optional<std::string>{"yolo"}, &warnings);
    CHECK(start.mode == ConfirmMode::Confirm);
    CHECK(start.source == Source::Env);
    REQUIRE(warnings.size() == 1);
}

TEST_CASE("LineEditorCore: Ctrl+C 在非空行清空当前行,继续编辑") {
    LineEditorCore editor;
    editor.BeginLine();
    TypeString(editor, "abc");
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::CtrlC));
    CHECK(state.cleared);
    CHECK_FALSE(state.eof_requested);
    CHECK(state.line.empty());
}

TEST_CASE("LineEditorCore: Ctrl+C 在空行请求 EOF") {
    LineEditorCore editor;
    editor.BeginLine();
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::CtrlC));
    CHECK(state.eof_requested);
    CHECK_FALSE(state.cleared);
}

TEST_CASE("LineEditorCore: Ctrl+D 总是请求 EOF") {
    LineEditorCore editor;
    editor.BeginLine();
    TypeString(editor, "abc");
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::CtrlD));
    CHECK(state.eof_requested);
}

TEST_CASE("LineEditorCore: Esc 在非空行清空当前行,esc_pressed 置位,不请求 EOF") {
    LineEditorCore editor;
    editor.BeginLine();
    TypeString(editor, "abc");
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Esc));
    CHECK(state.esc_pressed);
    CHECK(state.cleared);
    CHECK(state.line.empty());
    CHECK_FALSE(state.eof_requested);
}

TEST_CASE("LineEditorCore: Esc 在空行也只是清行、置 esc_pressed,不像 Ctrl+C 那样请求 EOF") {
    LineEditorCore editor;
    editor.BeginLine();
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Esc));
    CHECK(state.esc_pressed);
    CHECK_FALSE(state.eof_requested);
}

TEST_CASE("CharDisplayWidth/DisplayWidth: ASCII 宽度 1,常用汉字宽度 2") {
    CHECK(CharDisplayWidth(U'a') == 1);
    CHECK(CharDisplayWidth(U'1') == 1);
    CHECK(CharDisplayWidth(U'中') == 2);
    CHECK(CharDisplayWidth(U'文') == 2);
    CHECK(CharDisplayWidth(U'!') == 1);

    CHECK(DisplayWidth(U"abc") == 3);
    CHECK(DisplayWidth(U"中文") == 4);
    CHECK(DisplayWidth(U"a中b") == 4);
    CHECK(DisplayWidth(U"") == 0);
}

TEST_CASE("LineEditorCore: 光标显示列宽随 CJK 字符按 2 算") {
    LineEditorCore editor;
    editor.BeginLine();
    editor.HandleKey(KeyEvent::Char(U'中'));
    editor.HandleKey(KeyEvent::Char(U'文'));
    RenderState state = editor.CurrentRenderState();
    CHECK(state.cursor == 2);              // 按码点算,两个字
    CHECK(state.cursor_display_col == 4);  // 按显示宽度算,每个汉字占两列

    editor.HandleKey(KeyEvent::Simple(KeyKind::Left));
    state = editor.CurrentRenderState();
    CHECK(state.cursor == 1);
    CHECK(state.cursor_display_col == 2);
}

TEST_CASE("Utf32ToUtf8: ASCII 和汉字都能正确编码回 UTF-8") {
    CHECK(Utf32ToUtf8(U"abc") == "abc");
    CHECK(Utf32ToUtf8(U"中文") == "\xe4\xb8\xad\xe6\x96\x87");
}

// 以下几个 TEST_CASE 是终端层"保证物理上永不折行"截断逻辑里,能脱离真实
// 控制台单测的纯函数部分:按显示宽度截断(UTF-32/UTF-8 两个版本)、编辑行
// 超宽时的可视窗口计算。

TEST_CASE("TruncateToDisplayWidth: 纯 ASCII,恰好边界,超宽截断") {
    CHECK(TruncateToDisplayWidth(U"hello", 10) == U"hello");   // 够宽,原样不动
    CHECK(TruncateToDisplayWidth(U"hello", 5) == U"hello");    // 恰好等宽,不截
    CHECK(TruncateToDisplayWidth(U"hello", 3) == U"hel");      // 超宽,截到刚好塞满
    CHECK(TruncateToDisplayWidth(U"hello", 0) == U"");         // 宽度给 0,空串
    CHECK(TruncateToDisplayWidth(U"hello", -1) == U"");        // 负数按 0 处理
}

TEST_CASE("TruncateToDisplayWidth: 中英混排,宽字符绝不切半个字宽") {
    // "a中b" 每个字符宽度依次是 1、2、1,累计宽度 1、3、4。
    CHECK(TruncateToDisplayWidth(U"a中b", 4) == U"a中b");  // 恰好放得下整串
    CHECK(TruncateToDisplayWidth(U"a中b", 3) == U"a中");   // 放不下最后的 b,砍掉整个字符
    CHECK(TruncateToDisplayWidth(U"a中b", 2) == U"a");     // 放不下"中"(要 2 列,只剩 1 列),整个不要
    CHECK(TruncateToDisplayWidth(U"a中b", 1) == U"a");
    CHECK(TruncateToDisplayWidth(U"中文", 3) == U"中");    // 剩 1 列放不下第二个汉字,不切半个字宽
}

TEST_CASE("TruncateUtf8ToDisplayWidth: UTF-8 版本,纯 ASCII、中英混排、边界、超宽都对") {
    CHECK(TruncateUtf8ToDisplayWidth("hello", 10) == "hello");
    CHECK(TruncateUtf8ToDisplayWidth("hello", 5) == "hello");
    CHECK(TruncateUtf8ToDisplayWidth("hello", 3) == "hel");
    CHECK(TruncateUtf8ToDisplayWidth("", 5) == "");
    CHECK(TruncateUtf8ToDisplayWidth("hello", 0) == "");

    // "a中b":UTF-8 编码,宽度同上面 UTF-32 版本的用例。
    const std::string mixed = Utf32ToUtf8(U"a中b");
    CHECK(TruncateUtf8ToDisplayWidth(mixed, 4) == Utf32ToUtf8(U"a中b"));
    CHECK(TruncateUtf8ToDisplayWidth(mixed, 3) == Utf32ToUtf8(U"a中"));
    CHECK(TruncateUtf8ToDisplayWidth(mixed, 2) == Utf32ToUtf8(U"a"));
}

// ---- 软换行 WrapToDisplayWidth / WrapUtf8ToDisplayWidth -------------------

TEST_CASE("WrapToDisplayWidth: 短文本不折,原样一段返回") {
    CHECK(WrapToDisplayWidth(U"hello", 10).size() == 1);
    CHECK(WrapToDisplayWidth(U"hello", 10)[0] == U"hello");
    CHECK(WrapToDisplayWidth(U"hello", 5)[0] == U"hello");  // 恰好等宽,不折
}

TEST_CASE("WrapToDisplayWidth: 纯 ASCII 按宽折行,每段不超过 max_width") {
    const std::vector<std::u32string> w = WrapToDisplayWidth(U"abcdefghij", 4);
    REQUIRE(w.size() == 3);
    CHECK(w[0] == U"abcd");
    CHECK(w[1] == U"efgh");
    CHECK(w[2] == U"ij");
    for (const std::u32string& seg : w) {
        CHECK(DisplayWidth(seg) <= 4);
    }
}

TEST_CASE("WrapToDisplayWidth: CJK 宽字不切半个,断在整字边界") {
    // "中文测试" 四个汉字各占 2 列,max_width=4 恰好两字一行。
    const std::vector<std::u32string> w = WrapToDisplayWidth(U"中文测试", 4);
    REQUIRE(w.size() == 2);
    CHECK(w[0] == U"中文");
    CHECK(w[1] == U"测试");
}

TEST_CASE("WrapToDisplayWidth: 宽字凑不下一整列时独占一行,不丢内容") {
    // max_width=3:一个汉字 2 列放得下,第二个会让累计到 4 超宽——各占一行。
    // 每段 2 列,不超过 3。
    const std::vector<std::u32string> w = WrapToDisplayWidth(U"中文测试", 3);
    REQUIRE(w.size() == 4);
    CHECK(w[0] == U"中");
    CHECK(w[1] == U"文");
    CHECK(w[2] == U"测");
    CHECK(w[3] == U"试");
}

TEST_CASE("WrapToDisplayWidth: 中英混排按显示宽累加折行") {
    // "a中b":a=1,中=2,b=1,总 4。max_width=3 → "a中"(3) | "b"(1)。
    const std::vector<std::u32string> w = WrapToDisplayWidth(U"a中b", 3);
    REQUIRE(w.size() == 2);
    CHECK(w[0] == U"a中");
    CHECK(w[1] == U"b");
}

TEST_CASE("WrapToDisplayWidth: 换行符强制断行") {
    const std::vector<std::u32string> w = WrapToDisplayWidth(U"ab\ncd", 10);
    REQUIRE(w.size() == 2);
    CHECK(w[0] == U"ab");
    CHECK(w[1] == U"cd");
}

TEST_CASE("WrapToDisplayWidth: 连续换行产生空段,空文本/非正宽给空 vector") {
    const std::vector<std::u32string> w = WrapToDisplayWidth(U"a\n\nb", 10);
    REQUIRE(w.size() == 3);
    CHECK(w[1].empty());  // 中间空行保留
    CHECK(WrapToDisplayWidth(U"", 5).empty());
    CHECK(WrapToDisplayWidth(U"hello", 0).empty());
    CHECK(WrapToDisplayWidth(U"hello", -1).empty());
}

TEST_CASE("WrapUtf8ToDisplayWidth: UTF-8 版本与 u32 版本结果一致") {
    const std::string text = Utf32ToUtf8(U"中文测试a");
    const std::vector<std::string> w = WrapUtf8ToDisplayWidth(text, 4);
    REQUIRE(w.size() == 3);
    CHECK(w[0] == Utf32ToUtf8(U"中文"));
    CHECK(w[1] == Utf32ToUtf8(U"测试"));
    CHECK(w[2] == "a");
}

// ---- 问话面板的折行+限帽 WrapUtf8ToDisplayWidthCapped ----------------------

TEST_CASE("WrapUtf8ToDisplayWidthCapped: 帽内不截,硬换行原样保留") {
    const std::vector<std::string> lines = WrapUtf8ToDisplayWidthCapped("ab\ncd", 10, 4);
    REQUIRE(lines.size() == 2);
    CHECK(lines[0] == "ab");
    CHECK(lines[1] == "cd");
}

TEST_CASE("WrapUtf8ToDisplayWidthCapped: 超帽截断,末行截短后尾补省略号") {
    // "abcdefghij" 按 4 折出 3 行,帽 2:留 1 行,末行给 " …"(宽 2)让位
    const std::vector<std::string> lines = WrapUtf8ToDisplayWidthCapped("abcdefghij", 4, 2);
    REQUIRE(lines.size() == 2);
    CHECK(lines[0] == "abcd");
    CHECK(lines[1] == "ef …");
    CHECK(DisplayWidthUtf8(lines[1]) == 4);  // 标记在,行也不超帽外宽度
}

TEST_CASE("WrapUtf8ToDisplayWidthCapped: 空文本保一行空串") {
    const std::vector<std::string> lines = WrapUtf8ToDisplayWidthCapped("", 10, 5);
    REQUIRE(lines.size() == 1);
    CHECK(lines[0].empty());
}

TEST_CASE("WrapUtf8ToDisplayWidthCapped: max_lines <= 0 当 1") {
    const std::vector<std::string> lines = WrapUtf8ToDisplayWidthCapped("ab\ncd", 10, 0);
    REQUIRE(lines.size() == 1);
    CHECK(lines[0] == "ab …");
}


TEST_CASE("ComputeEditLineWindow: 整行放得下时,窗口就是整行,光标列不变") {
    const EditLineWindow window = ComputeEditLineWindow(U"hello", 3, 20);
    CHECK(window.text == U"hello");
    CHECK(window.cursor_display_col == 3);
}

TEST_CASE("ComputeEditLineWindow: content_width <= 0 给空窗口") {
    const EditLineWindow window = ComputeEditLineWindow(U"hello", 2, 0);
    CHECK(window.text.empty());
    CHECK(window.cursor_display_col == 0);
}

TEST_CASE("ComputeEditLineWindow: 超宽时窗口式截断,光标始终落在窗口可见范围内") {
    // 20 个字符的行,窗口只给 5 列宽,光标在各个位置都不能被挤出窗口外。
    const std::u32string line = U"0123456789abcdefghij";  // 20 个字符,宽度各 1

    // 光标在行首:窗口应该覆盖行首。
    EditLineWindow window = ComputeEditLineWindow(line, 0, 5);
    CHECK(DisplayWidth(window.text) <= 5);
    CHECK(window.cursor_display_col <= DisplayWidth(window.text));
    CHECK(window.text.front() == U'0');  // 光标在最左边,窗口从行首开始截

    // 光标在行尾:窗口应该覆盖行尾,光标落在窗口最后一列。
    window = ComputeEditLineWindow(line, line.size(), 5);
    CHECK(DisplayWidth(window.text) <= 5);
    CHECK(window.cursor_display_col == DisplayWidth(window.text));  // 光标顶在窗口最右边
    CHECK(window.text.back() == U'j');

    // 光标在行中间:不折行(窗口宽度不超过 content_width),光标在窗口内可见。
    window = ComputeEditLineWindow(line, 10, 5);
    CHECK(DisplayWidth(window.text) <= 5);
    CHECK(window.cursor_display_col <= DisplayWidth(window.text));
    // 窗口里的字符必须在原串里连续出现(没有被稀奇古怪地拼接)。
    CHECK(Utf32ToUtf8(line).find(Utf32ToUtf8(window.text)) != std::string::npos);
}

// ---------------------------------------------------------------------------
// UI-A(0.11.0):多行 composer。BeginLine(true) 开 composer 模式(只有主提示
// 符走这一档);默认 BeginLine() 保持单行语义,上面全部老用例原样跑。
// ---------------------------------------------------------------------------

TEST_CASE("多行 composer: NewLine 在光标处插换行,劈开当前行") {
    LineEditorCore editor;
    editor.BeginLine(true);
    TypeString(editor, "abc");
    editor.HandleKey(KeyEvent::Simple(KeyKind::Left));  // 光标落在 b、c 之间
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::NewLine));
    REQUIRE(state.lines.size() == 2);
    CHECK(state.lines[0] == U"ab");
    CHECK(state.lines[1] == U"c");
    CHECK(state.cursor_row == 1);
    CHECK(state.cursor_col == 0);
    CHECK(state.line == U"ab\nc");   // 兼容字段:多行拼 '\n'
    CHECK(state.cursor == 3);        // 拼接串里 "ab\n" 之后
    CHECK_FALSE(state.submitted);    // 插换行不是提交
}

TEST_CASE("多行 composer: Enter 全发,多行拼 \\n,历史记一条") {
    LineEditorCore editor;
    editor.BeginLine(true);
    TypeString(editor, "one");
    editor.HandleKey(KeyEvent::Simple(KeyKind::NewLine));
    TypeString(editor, "two");
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    CHECK(state.submitted);
    CHECK(state.line == U"one\ntwo");
    REQUIRE(state.lines.size() == 2);
    CHECK(state.lines[0] == U"one");  // 提交帧画的是完整内容,终端层靠它留痕
    CHECK(state.lines[1] == U"two");
    CHECK(editor.history_size() == 1);
    CHECK(editor.CurrentRenderState().line.empty());  // 提交后缓冲清空
}

TEST_CASE("多行 composer: 空/全空白 composer 按 Enter 不发送,原地不动") {
    LineEditorCore editor;
    editor.BeginLine(true);
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    CHECK_FALSE(state.submitted);
    CHECK(editor.history_size() == 0);

    // 空格、Tab 字符、换行凑一段全空白,照样不发。
    TypeString(editor, "  ");
    editor.HandleKey(KeyEvent::Simple(KeyKind::NewLine));
    editor.HandleKey(KeyEvent::Char(U'\t'));
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    CHECK_FALSE(state.submitted);
    CHECK(state.line == U"  \n\t");  // 内容原样在,没被清、没被发
    CHECK(editor.history_size() == 0);
}

TEST_CASE("非 composer 模式: NewLine 等同 Enter,空行照样提交(确认提示语义不回归)") {
    LineEditorCore editor;
    editor.BeginLine();  // 默认单行模式:确认提示 [y/a/N]、/model 编号选择走这档
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::NewLine));
    CHECK(state.submitted);       // Shift+Enter 在单行读取里就是提交
    CHECK(state.line.empty());    // 空行提交(确认提示靠这个当"默认拒绝/默认选项")
    CHECK(editor.history_size() == 0);

    editor.BeginLine();
    TypeString(editor, "y");
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::NewLine));
    CHECK(state.submitted);
    CHECK(state.line == U"y");
}

TEST_CASE("多行 composer: 左右键跨行边界") {
    LineEditorCore editor;
    editor.BeginLine(true);
    TypeString(editor, "ab");
    editor.HandleKey(KeyEvent::Simple(KeyKind::NewLine));
    TypeString(editor, "cd");
    editor.HandleKey(KeyEvent::Simple(KeyKind::Home));  // 光标 (1, 0)

    // 行首按左:落到上一行行尾。
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Left));
    CHECK(state.cursor_row == 0);
    CHECK(state.cursor_col == 2);

    // 行尾按右:落到下一行行首。
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Right));
    CHECK(state.cursor_row == 1);
    CHECK(state.cursor_col == 0);

    // 整个 composer 开头按左:不动。
    editor.HandleKey(KeyEvent::Simple(KeyKind::Up));    // 回第一行(列钳到 0)
    editor.HandleKey(KeyEvent::Simple(KeyKind::Home));
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Left));
    CHECK(state.cursor_row == 0);
    CHECK(state.cursor_col == 0);
}

TEST_CASE("多行 composer: 行首退格把这一行并进上一行") {
    LineEditorCore editor;
    editor.BeginLine(true);
    TypeString(editor, "ab");
    editor.HandleKey(KeyEvent::Simple(KeyKind::NewLine));
    TypeString(editor, "cd");
    editor.HandleKey(KeyEvent::Simple(KeyKind::Home));  // (1, 0)
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Backspace));
    REQUIRE(state.lines.size() == 1);
    CHECK(state.lines[0] == U"abcd");
    CHECK(state.cursor_row == 0);
    CHECK(state.cursor_col == 2);  // 光标落在缝合点

    // 整个 composer 开头退格:什么都不发生。
    editor.HandleKey(KeyEvent::Simple(KeyKind::Home));
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Backspace));
    CHECK(state.lines[0] == U"abcd");
    CHECK(state.cursor_col == 0);
}

TEST_CASE("多行 composer: 上下键行间移动,列钳到目标行长度") {
    LineEditorCore editor;
    editor.BeginLine(true);
    TypeString(editor, "abcdef");
    editor.HandleKey(KeyEvent::Simple(KeyKind::NewLine));
    TypeString(editor, "xy");
    // 光标 (1, 2);Up 回第一行,列保持 2。
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Up));
    CHECK(state.cursor_row == 0);
    CHECK(state.cursor_col == 2);
    // End 到第一行行尾(6),Down 到第二行,列钳到 2。
    editor.HandleKey(KeyEvent::Simple(KeyKind::End));
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Down));
    CHECK(state.cursor_row == 1);
    CHECK(state.cursor_col == 2);
}

TEST_CASE("多行 composer: 第一行再按上才翻历史,翻回底部还原多行草稿") {
    LineEditorCore editor;
    editor.BeginLine(true);
    TypeString(editor, "old");
    editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));  // 历史:{"old"}

    editor.BeginLine(true);
    TypeString(editor, "l1");
    editor.HandleKey(KeyEvent::Simple(KeyKind::NewLine));
    TypeString(editor, "l2");  // 两行草稿,光标 (1, 2)

    // 第一下 Up:只是行间移动,不翻历史。
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Up));
    CHECK(state.cursor_row == 0);
    CHECK(state.line == U"l1\nl2");

    // 已在第一行,再 Up:翻历史,载入 "old"。
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Up));
    CHECK(state.line == U"old");
    REQUIRE(state.lines.size() == 1);

    // Down 翻回底部:多行草稿完整还原。
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Down));
    CHECK(state.line == U"l1\nl2");
    REQUIRE(state.lines.size() == 2);
    CHECK(state.lines[0] == U"l1");
    CHECK(state.lines[1] == U"l2");
}

TEST_CASE("多行 composer: 多行历史条目往返载入,行结构和光标都对") {
    LineEditorCore editor;
    editor.BeginLine(true);
    for (char32_t c : std::u32string(U"第一行")) {
        editor.HandleKey(KeyEvent::Char(c));
    }
    editor.HandleKey(KeyEvent::Simple(KeyKind::NewLine));
    for (char32_t c : std::u32string(U"第二行")) {
        editor.HandleKey(KeyEvent::Char(c));
    }
    editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    CHECK(editor.history_size() == 1);

    editor.BeginLine(true);
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Up));
    REQUIRE(state.lines.size() == 2);
    CHECK(state.lines[0] == U"第一行");
    CHECK(state.lines[1] == U"第二行");
    CHECK(state.cursor_row == 1);                 // 载入后光标在末行末尾
    CHECK(state.cursor_col == 3);
    CHECK(state.cursor_display_col == 6);         // 三个汉字,每个两列
    CHECK(state.line == U"第一行\n第二行");

    // 原样再提交:历史又记一条,内容一致。
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    CHECK(state.submitted);
    CHECK(state.line == U"第一行\n第二行");
    CHECK(editor.history_size() == 2);
}

TEST_CASE("多行 composer: 多行时首行的 / 是正文,不出提示、Tab 不补全") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    TypeString(editor, "/he");
    CHECK_FALSE(editor.CurrentRenderState().hint_lines.empty());  // 单行时提示照旧

    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::NewLine));
    CHECK(state.hint_lines.empty());  // 一变多行,提示区立刻消失

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/he\n");    // Tab 不补全,内容原样
    CHECK(state.hint_lines.empty());

    // 退格并回单行,提示区回来。
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Backspace));
    CHECK(state.line == U"/he");
    CHECK_FALSE(state.hint_lines.empty());
}

TEST_CASE("多行 composer: Ctrl+C 非空清空整个 composer,空则请求 EOF") {
    LineEditorCore editor;
    editor.BeginLine(true);
    TypeString(editor, "aa");
    editor.HandleKey(KeyEvent::Simple(KeyKind::NewLine));
    TypeString(editor, "bb");
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::CtrlC));
    CHECK(state.cleared);
    CHECK_FALSE(state.eof_requested);
    REQUIRE(state.lines.size() == 1);  // 所有行一并清,不是只清当前行
    CHECK(state.lines[0].empty());

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::CtrlC));  // 已空,再按当 EOF
    CHECK(state.eof_requested);
}

TEST_CASE("多行 composer: Esc 清空整个 composer,esc_pressed 置位") {
    LineEditorCore editor;
    editor.BeginLine(true);
    TypeString(editor, "aa");
    editor.HandleKey(KeyEvent::Simple(KeyKind::NewLine));
    TypeString(editor, "bb");
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Esc));
    CHECK(state.esc_pressed);
    CHECK(state.cleared);
    CHECK(state.line.empty());
    CHECK_FALSE(state.eof_requested);
}

TEST_CASE("多行 composer: Home/End 作用于当前行,不是整个 composer") {
    LineEditorCore editor;
    editor.BeginLine(true);
    TypeString(editor, "abc");
    editor.HandleKey(KeyEvent::Simple(KeyKind::NewLine));
    TypeString(editor, "de");
    editor.HandleKey(KeyEvent::Simple(KeyKind::Left));  // (1, 1)
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Home));
    CHECK(state.cursor_row == 1);
    CHECK(state.cursor_col == 0);
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::End));
    CHECK(state.cursor_row == 1);
    CHECK(state.cursor_col == 2);
}

TEST_CASE("emoji: 代理对合成的码点按宽字符算,编辑不劈半") {
    CHECK(CharDisplayWidth(U'😀') == 2);       // U+1F600,终端层由代理对拼出的码点
    CHECK(CharDisplayWidth(U'🚀') == 2);       // U+1F680
    CHECK(CharDisplayWidth(U'🧠') == 2);       // U+1F9E0
    CHECK(CharDisplayWidth(U'🪐') == 2);       // U+1FA90
    CHECK(DisplayWidth(U"a😀中") == 5);

    LineEditorCore editor;
    editor.BeginLine(true);
    editor.HandleKey(KeyEvent::Char(U'中'));
    editor.HandleKey(KeyEvent::Char(char32_t{0x1F600}));
    RenderState state = editor.CurrentRenderState();
    CHECK(state.cursor == 2);              // 按码点算两个字符
    CHECK(state.cursor_display_col == 4);  // 显示宽度 2 + 2

    // 退格一下删掉整个 emoji(单个码点),不会劈出半个代理对。
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Backspace));
    CHECK(state.line == U"中");
    CHECK(state.cursor_display_col == 2);

    // 窗口截断也不切半个 emoji 宽度。
    CHECK(TruncateToDisplayWidth(U"😀😀", 3) == U"😀");
}

TEST_CASE("多行 composer: cursor 兼容字段按拼接串算,显示列按当前行算") {
    LineEditorCore editor;
    editor.BeginLine(true);
    TypeString(editor, "ab");
    editor.HandleKey(KeyEvent::Simple(KeyKind::NewLine));
    editor.HandleKey(KeyEvent::Char(U'中'));
    editor.HandleKey(KeyEvent::Char(U'c'));
    const RenderState state = editor.CurrentRenderState();
    CHECK(state.line == U"ab\n中c");
    CHECK(state.cursor == 5);              // "ab\n中c" 里末尾:2 + 1(\n) + 2
    CHECK(state.cursor_row == 1);
    CHECK(state.cursor_col == 2);
    CHECK(state.cursor_display_col == 3);  // 当前行 "中c":2 + 1,跟第一行无关
}

TEST_CASE("ComputeEditLineWindow: 超宽时不切半个宽字符") {
    // 全是宽字符(每个占 2 列),content_width 给奇数,窗口不该出现半个字宽。
    const std::u32string line = U"一二三四五六七八九十";  // 10 个汉字,宽度各 2,总宽 20
    const EditLineWindow window = ComputeEditLineWindow(line, 5, 5);
    CHECK(DisplayWidth(window.text) <= 5);
    CHECK(DisplayWidth(window.text) % 2 == 0);  // 全宽字符窗口,显示宽度必是偶数,没有切半个字
}

// ---------------------------------------------------------------------------
// 0.16.0:slash 候选菜单 ↓↑ 直选(菜单选择态状态机)。
// ---------------------------------------------------------------------------

TEST_CASE("菜单直选: / 开头且候选非空,按 Down 进入选择态,选中第一条") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    TypeString(editor, "/c");  // 匹配 /config、/clear
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Down));
    CHECK(state.selected_index == 0);
    CHECK(state.line == U"/c");  // 进菜单不改行内容
    REQUIRE(state.hint_lines.size() == 2);
    CHECK(state.hint_lines[0].rfind("> ", 0) == 0);  // 第一条标中
    CHECK(state.hint_lines[1].rfind("  ", 0) == 0);
}

TEST_CASE("菜单直选: Down/Up 循环移动,到底回头、到顶回尾") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    TypeString(editor, "/c");  // 两个候选
    editor.HandleKey(KeyEvent::Simple(KeyKind::Down));  // 进菜单,idx 0
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Down));
    CHECK(state.selected_index == 1);
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Down));  // 到底,循环回第一条
    CHECK(state.selected_index == 0);
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Up));  // 到顶,循环到最后一条
    CHECK(state.selected_index == 1);
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Up));
    CHECK(state.selected_index == 0);
    // 全程行内容不动。
    CHECK(state.line == U"/c");
}

TEST_CASE("菜单直选: Enter 采纳选中命令并提交,整行换成命令名") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    TypeString(editor, "/mo");  // 只匹配 /model
    editor.HandleKey(KeyEvent::Simple(KeyKind::Down));
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    CHECK(state.submitted);
    CHECK(state.line == U"/model");
    CHECK(editor.history_size() == 1);
    CHECK(editor.CurrentRenderState().line.empty());  // 提交后缓冲清空
}

TEST_CASE("菜单直选: Enter 采纳时,用户已敲的参数尾巴原样拼接") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    TypeString(editor, "/mo abc");  // 命令词 /mo + 参数尾巴 " abc"
    editor.HandleKey(KeyEvent::Simple(KeyKind::Down));
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    CHECK(state.submitted);
    CHECK(state.line == U"/model abc");
}

TEST_CASE("菜单直选: 继续打字退出选择态,候选随新前缀刷新") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    TypeString(editor, "/c");
    editor.HandleKey(KeyEvent::Simple(KeyKind::Down));  // 进菜单
    const RenderState state = editor.HandleKey(KeyEvent::Char(U'l'));
    CHECK(state.selected_index == -1);  // 选择态退了
    CHECK(state.line == U"/cl");        // 字符正常插入
    REQUIRE(state.hint_lines.size() == 1);  // 只剩 /clear 匹配
    CHECK(state.hint_lines[0].find("/clear") != std::string::npos);
    CHECK(state.hint_lines[0].rfind("  ", 0) == 0);  // 没有选中标记
}

TEST_CASE("菜单直选: 退格退出选择态,回普通编辑") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    TypeString(editor, "/cl");
    editor.HandleKey(KeyEvent::Simple(KeyKind::Down));
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Backspace));
    CHECK(state.selected_index == -1);
    CHECK(state.line == U"/c");  // 退格正常删字符
    REQUIRE(state.hint_lines.size() == 2);  // /config、/clear 又都回来了
}

TEST_CASE("菜单直选: ESC 退出选择态但不清行(跟空闲态 ESC 清 composer 不同)") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    TypeString(editor, "/c");
    editor.HandleKey(KeyEvent::Simple(KeyKind::Down));
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Esc));
    CHECK(state.selected_index == -1);
    CHECK(state.line == U"/c");        // 行内容原封不动
    CHECK_FALSE(state.cleared);
    CHECK_FALSE(state.esc_pressed);
    CHECK_FALSE(state.hint_lines.empty());  // 候选提示还在,只是没了标记

    // 退出选择态之后再按 ESC,才是老的"清空输入"语义。
    const RenderState after = editor.HandleKey(KeyEvent::Simple(KeyKind::Esc));
    CHECK(after.cleared);
    CHECK(after.esc_pressed);
    CHECK(after.line.empty());
}

TEST_CASE("菜单直选: 选择态里按 Tab 退出菜单并走补全老路") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    TypeString(editor, "/mo");
    editor.HandleKey(KeyEvent::Simple(KeyKind::Down));
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/model ");  // 唯一匹配,老规矩补全整名 + 空格
}

TEST_CASE("菜单直选: 非 slash 行按 Down 仍是翻历史,不进菜单") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    TypeString(editor, "hello");
    editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));  // 历史 {"hello"}
    editor.BeginLine(true);
    editor.HandleKey(KeyEvent::Simple(KeyKind::Up));  // 翻到 "hello"
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Down));
    CHECK(state.selected_index == -1);
    CHECK(state.line.empty());  // 翻回底部草稿(空),Down 的历史职责没回归
}

TEST_CASE("菜单直选: / 开头但候选为空,Down 不进菜单(仍是历史语义)") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    TypeString(editor, "/zzz");
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Down));
    CHECK(state.selected_index == -1);
    CHECK(state.line == U"/zzz");  // 在底部,Down 无历史可翻,原地不动
    CHECK(state.hint_lines.empty());
}

TEST_CASE("菜单直选: 多行 composer 里 / 是正文,Down 是行间移动不进菜单") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    TypeString(editor, "/he");
    editor.HandleKey(KeyEvent::Simple(KeyKind::NewLine));
    TypeString(editor, "x");
    editor.HandleKey(KeyEvent::Simple(KeyKind::Up));  // 光标回第一行
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Down));
    CHECK(state.selected_index == -1);
    CHECK(state.cursor_row == 1);  // 单纯的行间移动
    CHECK(state.hint_lines.empty());
}

TEST_CASE("菜单直选: 候选超过 6 个时,选中项循环到窗口外,展示窗口跟着挪") {
    std::vector<CompletionCandidate> candidates;
    for (int i = 0; i < 8; ++i) {
        candidates.push_back(CompletionCandidate{"/a" + std::to_string(i), "说明"});
    }
    LineEditorCore editor(std::move(candidates));
    editor.BeginLine(true);
    TypeString(editor, "/a");
    editor.HandleKey(KeyEvent::Simple(KeyKind::Down));  // idx 0
    RenderState state{};
    for (int i = 0; i < 7; ++i) {
        state = editor.HandleKey(KeyEvent::Simple(KeyKind::Down));  // 一路到 idx 7
    }
    CHECK(state.selected_index == 7);
    // 窗口挪到 [2, 8),选中项 /a7 在最后一行、带 "> " 标记。
    REQUIRE(state.hint_lines.size() == 7);  // 6 行候选 + 1 行汇总
    CHECK(state.hint_lines[5].rfind("> ", 0) == 0);
    CHECK(state.hint_lines[5].find("/a7") != std::string::npos);
    CHECK(state.hint_lines[6].find("8") != std::string::npos);  // 汇总行还在
    // 再 Down 一下循环回第一条,窗口也回到头。
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Down));
    CHECK(state.selected_index == 0);
    CHECK(state.hint_lines[0].rfind("> ", 0) == 0);
    CHECK(state.hint_lines[0].find("/a0") != std::string::npos);
}

// ---------------------------------------------------------------------------
// UI-D(0.16.0)/ 0.17.0 键位矫正:Ctrl+O / Ctrl+E / 焦点态的按键语义翻译。
// 0.17.0 改钉:Shift+Tab 任何时候都是切档(焦点态内除外);空 composer Tab
// 进入显式焦点态,态内 Tab/Shift+Tab 移动、ESC/Enter 退出。
// ---------------------------------------------------------------------------

TEST_CASE("0.17.0: 空 composer 的 Shift+Tab 是切档,不是焦点导航") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::ShiftTab));
    CHECK(state.focus_move == 0);
    CHECK(state.mode_changed);
    CHECK(editor.confirm_mode() == ConfirmMode::AcceptEdits);
    CHECK_FALSE(state.focus_active);
}

TEST_CASE("0.17.0: 空 composer Tab 进入焦点态并请求选最近条目") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.focus_move == 1);
    CHECK(state.focus_active);
    CHECK(state.line.empty());  // 行内容不动
    CHECK(editor.focus_mode());
}

TEST_CASE("0.17.0: 焦点态内 Tab 往旧走、Shift+Tab 往新走且不切档") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));  // 进焦点态

    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.focus_move == 1);
    CHECK(state.focus_active);

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::ShiftTab));
    CHECK(state.focus_move == -1);
    CHECK_FALSE(state.mode_changed);  // 焦点态内 Shift+Tab 是方向键,不切档
    CHECK(editor.confirm_mode() == ConfirmMode::Confirm);
    CHECK(state.focus_active);
}

TEST_CASE("0.17.0: 焦点态 ESC 退出回编辑,不清行不转发") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));

    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Esc));
    CHECK_FALSE(state.focus_active);
    CHECK_FALSE(state.cleared);
    CHECK_FALSE(state.esc_pressed);  // 不当"清行 ESC"转发给终端层
    CHECK_FALSE(editor.focus_mode());

    // 退出焦点态之后,Shift+Tab 恢复切档本职。
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::ShiftTab));
    CHECK(state.mode_changed);
    CHECK(state.focus_move == 0);
}

TEST_CASE("0.17.0: 焦点态 Enter 退出回编辑,不提交") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));

    const std::size_t history_before = editor.history_size();
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    CHECK_FALSE(state.submitted);
    CHECK_FALSE(state.focus_active);
    CHECK(editor.history_size() == history_before);
}

TEST_CASE("0.17.0: 焦点态里打字直接退出焦点态并落进 composer") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));

    RenderState state = editor.HandleKey(KeyEvent::Char(U'a'));
    CHECK_FALSE(state.focus_active);
    CHECK(state.line == U"a");
}

TEST_CASE("0.17.0: 焦点态里 Ctrl+E 照旧转发聚焦查看请求,不退出焦点态") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));

    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::CtrlE));
    CHECK(state.focus_view_requested);
    CHECK(state.focus_active);
}

TEST_CASE("0.17.0: ExitFocusMode 由终端层在焦点请求没被消费时调,退回编辑态") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(editor.focus_mode());
    editor.ExitFocusMode();
    CHECK_FALSE(editor.focus_mode());
    // 退掉之后 Shift+Tab 立刻恢复切档。
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::ShiftTab));
    CHECK(state.mode_changed);
}

TEST_CASE("0.17.0: BeginLine 清掉焦点态,不跨读取残留") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(editor.focus_mode());
    editor.BeginLine(true);
    CHECK_FALSE(editor.focus_mode());
}

TEST_CASE("UI-D: composer 有内容时 Tab/Shift+Tab 维持补全/切档现职") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine(true);
    TypeString(editor, "/he");
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.focus_move == 0);
    CHECK(state.line == U"/help ");  // 还是补全
    CHECK_FALSE(state.focus_active);

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::ShiftTab));
    CHECK(state.focus_move == 0);
    CHECK(state.mode_changed);  // 还是切档
    CHECK(editor.confirm_mode() == ConfirmMode::AcceptEdits);
}

TEST_CASE("UI-D: 非 composer(确认提示等单行读取)Tab/Shift+Tab 语义不回归") {
    LineEditorCore editor(SampleCandidates());
    editor.BeginLine();  // 单行模式,空行
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.focus_move == 0);  // 不是焦点导航

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::ShiftTab));
    CHECK(state.focus_move == 0);
    CHECK(state.mode_changed);  // 空行也照样切档(升级前语义)
}

TEST_CASE("UI-D: Ctrl+O/Ctrl+E 只在 composer 模式下转发请求") {
    LineEditorCore editor;
    editor.BeginLine(true);
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::CtrlO));
    CHECK(state.toggle_expand_requested);
    CHECK_FALSE(state.focus_view_requested);
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::CtrlE));
    CHECK(state.focus_view_requested);
    CHECK_FALSE(state.toggle_expand_requested);

    editor.BeginLine();  // 非 composer:两个键都无动作
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::CtrlO));
    CHECK_FALSE(state.toggle_expand_requested);
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::CtrlE));
    CHECK_FALSE(state.focus_view_requested);
}

TEST_CASE("UI-D: Ctrl+O/Ctrl+E 不动行内容、不打断编辑") {
    LineEditorCore editor;
    editor.BeginLine(true);
    TypeString(editor, "abc");
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::CtrlO));
    CHECK(state.line == U"abc");
    CHECK(state.cursor == 3);
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::CtrlE));
    CHECK(state.line == U"abc");
}

TEST_CASE("0.28.x LoadText:整段正文装进编辑区,光标落末尾,可继续完整编辑") {
    LineEditorCore editor;
    editor.BeginLine(true);
    // 多行正文:按 '\n' 拆行,光标落在末行末尾。
    editor.LoadText(U"第一行\n第二行");
    RenderState state = editor.CurrentRenderState();
    CHECK(state.line == U"第一行\n第二行");
    CHECK(state.lines.size() == 2);
    CHECK(state.cursor_row == 1);
    CHECK(state.cursor_col == 3);  // "第二行" 三个码点

    // 取回后是在真正的编辑器里:左右挪光标、中间插字、行首退格并线,全部
    // 与手敲的 composer 一个待遇。
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Left));
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Left));
    state = editor.HandleKey(KeyEvent::Char(U'!'));
    CHECK(state.line == U"第一行\n第!二行");
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Home));
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Backspace));  // 行首退格:并进上一行
    CHECK(state.line == U"第一行第!二行");
    CHECK(state.lines.size() == 1);

    // LoadText 顺带清掉历史浏览位:取回的不是历史,内容就是所载正文。
    editor.LoadText(U"再来一段");
    state = editor.CurrentRenderState();
    CHECK(state.line == U"再来一段");
    CHECK(state.cursor_col == 4);
}

// ---------------------------------------------------------------------------
// Unicode emoji 治理单 P1:字素簇级编辑(移动/删除/截断/折行/paste 原子)。
// 期望值全部手写(簇数、列宽、原文),不拿 DisplayWidth 自证。
// ---------------------------------------------------------------------------

namespace {

// 逐码点喂一段夹具(模拟平台层把代理对合并成码点后的逐键输入)。
void TypeCodepoints(LineEditorCore& editor, std::initializer_list<char32_t> cps) {
    for (char32_t cp : cps) {
        editor.HandleKey(KeyEvent::Char(cp));
    }
}

// 夹具构造:不经任何被测函数。
std::u32string Fixture(std::initializer_list<char32_t> cps) {
    std::u32string out;
    for (char32_t cp : cps) {
        out.push_back(cp);
    }
    return out;
}

const std::u32string kFamily =
    Fixture({0x1F468, 0x200D, 0x1F469, 0x200D, 0x1F467, 0x200D, 0x1F466});
const std::u32string kTechnologist = Fixture({0x1F469, 0x200D, 0x1F4BB});
const std::u32string kFlag = Fixture({0x1F1E8, 0x1F1F3});

}  // namespace

TEST_CASE("字素编辑: 左右移动按整簇,ZWJ 家庭组合一步跨过") {
    LineEditorCore editor;
    editor.BeginLine(true);
    // "a" + 👨‍👩‍👧‍👦(7 码点)+ "b":光标在末尾(9)。
    TypeCodepoints(editor, {U'a', 0x1F468, 0x200D, 0x1F469, 0x200D, 0x1F467, 0x200D, 0x1F466, U'b'});
    RenderState state = editor.CurrentRenderState();
    CHECK(state.cursor == 9);
    CHECK(state.cursor_display_col == 4);  // 1 + 2 + 1

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Left));  // 跨过 b
    CHECK(state.cursor == 8);
    CHECK(state.cursor_display_col == 3);
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Left));  // 一步跨过整个家庭组合
    CHECK(state.cursor == 1);
    CHECK(state.cursor_display_col == 1);
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Left));  // 跨过 a
    CHECK(state.cursor == 0);

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Right));
    CHECK(state.cursor == 1);
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Right));  // 又一步跨回
    CHECK(state.cursor == 8);
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Right));
    CHECK(state.cursor == 9);
}

TEST_CASE("字素编辑: Backspace 整簇删——家庭组合一次退干净,重音不剥皮") {
    LineEditorCore editor;
    editor.BeginLine(true);
    TypeCodepoints(editor, {U'x', 0x1F468, 0x200D, 0x1F469, 0x200D, 0x1F467, 0x200D, 0x1F466});
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Backspace));
    CHECK(state.line == U"x");
    CHECK(state.cursor == 1);
    CHECK(state.cursor_display_col == 1);

    // e+组合重音:一次退格删掉整个字,不留裸 e、也不留孤儿重音。
    LineEditorCore accents;
    accents.BeginLine(true);
    TypeCodepoints(accents, {U'e', 0x0301});
    RenderState accent_state = accents.HandleKey(KeyEvent::Simple(KeyKind::Backspace));
    CHECK(accent_state.line.empty());
    CHECK(accent_state.cursor == 0);
}

TEST_CASE("字素编辑: 旗帜与肤色修饰各成一簇,退格整枚删") {
    LineEditorCore editor;
    editor.BeginLine(true);
    TypeCodepoints(editor, {0x1F1E8, 0x1F1F3, 0x1F44D, 0x1F3FD});
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Backspace));
    CHECK(state.line.size() == 2);  // 只剩 🇨🇳 两枚指示符
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Backspace));
    CHECK(state.line.empty());
}

TEST_CASE("Delete 补齐(§9.4): ASCII 先行——Home 后 Del 删一个,行尾 Del 无操作") {
    LineEditorCore editor;
    editor.BeginLine(true);
    TypeString(editor, "abc");
    editor.HandleKey(KeyEvent::Simple(KeyKind::Home));
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Delete));
    CHECK(state.line == U"bc");
    CHECK(state.cursor == 0);

    // 光标在行尾按 Del:没东西可删,内容不动。
    editor.HandleKey(KeyEvent::Simple(KeyKind::End));
    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Delete));
    CHECK(state.line == U"bc");
    CHECK(state.cursor == 2);
}

TEST_CASE("Delete 补齐(§9.4): Unicode 生来按整簇向前删") {
    LineEditorCore editor;
    editor.BeginLine(true);
    TypeCodepoints(editor, {U'a', 0x1F469, 0x200D, 0x1F4BB, U'b'});
    editor.HandleKey(KeyEvent::Simple(KeyKind::Left));  // 光标在 b 前
    editor.HandleKey(KeyEvent::Simple(KeyKind::Left));  // 光标在 👩‍💻 前
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Delete));
    CHECK(state.line == U"ab");  // 整个 ZWJ 序列一次向前删干净
    CHECK(state.cursor == 1);

    // e+重音 + b:光标行首,Del 一次删掉带重音的整簇。
    LineEditorCore accent_editor;
    accent_editor.BeginLine(true);
    TypeCodepoints(accent_editor, {U'e', 0x0301, U'b'});
    accent_editor.HandleKey(KeyEvent::Simple(KeyKind::Home));
    RenderState accent_state = accent_editor.HandleKey(KeyEvent::Simple(KeyKind::Delete));
    CHECK(accent_state.line == U"b");
}

TEST_CASE("Delete 补齐(§9.4): 行尾 Del 把下一行并上来,与行首退格对称") {
    LineEditorCore editor;
    editor.BeginLine(true);
    TypeString(editor, "ab");
    editor.HandleKey(KeyEvent::Simple(KeyKind::NewLine));
    TypeString(editor, "cd");
    REQUIRE(editor.CurrentRenderState().lines.size() == 2);
    editor.HandleKey(KeyEvent::Simple(KeyKind::Up));
    editor.HandleKey(KeyEvent::Simple(KeyKind::End));
    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Delete));
    CHECK(state.line == U"abcd");
    REQUIRE(state.lines.size() == 1);
}

TEST_CASE("字素截断: TruncateToDisplayWidth 整簇取舍,ZWJ 序列不留孤儿") {
    CHECK(TruncateToDisplayWidth(Fixture({U'a'}) + kTechnologist + Fixture({U'b'}), 2) ==
          Fixture({U'a'}));
    CHECK(TruncateToDisplayWidth(Fixture({U'a'}) + kTechnologist + Fixture({U'b'}), 3) ==
          Fixture({U'a'}) + kTechnologist);
    // 旗帜恰一簇:截在两枚指示符之间等于拆旗,整簇不要。
    CHECK(TruncateToDisplayWidth(kFlag, 1).empty());
    CHECK(TruncateToDisplayWidth(kFlag, 2) == kFlag);
}

TEST_CASE("字素折行: 恰满一行后的零宽附标不被挤到下一行成孤儿") {
    // "x"(1) + "中+重音"(整簇 2 列):max_width=3 时旧算法把重音(按 1 列
    // 计)挤到下一行成孤儿;按簇后 "x中́" 一行装下。
    const std::u32string text = Fixture({U'x', U'中', 0x0301});
    const auto lines = WrapToDisplayWidth(text, 3);
    REQUIRE(lines.size() == 1);
    CHECK(lines[0] == text);

    // "e+重音"(1 列)与 CJK(2 列)混排:max_width=3 恰好两簇同行。
    const auto pair = WrapToDisplayWidth(Fixture({U'e', 0x0301, U'中'}), 3);
    REQUIRE(pair.size() == 1);
    CHECK(pair[0] == Fixture({U'e', 0x0301, U'中'}));
}

TEST_CASE("字素折行: ZWJ 序列独占不拆,拼回原文") {
    const std::u32string text = Fixture({U'a'}) + kFamily + Fixture({U'b'}) + kFamily;
    const auto lines = WrapToDisplayWidth(text, 4);
    // 行1: a(1)+家庭(2)+b(1)=4;行2: 家庭(2)。
    REQUIRE(lines.size() == 2);
    CHECK(lines[0] == Fixture({U'a'}) + kFamily + Fixture({U'b'}));
    CHECK(lines[1] == kFamily);
    std::u32string joined;
    for (const auto& line : lines) {
        joined += line;
    }
    CHECK(joined == text);  // 折行不丢内容:拼回逐码点相等
}

TEST_CASE("夹具进历史: emoji 序列提交后翻回,原文一字节不变") {
    LineEditorCore editor;
    editor.BeginLine(true);
    TypeCodepoints(editor, {0x1F469, 0x200D, 0x1F4BB, U' ', 0x1F1E8, 0x1F1F3, U' ', U'e', 0x0301});
    const RenderState submitted = editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    REQUIRE(submitted.submitted);
    CHECK(submitted.line ==
          Fixture({0x1F469, 0x200D, 0x1F4BB, U' ', 0x1F1E8, 0x1F1F3, U' ', U'e', 0x0301}));

    editor.BeginLine(true);
    const RenderState history = editor.HandleKey(KeyEvent::Simple(KeyKind::Up));
    CHECK(history.line == submitted.line);  // 历史原文不经任何规范化
    // 历史里左右移动同样按簇。码点布局:👩‍💻[0,3) ' '[3] 🇨🇳[4,6) ' '[6]
    // e+重音[7,9);每一下 Left 落在簇首:7 → 6 → 4 → 3 → 0。
    const RenderState end_state = editor.HandleKey(KeyEvent::Simple(KeyKind::End));
    CHECK(end_state.cursor == 9);
    const RenderState left1 = editor.HandleKey(KeyEvent::Simple(KeyKind::Left));
    CHECK(left1.cursor == 7);  // 跨过 e+重音整簇
    const RenderState left2 = editor.HandleKey(KeyEvent::Simple(KeyKind::Left));
    CHECK(left2.cursor == 6);
    const RenderState left3 = editor.HandleKey(KeyEvent::Simple(KeyKind::Left));
    CHECK(left3.cursor == 4);  // 跨过旗帜
    const RenderState left4 = editor.HandleKey(KeyEvent::Simple(KeyKind::Left));
    CHECK(left4.cursor == 3);
    const RenderState left5 = editor.HandleKey(KeyEvent::Simple(KeyKind::Left));
    CHECK(left5.cursor == 0);  // 一步跨过 👩‍💻
}

TEST_CASE("paste 占位符原子: 折叠后左右键整枚跳、退格整段删,不被字素重构拆开") {
    LineEditorCore editor;
    editor.BeginLine(true);
    const std::string large(kLargePasteCharThreshold + 1, 'x');
    const RenderState state = editor.HandleKey(KeyEvent::Paste(large));
    REQUIRE(state.lines.size() == 1);
    // 缓冲里只有一枚 token 码点(整段粘贴折叠成原子对象);兼容字段
    // cursor/line 都是展开后的语义(光标落在展开全文的末尾)。
    CHECK(state.cursor == kLargePasteCharThreshold + 1);
    REQUIRE(state.line.size() == kLargePasteCharThreshold + 1);
    // 展示行是折叠后的占位文本(不含正文),一枚 token 一个原子对象。
    CHECK(Utf32ToUtf8(state.lines[0]).find("xxx") == std::string::npos);

    // token 是单码点,自成一体:左右移动整枚跳。展开语义下光标从 1001
    // (token 后)回到 0(token 前),不落在"半个 token"上。
    editor.HandleKey(KeyEvent::Simple(KeyKind::Left));
    CHECK(editor.CurrentRenderState().cursor == 0);
    editor.HandleKey(KeyEvent::Simple(KeyKind::Right));
    CHECK(editor.CurrentRenderState().cursor == kLargePasteCharThreshold + 1);

    // 退格一次:整枚 token 连同整段粘贴内容一起删掉。
    const RenderState backspaced = editor.HandleKey(KeyEvent::Simple(KeyKind::Backspace));
    CHECK(backspaced.line.empty());

    // 提交时占位符展开成完整原文(既有合同在字素重构后原样成立)。
    LineEditorCore second;
    second.BeginLine(true);
    second.HandleKey(KeyEvent::Paste(large));
    const RenderState submitted = second.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    CHECK(submitted.submitted);
    CHECK(Utf32ToUtf8(submitted.line) == large);
}

TEST_CASE("编辑行窗口: 窗口起点不落在 ZWJ 序列中间") {
    // 超宽行 "aaaa" + 👩‍💻 + "bbbb...":按码点截窗口会砍进组合序列(起点
    // 落在 200D 上,屏上从半个 emoji 开头);按簇后窗口从簇首(4)起。
    std::u32string line = Fixture({U'a', U'a', U'a', U'a', 0x1F469, 0x200D, 0x1F4BB});
    for (int i = 0; i < 20; ++i) {
        line += U'b';
    }
    // 光标落在 👩‍💻 中间(码点 6):窗口让光标可见,起点必是簇首 4。
    const EditLineWindow mid = ComputeEditLineWindow(line, 6, 5);
    CHECK(mid.text == Fixture({0x1F469, 0x200D, 0x1F4BB, U'b', U'b', U'b'}));
    CHECK(mid.cursor_display_col == 2);
    // 光标在末尾:窗口随光标右移,起点落在 b 区的簇边界上,宽度守界。
    const EditLineWindow tail = ComputeEditLineWindow(line, line.size(), 5);
    CHECK(DisplayWidth(tail.text) <= 5);
    CHECK(tail.text == Fixture({U'b', U'b', U'b', U'b', U'b'}));
    CHECK(tail.cursor_display_col == 5);
}

// ---------------------------------------------------------------------------
// 多级 Tab 补全单:二级(子命令)补全。/provider 这类命令词已经登记了二级
// 词表(AllSlashSubcommandGroups),Tab 在第二个词上也该能补;没登记二级词表
// 的命令(比如 /model)参数区行为不变。
// ---------------------------------------------------------------------------

namespace {

LineEditorCore MakeEditorWithSubcommands() {
    return LineEditorCore(BuildSlashCompletionCandidates(), BuildSlashSubcommandCompletionCandidates());
}

}  // namespace

TEST_CASE("二级补全: /provider swi<Tab> 唯一命中,直接补成 /provider switch ") {
    LineEditorCore editor = MakeEditorWithSubcommands();
    editor.BeginLine(/*composer=*/true);
    TypeString(editor, "/provider swi");

    const RenderState before = editor.CurrentRenderState();
    REQUIRE(before.hint_lines.size() == 1);  // 前缀只命中 switch 一个
    CHECK(before.hint_lines[0].find("switch") != std::string::npos);

    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/provider switch ");
    CHECK(state.cursor == state.line.size());
}

TEST_CASE("二级补全: /provider 后空前缀列出全部子命令(超 6 个带 more 行)") {
    LineEditorCore editor = MakeEditorWithSubcommands();
    editor.BeginLine(/*composer=*/true);
    TypeString(editor, "/provider ");

    const RenderState state = editor.CurrentRenderState();
    // provider 有 list/refresh/add/switch/remove/set/edit/test 八个子命令,
    // 超过 kMaxLines(6),末尾多一行 "… 共 N 个命令"。
    REQUIRE(state.hint_lines.size() == 7);
    CHECK(state.hint_lines.back().find('8') != std::string::npos);
}

TEST_CASE("二级补全: /provider s 两枚同前缀(switch/set),连续 Tab 轮转、选中标记跟随") {
    LineEditorCore editor = MakeEditorWithSubcommands();
    editor.BeginLine(/*composer=*/true);
    TypeString(editor, "/provider s");

    auto marked_name = [](const RenderState& s) {
        for (const auto& line : s.hint_lines) {
            if (line.rfind("> ", 0) == 0) {
                return line;
            }
        }
        return std::string();
    };

    // "s" 已经是 switch/set 的公共前缀极限(两者除了 "s" 没有更长公共前缀),
    // 第一下 Tab 直接进入轮转,不会先补一段公共前缀。
    RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/provider switch ");
    REQUIRE(state.hint_lines.size() == 2);
    CHECK(marked_name(state).find("switch") != std::string::npos);

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/provider set ");
    CHECK(marked_name(state).find("set") != std::string::npos);

    state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/provider switch ");  // 转一圈回来
}

TEST_CASE("二级补全: 光标越过子命令词、落进它自己的参数区,Tab 不补") {
    LineEditorCore editor = MakeEditorWithSubcommands();
    editor.BeginLine(/*composer=*/true);
    TypeString(editor, "/provider switch anthropic");

    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/provider switch anthropic");  // 不动
}

TEST_CASE("二级补全: 子命令词已敲完+空格,提示行换成该子命令自己的单行说明") {
    LineEditorCore editor = MakeEditorWithSubcommands();
    editor.BeginLine(/*composer=*/true);
    TypeString(editor, "/provider switch ");

    const RenderState state = editor.CurrentRenderState();
    REQUIRE(state.hint_lines.size() == 1);
    CHECK(state.hint_lines[0].find("switch") != std::string::npos);
    CHECK(state.hint_lines[0].rfind("  ", 0) == 0);  // 非轮转/菜单态,无 "> " 标记
}

TEST_CASE("二级补全: 没有登记二级词表的命令(/model)参数区行为不变") {
    LineEditorCore editor = MakeEditorWithSubcommands();
    editor.BeginLine(/*composer=*/true);
    TypeString(editor, "/model xy");

    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    CHECK(state.line == U"/model xy");  // 没有二级词表,老规矩:参数区不补全
}

TEST_CASE("二级补全: 大小写不敏感,命令词与子命令词都认") {
    LineEditorCore editor = MakeEditorWithSubcommands();
    editor.BeginLine(/*composer=*/true);
    TypeString(editor, "/PROVIDER SWI");

    const RenderState state = editor.HandleKey(KeyEvent::Simple(KeyKind::Tab));
    // 补全写回二级词表里登记的规范拼写(小写)。
    CHECK(state.line == U"/PROVIDER switch ");
}

TEST_CASE("草稿快照: 多行中文与光标位置(含行首 0)跨 ExportDraft/ImportDraft 无损保留") {
    LineEditorCore busy_editor;
    busy_editor.BeginLine(/*composer=*/true);
    busy_editor.HandleKey(KeyEvent::Paste("第一行草稿\n第二行Mac内容"));
    busy_editor.HandleKey(KeyEvent::Simple(KeyKind::Left));
    busy_editor.HandleKey(KeyEvent::Simple(KeyKind::Left));

    const LineEditorCore::DraftSnapshot mid_snap = busy_editor.ExportDraft();
    CHECK_FALSE(mid_snap.empty());
    CHECK(mid_snap.text == "第一行草稿\n第二行Mac内容");

    LineEditorCore idle_editor;
    idle_editor.BeginLine(/*composer=*/true);
    idle_editor.ImportDraft(mid_snap);
    idle_editor.HandleKey(KeyEvent::Char(U'新'));
    const RenderState inserted = idle_editor.CurrentRenderState();
    CHECK(Utf32ToUtf8(inserted.line) == "第一行草稿\n第二行Mac新内容");

    // 光标在 0 位(Home 回到首行行首)也必须精确还原在 0 位,不能被当成默认末尾。
    idle_editor.HandleKey(KeyEvent::Simple(KeyKind::Up));
    idle_editor.HandleKey(KeyEvent::Simple(KeyKind::Home));
    CHECK(idle_editor.CurrentRenderState().cursor == 0);
    const LineEditorCore::DraftSnapshot zero_snap = idle_editor.ExportDraft();
    REQUIRE(zero_snap.cursor_chars == 0);

    LineEditorCore restored_zero;
    restored_zero.BeginLine(/*composer=*/true);
    restored_zero.ImportDraft(zero_snap);
    CHECK(restored_zero.CurrentRenderState().cursor == 0);
    restored_zero.HandleKey(KeyEvent::Char(U'头'));
    CHECK(Utf32ToUtf8(restored_zero.CurrentRenderState().line) == "头第一行草稿\n第二行Mac新内容");
}

TEST_CASE("草稿快照: 超千字折叠粘贴跨忙闲交接保持折叠占位且提交展开全文") {
    LineEditorCore busy_editor;
    busy_editor.BeginLine(/*composer=*/true);
    const std::string large(kLargePasteCharThreshold + 20, 'm');
    busy_editor.HandleKey(KeyEvent::Paste(large));
    busy_editor.HandleKey(KeyEvent::Char(U'!'));

    const LineEditorCore::DraftSnapshot snap = busy_editor.ExportDraft();
    CHECK(snap.text == large + "!");
    CHECK_FALSE(snap.pasted_contents.empty());

    LineEditorCore idle_editor;
    idle_editor.BeginLine(/*composer=*/true);
    idle_editor.ImportDraft(snap);
    const RenderState view = idle_editor.CurrentRenderState();
    REQUIRE(view.lines.size() == 1);
    CHECK(Utf32ToUtf8(view.lines[0]).find(std::to_string(large.size())) != std::string::npos);
    CHECK(Utf32ToUtf8(view.lines[0]).find("mmmm") == std::string::npos);

    const RenderState submitted = idle_editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    CHECK(submitted.submitted);
    CHECK(Utf32ToUtf8(submitted.line) == large + "!");
}

#include <filesystem>
#include <fstream>

#include "cli/image_input.hpp"

namespace {

std::vector<std::uint8_t> MakeEditorTestPng(std::uint32_t width, std::uint32_t height, std::uint8_t tag) {
    return {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a,
        0x00, 0x00, 0x00, 0x0d, 'I',  'H',  'D',  'R',
        static_cast<std::uint8_t>(width >> 24U), static_cast<std::uint8_t>(width >> 16U),
        static_cast<std::uint8_t>(width >> 8U), static_cast<std::uint8_t>(width),
        static_cast<std::uint8_t>(height >> 24U), static_cast<std::uint8_t>(height >> 16U),
        static_cast<std::uint8_t>(height >> 8U), static_cast<std::uint8_t>(height),
        tag,
    };
}

std::filesystem::path WriteEditorTestPng(const std::string& subdir, const std::string& filename,
                                         std::uint32_t width, std::uint32_t height, std::uint8_t tag) {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "lubancode-editor-image-tests" / subdir;
    std::filesystem::create_directories(dir);
    const std::filesystem::path file = dir / filename;
    const auto bytes = MakeEditorTestPng(width, height, tag);
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    REQUIRE(out.good());
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(out.good());
    return file;
}

}  // namespace

TEST_CASE("图片附件交互: @图片路径自动折叠为 [Image #1] 且不自动发送,普通代码文件 @引用保持不变") {
    lubancode::agent::UserImageStore store(
        std::filesystem::temp_directory_path() / "lubancode-editor-image-tests" / "cache-fold");
    store.ClearForTest();

    const auto png = WriteEditorTestPng("fold 空格", "PixPin_报错 截图.png", 1448, 840, 1);
    const std::filesystem::path normal_file = png.parent_path() / "main.cpp";
    {
        std::ofstream f(normal_file, std::ios::binary | std::ios::trunc);
        f << "int main() {}\n";
    }

    LineEditorCore editor;
    editor.set_image_store(&store);
    editor.BeginLine(/*composer=*/true);

    // 粘贴含中文与空格的 @图片路径 + 普通文件 @引用
    const std::string typed = "@\"" + png.string() + "\" 结合 @" + normal_file.filename().string() + " 帮我看看报错";
    const RenderState state = editor.HandleKey(KeyEvent::Paste(typed));
    CHECK_FALSE(state.submitted);  // 绝不自动发送
    CHECK(Utf32ToUtf8(state.line) == "[Image #1] 结合 @main.cpp 帮我看看报错");
    REQUIRE(state.active_images.size() == 1);
    CHECK(state.active_images[0].display_index == 1);
    CHECK(state.active_images[0].width == 1448);
    CHECK(state.active_images[0].height == 840);

    // 用户主动按回车才提交,且提交文本绑定到 store 可还原完整图文消息
    const RenderState submitted = editor.HandleKey(KeyEvent::Simple(KeyKind::Enter));
    CHECK(submitted.submitted);
    CHECK(Utf32ToUtf8(submitted.line) == "[Image #1] 结合 @main.cpp 帮我看看报错");
    REQUIRE(submitted.submitted_images.size() == 1);

    const auto prepared = PrepareImageInput(Utf32ToUtf8(submitted.line), /*consume_binding=*/true, &store);
    REQUIRE(prepared.has_value());
    REQUIRE(prepared->attachments.size() == 1);
    REQUIRE(prepared->message.content.size() == 3);
    CHECK(std::get<lubancode::api::TextBlock>(prepared->message.content[0]).text == "[Image #1]");
    CHECK(std::holds_alternative<lubancode::api::ImageBlock>(prepared->message.content[1]));
    CHECK(std::get<lubancode::api::TextBlock>(prepared->message.content[2]).text ==
          " 结合 @main.cpp 帮我看看报错");
}

TEST_CASE("图片附件交互: 拖拽图片自动折叠为 [Image #N],支持多图混排与原子编辑(Backspace/Delete/左右键/去重/清空)") {
    lubancode::agent::UserImageStore store(
        std::filesystem::temp_directory_path() / "lubancode-editor-image-tests" / "cache-atomic");
    store.ClearForTest();

    const auto img1_path = WriteEditorTestPng("atomic", "before.png", 200, 100, 11);
    const auto img2_path = WriteEditorTestPng("atomic", "after.png", 300, 150, 22);

    LineEditorCore editor;
    editor.set_image_store(&store);
    editor.BeginLine(/*composer=*/true);

    // 1. 拖入第一张图片(Paste 真实图片路径) -> 自动折叠为 [Image #1] 且不发送
    RenderState st = editor.HandleKey(KeyEvent::Paste(img1_path.string()));
    CHECK_FALSE(st.submitted);
    CHECK(Utf32ToUtf8(st.line) == "[Image #1]");
    REQUIRE(st.active_images.size() == 1);

    // 2. 重复添加同一张图片(相同 SHA-256) -> 自动去重并报告 deduplicated_image_index = 1
    const auto cached1 = store.IngestFile(img1_path.string());
    REQUIRE(cached1.has_value());
    const AttachImageResult dup = editor.InsertImageAttachment(*cached1, true);
    CHECK_FALSE(dup.attached);
    CHECK(dup.deduplicated);
    CHECK(dup.display_index == 1);
    st = editor.CurrentRenderState();
    REQUIRE(st.deduplicated_image_index.has_value());
    CHECK(*st.deduplicated_image_index == 1);
    CHECK(st.active_images.size() == 1);

    // 3. 左右方向键一次跨越整个 [Image #1] 原子占位符
    // 当前光标在 "[Image #1]" 末尾(显示码点长度 10)
    CHECK(st.cursor == 10);
    st = editor.HandleKey(KeyEvent::Simple(KeyKind::Left));
    CHECK(st.cursor == 0);  // 一步跨越到开头
    st = editor.HandleKey(KeyEvent::Simple(KeyKind::Right));
    CHECK(st.cursor == 10);  // 一步跨越到末尾

    // 4. 追加文字 + @文件选择器选中第二张图片(ReplaceActiveMentionWithImage)
    editor.InsertPlainText(" 修改前，@aft");
    const auto mention = editor.CurrentMentionToken();
    REQUIRE(mention.has_value());
    CHECK(mention->query == "aft");

    const auto cached2 = store.IngestFile(img2_path.string());
    REQUIRE(cached2.has_value());
    const AttachImageResult added2 = editor.ReplaceActiveMentionWithImage(*cached2, true);
    CHECK(added2.attached);
    CHECK(added2.display_index == 2);
    editor.InsertPlainText("修改后");

    st = editor.CurrentRenderState();
    CHECK(Utf32ToUtf8(st.line) == "[Image #1] 修改前，[Image #2] 修改后");
    REQUIRE(st.active_images.size() == 2);

    // 5. 草稿快照无损保留图片原子占位符
    const LineEditorCore::DraftSnapshot snap = editor.ExportDraft();
    LineEditorCore restored;
    restored.set_image_store(&store);
    restored.BeginLine(/*composer=*/true);
    restored.ImportDraft(snap);
    CHECK(Utf32ToUtf8(restored.CurrentRenderState().line) == "[Image #1] 修改前，[Image #2] 修改后");
    CHECK(restored.ActiveImageAttachments().size() == 2);

    // 6. Backspace 一次删除整个图片占位符(将光标移到 [Image #1] 后按一次 Backspace)
    editor.HandleKey(KeyEvent::Simple(KeyKind::Home));
    st = editor.HandleKey(KeyEvent::Simple(KeyKind::Right));
    CHECK(st.cursor == 10);
    st = editor.HandleKey(KeyEvent::Simple(KeyKind::Backspace));
    CHECK(Utf32ToUtf8(st.line) == " 修改前，[Image #2] 修改后");
    REQUIRE(st.active_images.size() == 1);
    CHECK(st.active_images[0].display_index == 2);

    // 7. Ctrl+C 清空输入框时同步清空全部待发送附件
    st = editor.HandleKey(KeyEvent::Simple(KeyKind::CtrlC));
    CHECK(st.cleared);
    CHECK(st.line.empty());
    CHECK(st.active_images.empty());
    CHECK(editor.ActiveImageAttachments().empty());
}

