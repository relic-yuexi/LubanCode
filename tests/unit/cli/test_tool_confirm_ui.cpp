// 工具确认参数预览框的纯函数排版回归测试:
//   1. 复现 137 列终端下的长 run_command 场景(cd /Users/.../public/app.js && echo ok):
//      整框左缩进两列与 "  ⎿ 待确认" 对齐,顶边/内容/底边严格同宽闭合(┌─...┐ / │...│ / └─...┘),
//      不越过终端宽度触发硬折行,续行保留左竖线并与首行命令左列对齐,不劈碎 public/app.js;
//   2. 平台默认 shell 展示:POSIX(macOS/Linux)未显式传 shell 时显示 bash/sh 而非 powershell;
//   3. 后台运行附注 "(后台运行:...)" 整句保留,不被句内冒号劈裂成失配左括号 key;
//   4. plain 主题与无宽度管道模式退回零转义无框纯文本。

#include <doctest/doctest.h>

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "cli/i18n.hpp"
#include "cli/line_editor.hpp"
#include "cli/theme.hpp"
#include "cli/tool_confirm_ui.hpp"

namespace {

class ScopedLanguage {
public:
    explicit ScopedLanguage(const std::string& lang) : prev_(lubancode::cli::CurrentLanguage()) {
        lubancode::cli::SetLanguage(lang);
    }
    ~ScopedLanguage() { lubancode::cli::SetLanguage(prev_); }

    ScopedLanguage(const ScopedLanguage&) = delete;
    ScopedLanguage& operator=(const ScopedLanguage&) = delete;

private:
    std::string prev_;
};

std::string StripAnsi(const std::string& text) {
    std::string out;
    std::size_t i = 0;
    while (i < text.size()) {
        if (text[i] == '\x1b' && i + 1 < text.size() && text[i + 1] == '[') {
            i += 2;
            while (i < text.size() &&
                   !((text[i] >= 'a' && text[i] <= 'z') || (text[i] >= 'A' && text[i] <= 'Z'))) {
                ++i;
            }
            if (i < text.size()) {
                ++i;
            }
            continue;
        }
        out += text[i];
        ++i;
    }
    return out;
}

int DisplayColOf(const std::string& plain_row, const std::string& needle) {
    const std::size_t at = plain_row.find(needle);
    if (at == std::string::npos) {
        return -1;
    }
    return static_cast<int>(lubancode::cli::DisplayWidthUtf8(plain_row.substr(0, at)));
}

}  // namespace

TEST_CASE("tool_confirm_ui: 137 列终端下长命令确认框完整闭合、框内折行对齐、POSIX 不误标 powershell") {
    ScopedLanguage lang("zh-CN");
    const auto dark = lubancode::cli::BuiltinTheme("dark");
    const std::string long_cmd =
        "cd /Users/developer/workspace/frontend-dashboard-monorepo/packages/admin-web-portal && "
        "node --check src/client/public/app.js && echo ok";
    const nlohmann::json input{{"command", long_cmd}};

    const std::vector<std::string> lines =
        lubancode::cli::FormatToolConfirmDetails("run_command", input, dark, /*console_width=*/137,
                                                 /*effective_shell_override=*/"bash");
    REQUIRE(lines.size() >= 4);

    const std::string top = StripAnsi(lines.front());
    const std::string bottom = StripAnsi(lines.back());
    const std::size_t expected_width = lubancode::cli::DisplayWidthUtf8(top);

    // 预留末列防终端隐式自动换行:总列宽严格小于 137,且上下边框与每条内容行完全同宽。
    CHECK(expected_width < 137U);
    for (const std::string& line : lines) {
        CHECK(lubancode::cli::DisplayWidthUtf8(StripAnsi(line)) == expected_width);
    }

    // 框体左缩进两空格,顶边 ┌─ 连续无缺口、右端 ┐ 闭合;底边 └─...┘ 闭合。
    CHECK(top.rfind("  \xe2\x94\x8c\xe2\x94\x80", 0) == 0);
    CHECK(top.ends_with("\xe2\x94\x90"));
    CHECK(bottom.rfind("  \xe2\x94\x94\xe2\x94\x80", 0) == 0);
    CHECK(bottom.ends_with("\xe2\x94\x98"));

    // 首行展示 "命令(bash)"(无冗余前导空格,不误显 powershell);续行带左竖线并与首行命令左对齐。
    const std::string first_row = StripAnsi(lines[1]);
    CHECK(first_row.rfind("  \xe2\x94\x82 命令(bash)  cd /Users/", 0) == 0);
    CHECK(first_row.find("powershell") == std::string::npos);

    const int cmd_col = DisplayColOf(first_row, "cd /Users/");
    REQUIRE(cmd_col > 0);

    std::string combined_body;
    for (std::size_t i = 1; i + 1 < lines.size(); ++i) {
        const std::string row = StripAnsi(lines[i]);
        CHECK(row.rfind("  \xe2\x94\x82 ", 0) == 0);
        CHECK(row.ends_with(" \xe2\x94\x82"));
        combined_body += row + " ";
    }
    // 文件名不被从中间劈成 app.j + s。
    CHECK(combined_body.find("public/app.js") != std::string::npos);

    const std::string cont_row = StripAnsi(lines[2]);
    const std::size_t after_left_border = std::string("  \xe2\x94\x82").size();
    const std::size_t cont_text_pos = cont_row.find_first_not_of(' ', after_left_border);
    REQUIRE(cont_text_pos != std::string::npos);
    CHECK(static_cast<int>(lubancode::cli::DisplayWidthUtf8(cont_row.substr(0, cont_text_pos))) ==
          cmd_col);
}

TEST_CASE("tool_confirm_ui: cwd 与后台运行提示同框对齐,括号句不被句内冒号拆碎") {
    ScopedLanguage lang("zh-CN");
    const auto dark = lubancode::cli::BuiltinTheme("dark");
    const nlohmann::json input{
        {"command", "npm run dev"},
        {"cwd", "/Users/developer/app"},
        {"run_in_background", true},
    };

    const std::vector<std::string> lines =
        lubancode::cli::FormatToolConfirmDetails("run_command", input, dark, /*console_width=*/100,
                                                 /*effective_shell_override=*/"bash");
    REQUIRE(lines.size() == 5);  // 顶边 + 命令 + 工作目录 + 后台提示 + 底边

    const std::size_t w0 = lubancode::cli::DisplayWidthUtf8(StripAnsi(lines[0]));
    for (const std::string& line : lines) {
        CHECK(lubancode::cli::DisplayWidthUtf8(StripAnsi(line)) == w0);
    }

    const int v1 = DisplayColOf(StripAnsi(lines[1]), "npm run dev");
    const int v2 = DisplayColOf(StripAnsi(lines[2]), "/Users/developer/app");
    const int v3 = DisplayColOf(StripAnsi(lines[3]), "(后台运行:");
    REQUIRE(v1 > 0);
    CHECK(v1 == v2);
    CHECK(v1 == v3);
}

TEST_CASE("tool_confirm_ui: plain 主题与管道模式零转义、不带边框字形") {
    ScopedLanguage lang("en");
    const auto plain = lubancode::cli::BuiltinTheme("plain");
    const nlohmann::json input{{"command", "echo hello"}, {"shell", "sh"}};

    const std::vector<std::string> lines =
        lubancode::cli::FormatToolConfirmDetails("run_command", input, plain, /*console_width=*/80);
    REQUIRE(lines.size() == 1);
    CHECK(lines[0].find('\x1b') == std::string::npos);
    CHECK(lines[0].find("\xe2\x94\x8c") == std::string::npos);
    CHECK(lines[0].find("command (sh)") != std::string::npos);
    CHECK(lines[0].find("echo hello") != std::string::npos);
}
