#include "cli/format_utils.hpp"

#include "cli/grapheme.hpp"  // SplitUtf8Graphemes/SplitGraphemes:WrapStatusRows 的簇宽度账
#include "cli/line_editor.hpp"  // Utf8ToUtf32:WrapStatusRows 的解码

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <utility>

#include "agent/context.hpp"       // AutoCompactTriggerLine:自动压缩线与触发同一只(§〇.1)
#include "cli/context_tracker.hpp"  // kAutoCompactThresholdPercent
#include "cli/divider.hpp"          // divider::line:占用卡片分隔线收口(排版批 6)
#include "cli/i18n.hpp"

namespace lubancode::cli {

std::string FormatTokenCount(std::int64_t n) {
    if (n < 10000) {
        return std::to_string(n);  // 负数也走这条:原样打出来,不猜
    }
    if (n < 1000000) {
        // 一位小数 k,四舍五入;尾随 .0 省略(10000 -> "10k",10500 -> "10.5k")。
        const std::int64_t tenths = std::llround(static_cast<double>(n) / 100.0);
        std::string out = std::to_string(tenths / 10);
        if (tenths % 10 != 0) {
            out += "." + std::to_string(tenths % 10);
        }
        return out + "k";
    }
    // 两位小数 M,四舍五入;尾随 0 逐位省略(1000000 -> "1M",1049999 ->
    // "1.05M",1500000 -> "1.5M")。
    const std::int64_t hundredths = std::llround(static_cast<double>(n) / 10000.0);
    std::string out = std::to_string(hundredths / 100);
    const std::int64_t frac = hundredths % 100;
    if (frac != 0) {
        out += ".";
        out += static_cast<char>('0' + frac / 10);
        if (frac % 10 != 0) {
            out += static_cast<char>('0' + frac % 10);
        }
    }
    return out + "M";
}

std::string FormatTokenCount(std::optional<std::int64_t> n) {
    return n ? FormatTokenCount(*n) : "未知（溢出）";
}

std::string StatusLineModeSegment(ConfirmMode mode) {
    // i18n:标签与提示分别进表。
    const std::string label = ConfirmModeLabel(mode);
    return "⏵⏵ " + label + " " + tr("status.shift_tab_hint");
}

std::string StatusLineInfoSegment(const std::string& model, int context_percent,
                                   std::int64_t used_tokens, std::int64_t window_tokens) {
    std::string out;
    if (!model.empty()) {
        out += " · " + model;
    }
    out += " · context " + (context_percent >= 0 ? std::to_string(context_percent) : std::string("?")) + "%";
    if (used_tokens != 0) {
        out += " (" + FormatTokenCount(used_tokens >= 0 ? std::optional<std::int64_t>(used_tokens) : std::nullopt) +
               "/" + FormatTokenCount(window_tokens >= 0 ? std::optional<std::int64_t>(window_tokens) : std::nullopt) + ")";
    }
    return out;
}

std::string BuildStatusLineText(ConfirmMode mode, const std::string& model, int context_percent,
                                 std::int64_t used_tokens, std::int64_t window_tokens) {
    return StatusLineModeSegment(mode) + StatusLineInfoSegment(model, context_percent, used_tokens, window_tokens);
}

StatusPanelData WithContextUpdate(StatusPanelData data, int context_percent, std::int64_t used_tokens,
                                  std::int64_t window_tokens, bool measured, const std::string& cache_note) {
    data.context_percent = context_percent;
    data.used_tokens = used_tokens;
    data.window_tokens = window_tokens;
    data.context_stale = !measured;
    data.cache_note = cache_note;
    return data;
}

std::vector<StatusPanelSegment> BuildStatusPanelSegments(
    const std::vector<std::string>& items, ConfirmMode mode, const StatusPanelData& data) {
    std::vector<StatusPanelSegment> out;
    out.reserve(items.size() + 2);
    // REC 标记:录制中恒挂第一段,不进 items 配置(见 StatusPanelData::rec 注释)。
    if (!data.rec.empty()) {
        out.push_back({"rec", data.rec});
    }
    // 旧值前缀:最近一次请求没带回 usage 时,context/tokens 两段的数字还是
    // 上一次的实测,前缀 ~ 提醒"不是本次新数"(见 StatusPanelData::context_stale)。
    const char* stale_mark = data.context_stale ? "~" : "";
    // WT 房名:住在隔离 worktree 里恒挂一段,不进 items 配置(理由见
    // StatusPanelData::worktree 注释)。纯文本 "WT <名字>"。
    if (!data.worktree.empty()) {
        out.push_back({"worktree", "WT " + data.worktree});
    }
    // 工具调用后端档(PTC 单):非空恒挂一段,不进 items 配置(理由见
    // StatusPanelData::tools 注释)。纯文本 "tools <档>"。
    if (!data.tools.empty()) {
        out.push_back({"tools", "tools " + data.tools});
    }
    // Plan 模式标记(只读研究硬闸单):非空恒挂一段,不进 items 配置(理由
    // 见 StatusPanelData::plan_mode 注释)。纯文本 "plan"。
    if (!data.plan_mode.empty()) {
        out.push_back({"plan", data.plan_mode});
    }
    // goal/loop 会话状态段(goal 单合流):非空恒挂一段,不进 items 配置
    // (理由见 StatusPanelData::goal_loop 注释)。文字应用层拼好递进来。
    if (!data.goal_loop.empty()) {
        out.push_back({"goal_loop", data.goal_loop});
    }
    // 后台命令任务段(background 管理面单):非空恒挂一段,不进 items 配置
    //(理由见 StatusPanelData::background 注释)。文字应用层拼好递进来。
    if (!data.background.empty()) {
        out.push_back({"background", data.background});
    }
    for (const std::string& key : items) {
        std::string text;
        if (key == "permission_mode") {
            text = StatusLineModeSegment(mode);
        } else if (key == "model") {
            text = data.model;
        } else if (key == "cwd") {
            text = data.cwd;
        } else if (key == "git_branch") {
            text = data.git_branch;
        } else if (key == "context") {
            text = std::string(stale_mark) + "context " +
                (data.context_percent >= 0 ? std::to_string(data.context_percent) : std::string("?")) + "%";
        } else if (key == "tokens") {
            if (data.used_tokens != 0) {
                // 缓存注记(缓存诊断单):cached_tokens 有则"缓存命中 X(Y%)",
                // 没有则"缓存未报告"——不拿含糊的 0% 糊人。空串(一次实测都
                // 没有)整段不挂。
                text = std::string(stale_mark) +
                    FormatTokenCount(data.used_tokens >= 0 ? std::optional<std::int64_t>(data.used_tokens) : std::nullopt) + "/" +
                    FormatTokenCount(data.window_tokens >= 0 ? std::optional<std::int64_t>(data.window_tokens) : std::nullopt);
                if (!data.cache_note.empty()) {
                    text += " · " + data.cache_note;
                }
            }
        } else if (key == "provider") {
            if (!data.provider.empty()) {
                text = "provider " + data.provider;
            }
        } else if (key == "effort") {
            if (!data.effort.empty()) {
                text = "effort " + data.effort;
            }
        }
        if (!text.empty()) {
            out.push_back({key, std::move(text)});
        }
    }
    return out;
}

std::string BuildStatusPanelText(const std::vector<std::string>& items,
                                 std::string_view separator, ConfirmMode mode,
                                 const StatusPanelData& data) {
    const auto segments = BuildStatusPanelSegments(items, mode, data);
    std::string out;
    for (std::size_t i = 0; i < segments.size(); ++i) {
        if (i > 0) {
            out += separator;
        }
        out += segments[i].text;
    }
    return out;
}

std::string CompactStatusPath(std::string_view path, int max_width) {
    if (max_width <= 0) {
        return {};
    }
    const std::string full(path);
    if (static_cast<int>(DisplayWidthUtf8(full)) <= max_width) {
        return full;
    }

    const std::size_t slash = path.find_last_of("/\\");
    const std::string_view leaf = slash == std::string_view::npos ? path : path.substr(slash + 1);
    const char separator = path.find('\\') != std::string_view::npos ? '\\' : '/';
    std::string root;
    if (path.size() >= 3 && path[1] == ':' && (path[2] == '/' || path[2] == '\\')) {
        root = std::string(path.substr(0, 3));
    } else if (!path.empty() && (path.front() == '/' || path.front() == '\\')) {
        root.assign(1, path.front());
    }

    std::string compact = root + "…" + separator + std::string(leaf);
    if (static_cast<int>(DisplayWidthUtf8(compact)) <= max_width) {
        return compact;
    }
    compact = "…" + std::string(1, separator) + std::string(leaf);
    return TruncateUtf8ToDisplayWidth(compact, max_width);
}

std::string StreamHintText(bool plain) {
    return tr(plain ? "stream.hint.plain" : "stream.hint");
}

std::string BuildCacheNote(const ContextTracker& tracker, bool last_usage_reported) {
    // 状态栏缓存注记:显示"最近一次请求"的命中,不显示会话累计——累计
    // 分母每轮都重复加进过去所有输入,数字越大越接近 100%,容易误读成
    // "每轮都 99%"。单轮口径才对应"现在这一下花了多少钱"。
    if (!tracker.last_total_input_projection()) return FormatTokenCount(std::nullopt);
    if (*tracker.last_total_input_projection() <= 0) {
        return {};  // 一次实测都没有:整段不挂
    }
    if (tracker.last_cache_read_tokens() > 0) {
        const int percent = tracker.last_cache_hit_percent();
        return (tracker.current_estimated() ? tr("status.cache_previous") : std::string()) +
               trf("status.cache_note_hit", FormatTokenCount(tracker.last_cache_read_tokens()),
                   percent >= 0 ? std::to_string(percent) : std::string("?"));
    }
    if (!last_usage_reported) {
        return tr("status.cache_note_not_reported");
    }
    const auto& history = tracker.cache_request_history();
    // C2:usage 在场而读取明细缺席——读取量未知,写"缓存明细未报",
    // 不冒充 0%(零命中与"没报明细"两码事)。
    if (!history.empty() && history.back().miss_kind == ContextTracker::CacheMissKind::CacheDetailUnreported) {
        return tr("status.cache_note_detail_unreported");
    }
    if (!history.empty() && history.back().anomalous) {
        return tr("status.cache_note_anomalous");
    }
    // 问题 9:零命中先看本地视角——最近一笔诊断说本地前缀稳定而 provider
    // 报零,明写"上游未命中",不让人误以为是自己多发几条冲掉了缓存。
    if (!history.empty() && history.back().diagnostics_present &&
        history.back().miss_kind == ContextTracker::CacheMissKind::UpstreamMiss) {
        return tr("status.cache_note_upstream_miss");
    }
    const auto enabled = tracker.server_prefix_caching();
    if (enabled.has_value() && !*enabled) {
        return tr("status.cache_note_disabled");
    }
    return tr("status.cache_note_zero");
}

std::string CacheMissKindLabel(ContextTracker::CacheMissKind kind) {
    switch (kind) {
        case ContextTracker::CacheMissKind::Hit:
            return tr("cmd.context.cache_miss.hit");
        case ContextTracker::CacheMissKind::FirstRequest:
            return tr("cmd.context.cache_miss.first");
        case ContextTracker::CacheMissKind::EpochBreak:
            return tr("cmd.context.cache_miss.epoch_break");
        case ContextTracker::CacheMissKind::UpstreamMiss:
            return tr("cmd.context.cache_miss.upstream");
        case ContextTracker::CacheMissKind::Unreported:
            return tr("cmd.context.cache_miss.unreported");
        case ContextTracker::CacheMissKind::CacheDetailUnreported:
            return tr("cmd.context.cache_miss.detail_unreported");
        case ContextTracker::CacheMissKind::Unknown:
            return std::string();  // 诊断未随行:显示层另行说明,不猜
    }
    return std::string();
}

std::string BuildCacheDiagSegment(const ContextTracker::CacheRequestRecord& record) {
    // 问题 9 的本地前缀视角段:只拼 epoch/追加律/稳定前缀/分型/wire 字节
    // 这些"账",不碰任何正文。诊断没随行(单测/单发路径)整段只说一句
    // "诊断未随行",不拿默认值编故事。
    if (!record.diagnostics_present) {
        return tr("cmd.context.cache_diag_absent");
    }
    std::vector<std::string> parts;
    if (record.epoch_break_reason.empty()) {
        parts.push_back(trf("cmd.context.cache_diag_epoch", record.cache_epoch));
    } else {
        parts.push_back(trf("cmd.context.cache_diag_epoch_broken", record.cache_epoch,
                            record.epoch_break_reason));
    }
    parts.push_back(record.prefix_append_only ? tr("cmd.context.cache_diag_append")
                                              : tr("cmd.context.cache_diag_broken"));
    parts.push_back(trf("cmd.context.cache_diag_stable", record.stable_prefix_messages, record.total_messages));
    const std::string miss = CacheMissKindLabel(record.miss_kind);
    if (!miss.empty() && record.miss_kind != ContextTracker::CacheMissKind::Hit) {
        // 命中不必再念一遍(行首的"命中 X(Y%)"就是它);miss 分型才点名。
        parts.push_back(miss);
    }
    if (record.wire_common_prefix_bytes >= 0) {
        parts.push_back(trf("cmd.context.cache_diag_wire", record.wire_common_prefix_bytes));
    }
    std::string out;
    for (const auto& part : parts) {
        if (!out.empty()) {
            out += " · ";
        }
        out += part;
    }
    return out;
}

std::vector<std::string> BuildCacheRequestHistoryLines(const ContextTracker& tracker) {
    // 逐请求缓存命中(问题 5):一行 = 一次带回 usage 的 provider 请求,
    // 不是一轮用户问答。按外层用户轮次分组,"用户轮次""模型请求""工具
    // 调用"三种计数各叫各名。环形缓冲只留最近 kCacheHistorySize 次,总账
    // (total_model_requests)说总数。
    // 问题 9:每行再跟一段本地前缀视角(见 BuildCacheDiagSegment),窗口
    // 末尾添一行分型小计——命中率抖动时断在哪层一眼可辨。
    std::vector<std::string> lines;
    const auto& history = tracker.cache_request_history();
    if (history.empty()) {
        return lines;
    }
    // 窗口内覆盖的用户轮次数:历史按时间序,同 turn_id 连续,换号即换轮。
    std::size_t turn_count = 0;
    std::string previous_turn;
    bool has_turn = false;
    for (const auto& record : history) {
        if (!has_turn || record.turn_id != previous_turn) {
            ++turn_count;
            previous_turn = record.turn_id;
            has_turn = true;
        }
    }
    lines.push_back(std::string("  ") + trf("cmd.context.cache_history_header", history.size()));
    lines.push_back(std::string("  ") + trf("cmd.context.cache_history_counts", turn_count, history.size()));
    if (history.size() >= ContextTracker::kCacheHistorySize) {
        lines.push_back(std::string("  ") + trf("cmd.context.cache_history_capped",
                                                ContextTracker::kCacheHistorySize, tracker.total_model_requests()));
    }
    // 分组:同 turn_id 连续成组;标签查登记账,查不到按"未登记/轮次不明"
    // 措辞,不猜内容。
    std::string current_turn;
    bool in_group = false;
    for (const auto& record : history) {
        if (!in_group || record.turn_id != current_turn) {
            current_turn = record.turn_id;
            in_group = true;
            if (current_turn.empty()) {
                lines.push_back(std::string("    ") + tr("cmd.context.cache_history_turn_unknown"));
            } else {
                const ContextTracker::UserTurnLabel* label = tracker.FindTurnLabel(current_turn);
                if (label != nullptr) {
                    lines.push_back(std::string("    ") +
                                    trf("cmd.context.cache_history_turn", label->ordinal, label->turn_id,
                                        label->label.empty() ? tr("cmd.context.cache_history_turn_nolabel")
                                                             : label->label));
                } else {
                    lines.push_back(std::string("    ") + trf("cmd.context.cache_history_turn_plain", current_turn));
                }
            }
        }
        const std::string diag = BuildCacheDiagSegment(record);
        if (record.unreported) {
            // usage 都没回:缺测另记。
            lines.push_back(std::string("      ") +
                            trf("cmd.context.cache_history_row_unreported", record.step_index + 1, diag));
        } else if (record.hit_percent() < 0) {
            // usage 在场而比例算不得(读取明细未报/账目异常):数字在案,
            // 比例不冒充——C2/C4 的显示合同。
            lines.push_back(std::string("      ") +
                            trf("cmd.context.cache_history_row_no_ratio", record.step_index + 1, diag));
        } else {
            lines.push_back(std::string("      ") +
                            trf("cmd.context.cache_history_row", record.step_index + 1,
                                FormatTokenCount(record.input_tokens), FormatTokenCount(record.cache_read_tokens),
                                std::to_string(record.hit_percent()), diag));
        }
    }
    // 分型小计:窗口内有诊断账才出这行,各类计数用短词,断在本地还是
    // 上游一望即知。全部行都"诊断未随行"就不出,免得空账占屏。
    {
        std::size_t hits = 0;
        std::size_t firsts = 0;
        std::size_t breaks = 0;
        std::size_t upstream = 0;
        std::size_t unreported = 0;
        std::size_t detail_unreported = 0;
        std::size_t anomalous = 0;
        bool any_diag = false;
        for (const auto& record : history) {
            if (record.anomalous) {
                // 异常样本单列一笔(C4):数字在行里,比例不认它。
                ++anomalous;
            }
            if (!record.diagnostics_present) {
                continue;
            }
            any_diag = true;
            switch (record.miss_kind) {
                case ContextTracker::CacheMissKind::Hit:
                    ++hits;
                    break;
                case ContextTracker::CacheMissKind::FirstRequest:
                    ++firsts;
                    break;
                case ContextTracker::CacheMissKind::EpochBreak:
                    ++breaks;
                    break;
                case ContextTracker::CacheMissKind::UpstreamMiss:
                    ++upstream;
                    break;
                case ContextTracker::CacheMissKind::Unreported:
                    ++unreported;
                    break;
                case ContextTracker::CacheMissKind::CacheDetailUnreported:
                    ++detail_unreported;
                    break;
                case ContextTracker::CacheMissKind::Unknown:
                    break;
            }
        }
        if (any_diag) {
            std::string tally;
            const auto append = [&tally](const std::string& label, std::size_t count) {
                if (count == 0) {
                    return;
                }
                if (!tally.empty()) {
                    tally += " · ";
                }
                tally += label + " " + std::to_string(count);
            };
            append(tr("cmd.context.cache_miss.hit"), hits);
            append(tr("cmd.context.cache_miss.first"), firsts);
            append(tr("cmd.context.cache_miss.epoch_break"), breaks);
            append(tr("cmd.context.cache_miss.upstream"), upstream);
            append(tr("cmd.context.cache_miss.unreported"), unreported);
            append(tr("cmd.context.cache_miss.detail_unreported"), detail_unreported);
            append(tr("cmd.context.cache_miss.anomalous"), anomalous);
            lines.push_back(std::string("  ") + trf("cmd.context.cache_history_tally", tally));
        }
    }
    return lines;
}

namespace {

// 显示列宽:ASCII 一列,非 ASCII(这里的用途只有 CJK 标签,按全角)两列;
// UTF-8 续字节不算。够对齐几个中文标签用,不是通用 wcwidth。
std::size_t DisplayCols(const std::string& s) {
    std::size_t cols = 0;
    for (const unsigned char c : s) {
        if ((c & 0xC0) == 0x80) {
            continue;
        }
        cols += c < 0x80 ? std::size_t{1} : std::size_t{2};
    }
    return cols;
}

std::string PadRightCols(const std::string& s, std::size_t cols) {
    const std::size_t w = DisplayCols(s);
    return w >= cols ? s : s + std::string(cols - w, ' ');
}

std::string PadLeftCols(const std::string& s, std::size_t cols) {
    const std::size_t w = DisplayCols(s);
    return w >= cols ? s : std::string(cols - w, ' ') + s;
}

// 占窗口百分比,四舍五入;窗口为 0 一律 0(不除零),超 100 钉在 100。
int PercentOfWindow(std::size_t part, std::size_t window) {
    if (window == 0) {
        return 0;
    }
    if (part >= window) {
        return 100;
    }
    const int pct =
        static_cast<int>(static_cast<double>(part) / static_cast<double>(window) * 100.0 + 0.5);
    return pct > 100 ? 100 : pct;
}

std::string RepeatGlyph(const char* glyph, int count) {
    std::string out;
    for (int i = 0; i < count; ++i) {
        out += glyph;
    }
    return out;
}

// 条形图:实心格数 = 占窗口比例 * 宽度四舍五入,超宽截断打满;窗口为 0
// 全空。plain 用 #/-,别的主题用 █/░。
std::string BuildBar(std::size_t part, std::size_t window, int width, bool plain) {
    if (width <= 0) {
        return {};
    }
    int filled = 0;
    if (window > 0 && part >= window) {
        filled = width;
    } else if (window > 0) {
        const double ratio = static_cast<double>(part) / static_cast<double>(window);
        filled = static_cast<int>(ratio * width + 0.5);
        filled = std::clamp(filled, 0, width);
    }
    return RepeatGlyph(plain ? "#" : "█", filled) + RepeatGlyph(plain ? "-" : "░", width - filled);
}

std::string TokenText(std::size_t tokens) {
    // Keep a wide observed/estimated count intact instead of turning it into a
    // negative signed value merely to use the compact display formatter.
    return std::in_range<std::int64_t>(tokens)
        ? FormatTokenCount(static_cast<std::int64_t>(tokens)) : std::to_string(tokens);
}

}  // namespace

std::vector<std::string> FormatContextBreakdown(std::size_t sys_tokens_in, std::size_t tools_tokens_in,
                                                 std::size_t history_tokens_est, std::int64_t cache_read_tokens,
                                                 std::size_t window_tokens, std::optional<std::size_t> measured_used_tokens,
                                                 const Theme& theme, int bar_width, int cache_hit_percent,
                                                 const ContextBreakdownDetail* detail, bool current_estimated) {
    // plain 主题全部字段是空串,拿 reset 当探针(真主题 reset 恒非空)。
    const bool plain = theme.reset.empty();
    if (bar_width < 0) {
        bar_width = 0;
    }

    // 系统提示、工具定义每轮固定,token 由调用方按全库统一口径
    // (agent::EstimateUtf8Tokens:ASCII 4 字符约 1 token,非 ASCII 每字约
    // 1.5 token)算好传进来,数字前带 ~ 提醒是估的。
    const std::size_t sys_tokens = sys_tokens_in;
    const std::size_t tools_tokens = tools_tokens_in;

    // measured_used_tokens 是 tracker 实测(最近一次请求的 input+cache_read+
    // cache_creation+output),只要发过一轮请求就是精确值,是唯一该信的数。
    // 有实测:总量直接用实测(不带 ~),历史 = max(0, 实测总量 - 系统 - 工具)
    //   反推——这样三分项之和恒等于实测总量,不再各估各的打架。
    // 没实测(实测=0,如刚启动):三项全退回字符估,整体标 ~。
    const bool have_measured = measured_used_tokens && *measured_used_tokens > 0 && !current_estimated;
    const auto add = [](std::size_t left, std::size_t right) -> std::optional<std::size_t> {
        if (left > (std::numeric_limits<std::size_t>::max)() - right) return std::nullopt;
        return left + right;
    };
    const auto sys_plus_tools = add(sys_tokens, tools_tokens);
    const std::optional<std::size_t> history_tokens = have_measured
        ? (sys_plus_tools ? std::optional<std::size_t>(*measured_used_tokens > *sys_plus_tools
                ? *measured_used_tokens - *sys_plus_tools : 0) : std::nullopt)
        : std::optional<std::size_t>(history_tokens_est);
    // 换链后的完整请求估算优先；旧尺分项只作参考，不再借旧实测反推历史。
    const std::optional<std::size_t> used = !measured_used_tokens ? std::nullopt
        : (have_measured || current_estimated) ? measured_used_tokens
        : (sys_plus_tools ? add(*sys_plus_tools, history_tokens_est) : std::nullopt);

    const std::string label_sys = tr("cmd.context.bd.system");
    const std::string label_tools = tr("cmd.context.bd.tools");
    const std::string label_history = tr("cmd.context.bd.history");
    const std::string label_used = tr("cmd.context.bd.used");
    const std::string label_threshold = tr("cmd.context.bd.threshold");
    const std::string label_remaining = tr("cmd.context.bd.remaining");

    // 精细分类明细(detail 非空才用):系统提示/工具定义两个粗桶的子行标签,
    // 外加缓冲/空闲两行。label_cols 的宽度账把它们也算进去——不然子行、
    // 新行跟顶层行对不齐,detail==nullptr 时这些标签压根不查表、不进
    // label_cols,旧九行输出的列宽一个字符不变。
    const std::string label_system_prompt_only = detail != nullptr ? tr("cmd.context.bd.system_prompt_only") : "";
    const std::string label_skills = detail != nullptr ? tr("cmd.context.bd.skills") : "";
    const std::string label_system_tools = detail != nullptr ? tr("cmd.context.bd.system_tools") : "";
    const std::string label_system_tools_deferred =
        detail != nullptr ? tr("cmd.context.bd.system_tools_deferred") : "";
    const std::string label_mcp_tools = detail != nullptr ? tr("cmd.context.bd.mcp_tools") : "";
    const std::string label_mcp_tools_deferred = detail != nullptr ? tr("cmd.context.bd.mcp_tools_deferred") : "";
    const std::string label_plugin_tools = detail != nullptr ? tr("cmd.context.bd.plugin_tools") : "";
    const std::string label_plugin_tools_deferred =
        detail != nullptr ? tr("cmd.context.bd.plugin_tools_deferred") : "";
    const std::string label_autocompact_buffer = detail != nullptr ? tr("cmd.context.bd.autocompact_buffer") : "";
    const std::string label_free_space = detail != nullptr ? tr("cmd.context.bd.free_space") : "";

    std::size_t label_cols = 0;
    for (const auto* label : {&label_sys, &label_tools, &label_history, &label_used, &label_threshold,
                               &label_remaining, &label_system_prompt_only, &label_skills, &label_system_tools,
                               &label_system_tools_deferred, &label_mcp_tools, &label_mcp_tools_deferred,
                               &label_plugin_tools, &label_plugin_tools_deferred, &label_autocompact_buffer,
                               &label_free_space}) {
        label_cols = (std::max)(label_cols, DisplayCols(*label));
    }
    label_cols += 2;                    // 标签与数字之间至少两个空格
    const std::size_t tok_cols = 9;     // "~204.8k" 这类数字列的宽度

    // estimated=true 时数字前带 ~(字符估);false 是实测/反推的确定值。
    const auto tok_cell = [&](std::optional<std::size_t> tokens, bool estimated) {
        if (!tokens) return PadRightCols(FormatTokenCount(std::nullopt), tok_cols);
        return PadRightCols(estimated ? "~" + TokenText(*tokens) : TokenText(*tokens), tok_cols);
    };
    const auto category_row = [&](const std::string& label, std::optional<std::size_t> tokens, bool estimated) {
        return "  " + PadRightCols(label, label_cols) + tok_cell(tokens, estimated) +
               (tokens ? BuildBar(*tokens, window_tokens, bar_width, plain)
                       : std::string(static_cast<std::size_t>(bar_width), '?')) + "  " +
               PadLeftCols(tokens ? std::to_string(PercentOfWindow(*tokens, window_tokens)) : "?", 3) + "%";
    };
    // 缩进子行(detail 明细专用):比顶层行多缩两格,数字/条形/百分比列同款
    // 对齐,一律按统一口径估(带 ~)——细分没有单独的"实测"通道。
    const auto sub_category_row = [&](const std::string& label, std::size_t tokens) {
        return "    " + PadRightCols(label, label_cols > 2 ? label_cols - 2 : label_cols) +
               tok_cell(tokens, /*estimated=*/true) + BuildBar(tokens, window_tokens, bar_width, plain) + "  " +
               PadLeftCols(std::to_string(PercentOfWindow(tokens, window_tokens)), 3) + "%";
    };

    std::vector<std::string> lines;
    // 占用卡片表头(排版批 6 收口):旧"── 组名 ──(窗口 N)"手拼横线按
    // 批 5a 同款裁量换掉——组名进标题、走 frame_title 档(其余分组在
    // session_commands 已进 frame 框顶标题),窗口注记跟排;plain 主题
    // frame_title 空串,纯文本标题。
    lines.push_back(theme.frame_title + tr("cmd.context.group.usage") + "(窗口 " + TokenText(window_tokens) +
                    ")" + theme.reset);
    // 系统提示/工具永远是字符估(可单独算,但口径仍是字符/3),带 ~。
    lines.push_back(category_row(label_sys, sys_tokens, /*estimated=*/true));
    if (detail != nullptr) {
        // 系统提示细分:正文与技能目录清单分开。
        lines.push_back(sub_category_row(label_system_prompt_only, detail->system_prompt_tokens));
        lines.push_back(sub_category_row(label_skills, detail->skills_tokens));
    }
    lines.push_back(category_row(label_tools, tools_tokens, /*estimated=*/true));
    if (detail != nullptr) {
        // 工具定义细分:按来源三分,mounted 恒画;deferred 三项全零就整组
        // 不画(没启用延迟挂载/全挂载了,没有"待检索"这回事)。
        lines.push_back(sub_category_row(label_system_tools, detail->system_tools_tokens));
        lines.push_back(sub_category_row(label_mcp_tools, detail->mcp_tools_tokens));
        // MCP 按 server 展开(截图里那个可展开列表的文本等价):比子行再缩两格,
        // 纯文本一行一个 server,不带条形——server 数常个位数,条形反而挤占
        // 空间。空表(未连 MCP / 全部延迟未挂载)不画这层。
        for (const auto& entry : detail->mcp_servers) {
            lines.push_back("      " + trf("cmd.context.bd.mcp_server_line", entry.server,
                                           std::to_string(entry.tool_count), TokenText(entry.tokens)));
        }
        lines.push_back(sub_category_row(label_plugin_tools, detail->plugin_tools_tokens));
        if (detail->system_tools_deferred_tokens > 0 || detail->mcp_tools_deferred_tokens > 0 ||
            detail->plugin_tools_deferred_tokens > 0) {
            lines.push_back(sub_category_row(label_system_tools_deferred, detail->system_tools_deferred_tokens));
            lines.push_back(sub_category_row(label_mcp_tools_deferred, detail->mcp_tools_deferred_tokens));
            lines.push_back(sub_category_row(label_plugin_tools_deferred, detail->plugin_tools_deferred_tokens));
        }
    }
    {
        // 历史:有实测是反推的确定值(不带 ~,行尾注明反推口径),无实测退字符估。
        std::string history_row = category_row(label_history, history_tokens, /*estimated=*/!have_measured);
        if (have_measured && history_tokens) {
            history_row += "  " + tr("cmd.context.bd.history_derived");
        }
        if (cache_read_tokens > 0 && !current_estimated) {
            // 命中率分母只取输入;没回报(-1)只摆命中量,不伪造 0%。
            history_row += cache_hit_percent >= 0
                               ? "   " + trf("cmd.context.bd.cache", FormatTokenCount(cache_read_tokens),
                                            std::to_string(cache_hit_percent))
                               : "   " + trf("cmd.context.bd.cache_no_ratio", FormatTokenCount(cache_read_tokens));
        }
        lines.push_back(std::move(history_row));
    }
    // 分隔线长度盖住"标签 + 数字 + 条形 + 百分比"那几列;字符统一走
    // divider::line(排版批 6 收口,plain 退 Ascii 同旧路)。
    const int sep_cols = static_cast<int>(label_cols + tok_cols) + bar_width + 6;
    lines.push_back("  " + divider::line(plain ? divider::Style::Ascii : divider::Style::Light, sep_cols));
    {
        std::string used_row = "  " + PadRightCols(label_used, label_cols) +
                               tok_cell(used, /*estimated=*/!have_measured) +
                               std::string(static_cast<std::size_t>(bar_width), ' ') + "  " +
                               PadLeftCols(used ? std::to_string(PercentOfWindow(*used, window_tokens)) : "?", 3) + "%";
        if (have_measured) {
            used_row += "   " + tr("cmd.context.bd.measured");
        }
        lines.push_back(std::move(used_row));
    }
    // 自动压缩线(§〇.1 用户定案):窗口×80% − 压缩提示词 4k − 压缩结果
    // 预留 8k,与 ContextTracker::ShouldAutoCompact / loop 的 projected 双闸
    // 同一只 AutoCompactTriggerLine——显示的线就是真触发的那条线。
    const std::size_t threshold_tokens = agent::AutoCompactTriggerLine(window_tokens);
    lines.push_back("  " + PadRightCols(label_threshold, label_cols) + TokenText(threshold_tokens) + "(" +
                    std::to_string(kAutoCompactThresholdPercent) + "%-" +
                    std::to_string((agent::kAutoCompactPromptReserveTokens +
                                    agent::kAutoCompactSummaryReserveTokens) / 1024) +
                    "k)");
    const std::optional<std::size_t> remaining = used
        ? std::optional<std::size_t>(window_tokens > *used ? window_tokens - *used : 0) : std::nullopt;
    lines.push_back("  " + PadRightCols(label_remaining, label_cols) +
                    (remaining ? TokenText(*remaining) : FormatTokenCount(std::nullopt)));
    if (detail != nullptr) {
        // 自动压缩缓冲 = 窗口 − 触发线(固定预留,压缩提示词+压缩结果那两笔
        // 加上 80% 参考线切掉的那一截);空闲空间 = 触发线 − 已用,下限钉 0
        // (已用越过触发线时该压缩的是历史,不是把这行打成负数)。两行的
        // 条形与百分比同样按窗口取,跟其余分类行同一套尺,能直接比大小。
        const std::size_t buffer_tokens = window_tokens > threshold_tokens ? window_tokens - threshold_tokens : 0;
        const std::optional<std::size_t> free_tokens = used
            ? std::optional<std::size_t>(threshold_tokens > *used ? threshold_tokens - *used : 0) : std::nullopt;
        lines.push_back(category_row(label_autocompact_buffer, buffer_tokens, /*estimated=*/false));
        lines.push_back(category_row(label_free_space, free_tokens, /*estimated=*/false));
    }
    lines.push_back("  " + (!measured_used_tokens ? FormatTokenCount(std::nullopt) :
        tr(current_estimated ? "cmd.context.note.compact_estimate" :
            (have_measured ? "cmd.context.bd.note.measured" : "cmd.context.bd.note.est"))));
    return lines;
}

// ---- 回合视觉收束:耗时人话与 turn footer(纯函数,单测主战场) --------

std::string FormatTurnDuration(std::int64_t milliseconds) {
    if (milliseconds < 0) {
        milliseconds = 0;
    }
    // 十秒内留一位小数(9.4s);十至五十九秒取整(42s)。
    if (milliseconds < 10'000) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.1fs", static_cast<double>(milliseconds) / 1000.0);
        return std::string(buf);
    }
    if (milliseconds < 60'000) {
        return std::to_string(milliseconds / 1000) + "s";
    }
    const std::int64_t total_seconds = milliseconds / 1000;
    const std::int64_t minutes = total_seconds / 60;
    const std::int64_t seconds_in_minute = total_seconds % 60;
    // 一小时以上 Xh Ym;一分钟以上 Xm Ys。
    if (minutes >= 60) {
        const std::int64_t hours = minutes / 60;
        return std::to_string(hours) + "h " + std::to_string(minutes % 60) + "m";
    }
    return std::to_string(minutes) + "m " + std::to_string(seconds_in_minute) + "s";
}

std::string FormatTurnFooterText(std::int64_t milliseconds, TurnFooterTone tone) {
    const std::string duration = FormatTurnDuration(milliseconds);
    switch (tone) {
        case TurnFooterTone::Stopped:
            return "Stopped after " + duration;
        case TurnFooterTone::Failed:
            return "Failed after " + duration;
        case TurnFooterTone::Worked:
            break;
    }
    return "Worked for " + duration;
}

namespace {

// 收口符:紧跟着前一个词的这些字符不许折在它们前头(P3-3 的右括号断行)。
bool IsWrapCloser(char32_t cp) {
    switch (cp) {
        case U')':
        case U']':
        case U'}':
        case U'>':
        case U'"':
        case U'%':
        case U'、':  // 、
        case U'。':  // 。
        case U'，':  // ，
        case U'：':  // ：
        case U'；':  // ；
        case U'！':  // ！
        case U'？':  // ？
        case U'〉':  // 〉
        case U'》':  // 》
        case U'】':  // 】
        case U'〕':  // 〕
        case U'”':  // ”
        case U'’':  // ’
            return true;
        default:
            return false;
    }
}

}  // namespace

std::vector<std::string> WrapStatusRows(const std::string& utf8, int width) {
    if (width <= 0 || utf8.empty()) {
        return {utf8};
    }
    // 先解码成"单元":ANSI 转义(零宽,黏在原位)、空格(唯一合法断点,
    // 断在它后面)、普通码点(按显示宽计)。收口符跟在非空格码点后时,
    // 断点只能挪到这串收口符再后面——贪心量行,放不下就退回上一个合法
    // 断点折行;一个合法断点都没有(词比整行宽)就不折,原样占一行。
    struct Unit {
        std::string bytes;
        int width = 0;
        bool is_space = false;
        bool break_after = false;  // 空格且其后不是收口符:这里可以折
    };
    std::vector<Unit> units;
    std::size_t i = 0;
    while (i < utf8.size()) {
        const unsigned char lead = static_cast<unsigned char>(utf8[i]);
        if (lead == 0x1b) {
            std::size_t end = i + 1;
            if (end < utf8.size() && utf8[end] == '[') {
                ++end;
                while (end < utf8.size() &&
                       (static_cast<unsigned char>(utf8[end]) < 0x40 ||
                        static_cast<unsigned char>(utf8[end]) > 0x7e)) {
                    ++end;
                }
                if (end < utf8.size()) {
                    ++end;  // 终止字节
                }
            }
            Unit unit;
            unit.bytes = utf8.substr(i, end - i);
            units.push_back(std::move(unit));
            i = end;
            continue;
        }
        // Unicode emoji 治理单 P1:普通文本按字素簇切成单元(ZWJ 序列/
        // 肤色/附标整簇一个 Unit),量宽与折行同 line_editor/terminal_frame
        // 一把尺——同一段 emoji 不许两处两种几何。段切到下一个 ESC 字节
        // 为止(裸 ESC 与 CSI 都由上面的转义分支接管);空格/全角空格都
        // 是单码点簇,断点资格看簇首即够。
        const std::size_t seg_end = utf8.find('\x1b', i + 1);
        const std::size_t seg_len = (seg_end == std::string::npos ? utf8.size() : seg_end) - i;
        const std::string_view seg = std::string_view(utf8).substr(i, seg_len);
        for (const Utf8Grapheme& glyph : SplitUtf8Graphemes(seg)) {
            const std::u32string decoded = Utf8ToUtf32(std::string(seg.substr(glyph.begin, glyph.len)));
            Unit unit;
            unit.bytes = std::string(seg.substr(glyph.begin, glyph.len));
            unit.width = glyph.width;  // 坏字节回退簇自带宽 1,与旧口径一致
            if (!decoded.empty()) {
                const std::vector<GraphemeCluster> clusters = SplitGraphemes(decoded);
                if (!clusters.empty()) {
                    unit.width = clusters.front().width;
                }
                unit.is_space = decoded[0] == U' ' || decoded[0] == U'　';
            }
            units.push_back(std::move(unit));
        }
        i += seg_len;
    }
    // 空格断点资格:其后紧跟收口符的空格不许当断点(收口符要跟上一个词)。
    for (std::size_t u = 0; u < units.size(); ++u) {
        if (!units[u].is_space) {
            continue;
        }
        const std::u32string next_cp = Utf8ToUtf32(u + 1 < units.size() ? units[u + 1].bytes : std::string());
        if (next_cp.empty() || !IsWrapCloser(next_cp[0])) {
            units[u].break_after = true;
        }
    }

    std::vector<std::string> rows;
    std::string current;
    int current_width = 0;
    // 最后一个可折空格在 current 里的字节下标、字节长与显示宽(全角空格
    // 占 3 字节 2 列,折行时整枚吃掉)。
    std::size_t last_break = std::string::npos;
    std::size_t last_break_bytes = 1;
    int last_break_width = 1;
    int width_at_break = 0;
    for (const Unit& unit : units) {
        if (current_width + unit.width > width && !current.empty()) {
            if (last_break != std::string::npos) {
                rows.push_back(current.substr(0, last_break));
                current = current.substr(last_break + last_break_bytes);
                current_width -= width_at_break + last_break_width;
                last_break = std::string::npos;
                // 折行后还超(词本身超宽):照加,不切。
            }
        }
        if (unit.is_space && current.empty()) {
            continue;  // 折行吃掉的行首空格不再补
        }
        if (unit.break_after) {
            last_break = current.size();
            last_break_bytes = unit.bytes.size();
            last_break_width = unit.width;
            width_at_break = current_width;
        }
        current += unit.bytes;
        current_width += unit.width;
    }
    if (!current.empty()) {
        rows.push_back(std::move(current));
    }
    if (rows.empty()) {
        rows.push_back(std::string());
    }
    return rows;
}

std::string FormatApprovalWaitNote(std::int64_t approval_wait_ms) {
    if (approval_wait_ms <= 0) {
        return std::string();
    }
    return " · waited " + FormatTurnDuration(approval_wait_ms) + " for approval";
}

std::string FormatRetryNote(int retry_count) {
    if (retry_count <= 0) {
        return std::string();
    }
    return trf("footer.retry_note", retry_count);
}

namespace format {

std::string AlignLeft(std::string_view text, int width) {
    if (width <= 0) {
        return std::string();
    }
    const std::string text_str{text};
    const int cols = static_cast<int>(DisplayWidthUtf8(text_str));
    if (cols >= width) {
        // 超宽:先截到 width(保字头,不劈宽字),截完恰好占满,不再补。
        return TruncateUtf8ToDisplayWidth(text_str, width);
    }
    return text_str + std::string(static_cast<std::size_t>(width - cols), ' ');
}

std::string AlignRight(std::string_view text, int width) {
    if (width <= 0) {
        return std::string();
    }
    const std::string text_str{text};
    const int cols = static_cast<int>(DisplayWidthUtf8(text_str));
    if (cols >= width) {
        // 同一把尺截断(保字头):右对齐列多是数字,真超宽保头不猜尾。
        return TruncateUtf8ToDisplayWidth(text_str, width);
    }
    return std::string(static_cast<std::size_t>(width - cols), ' ') + text_str;
}

}  // namespace lubancode::cli::format

}  // namespace lubancode::cli
