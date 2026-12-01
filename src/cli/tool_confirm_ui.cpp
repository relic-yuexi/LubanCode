// 工具确认终端半边的实现(骨架拆解反弹·问题 1):函数体自
// app/turn_runner.cpp 原样搬来,行为一字未改——注释一并随行。判断半边
//(档位裁定/钩子表态/拼单)在 turn_runner 的 ConfirmToolUse;这里只认
// ToolConfirmRequest,画屏与问话不出这个抽屉。
#include "cli/tool_confirm_ui.hpp"

#include <cctype>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "cli/console_input.hpp"
#include "cli/i18n.hpp"
#include "cli/line_editor.hpp"
#include "cli/terminal_frame.hpp"  // frame::RenderKeyValuesWrapped:参数详情键值对框内折行
#include "cli/terminal_port.hpp"
#include "cli/tool_display.hpp"
#include "config/settings_local.hpp"  // "允许并记住"写 settings.local.json + gitignore(问题 7 拆出,config.hpp 不再捎带)
#include "platform/console.hpp"
#include "platform/paths.hpp"
#include "tools/run_command.hpp"

namespace lubancode::cli {

// 终端接线收尾单:本文件的 stdout 写全走输出端口(TermOut),散打清零。
using lubancode::cli::TermOut;

// 打印一段文本的前几行,超过就注明省略了多少行。给确认前的改动摘要用。
namespace {

constexpr int kConfirmWrappedValueMaxLines = 20;
constexpr int kConfirmMenuReserveRows = 8;

std::string TrimAsciiSpaces(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size() && (text[begin] == ' ' || text[begin] == '\t')) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t')) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

std::string TrimLeadingSpaces(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size() && (text[begin] == ' ' || text[begin] == '\t')) {
        ++begin;
    }
    return std::string(text.substr(begin));
}

void AppendFirstLines(std::vector<std::string>& out, const std::string& text, int max_lines) {
    std::vector<std::string> lines;
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        lines.push_back(line);
    }
    if (lines.empty() && !text.empty()) {
        lines.push_back(text);  // 没有换行符的单行内容
    }
    const int total = static_cast<int>(lines.size());
    for (int i = 0; i < total && i < max_lines; ++i) {
        out.push_back("      " + lines[static_cast<std::size_t>(i)]);
    }
    if (total > max_lines) {
        out.push_back(trf("confirm.detail.omitted", total));
    }
}

}  // namespace

std::vector<std::string> FormatToolConfirmDetails(const std::string& name, const nlohmann::json& input,
                                                  const Theme& theme, int console_width,
                                                  std::string_view effective_shell_override) {
    // 既有 i18n 文案带 4 空格前导缩进("    路径: {0}"),进框前须同时剥掉
    // key 的首尾空白,否则左竖线后会多出一段突兀空隙。
    const auto sentence_field = [](const std::string& sentence,
                                   lubancode::cli::frame::FieldAccent accent =
                                       lubancode::cli::frame::FieldAccent::None) {
        const std::size_t colon = sentence.find(':');
        if (colon == std::string::npos) {
            return lubancode::cli::frame::Field{"", TrimAsciiSpaces(sentence), accent};
        }
        return lubancode::cli::frame::Field{
            TrimAsciiSpaces(std::string_view(sentence).substr(0, colon)),
            TrimLeadingSpaces(std::string_view(sentence).substr(colon + 1)),
            accent};
    };

    const bool plain = theme.reset.empty();
    const bool boxed_console = !plain && console_width > 0;
    const std::string box_indent = (boxed_console && console_width > 7) ? "  " : "";
    const int indent_cols = static_cast<int>(box_indent.size());
    const int box_width =
        boxed_console ? (std::max)(5, console_width - indent_cols - 1) : 0;
    const int max_value_lines = boxed_console ? kConfirmWrappedValueMaxLines : 0;

    std::vector<std::string> out;
    const auto emit_fields = [&](const std::vector<lubancode::cli::frame::Field>& fields) {
        for (const std::string& line : lubancode::cli::frame::RenderKeyValuesWrapped(
                 {}, fields, theme, lubancode::cli::frame::Light(), box_width, max_value_lines)) {
            out.push_back(box_indent + line);
        }
    };

    if (name == "write_file") {
        const std::string path = input.value("path", std::string());
        const std::string content = input.value("content", std::string());
        emit_fields({sentence_field(trf("confirm.detail.path", path)),
                     sentence_field(trf("confirm.detail.content", content.size()))});
        AppendFirstLines(out, content, 5);
    } else if (name == "edit_file") {
        const std::string path = input.value("path", std::string());
        const std::string old_s = input.value("old_string", std::string());
        const std::string new_s = input.value("new_string", std::string());
        const bool replace_all = input.value("replace_all", false);
        emit_fields({sentence_field(trf("confirm.detail.path", path) +
                                    (replace_all ? std::string(tr("confirm.detail.replace_all"))
                                                 : std::string()))});
        out.push_back(tr("confirm.detail.old"));
        AppendFirstLines(out, old_s, 3);
        out.push_back(tr("confirm.detail.new"));
        AppendFirstLines(out, new_s, 3);
    } else if (name == "run_command") {
        const std::string command = input.value("command", std::string());
        std::string shell;
        if (const auto it = input.find("shell");
            it != input.end() && it->is_string() && !it->get<std::string>().empty()) {
            shell = it->get<std::string>();
        } else if (!effective_shell_override.empty()) {
            shell = std::string{effective_shell_override};
        } else {
            shell = lubancode::tools::EffectiveRunCommandShell(input);
        }

        // 用空命令套出标签半边再剥尾冒号,避免 shell(如未校验的异常盘符串)
        // 或 command 前导空白被冒号切列误伤。
        std::string cmd_key = TrimAsciiSpaces(trf("confirm.detail.command", shell, std::string()));
        if (!cmd_key.empty() && cmd_key.back() == ':') {
            cmd_key.pop_back();
            cmd_key = TrimAsciiSpaces(cmd_key);
        }

        std::vector<lubancode::cli::frame::Field> fields;
        fields.push_back(lubancode::cli::frame::Field{std::move(cmd_key), command});
        const std::string cwd = input.value("cwd", std::string());
        if (!cwd.empty()) {
            fields.push_back(sentence_field(trf("confirm.detail.workdir", cwd)));
        }
        if (input.value("run_in_background", false)) {
            // 后台提示整句含括号与句内冒号("(后台运行:spawn...)"),整句作为附注落
            // value 列,避免被按冒号劈成失配的左括号 key。
            fields.push_back(lubancode::cli::frame::Field{
                "", TrimAsciiSpaces(tr("confirm.detail.background")),
                lubancode::cli::frame::FieldAccent::Muted});
        }
        emit_fields(fields);
    } else {
        emit_fields({sentence_field(trf("confirm.detail.args", input.dump()))});
    }
    return out;
}

void ShowAutomaticToolDiff(ToolDisplay& display, const std::string& tool_use_id, const std::string& name,
                           const nlohmann::json& input) {
    // UI-C:自动放行(--yes/yolo/auto 档的文件工具/选过 a)先算统一
    // diff,存进条目;不再铺一块马上擦掉的临时预览,免得白滚视口、
    // 滚失 Running 锚点。工具完成后在原锚点一次画出留存 diff。
    // 管道模式 ShowDiffPreview 内部直接返回,输出照旧是稳定纯文本。
    // P2(收拢写者):显示动作经会话级 UI 调度提交——统一提交锁内落笔,
    // 与在飞的事件渲染互斥。槽未接(单发/单测)就地直走。
    const bool file_tool = name == "write_file" || name == "edit_file";
    if (file_tool) {
        RunUiSync([&] { display.ShowDiffPreview(tool_use_id, name, input, /*automatic=*/true); });
    }
}

bool AskToolConfirm(const ToolConfirmRequest& request) {
    // 单子字段别名:函数体与搬家前(turn_runner.cpp 的 ConfirmToolUse 问话
    // 半边)一字不差,除两处 P2(收拢写者)的纪律:
    //   1. 开屏前先排干会话级 UI 调度的余量(RunUiSync 空体)——此前提交
    //      的事件画完再开菜单,补上旧路 DispatchInline 自带的"画前排干";
    //   2. 工具条目的显示态迁移(待确认/擦除)经 RunUiSync 提交,统一
    //      提交锁内落笔;菜单问话本身不动锁——键盘交互期间不持有任何
    //      状态锁/终端锁(单子 §五)。
    const std::string& tool_use_id = request.tool_use_id;
    const std::string& name = request.name;
    const nlohmann::json& input = request.input;
    const bool auto_confirm = request.auto_confirm;
    std::set<std::string>& always_allowed_tools = *request.always_allowed;
    const Theme& theme = *request.theme;
    ToolDisplay& display = *request.display;
    const std::function<void(bool asked, bool allowed)>& approval_observer = request.approval_observer;
    const bool file_tool = name == "write_file" || name == "edit_file";

    RunUiSync([] {});  // 画前排干:菜单开屏时此前的事件已落笔

    // UI-B:真的要问了——条目先改成"待确认"态(黄灯 + 待确认),确认块
    // (参数详情 + [y/a/N] 提示)跟在条目下面;答完确认块整个擦掉,
    // 拒绝则条目原地改灰 Cancelled,允许则改回 Running 等终态。
    // UI-C:edit_file/write_file 在真控制台下,参数详情换成统一 diff
    // 预览(路径 + 行级 diff,- 红底 + 绿底),answered 后随确认块一起擦;
    // 管道模式沿用老的参数摘要,不打 diff。
    //
    // v0.22.5 修复:确认交互落笔前必须先把流式脚注框挂起——不挂起的话
    // 有两条真机实测过的病:1) 详情文字盖写在框的横线上,行尾旧字符不
    // 清、横线残留;2) [y/a/N] 提示打出来之后,被 footer 心跳线程那
    // 条 400ms 一次的 ticker(不管是不是在等确认都无条件重画脚注框)盖
    // 没了,屏上只剩流式期的输入框。用 RAII 作用域,一次性盖住
    // PrintConfirmDetails/ShowDiffPreview 两条路径 + 后面的 ReadLine +
    // 下面 "chose_always" 那次追加确认,答完(或提前 return)自动摘挂起
    // ——详见 cli/console_input.hpp StreamFooterSuspendScope 注释。
    // ("ask_user 被子代理状态遮挡"一单起,这枚作用域同时收走子代理
    // 状态块、挂起 ticker、让监听线程交出读权——确认菜单与 ask_user
    // 菜单同一套屏面所有权,不另开第二条路。)
    const lubancode::cli::StreamFooterSuspendScope footer_suspend;
    // P2:条目转"待确认"态是显示迁移,提交进调度;diff 预览同款。问话
    //(ReadChoiceMenu)留在本线程——读键不能在 UI 线程/持锁进行。
    int pending_idx = -1;
    RunUiSync([&] {
        pending_idx = display.OnConfirmRequest(tool_use_id);
        if (file_tool && display.is_console) {
            display.ShowDiffPreview(tool_use_id, name, input, /*automatic=*/false);
        } else {
            const int width = display.is_console ? lubancode::cli::DetectConsoleWidth().value_or(80) : 0;
            const std::vector<std::string> detail_lines =
                FormatToolConfirmDetails(name, input, theme, width);
            const lubancode::cli::StreamFooterPaintScope footer_paint(display.is_console);
            if (display.is_console && !detail_lines.empty()) {
                // 详情框折行后可能占多行,同 ShowDiffPreview 一样按实高+菜单余量
                // 预留底部空间,避免打印期间自然滚屏让待确认条目的绝对锚点失准。
                display.painter.ReserveRows(
                    static_cast<int>(detail_lines.size()) + kConfirmMenuReserveRows);
            }
            std::lock_guard<std::mutex> lock(lubancode::cli::StdoutWriteMutex());
            for (const std::string& line : detail_lines) {
                TermOut() << line << "\n";
            }
            TermOut().flush();
        }
    });
    // 审批悬起旁听(loop 单遗留:WaitingPermission 真接线):真要问用户了,
    // 先报 asked;答完在收尾处报 answered。装配层拿它推 scheduler 的
    // WaitingPermission 账(等审批不烧 iteration,悬起期间后续拍 coalesce)。
    if (approval_observer) {
        approval_observer(/*asked=*/true, /*allowed=*/false);
    }
    // M10:esc_rejects=true——按 Esc 直接返回 nullopt,走到下面拒绝
    // 分支,不留在输入行里继续等。
    bool allowed = false;
    bool chose_always = false;
    const bool interactive_menu =
        lubancode::platform::StdinIsInteractive() && lubancode::platform::ProbeStdoutConsole().is_console;
    if (interactive_menu) {
        // 方向键选择:本次允许 / 本会话总允许 / 拒绝。默认高亮"拒绝"
        //(安全,等同原 [y/a/N] 回车=N)。Esc/Ctrl+C/EOF 也按拒绝。
        std::vector<lubancode::cli::ChoiceMenuItem> items = {
            {tr("confirm.opt.allow_once"), {}},
            {tr("confirm.opt.always"), {}},
            {tr("confirm.opt.deny"), {}},
        };
        lubancode::cli::ChoiceMenuOptions opts;
        opts.hint = tr("confirm.menu.hint");
        opts.initial_cursor = 2;  // 默认"拒绝"
        const auto selected = lubancode::cli::ReadChoiceMenu(items, opts, theme);
        if (selected.has_value() && !selected->selected_indices.empty()) {
            const std::size_t idx = selected->selected_indices.front();
            if (idx == 0) {
                allowed = true;
            } else if (idx == 1) {
                always_allowed_tools.insert(name);
                allowed = true;
                chose_always = true;
            }
        }
    } else {
        // 管道/非交互:沿用 [y/a/N] 读一行(自动化场景照旧)。
        const std::optional<std::string> answer = lubancode::cli::ReadLine(
            theme.confirm + tr("confirm.prompt") + theme.reset, theme,
            /*esc_rejects=*/true);
        if (answer.has_value()) {
            if (*answer == "a" || *answer == "A") {
                always_allowed_tools.insert(name);
                allowed = true;
                chose_always = true;
            } else {
                allowed = (*answer == "y" || *answer == "Y");
            }
        }
    }
    // P2:答完收画面(确认块擦除/条目终态)同款提交进调度。
    RunUiSync([&] { display.OnConfirmAnswered(pending_idx, allowed, tool_use_id); });
    // 审批悬起旁听:答完了(asked=false 那一枚),allowed 是裁定。
    if (approval_observer) {
        approval_observer(/*asked=*/false, allowed);
    }

    // 按 a 之后多问一句:也永久写进项目 settings.local.json?管道/--yes 下
    // 跳过(只进会话集合)——那些场景没法交互再问一遍。真控制台才追问。
    if (chose_always && display.is_console && !auto_confirm) {
        bool persist_yes = false;
        if (interactive_menu) {
            std::vector<lubancode::cli::ChoiceMenuItem> p_items = {
                {tr("confirm.persist.no"), {}},
                {tr("confirm.persist.yes"), {}},
            };
            lubancode::cli::ChoiceMenuOptions p_opts;
            p_opts.hint = tr("confirm.persist.menu.hint");
            p_opts.initial_cursor = 0;  // 默认"否"
            const auto p_sel = lubancode::cli::ReadChoiceMenu(p_items, p_opts, theme);
            persist_yes =
                p_sel.has_value() && !p_sel->selected_indices.empty() && p_sel->selected_indices.front() == 1;
        } else {
            const std::optional<std::string> persist = lubancode::cli::ReadLine(
                theme.confirm + tr("settings.local.persist_prompt") + theme.reset, theme,
                /*esc_rejects=*/true);
            persist_yes = persist.has_value() && (*persist == "y" || *persist == "Y");
        }
        if (persist_yes) {
            OnToolAllowedPersist(name);
        }
    }
    return allowed;
}

void OnToolAllowedPersist(const std::string& name) {
    const std::string cwd = lubancode::platform::CurrentDirUtf8();
    const auto written = lubancode::config::AddAllowedToolToSettingsLocal(cwd, name);
    std::lock_guard<std::mutex> lock(lubancode::cli::StdoutWriteMutex());
    if (written.has_value()) {
        TermOut() << trf("settings.local.persisted", name) << "\n";
        // 首次落地 settings.local.json 时,顺带保证 .gitignore 挡住它
        // (追加了/已挡住/教用户手动加,都是一行反馈;空串 = 无需打)。
        const std::string gi = lubancode::config::EnsureGitignoreCoversSettingsLocal(cwd);
        if (!gi.empty()) {
            TermOut() << gi << "\n";
        }
    } else {
        TermOut() << trf("settings.local.persist_failed", written.error()) << "\n";
    }
}

}  // namespace lubancode::cli
