#include "cli/transcript.hpp"

#include <cstdint>
#include <cstdio>
#include <map>
#include <string_view>

#include "cli/grapheme.hpp"  // SplitGraphemes:WrapPreviewLine 掐头按簇
#include "cli/i18n.hpp"
#include "cli/line_editor.hpp"  // TruncateUtf8ToDisplayWidth / WrapToDisplayWidth / DisplayWidth
#include "cli/markdown.hpp"

namespace lubancode::cli {

namespace {

constexpr const char* kElbow = "\xE2\x8E\xBF";  // ⎿ U+23BF
constexpr const char* kDot = "\xE2\x97\x8F";    // ● U+25CF
constexpr const char* kGuide = "\xE2\x94\x82";  // │ U+2502

bool SgrResetsThinkingStyle(std::string_view params) {
    if (params.empty()) {
        return true;  // \x1b[m 等价于 \x1b[0m
    }
    std::vector<int> codes;
    std::size_t pos = 0;
    while (pos <= params.size()) {
        const std::size_t sep = params.find(';', pos);
        const std::string_view token =
            sep == std::string_view::npos ? params.substr(pos) : params.substr(pos, sep - pos);
        int value = 0;
        for (const char ch : token) {
            if (ch >= '0' && ch <= '9') {
                value = value * 10 + (ch - '0');
            }
        }
        codes.push_back(value);
        if (sep == std::string_view::npos) {
            break;
        }
        pos = sep + 1;
    }
    for (std::size_t i = 0; i < codes.size(); ++i) {
        const int c = codes[i];
        if (c == 38 || c == 48) {
            if (i + 1 < codes.size() && codes[i + 1] == 5) {
                i += 2;
            } else if (i + 1 < codes.size() && codes[i + 1] == 2) {
                i += 4;
            }
            continue;
        }
        // 0=全复位, 22=清 bold/dim, 23=清 italic, 39=默认前景:都会把外层
        // 暗灰斜体打断,后续正文必须补回 base_style。
        if (c == 0 || c == 22 || c == 23 || c == 39) {
            return true;
        }
    }
    return false;
}

// 逐行包裹思考块外层样式(暗灰 + 斜体),并在行内 Markdown 产生的复位/清
// 强度/清斜体序列(\x1b[0m / \x1b[22m / \x1b[23m / \x1b[39m)之后立即补回
// 外层样式,避免局部片段 reset 把整行后续文本打回亮白正体。
std::string WrapThinkingStyledLine(const std::string& line, const std::string& base_style,
                                   const std::string& reset) {
    if (base_style.empty() || line.empty()) {
        return line;
    }
    std::string out;
    out.reserve(line.size() + base_style.size() * 2 + reset.size());
    out += base_style;
    std::size_t i = 0;
    while (i < line.size()) {
        if (line[i] == '\x1b' && i + 1 < line.size() && line[i + 1] == '[') {
            std::size_t j = i + 2;
            while (j < line.size() && !(static_cast<unsigned char>(line[j]) >= 0x40 &&
                                        static_cast<unsigned char>(line[j]) <= 0x7E)) {
                ++j;
            }
            if (j < line.size()) {
                const char final_byte = line[j];
                const std::string_view seq(line.data() + i, j - i + 1);
                out.append(seq.data(), seq.size());
                const std::size_t next = j + 1;
                if (final_byte == 'm' && next < line.size() &&
                    SgrResetsThinkingStyle(std::string_view(line.data() + i + 2, j - (i + 2)))) {
                    out += base_style;
                }
                i = next;
                continue;
            }
        }
        out += line[i];
        ++i;
    }
    out += reset;
    return out;
}

// 状态灯颜色:只染灯,不染正文。排版批 6 起全从 Theme 语义档取——
// Running/Pending 黄(tool_line,活动档),成功绿(table_pass),失败红
// (error),拒绝灰(table_skip),打断淡灰(row_muted;旧路是裸写
// "\x1b[2m"+tool_line 拼 dim,基件合同禁硬编码 ANSI,收进语义档)。
std::string StatusColor(TranscriptStatus status, const Theme& theme) {
    switch (status) {
        case TranscriptStatus::Pending:
        case TranscriptStatus::Running:
            return theme.tool_line;
        case TranscriptStatus::Ok:
            return theme.table_pass;
        case TranscriptStatus::Error:
            return theme.error;
        case TranscriptStatus::Cancelled:
            return theme.table_skip;
        case TranscriptStatus::Interrupted:
            return theme.row_muted;
        case TranscriptStatus::Blocked:
            return theme.error;  // 拦下用失败色,但措辞是"未执行",不冒充跑过
    }
    return std::string();
}

// 把文本按 \n 拆成行(丢掉行尾 \n;末尾没有 \n 的最后一截也算一行)。
std::vector<std::string> SplitLines(const std::string& text) {
    std::vector<std::string> lines;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) {
            lines.push_back(text.substr(pos));
            break;
        }
        lines.push_back(text.substr(pos, nl - pos));
        pos = nl + 1;
    }
    return lines;
}

// read_file 的正文行固定是“右对齐行号<Tab>正文”。结果末尾还可能跟一行
// 截断提示，不能拿普通文本总行数冒充真正读到的源码行数。
std::size_t CountReadFileSourceLines(const std::string& content) {
    std::size_t count = 0;
    for (const std::string& line : SplitLines(content)) {
        std::size_t pos = 0;
        while (pos < line.size() && line[pos] == ' ') {
            ++pos;
        }
        const std::size_t digits_begin = pos;
        while (pos < line.size() && line[pos] >= '0' && line[pos] <= '9') {
            ++pos;
        }
        if (pos > digits_begin && pos < line.size() && line[pos] == '\t') {
            ++count;
        }
    }
    return count;
}

// 超宽截断 + "..."。已在宽度内就原样返回;max_width 太小放不下省略号时
// 直接给 "..." 的能放下的部分。
std::string TruncateWithEllipsis(const std::string& utf8, int max_width) {
    if (max_width <= 0) {
        return std::string();
    }
    const std::string fit = TruncateUtf8ToDisplayWidth(utf8, max_width);
    if (fit == utf8) {
        return utf8;
    }
    if (max_width <= 3) {
        return std::string("...").substr(0, static_cast<std::size_t>(max_width));
    }
    return TruncateUtf8ToDisplayWidth(utf8, max_width - 3) + "...";
}

// 思考露尾排版的家伙什(见 ThinkingPreviewRows)。
// 预览正文的一个码点要不要留:C0 控制字符(含 ESC)与 DEL 全剔——
// provider 传来的转义不能改色、挪光标、清屏;TAB 折成一空格,其余可见
// 码点照留。ESC 序列整段跳过由 SanitizePreviewLine 管(这里只看单点)。
inline bool PreviewKeepsCodepoint(char32_t cp) {
    if (cp == U'\t') {
        return true;
    }
    return cp >= 0x20 && cp != 0x7F;
}

// 剥 ANSI/控制字符:ESC 起的转义序列(CSI 参数串到终结字节为止)整段丢,
// 其余控制码点剔除、TAB 折空格。产出可直接折行的纯可见文本。
inline std::u32string SanitizePreviewLine(const std::u32string& line) {
    std::u32string out;
    out.reserve(line.size());
    bool in_escape = false;
    for (const char32_t cp : line) {
        if (in_escape) {
            // CSI/简单转义的终结字节是 0x40~0x7E(@..~);到了就收班。
            if (cp >= 0x40 && cp <= 0x7E) {
                in_escape = false;
            }
            continue;
        }
        if (cp == 0x1B) {
            in_escape = true;
            continue;
        }
        if (!PreviewKeepsCodepoint(cp)) {
            continue;
        }
        out.push_back(cp == U'\t' ? U' ' : cp);
    }
    return out;
}

inline bool IsAsciiWordChar(char32_t cp) {
    return (cp >= U'a' && cp <= U'z') || (cp >= U'A' && cp <= U'Z') ||
           (cp >= U'0' && cp <= U'9') || cp == U'_';
}

// 按显示宽度软折行(不截断不加 "..."):
//   1. 优先在空格处断行(不把 responses 劈成 respon + ses),吃掉分隔空格;
//   2. 无空格时在后半段优先沿 '/' '\' '=' ';' ',' 之后断;
//   3. 仍无断点(CJK/emoji/无分隔长串)按字素簇边界断,绝不劈半个宽字或组合簇。
std::vector<std::u32string> WrapLineWordAware(const std::u32string& line, int max_width) {
    if (max_width <= 0 || line.empty()) {
        return {line};
    }
    const std::vector<GraphemeCluster> clusters = SplitGraphemes(line);
    if (clusters.empty()) {
        return {std::u32string()};
    }

    std::vector<std::u32string> rows;
    std::size_t idx = 0;
    while (idx < clusters.size()) {
        const std::size_t seg_start = idx;
        int width = 0;
        std::size_t end_idx = idx;
        while (end_idx < clusters.size()) {
            const GraphemeCluster& c = clusters[end_idx];
            if (end_idx > seg_start && width + c.width > max_width) {
                break;
            }
            width += c.width;
            ++end_idx;
            if (width >= max_width) {
                while (end_idx < clusters.size() && clusters[end_idx].width == 0) {
                    ++end_idx;
                }
                break;
            }
        }

        if (end_idx >= clusters.size()) {
            rows.push_back(line.substr(clusters[seg_start].begin));
            break;
        }

        // 溢出点恰好是空格:前段已是完整词边界,吃掉分隔空格。
        if (clusters[end_idx].end - clusters[end_idx].begin == 1 &&
            line[clusters[end_idx].begin] == U' ') {
            const std::size_t begin_cp = clusters[seg_start].begin;
            const std::size_t end_cp = clusters[end_idx].begin;
            rows.push_back(line.substr(begin_cp, end_cp - begin_cp));
            idx = end_idx + 1;
            continue;
        }

        // 优先级 1:本段内最后一个空格(前面至少有一个非空簇)。
        std::size_t space_break = clusters.size();
        bool has_non_space = false;
        for (std::size_t k = seg_start; k < end_idx; ++k) {
            const bool is_space =
                clusters[k].end - clusters[k].begin == 1 && line[clusters[k].begin] == U' ';
            if (!is_space) {
                has_non_space = true;
            } else if (has_non_space) {
                space_break = k;
            }
        }
        if (space_break < end_idx) {
            const std::size_t begin_cp = clusters[seg_start].begin;
            const std::size_t end_cp = clusters[space_break].begin;
            rows.push_back(line.substr(begin_cp, end_cp - begin_cp));
            idx = space_break + 1;
            continue;
        }

        // 优先级 2:无空格长路径/JSON 串在后半段沿常见分隔符后断。
        const std::size_t half = seg_start + (end_idx - seg_start) / 2;
        std::size_t punct_break = clusters.size();
        for (std::size_t k = end_idx; k > half; --k) {
            const std::size_t cidx = k - 1;
            if (clusters[cidx].end - clusters[cidx].begin == 1) {
                const char32_t cp = line[clusters[cidx].begin];
                if (cp == U'/' || cp == U'\\' || cp == U'=' || cp == U';' || cp == U',') {
                    punct_break = cidx + 1;
                    break;
                }
            }
        }
        if (punct_break < end_idx && punct_break > seg_start) {
            const std::size_t begin_cp = clusters[seg_start].begin;
            const std::size_t end_cp = clusters[punct_break].begin;
            rows.push_back(line.substr(begin_cp, end_cp - begin_cp));
            idx = punct_break;
            continue;
        }

        // 优先级 3:字素簇边界硬折。
        const std::size_t begin_cp = clusters[seg_start].begin;
        const std::size_t end_cp = clusters[end_idx].begin;
        rows.push_back(line.substr(begin_cp, end_cp - begin_cp));
        idx = end_idx;
    }
    return rows;
}

// 展开正文的一条逻辑行(不含 ANSI)按显示宽折成多行 UTF-8,去 \r、TAB 折两空格。
std::vector<std::string> WrapExpandedLine(const std::string& utf8_line, int max_width) {
    std::string cleaned;
    cleaned.reserve(utf8_line.size());
    for (const char c : utf8_line) {
        if (c == '\r') {
            continue;
        }
        if (c == '\t') {
            cleaned += "  ";
        } else {
            cleaned.push_back(c);
        }
    }
    if (max_width <= 0 || cleaned.empty()) {
        return {cleaned};
    }
    const std::vector<std::u32string> wrapped = WrapLineWordAware(Utf8ToUtf32(cleaned), max_width);
    std::vector<std::string> out;
    out.reserve(wrapped.size());
    for (const std::u32string& row : wrapped) {
        out.push_back(Utf32ToUtf8(row));
    }
    return out;
}

// 工具展开态的参数格式化:
//   - 若 JSON 对象包含多行字符串值(如多行 run_command 脚本 / edit_file 内容),
//     按 key: value 结构化铺开并还原真实换行,避免把带 \n 转义的单行 JSON 挤成一片;
//   - 简单单行 JSON 保留 "参数: {...}" 紧凑写法,超宽时按显示宽正常折行不截断。
std::vector<std::string> FormatExpandedParams(const std::string& input_json, int content_width) {
    std::vector<std::string> out;
    if (input_json.empty()) {
        return out;
    }
    const auto parsed = nlohmann::json::parse(input_json, nullptr, /*allow_exceptions=*/false);
    bool has_multiline_value = false;
    if (!parsed.is_discarded() && parsed.is_object()) {
        for (const auto& [k, v] : parsed.items()) {
            (void)k;
            if (v.is_string() && v.get_ref<const std::string&>().find('\n') != std::string::npos) {
                has_multiline_value = true;
                break;
            }
        }
    }
    if (has_multiline_value) {
        std::string header = tr("transcript.params_prefix");
        while (!header.empty() && header.back() == ' ') {
            header.pop_back();
        }
        out.push_back(header);
        for (const auto& [k, v] : parsed.items()) {
            if (v.is_string() && v.get_ref<const std::string&>().find('\n') != std::string::npos) {
                out.push_back("  " + k + ":");
                const int val_width = content_width > 4 ? content_width - 4 : content_width;
                for (const std::string& raw_line : SplitLines(v.get_ref<const std::string&>())) {
                    for (const std::string& w : WrapExpandedLine(raw_line, val_width)) {
                        out.push_back("    " + w);
                    }
                }
            } else {
                const std::string val_str = v.is_string() ? v.get<std::string>() : v.dump();
                const std::string kv = "  " + k + ": " + val_str;
                const int cont_width = content_width > 4 ? content_width - 4 : content_width;
                const std::vector<std::string> wrapped = WrapExpandedLine(kv, cont_width);
                for (std::size_t i = 0; i < wrapped.size(); ++i) {
                    out.push_back(i == 0 ? wrapped[i] : "    " + wrapped[i]);
                }
            }
        }
        return out;
    }
    const std::string param_line = tr("transcript.params_prefix") + input_json;
    return WrapExpandedLine(param_line, content_width);
}

// 一条(已清洗的)逻辑行折成视觉行;巨长行先掐头(露尾只要末几行,头
// 部折了也是白折):显示宽超过 reserve_cols 就从头上削到剩余约
// reserve_cols 列。削在字素簇边界(Unicode emoji 治理单 P1:不从
// ZWJ 序列/组合序列中间起头,否则预览开头就是半个 emoji),并尽量避开
// ASCII 单词中间腰斩(如 responses -> ses),O(行长) 一次。
inline std::vector<std::u32string> WrapPreviewLine(const std::u32string& line, int wrap_width, int reserve_cols) {
    if (static_cast<int>(DisplayWidth(line)) <= reserve_cols) {
        return WrapLineWordAware(line, wrap_width);
    }
    const std::size_t total = DisplayWidth(line);
    const std::size_t keep = static_cast<std::size_t>(reserve_cols);
    std::size_t seen = 0;
    std::size_t cut = 0;
    const std::vector<GraphemeCluster> clusters = SplitGraphemes(line);
    std::size_t cut_cluster = 0;
    for (std::size_t i = 0; i < clusters.size(); ++i) {
        if (seen + keep >= total) {
            break;
        }
        seen += static_cast<std::size_t>(clusters[i].width);
        cut = clusters[i].end;
        cut_cluster = i + 1;
    }
    if (cut > 0 && cut < line.size() && IsAsciiWordChar(line[cut - 1]) && IsAsciiWordChar(line[cut])) {
        int scanned_cols = 0;
        for (std::size_t i = cut_cluster; i < clusters.size() && scanned_cols <= wrap_width; ++i) {
            if (clusters[i].end - clusters[i].begin == 1 && line[clusters[i].begin] == U' ') {
                cut = clusters[i].end;
                break;
            }
            scanned_cols += clusters[i].width;
        }
    }
    return WrapLineWordAware(line.substr(cut), wrap_width);
}

}  // namespace

// ---- 思考流中预览:状态机转移(纯函数,单测主战场) ----------------------
//
// 转移表照单上"状态机"一节逐条落;表外的组合原样返回——状态机不许有
// 第二条隐路,画错了宁可停在原地让人看见。
ThinkingPhase NextThinkingPhase(ThinkingPhase phase, ThinkingSignal signal) {
    switch (phase) {
        case ThinkingPhase::Hidden:
            return signal == ThinkingSignal::FirstDelta ? ThinkingPhase::AutoPreviewRunning : phase;
        case ThinkingPhase::AutoPreviewRunning:
            switch (signal) {
                case ThinkingSignal::Done:
                    return ThinkingPhase::CollapsedDone;
                case ThinkingSignal::ToggleExpand:
                    return ThinkingPhase::ExplicitExpandedRunning;
                default:
                    return phase;
            }
        case ThinkingPhase::ExplicitExpandedRunning:
            switch (signal) {
                case ThinkingSignal::Done:
                    return ThinkingPhase::ExplicitExpandedDone;
                case ThinkingSignal::ToggleCollapse:
                    return ThinkingPhase::CollapsedRunning;
                default:
                    return phase;
            }
        case ThinkingPhase::CollapsedRunning:
            return signal == ThinkingSignal::ToggleExpand ? ThinkingPhase::ExplicitExpandedRunning : phase;
        case ThinkingPhase::CollapsedDone:
            return signal == ThinkingSignal::ToggleExpand ? ThinkingPhase::ExplicitExpandedDone : phase;
        case ThinkingPhase::ExplicitExpandedDone:
            return signal == ThinkingSignal::ToggleCollapse ? ThinkingPhase::CollapsedDone : phase;
    }
    return phase;
}

bool ThinkingHasVisibleText(const std::string& text) {
    for (const char c : text) {
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
            return true;
        }
    }
    return false;
}

std::vector<std::string> ThinkingPreviewRows(const std::string& text, int width, int max_rows) {
    std::vector<std::string> rows;
    if (text.empty() || max_rows <= 0) {
        return rows;
    }
    const int safe_width = width > 0 ? width : 80;
    // 正文挂两空格缩进,预览行自己的宽度让出这两列,再留末列一格防隐式折行。
    const int wrap_width = (std::max)(8, safe_width - 2 - 1);
    const int reserve_cols = (max_rows + 2) * wrap_width;

    const std::vector<std::string> logical = SplitLines(text);
    // 从最后一条逻辑行往前收,收满 max_rows 条视觉行就停——"取末尾,
    // 不取开头"。
    std::vector<std::string> tail;
    for (auto it = logical.rbegin(); it != logical.rend() && static_cast<int>(tail.size()) < max_rows; ++it) {
        const std::u32string clean = SanitizePreviewLine(Utf8ToUtf32(*it));
        if (clean.empty()) {
            tail.insert(tail.begin(), std::string());
            continue;
        }
        const std::vector<std::u32string> wrapped = WrapPreviewLine(clean, wrap_width, reserve_cols);
        for (auto w = wrapped.rbegin(); w != wrapped.rend() && static_cast<int>(tail.size()) < max_rows; ++w) {
            tail.insert(tail.begin(), Utf32ToUtf8(*w));
        }
    }
    return tail;
}

std::string FormatSeconds(double seconds) {
    if (seconds < 0.0) {
        seconds = 0.0;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1fs", seconds);
    return std::string(buf);
}

std::string TranscriptStatusWord(TranscriptStatus status) {
    switch (status) {
        case TranscriptStatus::Pending:
            return "[CONFIRM]";
        case TranscriptStatus::Running:
            return "[RUNNING]";
        case TranscriptStatus::Ok:
            return "[OK]";
        case TranscriptStatus::Error:
            return "[ERROR]";
        case TranscriptStatus::Cancelled:
            return "[CANCELLED]";
        case TranscriptStatus::Interrupted:
            return "[INTERRUPTED]";
        case TranscriptStatus::Blocked:
            return "[BLOCKED]";
    }
    return "[?]";
}

std::string FormatTranscriptItem(const TranscriptItem& item, const Theme& theme, int width,
                                  bool expanded, bool focused) {
    const bool plain = theme.reset.empty();
    const std::string indent = item.kind == TranscriptKind::SubTool ? "    " : "";
    const int indent_cols = static_cast<int>(indent.size());
    // UI-D:焦点标记 "► "(U+25BA + 空格,显示宽度按 2 算——► 在多数终端
    // 占一列,加空格共两列),只加在首行行首、缩进之前,一眼扫得到。
    const std::string focus_mark = focused ? "\xE2\x96\xBA " : "";
    const int focus_cols = focused ? 2 : 0;
    // 思考条目的有效档:全局展开开关,或本条自己的用户展开态(运行中
    // ExplicitExpandedRunning 优先于全局紧凑——用户刚伸手打开,不能等
    // 下一帧全局重打才看见;收定后的 ExplicitExpandedDone 同理——用户
    // 展开过的思考,完毕不自动收折,重打/收定改写都保持展开,档位不随
    // 结束事件改回)。全局展开开关照旧管其余条目(整组重打路)。
    const bool thinking_explicit_expanded =
        item.kind == TranscriptKind::Thinking &&
        (item.thinking_phase == ThinkingPhase::ExplicitExpandedRunning ||
         item.thinking_phase == ThinkingPhase::ExplicitExpandedDone);
    const bool effective_expanded = expanded || thinking_explicit_expanded;

    std::string out;

    // 首行:[焦点标记 +] 状态灯 + 工具名(参数摘要),超宽按显示宽度截断加 "..."。
    {
        std::string prefix;
        int prefix_cols = indent_cols + focus_cols;
        if (plain) {
            const std::string word = TranscriptStatusWord(item.status);
            prefix = focus_mark + indent + word + " ";
            prefix_cols += static_cast<int>(word.size()) + 1;
        } else {
            prefix = focus_mark + indent + StatusColor(item.status, theme) + kDot + theme.reset + " ";
            prefix_cols += 2;  // ● 一列 + 空格一列
        }
        std::string title = item.title;
        // 思考提示按"有效档位"现场生成(截图单:标题写死"Ctrl+O 展开",
        // 展开态露全文时提示失真):item.title 只存思考事实("思考 Xs"),
        // 收起档补展开提示、展开档补收起提示;无可见正文不可展开,不挂
        // 提示(空 thinking 由 thinking_no_summary 兜底)。事实与提示分家,
        // 不在落账处烧死快捷键文案。
        if (item.kind == TranscriptKind::Thinking && ThinkingHasVisibleText(item.full_output)) {
            title = trf(effective_expanded ? "transcript.thinking_collapse_hint"
                                            : "transcript.thinking_expand_hint",
                        title);
        }
        // 思考条目展开档:标题补「· N 字」,正文多长一眼有数。紧凑档不
        // 加,收定时保持一行「思考 Xs」。
        if (effective_expanded && item.kind == TranscriptKind::Thinking && !item.full_output.empty()) {
            title += trf("transcript.thinking_chars", CountUtf8Codepoints(item.full_output));
        }
        if (width > 0) {
            title = TruncateWithEllipsis(title, width - prefix_cols - 1);
        }
        out += prefix + title + "\n";
    }

    // 次行起:缩进两空格 "⎿ " 开头,续行再缩两空格。摘要行也按宽度截断
    // (物理折行会毁掉原地改写的行数记账),但夹着 ANSI 序列的行(todo
    // 清单自带颜色)不截——按显示宽截会把转义序列剪碎,这类行本来就短。
    for (std::size_t i = 0; i < item.summary_lines.size(); ++i) {
        const std::string prefix = indent + (i == 0 ? std::string("  ") + kElbow + " " : std::string("    "));
        const int prefix_cols = indent_cols + 4;
        std::string line = item.summary_lines[i];
        if (width > 0 && line.find('\x1b') == std::string::npos) {
            line = TruncateWithEllipsis(line, width - prefix_cols - 1);
        }
        out += prefix + line + "\n";
    }

    // 思考正文样式(暗灰 + 斜体):若调用方自建 Theme 未填 thinking_text,
    // 退回 row_muted(plain 主题两档皆空,零转义字节)。
    const std::string& thinking_style = theme.thinking_text.empty() ? theme.row_muted : theme.thinking_text;

    // 思考自动预览(逐帧露尾):默认档运行中,标题底下露正文末尾最多
    // kThinkingPreviewMaxRows 条视觉行,暗灰斜体 + 左侧 │ 引导线,不抢正文层级、
    // 不跑 Markdown。正文没有可见内容(空/纯空白/全控制字符)时一行也不铺,
    // 不露空框。宽度让出 "│ " 两列,防物理折行。
    if (item.kind == TranscriptKind::Thinking && item.thinking_phase == ThinkingPhase::AutoPreviewRunning &&
        !effective_expanded && item.status == TranscriptStatus::Running &&
        ThinkingHasVisibleText(item.full_output)) {
        const int preview_width = width > 0 ? (std::max)(10, width - 2) : width;
        const std::vector<std::string> rows =
            ThinkingPreviewRows(item.full_output, preview_width, kThinkingPreviewMaxRows);
        for (const std::string& row : rows) {
            out += indent + "  " + theme.row_muted + kGuide + " " + theme.reset + thinking_style + row +
                   theme.reset + "\n";
        }
    }

    // UI-D 展开版:统一加左侧 "│ " 引导线,长行按显示宽软折行(不再硬截断 "..."),
    // 每行仍严格不超过 width-1,保持 TranscriptPainter 原地改写的行数记账成立。
    // Thinking 卡与 Tool 卡分轨渲染:
    //   - Thinking:不挂 "── 完整输出 ──" 工具分隔线,正文走 RenderMarkdown 渲染
    //     行内码/斜体/列表等,并逐行统一包裹暗灰斜体样式(内部 reset 后补回);
    //   - Tool/SubTool:参数区用弱色 + 多行 JSON 结构化还原真实换行,随后是弱色
    //     "── 完整输出(N 行)──" 标题与正常折行的输出正文。
    if (effective_expanded) {
        const std::string guide = indent + "  " + theme.row_muted + kGuide + theme.reset + " ";
        const std::string guide_bare = indent + "  " + theme.row_muted + kGuide + theme.reset;
        const int guide_cols = indent_cols + 4;  // "  " + "│" + " "
        const int content_width = width > 0 ? (std::max)(8, width - guide_cols - 1) : 0;
        const bool thinking_item = item.kind == TranscriptKind::Thinking;

        if (thinking_item) {
            if (ThinkingHasVisibleText(item.full_output)) {
                const int md_width = content_width > 0 ? content_width + 1 : 0;
                const std::vector<std::string> md_lines = RenderMarkdown(item.full_output, theme, md_width);
                if (!md_lines.empty()) {
                    for (const std::string& md_line : md_lines) {
                        if (md_line.empty()) {
                            out += guide_bare + "\n";
                        } else {
                            out += guide + WrapThinkingStyledLine(md_line, thinking_style, theme.reset) + "\n";
                        }
                    }
                } else {
                    for (const std::string& raw_line : SplitLines(item.full_output)) {
                        for (const std::string& w : WrapExpandedLine(raw_line, content_width)) {
                            out += w.empty()
                                       ? (guide_bare + "\n")
                                       : (guide + WrapThinkingStyledLine(w, thinking_style, theme.reset) + "\n");
                        }
                    }
                }
            }
        } else {
            if (!item.input_json.empty()) {
                for (const std::string& param_line : FormatExpandedParams(item.input_json, content_width)) {
                    out += guide + theme.row_muted + param_line + theme.reset + "\n";
                }
            }
            if (item.full_output.empty()) {
                out += guide + theme.row_muted + tr("transcript.no_full_output") + theme.reset + "\n";
            } else {
                const std::vector<std::string> lines = SplitLines(item.full_output);
                out += guide + theme.stats + trf("transcript.full_output_header", CountLines(item.full_output)) +
                       theme.reset + "\n";
                for (const std::string& raw_line : lines) {
                    if (raw_line.empty()) {
                        out += guide_bare + "\n";
                    } else if (raw_line.find('\x1b') != std::string::npos || content_width <= 0) {
                        out += guide + raw_line + "\n";
                    } else {
                        for (const std::string& w : WrapExpandedLine(raw_line, content_width)) {
                            out += w.empty() ? (guide_bare + "\n") : (guide + w + "\n");
                        }
                    }
                }
            }
        }
    }

    return out;
}

std::string FormatTranscriptItems(const std::vector<TranscriptItem>& items, const Theme& theme,
                                  int width, bool expanded, int focus_index, int expanded_index) {
    std::string out;
    // 相邻两枚的间距由间距表唯一决定(同构渲染单 P0):只对"实际打印出来"
    // 的条目记账——紧凑档跳过的 SubTool 不参与间距计算,免得被隐藏的子项
    // 把后一枚顶层 Tool 的间隔吃掉。role 投影走共享的 RoleOf(收口单
    // P1-1 提取,与主面板 RenderTurnView 同一份)。
    bool printed_any = false;
    BlockRole previous_role = BlockRole::Tool;
    for (std::size_t i = 0; i < items.size(); ++i) {
        const bool item_expanded = expanded || static_cast<int>(i) == expanded_index;
        if (!item_expanded && items[i].kind == TranscriptKind::SubTool) {
            continue;
        }
        if (printed_any) {
            for (int gap = 0; gap < GapBetween(previous_role, RoleOf(items[i])); ++gap) {
                out += "\n";
            }
        }
        out += FormatTranscriptItem(items[i], theme, width, item_expanded,
                                    static_cast<int>(i) == focus_index);
        previous_role = RoleOf(items[i]);
        printed_any = true;
    }
    return out;
}

std::vector<std::string> RenderSessionBlocks(const std::vector<SessionBlock>& blocks, const Theme& theme,
                                             int width, bool expanded) {
    std::vector<std::string> lines;
    const auto append_lines = [&lines](const std::string& text) {
        std::size_t pos = 0;
        while (pos < text.size()) {
            const std::size_t nl = text.find('\n', pos);
            const std::size_t end = nl == std::string::npos ? text.size() : nl;
            lines.push_back(text.substr(pos, end - pos));
            if (nl == std::string::npos) {
                break;
            }
            pos = nl + 1;
        }
    };
    bool printed_any = false;
    BlockRole previous_role = BlockRole::Tool;
    for (const SessionBlock& block : blocks) {
        std::string rendered;
        switch (block.kind) {
            case SessionBlock::Kind::Items:
                if (block.items.empty()) {
                    continue;
                }
                rendered = FormatTranscriptItems(block.items, theme, width, expanded);
                break;
            case SessionBlock::Kind::Markdown: {
                if (block.header.empty() && block.body.empty()) {
                    continue;
                }
                rendered = block.header.empty() ? std::string() : block.header + "\n";
                for (const std::string& line : RenderMarkdown(block.body, theme, width)) {
                    rendered += line + "\n";
                }
                break;
            }
            case SessionBlock::Kind::Notice:
                if (block.line.empty()) {
                    continue;
                }
                rendered = block.line + "\n";
                break;
        }
        if (rendered.empty()) {
            continue;
        }
        if (printed_any) {
            for (int gap = 0; gap < GapBetween(previous_role, block.role); ++gap) {
                lines.push_back(std::string());
            }
        }
        append_lines(rendered);
        previous_role = block.role;
        printed_any = true;
    }
    return lines;
}

std::string BuildToolTitle(const std::string& name, const nlohmann::json& input) {
    std::string arg;
    if (name == "run_command") {
        // 回合视觉收束单第四节:多行命令只取首个非空逻辑行,末尾加
        // "+N lines"——不能把整段 PowerShell 横铺一百多列。N 是"首行之
        // 外还有几行"(空行计入,如实报)。完整脚本在 Ctrl+O 展开版与
        // input_json 里,一个字不丢。
        const std::string command = input.value("command", std::string());
        const std::vector<std::string> lines = SplitLines(command);
        std::size_t first = 0;
        while (first < lines.size() &&
               lines[first].find_first_not_of(" \t\r") == std::string::npos) {
            ++first;  // 跳过前导空行/纯空白行(首行是"逻辑行",空行不算数)
        }
        if (first < lines.size()) {
            arg = lines[first];
            const std::size_t rest = lines.size() - first - 1;
            if (rest > 0) {
                arg += trf("transcript.more_lines", static_cast<int>(rest));
            }
        }
    } else if (name == "read_file") {
        arg = input.value("path", std::string());
        for (const char* key : {"offset", "limit"}) {
            const auto value = input.find(key);
            if (value != input.end() && value->is_number_integer()) {
                arg += ", " + std::string(key) + "=" + std::to_string(value->get<long long>());
            }
        }
    } else if (name == "write_file" || name == "edit_file") {
        arg = input.value("path", std::string());
    } else if (name == "agent") {
        // 工具条目标题只认真正短 title(入参必填);不拿 prompt 片段冒充。
        arg = input.value("title", std::string());
    } else if (name == "ask_user") {
        if (const auto questions = input.find("questions"); questions != input.end() && questions->is_array() &&
            !questions->empty() && (*questions)[0].is_object()) {
            arg = TruncateUtf8Codepoints((*questions)[0].value("question", std::string()), 40);
        }
    } else if (name == "web_search") {
        arg = input.value("query", std::string());
        if (arg.empty()) {
            if (const auto queries = input.find("queries"); queries != input.end() && queries->is_array()) {
                arg = std::to_string(queries->size()) + " queries";
            }
        }
    } else if (name == "todo_write" || name == "todo_update") {
        std::size_t count = 0;
        if (const auto it = input.find("items"); it != input.end() && it->is_array()) {
            count = it->size();
        }
        arg = trf("transcript.todo_count", count);
    } else {
        // MCP 工具(mcp__server__tool)和其余工具:入参紧凑 JSON。
        arg = input.is_null() ? std::string() : input.dump();
    }
    // 参数里的换行会把首行拆成多行、毁掉行数记账,压成空格。
    for (char& c : arg) {
        if (c == '\n' || c == '\r' || c == '\t') {
            c = ' ';
        }
    }
    return name + "(" + arg + ")";
}

namespace {

// 一条恢复消息的正文渲染(user 背景块 / assistant 横幅 + Markdown / 工具
// 配对卡)。两个 FormatRestoredHistory 入口(v2 api::Message 序列与 v3
// RestoredHistoryView)共用同一颗 formatter——"live、恢复、重画必须同源";
// hidden 过滤、压缩分界线与"有没有可见块"的裁断由各入口自己管。
void AppendRestoredMessage(std::string& out, const api::Message& message, const Theme& theme,
                           int width, const std::map<std::string, const api::ToolResultBlock*>& results) {
    const auto separate = [&out] {
        if (!out.empty() && out.back() != '\n') {
            out += '\n';
        }
        if (!out.empty() && (out.size() < 2 || out[out.size() - 2] != '\n')) {
            out += '\n';
        }
    };
    const auto append_markdown = [&](const std::string& text) {
        const auto lines = RenderMarkdown(text, theme, width);
        for (const std::string& line : lines) {
            out += line + "\n";
        }
    };

    separate();
    const bool assistant = message.role == api::Role::Assistant;
    if (assistant) {
        out += theme.frame_title + "● " + tr("cmd.resume.history.assistant") + theme.reset + "\n";
    } else {
        // 用户消息:不印 "> 你" 标头,正文直接铺成背景块——与 live 提交、
        // Ctrl+L 重画同一颗 formatter。图文混排时消息内有多段交错 TextBlock,
        // 先合并成一段完整用户输入块,避免单条图文混排消息被劈成多个灰底块。
        std::string combined_user_text;
        for (const auto& block : message.content) {
            if (const auto* text = std::get_if<api::TextBlock>(&block)) {
                combined_user_text += text->text;
            }
        }
        if (!combined_user_text.empty()) {
            out += FormatUserPromptBlock(combined_user_text, theme, width);
        }
    }
    int fallback_img_idx = 0;
    for (const auto& block : message.content) {
        if (const auto* text = std::get_if<api::TextBlock>(&block)) {
            if (!assistant) {
                continue;  // 用户文本已在上面铺成背景块,不另走 Markdown
            }
            append_markdown(text->text);
            continue;
        }
        if (const auto* image = std::get_if<api::ImageBlock>(&block)) {
            ++fallback_img_idx;
            if (image->attachment_index > 0) {
                out += theme.stats +
                       trf("image.attached_indexed", image->attachment_index, image->filename,
                           image->width, image->height) +
                       theme.reset + "\n";
            } else {
                out += trf("cmd.resume.history.image", image->filename, image->width, image->height) + "\n";
            }
            continue;
        }
        const auto* use = std::get_if<api::ToolUseBlock>(&block);
        if (use == nullptr) {
            continue;
        }
        TranscriptItem item;
        item.tool_name = use->name;
        item.title = BuildToolTitle(use->name, use->input);
        item.input_json = use->input.dump();
        const auto found = results.find(use->id);
        if (found == results.end()) {
            item.status = TranscriptStatus::Error;
            item.summary_lines = {tr("cmd.resume.history.tool_missing")};
        } else {
            const api::ToolResultBlock& result = *found->second;
            item.status = result.is_error ? TranscriptStatus::Error : TranscriptStatus::Ok;
            std::string first_line = result.content.substr(0, result.content.find('\n'));
            if (first_line.empty()) {
                first_line = result.is_error ? tr("cmd.resume.history.tool_error")
                                             : tr("cmd.resume.history.tool_done");
            }
            const int line_count = CountLines(result.content);
            if (line_count > 1) {
                first_line += trf("cmd.resume.history.tool_more", line_count - 1);
            }
            item.summary_lines = {std::move(first_line)};
            item.full_output = TruncateUtf8Bytes(result.content, kFullOutputCapBytes);
        }
        out += FormatTranscriptItem(item, theme, width);
    }
}

// token 数加千位逗号(§4.11 示例口径:"148,200")。
std::string FormatRestoredTokenCount(std::uint64_t value) {
    std::string digits = std::to_string(value);
    std::string grouped;
    for (std::size_t i = 0; i < digits.size(); ++i) {
        const std::size_t from_end = digits.size() - i;
        grouped += digits[i];
        if (from_end > 1 && (from_end - 1) % 3 == 0) {
            grouped += ',';
        }
    }
    return grouped;
}

// 一条消息里有没有可见块(文本/图片/工具调用;纯工具结果的 user 消息
// 不算——结果随配对卡走,不另画一轮用户)。
bool RestoredMessageHasVisibleContent(const api::Message& message) {
    for (const auto& block : message.content) {
        if (std::holds_alternative<api::TextBlock>(block) ||
            std::holds_alternative<api::ImageBlock>(block) ||
            std::holds_alternative<api::ToolUseBlock>(block)) {
            return true;
        }
    }
    return false;
}

}  // namespace

std::string FormatRestoredHistory(const std::vector<api::Message>& messages, const Theme& theme,
                                  int width, const std::vector<std::size_t>& compact_positions) {
    std::map<std::string, const api::ToolResultBlock*> results;
    for (const auto& message : messages) {
        for (const auto& block : message.content) {
            if (const auto* result = std::get_if<api::ToolResultBlock>(&block)) {
                results[result->tool_use_id] = result;
            }
        }
    }

    std::string out;
    const auto separate = [&out] {
        if (!out.empty() && out.back() != '\n') {
            out += '\n';
        }
        if (!out.empty() && (out.size() < 2 || out[out.size() - 2] != '\n')) {
            out += '\n';
        }
    };

    std::size_t next_compact = 0;
    const auto emit_compact_notes = [&](std::size_t message_index) {
        while (next_compact < compact_positions.size() && compact_positions[next_compact] <= message_index) {
            separate();
            out += theme.row_muted + tr("cmd.resume.history.compact") + theme.reset + "\n";
            ++next_compact;
        }
    };

    for (std::size_t mi = 0; mi < messages.size(); ++mi) {
        emit_compact_notes(mi);
        if (!RestoredMessageHasVisibleContent(messages[mi])) {
            continue;
        }
        AppendRestoredMessage(out, messages[mi], theme, width, results);
    }
    emit_compact_notes(messages.size());
    return out;
}

std::string FormatRestoredHistory(const runtime::RestoredHistoryView& history, const Theme& theme,
                                  int width) {
    // 工具结果配对账(键=actionId,与 v2 入口的 call_id 同形)。
    std::map<std::string, const api::ToolResultBlock*> results;
    for (const auto& item : history.items) {
        if (item.kind != runtime::RestoredHistoryItem::Kind::Message) {
            continue;
        }
        for (const auto& block : item.message.message.content) {
            if (const auto* result = std::get_if<api::ToolResultBlock>(&block)) {
                results[result->tool_use_id] = result;
            }
        }
    }

    std::string out;
    const auto separate = [&out] {
        if (!out.empty() && out.back() != '\n') {
            out += '\n';
        }
        if (!out.empty() && (out.size() < 2 || out[out.size() - 2] != '\n')) {
            out += '\n';
        }
    };

    for (const auto& item : history.items) {
        if (item.kind == runtime::RestoredHistoryItem::Kind::Compact) {
            // 压缩分界线:插在 applied 的发生位置(时间线原序,不挪窝伪造
            // 顺序);token 数字读持久字段,不在 resume 时重算(§4.11)。
            separate();
            if (item.compact.context_tokens_before > 0 || item.compact.context_tokens_after > 0) {
                out += theme.row_muted +
                       trf("cmd.resume.history.compact_tokens",
                           FormatRestoredTokenCount(item.compact.context_tokens_before),
                           FormatRestoredTokenCount(item.compact.context_tokens_after)) +
                       theme.reset + "\n";
            } else {
                out += theme.row_muted + tr("cmd.resume.history.compact") + theme.reset + "\n";
            }
            continue;
        }
        // display.hidden:默认不渲染,不报错(§4.28"隐藏不等于删除")。
        if (item.message.hidden) {
            continue;
        }
        if (!RestoredMessageHasVisibleContent(item.message.message)) {
            continue;
        }
        AppendRestoredMessage(out, item.message.message, theme, width, results);
    }
    return out;
}

int CountLines(const std::string& text) {
    if (text.empty()) {
        return 0;
    }
    int count = 0;
    for (const char c : text) {
        if (c == '\n') {
            ++count;
        }
    }
    if (text.back() != '\n') {
        ++count;
    }
    return count;
}

UserPromptLayout LayoutUserPromptBlock(const std::string& text, const Theme& theme, int width) {
    UserPromptLayout layout;
    const int safe_width = width > 0 ? width : 80;
    // 窄屏(<20 列)先保提示符与正文,舍左右 padding(单子 corner case 节)。
    const int padding = safe_width < 20 ? 0 : kUserPromptPadding;
    // 色面铺到安全宽:末列留一格,不在最后一列写字符再触发隐式 wrap、把
    // 背景漏到下一行(单子:最后一列不能写字符后再触发隐式 wrap)。
    const int block_width = safe_width - 1;
    if (block_width <= 0) {
        return layout;
    }
    // 空白 prompt 不生成空色块:只有空白(全空白算没提交)就一片 rows 都不给。
    bool has_content = false;
    for (const char c : text) {
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
            has_content = true;
            break;
        }
    }
    if (!has_content) {
        return layout;
    }
    const int content_width = (std::max)(1, block_width - padding * 2 - kUserPromptMarkerWidth);

    // 逻辑行 -> 折行:首行容提示符,续行缩进(与 composer 续行同款两格)。
    // WrapUtf8ToDisplayWidth 按码点宽度断(CJK/emoji 友好,不切半个宽字)。
    std::vector<std::u32string> logical;
    {
        std::size_t pos = 0;
        while (pos <= text.size()) {
            const std::size_t nl = text.find('\n', pos);
            const std::size_t end = nl == std::string::npos ? text.size() : nl;
            logical.push_back(Utf8ToUtf32(text.substr(pos, end - pos)));
            if (nl == std::string::npos) {
                break;
            }
            pos = nl + 1;
        }
    }

    const std::string pad(padding, ' ');
    const std::string indent(kUserPromptIndent, ' ');
    auto push_row = [&](const std::string& body, int body_cols, bool first) {
        // 每行:bg + 左 padding + 提示符/缩进 + 正文 + 右侧补到 block_width。
        // 背景 ANSI 每行开、每行关——不靠软换行把背景带到下一行。
        // plain 主题(surface_* 全空串)自动退化成 "> 正文" / "  正文" 的裸
        // 文本,右侧不补空格(尾部空格只会给重定向文件添噪音)。
        const bool plain = theme.surface_user_bg.empty() && theme.surface_padding.empty();
        const int lead_cols = padding + (first ? kUserPromptMarkerWidth : kUserPromptIndent);
        const int fill_cols = (std::max)(0, block_width - lead_cols - body_cols - padding);
        std::string line;
        if (!plain) {
            line = theme.surface_user_bg + pad;
        }
        if (first) {
            line += theme.surface_user_marker + "> " + theme.reset;
            if (!plain) {
                line += theme.surface_user_bg;
            }
        } else {
            line += indent;
        }
        line += theme.surface_user_fg + body + theme.reset;
        if (!plain) {
            line += theme.surface_padding + std::string(fill_cols + padding, ' ') + theme.reset;
        }
        layout.rows.push_back(UserPromptRow{std::move(line), block_width});
    };

    bool first_logical = true;
    for (const std::u32string& logical_line : logical) {
        // 空逻辑行也占一行色面(用户自己敲的空行,不是块外 gap)。
        if (logical_line.empty()) {
            push_row(std::string(), 0, first_logical);
            first_logical = false;
            continue;
        }
        // 首行容提示符("> " 两列),续行容缩进(同为两列)——两条容量一致,
        // 折行宽度统一走 content_width,与 composer 的首行/续行同宽规矩对齐。
        const std::vector<std::u32string> wrapped = WrapToDisplayWidth(logical_line, content_width);
        for (std::size_t i = 0; i < wrapped.size(); ++i) {
            push_row(Utf32ToUtf8(wrapped[i]),
                     static_cast<int>(DisplayWidth(wrapped[i])), first_logical && i == 0);
        }
        first_logical = false;
    }
    layout.block_width = block_width;
    layout.content_width = content_width;
    return layout;
}

std::string FormatUserPromptBlock(const std::string& text, const Theme& theme, int width) {
    const UserPromptLayout layout = LayoutUserPromptBlock(text, theme, width);
    std::string out;
    for (const UserPromptRow& row : layout.rows) {
        out += row.text;
        out += "\n";
    }
    return out;
}

int GapBetween(BlockRole before, BlockRole after) {
    // 子项贴父项、同父批次紧排:0。
    if (before == BlockRole::Tool && after == BlockRole::SubTool) {
        return 0;
    }
    if (before == BlockRole::SubTool && after == BlockRole::SubTool) {
        return 0;
    }
    // 表外一律 1:UserPrompt -> 任意、Tool -> Tool、Tool -> AssistantText、
    // AssistantText -> Tool、Warning/Error 不黏正文、任意 -> TurnFooter。
    (void)before;
    (void)after;
    return 1;
}

BlockRole RoleOf(const TranscriptItem& item) {
    switch (item.kind) {
        case TranscriptKind::Tool:
            return BlockRole::Tool;
        case TranscriptKind::SubTool:
            return BlockRole::SubTool;
        case TranscriptKind::Thinking:
            return BlockRole::Thinking;
    }
    return BlockRole::Tool;
}

std::optional<int> ParseRunCommandExitCode(const std::string& content) {
    constexpr std::string_view prefix = "[退出码 ";
    if (content.compare(0, prefix.size(), prefix) != 0) {
        return std::nullopt;
    }
    std::size_t pos = prefix.size();
    bool negative = false;
    if (pos < content.size() && content[pos] == '-') {
        negative = true;
        ++pos;
    }
    if (pos >= content.size() || content[pos] < '0' || content[pos] > '9') {
        return std::nullopt;
    }
    long long value = 0;
    while (pos < content.size() && content[pos] >= '0' && content[pos] <= '9') {
        value = value * 10 + (content[pos] - '0');
        ++pos;
    }
    if (pos >= content.size() || content[pos] != ']') {
        return std::nullopt;
    }
    return static_cast<int>(negative ? -value : value);
}

std::string RunCommandDoneSummary(const std::string& content, double seconds) {
    std::string out = "Done";
    if (const auto code = ParseRunCommandExitCode(content); code.has_value()) {
        out += " · " + trf("transcript.exit_code", *code);
    }
    out += " · " + FormatSeconds(seconds);
    return out;
}

std::string ReadFileDoneSummary(const std::string& content) {
    constexpr std::string_view kEmptyFile = "(空文件)";  // 跟 read_file.cpp 的原文逐字节一致
    if (content.compare(0, kEmptyFile.size(), kEmptyFile) == 0) {
        return trf("transcript.read_lines", 0);
    }
    return trf("transcript.read_lines", CountReadFileSourceLines(content));
}

std::string WriteDiffSummary(int added_lines, std::optional<int> removed_lines) {
    if (removed_lines.has_value()) {
        return trf("transcript.added_removed", added_lines, *removed_lines);
    }
    return trf("transcript.added", added_lines);
}

std::string SearchDoneSummary(const std::string& content) {
    int hits = 0;
    if (content != "没搜到匹配的内容" && content != "没找到匹配的文件") {
        for (const std::string& line : SplitLines(content)) {
            if (line.compare(0, 6, "\xE2\x80\xA6\xE2\x80\xA6") == 0) {
                continue;  // "……(结果超过 N 条,已截断……)" 提示行不算命中
            }
            if (!line.empty()) {
                ++hits;
            }
        }
    }
    return trf("transcript.hits", hits);
}

std::string AgentDoneSummary(int step_count, int tool_call_count) {
    return trf("transcript.agent", step_count, tool_call_count);
}

std::vector<std::string> ErrorSummaryLines(const std::string& tool_name, const std::string& content) {
    std::vector<std::string> lines = SplitLines(content);
    const int total = static_cast<int>(lines.size());
    std::vector<std::string> out;

    if (lines.empty()) {
        out.push_back(tr("transcript.error_no_output"));
        return out;
    }

    // run_command 的失败结果开头是 "[退出码 N]",首行改写成人话。
    if (tool_name == "run_command") {
        if (const auto code = ParseRunCommandExitCode(content); code.has_value()) {
            out.push_back(trf("transcript.error_exit_code", *code));
        } else {
            out.push_back("Error: " + lines[0]);
        }
    } else {
        out.push_back("Error: " + lines[0]);
    }

    for (std::size_t i = 1; i < lines.size() && out.size() < 5; ++i) {
        out.push_back(lines[i]);
    }
    if (total > 5) {
        out.push_back(trf("transcript.error_truncated", total));
    }
    return out;
}

std::string TruncateUtf8Bytes(const std::string& text, std::size_t max_bytes) {
    if (text.size() <= max_bytes) {
        return text;
    }
    std::size_t cut = max_bytes;
    // 别劈开多字节字符:落在续字节(10xxxxxx)上就往前退。
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    return text.substr(0, cut);
}

std::string TruncateUtf8Codepoints(const std::string& text, std::size_t max_codepoints) {
    std::size_t count = 0;
    std::size_t pos = 0;
    while (pos < text.size() && count < max_codepoints) {
        const unsigned char byte = static_cast<unsigned char>(text[pos]);
        std::size_t len = 1;
        if ((byte & 0xF8) == 0xF0) {
            len = 4;
        } else if ((byte & 0xF0) == 0xE0) {
            len = 3;
        } else if ((byte & 0xE0) == 0xC0) {
            len = 2;
        }
        pos += len;
        ++count;
    }
    if (pos >= text.size()) {
        return text;
    }
    return text.substr(0, pos) + "...";
}

int CountUtf8Codepoints(const std::string& text) {
    int count = 0;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const unsigned char byte = static_cast<unsigned char>(text[pos]);
        if ((byte & 0xF8) == 0xF0) {
            pos += 4;
        } else if ((byte & 0xF0) == 0xE0) {
            pos += 3;
        } else if ((byte & 0xE0) == 0xC0) {
            pos += 2;
        } else {
            pos += 1;
        }
        ++count;
    }
    return count;
}

// ---- 条目工厂(终端接线收尾单):实现与原先各处手工拼的代码逐字对齐,
// 行为零变——只是把"怎么拼"收进一处。 -------------------------------

TranscriptItem MakeNoticeItem(int id, const std::string& title, TranscriptStatus status,
                              std::vector<std::string> summary_lines) {
    TranscriptItem item;
    item.id = id;
    item.kind = TranscriptKind::Tool;
    item.tool_name = "agent_notice";
    item.title = title;
    item.status = status;
    item.start_time = item.end_time = std::chrono::steady_clock::now();
    item.summary_lines = std::move(summary_lines);
    return item;
}

std::string BackgroundNoticeTitle(bool permission_denial) {
    return permission_denial ? tr("agent_panel.denial_notice_title")
                             : tr("agent_panel.supervisor_notice_title");
}

TranscriptItem MakeAssistantArchiveItem(int id, std::string body, TranscriptStatus status) {
    TranscriptItem item;
    item.id = id;
    item.kind = TranscriptKind::Tool;
    item.tool_name = "assistant";
    item.title = tr("transcript.assistant_bg_title");
    item.status = status;
    item.start_time = item.end_time = std::chrono::steady_clock::now();
    // 紧凑档摘要:正文头两行,每行掐 120 码点——渲染层还会按终端宽截,
    // 这里先兜住 Ctrl+E(不截宽)那一路。
    std::size_t cursor = 0;
    for (int taken = 0; taken < 2 && cursor < body.size(); ++taken) {
        std::size_t cut = body.find('\n', cursor);
        const std::string line =
            body.substr(cursor, cut == std::string::npos ? std::string::npos : cut - cursor);
        if (!line.empty()) {
            item.summary_lines.push_back(TruncateUtf8Codepoints(line, 120));
        }
        if (cut == std::string::npos) {
            break;
        }
        cursor = cut + 1;
    }
    item.full_output = std::move(body);
    return item;
}

TranscriptItem MakeAgentTaskToolItem(int id, const std::string& tool_name, const std::string& input_json,
                                     bool done, bool is_error, const std::string& result,
                                     TranscriptKind kind) {
    TranscriptItem item;
    item.id = id;
    // 投影坐标归调用方(同构渲染单 P0):kind 是"相对当前查看根"的层级,
    // 不在工厂里写死——Main 面板的子代理内层工具给 SubTool,Subagent 查看
    // 页给该代理自己的 Tool。
    item.kind = kind;
    item.tool_name = tool_name;
    item.input_json = input_json;
    // 解析不出对象(空串/坏 JSON,比如只有结果的孤儿卡)退空对象——
    // BuildToolTitle 拿空对象给出 "名字(...)" 的老兜底,不在 null 上炸。
    nlohmann::json parsed = nlohmann::json::object();
    try {
        parsed = nlohmann::json::parse(input_json);
    } catch (...) {
        parsed = nlohmann::json::object();
    }
    item.title = BuildToolTitle(tool_name, parsed);
    if (done) {
        item.status = is_error ? TranscriptStatus::Error : TranscriptStatus::Ok;
        item.full_output = result;
        // ⎿ 摘要(Main 重放同款口径,同构渲染单 §7.3):结果首行当摘要,
        // 多行补 "+N 行";空结果按成败给一句兜底,不露空 ⎿。
        std::string first_line = result.substr(0, result.find('\n'));
        if (first_line.empty()) {
            first_line = is_error ? tr("cmd.resume.history.tool_error") : tr("cmd.resume.history.tool_done");
        }
        const int line_count = CountLines(result);
        if (line_count > 1) {
            first_line += trf("cmd.resume.history.tool_more", line_count - 1);
        }
        item.summary_lines = {std::move(first_line)};
        item.end_time = std::chrono::steady_clock::now();
    } else {
        item.status = TranscriptStatus::Running;  // 还在跑
    }
    item.start_time = std::chrono::steady_clock::now();
    return item;
}

TranscriptItem MakeAgentTaskThinkingItem(int id, const std::string& text, bool streaming) {
    TranscriptItem item;
    item.id = id;
    item.kind = TranscriptKind::Thinking;
    item.tool_name = "thinking";
    item.full_output = text;
    item.thinking_text_bytes = static_cast<int>(text.size());
    // 查看态(代理面板)的思考卡不掺 main 流的自动露尾——保持"标题一行,
    // 展开看全文"的老档位;这里 Collapsed* 只表画法,数据照全量持有。
    if (streaming) {
        item.status = TranscriptStatus::Running;
        item.thinking_phase = ThinkingPhase::CollapsedRunning;
        // 流式思考尾巴:与 main 流式思考同款折叠规矩——Running 条目,头行
        // 「思考中 · N 字」随重铺拍跳动;Ctrl+O 展开看长文。
        item.title = trf("agent_activity.thinking", CountUtf8Codepoints(text));
    } else {
        item.status = TranscriptStatus::Ok;
        item.thinking_phase = ThinkingPhase::CollapsedDone;
        item.title = tr("agent_panel.event_thinking");
    }
    item.start_time = std::chrono::steady_clock::now();
    return item;
}

}  // namespace lubancode::cli
