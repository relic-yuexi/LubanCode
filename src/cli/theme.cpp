#include "cli/theme.hpp"

#include <optional>

#include "platform/console.hpp"
#include "platform/paths.hpp"

namespace lubancode::cli {

namespace {

Theme DarkTheme() {
    Theme t;
    t.banner = "\x1b[1;36m";     // 亮青,加粗
    t.prompt = "\x1b[1;32m";     // 亮绿,加粗
    t.tool_line = "\x1b[33m";    // 黄
    t.confirm = "\x1b[35m";      // 品红
    t.error = "\x1b[1;31m";      // 亮红,加粗
    t.stats = "\x1b[2;37m";      // 暗淡的白(灰)
    t.spinner = "\x1b[36m";      // 青
    t.mode_accept_edits = "\x1b[35m";      // 品红
    t.mode_yolo = "\x1b[1;31m";            // 亮红,加粗
    t.mode_auto = "\x1b[33m";              // 黄
    t.mode_dont_ask = "\x1b[38;5;208m";    // 橙
    t.danger_mode = t.mode_yolo;             // 旧兼容别名
    t.reset = "\x1b[0m";
    t.diff_add_bg = "\x1b[48;5;22m";   // 深绿底(默认前景在深色终端上看得清)
    t.diff_del_bg = "\x1b[48;5;52m";   // 深红底
    t.diff_line_no = "\x1b[2;37m";     // 行号栏淡灰
    t.diff_syntax_plain = "\x1b[22;39m";     // 只复原前景/dim,保住 diff 背景
    t.diff_syntax_keyword = "\x1b[38;5;213m";  // 紫红
    t.diff_syntax_string = "\x1b[38;5;114m";   // 绿
    t.diff_syntax_number = "\x1b[38;5;215m";   // 橙
    t.diff_syntax_comment = "\x1b[38;5;244m";  // 灰
    t.diff_syntax_type = "\x1b[38;5;81m";      // 青
    t.diff_syntax_function = "\x1b[38;5;75m";  // 蓝
    // 用户块:中性灰,略亮于深色终端底(236),不用蓝紫大色块。前景按默认
    // (不设),靠底色承托;提示符沿用 stats 一档淡色,与正文区分。
    t.surface_user_bg = "\x1b[48;5;236m";
    t.surface_user_fg = std::string();
    t.surface_user_marker = t.stats;
    t.surface_padding = t.surface_user_bg;
    // 排版基件批 0:标题走亮青加粗(与 banner 同族),边框压暗一档别抢正
    // 文;首列亮白加粗,值列默认前景(与"模型正文保持原色"一脉,留空)。
    t.frame_title = "\x1b[1;36m";
    t.frame_border = "\x1b[2;36m";
    t.row_label = "\x1b[1;37m";
    t.row_value = std::string();
    t.row_muted = t.stats;
    t.table_header = "\x1b[1;36m";
    t.table_pass = "\x1b[32m";
    t.table_skip = t.stats;
    t.list_bullet_user = "\x1b[35m";
    t.list_bullet_project = "\x1b[36m";
    t.key_hint = t.stats;
    // 选中行底色:深紫底,与 confirm(品红前景)同族,常驻选择面板(如
    // SessionPicker)光标行铺实底,比纯前景色更醒目、不与列表其余行混色。
    t.row_selected_bg = "\x1b[48;5;53m";
    t.thinking_text = "\x1b[2;3;37m";  // 暗灰 + 斜体
    return t;
}

Theme LightTheme() {
    Theme t;
    t.banner = "\x1b[1;34m";  // 深蓝,加粗
    t.prompt = "\x1b[0;32m";  // 深绿
    t.tool_line = "\x1b[0;33m";  // 深黄(棕)
    t.confirm = "\x1b[0;35m";    // 深品红
    t.error = "\x1b[1;31m";      // 红,加粗(哪个背景下都得显眼)
    t.stats = "\x1b[2;30m";      // 暗淡的黑(浅灰)
    t.spinner = "\x1b[0;36m";    // 深青
    t.mode_accept_edits = "\x1b[0;35m";    // 深紫
    t.mode_yolo = "\x1b[1;31m";            // 红,加粗
    t.mode_auto = "\x1b[0;33m";            // 深黄
    t.mode_dont_ask = "\x1b[38;5;166m";    // 深橙
    t.danger_mode = t.mode_yolo;             // 旧兼容别名
    t.reset = "\x1b[0m";
    t.diff_add_bg = "\x1b[48;5;194m";  // 浅绿底(浅色终端下深色前景照样清楚)
    t.diff_del_bg = "\x1b[48;5;224m";  // 浅红底
    t.diff_line_no = "\x1b[2;30m";     // 行号栏浅灰
    t.diff_syntax_plain = "\x1b[22;39m";
    t.diff_syntax_keyword = "\x1b[38;5;127m";
    t.diff_syntax_string = "\x1b[38;5;28m";
    t.diff_syntax_number = "\x1b[38;5;130m";
    t.diff_syntax_comment = "\x1b[38;5;102m";
    t.diff_syntax_type = "\x1b[38;5;25m";
    t.diff_syntax_function = "\x1b[38;5;27m";
    // 用户块:浅灰,深色前景在它上面仍够对比(与 light 底色拉开一档)。
    t.surface_user_bg = "\x1b[48;5;251m";
    t.surface_user_fg = std::string();
    t.surface_user_marker = t.stats;
    t.surface_padding = t.surface_user_bg;
    // 排版基件批 0:浅底配色全部压深一档,与 light 主题既有字段同尺。
    t.frame_title = "\x1b[1;34m";
    t.frame_border = "\x1b[2;34m";
    t.row_label = "\x1b[1;30m";
    t.row_value = std::string();
    t.row_muted = t.stats;
    t.table_header = "\x1b[1;34m";
    t.table_pass = "\x1b[32m";
    t.table_skip = "\x1b[90m";
    t.list_bullet_user = "\x1b[35m";
    t.list_bullet_project = "\x1b[36m";
    t.key_hint = t.stats;
    // 选中行底色:浅紫底,深色前景(confirm)在其上仍够对比,与 dark 同尺。
    t.row_selected_bg = "\x1b[48;5;225m";
    t.thinking_text = "\x1b[2;3;30m";  // 浅灰 + 斜体
    return t;
}

Theme PlainTheme() {
    return Theme{};  // 全部字段默认就是空串
}

}  // namespace

Theme BuiltinTheme(const std::string& name) {
    if (name == "light") {
        return LightTheme();
    }
    if (name == "plain") {
        return PlainTheme();
    }
    return DarkTheme();  // 默认、以及任何不认得的名字
}

Theme ResolveTheme(const std::string& name, bool enable_colors) {
    if (!enable_colors) {
        return PlainTheme();
    }
    return BuiltinTheme(name);
}

bool ComputeColorsEnabled(bool stdout_is_console, bool vt_processing_ok, bool force_color) {
    if (force_color) {
        return true;
    }
    return stdout_is_console && vt_processing_ok;
}

ConsoleCapability DetectConsoleCapability() {
    // 探测 + VT 开启统一在 platform::ProbeStdoutConsole(Windows 下顺手把
    // ENABLE_VIRTUAL_TERMINAL_PROCESSING 打开;POSIX 真终端天然支持 ANSI,
    // vt_enabled 恒真),这里只剩强制着色开关的合成。
    const platform::StdoutConsoleProbe probe = platform::ProbeStdoutConsole();

    const auto force = platform::GetEnvVar("LUBANCODE_FORCE_COLOR");
    const bool force_color = force.has_value() && *force == "1";

    ConsoleCapability cap;
    cap.is_console = probe.is_console;
    cap.colors_enabled = ComputeColorsEnabled(probe.is_console, probe.vt_enabled, force_color);
    return cap;
}

}  // namespace lubancode::cli
