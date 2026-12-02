#include "cli/line_editor.hpp"

#include "approval_mode.hpp"

#include <algorithm>
#include <cctype>
#include <utility>

#include "cli/grapheme.hpp"
#include "cli/i18n.hpp"

namespace lubancode::cli {

namespace {

constexpr char32_t kPasteTokenBase = 0xF0000;

// @ 提及词元的终点标点(与 cli/mention_menu.cpp 的 IsMentionBoundary 同一
// 口径,路径里不会出现的逗号顿号闭括号这批;'.' 不算——路径自己带点)。
bool MentionBoundaryChar(char32_t c) {
    switch (c) {
        case U',':
        case U';':
        case U':':
        case U'!':
        case U'?':
        case U')':
        case U']':
        case U'}':
        case U'"':
        case U'\'':
        case U'，':
        case U'、':
        case U'；':
        case U'。':
        case U'：':
        case U'！':
        case U'？':
        case U'）':
        case U'】':
        case U'》':
        case U'」':
            return true;
        default:
            return false;
    }
}

// 手写 UTF-8 -> UTF-32 解码已升为公开函数 Utf8ToUtf32(0.28.x 取回排队
// 消息装回编辑 buffer 也要用),本体搬去下面的公开区;非法起始字节、序列
// 被截断、续字节不是 10xxxxxx 一律跳过一个字节继续——这是给自己代码拼
// 出来的字符串用的,不是校验外部不可信输入的严格解码器。

std::u32string CurrentWord(const std::u32string& line) {
    const std::size_t space_pos = line.find(U' ');
    return space_pos == std::u32string::npos ? line : line.substr(0, space_pos);
}

// UI-A:多行 composer 的拼接/拆分。历史条目、draft、RenderState::line 都用
// "多行拼 '\n'"这一种存法,拆装只在这两个函数里做,不散落各处。
std::u32string JoinLines(const std::vector<std::u32string>& lines) {
    std::u32string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) {
            out.push_back(U'\n');
        }
        out += lines[i];
    }
    return out;
}

std::vector<std::u32string> SplitJoined(const std::u32string& joined) {
    std::vector<std::u32string> out(1);
    for (char32_t c : joined) {
        if (c == U'\n') {
            out.emplace_back();
        } else {
            out.back().push_back(c);
        }
    }
    return out;
}

// "空 composer(全空白)不发送"里的"全空白":空格、Tab、全角空格、回车
// 换行都算。别的不猜——判得太宽反而会把用户真想发的内容拦下来。
bool AllWhitespace(const std::u32string& text) {
    for (char32_t c : text) {
        if (c != U' ' && c != U'\t' && c != U'　' && c != U'\n' && c != U'\r') {
            return false;
        }
    }
    return true;
}

std::u32string AsciiToU32(const std::string& text) {
    std::u32string out;
    out.reserve(text.size());
    for (char c : text) {
        out.push_back(static_cast<char32_t>(static_cast<unsigned char>(c)));
    }
    return out;
}

// 只用来比较 ASCII 命令名(/help、/model……),忽略大小写——跟
// ParseSlashCommand 的大小写不敏感规则保持一致。
std::string ToLowerAscii(std::string text) {
    for (char& c : text) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

std::string LongestCommonPrefix(const std::vector<std::string>& items) {
    if (items.empty()) {
        return {};
    }
    std::string prefix = items.front();
    for (const auto& item : items) {
        std::size_t i = 0;
        const std::size_t max_len = std::min(prefix.size(), item.size());
        while (i < max_len && prefix[i] == item[i]) {
            ++i;
        }
        prefix.resize(i);
        if (prefix.empty()) {
            break;
        }
    }
    return prefix;
}

}  // namespace

ConfirmMode NextConfirmMode(ConfirmMode mode) {
    switch (mode) {
        case ConfirmMode::Confirm:
            return ConfirmMode::AcceptEdits;
        case ConfirmMode::AcceptEdits:
            return ConfirmMode::Yolo;
        case ConfirmMode::Yolo:
            return ConfirmMode::Auto;
        case ConfirmMode::Auto:
            return ConfirmMode::DontAsk;
        case ConfirmMode::DontAsk:
            return ConfirmMode::Confirm;
    }
    return ConfirmMode::Confirm;
}

// 具名桥(收口审计单 P1):逐档 switch,不认声明序,枚举间 static_cast 禁绝。
ApprovalMode ToApprovalMode(ConfirmMode mode) {
    switch (mode) {
        case ConfirmMode::Confirm:
            return ApprovalMode::Default;
        case ConfirmMode::AcceptEdits:
            return ApprovalMode::AcceptEdits;
        case ConfirmMode::Yolo:
            return ApprovalMode::Yolo;
        case ConfirmMode::Auto:
            return ApprovalMode::Auto;
        case ConfirmMode::DontAsk:
            return ApprovalMode::DontAsk;
    }
    return ApprovalMode::Default;
}

ConfirmMode ToConfirmMode(ApprovalMode mode) {
    switch (mode) {
        case ApprovalMode::Default:
            return ConfirmMode::Confirm;
        case ApprovalMode::AcceptEdits:
            return ConfirmMode::AcceptEdits;
        case ApprovalMode::Yolo:
            return ConfirmMode::Yolo;
        case ApprovalMode::Auto:
            return ConfirmMode::Auto;
        case ApprovalMode::DontAsk:
            return ConfirmMode::DontAsk;
    }
    return ConfirmMode::Confirm;
}

const char* ConfirmModeMachineName(ConfirmMode mode) {
    return ApprovalModeMachineName(ToApprovalMode(mode));
}

std::optional<ConfirmMode> ParseConfirmMode(std::string_view value) {
    const auto parsed = ParseApprovalMode(value);
    if (!parsed.has_value()) return std::nullopt;
    return ToConfirmMode(*parsed);
}

ModePresentation PresentApprovalMode(ConfirmMode mode) {
    ModePresentation out;
    out.current_label = ConfirmModeLabel(mode);
    out.next_label = ConfirmModeLabel(NextConfirmMode(mode));
    out.machine_name = ConfirmModeMachineName(mode);
    switch (mode) {
        case ConfirmMode::Confirm:
            out.notice = tr("mode.notice.default");
            out.color_role = ModeColorRole::Default;
            break;
        case ConfirmMode::AcceptEdits:
            out.notice = tr("mode.notice.accept_edits");
            out.color_role = ModeColorRole::AcceptEdits;
            break;
        case ConfirmMode::Yolo:
            out.notice = tr("mode.notice.yolo");
            out.color_role = ModeColorRole::Yolo;
            break;
        case ConfirmMode::Auto:
            out.notice = tr("mode.notice.auto");
            out.color_role = ModeColorRole::Auto;
            break;
        case ConfirmMode::DontAsk:
            out.notice = tr("mode.notice.dont_ask");
            out.color_role = ModeColorRole::DontAsk;
            break;
    }
    return out;
}

std::string ConfirmModeLabel(ConfirmMode mode) {
    switch (mode) {
        case ConfirmMode::Confirm: return tr("mode.default");
        case ConfirmMode::AcceptEdits: return tr("mode.accept_edits");
        case ConfirmMode::Yolo: return tr("mode.yolo");
        case ConfirmMode::Auto: return tr("mode.auto");
        case ConfirmMode::DontAsk: return tr("mode.dont_ask");
    }
    return tr("mode.default");
}

void ModeNoticeState::Show(ConfirmMode mode, Clock::time_point now) {
    std::lock_guard<std::mutex> lock(mutex_);
    mode_ = mode;
    expires_at_ = now + kDuration;
}

std::optional<ConfirmMode> ModeNoticeState::VisibleMode(Clock::time_point now) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!mode_.has_value() || now >= expires_at_) return std::nullopt;
    return mode_;
}

void ModeNoticeState::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    mode_.reset();
    expires_at_ = {};
}

const char* ApprovalModeSourceName(ApprovalModeSource source) {
    switch (source) {
        case ApprovalModeSource::Cli: return "cli";
        case ApprovalModeSource::Env: return "env";
        case ApprovalModeSource::Project: return "project";
        case ApprovalModeSource::Builtin: return "builtin";
    }
    return "builtin";
}

namespace {

// 一枚来源值的裁决:合法给档,旧 confirm 别名给 default + 弃用提示,
// 认不得的给 default + 无效警告。谁配的由 label 说(source_desc 进人话,
// 如 "LUBANCODE_CONFIRM_MODE" / "permissions.default_confirm_mode")。
bool ResolveSourceValue(const std::string& value, const std::string& source_desc, ConfirmMode& into,
                        std::vector<std::string>* warnings) {
    const std::string original = value;
    if (const auto parsed = ParseConfirmMode(original)) {
        if (original == "confirm") {
            // 旧 confirm 别名:按 default 收,弃用要叫一声(单子 §七:
            // 至少跨两个 minor 版本兼容,读侧提示,写侧只写新值)。
            into = ConfirmMode::Confirm;
            if (warnings != nullptr) {
                warnings->push_back(trf("mode.start.deprecated_alias", source_desc));
            }
            return true;
        }
        into = *parsed;
        return true;
    }
    into = ConfirmMode::Confirm;
    if (warnings != nullptr) {
        warnings->push_back(trf("mode.start.invalid_value", source_desc, original));
    }
    return false;
}

}  // namespace

ApprovalModeStart ResolveApprovalModeStart(bool cli_yes, const std::optional<std::string>& env_value,
                                           const std::optional<std::string>& project_value,
                                           std::vector<std::string>* warnings) {
    ApprovalModeStart start;
    if (cli_yes) {
        // --yes 始终压到 YOLO(单子 §四:显式全放,优先级照旧)。
        start.mode = ConfirmMode::Yolo;
        start.source = ApprovalModeSource::Cli;
        start.raw_value = "--yes";
        return start;
    }
    if (env_value.has_value()) {
        // 设了就算数(空串按"值无效"裁决:回 default + 警告),继续压过
        // project——与 0.26.x 起手解析的旧语义一字不差。
        ResolveSourceValue(*env_value, "LUBANCODE_CONFIRM_MODE", start.mode, warnings);
        start.source = ApprovalModeSource::Env;
        start.raw_value = *env_value;
        return start;
    }
    if (project_value.has_value()) {
        ResolveSourceValue(*project_value, "permissions.default_confirm_mode", start.mode, warnings);
        start.source = ApprovalModeSource::Project;
        start.raw_value = *project_value;
        return start;
    }
    start.mode = ConfirmMode::Confirm;
    start.source = ApprovalModeSource::Builtin;
    start.raw_value.clear();
    return start;
}

const ApprovalModeStart& ApprovalModeStartSlot() {
    static ApprovalModeStart start;
    return start;
}

void SetApprovalModeStart(ApprovalModeStart start) {
    // 启动主线程写一次,此后 /config、/doctor 只读——与 ModeNoticeSlot 同款
    // 会话级静态槽的纪律。
    const_cast<ApprovalModeStart&>(ApprovalModeStartSlot()) = std::move(start);
}

std::string ApprovalModeStartSourceText(const ApprovalModeStart& start) {
    switch (start.source) {
        case ApprovalModeSource::Cli:
            return tr("mode.start.source_cli");
        case ApprovalModeSource::Env:
            return trf("mode.start.source_env", start.raw_value);
        case ApprovalModeSource::Project:
            return trf("mode.start.source_project", start.raw_value);
        case ApprovalModeSource::Builtin:
            return tr("mode.start.source_builtin");
    }
    return tr("mode.start.source_builtin");
}

int CharDisplayWidth(char32_t cp) {
    // 0.3x(Unicode emoji 治理单 P1):宽度口径迁去 grapheme.cpp 的共享
    // 表(内嵌 Unicode 15.1),签名与老语义兼容——单码点的孤立占位宽。
    // 注意组合附标/ZWJ/VS16/肤色现在计零宽;字素簇整簇列宽(旗帜配对、
    // keycap、VS16 升宽)必须经 DisplayWidth/ClusterDisplayWidth,不能
    // 拿本函数逐码点自算。
    return GraphemeCodepointWidth(cp);
}

std::size_t DisplayWidth(const std::u32string& text) {
    // 按扩展字素簇分段计宽:ZWJ 序列、肤色修饰、组合附标都并进所属簇,
    // 👩‍💻 记 2 列而不是 5 列。这是"编辑/布局/量宽共用一把尺"的入口。
    std::size_t width = 0;
    for (const GraphemeCluster& cluster : SplitGraphemes(text)) {
        width += static_cast<std::size_t>(cluster.width);
    }
    return width;
}

std::string Utf32ToUtf8(const std::u32string& text) {
    std::string out;
    out.reserve(text.size() * 3);
    for (char32_t cp : text) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

std::u32string Utf8ToUtf32(const std::string& text) {
    std::u32string out;
    std::size_t i = 0;
    const std::size_t n = text.size();
    while (i < n) {
        const unsigned char c0 = static_cast<unsigned char>(text[i]);
        char32_t cp = 0;
        std::size_t extra = 0;
        if (c0 < 0x80) {
            cp = c0;
        } else if ((c0 & 0xE0) == 0xC0) {
            cp = c0 & 0x1F;
            extra = 1;
        } else if ((c0 & 0xF0) == 0xE0) {
            cp = c0 & 0x0F;
            extra = 2;
        } else if ((c0 & 0xF8) == 0xF0) {
            cp = c0 & 0x07;
            extra = 3;
        } else {
            ++i;  // 非法首字节,跳过一个
            continue;
        }
        bool ok = true;
        for (std::size_t k = 0; k < extra; ++k) {
            if (i + 1 + k >= n) {
                ok = false;
                break;
            }
            const unsigned char ck = static_cast<unsigned char>(text[i + 1 + k]);
            if ((ck & 0xC0) != 0x80) {
                ok = false;
                break;
            }
            cp = (cp << 6) | (ck & 0x3F);
        }
        if (!ok) {
            ++i;
            continue;
        }
        out.push_back(cp);
        i += extra + 1;
    }
    return out;
}

std::u32string TruncateToDisplayWidth(const std::u32string& text, int max_width) {
    if (max_width <= 0) {
        return {};
    }
    std::u32string out;
    int width = 0;
    // 按字素簇取舍:下一个簇会超宽就整簇不要——组合附标、ZWJ、肤色永远
    // 跟着基础字一起进出,不会在 👩‍💻 中间下刀、也不留孤儿 ZWJ 在尾巴。
    for (const GraphemeCluster& cluster : SplitGraphemes(text)) {
        if (width + cluster.width > max_width) {
            break;
        }
        out.append(text, cluster.begin, cluster.end - cluster.begin);
        width += cluster.width;
    }
    return out;
}

std::string TruncateUtf8ToDisplayWidth(const std::string& utf8, int max_width) {
    return Utf32ToUtf8(TruncateToDisplayWidth(Utf8ToUtf32(utf8), max_width));
}

std::vector<std::u32string> WrapToDisplayWidth(const std::u32string& text, int max_width) {
    std::vector<std::u32string> lines;
    if (max_width <= 0) {
        return lines;
    }
    std::u32string cur;
    int width = 0;
    const auto flush = [&] {
        lines.push_back(cur);
        cur.clear();
        width = 0;
    };
    // 按字素簇累加:软换行不拆簇(附标/ZWJ/肤色跟基础字同行);恰满一行
    // 之后的零宽附标照样收进当前行,不会被挤到下一行拆开。每簇至少一个
    // 码点,循环必前进(零宽簇不会让行无限吞)。
    for (const GraphemeCluster& cluster : SplitGraphemes(text)) {
        if (text[cluster.begin] == U'\n') {
            flush();  // 显式换行:原样尊重,断开一行('\n' 自成一簇)
            continue;
        }
        if (width + cluster.width > max_width && !cur.empty()) {
            flush();
        }
        cur.append(text, cluster.begin, cluster.end - cluster.begin);
        width += cluster.width;
    }
    if (!cur.empty()) {
        flush();
    }
    return lines;
}

std::vector<std::string> WrapUtf8ToDisplayWidth(const std::string& utf8, int max_width) {
    const std::vector<std::u32string> wrapped = WrapToDisplayWidth(Utf8ToUtf32(utf8), max_width);
    std::vector<std::string> out;
    out.reserve(wrapped.size());
    for (const std::u32string& line : wrapped) {
        out.push_back(Utf32ToUtf8(line));
    }
    return out;
}

std::vector<std::string> WrapUtf8ToDisplayWidthCapped(const std::string& utf8, int max_width,
                                                      int max_lines) {
    std::vector<std::string> lines = WrapUtf8ToDisplayWidth(utf8, max_width);
    if (lines.empty()) {
        lines.emplace_back();  // 空文本也占一行,别让面板的问话区缩没
    }
    if (max_lines < 1) {
        max_lines = 1;
    }
    if (static_cast<int>(lines.size()) <= max_lines) {
        return lines;
    }
    lines.resize(static_cast<std::size_t>(max_lines));
    // 末行截短时先给省略号标记留足宽度,标记拼上去必在行内
    const std::string marker = " …";
    const int marker_width = static_cast<int>(DisplayWidthUtf8(marker));
    lines.back() = TruncateUtf8ToDisplayWidth(lines.back(), max_width - marker_width) + marker;
    return lines;
}

std::size_t DisplayWidthUtf8(const std::string& utf8) { return DisplayWidth(Utf8ToUtf32(utf8)); }

EditLineWindow ComputeEditLineWindow(const std::u32string& line, std::size_t cursor, int content_width) {
    if (content_width <= 0) {
        return EditLineWindow{};
    }
    const std::size_t safe_cursor = std::min(cursor, line.size());
    const std::size_t cursor_col = DisplayWidth(line.substr(0, safe_cursor));
    const std::size_t total_width = DisplayWidth(line);
    const std::size_t cw = static_cast<std::size_t>(content_width);
    if (total_width <= cw) {
        return EditLineWindow{line, cursor_col};
    }

    // 整行放不下:窗口起点尽量让光标落在中间,不越过 [0, total_width - cw]。
    std::size_t desired_start = cursor_col > cw / 2 ? cursor_col - cw / 2 : 0;
    const std::size_t max_start = total_width - cw;
    if (desired_start > max_start) {
        desired_start = max_start;
    }

    // 把"窗口起点该在第几列"换算成"该从第几个码点开始"——按字素簇推进,
    // 不砍在宽字/组合序列中间(起点落在簇内会看到半个 emoji)。
    std::size_t start_index = 0;
    std::size_t start_col = 0;
    for (const GraphemeCluster& cluster : SplitGraphemes(line)) {
        const std::size_t w = static_cast<std::size_t>(cluster.width);
        if (start_col + w > desired_start) {
            break;
        }
        start_col += w;
        start_index = cluster.end;
    }

    EditLineWindow window;
    window.text = TruncateToDisplayWidth(line.substr(start_index), content_width);
    window.cursor_display_col = cursor_col >= start_col ? cursor_col - start_col : 0;
    // 保险:极端取舍下(比如窗口起点因为宽字符对齐往前挪了一列)光标列可能
    // 比窗口文本本身的显示宽度还宽一点点,夹到窗口末尾,不越界。
    const std::size_t window_width = DisplayWidth(window.text);
    if (window.cursor_display_col > window_width) {
        window.cursor_display_col = window_width;
    }
    return window;
}

LineEditorCore::LineEditorCore(std::vector<CompletionCandidate> slash_candidates,
                                std::vector<SlashSubcommandGroup> subcommand_candidates)
    : slash_candidates_(std::move(slash_candidates)),
      subcommand_candidates_(std::move(subcommand_candidates)) {}

void LineEditorCore::SetSlashCandidates(std::vector<CompletionCandidate> slash_candidates) {
    slash_candidates_ = std::move(slash_candidates);
    tab_cycle_.reset();
    menu_selection_.reset();
}

void LineEditorCore::SetSlashSubcommandCandidates(std::vector<SlashSubcommandGroup> subcommand_candidates) {
    subcommand_candidates_ = std::move(subcommand_candidates);
    // tab_cycle_ 可能存着指向旧 subcommand_candidates_ 元素的 group 指针,
    // 换了底下的 vector 就该失效——清掉,跟 SetSlashCandidates 一个道理。
    tab_cycle_.reset();
    menu_selection_.reset();
}

void LineEditorCore::BeginLine(bool composer) {
    composer_ = composer;
    ClearBuffer();
    tab_cycle_.reset();
    menu_selection_.reset();
    focus_mode_ = false;  // 焦点态不跨读取——新一次 ReadLine 从编辑态起步
    ResetHistoryBrowsing();
}

void LineEditorCore::ResetHistoryBrowsing() {
    history_index_.reset();
    draft_.clear();
}

void LineEditorCore::ClearBuffer() {
    lines_.assign(1, std::u32string());
    row_ = 0;
    col_ = 0;
    pasted_contents_.clear();
    paste_run_.reset();
}

void LineEditorCore::LoadJoined(const std::u32string& joined) {
    paste_run_.reset();
    lines_ = SplitJoined(joined);
    row_ = lines_.size() - 1;
    col_ = lines_[row_].size();
}

void LineEditorCore::LoadText(const std::u32string& joined) {
    LoadJoined(joined);
    tab_cycle_.reset();
    menu_selection_.reset();
    ResetHistoryBrowsing();
}

void LineEditorCore::LoadTextWithCursor(const std::u32string& joined, std::size_t cursor) {
    LoadJoined(joined);
    tab_cycle_.reset();
    menu_selection_.reset();
    ResetHistoryBrowsing();
    if (cursor > joined.size()) {
        cursor = joined.size();  // 末尾(行数-1 的行尾)已是缺省,钳界即可
        return;
    }
    // 拼接串下标 -> (row, col):逐行走,越过一行要跨过它 + 换行符。
    std::size_t row = 0;
    std::size_t col = cursor;
    for (; row + 1 < lines_.size(); ++row) {
        const std::size_t step = lines_[row].size() + 1;  // 行内容 + '\n'
        if (col < step) {
            break;
        }
        col -= step;
    }
    if (row >= lines_.size()) {
        row = lines_.size() - 1;
    }
    row_ = row;
    col_ = (std::min)(col, lines_[row_].size());
}

LineEditorCore::DraftSnapshot LineEditorCore::ExportDraft() const {
    const RenderState render = CurrentRenderState();
    if (render.line.empty()) {
        return DraftSnapshot{};
    }
    DraftSnapshot out;
    out.text = Utf32ToUtf8(render.line);
    out.cursor_chars = static_cast<int>(render.cursor);
    if (!pasted_contents_.empty()) {
        out.raw_lines = lines_;
        out.raw_row = row_;
        out.raw_col = col_;
        out.pasted_contents = pasted_contents_;
    }
    return out;
}

void LineEditorCore::ImportDraft(const DraftSnapshot& draft) {
    composer_ = true;
    if (draft.text.empty()) {
        BeginLine(/*composer=*/true);
        return;
    }
    if (!draft.pasted_contents.empty() && !draft.raw_lines.empty()) {
        pasted_contents_ = draft.pasted_contents;
        paste_run_.reset();
        const std::string expanded_utf8 = Utf32ToUtf8(ExpandPasteTokens(JoinLines(draft.raw_lines)));
        if (expanded_utf8 == draft.text) {
            lines_ = draft.raw_lines;
            row_ = (std::min)(draft.raw_row, lines_.size() - 1);
            col_ = (std::min)(draft.raw_col, lines_[row_].size());
            tab_cycle_.reset();
            menu_selection_.reset();
            focus_mode_ = false;
            ResetHistoryBrowsing();
            return;
        }
        pasted_contents_.clear();
    }
    pasted_contents_.clear();
    paste_run_.reset();
    focus_mode_ = false;
    const std::u32string decoded = Utf8ToUtf32(draft.text);
    if (draft.cursor_chars >= 0) {
        LoadTextWithCursor(decoded, static_cast<std::size_t>(draft.cursor_chars));
    } else {
        LoadText(decoded);
    }
}

void LineEditorCore::InsertChar(char32_t ch) {
    lines_[row_].insert(col_, 1, ch);
    ++col_;
    ResetHistoryBrowsing();
}

void LineEditorCore::InsertPaste(const std::string& text, std::size_t replace_before) {
    if (replace_before > 0) {
        // ConPTY 已把 paste 首行逐字送进编辑器，直到回车才露出它是粘贴。
        // 这些字都在当前行、紧贴光标；先原位撤下，再换成完整附件 token。
        const std::size_t erase_count = std::min(replace_before, col_);
        lines_[row_].erase(col_ - erase_count, erase_count);
        col_ -= erase_count;
    }
    std::string normalized;
    normalized.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r') {
            if (i + 1 < text.size() && text[i + 1] == '\n') {
                continue;
            }
            normalized += '\n';
        } else {
            normalized += text[i];
        }
    }
    const std::u32string decoded = Utf8ToUtf32(normalized);
    if (decoded.empty()) {
        return;
    }

    if (paste_run_.has_value()) {
        PasteRunState& run = *paste_run_;
        run.content += decoded;
        pasted_contents_[run.token_index] = run.content;
        ResetHistoryBrowsing();
        return;
    }

    if (decoded.size() <= kLargePasteCharThreshold || pasted_contents_.size() >= 0xFFFE) {
        for (const char32_t c : decoded) {
            if (c == U'\n') {
                InsertNewLine();
            } else {
                InsertChar(c);
            }
        }
        return;
    }
    const char32_t token = kPasteTokenBase + static_cast<char32_t>(pasted_contents_.size());
    const std::size_t token_index = pasted_contents_.size();
    pasted_contents_.push_back(decoded);
    InsertChar(token);
    paste_run_ = PasteRunState{token_index, decoded};
}

std::u32string LineEditorCore::ExpandPasteTokens(const std::u32string& text) const {
    std::u32string out;
    for (const char32_t c : text) {
        const std::size_t index = c >= kPasteTokenBase ? static_cast<std::size_t>(c - kPasteTokenBase)
                                                       : pasted_contents_.size();
        if (index < pasted_contents_.size()) {
            out += pasted_contents_[index];
        } else {
            out += c;
        }
    }
    return out;
}

std::u32string LineEditorCore::DisplayPasteTokens(const std::u32string& text) const {
    std::u32string out;
    for (const char32_t c : text) {
        const std::size_t index = c >= kPasteTokenBase ? static_cast<std::size_t>(c - kPasteTokenBase)
                                                       : pasted_contents_.size();
        if (index < pasted_contents_.size()) {
            out += Utf8ToUtf32(trf("input.pasted_content", pasted_contents_[index].size()));
        } else {
            out += c;
        }
    }
    return out;
}

void LineEditorCore::InsertNewLine() {
    std::u32string rest = lines_[row_].substr(col_);
    lines_[row_].resize(col_);
    lines_.insert(lines_.begin() + static_cast<std::ptrdiff_t>(row_) + 1, std::move(rest));
    ++row_;
    col_ = 0;
    ResetHistoryBrowsing();
}

void LineEditorCore::DeleteBackward() {    if (col_ > 0) {
        // 0.30.x @ 提及词元整枚删:光标恰在词元尾(删一个字会留下半个词
        // 元)时整枚拿走;光标在词元中间(正改查询)仍是普通退格。词元
        // 由前向解析定位(与 mention_menu 同一套判定:'@' 在词首、后随
        // 非空白段;@<...> 形式闭角收口,内容允许空白)。
        const std::u32string& line = lines_[row_];
        for (std::size_t at = 0; at < col_; ++at) {
            if (line[at] != U'@' || (at > 0 && line[at - 1] != U' ' && line[at - 1] != U'\t')) {
                continue;  // 不在词首的 '@' 是正文
            }
            std::size_t end = at + 1;
            if (end < line.size() && line[end] == U'<') {
                const std::size_t close = line.find(U'>', end + 1);
                if (close != std::u32string::npos) {
                    end = close + 1;
                } else {
                    continue;  // 闭角没配上的还在编辑,不算完整词元
                }
            } else {
                // 词元终点与 mention_menu 的 IsMentionBoundary 同一套口径
                // (空白 + 逗号顿号这类路径里不会出现的标点),两边一起改。
                while (end < line.size() && line[end] != U' ' && line[end] != U'\t' &&
                       !MentionBoundaryChar(line[end])) {
                    ++end;
                }
            }
            if (end == col_) {
                lines_[row_].erase(at, end - at);
                col_ = at;
                ResetHistoryBrowsing();
                return;
            }
        }
        // 普通退格按整簇删(Unicode emoji 治理单 P1):光标前一簇整枚拿
        // 走——👨‍👩‍👧‍👦 一次退干净,组合重音 é 不会只删掉不可独立显示
        // 的重音留下裸 e。@ 词元整删在上面的前向扫描里,优先级更高。
        const std::size_t prev = PrevGraphemeBoundary(lines_[row_], col_);
        lines_[row_].erase(prev, col_ - prev);
        col_ = prev;
        ResetHistoryBrowsing();
        return;
    }
    if (row_ == 0) {
        return;  // 整个 composer 的开头,退无可退——跟单行时代行首退格一个样,什么都不发生
    }
    // 行首退格:把这一行整个并进上一行,光标落在缝合点上。
    col_ = lines_[row_ - 1].size();
    lines_[row_ - 1] += lines_[row_];
    lines_.erase(lines_.begin() + static_cast<std::ptrdiff_t>(row_));
    --row_;
    ResetHistoryBrowsing();
}

void LineEditorCore::MoveHistory(bool up) {
    if (up) {
        if (history_.empty()) {
            return;
        }
        if (!history_index_.has_value()) {
            draft_ = JoinLines(lines_);
            history_index_ = 0;
        } else if (*history_index_ + 1 < history_.size()) {
            ++(*history_index_);
        } else {
            return;  // 已经翻到最老的一条,到头了
        }
        LoadJoined(history_[history_.size() - 1 - *history_index_]);
    } else {
        if (!history_index_.has_value()) {
            return;  // 已经在底部,没什么好往下翻的
        }
        if (*history_index_ == 0) {
            LoadJoined(draft_);
            history_index_.reset();
        } else {
            --(*history_index_);
            LoadJoined(history_[history_.size() - 1 - *history_index_]);
        }
    }
}

std::vector<std::string> LineEditorCore::MatchingCandidateNames(const std::u32string& word) const {
    const std::string word_lower = ToLowerAscii(Utf32ToUtf8(word));
    std::vector<std::string> result;
    for (const auto& cand : slash_candidates_) {
        const std::string cand_lower = ToLowerAscii(cand.name);
        if (cand_lower.size() >= word_lower.size() && cand_lower.compare(0, word_lower.size(), word_lower) == 0) {
            result.push_back(cand.name);
        }
    }
    return result;
}

const SlashSubcommandGroup* LineEditorCore::FindSubcommandGroup(
    const std::u32string& command_word) const {
    const std::string lower = ToLowerAscii(Utf32ToUtf8(command_word));
    for (const auto& group : subcommand_candidates_) {
        if (group.command == lower) {
            return &group;
        }
    }
    return nullptr;
}

std::vector<std::string> LineEditorCore::MatchingSubcommandNames(const SlashSubcommandGroup& group,
                                                                    const std::u32string& word) const {
    const std::string word_lower = ToLowerAscii(Utf32ToUtf8(word));
    std::vector<std::string> result;
    for (const auto& sub : group.subcommands) {
        const std::string sub_lower = ToLowerAscii(sub.name);
        if (sub_lower.size() >= word_lower.size() && sub_lower.compare(0, word_lower.size(), word_lower) == 0) {
            result.push_back(sub.name);
        }
    }
    return result;
}

// 把 [prefix, 补全词, suffix] 三段拼回整行:prefix 是补全词前面原样保留
// 的部分(一级补全是空串;二级补全是"命令词 + 空格",比如 "/provider ");
// suffix 非空说明补全词后面本来就跟着别的内容(比如已经打的参数),原样
// 保留、不吞掉;suffix 是空的话,按"唯一匹配直接补全整词 + 空格"的规矩
// 自己补一个空格。光标落到整行末尾。
//
// 之所以不能像第一次按 Tab 那样现算词的边界:轮转到第二个候选往后,
// lines_[0] 已经被换成上一个候选的名字了,"当前词"早就不是用户最初敲的
// 那截前缀——prefix/suffix 得在第一次按 Tab、词边界还没被改写之前就存进
// TabCycleState 里,后面轮转直接复用这份存好的值。
void LineEditorCore::CompleteToCandidate(const std::u32string& prefix, const std::string& name,
                                          const std::u32string& suffix) {
    // 补全只在"composer 恰好一行"时触发(HandleTab 顶部拦掉了多行),这里
    // 直接操作 lines_[0] 就是操作整个 composer。
    const std::u32string name32 = AsciiToU32(name);
    lines_[0] = prefix + (suffix.empty() ? (name32 + U' ') : (name32 + suffix));
    col_ = lines_[0].size();
}

void LineEditorCore::HandleTab() {
    if (lines_.size() != 1) {
        return;  // UI-A:多行 composer 里 / 是正文不是命令,Tab 不补全
    }
    if (tab_cycle_.has_value()) {
        // 上一个按键就是 Tab(其余任何按键都会清空 tab_cycle_,见 HandleKey),
        // 这次接着轮转到下一个候选。
        if (tab_cycle_->matches.size() > 1) {
            tab_cycle_->index = (tab_cycle_->index + 1) % static_cast<int>(tab_cycle_->matches.size());
            CompleteToCandidate(tab_cycle_->prefix, tab_cycle_->matches[static_cast<std::size_t>(tab_cycle_->index)],
                                 tab_cycle_->suffix);
        }
        return;
    }

    if (lines_[0].empty() || lines_[0].front() != U'/') {
        return;  // 不是 slash 命令,Tab 什么都不做
    }

    const std::u32string& line = lines_[0];
    const std::size_t first_space = line.find(U' ');

    if (first_space == std::u32string::npos || col_ <= first_space) {
        // 光标落在第一个词(命令词)里(或整行还没有空格):一级补全,逻辑
        // 不变——多级补全单只加二级分支,不改这条老路径。
        const std::u32string word = CurrentWord(line);
        if (col_ > word.size()) {
            return;  // 光标已经越过命令词、落在参数区了,不补全
        }
        const std::u32string suffix = line.substr(word.size());  // 词后面剩下的部分,原样保留

        const std::vector<std::string> matches = MatchingCandidateNames(word);
        if (matches.empty()) {
            return;
        }
        if (matches.size() == 1) {
            CompleteToCandidate(U"", matches[0], suffix);
            return;
        }

        const std::u32string lcp = AsciiToU32(LongestCommonPrefix(matches));
        if (lcp.size() > word.size()) {
            // 先补到公共前缀,先不进入轮转(index = -1);下次 Tab 再轮转。
            lines_[0] = lcp + suffix;
            col_ = lcp.size();
            tab_cycle_ = TabCycleState{matches, -1, suffix, U"", nullptr};
        } else {
            // 已经在公共前缀上了,没法再往前补,直接开始轮转第一个候选。
            tab_cycle_ = TabCycleState{matches, 0, suffix, U"", nullptr};
            CompleteToCandidate(U"", matches[0], suffix);
        }
        return;
    }

    // 光标落在第一个空格之后:命令词已经敲完,尝试二级(子命令)补全。
    // 命令词得在二级词表里登记过,否则维持老规矩——参数区不补全。
    const std::u32string command_word = line.substr(0, first_space);
    const SlashSubcommandGroup* group = FindSubcommandGroup(command_word);
    if (group == nullptr) {
        return;  // 这个命令没有二级词表(子命令词汇不在 cli 层,或压根没有子命令)
    }

    const std::size_t second_start = first_space + 1;
    const std::size_t second_space = line.find(U' ', second_start);
    const std::u32string second_word = second_space == std::u32string::npos
                                            ? line.substr(second_start)
                                            : line.substr(second_start, second_space - second_start);
    if (col_ > second_start + second_word.size()) {
        return;  // 光标已经越过子命令词、落进它自己的参数区了,不补全
    }
    const std::u32string suffix = line.substr(second_start + second_word.size());
    const std::u32string prefix = line.substr(0, second_start);

    const std::vector<std::string> matches = MatchingSubcommandNames(*group, second_word);
    if (matches.empty()) {
        return;
    }
    if (matches.size() == 1) {
        CompleteToCandidate(prefix, matches[0], suffix);
        return;
    }

    const std::u32string lcp = AsciiToU32(LongestCommonPrefix(matches));
    if (lcp.size() > second_word.size()) {
        lines_[0] = prefix + lcp + suffix;
        col_ = prefix.size() + lcp.size();
        tab_cycle_ = TabCycleState{matches, -1, suffix, prefix, group};
    } else {
        tab_cycle_ = TabCycleState{matches, 0, suffix, prefix, group};
        CompleteToCandidate(prefix, matches[0], suffix);
    }
}

RenderState LineEditorCore::BuildRenderState(bool submitted, bool cleared, bool eof_requested,
                                              bool mode_changed) const {
    RenderState state;
    state.lines.clear();
    state.lines.reserve(lines_.size());
    for (const std::u32string& line : lines_) {
        state.lines.push_back(DisplayPasteTokens(line));
    }
    state.cursor_row = row_;
    state.cursor_col = DisplayPasteTokens(lines_[row_].substr(0, col_)).size();
    state.line = ExpandPasteTokens(JoinLines(lines_));
    // 兼容字段 cursor:光标在拼接串里的码点位置——前面每行占"行长 + 1 个
    // '\n'",再加行内偏移。单行场景就是 col_,跟升级前一模一样。
    std::size_t joined_cursor = ExpandPasteTokens(lines_[row_].substr(0, col_)).size();
    for (std::size_t i = 0; i < row_; ++i) {
        joined_cursor += ExpandPasteTokens(lines_[i]).size() + 1;
    }
    state.cursor = joined_cursor;
    state.cursor_display_col = DisplayWidth(DisplayPasteTokens(lines_[row_].substr(0, col_)));
    state.submitted = submitted;
    state.cleared = cleared;
    state.eof_requested = eof_requested;
    state.mode_changed = mode_changed;
    state.mode = confirm_mode_;
    state.focus_active = focus_mode_;

    // UI-A:提示区只在"composer 恰好一行、且以 / 开头"时出现;多行时 / 是
    // 正文,不当命令,不出提示。
    if (lines_.size() == 1 && !lines_[0].empty() && lines_[0].front() == U'/') {
        // 菜单选择态(0.16.0 ↓↑ 直选)优先:候选名单和选中下标用进入菜单
        // 那一刻存下的那份。其次是正在轮转的 Tab 会话(tab_cycle_ 有值),
        // 同样不能拿当前行现算——轮转途中 line_ 已经被换成候选名本身,重新
        // 按 CurrentWord(line_) 去匹配只会匹配出它自己一个,候选名单会跟着
        // "塌缩成一个",连带选中标记也没地方标。
        std::vector<std::string> matches;
        int selected_index = -1;
        const SlashSubcommandGroup* hint_group = nullptr;  // 非空 = 描述改查这张二级词表
        if (menu_selection_.has_value()) {
            matches = menu_selection_->matches;
            selected_index = menu_selection_->index;
        } else if (tab_cycle_.has_value()) {
            matches = tab_cycle_->matches;
            selected_index = tab_cycle_->index;
            hint_group = tab_cycle_->group;
        } else {
            const std::size_t space = lines_[0].find(U' ');
            if (space == std::u32string::npos) {
                // 还在敲命令词(整行没空格):按前缀现算候选。
                matches = MatchingCandidateNames(lines_[0]);
            } else {
                // 命令词已敲完(词后跟着空格):先看这个命令有没有登记二级
                // 词表——有就当成"多级 / 的下一级"接着处理(还在敲子命令词
                // 就按前缀现算候选;子命令词也敲完了就整词匹配、留它自己的
                // 单行提示,跟一级"命令词敲完"是同一个道理)。没有二级词表
                // 的命令走老路径:取第一个词做大小写不敏感的整词匹配,命中
                // 就把该命令的单行提示留在下面。Tab 唯一命中会把行补成
                // "/record ",用户自己敲空格也进参数区——这时候把提示整个
                // 收走,命令怎么用就没人提醒了(此前只能退格删掉空格再看
                // 一眼);描述本身带用法("/copy plain 复制纯文本"),留一行
                // 正合适。多义前缀("/c x")认不出是哪条命令,照旧收起。
                // 轮转/菜单态各有进入那一刻存好的名单,不走这道门,选中
                // 标记照常跟随。
                const std::u32string command_word = lines_[0].substr(0, space);
                const SlashSubcommandGroup* group = FindSubcommandGroup(command_word);
                if (group != nullptr) {
                    const std::size_t second_start = space + 1;
                    const std::size_t second_space = lines_[0].find(U' ', second_start);
                    if (second_space == std::u32string::npos) {
                        // 还在敲子命令词:按前缀现算二级候选。
                        const std::u32string word1 = lines_[0].substr(second_start);
                        matches = MatchingSubcommandNames(*group, word1);
                        hint_group = group;
                    } else {
                        // 子命令词已敲完(后面还有空格/参数):整词匹配,留它
                        // 自己的单行提示。
                        const std::string word1_lower = ToLowerAscii(
                            Utf32ToUtf8(lines_[0].substr(second_start, second_space - second_start)));
                        for (const auto& sub : group->subcommands) {
                            if (ToLowerAscii(sub.name) == word1_lower) {
                                matches.push_back(sub.name);
                                hint_group = group;
                                break;
                            }
                        }
                    }
                } else {
                    const std::string word =
                        ToLowerAscii(Utf32ToUtf8(command_word));
                    for (const auto& cand : slash_candidates_) {
                        if (ToLowerAscii(cand.name) == word) {
                            matches.push_back(cand.name);
                            break;
                        }
                    }
                }
            }
        }
        state.hint_lines = BuildHintLines(matches, selected_index, hint_group);
        state.selected_index = selected_index;
    }

    return state;
}

std::vector<std::string> LineEditorCore::BuildHintLines(const std::vector<std::string>& matches,
                                                          int selected_index,
                                                          const SlashSubcommandGroup* group) const {
    std::vector<std::string> lines;
    if (matches.empty()) {
        return lines;
    }
    constexpr std::size_t kMaxLines = 6;
    // 选中项落在前 6 个之外时,展示窗口往下挪到"选中项是窗口最后一行",
    // 保证 "> " 标记永远看得见(菜单选择态循环到第 7 个往后、Tab 轮转同理)。
    std::size_t begin = 0;
    if (selected_index >= static_cast<int>(kMaxLines)) {
        begin = static_cast<std::size_t>(selected_index) - kMaxLines + 1;
    }
    const std::size_t shown = std::min(matches.size() - begin, kMaxLines);
    for (std::size_t offset = 0; offset < shown; ++offset) {
        const std::size_t i = begin + offset;
        const std::string& name = matches[i];
        std::string description;
        // group 非空(二级补全):候选名(比如 "switch")不在一级候选表里,
        // 得从这张子命令词表里找描述;group 为空还是老路径查 slash_candidates_。
        if (group != nullptr) {
            for (const auto& sub : group->subcommands) {
                if (sub.name == name) {
                    description = sub.description;
                    break;
                }
            }
        } else {
            for (const auto& cand : slash_candidates_) {
                if (cand.name == name) {
                    description = cand.description;
                    break;
                }
            }
        }
        const bool selected = selected_index >= 0 && static_cast<std::size_t>(selected_index) == i;
        std::string line = selected ? "> " : "  ";
        line += name;
        line += "  ";
        line += description;
        lines.push_back(std::move(line));
    }
    if (matches.size() > kMaxLines) {
        lines.push_back(trf("ui.menu_more", matches.size()));
    }
    return lines;
}

RenderState LineEditorCore::CurrentRenderState() const {
    return BuildRenderState(false, false, false, false);
}

RenderState LineEditorCore::HandleKey(const KeyEvent& event) {
    // keymap 和弦守卫:带 Ctrl/Alt 修饰的 Char 不是正文(Ctrl+R/Ctrl+G/
    // Alt+V 这类),编辑器一律不插。正常路径下分发层(console_input)
    // 在喂编辑器之前就把这些键截走分派了;守卫是兜底——确认提示这类
    // 单行读取没有 keymap,直接喂编辑器,修饰键到这儿安静落下,不当
    // 正文混进答案里。
    if (event.kind == KeyKind::Char && (event.ctrl || event.alt)) {
        return BuildRenderState(false, false, false, false);
    }

    // UI-A:非 composer 模式(确认提示、/model 选择、向导……)不认"插换行"
    // 这回事,NewLine 直接当 Enter 处理——单行读取场景语义跟升级前一字不差
    // (以前终端层遇到 VK_RETURN 不看修饰键,Shift+Enter 本来就是提交)。
    KeyEvent effective = event;
    if (effective.kind == KeyKind::NewLine && !composer_) {
        effective.kind = KeyKind::Enter;
    }

    // 连续 Paste 才能并成同一枚附件。任一真实编辑键都会截断这趟粘贴，
    // 免得用户先粘一段、移动光标后再粘一段，却被隔空并回旧附件。
    if (effective.kind != KeyKind::Paste) {
        paste_run_.reset();
    }

    if (effective.kind != KeyKind::Tab) {
        tab_cycle_.reset();
    }

    // 0.17.0 键位矫正:焦点态是显式模式(空 composer 按 Tab 进入,见下面
    // Tab 分支)。态内 Tab=焦点往旧走、Shift+Tab=往新走(这时不切档——
    // 焦点态里两个键就是一对方向键);ESC/Enter 退出焦点态回编辑,不清行、
    // 不提交(composer 本来就是空的);Ctrl+O/Ctrl+E 不退出,落到下面原语义
    // 继续转发(焦点态里看全文正是 Ctrl+E 的本职);其余按键(打字、退格、
    // 上下左右……)先退出焦点态,再按各自原语义处理——打字直接落进
    // composer,不用先按一下 ESC。
    if (focus_mode_) {
        switch (effective.kind) {
            case KeyKind::Tab: {
                RenderState state = BuildRenderState(false, false, false, false);
                state.focus_move = 1;
                return state;
            }
            case KeyKind::ShiftTab: {
                RenderState state = BuildRenderState(false, false, false, false);
                state.focus_move = -1;
                return state;
            }
            case KeyKind::Esc:
            case KeyKind::Enter:
                focus_mode_ = false;
                return BuildRenderState(false, false, false, false);
            case KeyKind::CtrlO:
            case KeyKind::CtrlE:
                break;  // 保持焦点态,落到下面的原语义(转发请求)
            default:
                focus_mode_ = false;
                break;  // 退出焦点态,按键原语义继续走下面的 switch
        }
    }

    // 0.16.0 slash 候选菜单直选:菜单选择态优先于一切旧语义。↓/↑ 循环移动
    // 选中标记;Enter 把整行换成"选中候选名 + 进入时存下的参数尾巴"再走
    // 下面正常的 Enter 提交路;ESC 只退出选择态(不清行,跟空闲态 ESC 清
    // composer 是两码事);其余任何按键(打字、退格、Tab、左右键……)先退出
    // 选择态,再按各自原语义继续处理——打字/退格回普通编辑后,候选提示会
    // 随新前缀自动刷新(BuildRenderState 现算)。
    if (menu_selection_.has_value()) {
        const int count = static_cast<int>(menu_selection_->matches.size());
        switch (effective.kind) {
            case KeyKind::Down:
                menu_selection_->index = (menu_selection_->index + 1) % count;
                return BuildRenderState(false, false, false, false);
            case KeyKind::Up:
                menu_selection_->index = (menu_selection_->index + count - 1) % count;
                return BuildRenderState(false, false, false, false);
            case KeyKind::Esc:
                menu_selection_.reset();
                return BuildRenderState(false, false, false, false);
            case KeyKind::Enter: {
                // 采纳:整行替换成选中命令名,用户已敲的参数尾巴(suffix)
                // 原样接在后面,然后落进下面的 Enter 分支正常提交。
                const std::string& name =
                    menu_selection_->matches[static_cast<std::size_t>(menu_selection_->index)];
                lines_.assign(1, AsciiToU32(name) + menu_selection_->suffix);
                row_ = 0;
                col_ = lines_[0].size();
                menu_selection_.reset();
                break;  // 不 return,交给下面 switch 的 Enter 分支提交
            }
            default:
                menu_selection_.reset();
                break;  // 退出选择态,按键本身的原语义继续走下面的 switch
        }
    }

    switch (effective.kind) {
        case KeyKind::Char:
            InsertChar(effective.ch);
            break;
        case KeyKind::Paste:
            InsertPaste(effective.text, effective.replace_before);
            break;
        case KeyKind::NewLine:
            InsertNewLine();
            break;
        case KeyKind::Backspace:
            DeleteBackward();
            break;
        case KeyKind::Left:
            if (col_ > 0) {
                // 按整簇左移:光标从不在 👩‍💻 的七个码点中间停——一步跨
                // 完一个用户看见的字(Unicode emoji 治理单 P1)。
                col_ = PrevGraphemeBoundary(lines_[row_], col_);
            } else if (row_ > 0) {
                // 行首再按左:跨过行边界,落到上一行行尾。
                --row_;
                col_ = lines_[row_].size();
            }
            break;
        case KeyKind::Right:
            if (col_ < lines_[row_].size()) {
                col_ = NextGraphemeBoundary(lines_[row_], col_);
            } else if (row_ + 1 < lines_.size()) {
                // 行尾再按右:落到下一行行首。
                ++row_;
                col_ = 0;
            }
            break;
        case KeyKind::Home:
            col_ = 0;  // 当前行行首,不是整个 composer 开头
            break;
        case KeyKind::End:
            col_ = lines_[row_].size();  // 当前行行尾
            break;
        case KeyKind::Up:
            // UI-A 的取舍:光标不在第一行,就是行间移动;在第一行,才翻历史。
            // 单行 composer 恒在"第一行",跟升级前"上键=翻历史"完全一致;
            // 多行时规则统一("第一行再上=翻历史"),不用记"多行就翻不了
            // 历史"这种特例——翻走了 draft 也存着,Down 到底就回来,不丢字。
            if (row_ > 0) {
                --row_;
                col_ = std::min(col_, lines_[row_].size());
            } else {
                MoveHistory(true);
            }
            break;
        case KeyKind::Down:
            if (row_ + 1 < lines_.size()) {
                ++row_;
                col_ = std::min(col_, lines_[row_].size());
            } else if (menu_select_enabled_ && lines_.size() == 1 && !lines_[0].empty() &&
                       lines_[0].front() == U'/') {
                // 0.16.0:单行、以 / 开头、候选非空——↓ 进入菜单选择态,选中
                // 第一条。候选为空(比如 /zzz)不进菜单,↓ 保持翻历史的老
                // 语义;多行 composer 里 / 是正文,走不到这个分支(上面的
                // 行间移动先接住了)。
                const std::u32string word = CurrentWord(lines_[0]);
                std::vector<std::string> matches = MatchingCandidateNames(word);
                if (!matches.empty()) {
                    menu_selection_ = MenuSelectionState{std::move(matches), 0, lines_[0].substr(word.size())};
                } else {
                    MoveHistory(false);
                }
            } else {
                MoveHistory(false);
            }
            break;
        case KeyKind::Tab:
            // 0.17.0 键位矫正:composer 整个为空时,Tab 进入焦点态、顺带发
            // 一个"选最近条目"的焦点请求(focus_move=+1,应用层起手落在最近
            // 一条上);之后的移动全在上面的焦点态分支里。有内容时补全/轮转
            // 职责一字不变。
            if (composer_ && lines_.size() == 1 && lines_[0].empty()) {
                focus_mode_ = true;
                RenderState state = BuildRenderState(false, false, false, false);
                state.focus_move = 1;
                return state;
            }
            HandleTab();
            break;
        case KeyKind::ShiftTab:
            // 0.17.0 键位矫正:Shift+Tab 任何时候都是切确认档(跟常驻状态行
            // 的 "shift+tab 切换" 提示一致)——UI-D 曾把空 composer 的这一下
            // 划给焦点导航,害得切档要先打个字,改回来。焦点态内的
            // Shift+Tab(往新走)在上面的焦点态分支里,走不到这儿。
            confirm_mode_ = NextConfirmMode(confirm_mode_);
            return BuildRenderState(false, false, false, true);
        case KeyKind::Enter: {
            const std::u32string joined = JoinLines(lines_);
            const std::u32string expanded = ExpandPasteTokens(joined);
            if (composer_ && AllWhitespace(expanded)) {
                break;  // UI-A:空 composer(全空白)不发送,原地不动
            }
            if (!expanded.empty()) {
                history_.push_back(expanded);
                if (history_.size() > kHistoryCapacity) {
                    history_.erase(history_.begin());
                }
            }
            // Codex 的占位符只活在 composer：提交时展开，历史回显也留下
            // 全文。短 paste 本来就是明文；大 paste 到这里才从 token 还原。
            std::vector<std::u32string> submitted_lines = SplitJoined(expanded);
            ClearBuffer();
            ResetHistoryBrowsing();
            RenderState state = BuildRenderState(true, false, false, false);
            // 提交帧画的是"刚提交的完整内容"(终端层靠它把整段留在屏幕上),
            // 不是清空后的缓冲;光标摆到末行末尾,终端层从那儿换行接下文。
            state.lines = submitted_lines;
            state.cursor_row = submitted_lines.size() - 1;
            state.cursor_col = submitted_lines.back().size();
            state.line = expanded;
            state.cursor = expanded.size();
            state.cursor_display_col = DisplayWidth(submitted_lines.back());
            state.hint_lines.clear();
            return state;
        }
        case KeyKind::CtrlC: {
            if (lines_.size() == 1 && lines_[0].empty()) {
                return BuildRenderState(false, false, true, false);
            }
            // 非空:清空整个 composer(所有行),留在同一次 ReadLine 里继续。
            ClearBuffer();
            ResetHistoryBrowsing();
            return BuildRenderState(false, true, false, false);
        }
        case KeyKind::CtrlD:
            return BuildRenderState(false, false, true, false);
        case KeyKind::Delete:
            // Del 键向前删除(Unicode emoji 治理单 §9.4):此前是显式
            // no-op,"Home 后按 Delete 没反应"不是 Unicode 问题而是按键
            // 没实现。生来就按字素簇删——光标右侧一个完整簇(附标/ZWJ/
            // 肤色跟基础字同进同出),ASCII 与 emoji 走同一把尺。行尾的
            // Del 把下一行并上来(与 Backspace 在行首并上一行对称);
            // 整个 composer 的末尾按了没东西可删,保持不动。
            if (col_ < lines_[row_].size()) {
                const std::size_t next = NextGraphemeBoundary(lines_[row_], col_);
                lines_[row_].erase(col_, next - col_);
            } else if (row_ + 1 < lines_.size()) {
                lines_[row_] += lines_[row_ + 1];
                lines_.erase(lines_.begin() + static_cast<std::ptrdiff_t>(row_) + 1);
            } else {
                return BuildRenderState(false, false, false, false);
            }
            ResetHistoryBrowsing();
            break;
        case KeyKind::Esc: {
            // M10:空闲编辑态清空整个 composer 和提示区,跟非空 Ctrl+C 是同
            // 一个效果(cleared=true,留在同一次 ReadLine 里继续等下一下按
            // 键),但空 composer 按 Esc 不像 Ctrl+C 那样触发 EOF——Esc 单纯
            // 是"清一下",不是"我要退出输入"。esc_pressed 额外标一下,终端层
            // 在"确认提示 [y/a/N]"那种读法下会看这个标志,把这一下直接当拒绝
            // 处理,不用非空清完还要用户再按一次 Enter。
            ClearBuffer();
            ResetHistoryBrowsing();
            RenderState state = BuildRenderState(false, true, false, false);
            state.esc_pressed = true;
            return state;
        }
        case KeyKind::CtrlP:
            // 明确的历史别名:不受多行光标位置影响,也不碰草稿外的事。
            // 非 composer 读取(确认提示/编号选择)没有历史概念,当死键。
            if (composer_) {
                MoveHistory(true);
            }
            break;
        case KeyKind::CtrlN:
            if (composer_) {
                MoveHistory(false);
            }
            break;
        case KeyKind::CtrlO: {
            // UI-D:紧凑/详细全局切换请求。只在 composer(主提示符)下转发,
            // 确认提示、/model 选择这些单行读取不认这个键(什么都不发生)。
            RenderState state = BuildRenderState(false, false, false, false);
            if (composer_) {
                state.toggle_expand_requested = true;
            }
            return state;
        }
        case KeyKind::CtrlE: {
            // UI-D:聚焦查看请求,同上只在 composer 下转发。
            RenderState state = BuildRenderState(false, false, false, false);
            if (composer_) {
                state.focus_view_requested = true;
            }
            return state;
        }
        // 尚未绑定行为的三枚:与改前无 case 时一致,落到下方整帧重绘。
        case KeyKind::CtrlT:
        case KeyKind::PageUp:
        case KeyKind::PageDown:
            break;
    }

    return BuildRenderState(false, false, false, false);
}

}  // namespace lubancode::cli
