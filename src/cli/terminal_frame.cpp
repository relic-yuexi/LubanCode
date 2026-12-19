#include "cli/terminal_frame.hpp"

#include <algorithm>
#include <cstdlib>
#include <utility>

#include "cli/format_utils.hpp"  // format::AlignLeft/AlignRight:表格列对齐同一把尺
#include "cli/grapheme.hpp"
#include "cli/line_editor.hpp"
#include "cli/terminal_port.hpp"

namespace lubancode::cli {

WrappedComposerLayout LayoutComposerRows(const std::vector<std::u32string>& logical_lines,
                                         std::size_t cursor_row, std::size_t cursor_col,
                                         int first_width, int continuation_width) {
    const std::vector<std::u32string> fallback{std::u32string()};
    const auto& lines = logical_lines.empty() ? fallback : logical_lines;
    const std::size_t safe_cursor_row = (std::min)(cursor_row, lines.size() - 1);
    const std::size_t safe_cursor_col = (std::min)(cursor_col, lines[safe_cursor_row].size());

    WrappedComposerLayout layout;
    std::vector<std::pair<std::size_t, std::size_t>> row_ranges(lines.size());
    for (std::size_t logical = 0; logical < lines.size(); ++logical) {
        const std::u32string& line = lines[logical];
        const std::size_t first_row = layout.rows.size();
        if (line.empty()) {
            layout.rows.push_back(WrappedComposerRow{{}, logical, 0, 0, 0});
        } else {
            // 按字素簇装行(Unicode emoji 治理单 P1):ZWJ 序列/肤色/附标跟
            // 基础字同一物理行,恰满一行后的零宽附标照收(不会在容量到
            // 点时被挤到下一行拆簇,§9.2 第三条)。每簇至少一码点,循环
            // 必前进。整簇比 capacity 还宽时独占一行(保内容不丢)。
            const std::vector<GraphemeCluster> clusters = SplitGraphemes(line);
            std::size_t cluster_idx = 0;
            while (cluster_idx < clusters.size()) {
                const bool first_physical_row = layout.rows.empty();
                const int capacity = (std::max)(1, first_physical_row ? first_width : continuation_width);
                std::size_t begin = clusters[cluster_idx].begin;
                std::size_t end = begin;
                int width = 0;
                while (cluster_idx < clusters.size()) {
                    const GraphemeCluster& cluster = clusters[cluster_idx];
                    if (end > begin && width + cluster.width > capacity) {
                        break;
                    }
                    width += cluster.width;
                    end = cluster.end;
                    ++cluster_idx;
                    if (width >= capacity) {
                        break;
                    }
                }
                layout.rows.push_back(
                    WrappedComposerRow{line.substr(begin, end - begin), logical, begin, end, width});
            }
        }
        row_ranges[logical] = {first_row, layout.rows.size()};
    }

    const auto [first_row, row_end] = row_ranges[safe_cursor_row];
    for (std::size_t physical = first_row; physical < row_end; ++physical) {
        const WrappedComposerRow& row = layout.rows[physical];
        const bool last = physical + 1 == row_end;
        if (safe_cursor_col < row.source_end || last) {
            layout.cursor_row = physical;
            const std::size_t relative = safe_cursor_col >= row.source_begin
                                             ? safe_cursor_col - row.source_begin
                                             : 0;
            layout.cursor_col = static_cast<int>(DisplayWidth(row.text.substr(0, relative)));
            break;
        }
    }
    return layout;
}

namespace {

// 行级 diff 的纯计算核(单 2 二轮抽出):哪些行变了、每行清写区间(旧行/
// 新行取并集)与硬度、新文本从哪格写起。VT 批(QueueInlineFrameDiff)与
// 原生直写(PaintInlineFrameNativeRows)共用同一把账,两条写路看到的
// "哪行脏"永远一致;字节合同由既有的帧测试钉死。
struct InlineRowChange {
    std::size_t row = 0;   // 帧内行号
    int clear_x = 0;       // 清写起点(含)
    int clear_end = 0;     // 清写终点(不含)
    bool hard_clear = false;
    int write_x = -1;      // -1 = 只清不写(新行没有文本)
    std::string_view text; // write_x >= 0 时有效
};

std::vector<InlineRowChange> ComputeInlineRowChanges(const InlineFrame* previous, const InlineFrame& next) {
    const std::size_t old_size = previous == nullptr ? 0 : previous->rows.size();
    const std::size_t compared = (std::max)(old_size, next.rows.size());
    std::vector<InlineRowChange> changes;
    for (std::size_t i = 0; i < compared; ++i) {
        const InlineFrameRow* old_row = i < old_size ? &previous->rows[i] : nullptr;
        const InlineFrameRow* new_row = i < next.rows.size() ? &next.rows[i] : nullptr;
        if (old_row != nullptr && new_row != nullptr && *old_row == *new_row) {
            continue;
        }
        InlineRowChange change;
        change.row = i;
        int clear_x = new_row != nullptr ? new_row->x : old_row->x;
        int clear_end = clear_x + (new_row != nullptr ? new_row->clear_width : old_row->clear_width);
        change.hard_clear =
            (new_row != nullptr && new_row->hard_clear) || (old_row != nullptr && old_row->hard_clear);
        if (old_row != nullptr) {
            clear_x = (std::min)(clear_x, old_row->x);
            clear_end = (std::max)(clear_end, old_row->x + old_row->clear_width);
        }
        change.clear_x = clear_x;
        change.clear_end = clear_end;
        if (new_row != nullptr && !new_row->text.empty()) {
            change.write_x = new_row->x;
            change.text = new_row->text;
        }
        changes.push_back(change);
    }
    return changes;
}

// ---- SGR -> 16 色属性位(BuildNativeRowCells 的翻译件,纯函数) ----------

constexpr std::uint16_t kNativeAttrFgMask = 0x0F;
constexpr std::uint16_t kNativeAttrBgMask = 0xF0;

// xterm-256 调色板取 RGB:0-15 标准色、16-231 是 6^3 立方、232-255 灰阶。
// footer 主题今天不用 256 色(diff/surface 色只进转录区),这张表是给未来
// 添色时兜底的——近似到最近 16 色,肉眼看得出偏差也远好于整行丢色。
struct RgbTriplet {
    int r;
    int g;
    int b;
};

RgbTriplet Xterm256Rgb(int idx) {
    if (idx < 16) {
        static const RgbTriplet kBase[16] = {
            {0, 0, 0},         {205, 0, 0},       {0, 205, 0},       {205, 205, 0},
            {0, 0, 238},       {205, 0, 205},     {0, 205, 205},     {229, 229, 229},
            {127, 127, 127},   {255, 0, 0},       {0, 255, 0},       {255, 255, 0},
            {92, 92, 255},     {255, 0, 255},     {0, 255, 255},     {255, 255, 255},
        };
        return kBase[idx & 15];
    }
    if (idx < 232) {
        static const int kCube[6] = {0, 95, 135, 175, 215, 255};
        const int v = idx - 16;
        return RgbTriplet{kCube[(v / 36) % 6], kCube[(v / 6) % 6], kCube[v % 6]};
    }
    const int gray = 8 + 10 * (idx - 232);
    return RgbTriplet{gray, gray, gray};
}

// ANSI 30-37/90-97 的色号 -> 前景位(前景一档;背景版由 AnsiBgBits 平移)。
// platform:: 的常量在这只匿名段里都得带着姓——cli 里没开 using。
std::uint16_t AnsiFgBits(int color, bool bright) {
    namespace plat = lubancode::platform;
    switch (color & 7) {
        case 0:
            return bright ? plat::kNativeFgIntensity : 0;
        case 1:
            return bright ? (plat::kNativeFgRed | plat::kNativeFgIntensity) : plat::kNativeFgRed;
        case 2:
            return bright ? (plat::kNativeFgGreen | plat::kNativeFgIntensity) : plat::kNativeFgGreen;
        case 3:
            return bright ? (plat::kNativeFgRed | plat::kNativeFgGreen | plat::kNativeFgIntensity)
                          : static_cast<std::uint16_t>(plat::kNativeFgRed | plat::kNativeFgGreen);
        case 4:
            return bright ? (plat::kNativeFgBlue | plat::kNativeFgIntensity) : plat::kNativeFgBlue;
        case 5:
            return bright ? (plat::kNativeFgRed | plat::kNativeFgBlue | plat::kNativeFgIntensity)
                          : static_cast<std::uint16_t>(plat::kNativeFgRed | plat::kNativeFgBlue);
        case 6:
            return bright ? (plat::kNativeFgGreen | plat::kNativeFgBlue | plat::kNativeFgIntensity)
                          : static_cast<std::uint16_t>(plat::kNativeFgGreen | plat::kNativeFgBlue);
        default:
            return bright
                       ? (plat::kNativeFgRed | plat::kNativeFgGreen | plat::kNativeFgBlue | plat::kNativeFgIntensity)
                       : static_cast<std::uint16_t>(plat::kNativeFgRed | plat::kNativeFgGreen | plat::kNativeFgBlue);
    }
}

std::uint16_t AnsiBgBits(int color, bool bright) {
    const std::uint16_t fg = AnsiFgBits(color, bright);
    // 色号同构:前景位右移到背景位(1/2/4/8 -> 16/32/64/128)。
    return static_cast<std::uint16_t>((fg & 0x0F) << 4);
}

std::uint16_t NearestNativeBits(const RgbTriplet& rgb, bool background) {
    int best = 0;
    int best_dist = 1 << 30;
    for (int i = 0; i < 16; ++i) {
        const RgbTriplet cand = Xterm256Rgb(i);
        const int dist = std::abs(cand.r - rgb.r) + std::abs(cand.g - rgb.g) + std::abs(cand.b - rgb.b);
        if (dist < best_dist) {
            best_dist = dist;
            best = i;
        }
    }
    return background ? AnsiBgBits(best & 7, best >= 8) : AnsiFgBits(best & 7, best >= 8);
}

// 一段 SGR 参数串(如 "2;37" 或 "38;5;196")应用到属性上。参数空串按 0
//(整段复位)算;38/48 的扩展色吃掉后续参数;不认得的码忽略——行是本
// 项目自己拼的,出现没约定的码也只丢色不丢字。
//
// bold/dim 单独记账再折算成前景强度位:主题的写法是"1;32"(先加粗后给
// 色),加粗到的那一刻前景还是默认(16 色位表达不了"加亮的默认前景"),
// 得等色号到了再把强度位补上——不然 VT 路的亮绿到直写路褪成暗绿。
void ApplySgrParams(std::uint16_t& attr, bool& bold, bool& dim, std::string_view params) {
    // 逐参数走;38/48 可能各吃 1+2 或 1+5 个后续位。
    std::vector<int> codes;
    {
        std::size_t begin = 0;
        while (begin <= params.size()) {
            const std::size_t sep = params.find(';', begin);
            const std::string_view piece =
                sep == std::string_view::npos ? params.substr(begin) : params.substr(begin, sep - begin);
            codes.push_back(piece.empty() ? 0 : atoi(std::string(piece).c_str()));
            if (sep == std::string_view::npos) {
                break;
            }
            begin = sep + 1;
        }
        if (codes.empty()) {
            codes.push_back(0);
        }
    }
    // 前景强度折算:加粗且未压暗才亮;前景是默认(0)时保默认(亮黑冒充
    //"加亮默认"更离谱)。
    const auto reapply_fg_intensity = [&attr, &bold, &dim]() {
        if ((attr & kNativeAttrFgMask) == 0) {
            return;
        }
        if (dim) {
            attr = static_cast<std::uint16_t>(attr & ~platform::kNativeFgIntensity);  // 压暗优先,亮色也压
        } else if (bold) {
            attr = static_cast<std::uint16_t>(attr | platform::kNativeFgIntensity);  // 加粗补亮,标准色升亮
        }
        // 两者都没置:保留色号自带的那档(90-97 的亮色不被抹)
    };
    for (std::size_t i = 0; i < codes.size(); ++i) {
        const int code = codes[i];
        if (code == 0) {
            attr = 0;  // 复位即"默认属性"记号,落盘时换控制台默认
            bold = false;
            dim = false;
        } else if (code == 1) {
            // 1 与 2 互斥、后者胜:conhost 的 VT 引擎只有一个强度槽,先 faint
            // 后 bold 最终按 bold 渲染。跨序列黏连的 dim("2;37"...未复位..."1;31")
            // 若不清掉,亮红会被压成暗红,与 VT 路画面分叉。
            bold = true;
            dim = false;
            reapply_fg_intensity();
        } else if (code == 2) {
            dim = true;
            bold = false;
            reapply_fg_intensity();
        } else if (code == 22) {
            bold = false;
            dim = false;
            reapply_fg_intensity();
        } else if (code >= 30 && code <= 37) {
            attr = static_cast<std::uint16_t>((attr & ~kNativeAttrFgMask) | AnsiFgBits(code - 30, false));
            reapply_fg_intensity();
        } else if (code >= 90 && code <= 97) {
            attr = static_cast<std::uint16_t>((attr & ~kNativeAttrFgMask) | AnsiFgBits(code - 90, true));
            reapply_fg_intensity();
        } else if (code == 39) {
            attr = static_cast<std::uint16_t>(attr & ~kNativeAttrFgMask);
        } else if (code >= 40 && code <= 47) {
            attr = static_cast<std::uint16_t>((attr & ~kNativeAttrBgMask) | AnsiBgBits(code - 40, false));
        } else if (code >= 100 && code <= 107) {
            attr = static_cast<std::uint16_t>((attr & ~kNativeAttrBgMask) | AnsiBgBits(code - 100, true));
        } else if (code == 49) {
            attr = static_cast<std::uint16_t>(attr & ~kNativeAttrBgMask);
        } else if (code == 38 || code == 48) {
            const bool background = code == 48;
            if (i + 1 >= codes.size()) {
                continue;
            }
            if (codes[i + 1] == 5 && i + 2 < codes.size()) {
                const RgbTriplet rgb = Xterm256Rgb(codes[i + 2]);
                const std::uint16_t bits = NearestNativeBits(rgb, background);
                attr = static_cast<std::uint16_t>(
                    background ? ((attr & ~kNativeAttrBgMask) | bits) : ((attr & ~kNativeAttrFgMask) | bits));
                if (!background) {
                    reapply_fg_intensity();
                }
                i += 2;
            } else if (codes[i + 1] == 2 && i + 4 < codes.size()) {
                const RgbTriplet rgb{codes[i + 2], codes[i + 3], codes[i + 4]};
                const std::uint16_t bits = NearestNativeBits(rgb, background);
                attr = static_cast<std::uint16_t>(
                    background ? ((attr & ~kNativeAttrBgMask) | bits) : ((attr & ~kNativeAttrFgMask) | bits));
                if (!background) {
                    reapply_fg_intensity();
                }
                i += 4;
            } else {
                // 形状不认得:整段忽略(不吃后续位,免得把别的码误当颜色)。
            }
        }
        // 其余码(斜体/下划线/反显等)忽略:footer 行不用,conhost 16 色
        // 属性也表达不了,丢了不影响字符本体。
    }
}

}  // namespace

InlineFrameDiffStats QueueInlineFrameDiff(platform::TerminalBatch& batch,
                                          const InlineFrame* previous,
                                          const InlineFrame& next, int origin_y) {
    InlineFrameDiffStats stats;
    bool cursor_hidden = false;
    const auto hide_cursor = [&]() {
        if (!cursor_hidden) {
            batch.HideCursor();
            cursor_hidden = true;
        }
    };
    const std::size_t old_size = previous == nullptr ? 0 : previous->rows.size();
    stats.compared_rows = (std::max)(old_size, next.rows.size());

    const std::vector<InlineRowChange> changes = ComputeInlineRowChanges(previous, next);
    stats.changed_rows = changes.size();
    for (const InlineRowChange& change : changes) {
        hide_cursor();
        const int y = origin_y + static_cast<int>(change.row);
        if (change.hard_clear) {
            batch.ClearRowHardFrom(change.clear_x, y, change.clear_end - change.clear_x);
        } else {
            batch.ClearRowFrom(change.clear_x, y, change.clear_end - change.clear_x);
        }
        if (change.write_x >= 0) {
            batch.MoveTo(change.write_x, y);
            batch.Write(change.text);
        }
    }

    stats.cursor_changed = previous == nullptr || previous->cursor_x != next.cursor_x ||
                           previous->cursor_row != next.cursor_row;
    stats.emitted = stats.changed_rows > 0 || stats.cursor_changed;
    if (stats.emitted) {
        hide_cursor();
        batch.MoveTo(next.cursor_x, origin_y + next.cursor_row);
        batch.ShowCursor();
    }
    return stats;
}

namespace {

// 簇首码点解码:SplitUtf8Graphemes 吐出的簇首必是合法 UTF-8 序列(坏字节
// 自立一簇),宽松折出码点与簇首序列的字节数。构建器、字节回退判定、光标
// 列折算三处共用同一把,免得各写一份走了样。
struct DecodedHead {
    char32_t cp = 0;
    std::size_t len = 1;  // 簇首 UTF-8 序列字节数
};

DecodedHead DecodeHeadCodepoint(std::string_view seg, std::size_t at) {
    const unsigned char lead = static_cast<unsigned char>(seg[at]);
    std::size_t len = 1;
    char32_t cp = lead;
    if ((lead & 0xE0U) == 0xC0U) {
        cp = lead & 0x1FU;
        len = 2;
    } else if ((lead & 0xF0U) == 0xE0U) {
        cp = lead & 0x0FU;
        len = 3;
    } else if ((lead & 0xF8U) == 0xF0U) {
        cp = lead & 0x07U;
        len = 4;
    }
    for (std::size_t k = 1; k < len && at + k < seg.size(); ++k) {
        cp = (cp << 6) | (static_cast<unsigned char>(seg[at + k]) & 0x3FU);
    }
    return DecodedHead{cp, len};
}

// 这枚簇在原生 cell 模型里占几格:量宽两列的簇两格;非 BMP 恒两格打代理
// 对(CHAR_INFO 一格一 UTF-16 码元的编码硬约束)——量宽一列的非 BMP 也
// 两格,多出的一格由"逻辑列宽 vs 物理格数"分离账折算(NativeColumnFor
// Logical),不许用它冒充量宽。
int NativeCellWidth(const Utf8Grapheme& glyph, char32_t head_cp) {
    return (glyph.width >= 2 || head_cp >= 0x10000) ? 2 : 1;
}

}  // namespace

std::vector<platform::NativeRowCell> BuildNativeRowCells(std::string_view utf8_text, int cell_count,
                                                         bool* utf16_lossy) {
    std::vector<platform::NativeRowCell> cells;
    if (utf16_lossy != nullptr) {
        *utf16_lossy = false;
    }
    if (cell_count <= 0) {
        return cells;
    }
    cells.reserve(static_cast<std::size_t>(cell_count));
    std::uint16_t attr = 0;  // 默认属性记号
    bool bold = false;
    bool dim = false;
    const auto mark_lossy = [utf16_lossy] {
        if (utf16_lossy != nullptr) {
            *utf16_lossy = true;
        }
    };
    int logical_used = 0;  // 已占逻辑列(VT 口径;cell_count 是逻辑预算)
    std::size_t i = 0;
    while (i < utf8_text.size()) {
        if (utf8_text[i] == '\x1b' && i + 1 < utf8_text.size() && utf8_text[i + 1] == '[') {
            // CSI 序列整段吃掉:只有 'm' 结尾的动属性,别的(光标/擦除类,
            // 正常不会出现在行文本里)一文不加、直接跳过。
            std::size_t j = i + 2;
            while (j < utf8_text.size()) {
                const unsigned char ch = static_cast<unsigned char>(utf8_text[j++]);
                if (ch >= 0x40U && ch <= 0x7EU) {
                    break;
                }
            }
            if (j <= utf8_text.size() && j > i + 2) {
                const char final_ch = utf8_text[j - 1];
                if (final_ch == 'm') {
                    ApplySgrParams(attr, bold, dim, utf8_text.substr(i + 2, j - 1 - (i + 2)));
                }
            }
            i = j;
            continue;
        }
        // 纯文本段(到下一个 CSI 或串尾)按字素簇产格。样式段天然是簇
        // 边界——调用方拼行时样式总在词边界,极端输入下"样式插进簇中间"
        // 会把簇割开按两簇算,注释见头文件。
        const std::size_t seg_end = utf8_text.find("\x1b[", i + 1);
        const std::size_t seg_len = (seg_end == std::string_view::npos ? utf8_text.size() : seg_end) - i;
        const std::string_view seg = utf8_text.substr(i, seg_len);
        for (const Utf8Grapheme& glyph : SplitUtf8Graphemes(seg)) {
            const DecodedHead head = DecodeHeadCodepoint(seg, glyph.begin);
            char32_t cp = head.cp;
            if (glyph.len > head.len) {
                mark_lossy();  // 多码点簇:跟随码点进不了 cell,字节回退路接手
            }
            if ((cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) {
                cp = 0xFFFD;  // 孤立代理/超范围:替换,保住 UTF-16 合法性
                mark_lossy();
            }
            if (glyph.width <= 0) {
                // 孤立零宽簇:不静默丢(§9.2)——占一格画可见回退,但几何
                // 与共享量宽分叉,报 lossy 让调用方走字节回退路。
                mark_lossy();
                if (static_cast<int>(cells.size()) >= cell_count) {
                    break;  // 物理帽(零宽不耗逻辑预算,防无界生长)
                }
                cells.push_back(platform::NativeRowCell{cp, attr});
                continue;
            }
            // 整簇截断按逻辑账判(与 VT 折行同一把尺):逻辑预算装不下整簇
            // 才截,编码开销(窄非 BMP 多占的格)不劈行尾。
            if (logical_used + glyph.width > cell_count) {
                break;
            }
            logical_used += glyph.width;
            const int cell_width = NativeCellWidth(glyph, cp);
            if (cell_width == 2) {
                cells.push_back(platform::NativeRowCell{
                    cp, static_cast<std::uint16_t>(attr | platform::kNativeCellLeading)});
                cells.push_back(platform::NativeRowCell{
                    cp, static_cast<std::uint16_t>(attr | platform::kNativeCellTrailing)});
            } else {
                cells.push_back(platform::NativeRowCell{cp, attr});
            }
        }
        i += seg_len;
        if (logical_used >= cell_count) {
            break;  // 逻辑预算满:后面的段装不进任何有宽簇,不再空转
        }
    }
    // 尾部补默认属性空格至少铺满逻辑清写宽度——直写整行(新文本 + 残段
    // 清空)一发落盘,这就是"擦行 + 落字"合并成一次 WriteConsoleOutput 的
    // 那一步。文本物理格数超出预算时(窄非 BMP 的编码开销)文本自身已盖
    // 过清写区,不再补。已知边角:旧行窄非 BMP 更多时,其超出新行物理末
    // 端的代理半格可能留残影,下一拍重画自愈(帧 diff 按逻辑账并清写区)。
    while (static_cast<int>(cells.size()) < cell_count) {
        cells.push_back(platform::NativeRowCell{U' ', 0});
    }
    return cells;
}

bool NativeRowNeedsByteFallback(std::string_view utf8_text) {
    std::size_t i = 0;
    while (i < utf8_text.size()) {
        if (utf8_text[i] == '\x1b' && i + 1 < utf8_text.size() && utf8_text[i + 1] == '[') {
            std::size_t j = i + 2;
            while (j < utf8_text.size()) {
                const unsigned char ch = static_cast<unsigned char>(utf8_text[j++]);
                if (ch >= 0x40U && ch <= 0x7EU) {
                    break;
                }
            }
            i = j;
            continue;
        }
        const std::size_t seg_end = utf8_text.find("\x1b[", i + 1);
        const std::size_t seg_len = (seg_end == std::string_view::npos ? utf8_text.size() : seg_end) - i;
        const std::string_view seg = utf8_text.substr(i, seg_len);
        for (const Utf8Grapheme& glyph : SplitUtf8Graphemes(seg)) {
            const DecodedHead head = DecodeHeadCodepoint(seg, glyph.begin);
            if (glyph.len > head.len) {
                return true;  // 多码点簇:跟随码点进不了 cell
            }
            if ((head.cp >= 0xD800 && head.cp <= 0xDFFF) || head.cp > 0x10FFFF) {
                return true;  // 坏代理/超范围:可见替换分叉几何
            }
            if (glyph.width <= 0) {
                return true;  // 孤立零宽:占格与零宽几何分叉
            }
        }
        i += seg_len;
    }
    return false;
}

int NativeColumnForLogical(std::string_view utf8_text, int logical_column) {
    if (logical_column <= 0) {
        return 0;
    }
    int logical = 0;
    int physical = 0;
    std::size_t i = 0;
    while (i < utf8_text.size()) {
        if (utf8_text[i] == '\x1b' && i + 1 < utf8_text.size() && utf8_text[i + 1] == '[') {
            std::size_t j = i + 2;
            while (j < utf8_text.size()) {
                const unsigned char ch = static_cast<unsigned char>(utf8_text[j++]);
                if (ch >= 0x40U && ch <= 0x7EU) {
                    break;
                }
            }
            i = j;
            continue;  // 配色段不占列
        }
        const std::size_t seg_end = utf8_text.find("\x1b[", i + 1);
        const std::size_t seg_len = (seg_end == std::string_view::npos ? utf8_text.size() : seg_end) - i;
        const std::string_view seg = utf8_text.substr(i, seg_len);
        for (const Utf8Grapheme& glyph : SplitUtf8Graphemes(seg)) {
            const DecodedHead head = DecodeHeadCodepoint(seg, glyph.begin);
            if (glyph.width > 0) {
                if (logical >= logical_column) {
                    return physical;  // 光标落在这簇之前:到此为止
                }
                logical += glyph.width;
                physical += NativeCellWidth(glyph, head.cp);
            } else {
                physical += 1;  // 零宽回退格(该行实际走字节路,防御记账)
            }
        }
        i += seg_len;
    }
    return physical;  // 超出文本逻辑宽:按物理末尾算
}

bool PaintInlineFrameNativeRows(const InlineFrame* previous, const InlineFrame& next, int origin_y,
                                std::size_t* painted_rows, std::size_t* byte_fallback_rows) {
    if (painted_rows != nullptr) {
        *painted_rows = 0;
    }
    if (byte_fallback_rows != nullptr) {
        *byte_fallback_rows = 0;
    }
    const std::vector<InlineRowChange> changes = ComputeInlineRowChanges(previous, next);
    // 帧级判定(先定路再落笔):哪行直写、哪行字节回退,算清了才动笔。
    // 字节回退行存在而非真 console(GetScreenInfo 探不到)时一字节不写、
    // 整帧交 legacy——字节不落两遍。
    const auto is_byte_row = [](const InlineRowChange& change) {
        return change.write_x >= 0 && NativeRowNeedsByteFallback(change.text);
    };
    bool has_byte_rows = false;
    for (const InlineRowChange& change : changes) {
        if (is_byte_row(change)) {
            has_byte_rows = true;
            break;
        }
    }
    if (has_byte_rows && !platform::GetScreenInfo().has_value()) {
        return false;
    }
    std::size_t written = 0;
    std::size_t byte_written = 0;
    for (const InlineRowChange& change : changes) {
        if (is_byte_row(change)) {
            continue;
        }
        const int y = origin_y + static_cast<int>(change.row);
        const int clear_count = change.clear_end - change.clear_x;
        if (clear_count <= 0) {
            continue;
        }
        if (change.write_x < 0) {
            // 只清不写:整段默认属性空格直写(hard/soft 之别在直写路里同为
            //"铺默认空格"——footer 行不带背景色,两种清行的视觉结果一致)。
            const std::vector<platform::NativeRowCell> blanks = BuildNativeRowCells(std::string_view(), clear_count);
            if (!platform::WriteNativeRow(change.clear_x, y, blanks.data(), static_cast<int>(blanks.size()))) {
                return false;
            }
            ++written;
            continue;
        }
        // 旧行比新行更靠左的那段先铺空格(合并清写区间的左半边),再从
        // write_x 直写"新文本 + 尾部空格"。
        const int lead_blanks = change.write_x - change.clear_x;
        if (lead_blanks > 0) {
            const std::vector<platform::NativeRowCell> blanks = BuildNativeRowCells(std::string_view(), lead_blanks);
            if (!platform::WriteNativeRow(change.clear_x, y, blanks.data(), static_cast<int>(blanks.size()))) {
                return false;
            }
        }
        bool lossy = false;
        const std::vector<platform::NativeRowCell> cells =
            BuildNativeRowCells(change.text, change.clear_end - change.write_x, &lossy);
        if (lossy) {
            return false;  // 防御:判定与构建器若走了样,整帧退 legacy
        }
        if (!platform::WriteNativeRow(change.write_x, y, cells.data(), static_cast<int>(cells.size()))) {
            return false;
        }
        ++written;
    }
    // 字节回退行(cell 模型装不下的多码点簇/孤立零宽/坏代理)按 legacy
    // 语义清行 + 落字:UTF-8 原文全保真,支持合成渲染的终端自己画,不静默
    // 丢附标(Unicode emoji 治理单 §9.2)。光标会被挪到该行末——这是直写
    // 路"不挪光标"合同的有界例外,只在装不下整簇的行发生;帧末由调用方
    // 一笔 SetCursorPos 权威钉回。emoji 常驻 composer 时,别的脏行照直写,
    // 不再整帧全量退字节路。
    for (const InlineRowChange& change : changes) {
        if (!is_byte_row(change)) {
            continue;
        }
        const int y = origin_y + static_cast<int>(change.row);
        const int clear_count = change.clear_end - change.clear_x;
        if (change.hard_clear) {
            platform::ClearRowHardFrom(change.clear_x, y, clear_count);
        } else {
            platform::ClearRowFrom(change.clear_x, y, clear_count);
        }
        if (change.write_x >= 0 && !change.text.empty()) {
            platform::SetCursorPos(change.write_x, y);
            TermOut() << change.text;
            TermOut().flush();
        }
        ++byte_written;
    }
    if (painted_rows != nullptr) {
        *painted_rows = written + byte_written;
    }
    if (byte_fallback_rows != nullptr) {
        *byte_fallback_rows = byte_written;
    }
    return true;
}

InlineFrameNativePlan PlanInlineFrameNativePaint(const InlineFrame* previous, const InlineFrame& next) {
    InlineFrameNativePlan plan;
    const std::size_t old_size = previous == nullptr ? 0 : previous->rows.size();
    plan.compared_rows = (std::max)(old_size, next.rows.size());
    for (const InlineRowChange& change : ComputeInlineRowChanges(previous, next)) {
        ++plan.changed_rows;
        if (change.write_x >= 0 && NativeRowNeedsByteFallback(change.text)) {
            ++plan.byte_fallback_rows;
        } else {
            ++plan.native_rows;
        }
    }
    return plan;
}

std::size_t WorkingHighlightGlyph(std::size_t beat, const std::vector<int>& glyph_widths) {
    std::size_t total_cells = 0;
    for (const int width : glyph_widths) {
        if (width > 0) {
            total_cells += static_cast<std::size_t>(width);
        }
    }
    if (total_cells == 0) {
        return kActivityHighlightNone;  // 空标签(或全是零宽字):没字可亮
    }
    const std::size_t cell = beat % total_cells;  // 走到尽头按总格数回绕
    std::size_t covered = 0;
    for (std::size_t i = 0; i < glyph_widths.size(); ++i) {
        const std::size_t width = glyph_widths[i] > 0 ? static_cast<std::size_t>(glyph_widths[i]) : 0;
        if (cell < covered + width) {
            return i;  // 光落在这一格;宽字双格都归它(第二格=同字第二拍)
        }
        covered += width;
    }
    return kActivityHighlightNone;  // 防御:格账与宽度表对不上时不亮
}

bool TurnActivityRowChanged(std::string_view old_label, long long old_seconds, bool old_interrupted,
                            std::size_t old_highlight,
                            std::string_view new_label, long long new_seconds, bool new_interrupted,
                            std::size_t new_highlight) {
    return old_seconds != new_seconds || old_interrupted != new_interrupted || old_label != new_label ||
           old_highlight != new_highlight;
}

ViewportRevealPlan ComputeViewportReveal(int buffer_height, int viewport_y, int viewport_height, int top_row,
                                         int rows_needed) {
    ViewportRevealPlan plan;
    if (rows_needed <= 0 || buffer_height <= 0) {
        return plan;
    }
    const int window_rows = viewport_height > 0 ? viewport_height : buffer_height;
    int viewport_bottom = viewport_y + window_rows - 1;
    if (viewport_bottom > buffer_height - 1) {
        viewport_bottom = buffer_height - 1;  // 防御:窗口报得比缓冲还长,按缓冲算
    }
    const int needed_bottom = top_row + rows_needed - 1;
    int overflow = needed_bottom - viewport_bottom;
    if (overflow <= 0) {
        return plan;  // 已经在可视区里,一笔都不动
    }
    const int room_below = buffer_height - 1 - viewport_bottom;
    plan.pan_rows = room_below > 0 ? (std::min)(overflow, room_below) : 0;
    plan.scroll_rows = overflow - plan.pan_rows;
    return plan;
}

FooterResizeRecoveryPlan ComputeFooterResizeRecovery(
    int previous_top_row, int previous_input_row, int current_cursor_row,
    const std::vector<int>& previous_row_widths, std::size_t input_row_index,
    int input_cursor_column, int current_width) {
    FooterResizeRecoveryPlan plan;
    plan.top_row = (std::max)(0, previous_top_row);
    plan.rows_to_clear = static_cast<int>(previous_row_widths.size());
    if (current_width <= 0 || previous_row_widths.empty()) {
        return plan;
    }

    // 经典控制台改 buffer 宽时不一定 reflow；光标行未动便说明旧绝对账仍真。
    if (current_cursor_row == previous_input_row) {
        return plan;
    }

    const auto wrapped_rows = [current_width](int display_width) {
        const int cells = (std::max)(0, display_width);
        return (std::max)(1, (cells + current_width - 1) / current_width);
    };
    const std::size_t safe_input_index = (std::min)(input_row_index, previous_row_widths.size());
    int rows_before_input = 0;
    for (std::size_t i = 0; i < safe_input_index; ++i) {
        rows_before_input += wrapped_rows(previous_row_widths[i]);
    }
    const int cursor_wrap_rows = (std::max)(0, input_cursor_column) / current_width;
    plan.top_row = (std::max)(0, current_cursor_row - rows_before_input - cursor_wrap_rows);
    plan.rows_to_clear = 0;
    for (const int width : previous_row_widths) {
        plan.rows_to_clear += wrapped_rows(width);
    }
    plan.cursor_reflowed = true;
    return plan;
}

// ---------------------------------------------------------------------------
// TUI 排版基件(TUI 界面美化单批 0):frame::* 三助手。纯函数,零 IO、零
// 写死 ANSI、零内嵌文案——颜色全从 Theme 字段来,文案全由调用方递。
// ---------------------------------------------------------------------------

namespace frame {

namespace {

// plain 探针:与全仓同一把尺(theme.reset 空串 = plain/no-color/T3 降级,
// 见 format_utils.cpp FormatContextBreakdown 等处先例)。
bool IsPlainTheme(const Theme& theme) {
    return theme.reset.empty();
}

// 三档边框字符。UTF-8 字节串手写(与 divider.cpp 同一待遇,不引宽字符
// 机器):Light 是 U+2500 族,Double 是 U+2550 族,Ascii 纯 7 位。
struct BorderChars {
    const char* horizontal;
    const char* vertical;
    const char* top_left;
    const char* top_right;
    const char* bottom_left;
    const char* bottom_right;
    std::size_t unit_bytes;  // horizontal 单枚字节数(竖线/角同宽族)
};

constexpr BorderChars kAsciiBorder{"-", "|", "+", "+", "+", "+", 1};
constexpr BorderChars kLightBorder{"\xe2\x94\x80", "\xe2\x94\x82", "\xe2\x94\x8c", "\xe2\x94\x90",
                                   "\xe2\x94\x94", "\xe2\x94\x98", 3};
constexpr BorderChars kDoubleBorder{"\xe2\x95\x90", "\xe2\x95\x91", "\xe2\x95\x94", "\xe2\x95\x97",
                                    "\xe2\x95\x9a", "\xe2\x95\x9d", 3};

const BorderChars& BorderFor(BoxStyle style) {
    switch (style.flavor) {
        case BoxStyle::Flavor::Ascii:
            return kAsciiBorder;
        case BoxStyle::Flavor::Double:
            return kDoubleBorder;
        case BoxStyle::Flavor::Light:
        default:
            return kLightBorder;
    }
}

std::string RepeatUnit(const char* unit, std::size_t bytes, int count) {
    if (count <= 0) {
        return {};
    }
    std::string out;
    out.reserve(bytes * static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        out.append(unit, bytes);
    }
    return out;
}

// 颜色包裹:color 空串(或 plain 主题)时原样返回,一个转义字节不加。
std::string Colorize(const std::string& color, std::string_view text, const Theme& theme) {
    if (color.empty()) {
        return std::string{text};
    }
    return color + std::string{text} + theme.reset;
}

// 一行"带 ANSI 的文本 + 自己记的显示宽"——框内补空格按 cols 算,不回头
// 量含转义的字节串(ANSI 零宽,量了必错)。
struct RowOut {
    std::string text;
    int cols = 0;
};

// 内容行包框:上下边框(标题嵌上边框),左右各一格衬空,竖线 frame_border
// 色。width 是整行显示宽预算(含边框共 4 列开销);<= 0 按内容自适应。
// plain(隐藏装饰)时不包框:标题独立成行,内容行原样返回,预算无关。
std::vector<std::string> WrapInBox(const std::vector<RowOut>& content, std::string_view title,
                                   const Theme& theme, const BorderChars& border, int width) {
    int inner = width - 4;  // 两侧"竖线 + 衬空"共 4 列
    if (inner <= 0) {
        inner = 0;
        for (const RowOut& row : content) {
            inner = (std::max)(inner, row.cols);
        }
        inner = (std::max)(inner, static_cast<int>(DisplayWidthUtf8(std::string{title})) + 3);
    }
    int actual_inner = inner;
    for (const RowOut& row : content) {
        actual_inner = (std::max)(actual_inner, row.cols);
    }
    std::vector<std::string> lines;
    if (IsPlainTheme(theme)) {
        // 隐藏装饰:不画框、不塞一个转义字节,标题降为独立内容行。
        if (!title.empty()) {
            lines.emplace_back(title);
        }
        for (const RowOut& row : content) {
            lines.push_back(row.text);
        }
        return lines;
    }
    // 内容行在竖线之间是 `" " + actual_inner + " "` 共 actual_inner + 2 列,
    // 上下横线跨度(span)须与之等宽,右角 ┐/┘ 才能与右竖线 │ 严丝合缝同列闭合。
    const int span = actual_inner + 2;
    std::string top = theme.frame_border + border.top_left;
    if (title.empty() || span < 4) {
        top += RepeatUnit(border.horizontal, border.unit_bytes, span);
    } else {
        std::string shown_title{title};
        int shown_cols = static_cast<int>(DisplayWidthUtf8(shown_title));
        if (shown_cols > span - 3) {
            shown_title = TruncateUtf8ToDisplayWidth(shown_title, span - 3);
            shown_cols = static_cast<int>(DisplayWidthUtf8(shown_title));
        }
        if (shown_cols <= 0) {
            top += RepeatUnit(border.horizontal, border.unit_bytes, span);
        } else {
            const int tail = span - shown_cols - 3;
            top += RepeatUnit(border.horizontal, border.unit_bytes, 1) + " " +
                   Colorize(theme.frame_title, shown_title, theme) + " " +
                   RepeatUnit(border.horizontal, border.unit_bytes, (std::max)(0, tail));
        }
    }
    top += border.top_right + theme.reset;
    lines.push_back(std::move(top));
    const std::string v = theme.frame_border;
    const std::string v_reset = theme.reset;
    for (const RowOut& row : content) {
        const int pad = (std::max)(0, actual_inner - row.cols);
        lines.push_back(v + border.vertical + " " + row.text +
                        std::string(static_cast<std::size_t>(pad), ' ') + " " + border.vertical +
                        v_reset);
    }
    lines.push_back(theme.frame_border + border.bottom_left +
                    RepeatUnit(border.horizontal, border.unit_bytes, span) + border.bottom_right +
                    theme.reset);
    return lines;
}

// FieldAccent -> 主题色(单子 5.3:错误/统计/Pass/Skip 全用既有语义位,不
// 另立色)。
const std::string& AccentColor(FieldAccent accent, const Theme& theme) {
    switch (accent) {
        case FieldAccent::Muted:
            return theme.row_muted;
        case FieldAccent::Error:
            return theme.error;
        case FieldAccent::Stats:
            return theme.stats;
        case FieldAccent::Pass:
            return theme.table_pass;
        case FieldAccent::Skip:
            return theme.table_skip;
        case FieldAccent::Title:
            return theme.frame_title;
        case FieldAccent::None:
        default:
            return theme.row_value;
    }
}

const std::string& ToneColor(CellTone tone, const Theme& theme) {
    static const std::string kNoColor;
    switch (tone) {
        case CellTone::Pass:
            return theme.table_pass;
        case CellTone::Fail:
            return theme.error;  // fail 不另立色,走 error(单子 5.3)
        case CellTone::Skip:
            return theme.table_skip;
        case CellTone::Normal:
        default:
            return kNoColor;  // Normal = 默认前景,不包色
    }
}

// 单元格对齐:数值列右对齐(补在前,右端跨行对齐);其余左对齐补在后;
// 末列左对齐时不补尾随空格(裸输出不带看不见的尾巴),但仍按列宽截断
// ——窄预算削过的列,末列内容不许撑破框。
std::string AlignCell(std::string_view cell, int col_width, bool align_right, bool is_last) {
    if (align_right) {
        return format::AlignRight(cell, col_width);
    }
    if (is_last) {
        const std::string text{cell};
        if (static_cast<int>(DisplayWidthUtf8(text)) <= col_width) {
            return text;
        }
        return TruncateUtf8ToDisplayWidth(text, col_width);
    }
    return format::AlignLeft(cell, col_width);
}

}  // namespace

std::vector<std::string> RenderList(std::string_view title, const std::vector<ListRow>& rows,
                                    const Theme& theme, BoxStyle style, int width) {
    if (rows.empty()) {
        return {};  // 空态文案由调用方递(不新增 i18n 键的合同)
    }
    const bool plain = IsPlainTheme(theme);
    // 内容预算:整行宽减去装框开销(竖线+衬空共 4 列);plain 无框全给。
    const int budget = width > 0 ? width - (plain ? 0 : 4) : 0;
    int label_width = 0;
    for (const ListRow& row : rows) {
        label_width = (std::max)(label_width, static_cast<int>(DisplayWidthUtf8(row.label)));
    }
    if (budget > 0) {
        // label 列帽:预算的三分之一(下限 8),超了截断保字头。
        label_width = (std::min)(label_width, (std::max)(8, budget / 3));
    }
    std::vector<RowOut> content;
    content.reserve(rows.size());
    for (const ListRow& row : rows) {
        std::string bullet;
        switch (row.bullet) {
            case Bullet::User:
                // "•"(U+2022) 的 UTF-8 手写,与边框字符同一待遇。
                bullet = plain ? std::string("- ")
                               : Colorize(theme.list_bullet_user, "\xe2\x80\xa2", theme) + " ";
                break;
            case Bullet::Project:
                bullet = plain ? std::string("- ")
                               : Colorize(theme.list_bullet_project, "\xe2\x80\xa2", theme) + " ";
                break;
            case Bullet::None:
            default:
                bullet = "  ";
                break;
        }
        const int bullet_cols = 2;  // 项目符 + 一格空,三档同宽
        const std::string label_cell = format::AlignLeft(row.label, label_width);
        const int value_cols = static_cast<int>(DisplayWidthUtf8(row.value));
        const int hint_cols = static_cast<int>(DisplayWidthUtf8(row.hint));
        // 宽预算下装不下时先丢 hint,再截 value(保字头)。
        bool keep_hint = !row.hint.empty();
        if (budget > 0 && keep_hint &&
            value_cols + 2 + hint_cols > budget - bullet_cols - label_width - 2) {
            keep_hint = false;
        }
        std::string value_text = row.value;
        if (budget > 0) {
            const int room =
                budget - bullet_cols - label_width - 2 - (keep_hint ? 2 + hint_cols : 0);
            if (value_cols > room) {
                value_text = TruncateUtf8ToDisplayWidth(row.value, (std::max)(0, room));
            }
        }
        std::string line = bullet + Colorize(theme.row_label, label_cell, theme) + "  " +
                           Colorize(theme.row_value, value_text, theme);
        int cols = bullet_cols + label_width + 2 + static_cast<int>(DisplayWidthUtf8(value_text));
        if (keep_hint) {
            line += "  " + Colorize(theme.key_hint, row.hint, theme);
            cols += 2 + hint_cols;
        }
        content.push_back(RowOut{std::move(line), cols});
    }
    return WrapInBox(content, title, theme, BorderFor(style), width);
}

std::vector<std::string> RenderTable(std::string_view title, const std::vector<TableColumn>& columns,
                                     const std::vector<TableRow>& rows, const Theme& theme,
                                     BoxStyle style, int width) {
    if (columns.empty() || rows.empty()) {
        return {};
    }
    const bool plain = IsPlainTheme(theme);
    const int budget = width > 0 ? width - (plain ? 0 : 4) : 0;
    // 列宽 = max(表头, 各行该列, min_width),显示列口径。
    std::vector<int> col_widths(columns.size(), 0);
    for (std::size_t c = 0; c < columns.size(); ++c) {
        col_widths[c] = (std::max)(col_widths[c],
                                   static_cast<int>(DisplayWidthUtf8(columns[c].header)));
        col_widths[c] = (std::max)(col_widths[c], columns[c].min_width);
        for (const TableRow& row : rows) {
            if (c < row.cells.size()) {
                col_widths[c] =
                    (std::max)(col_widths[c], static_cast<int>(DisplayWidthUtf8(row.cells[c])));
            }
        }
    }
    if (budget > 0) {
        // 总宽超预算:从最宽列起逐列削 1(削到 3 保底),短列不动。
        const int sep_total = static_cast<int>(columns.size() - 1) * 2;
        int total = sep_total;
        for (const int w : col_widths) {
            total += w;
        }
        while (total > budget) {
            std::size_t widest = 0;
            for (std::size_t c = 1; c < col_widths.size(); ++c) {
                if (col_widths[c] > col_widths[widest]) {
                    widest = c;
                }
            }
            if (col_widths[widest] <= 3) {
                break;  // 全列都到保底还超:不再削,交给终端折行(极端窄屏)
            }
            --col_widths[widest];
            --total;
        }
    }
    std::vector<RowOut> content;
    // 表头行整行走 table_header 色("首列加粗"是数据行的事,见表下)。列间
    // 两格;表头的行宽 = 各列宽 + 列间格。
    {
        std::string line;
        int cols = 0;
        for (std::size_t c = 0; c < columns.size(); ++c) {
            if (c > 0) {
                line += "  ";
                cols += 2;
            }
            const std::string aligned =
                AlignCell(columns[c].header, col_widths[c], /*align_right=*/false,
                          /*is_last=*/c + 1 == columns.size());
            line += Colorize(theme.table_header, aligned, theme);
            cols += static_cast<int>(DisplayWidthUtf8(aligned));
        }
        content.push_back(RowOut{std::move(line), cols});
        if (plain) {
            // 颜色没了,分隔感由一条 "-" 横线顶上(divider 的 Ascii 档字符)。
            content.push_back(RowOut{RepeatUnit("-", 1, cols), cols});
        }
    }
    static const std::string kEmptyCell;
    for (const TableRow& row : rows) {
        std::string line;
        int cols = 0;
        for (std::size_t c = 0; c < columns.size(); ++c) {
            if (c > 0) {
                line += "  ";
                cols += 2;
            }
            const std::string& cell = c < row.cells.size() ? row.cells[c] : kEmptyCell;
            const CellTone tone = c < row.tones.size() ? row.tones[c] : CellTone::Normal;
            const std::string aligned =
                AlignCell(cell, col_widths[c], columns[c].align_right,
                          /*is_last=*/c + 1 == columns.size());
            if (c == 0) {
                // 首列加粗(单子 5.1):走 row_label(主题里配的是加粗档)。
                line += Colorize(theme.row_label, aligned, theme);
            } else {
                line += Colorize(ToneColor(tone, theme), aligned, theme);
            }
            cols += static_cast<int>(DisplayWidthUtf8(aligned));
        }
        content.push_back(RowOut{std::move(line), cols});
    }
    return WrapInBox(content, title, theme, BorderFor(style), width);
}

std::vector<std::string> RenderKeyValues(std::string_view title, const std::vector<Field>& fields,
                                         const Theme& theme, BoxStyle style, int width) {
    if (fields.empty()) {
        return {};
    }
    const bool plain = IsPlainTheme(theme);
    const int budget = width > 0 ? width - (plain ? 0 : 4) : 0;
    int key_width = 0;
    for (const Field& field : fields) {
        key_width = (std::max)(key_width, static_cast<int>(DisplayWidthUtf8(field.key)));
    }
    if (budget > 0) {
        key_width = (std::min)(key_width, (std::max)(8, budget / 3));
    }
    std::vector<RowOut> content;
    content.reserve(fields.size());
    for (const Field& field : fields) {
        const std::string key_cell = format::AlignLeft(field.key, key_width);
        std::string value_text = field.value;
        int cols = key_width + 2;
        if (budget > 0) {
            const int room = budget - cols;
            if (static_cast<int>(DisplayWidthUtf8(field.value)) > room) {
                value_text = TruncateUtf8ToDisplayWidth(field.value, (std::max)(0, room));
            }
        }
        const std::string line = Colorize(theme.row_label, key_cell, theme) + "  " +
                                 Colorize(AccentColor(field.accent, theme), value_text, theme);
        cols += static_cast<int>(DisplayWidthUtf8(value_text));
        content.push_back(RowOut{line, cols});
    }
    return WrapInBox(content, title, theme, BorderFor(style), width);
}

namespace {

// 框内多行文本清洗:规整换行(\r\n / 孤立 \r -> \n)、制表符展成四格空白(防终
// 端 tab stop 与显示列宽失步撑歪右竖线)、ESC 显式化成 "^["(防未信任入参里的转
// 义序列篡改确认框)、其余 C0 控制字符与 DEL 折成单格空格。
std::string SanitizeValueForBox(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(raw[i]);
        if (ch == '\r') {
            if (i + 1 < raw.size() && raw[i + 1] == '\n') {
                continue;
            }
            out.push_back('\n');
            continue;
        }
        if (ch == '\n') {
            out.push_back('\n');
            continue;
        }
        if (ch == '\t') {
            out += "    ";
            continue;
        }
        if (ch == 0x1bU) {
            out += "^[";
            continue;
        }
        if (ch < 0x20U || ch == 0x7fU) {
            out.push_back(' ');
            continue;
        }
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

std::vector<std::string> SplitValueLogicalLines(const std::string& text) {
    if (text.empty()) {
        return {std::string()};
    }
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

bool IsPathOrArgBreakDelimiter(char32_t cp) {
    return cp == U'/' || cp == U'\\' || cp == U'=' || cp == U';' || cp == U',';
}

// 单条逻辑行在框内按 max_width 软折行:
//   1. 优先在空白处断行(不把 public/app.js 这类词/文件名从中间劈成 app.j + s),
//      断行处的单个分隔空格吞掉,使续行与首行 value 左端严齐;
//   2. 整行无空格的超长路径/参数串,在后半段优先沿 '/' '\' '=' ';' ',' 之后断;
//   3. 仍无断点(纯连续长串/CJK)按字素簇边界断,绝不劈半个宽字或拆组合序列。
std::vector<std::string> WrapLogicalLineSmart(const std::string& utf8_line, int max_width) {
    if (max_width <= 0 || utf8_line.empty()) {
        return {utf8_line};
    }
    const std::u32string line = Utf8ToUtf32(utf8_line);
    if (line.empty()) {
        return {std::string()};
    }
    const std::vector<GraphemeCluster> clusters = SplitGraphemes(line);
    if (clusters.empty()) {
        return {std::string()};
    }

    std::vector<std::string> rows;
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
            const std::size_t begin_cp = clusters[seg_start].begin;
            rows.push_back(Utf32ToUtf8(line.substr(begin_cp)));
            break;
        }

        // 溢出点恰好是空格:前段已是完整词边界,吃掉这枚分隔空格即可。
        if (clusters[end_idx].end - clusters[end_idx].begin == 1 &&
            line[clusters[end_idx].begin] == U' ') {
            const std::size_t begin_cp = clusters[seg_start].begin;
            const std::size_t end_cp = clusters[end_idx].begin;
            rows.push_back(Utf32ToUtf8(line.substr(begin_cp, end_cp - begin_cp)));
            idx = end_idx + 1;
            continue;
        }

        // 优先级 1:回看本段最后一个空白(前提是空白前至少有一枚非空白簇)。
        std::size_t space_break = clusters.size();
        bool has_non_space = false;
        for (std::size_t k = seg_start; k < end_idx; ++k) {
            const bool is_space =
                (clusters[k].end - clusters[k].begin == 1 && line[clusters[k].begin] == U' ');
            if (!is_space) {
                has_non_space = true;
            } else if (has_non_space) {
                space_break = k;
            }
        }
        if (space_break < end_idx) {
            const std::size_t begin_cp = clusters[seg_start].begin;
            const std::size_t end_cp = clusters[space_break].begin;
            rows.push_back(Utf32ToUtf8(line.substr(begin_cp, end_cp - begin_cp)));
            idx = space_break + 1;
            continue;
        }

        // 优先级 2:无空格超长路径/参数,在后半段找 '/' '\' '=' ';' ',' 并在其后断行。
        std::size_t delim_break = clusters.size();
        int prefix_cols = 0;
        for (std::size_t k = seg_start; k + 1 < end_idx; ++k) {
            prefix_cols += clusters[k].width;
            if (prefix_cols >= max_width / 2 &&
                clusters[k].end - clusters[k].begin == 1 &&
                IsPathOrArgBreakDelimiter(line[clusters[k].begin])) {
                delim_break = k;
            }
        }
        if (delim_break < end_idx) {
            const std::size_t begin_cp = clusters[seg_start].begin;
            const std::size_t end_cp = clusters[delim_break].end;
            rows.push_back(Utf32ToUtf8(line.substr(begin_cp, end_cp - begin_cp)));
            idx = delim_break + 1;
            continue;
        }

        // 优先级 3:字素簇边界硬断(保宽字与组合序列完整)。
        const std::size_t begin_cp = clusters[seg_start].begin;
        const std::size_t end_cp = clusters[end_idx].begin;
        rows.push_back(Utf32ToUtf8(line.substr(begin_cp, end_cp - begin_cp)));
        idx = end_idx;
    }

    if (rows.empty()) {
        rows.emplace_back();
    }
    return rows;
}

}  // namespace

std::vector<std::string> RenderKeyValuesWrapped(std::string_view title, const std::vector<Field>& fields,
                                                const Theme& theme, BoxStyle style, int width,
                                                int max_value_lines) {
    if (fields.empty()) {
        return {};
    }
    const bool plain = IsPlainTheme(theme);
    const int budget = width > 0 ? width - (plain ? 0 : 4) : 0;
    int key_width = 0;
    for (const Field& field : fields) {
        key_width = (std::max)(key_width, static_cast<int>(DisplayWidthUtf8(field.key)));
    }
    if (budget > 0 && key_width > 0) {
        key_width = (std::min)(key_width, (std::max)(8, budget / 3));
    }

    const int prefix_cols = key_width > 0 ? key_width + 2 : 0;
    const int room = budget > 0 ? (std::max)(1, budget - prefix_cols) : 0;
    const std::string blank_key(static_cast<std::size_t>(key_width), ' ');

    std::vector<RowOut> content;
    int max_row_cols = 0;
    for (const Field& field : fields) {
        const std::string clean_value = SanitizeValueForBox(field.value);
        const std::vector<std::string> logical_lines = SplitValueLogicalLines(clean_value);
        std::vector<std::string> visual_lines;
        for (const std::string& logical : logical_lines) {
            std::vector<std::string> wrapped = WrapLogicalLineSmart(logical, room);
            visual_lines.insert(visual_lines.end(),
                                std::make_move_iterator(wrapped.begin()),
                                std::make_move_iterator(wrapped.end()));
        }
        if (visual_lines.empty()) {
            visual_lines.emplace_back();
        }
        if (max_value_lines > 0 && static_cast<int>(visual_lines.size()) > max_value_lines) {
            visual_lines.resize(static_cast<std::size_t>(max_value_lines));
            std::string& last = visual_lines.back();
            if (room > 0) {
                if (room <= 3) {
                    last = std::string("...").substr(0, static_cast<std::size_t>(room));
                } else if (static_cast<int>(DisplayWidthUtf8(last)) > room - 3) {
                    last = TruncateUtf8ToDisplayWidth(last, room - 3) + "...";
                } else {
                    last += "...";
                }
            } else {
                last += "...";
            }
        }

        const std::string& value_color = AccentColor(field.accent, theme);
        for (std::size_t i = 0; i < visual_lines.size(); ++i) {
            const std::string& seg = visual_lines[i];
            const int seg_cols = static_cast<int>(DisplayWidthUtf8(seg));
            std::string line;
            if (key_width > 0) {
                if (i == 0 && !field.key.empty()) {
                    const std::string key_cell = format::AlignLeft(field.key, key_width);
                    line = Colorize(theme.row_label, key_cell, theme) + "  ";
                } else {
                    line = blank_key + "  ";
                }
            }
            line += Colorize(value_color, seg, theme);
            const int cols = prefix_cols + seg_cols;
            max_row_cols = (std::max)(max_row_cols, cols);
            content.push_back(RowOut{std::move(line), cols});
        }
    }

    int box_width = width;
    if (!plain && width > 0) {
        int natural_inner = max_row_cols;
        if (!title.empty()) {
            natural_inner =
                (std::max)(natural_inner, static_cast<int>(DisplayWidthUtf8(std::string{title})) + 3);
        }
        box_width = (std::min)(width, (std::max)(5, natural_inner + 4));
    }
    return WrapInBox(content, title, theme, BorderFor(style), box_width);
}

}  // namespace lubancode::cli::frame

}  // namespace lubancode::cli
