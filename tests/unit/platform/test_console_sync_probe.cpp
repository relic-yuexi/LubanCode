// DEC 2026 同步输出探测策略与应答解析测试:
//   - macOS Terminal.app(`TERM_PROGRAM=Apple_Terminal`)、GNU screen、dumb 等
//     被动跳过,不发 DECRQM(`\x1b[?2026$p`),杜绝旧式 CSI 解析器漏印末尾 'p';
//   - DSR 栅栏 + DECRPM 流式解析:支持(Ps=1..4)、显式不支持(Ps=0)、静默吞掉
//     查询(双 CPR 立即收口)、SSH 下 Terminal.app 漏印 'p' 的光标前移自愈擦除、
//     以及夹杂用户按键/裸 ESC/UTF-8 中文/粘贴序列时一字节不丢。

#include <doctest/doctest.h>

#include <string>
#include <string_view>

#include "platform/console_sync_probe.hpp"
#include "tools/terminal_screen.hpp"

using lubancode::platform::BuildSyncProbeLeakCleanup;
using lubancode::platform::kPosixSyncProbeQuery;
using lubancode::platform::ShouldSkipSyncOutputProbe;
using lubancode::platform::SyncProbeCursorPos;
using lubancode::platform::SyncProbeEnv;
using lubancode::platform::SyncProbeStreamParser;

namespace {

void FeedBytes(SyncProbeStreamParser& parser, std::string_view bytes) {
    for (const char ch : bytes) {
        parser.Feed(static_cast<unsigned char>(ch));
    }
}

std::string StrayAsString(const SyncProbeStreamParser& parser) {
    return std::string(parser.stray().begin(), parser.stray().end());
}

}  // namespace

TEST_CASE("DEC 2026 被动门禁:Apple Terminal 与不兼容宿主直接跳过,现代终端与 tmux 放行") {
    // macOS Terminal.app:TERM_PROGRAM=Apple_Terminal,直连必须跳过(否则漏印 'p')
    CHECK(ShouldSkipSyncOutputProbe(SyncProbeEnv{"xterm-256color", "Apple_Terminal", "", "", ""}));
    // JetBrains IDE 内置 JediTerm:同样会把 DECRQM 末尾 'p' 漏印上屏,直连跳过
    CHECK(ShouldSkipSyncOutputProbe(
        SyncProbeEnv{"xterm-256color", "", "JetBrains-JediTerm", "", ""}));
    CHECK(ShouldSkipSyncOutputProbe(
        SyncProbeEnv{"xterm-256color", "JetBrains-JediTerm", "", "", ""}));
    // 在 tmux 会话内(外层曾是 Apple_Terminal 但 tmux 自身接管 CSI 解析):放行主动探测
    CHECK_FALSE(ShouldSkipSyncOutputProbe(
        SyncProbeEnv{"tmux-256color", "Apple_Terminal", "", "/tmp/tmux-501/default,1,0", ""}));

    // 哑终端与早期控制台跳过
    CHECK(ShouldSkipSyncOutputProbe(SyncProbeEnv{"dumb", "", "", "", ""}));
    CHECK(ShouldSkipSyncOutputProbe(SyncProbeEnv{"linux", "", "", "", ""}));
    CHECK(ShouldSkipSyncOutputProbe(SyncProbeEnv{"vt100", "", "", "", ""}));

    // GNU screen 跳过;tmux 即使借用 screen-256color 也放行
    CHECK(ShouldSkipSyncOutputProbe(SyncProbeEnv{"screen-256color", "", "", "", ""}));
    CHECK(ShouldSkipSyncOutputProbe(
        SyncProbeEnv{"xterm-256color", "", "", "", "12345.pts-0.host"}));
    CHECK_FALSE(ShouldSkipSyncOutputProbe(
        SyncProbeEnv{"screen-256color", "", "", "/tmp/tmux-1000/default,1,0", ""}));

    // 现代终端与常规环境(含 Windows 下 TERM 未设的空串)放行
    CHECK_FALSE(ShouldSkipSyncOutputProbe(SyncProbeEnv{"xterm-256color", "iTerm.app", "", "", ""}));
    CHECK_FALSE(ShouldSkipSyncOutputProbe(SyncProbeEnv{"xterm-ghostty", "ghostty", "", "", ""}));
    CHECK_FALSE(ShouldSkipSyncOutputProbe(SyncProbeEnv{"xterm-kitty", "", "", "", ""}));
    CHECK_FALSE(ShouldSkipSyncOutputProbe(SyncProbeEnv{"", "", "", "", ""}));
}

TEST_CASE("DEC 2026 流解析:支持 2026 的终端回 DECRPM Ps=1..4 与双 CPR 后立即收口") {
    for (const int ps : {1, 2, 3, 4}) {
        SyncProbeStreamParser parser;
        const std::string stream =
            "\x1b[7;1R\x1b[?2026;" + std::to_string(ps) + "$y\x1b[7;1R";
        FeedBytes(parser, stream);
        parser.Finish();
        CHECK(parser.done());
        CHECK(parser.answered_decrpm());
        CHECK(parser.mode_value() == ps);
        CHECK(parser.supported());
        CHECK(StrayAsString(parser).empty());
        CHECK(parser.CleanupSequence().empty());
    }

    // Ps=0 表示终端认得 DECRQM 但不认得 2026 模式
    SyncProbeStreamParser unsupported;
    FeedBytes(unsupported, "\x1b[7;1R\x1b[?2026;0$y\x1b[7;1R");
    unsupported.Finish();
    CHECK(unsupported.done());
    CHECK(unsupported.answered_decrpm());
    CHECK(unsupported.mode_value() == 0);
    CHECK_FALSE(unsupported.supported());
    CHECK(StrayAsString(unsupported).empty());
    CHECK(unsupported.CleanupSequence().empty());
}

TEST_CASE("DEC 2026 流解析:静默忽略 DECRQM 的合规终端凭双 CPR 立即收口且零擦除") {
    // 用内置 TerminalScreen 真跑一遍 kPosixSyncProbeQuery:它实现标准 ECMA-48
    // 中间字节吞除并应答两枚 DSR 6n,不回 DECRPM,也不在屏幕上漏印 'p'。
    lubancode::tools::TerminalScreen screen(12, 80);
    screen.Feed("banner\r\n");
    screen.Feed(kPosixSyncProbeQuery);
    CHECK(screen.Lines()[1].empty());  // 合规终端不漏 'p'

    const std::string replies = screen.TakeReplies();
    CHECK(replies == "\x1b[2;1R\x1b[2;1R");

    SyncProbeStreamParser parser;
    FeedBytes(parser, replies);
    parser.Finish();
    CHECK(parser.done());
    CHECK_FALSE(parser.answered_decrpm());
    CHECK_FALSE(parser.supported());
    CHECK(StrayAsString(parser).empty());
    CHECK(parser.CleanupSequence().empty());
}

TEST_CASE("DEC 2026 流解析:SSH 下 Terminal.app 漏印 'p' 导致光标前移时自动擦净归位") {
    // 模拟用户从 Terminal.app 经 SSH 连入远端(TERM_PROGRAM 未透传):
    // 首枚 DSR 报 (7,1),中间 `\x1b[?2026$p` 被截断漏印一枚 'p',次枚 DSR 报 (7,2)。
    lubancode::tools::TerminalScreen screen(12, 80);
    screen.Feed("\x1b[7;1H");
    screen.Feed("\x1b[6n");
    screen.Feed("p");  // 模拟 Terminal.app 把末尾 'p' 当正文印出
    screen.Feed("\x1b[6n");
    REQUIRE(screen.Lines()[6] == "p");

    SyncProbeStreamParser parser;
    FeedBytes(parser, screen.TakeReplies());
    parser.Finish();
    CHECK(parser.done());
    CHECK_FALSE(parser.supported());
    CHECK(parser.before_cursor() == SyncProbeCursorPos{7, 1});
    CHECK(parser.after_cursor() == SyncProbeCursorPos{7, 2});

    const std::string cleanup = parser.CleanupSequence();
    CHECK(cleanup == "\x1b[0m\x1b[7;1H \x1b[7;1H");

    // 把补偿序列喂回屏幕:漏印的 'p' 被擦净,光标严丝合缝回到 (7,1)(0 基 6,0)。
    screen.Feed(cleanup);
    CHECK(screen.Lines()[6].empty());
    CHECK(screen.cursor_row() == 6);
    CHECK(screen.cursor_col() == 0);
}

TEST_CASE("DEC 2026 流解析:行尾折行漏字同样擦净并回到原坐标") {
    const std::string wrapped =
        BuildSyncProbeLeakCleanup(SyncProbeCursorPos{5, 80}, SyncProbeCursorPos{6, 2}, false);
    CHECK(wrapped == "\x1b[0m\x1b[5;80H\x1b[K\x1b[6;1H \x1b[5;80H");
}

TEST_CASE("DEC 2026 流解析:混入裸 ESC、UTF-8 中文、修饰方向键与粘贴序列时原样保序") {
    SyncProbeStreamParser parser;
    // 用户在探针应答前后敲了:裸 ESC + 中文 "你好" + Shift+Left + 括号粘贴
    const std::string interleaved =
        std::string("\x1b") + "你好" + "\x1b[7;1R" + "\x1b[1;2D" +
        "\x1b[?2026;2$y" + "\x1b[200~abc\x1b[201~" + "\x1b[7;1R";
    FeedBytes(parser, interleaved);
    parser.Finish();

    CHECK(parser.done());
    CHECK(parser.supported());
    CHECK(StrayAsString(parser) == std::string("\x1b你好\x1b[1;2D\x1b[200~abc\x1b[201~"));
    CHECK(parser.CleanupSequence().empty());
}

TEST_CASE("DEC 2026 流解析:不答 DSR 的伪终端超时收口时不吞半截用户输入") {
    SyncProbeStreamParser parser;
    FeedBytes(parser, "exit\n\x1b");
    CHECK_FALSE(parser.done());
    parser.Finish();
    CHECK_FALSE(parser.supported());
    CHECK(StrayAsString(parser) == "exit\n\x1b");
}
