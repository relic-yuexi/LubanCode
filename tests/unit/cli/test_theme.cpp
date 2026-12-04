// cli::Theme:三套内置色板(dark/light/plain)要能选对、要能区分开;
// ComputeColorsEnabled 是纯函数,把"是不是真控制台 / VT 处理开没开 /
// 强制着色"这三个布尔值组合的真值表测全;ResolveTheme 在 enable_colors=false
// 时不管传的主题名是什么,一律退化成 plain(空串)。
// 全部走纯函数,不碰真实控制台句柄(DetectConsoleCapability 本身依赖真实
// 控制台状态,这里只测它总能返回、不崩,不断言具体值——CI/测试环境跑在
// 什么样的控制台/管道下不可控)。

#include <doctest/doctest.h>

#include "cli/theme.hpp"

using namespace lubancode::cli;

TEST_CASE("BuiltinTheme: dark 是默认主题,着色字段非空") {
    const Theme t = BuiltinTheme("dark");
    CHECK_FALSE(t.banner.empty());
    CHECK_FALSE(t.prompt.empty());
    CHECK_FALSE(t.tool_line.empty());
    CHECK_FALSE(t.confirm.empty());
    CHECK_FALSE(t.error.empty());
    CHECK_FALSE(t.stats.empty());
    CHECK_FALSE(t.spinner.empty());
    CHECK_FALSE(t.reset.empty());
    CHECK_FALSE(t.diff_add_bg.empty());
    CHECK_FALSE(t.diff_del_bg.empty());
    CHECK_FALSE(t.diff_line_no.empty());
    CHECK_FALSE(t.diff_syntax_plain.empty());
    CHECK_FALSE(t.diff_syntax_keyword.empty());
    CHECK_FALSE(t.diff_syntax_string.empty());
    CHECK_FALSE(t.diff_syntax_number.empty());
    CHECK_FALSE(t.diff_syntax_comment.empty());
    CHECK_FALSE(t.diff_syntax_type.empty());
    CHECK_FALSE(t.diff_syntax_function.empty());
    // 用户输入背景块 token(终端用户输入背景块单):dark 铺中性灰底。
    CHECK_FALSE(t.surface_user_bg.empty());
    CHECK_FALSE(t.surface_user_marker.empty());
    CHECK_FALSE(t.surface_padding.empty());
    // 常驻选择面板(SessionPicker 等)光标行底色:dark 铺深紫底。
    CHECK_FALSE(t.row_selected_bg.empty());
}

TEST_CASE("BuiltinTheme: light 主题着色字段非空,且跟 dark 不完全一样") {
    const Theme dark = BuiltinTheme("dark");
    const Theme light = BuiltinTheme("light");
    CHECK_FALSE(light.banner.empty());
    CHECK_FALSE(light.prompt.empty());
    CHECK_FALSE(light.diff_add_bg.empty());
    CHECK_FALSE(light.diff_del_bg.empty());
    CHECK_FALSE(light.diff_line_no.empty());
    // 用户块底色也各有一份,且 dark 与 light 不同(深浅终端各配各的灰)。
    CHECK_FALSE(light.surface_user_bg.empty());
    CHECK(dark.surface_user_bg != light.surface_user_bg);
    // 选中行底色也各有一份,深浅终端不共用同一枚色号。
    CHECK_FALSE(light.row_selected_bg.empty());
    CHECK(dark.row_selected_bg != light.row_selected_bg);
    // 两套主题不能是同一份配色(不然分两套毫无意义)。
    CHECK((dark.banner != light.banner || dark.prompt != light.prompt || dark.stats != light.stats));
    CHECK(dark.diff_add_bg != light.diff_add_bg);
    CHECK(dark.diff_del_bg != light.diff_del_bg);
}

TEST_CASE("BuiltinTheme: plain 主题所有字段都是空串") {
    const Theme t = BuiltinTheme("plain");
    CHECK(t.banner.empty());
    CHECK(t.prompt.empty());
    CHECK(t.tool_line.empty());
    CHECK(t.confirm.empty());
    CHECK(t.error.empty());
    CHECK(t.stats.empty());
    CHECK(t.spinner.empty());
    CHECK(t.reset.empty());
    CHECK(t.diff_add_bg.empty());
    CHECK(t.diff_del_bg.empty());
    CHECK(t.diff_line_no.empty());
    CHECK(t.diff_syntax_plain.empty());
    CHECK(t.diff_syntax_keyword.empty());
    CHECK(t.diff_syntax_string.empty());
    CHECK(t.diff_syntax_number.empty());
    CHECK(t.diff_syntax_comment.empty());
    CHECK(t.diff_syntax_type.empty());
    CHECK(t.diff_syntax_function.empty());
    // 用户块 token 全空:plain/no-color/重定向不夹一个转义字节。
    CHECK(t.surface_user_bg.empty());
    CHECK(t.surface_user_fg.empty());
    CHECK(t.surface_user_marker.empty());
    CHECK(t.surface_padding.empty());
    CHECK(t.row_selected_bg.empty());
}

TEST_CASE("BuiltinTheme: 不认得的名字兜底成 dark") {
    const Theme t = BuiltinTheme("这个主题名字肯定不存在");
    const Theme dark = BuiltinTheme("dark");
    CHECK(t.banner == dark.banner);
    CHECK(t.prompt == dark.prompt);
}

TEST_CASE("ComputeColorsEnabled: 真值表") {
    // force_color 为真,不管别的条件,一律开。
    CHECK(ComputeColorsEnabled(/*is_console=*/false, /*vt_ok=*/false, /*force=*/true));
    CHECK(ComputeColorsEnabled(/*is_console=*/false, /*vt_ok=*/true, /*force=*/true));
    CHECK(ComputeColorsEnabled(/*is_console=*/true, /*vt_ok=*/false, /*force=*/true));

    // force_color 为假:必须真控制台 + VT 处理都成立才开。
    CHECK(ComputeColorsEnabled(/*is_console=*/true, /*vt_ok=*/true, /*force=*/false));
    CHECK_FALSE(ComputeColorsEnabled(/*is_console=*/true, /*vt_ok=*/false, /*force=*/false));
    CHECK_FALSE(ComputeColorsEnabled(/*is_console=*/false, /*vt_ok=*/true, /*force=*/false));
    CHECK_FALSE(ComputeColorsEnabled(/*is_console=*/false, /*vt_ok=*/false, /*force=*/false));
}

TEST_CASE("ResolveTheme: enable_colors=false 时不管主题名是什么,一律退化成 plain") {
    const Theme t1 = ResolveTheme("dark", /*enable_colors=*/false);
    const Theme t2 = ResolveTheme("light", /*enable_colors=*/false);
    CHECK(t1.banner.empty());
    CHECK(t1.prompt.empty());
    CHECK(t2.banner.empty());
    CHECK(t2.prompt.empty());
}

TEST_CASE("ResolveTheme: enable_colors=true 时按名字选对应主题") {
    const Theme dark = ResolveTheme("dark", /*enable_colors=*/true);
    const Theme light = ResolveTheme("light", /*enable_colors=*/true);
    CHECK(dark.banner == BuiltinTheme("dark").banner);
    CHECK(light.banner == BuiltinTheme("light").banner);
}

TEST_CASE("DetectConsoleCapability: 能正常调用返回,不崩") {
    const ConsoleCapability cap = DetectConsoleCapability();
    // 测试跑在什么样的宿主(真终端/管道/CI)下不可控,这里只验证调用安全、
    // 字段能读到,不断言具体的 true/false。
    CHECK((cap.is_console == true || cap.is_console == false));
    CHECK((cap.colors_enabled == true || cap.colors_enabled == false));
}

// ---- TUI 排版基件批 0:11 枚 frame/list/table 字段 ----------------------------
// 主题加载侧只认名字(dark/light/plain),名字不变即向后兼容——"旧主题
// 文件(无新字段)"的合同由内置板各带缺省值扛:老字段一个不动,新字段
// 三套板各配各的,plain 全空串(no-color 路径零转义字节)。

TEST_CASE("BuiltinTheme: dark 的 11 枚排版字段带缺省值") {
    const Theme t = BuiltinTheme("dark");
    CHECK_FALSE(t.frame_title.empty());
    CHECK_FALSE(t.frame_border.empty());
    CHECK_FALSE(t.row_label.empty());
    CHECK_FALSE(t.row_muted.empty());
    CHECK_FALSE(t.table_header.empty());
    CHECK_FALSE(t.table_pass.empty());
    CHECK_FALSE(t.table_skip.empty());
    CHECK_FALSE(t.list_bullet_user.empty());
    CHECK_FALSE(t.list_bullet_project.empty());
    CHECK_FALSE(t.key_hint.empty());
    CHECK_FALSE(t.thinking_text.empty());
    CHECK(t.thinking_text.find("2;3;") != std::string::npos);
    // row_value 故意留空:值列默认前景,与"模型正文保持原色"一脉——
    // plain 板同为空不构成区分需求,两板一致即合同。
    CHECK(t.row_value.empty());
}

TEST_CASE("BuiltinTheme: light 的排版字段与 dark 各配各的") {
    const Theme dark = BuiltinTheme("dark");
    const Theme light = BuiltinTheme("light");
    CHECK_FALSE(light.frame_title.empty());
    CHECK_FALSE(light.frame_border.empty());
    CHECK_FALSE(light.row_label.empty());
    CHECK_FALSE(light.table_pass.empty());
    CHECK(light.frame_title != dark.frame_title);
    CHECK(light.frame_border != dark.frame_border);
    CHECK(light.row_label != dark.row_label);
    CHECK_FALSE(light.thinking_text.empty());
    CHECK(light.thinking_text.find("2;3;") != std::string::npos);
    CHECK(light.thinking_text != dark.thinking_text);
}

TEST_CASE("BuiltinTheme: plain 的 11 枚排版字段全空串") {
    const Theme t = BuiltinTheme("plain");
    CHECK(t.frame_title.empty());
    CHECK(t.frame_border.empty());
    CHECK(t.row_label.empty());
    CHECK(t.row_value.empty());
    CHECK(t.row_muted.empty());
    CHECK(t.table_header.empty());
    CHECK(t.table_pass.empty());
    CHECK(t.table_skip.empty());
    CHECK(t.list_bullet_user.empty());
    CHECK(t.list_bullet_project.empty());
    CHECK(t.key_hint.empty());
    CHECK(t.thinking_text.empty());
}

TEST_CASE("ResolveTheme: enable_colors=false 时排版字段同样退化成空串") {
    const Theme t = ResolveTheme("dark", /*enable_colors=*/false);
    CHECK(t.frame_title.empty());
    CHECK(t.frame_border.empty());
    CHECK(t.table_pass.empty());
    CHECK(t.list_bullet_user.empty());
    CHECK(t.key_hint.empty());
    CHECK(t.thinking_text.empty());
}

TEST_CASE("BuiltinTheme: 不认得的名字在新字段上也兜底成 dark") {
    const Theme t = BuiltinTheme("这个主题名字肯定不存在");
    const Theme dark = BuiltinTheme("dark");
    CHECK(t.frame_title == dark.frame_title);
    CHECK(t.frame_border == dark.frame_border);
    CHECK(t.row_label == dark.row_label);
    CHECK(t.table_pass == dark.table_pass);
    CHECK(t.key_hint == dark.key_hint);
}
