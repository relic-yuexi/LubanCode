#include <limits>
#include <utility>
// session_commands.hpp 的实现:上下文/压缩/会话存档命令的函数体。
#include "app/commands/session_commands.hpp"

#include "app/wirings/record_session_wiring.hpp"  // 录制接线器(会话终章)
#include "cli/record_command.hpp"                 // /record 的 presenter(cli 层)
#include "tools/agent_tool.hpp"                   // 归档/删除的后台忙查

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <chrono>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "agent/compact.hpp"
#include "agent/agent.hpp"  // Agent:ReplaceHistory/History(批四自立门户)
#include "agent/context.hpp"
#include "agent/context_events.hpp"
#include "config/config.hpp"
#include "cli/spinner.hpp"
#include "cli/transcript.hpp"
#include "platform/console.hpp"

#include <filesystem>
#include <optional>
#include <string>

#include "agent/loop.hpp"
#include "agent/prompt_assembler.hpp"  // ModuleTextByPath:压缩专用 system 的正文模块
#include "agent/sample_model.hpp"      // SampleModel:v3 压缩采样的路(攒流/usage 一份)
#include "api/model_input_snapshot.hpp"  // ModelInputSnapshotFromWire:Fork 缓存复用估算快照
#include "runtime/hook_host_services.hpp"  // LuaHook P1-C:DefaultHookServiceCenter
#include "runtime/middleware_runtime.hpp"   // LuaHook P1-C:EstimateBypassRequestTokens
#include "runtime/middleware_v3_sink.hpp"   // LuaHook P1-C:BindMiddlewareSessionWriter
#include "runtime/v3_compact_runtime.hpp"  // RunV3Compact:v3 会话的 compact 全链
#include "trajectory/v3/reader.hpp"       // T12-E:ExpandResultPreview(降档取原文)
#include "trajectory/v3/result_store.hpp"  // T12-E:BuildToolPreview/降档梯
#include <nlohmann/json.hpp>
#include "app/commands/settings_commands.hpp"
#include "app/runtime_profile.hpp"
#include "cli/console_input.hpp"
#include "cli/terminal_port.hpp"
#include "cli/divider.hpp"          // divider::line(TUI 排版批 5a:分组横线收口)
#include "cli/format_utils.hpp"
#include "cli/terminal_frame.hpp"   // frame::*(TUI 排版批 5a:/context 渲染段)
#include "hooks/dispatcher.hpp"
#include "hooks/hash.hpp"  // Sha256Hex:P0-2 compact 状态指纹
#include "tools/path_utils.hpp"
#include "tools/registry.hpp"  // ToolRegistration/ToolSourceKind:/context 按来源分类用
#include "tools/tool_search.hpp"
#include "cli/context_tracker.hpp"
#include "cli/i18n.hpp"
#include "cli/queue_model.hpp"  // SessionSteeringQueue/QueueItemId:clear 的排队账申报
#include "cli/session_picker.hpp"
#include "cli/session_picker_panel.hpp"
#include "cli/theme.hpp"
#include "runtime/trajectory_history_view.hpp"  // /export 的 v3 时间线投影(收尾棒)
#include "runtime/worktree.hpp"
#include "platform/paths.hpp"
#include "runtime/session_command_service.hpp"
// P0-3 轨迹:clear 八步换账 / resume 七步 / export 读 ReplayState 的账本口。
#include "runtime/trajectory_session.hpp"
#include "workspace/index.hpp"  // 账本制:archive/delete 按 key 反查房门

namespace lubancode::app {


using lubancode::platform::CurrentDirUtf8;
using lubancode::cli::TermOut;
using lubancode::cli::TermErr;
using lubancode::cli::tr;
using lubancode::cli::trf;

// token 估算收口到 agent/context.hpp 的统一口径(/context 的"字符数"分类
// 明细按字节报,压缩报告按统一 token 口径报)。曾经的字节账转发
// EstimateHistoryChars 全仓零调用,清理批拆除。
std::size_t EstimateHistoryTokens(const std::vector<lubancode::api::Message>& history) {
    return lubancode::agent::EstimateHistoryTokens(history);
}

// 压力口径估算(P1-1 口径统一,Compact 四分区单阶段 0 起为手工/自动两路
// 共用的一只):把任意一份 history 过一遍 L1 无损结构压缩(临时 memo/stats,
// 不落盘、不定形),再按统一 token 口径估。触发线、/context 的对话历史、
// 压缩前后账都拿这一把尺——拿未压缩全量估,重复工具结果全被虚算,压完的
// "瘦"也是假瘦,反涨断言两边就不可比了。
std::size_t PressureEstimateTokens(lubancode::agent::Agent& loop,
                                   const std::vector<lubancode::api::Message>& history) {
    lubancode::agent::ResultViewMemo scratch_memo;
    lubancode::agent::StructuralCompressionStats scratch_stats;
    return lubancode::agent::EstimateHistoryTokens(lubancode::agent::CompressWorkingView(
        history, loop.context().structural_options(), scratch_stats, scratch_memo));
}

// ---- /context 校准行(token 估算校准单)的三个小格式器 ------------------
// trf 不接浮点(见 i18n.hpp),比率/系数/偏差的字符串在这里自己拼好。

std::string FormatTokensPerByte(double tokens_per_byte) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(2) << tokens_per_byte;
    return out.str();
}

std::string FormatCalibrationCoefficient(double coefficient) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(2) << coefficient;
    return out.str();
}

// 偏差符号按"默认尺相对真实"读:+25% = 默认尺比真实高 25%(估算要往下
// 修);-20% = 默认尺比真实低 20%。正负的含义写进翻译模板,这里只出符号数。
std::string FormatEstimateDeviation(int deviation_percent) {
    if (deviation_percent == 0) {
        return "±0%";
    }
    std::ostringstream out;
    out << (deviation_percent > 0 ? "+" : "-") << std::abs(deviation_percent) << "%";
    return out.str();
}

namespace {

// ---- TUI 排版批 5a(/session·/context 渲染段)的公共小件 --------------------
//
// 渲染段只调 cli::frame::* 三助手 + divider::line(批 0 基件,约定见
// docs/development/tui_style.md)。文案全走既有 tr()/trf() 键(不新增);
// 句内冒号按 SentenceField 拆两列(批 1 裁量 2);表头/键名用 schema 名。

namespace frame = lubancode::cli::frame;

int SessionFrameWidth() {
    if (const auto info = lubancode::platform::GetScreenInfo()) {
        return info->width;
    }
    return 0;
}

void EmitFrameLines(const std::vector<std::string>& lines) {
    for (const std::string& line : lines) {
        TermOut() << line << "\n";
    }
}

std::string TrimAscii(std::string value) {
    const auto not_space = [](unsigned char c) { return !std::isspace(c); };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), not_space));
    value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(), value.end());
    return value;
}

frame::Field SentenceField(const std::string& sentence,
                           frame::FieldAccent accent = frame::FieldAccent::None) {
    const std::size_t colon = sentence.find(':');
    if (colon == std::string::npos) {
        return frame::Field{"", sentence, accent};
    }
    return frame::Field{TrimAscii(sentence.substr(0, colon)), TrimAscii(sentence.substr(colon + 1)), accent};
}

// 单句/多句通知 → 无标题键值对框。
void PrintNotice(const lubancode::cli::Theme& theme, std::initializer_list<std::string> sentences,
                 frame::FieldAccent accent = frame::FieldAccent::None) {
    std::vector<frame::Field> fields;
    for (const std::string& sentence : sentences) {
        fields.push_back(SentenceField(sentence, accent));
    }
    EmitFrameLines(frame::RenderKeyValues({}, fields, theme, frame::Light(), SessionFrameWidth()));
}

// 分组横线统一走 divider::line(批 0 约定:"── 组名 ──"手拼横线批 5-6 收口
// 全部替换,组名本身进 frame 框顶标题)。plain 主题按降级合同退 Ascii 档;
// 探测不到终端宽(测试进程/重定向)时返回空串,不画线。
void EmitGroupDivider(const lubancode::cli::Theme& theme) {
    const bool plain = theme.reset.empty();
    const std::string rule = lubancode::cli::divider::line(
        plain ? lubancode::cli::divider::Style::Ascii : lubancode::cli::divider::Style::Light,
        SessionFrameWidth());
    if (!rule.empty()) {
        TermOut() << rule << "\n";
    }
}

}  // namespace

// P0-2 轨迹:compact 前后的 effective history 指纹(compact.applied 的
// old/new state hash)。投影标记用——角色序 + 各块正文拼串再 hash,不是
// 密码学真值;同一份历史两次算必然同值(确定性重放的锚点)。
std::string HistoryStateHash(const std::vector<lubancode::api::Message>& history) {
    std::string buffer;
    for (const auto& message : history) {
        buffer += message.role == lubancode::api::Role::User
                      ? std::string("U")
                      : (message.role == lubancode::api::Role::Assistant ? std::string("A") : std::string("?"));
        buffer += std::to_string(message.content.size());
        for (const auto& block : message.content) {
            if (const auto* text = std::get_if<lubancode::api::TextBlock>(&block)) {
                buffer += text->text;
            } else if (const auto* thinking = std::get_if<lubancode::api::ThinkingBlock>(&block)) {
                buffer += thinking->text;
            } else if (const auto* call = std::get_if<lubancode::api::ToolUseBlock>(&block)) {
                buffer += call->id + call->name + call->input.dump();
            } else if (const auto* result = std::get_if<lubancode::api::ToolResultBlock>(&block)) {
                buffer += result->tool_use_id + result->content;
            }
        }
    }
    return lubancode::hooks::Sha256Hex(buffer);
}

// 反涨闸(0.26.84 治三,阶段 0 收口):压缩后的新史(压力口径)不比旧史小
// 时拒收换账——存档添在没瘦的热区头上,真机 70.8k 压成 73.7k 还标"校验通
// 过"。手工 /compact 与自动 TryRunCompact 共用这一只;拒收时旧 history 一
// 字不动。返回 true = 拒收(调用方就地收场)。
bool RejectGrownCompactHistory(const lubancode::cli::Theme& theme, std::size_t before_tokens,
                               std::size_t new_tokens) {
    if (new_tokens < before_tokens) {
        return false;
    }
    lubancode::cli::TermOut()
        << theme.error << trf("compact.grew_rejected", lubancode::cli::FormatTokenCount(before_tokens),
                              lubancode::cli::FormatTokenCount(new_tokens))
        << theme.reset << tr("compact.grew_rejected_tail") << "\n";
    return true;
}

// /context 命令:不带参数打分类占用分析(系统提示/工具定义/对话历史三类
// 字符数估 token + 条形图,拼装规则全在 FormatContextBreakdown,这里只管
// 收集与打印);带参数(256k/512k/1m/裸数字)临时改窗口大小,只本会话
// 生效,不改配置文件。sys_chars/tools_chars/history_chars 由调用方在会话
// 现场收集(裸敲才用得上,带参数分支忽略),缓存命中/窗口/实测占用都从
// context_tracker 拿。
void HandleContextCommand(const std::string& args, lubancode::cli::ContextTracker& context_tracker,
                           std::size_t sys_tokens, std::size_t tools_tokens, std::size_t history_tokens,
                           const lubancode::cli::Theme& theme, int cache_epoch,
                           const lubancode::agent::AgentRuntimeProfile* main_profile,
                           const lubancode::agent::ModelUsageLedger* usage_ledger,
                           const ContextLayersReport* layers,
                           const lubancode::agent::ModelRouteTable* roles_table,
                           int compact_partition_count,
                           const DeferredToolModeSummary* deferred_tool_summary,
                           const lubancode::agent::TokenCalibrationStatus* token_calibration,
                           const ContextSessionFacts& session_facts,
                           const lubancode::cli::ContextBreakdownDetail* breakdown_detail) {
    if (args.empty()) {
        const auto lines = lubancode::cli::FormatContextBreakdown(
            sys_tokens, tools_tokens, history_tokens, context_tracker.last_cache_read_tokens(),
            context_tracker.window_tokens(), context_tracker.current_tokens_projection(), theme,
            /*bar_width=*/16, context_tracker.last_cache_hit_percent(), breakdown_detail,
            context_tracker.current_estimated());
        // 占用卡片(核心,第一组):系统/工具/历史条形图 + 已用/触发线/剩余。
        // FormatContextBreakdown 自带表头"上下文占用分析(窗口 {0})",拼装
        // 规则在 cli 层(批 5a 领地外),原样逐行落盘。
        for (const auto& line : lines) {
            TermOut() << line << "\n";
        }
        // 接近上限提醒跟着占用卡片走。
        if (context_tracker.ShouldAutoCompact()) {
            TermOut() << tr("cmd.context.compact_hint") << "\n";
        }
        // 占用卡片与其后各组分界:旧"── 组名 ──"手拼横线批 5a 收口——组名
        // 进 frame 框顶标题(下各组),卡片尾部垫一条 divider::line(批 0
        // 约定;plain 退 Ascii,探测不到宽时不画)。
        EmitGroupDivider(theme);

        // 缓存卡片(第二组):前缀 epoch 与最近一次请求的命中率。
        // 命中跌下去时,用户看得出是主动换了哪根梁(epoch 断因在回合统计
        // 行/逐步流水账里),不再笼统赖服务端。没实测过就明说。
        const auto last_input = context_tracker.last_total_input_projection();
        if (!last_input || *last_input > 0) {
            std::vector<frame::Field> cache_fields;
            const int hit_percent = context_tracker.last_cache_hit_percent();
            cache_fields.push_back(SentenceField(
                trf("cmd.context.epoch", cache_epoch,
                    lubancode::cli::FormatTokenCount(context_tracker.last_cache_read_tokens()),
                    lubancode::cli::FormatTokenCount(last_input),
                    hit_percent >= 0 ? std::to_string(hit_percent) : std::string("?"))));
            // 前缀缓存守恒单 §五 D:epoch 只数本地前缀断点(压缩/换梁也算),
            // 不等于服务端缓存失效次数;本地指纹稳定也不保证服务端命中——
            // 命中以 provider usage 为准,不写成确定承诺。
            cache_fields.push_back(
                SentenceField(tr("cmd.context.epoch_note"), frame::FieldAccent::Muted));
            // 会话累计总账:Σ命中 / Σ输入。跟单轮口径分开,并明确标注
            // "会话累计"——它回答"整个 session 发了多少输入、多少走了
            // 缓存读",不是"每轮都这么多"。
            const auto session_input = context_tracker.session_input_projection();
            if (!session_input || *session_input > 0) {
                const int session_percent = context_tracker.session_cache_hit_percent();
                cache_fields.push_back(SentenceField(
                    trf("cmd.context.cache_session",
                        lubancode::cli::FormatTokenCount(context_tracker.session_cache_read_projection()),
                        lubancode::cli::FormatTokenCount(session_input),
                        session_percent >= 0 ? std::to_string(session_percent) : std::string("?"))));
            }
            EmitFrameLines(frame::RenderKeyValues(trf("cmd.context.group.cache"), cache_fields, theme,
                                                  frame::Light(), SessionFrameWidth()));
            // 逐请求命中率趋势(问题 5):一行是一次模型请求(不是用户轮),
            // 按外层用户轮次分组,上限/总数/未回报全说破——拼装在
            // BuildCacheRequestHistoryLines(纯函数,单测钉),cli 层行原样。
            for (const std::string& line : lubancode::cli::BuildCacheRequestHistoryLines(context_tracker)) {
                TermOut() << line << "\n";
            }
        }

        // 口径说明 + 校准(无组名小节,无标题框):状态栏与这里读的是同一只
        // tracker,都是"最近一次主请求的占用",不是会话累计花销,也不含
        // 独立子代理的 token。最近一次请求没带回 usage 时再补一行旧值提醒。
        // token 估算校准行(校准单):上面三类估算数字的定盘星——多少对
        // 样本、tokens/byte 比率、默认尺偏差几何。样本不足两对显示"未校
        // 准",估算全按默认口径,如实说破,不装准。
        // v3 会话(V3-REAL-03):主路消费 utf8_bytes_div4、不记校准样本、
        // 不乘在线系数——校准行只属于 v2 口径,v3 明说自己的尺,不把进程
        // 级校准器里别处(v2 旁路/子代理)记下的系数拿来充数。
        {
            std::vector<frame::Field> note_fields;
            note_fields.push_back(
                SentenceField(tr(context_tracker.current_estimated() ? "cmd.context.note.compact_estimate" :
                                 "cmd.context.note.semantics"), frame::FieldAccent::Muted));
            if (context_tracker.usage_stale()) {
                note_fields.push_back(
                    SentenceField(tr("cmd.context.note.stale"), frame::FieldAccent::Muted));
            }
            if (session_facts.v3_session) {
                note_fields.push_back(
                    SentenceField(tr("cmd.context.v3_estimator"), frame::FieldAccent::Muted));
            } else if (token_calibration != nullptr) {
                if (token_calibration->calibrated) {
                    note_fields.push_back(SentenceField(
                        trf("cmd.context.calibration", token_calibration->sample_count,
                            FormatTokensPerByte(token_calibration->tokens_per_byte),
                            FormatEstimateDeviation(token_calibration->estimate_deviation_percent),
                            FormatCalibrationCoefficient(token_calibration->coefficient))));
                } else {
                    note_fields.push_back(
                        SentenceField(tr("cmd.context.calibration_none"), frame::FieldAccent::Muted));
                }
            }
            EmitFrameLines(
                frame::RenderKeyValues({}, note_fields, theme, frame::Light(), SessionFrameWidth()));
        }

        // 结构与回收卡片(第三组):分层占用、回收字节、最近 compact——
        // "原文还能去哪找、token 花在哪、何时会压"一张单子。
        {
            std::vector<frame::Field> fields;
            // deferred_tool_mode(动态工具 PromptCache 守恒单 P0 起;P1 补
            // proxy_reference 档,P3 补 native_reference 档):如实展示当前这
            // 一档。proxy 路提示"发现走 tool_search、调用走 tool_invoke,前
            // 缀不断";native 路提示"发现走 provider 服务端搜索、
            // defer_loading 保前缀";legacy 路照旧提示断前缀(cache-hostile
            // 兼容路)。
            if (deferred_tool_summary != nullptr) {
                fields.push_back(SentenceField(
                    trf("cmd.context.deferred_tool_mode", deferred_tool_summary->mode_label,
                        deferred_tool_summary->pending, deferred_tool_summary->total)));
                if (deferred_tool_summary->enabled) {
                    fields.push_back(SentenceField(
                        tr(deferred_tool_summary->mode_label == "proxy_reference"
                               ? "cmd.context.deferred_tool_mode.proxy_hint"
                               : deferred_tool_summary->mode_label == "native_reference"
                                     ? "cmd.context.deferred_tool_mode.native_hint"
                                     : "cmd.context.deferred_tool_mode.legacy_hint"),
                        frame::FieldAccent::Muted));
                }
            }
            if (session_facts.has_result_store_stats) {
                // v3 结果仓(V3-REAL-A02):工具结果在提交边界存盘(res-*),
                // 模型侧收预算内预览——"已保存但当前仍以预览/inline 进模
                // 型"如实说,不笼统写没落盘;原文追回走预览里的绝对路径 +
                // read_file(T17:旧 context_search/context_read 口径已退役)。
                if (session_facts.result_store_results > 0) {
                    fields.push_back(SentenceField(
                        trf("cmd.context.v3_result_store", session_facts.result_store_results,
                            session_facts.result_store_bytes)));
                } else {
                    fields.push_back(SentenceField(tr("cmd.context.v3_result_store_none")));
                }
            }
            if (session_facts.v3_session) {
                // v3 会话:结构压缩层未启用(预览在工具结果提交边界定形,请
                // 求视图原样重放)——inline/artifact 的旧统计口径没有数据源,
                // 明说而不是打两枚 0 冒充(A02 探账:CompressWorkingView 被
                // 短路,memo/stats 恒空)。
                fields.push_back(
                    SentenceField(tr("cmd.context.v3_layers_off"), frame::FieldAccent::Muted));
                if (layers != nullptr && !layers->last_compact_line.empty()) {
                    fields.push_back(
                        SentenceField(trf("cmd.context.last_compact", layers->last_compact_line)));
                }
            } else if (layers != nullptr) {
                fields.push_back(SentenceField(trf("cmd.context.layers", layers->inline_full_results,
                                                   layers->artifact_previews)));
                if (layers->reclaimable_bytes > 0) {
                    fields.push_back(
                        SentenceField(trf("cmd.context.reclaimable", layers->reclaimable_bytes)));
                }
                if (!layers->last_compact_line.empty()) {
                    fields.push_back(
                        SentenceField(trf("cmd.context.last_compact", layers->last_compact_line)));
                }
            }
            if (!fields.empty()) {
                EmitFrameLines(frame::RenderKeyValues(trf("cmd.context.group.structure"), fields, theme,
                                                      frame::Light(), SessionFrameWidth()));
            }
        }

        // 预算与角色账卡片(第四组):输出上限、预算总账、开销明细、压缩预
        // 算、分角色 usage 台账——模型分工各归各的账,一眼见底。
        {
            std::vector<frame::Field> fields;
            // 输出上限与来源(规格根因一):本轮每份请求给模型留的输出空间,
            // unset 也说破——"交服务端默认"比一枚看不见的 4096 诚实。
            if (main_profile != nullptr) {
                if (main_profile->max_output_tokens.has_value()) {
                    fields.push_back(SentenceField(
                        trf("cmd.context.output_budget", *main_profile->max_output_tokens,
                            app::OutputBudgetSourceText(main_profile->max_output_tokens_source, false))));
                } else {
                    fields.push_back(SentenceField(tr("cmd.context.output_budget_unset")));
                }
            }
            // 最近请求的冻结预算(V3-REAL-08):历史实报(context_tracker 的
            // usage 卡)、当前估算(上面三类)、配置声明(上一行)之外,把
            // 最近一次请求实际定形的预算分栏说清——声明 524288 / 策略预留
            // 32768 / 实发限额 511635 三枚值各有其名,不再混作一个"预留"。
            // 本场还没发过请求就明说,不拿今天现算冒充昨日请求。
            if (session_facts.last_request_budget != nullptr) {
                const auto& budget = *session_facts.last_request_budget;
                fields.push_back(SentenceField(
                    trf("cmd.context.last_request_budget",
                        lubancode::cli::FormatTokenCount(
                            static_cast<std::int64_t>(budget.context_window_tokens)),
                        budget.declared_max_output_tokens > 0
                            ? lubancode::cli::FormatTokenCount(static_cast<std::int64_t>(
                                  budget.declared_max_output_tokens))
                            : std::string("unset"),
                        lubancode::cli::FormatTokenCount(
                            static_cast<std::int64_t>(budget.policy_reserve_tokens)),
                        lubancode::cli::FormatTokenCount(
                            static_cast<std::int64_t>(budget.final_reserve_tokens)),
                        budget.effective_output_limit_tokens > 0
                            ? lubancode::cli::FormatTokenCount(static_cast<std::int64_t>(
                                  budget.effective_output_limit_tokens))
                            : std::string("unset"))));
            } else {
                fields.push_back(SentenceField(tr("cmd.context.last_request_budget_none")));
            }
            // compact turn 策略(§八):compact_partition_count 配成几份、前
            // 几份 map、末份热区,一行说清——不调模型,纯配置展示。
            if (compact_partition_count > 0) {
                fields.push_back(SentenceField(
                    trf("cmd.context.compact_turns", compact_partition_count, compact_partition_count - 1)));
            }
            if (layers != nullptr && layers->budget.has_value()) {
                const auto& plan = *layers->budget;
                fields.push_back(SentenceField(
                    trf("cmd.context.budget", plan.window,
                        plan.compactable_history_budget.has_value()
                            ? lubancode::cli::FormatTokenCount(*plan.compactable_history_budget)
                            : std::string("?"),
                        lubancode::cli::FormatTokenCount(plan.overhead_total()))));
                fields.push_back(SentenceField(
                    trf("cmd.context.budget_detail", plan.stable_system + plan.model_instructions,
                        plan.tool_schemas, plan.protected_hot_zone, plan.requested_output_reserve,
                        plan.compact_prompt_overhead + plan.protocol_headroom,
                        plan.tokenizer_error_margin)));
                if (plan.compact_call_input_budget.has_value()) {
                    // v3 会话(V3-REAL-08):compact 走独立规划器(RunV3Compact
                    // 全链,bytes/4 口径),这份 v2 公式的摘要目标不能拿来预
                    // 测它——明说"另有规划器",不冒充 v3 会真的生成这么大
                    // 摘要(本场 cheap 调用为 0 的教训)。
                    if (session_facts.v3_session) {
                        fields.push_back(
                            SentenceField(tr("cmd.context.v3_compact_note"), frame::FieldAccent::Muted));
                    } else {
                        fields.push_back(SentenceField(
                            trf("cmd.context.compact_budget",
                                lubancode::cli::FormatTokenCount(*plan.compact_call_input_budget),
                                lubancode::cli::FormatTokenCount(plan.summary_target_budget))));
                    }
                }
                // 下一触发线:自动压缩线(§〇.1 用户定案:窗口×80% − 压缩提
                // 示词 4k − 压缩结果预留 8k,与 ShouldAutoCompact/projected 双
                // 闸同一只 AutoCompactTriggerLine)与当前占用的差,迟滞/分道
                // 在各自层里另有账。
                const std::size_t window = context_tracker.window_tokens();
                if (window > 0) {
                    const std::size_t line = lubancode::agent::AutoCompactTriggerLine(window);
                    const auto used = context_tracker.current_tokens_projection();
                    const auto count_text = [](std::size_t value) {
                        return std::in_range<std::int64_t>(value)
                            ? lubancode::cli::FormatTokenCount(static_cast<std::int64_t>(value))
                            : std::to_string(value);
                    };
                    fields.push_back(SentenceField(
                        trf("cmd.context.next_line", count_text(line),
                            used ? count_text(*used) : lubancode::cli::FormatTokenCount(std::nullopt),
                            !used ? lubancode::cli::FormatTokenCount(std::nullopt)
                                : *used >= line ? tr("cmd.context.next_line_over")
                                    : count_text(line - *used))));
                }
            }
            if (!fields.empty()) {
                EmitFrameLines(frame::RenderKeyValues(trf("cmd.context.group.budget"), fields, theme,
                                                      frame::Light(), SessionFrameWidth()));
            }
            // 分角色 usage 台账(模型分工第一期,规格"路由看得见"):普通
            // turn 归 normal,压缩/抽取/标题的后台采样归 cheap,回退单独留
            // 痕。三角色固定列全(问题 6):零调用角色也露脸,写明"本场未触
            // 发 + 默认职责";回落关系与 /model roles 同一份 routes(source
            // 同源)。ReportLines 是 cli 层既有行,原样。
            if (usage_ledger != nullptr) {
                const auto role_lines = usage_ledger->ReportLines(roles_table);
                if (!role_lines.empty()) {
                    TermOut() << tr("router.usage.header") << "\n";
                    for (const std::string& line : role_lines) {
                        TermOut() << line << "\n";
                    }
                }
                if (!usage_ledger->fallback_notes().empty()) {
                    TermOut() << tr("router.usage.fallback_header") << "\n";
                    for (const std::string& note : usage_ledger->fallback_notes()) {
                        TermOut() << note << "\n";
                    }
                }
            }
        }
        return;
    }
    const auto parsed = lubancode::config::ParseContextWindowTokens(args);
    if (!parsed.has_value()) {
        TermOut() << parsed.error() << "\n";
        return;
    }
    context_tracker.set_window_tokens(*parsed);
    TermOut() << trf("cmd.context.window_changed", *parsed) << "\n";
}

// Token 账本单 A1:compact 子请求(map/reduce)的旁路桥工厂。路由解完才
// 知道 provider,各路由点各自烤;trajectory 空(flag 关/单测)给空工厂,
// 一次采样一笔不落,行为与从前一致。
std::function<std::unique_ptr<lubancode::agent::LoopBoundaryRecorder>()> CompactBypassFactory(
    const CompactSessionInputs& in, const std::string& provider) {
    if (in.trajectory == nullptr) {
        return {};
    }
    lubancode::runtime::TrajectorySessionLedger* ledger = in.trajectory;
    const std::string wire = in.trajectory_wire;
    return [ledger, wire, provider]() -> std::unique_ptr<lubancode::agent::LoopBoundaryRecorder> {
        lubancode::runtime::TrajectoryTurnBridge::Identity identity{provider, wire, "host"};
        return ledger->NewBypassBridge(std::move(identity));
    };
}

// ---- v3 会话的 compact 全链分支(compact 全链单) ---------------------------
//
// v2 老路(HandleCompactCommand/TryRunCompact)一字不动;本场账本是 v3 卷
// (ledger->v3_main_writer() 非空)时改走 runtime::RunV3Compact:范围从 v3
// 链现算,压缩专用 system/材料/指令、候选、校验、applied 与 §4.64 回退
// 事件全落 v3 账。applied 落稳后由本分支取账本的链投影 ReplaceHistory
// 换进 loop(D3,与 v2 换账同一安全点)——账实同链,token 收益落地。

namespace {

nlohmann::json BuildSerializedCompactEstimateSnapshot(const nlohmann::json& snapshot) {
    if (snapshot.is_object() && snapshot.value("forkedPrebuilt", false)) {
        nlohmann::json prebuilt = snapshot;
        prebuilt.erase("forkedPrebuilt");
        return prebuilt;
    }
    if (!snapshot.is_object() || !snapshot.contains("messages") || !snapshot["messages"].is_array()) {
        return snapshot;
    }
    std::vector<nlohmann::json> items;
    items.reserve(snapshot["messages"].size() + 1);
    for (const auto& item : snapshot["messages"]) {
        items.push_back(item);
    }
    if (snapshot.contains("instruction") && snapshot["instruction"].is_string()) {
        items.push_back(nlohmann::json::object(
            {{"role", "user"}, {"content", snapshot["instruction"].get<std::string>()}}));
    }
    nlohmann::json out = nlohmann::json::object();
    if (snapshot.contains("system")) {
        out["system"] = snapshot["system"];
    }
    out["messages"] = nlohmann::json::array({nlohmann::json::object(
        {{"role", "user"},
         {"content", lubancode::runtime::SerializeV3CompactMaterialPrompt(items)}})});
    return out;
}

void StripSignatureMetadataForEstimate(nlohmann::json& value) {
    if (value.is_array()) {
        for (auto& item : value) {
            StripSignatureMetadataForEstimate(item);
        }
        return;
    }
    if (!value.is_object()) {
        return;
    }
    for (auto it = value.begin(); it != value.end(); ++it) {
        if ((it.key() == "signature" || it.key() == "thoughtSignature" ||
             it.key() == "thought_signature") &&
            it.value().is_string()) {
            it.value() = std::string();
            continue;
        }
        StripSignatureMetadataForEstimate(it.value());
    }
}

std::string ExplicitCheapRouteEffort(const lubancode::agent::ModelRoute& route) {
    if (!route.fell_back_to_normal && route.source.rfind("model_roles.", 0) == 0) {
        return route.effort;
    }
    return std::string();
}

lubancode::api::ReasoningConfig ResolveEffectiveCompactReasoning(
    const lubancode::app::ModelRouterService::Routed& routed,
    const lubancode::agent::Agent* main_agent) {
    if (!routed.reasoning.empty()) {
        return routed.reasoning;
    }
    if (main_agent != nullptr && routed.route.model == main_agent->request_profile().model &&
        (routed.route.provider.empty() || main_agent->provider().empty() ||
         routed.route.provider == main_agent->provider())) {
        return main_agent->request_profile().reasoning;
    }
    return {};
}

std::size_t EffectiveCompactOutputReserveForV3(
    const lubancode::agent::CompactOptions& options,
    const lubancode::app::ModelRouterService::Routed& routed,
    const lubancode::api::ReasoningConfig& effective_reasoning,
    const lubancode::agent::Agent* main_agent) {
    std::size_t reserve = options.budget.output_reserve_tokens;
    const std::size_t window = options.budget.window_tokens.value_or(std::size_t{0});
    const std::string explicit_effort = ExplicitCheapRouteEffort(routed.route);
    const bool same_model_as_main =
        main_agent != nullptr && routed.route.model == main_agent->request_profile().model &&
        (routed.route.provider.empty() || main_agent->provider().empty() ||
         routed.route.provider == main_agent->provider());
    const bool main_thinking_active =
        same_model_as_main && !main_agent->request_profile().reasoning_effort.empty() &&
        !lubancode::api::ReasoningEffortIsOff(main_agent->request_profile().reasoning_effort,
                                              main_agent->request_profile().reasoning);
    const bool plain_thinking_active =
        (!explicit_effort.empty() &&
         !lubancode::api::ReasoningEffortIsOff(explicit_effort, effective_reasoning)) ||
        lubancode::agent::IsAdaptiveOmitOffReasoning(effective_reasoning);
    if ((main_thinking_active || plain_thinking_active) && (window == 0 || window >= 65536) &&
        reserve < 16384) {
        std::size_t target = 16384;
        if (routed.route.max_output_tokens.has_value() && *routed.route.max_output_tokens > 0) {
            target = (std::min)(target,
                                static_cast<std::size_t>(*routed.route.max_output_tokens));
        }
        if (target > reserve) {
            reserve = target;
        }
    }
    return reserve;
}

std::string BuildV3CompactSpecialSystem(const std::string& prompts_dir) {
    std::string special =
        lubancode::agent::ModuleTextByPath(prompts_dir, "features/compact-handoff.md");
    special +=
        "\n\n交接摘要正文之后,另起一行输出一枚 JSON 代码块(```json 围栏),键名逐字照写:\n"
        "```json\n"
        "{\"goal\": \"当前任务目标一句话\", \"constraints\": [\"用户明示的约束或禁止\"], "
        "\"open_items\": [\"未完成事项\"], \"next_action\": \"下一步该做的具体动作\"}\n"
        "```\n"
        "goal 与 open_items 不许为空数组/空串;constraints 没有就给空数组,元素必须是字符串;"
        "next_action 不许缺席或为空串。JSON 必须能直接解析,不要加注释。";
    return special;
}

std::string BuildForkedCompactPromptText(const std::string& special_system,
                                         const std::string& instruction) {
    std::string prompt = "<compact_handoff_request>\n";
    prompt += "当前会话进入上下文压缩交接阶段。请基于以上完整对话上下文，严格遵循下列压缩规范生成交接摘要：\n\n";
    prompt += special_system;
    prompt += "\n\n";
    prompt += instruction;
    prompt += "\n\n【硬性执行禁令】本次请求仅执行上下文交接摘要生成：必须且只能直接输出纯文本（Markdown 摘要正文 + 末尾 ```json manifest 代码块），绝对禁止调用任何工具（Do NOT invoke any tool / tool_use）。";
    prompt += "\n</compact_handoff_request>";
    return prompt;
}

bool IsForkedPrefixWireSafe(const lubancode::api::Request& base_request,
                            const std::string& wire_name) {
    if (base_request.messages.empty()) {
        return false;
    }
    std::set<std::string> declared_tools;
    for (const auto& tool : base_request.tools) {
        if (!tool.name.empty()) {
            declared_tools.insert(tool.name);
        }
    }
    const bool anthropic_wire =
        wire_name == "anthropic" || wire_name == "anthropic-messages";
    const bool replay_thinking = lubancode::api::ShouldReplayThinking(base_request);
    std::set<std::string> pending_tool_use_ids;
    for (const auto& message : base_request.messages) {
        for (const auto& block : message.content) {
            if (const auto* use = std::get_if<lubancode::api::ToolUseBlock>(&block)) {
                if (message.role != lubancode::api::Role::Assistant || use->id.empty() ||
                    declared_tools.count(use->name) == 0) {
                    return false;
                }
                pending_tool_use_ids.insert(use->id);
            } else if (const auto* res = std::get_if<lubancode::api::ToolResultBlock>(&block)) {
                if (res->tool_use_id.empty() ||
                    pending_tool_use_ids.erase(res->tool_use_id) == 0) {
                    return false;
                }
            } else if (const auto* think = std::get_if<lubancode::api::ThinkingBlock>(&block)) {
                if (message.role == lubancode::api::Role::Assistant && anthropic_wire &&
                    replay_thinking && think->signature.empty()) {
                    return false;
                }
            }
        }
    }
    return pending_tool_use_ids.empty();
}

void AppendForkedCompactPrompt(lubancode::api::Request& request, const std::string& wire_name,
                               const std::string& prompt_text) {
    if (request.messages.empty() ||
        request.messages.back().role == lubancode::api::Role::Assistant) {
        lubancode::api::Message trailer;
        trailer.role = lubancode::api::Role::User;
        trailer.content.push_back(lubancode::api::TextBlock{prompt_text});
        request.messages.push_back(std::move(trailer));
        return;
    }
    bool has_tool_result = false;
    for (const auto& block : request.messages.back().content) {
        if (std::holds_alternative<lubancode::api::ToolResultBlock>(block)) {
            has_tool_result = true;
            break;
        }
    }
    if (!has_tool_result) {
        request.messages.back().content.push_back(
            lubancode::api::TextBlock{"\n\n" + prompt_text});
        return;
    }
    const bool separate_tool_wire =
        wire_name == "chat" || wire_name == "openai-chat-completions" ||
        wire_name == "responses" || wire_name == "openai-responses";
    if (separate_tool_wire) {
        lubancode::api::Message trailer;
        trailer.role = lubancode::api::Role::User;
        trailer.content.push_back(lubancode::api::TextBlock{prompt_text});
        request.messages.push_back(std::move(trailer));
        return;
    }
    request.messages.back().content.push_back(lubancode::api::TextBlock{prompt_text});
}

nlohmann::json FallbackSnapshotFromForkedRequest(const lubancode::api::Request& request) {
    nlohmann::json out = nlohmann::json::object();
    out["system"] = request.system;
    nlohmann::json tools = nlohmann::json::array();
    for (const auto& tool : request.tools) {
        tools.push_back(nlohmann::json{{"name", tool.name},
                                       {"description", tool.description},
                                       {"input_schema", tool.input_schema}});
    }
    if (!tools.empty()) {
        out["tools"] = std::move(tools);
    }
    nlohmann::json messages = nlohmann::json::array();
    for (const auto& msg : request.messages) {
        nlohmann::json content = nlohmann::json::array();
        for (const auto& block : msg.content) {
            std::visit(
                [&content](const auto& b) {
                    using T = std::decay_t<decltype(b)>;
                    if constexpr (std::is_same_v<T, lubancode::api::TextBlock>) {
                        content.push_back(nlohmann::json{{"type", "text"}, {"text", b.text}});
                    } else if constexpr (std::is_same_v<T, lubancode::api::ThinkingBlock>) {
                        content.push_back(nlohmann::json{{"type", "thinking"}, {"text", b.text}});
                    } else if constexpr (std::is_same_v<T, lubancode::api::ToolUseBlock>) {
                        content.push_back(nlohmann::json{
                            {"type", "tool_use"}, {"id", b.id}, {"name", b.name}, {"input", b.input}});
                    } else if constexpr (std::is_same_v<T, lubancode::api::ToolResultBlock>) {
                        content.push_back(nlohmann::json{
                            {"type", "tool_result"}, {"tool_use_id", b.tool_use_id}, {"content", b.content}});
                    }
                },
                block);
        }
        messages.push_back(nlohmann::json{
            {"role", msg.role == lubancode::api::Role::Assistant ? "assistant" : "user"},
            {"content", std::move(content)}});
    }
    out["messages"] = std::move(messages);
    return out;
}

class ForkedLivePrefixInspector {
public:
    ForkedLivePrefixInspector(const lubancode::api::Backend* backend,
                              lubancode::agent::ModelRoute route,
                              const lubancode::agent::Agent* main_agent,
                              const lubancode::api::Backend* normal_backend,
                              std::string wire_name, std::string tool_artifact_dir)
        : backend_(backend),
          route_(std::move(route)),
          main_agent_(main_agent),
          normal_backend_(normal_backend),
          wire_name_(std::move(wire_name)),
          tool_artifact_dir_(std::move(tool_artifact_dir)) {}

    std::optional<std::size_t> MapChainPrefixToDurableMessages(
        std::size_t prefix_chain_messages, std::size_t total_chain_messages) const {
        if (main_agent_ == nullptr || prefix_chain_messages == 0 ||
            prefix_chain_messages > total_chain_messages) {
            return std::nullopt;
        }
        const auto& durable = main_agent_->History();
        const auto& req_hist = main_agent_->context().request_history();
        if (durable.empty() || durable.size() != req_hist.size()) {
            return std::nullopt;
        }
        std::size_t chain_cursor = 0;
        std::optional<std::size_t> matched_prefix;
        for (std::size_t i = 0; i < durable.size(); ++i) {
            std::size_t tool_results = 0;
            for (const auto& block : durable[i].content) {
                if (std::holds_alternative<lubancode::api::ToolResultBlock>(block)) {
                    ++tool_results;
                }
            }
            chain_cursor += (tool_results > 0 ? tool_results : std::size_t{1});
            if (chain_cursor == prefix_chain_messages) {
                matched_prefix = i + 1;
            }
        }
        if (chain_cursor != total_chain_messages) {
            return std::nullopt;
        }
        return matched_prefix;
    }

    // 返回空串表示可 Fork;否则返回第一条不满足的原因(供 compact notes 诊断)。
    std::string ForkRejectReason(std::size_t prefix_chain_messages,
                                 std::size_t total_chain_messages, bool has_step_scope) const {
        if (has_step_scope) {
            return "step_scope_selected";
        }
        if (main_agent_ == nullptr) {
            return "no_main_agent";
        }
        if (normal_backend_ == nullptr || backend_ == nullptr || backend_ != normal_backend_) {
            return "compact_backend_differs_from_main_backend";
        }
        if (route_.model != main_agent_->request_profile().model) {
            return "compact_model_differs_from_main_model";
        }
        if (!route_.provider.empty() && !main_agent_->provider().empty() &&
            route_.provider != main_agent_->provider()) {
            return "compact_provider_differs_from_main_provider";
        }
        const std::string explicit_effort = ExplicitCheapRouteEffort(route_);
        if (!explicit_effort.empty() &&
            lubancode::api::LowerReasoningEffort(explicit_effort) !=
                lubancode::api::LowerReasoningEffort(
                    main_agent_->request_profile().reasoning_effort)) {
            return "compact_effort_differs_from_main_effort";
        }
        const auto durable_prefix =
            MapChainPrefixToDurableMessages(prefix_chain_messages, total_chain_messages);
        if (!durable_prefix.has_value()) {
            return "chain_not_aligned_with_live_history";
        }
        const lubancode::api::Request base = main_agent_->BuildForkedPrefixRequest(
            *durable_prefix, /*preserve_committed_previews=*/true, tool_artifact_dir_);
        if (!IsForkedPrefixWireSafe(base, wire_name_)) {
            return "prefix_not_wire_safe";
        }
        return {};
    }

    bool CanFork(std::size_t prefix_chain_messages, std::size_t total_chain_messages,
                 bool has_step_scope) const {
        return ForkRejectReason(prefix_chain_messages, total_chain_messages, has_step_scope)
            .empty();
    }

    std::optional<lubancode::api::Request> BuildRequest(std::size_t prefix_chain_messages,
                                                        const std::string& special_system,
                                                        const std::string& instruction) const {
        if (main_agent_ == nullptr) {
            return std::nullopt;
        }
        const auto& durable = main_agent_->History();
        std::size_t total_chain = 0;
        for (const auto& msg : durable) {
            std::size_t tr_count = 0;
            for (const auto& block : msg.content) {
                if (std::holds_alternative<lubancode::api::ToolResultBlock>(block)) {
                    ++tr_count;
                }
            }
            total_chain += (tr_count > 0 ? tr_count : std::size_t{1});
        }
        const auto durable_prefix =
            MapChainPrefixToDurableMessages(prefix_chain_messages, total_chain);
        if (!durable_prefix.has_value()) {
            return std::nullopt;
        }
        lubancode::api::Request req = main_agent_->BuildForkedPrefixRequest(
            *durable_prefix, /*preserve_committed_previews=*/true, tool_artifact_dir_);
        if (!IsForkedPrefixWireSafe(req, wire_name_)) {
            return std::nullopt;
        }
        AppendForkedCompactPrompt(
            req, wire_name_, BuildForkedCompactPromptText(special_system, instruction));
        return req;
    }

    std::optional<nlohmann::json> BuildEstimateSnapshot(std::size_t prefix_chain_messages,
                                                        const std::string& special_system,
                                                        const std::string& instruction) const {
        const auto req = BuildRequest(prefix_chain_messages, special_system, instruction);
        if (!req.has_value()) {
            return std::nullopt;
        }
        nlohmann::json snap;
        if (backend_ != nullptr) {
            const std::string wire = backend_->SerializeForDiagnostics(*req);
            if (!wire.empty()) {
                if (auto parsed = lubancode::api::ModelInputSnapshotFromWire(wire);
                    parsed.has_value()) {
                    snap = std::move(*parsed);
                }
            }
        }
        if (snap.empty()) {
            snap = FallbackSnapshotFromForkedRequest(*req);
        }
        StripSignatureMetadataForEstimate(snap);
        snap["forkedPrebuilt"] = true;
        return snap;
    }

private:
    const lubancode::api::Backend* backend_;
    lubancode::agent::ModelRoute route_;
    const lubancode::agent::Agent* main_agent_;
    const lubancode::api::Backend* normal_backend_;
    std::string wire_name_;
    std::string tool_artifact_dir_;
};

std::uint64_t EffectiveMainOutputReserveForCompact(
    const lubancode::agent::AgentRuntimeProfile& runtime_profile) {
    if (!runtime_profile.max_output_tokens.has_value() || *runtime_profile.max_output_tokens <= 0) {
        return 0;
    }
    std::uint64_t reserve = static_cast<std::uint64_t>(*runtime_profile.max_output_tokens);
    if (runtime_profile.max_output_tokens_source != lubancode::agent::OutputBudgetSource::ConfigFile) {
        const std::uint64_t cap = static_cast<std::uint64_t>(
            lubancode::agent::MainSessionOutputReserveCap(runtime_profile.context_window_tokens));
        if (reserve > cap) {
            reserve = cap;
        }
    }
    return reserve;
}

// v3 压缩模型客户端:SampleModel 原语(攒流/usage/兜错的路只有一份)。
// 双路径:
//   1. 同 provider+model 且主会话请求基座协议完备的前缀压缩:走 Fork 缓存复用
//     (保留主会话 tools + system + 原生签名消息前缀与当前会话 effort,末尾追加
//      压缩指令命中前缀缓存);
//   2. 跨模型/跨 provider/step 抽段或工具表不覆盖:走单条 user 纯文本投影消息;
//      adaptive-only 模型显式传 low(或 cheap 配置的 effort)避免省略后回落上游默认 high。
class SampleModelV3CompactClient : public lubancode::runtime::V3CompactModelClient {
public:
    SampleModelV3CompactClient(lubancode::api::Backend& backend,
                               const lubancode::agent::ModelRoute& route,
                               lubancode::api::ReasoningConfig reasoning,
                               lubancode::agent::BackgroundCallAccounting* accounting,
                               int output_limit,
                               const lubancode::agent::Agent* main_agent = nullptr,
                               const lubancode::api::Backend* normal_backend = nullptr,
                               std::string wire_name = {},
                               std::string tool_artifact_dir = {})
        : backend_(backend),
          route_(route),
          reasoning_(std::move(reasoning)),
          accounting_(accounting),
          output_limit_(output_limit),
          fork_inspector_(&backend, route, main_agent, normal_backend, std::move(wire_name),
                          std::move(tool_artifact_dir)) {}

    bool CanForkLivePrefix(std::size_t prefix_chain_messages,
                           std::size_t total_chain_messages,
                           bool has_step_scope) const override {
        return fork_inspector_.CanFork(prefix_chain_messages, total_chain_messages,
                                       has_step_scope);
    }

    std::string ForkRejectReason(std::size_t prefix_chain_messages,
                                 std::size_t total_chain_messages,
                                 bool has_step_scope) const override {
        return fork_inspector_.ForkRejectReason(prefix_chain_messages, total_chain_messages,
                                                has_step_scope);
    }

    std::optional<nlohmann::json> BuildForkedEstimateSnapshot(
        std::size_t prefix_chain_messages, const std::string& special_system,
        const std::string& instruction) const override {
        return fork_inspector_.BuildEstimateSnapshot(prefix_chain_messages, special_system,
                                                     instruction);
    }

    lubancode::runtime::V3CompactModelReply SendForkedLivePrefix(
        std::size_t prefix_chain_messages, const std::string& special_system,
        const std::string& instruction,
        const std::vector<nlohmann::json>& fallback_projected_messages) override {
        auto forked_req =
            fork_inspector_.BuildRequest(prefix_chain_messages, special_system, instruction);
        if (!forked_req.has_value()) {
            return Send(special_system, fallback_projected_messages);
        }
        lubancode::agent::SampleRequest sample;
        sample.model = forked_req->model;
        sample.max_tokens = output_limit_;
        sample.enforce_output_limit = true;
        sample.disable_thinking = forked_req->disable_thinking;
        sample.wire_base = std::move(*forked_req);
        const lubancode::agent::SampleResult result =
            lubancode::agent::SampleModel(backend_, sample);
        lubancode::agent::AddSampleAccounting(accounting_, result);
        if (result.ok &&
            (result.stop_reason == "tool_use" || result.stop_reason == "tool_calls")) {
            auto fallback = Send(special_system, fallback_projected_messages);
            fallback.fell_back_to_projected = true;
            return fallback;
        }
        return ToCompactReply(result);
    }

    lubancode::runtime::V3CompactModelReply Send(
        const std::string& system, const std::vector<nlohmann::json>& messages) override {
        lubancode::agent::SampleRequest sample;
        sample.model = route_.model;
        sample.max_tokens = output_limit_;
        sample.enforce_output_limit = true;
        lubancode::agent::ApplyCompactPlainTextReasoning(
            sample, ExplicitCheapRouteEffort(route_), reasoning_);
        sample.system = system;
        lubancode::api::Message user_message;
        user_message.role = lubancode::api::Role::User;
        user_message.content.push_back(lubancode::api::TextBlock{
            lubancode::runtime::SerializeV3CompactMaterialPrompt(messages)});
        sample.messages.push_back(std::move(user_message));
        const lubancode::agent::SampleResult result =
            lubancode::agent::SampleModel(backend_, sample);
        lubancode::agent::AddSampleAccounting(accounting_, result);
        return ToCompactReply(result);
    }

private:
    static lubancode::runtime::V3CompactModelReply ToCompactReply(
        const lubancode::agent::SampleResult& result) {
        lubancode::runtime::V3CompactModelReply reply;
        reply.ok = result.ok;
        if (!result.ok) {
            reply.error_code =
                result.error.kind == lubancode::api::ErrorKind::Cancelled ? "cancelled"
                                                                          : "provider_error";
            if (lubancode::api::IsInputContextOverflowCode(result.error.api_code))
                reply.error_code = "input_context_overflow";
            reply.error_detail = result.error.message;
            return reply;
        }
        reply.text = result.text;
        reply.truncated = result.stop_reason == "length" || result.stop_reason == "max_tokens" ||
                          result.stop_reason == "max_output_tokens";
        // usage 唯一 owner:服务端真回报过才给数,缺失保持 nullopt 不补 0。
        if (result.usage_reported) {
            reply.usage = nlohmann::json::object(
                {{"inputTokens", result.usage.input_tokens + result.usage.cache_read_tokens +
                                     result.usage.cache_creation_tokens},
                 {"outputTokens", result.usage.output_tokens},
                 {"reasoningTokens", result.usage.output_reasoning_tokens},
                 {"cacheReadTokens", result.usage.cache_read_tokens},
                 {"cacheWriteTokens", result.usage.cache_creation_tokens}});
        }
        return reply;
    }

    lubancode::api::Backend& backend_;
    const lubancode::agent::ModelRoute& route_;
    lubancode::api::ReasoningConfig reasoning_;
    lubancode::agent::BackgroundCallAccounting* accounting_;
    int output_limit_;
    ForkedLivePrefixInspector fork_inspector_;
};

// T12-B:干跑的哑客户端——干跑路不发模型,RunV3Compact 的入参要一枚
// 客户端引用,给它一枚永远不该被调的(被调即返回 provider_error,测试可钉);
// Fork 前缀判定与估算快照同用 ForkedLivePrefixInspector,保证干跑与实跑同尺。
class NullV3CompactClient : public lubancode::runtime::V3CompactModelClient {
public:
    explicit NullV3CompactClient(std::optional<ForkedLivePrefixInspector> inspector = std::nullopt)
        : inspector_(std::move(inspector)) {}

    int calls = 0;

    bool CanForkLivePrefix(std::size_t prefix_chain_messages,
                           std::size_t total_chain_messages,
                           bool has_step_scope) const override {
        return inspector_.has_value() &&
               inspector_->CanFork(prefix_chain_messages, total_chain_messages, has_step_scope);
    }

    std::string ForkRejectReason(std::size_t prefix_chain_messages,
                                 std::size_t total_chain_messages,
                                 bool has_step_scope) const override {
        return inspector_.has_value()
                   ? inspector_->ForkRejectReason(prefix_chain_messages, total_chain_messages,
                                                  has_step_scope)
                   : std::string("no_fork_inspector");
    }

    std::optional<nlohmann::json> BuildForkedEstimateSnapshot(
        std::size_t prefix_chain_messages, const std::string& special_system,
        const std::string& instruction) const override {
        if (!inspector_.has_value()) {
            return std::nullopt;
        }
        return inspector_->BuildEstimateSnapshot(prefix_chain_messages, special_system,
                                                 instruction);
    }

    lubancode::runtime::V3CompactModelReply Send(
        const std::string& system, const std::vector<nlohmann::json>& messages) override {
        (void)system;
        (void)messages;
        ++calls;
        lubancode::runtime::V3CompactModelReply reply;
        reply.error_code = "provider_error";
        reply.error_detail = "dry-run must not call the model";
        return reply;
    }

private:
    std::optional<ForkedLivePrefixInspector> inspector_;
};

// T12-B:干跑数字的打印(只报结构可回收量,不编造摘要实际 token)。
// TUI 排版批 5a:进键值对框,标题=干跑首句,句内冒号按 SentenceField 拆列。
void PrintV3CompactDryRun(const lubancode::runtime::V3CompactRunResult& result,
                          const lubancode::agent::CompactOptions& options,
                          const lubancode::cli::Theme& theme) {
    std::vector<frame::Field> fields;
    if (result.terminal_kind == "rejected") {
        fields.push_back(SentenceField("按当前口径真压会被拒: " + result.reason,
                                       frame::FieldAccent::Error));
    }
    fields.push_back(SentenceField("压缩前上下文(估算): " +
                                       lubancode::cli::FormatTokenCount(result.tokens_before) +
                                       " tokens(bytes/4)"));
    {
        std::ostringstream row;
        row << "可压范围: " << result.removed_messages << " 条消息,~"
            << lubancode::cli::FormatTokenCount(result.removed_tokens) << " tokens";
        if (!result.removed_turns.empty()) {
            row << "(" << result.removed_turns.front();
            if (result.removed_turns.size() > 1) {
                row << " … " << result.removed_turns.back();
            }
            row << ")";
        }
        fields.push_back(SentenceField(row.str()));
    }
    fields.push_back(SentenceField(
        "保留尾部: " + std::to_string(result.retained_messages) + " 条消息(受保护轮 " +
        (result.protected_turns.empty() ? std::string("无")
                                        : std::to_string(result.protected_turns.size())) +
        " 只)"));
    if (!result.step_scope.empty()) {
        fields.push_back(
            SentenceField("容量恢复会动当前轮闭合旧 step: " + result.step_scope.dump()));
    }
    if (result.window_unknown) {
        fields.push_back(SentenceField(tr("cmd.compact.window_unknown"), frame::FieldAccent::Muted));
    } else if (result.gate_checked) {
        std::ostringstream row;
        row << "发送前门禁: 估算输入 " << lubancode::cli::FormatTokenCount(result.estimated_input_tokens)
            << " / 预算 " << lubancode::cli::FormatTokenCount(result.gate_budget_tokens) << "(窗口 "
            << lubancode::cli::FormatTokenCount(options.budget.window_tokens.value_or(0)) << " − 输出预留 "
            << options.budget.output_reserve_tokens << " − 余量 " << options.budget.protocol_headroom_tokens
            << ")";
        if (result.retreat_steps > 0) {
            row << " → 装不下,需回退 " << result.retreat_steps << " 步";
        }
        row << (result.fits_budget ? " → 装得下" : " → 仍装不下");
        fields.push_back(SentenceField(row.str()));
    }
    // 签名/加密思考载荷的兼容决策与窗口未知是两笔账,分行如实报:
    // 干跑与实跑吃同一份判定。
    if (result.retained_prefix_bound_payload) {
        const char* key = "cmd.compact.replay_note_unknown";
        if (result.replay_support == lubancode::runtime::V3CompactReplaySupport::Supported) {
            key = "cmd.compact.replay_note_supported";
        } else if (result.replay_support ==
                   lubancode::runtime::V3CompactReplaySupport::Unsupported) {
            key = "cmd.compact.replay_note_unsupported";
        }
        fields.push_back(SentenceField(tr(key), frame::FieldAccent::Stats));
    }
    fields.push_back(SentenceField(
        std::string("输出预留: ") + std::to_string(options.budget.output_reserve_tokens) +
        " tokens;以上均为结构可回收量估算,摘要实际 token 须真压才可知。"));
    for (const std::string& note : result.notes) {
        fields.push_back(SentenceField(note, frame::FieldAccent::Stats));
    }
    EmitFrameLines(frame::RenderKeyValues("v3 compact 干跑(只算不压;未发请求、未动上下文)",
                                          fields, theme, frame::Light(), SessionFrameWidth()));
}

// T12-E(V3-GAP-07):AfterHardTrim 的 v3 收口——hard trim 动了刀,把损失
// 落到 32/16/8/4 KiB 派生预览与 context 提交(context.tool_previews.
// reduced,§4.38)。writer 已有降档原子提交(ReduceToolPreviews:派生 tool
// 消息 origin=context_runtime、sourceToolMessageRef 指原消息;原消息不改、
// 不重跑工具、artifact 不动),这里补生产驱动:
//   1. 取下一档(只降不升;已在 4 KiB 最低档则如实收场——最低档失败门槛
//      由提交边界的 preview_unrepresentable 把守,重读结果全量文件也绕不
//      过:重读结果的预览同吃 writer 档位);
//   2. 链上超新档的 tool 消息逐枚从结果仓原文重派生(ExpandResultPreview
//      → 读 artifacts 通道 → BuildToolPreview@新档),整枚换位,调用/结果
//      配对不拆散;
//   3. 原子换链后 ProjectV3ContextHistory + ReplaceHistory 换进 loop
//     (与 compact applied 同一安全点;本次请求已按硬截断视图发出,降档
//      提交使后续请求账实同链)。
// 某枚在新档装不下(preview_unrepresentable)则整次降档不做(fail
// closed——保命索对本次请求已兜底,后续请求仍按旧档发,不硬塞残次品)。
void ReduceV3ToolPreviewsAfterHardTrim(const CompactSessionInputs& in) {
    const lubancode::cli::Theme& theme = *in.theme;
    lubancode::runtime::TrajectorySessionLedger* ledger = in.trajectory;
    lubancode::trajectory::v3::V3Writer* writer = ledger->v3_main_writer();
    if (writer == nullptr) {
        return;  // 双保险:v2 会话不走这条收口
    }
    const std::uint64_t current_budget = writer->context().preview_budget_bytes;
    std::uint64_t next_budget = 0;
    for (const std::uint64_t tier : lubancode::trajectory::v3::kPreviewBudgets) {
        if (tier < current_budget && tier > next_budget) {
            next_budget = tier;  // 阶梯里比当前档低的最大一档
        }
    }
    if (next_budget == 0) {
        PrintNotice(theme, {"工具预览已在最低档 " + std::to_string(current_budget) +
                            " bytes,降档梯已尽;本次截断仅为请求视图的保命索,后续请求仍按最低档"
                            "的失败门槛收口(预览装不下即明败,不静默放行全文)。"});
        return;
    }
    auto ledger_or = lubancode::trajectory::v3::ReadV3Ledger(writer->path());
    if (!ledger_or.has_value()) {
        PrintNotice(theme, {"工具预览降档读不了账(" + ledger_or.error() + "),本次未提交降档。"},
                    frame::FieldAccent::Error);
        return;
    }
    const std::filesystem::path session_dir = writer->path().parent_path();

    // 链上超新档的 tool 消息 → 从结果仓原文重派生。
    std::vector<lubancode::trajectory::v3::V3Writer::PreviewReplacement> replacements;
    std::string hash_material;
    std::uint64_t tokens_before = 0;
    std::uint64_t tokens_after = 0;
    std::set<std::string> affected_actions;
    const auto actions = lubancode::trajectory::v3::FoldToolActions(*ledger_or);
    for (const auto& node : writer->context().chain) {
        const auto* line = ledger_or->FindMessage(node.message_ref);
        if (line == nullptr || line->message.value("role", std::string()) != "tool") {
            continue;
        }
        const auto content_it = line->message.find("content");
        if (content_it == line->message.end() || !content_it->is_string()) {
            continue;
        }
        const std::string& content = content_it->get_ref<const std::string&>();
        if (content.size() <= next_budget) {
            continue;  // 新档装得下,不必换版本
        }
        // 原文:tool 消息 → resultSelectionRef → persisted → artifacts。
        const auto projection = lubancode::trajectory::v3::ExpandResultPreview(
            *ledger_or, session_dir, line->message_id);
        std::string metadata_path;
        for (const auto& ref : projection.result_refs) {
            if (ref.value("kind", std::string()) == "result_metadata") {
                metadata_path = ref.value("path", std::string());
                break;
            }
        }
        if (metadata_path.empty()) {
            PrintNotice(theme, {"工具预览降档取不到结果原文(" + line->message_id +
                                " 的选用链缺 result_metadata),本次未提交降档。"},
                        frame::FieldAccent::Error);
            return;
        }
        std::ifstream metadata_file(session_dir / lubancode::tools::Utf8ToPath(metadata_path),
                                     std::ios::binary);
        if (!metadata_file.is_open()) {
            PrintNotice(theme, {"工具预览降档读不了结果仓描述(" + metadata_path + "),本次未提交降档。"},
                        frame::FieldAccent::Error);
            return;
        }
        std::string metadata_text((std::istreambuf_iterator<char>(metadata_file)),
                                  std::istreambuf_iterator<char>());
        const nlohmann::json metadata =
            nlohmann::json::parse(metadata_text, nullptr, /*allow_exceptions=*/false);
        if (metadata.is_discarded() || !metadata.is_object() || !metadata.contains("outputs") ||
            !metadata["outputs"].is_array()) {
            PrintNotice(theme, {"工具预览降档的结果仓描述不可解析(" + metadata_path + "),本次未提交降档。"},
                        frame::FieldAccent::Error);
            return;
        }
        lubancode::trajectory::v3::PreviewRequest preview_request;
        preview_request.max_preview_bytes = next_budget;
        for (const auto& output : metadata["outputs"]) {
            if (!output.is_object()) {
                continue;
            }
            lubancode::trajectory::v3::PreviewChannel channel;
            channel.channel = output.value("channel", std::string());
            channel.capture_complete = output.value("capture_complete", true);
            channel.capture_reason = output.value("capture_reason", std::string());
            channel.output_bytes = output.value("output_bytes", std::uint64_t{0});
            channel.output_bytes_lower_bound =
                output.value("byte_count_kind", std::string()) == "lower_bound";
            if (output.contains("ref") && output["ref"].is_object()) {
                // 降档重派生与提交边界同一追回口径(T17):预览给绝对路径,
                // 读原文用 session_dir 拼——降档后新预览的 full_output 不能
                // 又退回模型解析不了的相对路径。
                const std::string relative = output["ref"].value("path", std::string());
                channel.display_path =
                    relative.empty() ? std::string()
                                     : lubancode::tools::PathToUtf8(
                                           session_dir / lubancode::tools::Utf8ToPath(relative));
                std::ifstream data_file(session_dir / lubancode::tools::Utf8ToPath(relative),
                                        std::ios::binary);
                if (data_file.is_open()) {
                    channel.text = std::string((std::istreambuf_iterator<char>(data_file)),
                                               std::istreambuf_iterator<char>());
                }
            }
            preview_request.channels.push_back(std::move(channel));
        }
        const auto preview = lubancode::trajectory::v3::BuildToolPreview(preview_request);
        if (preview.preview_unrepresentable || preview.listing_overflow ||
            preview.text.size() > next_budget) {
            PrintNotice(theme, {"工具预览降到 " + std::to_string(next_budget) + " bytes 装不下必要来源(" +
                                line->message_id + "),本次未提交降档——最低档失败门槛不放宽。"},
                        frame::FieldAccent::Error);
            return;
        }
        hash_material += line->message_id;
        hash_material.push_back('\n');
        hash_material += std::to_string(content.size());
        hash_material.push_back('\n');
        tokens_before += lubancode::runtime::EstimateV3TokensUtf8Div4(content);
        tokens_after += lubancode::runtime::EstimateV3TokensUtf8Div4(preview.text);
        for (const auto& action : actions) {
            for (const auto& version : action.message_versions) {
                if (version.message_id == line->message_id) {
                    affected_actions.insert(action.tool_call_id);
                }
            }
        }
        replacements.push_back(lubancode::trajectory::v3::V3Writer::PreviewReplacement{
            line->message_id, preview.text, std::nullopt});
    }
    if (replacements.empty()) {
        // 降档无收益不空转提交(§4.38:仅当降档能产生足够收益时选择)。
        return;
    }
    std::vector<std::string> pairing_refs;
    for (const auto& action : actions) {
        if (affected_actions.count(action.tool_call_id) == 0) {
            continue;
        }
        if (action.assistant_message_ref.has_value()) {
            pairing_refs.push_back(*action.assistant_message_ref);
        }
        if (action.selected_event_ref.has_value()) {
            pairing_refs.push_back(*action.selected_event_ref);
        }
    }
    const auto reduced = writer->ReduceToolPreviews(
        next_budget, lubancode::hooks::Sha256Hex(hash_material), tokens_before, tokens_after,
        replacements, pairing_refs);
    if (!reduced.ok) {
        PrintNotice(theme, {"工具预览降档提交失败(" + reduced.error + ");本次请求已按硬截断视图" +
                            "发出,链未动,下次仍按 " + std::to_string(current_budget) + " bytes 档发。"},
                    frame::FieldAccent::Error);
        return;
    }
    // 换账:与 compact applied 同一安全点(投影重读验卷,读回即确认)。
    auto swapped = ledger->ProjectV3ContextHistory();
    if (swapped.has_value()) {
        in.agent->ReplaceHistory(std::move(*swapped));
        PrintNotice(theme, {"工具预览已降档提交(" + std::to_string(current_budget) + " → " +
                            std::to_string(next_budget) + " bytes," + std::to_string(replacements.size()) +
                            " 枚派生版本,原 artifact 未动);后续请求按新档发。"});
    } else {
        // T12-A 同款纪律:链已提交、内存换账失败——设置会话级执行阻断,
        // 话术照实,不带病继续发。
        ledger->BlockV3Execution(swapped.error());
        PrintNotice(theme, {"预览降档已提交,运行态未恢复(" + swapped.error() +
                            ");本场已停止后续模型请求,已提交链原样保留——请 /resume 沿已提交链重开。"},
                    frame::FieldAccent::Error);
    }
}

}  // namespace

// T12-A(V3-GAP-07 P0,SessionV3 旧设计清理单):v3 compact 分支的收场
// 分两笔账——"持久 applied"(compact.applied 已按 PowerLoss 落稳)与
// "运行态可继续"(链投影 ReplaceHistory 成功)。旧返回 bool applied 把两
// 笔混成一笔,投影失败也照走成功尾部;现在拆开:applied 是事实照报,
// runtime_ready=false 时设置会话级执行阻断(TrajectorySessionLedger::
// BlockV3Execution),后续模型请求/新工具/自动续跑在请求最终准入处被拒
//(不在本分支加早退——AppServer/Goal/Loop 殊途同门)。
struct V3CompactBranchOutcome {
    bool persisted_applied = false;  // compact.applied 已落稳(持久事实)
    bool runtime_ready = false;      // 内存换账成功,本场可继续执行
};

// v3 compact 的会话现场路:PreCompact 闸 → cheap 路由 → profile/校验清单
// 现场收集 → RunV3Compact → 记账/报数/PostCompact。trigger 顶层只分
// manual/auto;reason 按触发点给(threshold/pre_send_overflow/
// context_overflow;手动 user_command)。
V3CompactBranchOutcome RunV3CompactBranch(const std::string& args, const CompactSessionInputs& in,
                                          const std::string& trigger, const std::string& reason,
                                          bool midturn) {
    auto& out = lubancode::cli::TermOut();
    const lubancode::cli::Theme& theme = *in.theme;
    lubancode::runtime::TrajectorySessionLedger* ledger = in.trajectory;
    lubancode::trajectory::v3::V3Writer* writer = ledger->v3_main_writer();
    if (writer == nullptr) {
        return {};  // 分派门已在外层判过;双保险,不该走到
    }
    // T12-B(V3-GAP-07):/compact --dry-run 的 v3 接线——同一候选范围与
    // 容量规划器只算不压。干跑不进 PreCompact 闸(那是副作用 Hook),
    // 也不动 PostCompact;路由/预算照常收集(容量规划器的数字面)。
    bool dry_run = false;
    std::string focus = args;
    if (args == "--dry-run") {
        dry_run = true;
        focus.clear();
    } else if (args.rfind("--dry-run ", 0) == 0) {
        dry_run = true;
        focus = args.substr(std::string("--dry-run ").size());
    }
    // 压缩路由:与 v2 同一只(cheap 角色,回落 normal),不拿会话模型顶包。
    // 干跑不发包,backend 拿不到也照算(路由名照实进 profile)。
    const auto routed = in.route_compact();
    if (routed.backend == nullptr && !dry_run) {
        out << theme.error << "压缩路由找不到 provider \"" << routed.route.provider
            << "\",本次 compact 未执行" << theme.reset << "\n";
        return {};
    }
    lubancode::agent::CompactOptions options = in.build_compact_options();
    const lubancode::api::ReasoningConfig effective_reasoning =
        ResolveEffectiveCompactReasoning(routed, in.agent);
    options.budget.output_reserve_tokens =
        EffectiveCompactOutputReserveForV3(options, routed, effective_reasoning, in.agent);
    const std::string tool_artifact_dir =
        (writer->path().parent_path() / "artifacts" / "sha256").generic_string();
    if (dry_run) {
        NullV3CompactClient null_client(
            ForkedLivePrefixInspector(routed.backend, routed.route, in.agent, in.normal_backend,
                                      in.trajectory_wire, tool_artifact_dir));
        lubancode::runtime::V3CompactProfile profile;
        profile.provider = routed.route.provider;
        profile.wire = in.trajectory_wire;
        profile.model = routed.route.model;
        profile.main_provider = in.agent->provider();
        profile.main_wire = in.trajectory_wire;
        profile.main_model = in.agent->request_profile().model;
        profile.compact_window_tokens = options.budget.window_tokens.value_or(std::size_t{0});
        profile.compact_output_reserve_tokens = options.budget.output_reserve_tokens;
        profile.compact_margin_tokens = options.budget.protocol_headroom_tokens;
        profile.main_window_tokens = in.agent->runtime_profile().context_window_tokens;
        profile.main_output_reserve_tokens =
            EffectiveMainOutputReserveForCompact(in.agent->runtime_profile());
        lubancode::runtime::V3CompactRunInput run_input;
        run_input.trigger = trigger;
        run_input.reason = reason;
        run_input.dry_run = true;
        run_input.focus = focus;
        run_input.special_system = BuildV3CompactSpecialSystem(options.prompts_dir);
        run_input.requirements_snapshot = nlohmann::json::object(
            {{"requiredOpenItems", options.required_open_items}});
        // 估算槽是容量规划器本体(纯函数合同),干跑同用——用户同名替换的
        // 估算器对干跑数字同样生效,不与真跑各执一把尺。
        {
            lubancode::hooks::HookDispatcher* middleware_dispatcher = lubancode::app::HookRuntime();
            run_input.estimate = [middleware_dispatcher](const nlohmann::json& snapshot) {
                lubancode::runtime::MiddlewareHookContext estimate_context;
                estimate_context.purpose = "compact";
                return lubancode::runtime::EstimateBypassRequestTokens(
                    middleware_dispatcher, BuildSerializedCompactEstimateSnapshot(snapshot),
                    estimate_context);
            };
        }
        const lubancode::runtime::V3CompactRunResult result =
            lubancode::runtime::RunV3Compact(*writer, null_client, profile, std::move(run_input));
        PrintV3CompactDryRun(result, options, theme);
        return {};
    }
    // PreCompact 钩子闸:与 v2 同一道门,备份场景可以拦这一压。
    {
        lubancode::hooks::HookDispatcher* dispatcher = lubancode::app::HookRuntime();
        if (dispatcher != nullptr && !dispatcher->Empty() &&
            dispatcher->HasHandlersFor(lubancode::hooks::HookEvent::PreCompact)) {
            lubancode::hooks::HookPayload payload;
            payload.event = lubancode::hooks::HookEvent::PreCompact;
            payload.fields["trigger"] = trigger;
            payload.match_value = trigger;
            const auto merged = dispatcher->Emit(lubancode::hooks::HookEvent::PreCompact, payload);
            if (merged.blocked) {
                out << theme.error << "PreCompact 钩子拦下这次压缩: " << merged.block_reason
                    << theme.reset << "\n";
                return {};
            }
        }
    }

    lubancode::runtime::V3CompactProfile profile;
    profile.provider = routed.route.provider;
    profile.wire = in.trajectory_wire;
    profile.model = routed.route.model;
    // B 阶段(压缩后主模型回放)判定的责任身份是主模型,不是压缩路由:
    // 拒绝与诊断按这份点名。
    profile.main_provider = in.agent->provider();
    profile.main_wire = in.trajectory_wire;
    profile.main_model = in.agent->request_profile().model;
    // run_input.replay_support 保持缺省 Unknown:当前装配没有已接线的
    // 协议适配层证据(方言只声明"签名必须随块回传"的义务,不声明"前缀
    // 替换后仍有效")——拿不到就如实交未知,保真回放并标注,不猜。
    // Cc/Oc/Mc 认压缩路由自己的声明(BuildCompactOptions 现算的同一本账):
    // 窗口未知留 0——门禁不做,结果里明说,不假装核过。
    profile.compact_window_tokens =
        options.budget.window_tokens.value_or(std::size_t{0});
    profile.compact_output_reserve_tokens = options.budget.output_reserve_tokens;
    profile.compact_margin_tokens = options.budget.protocol_headroom_tokens;
    // 主模型窗口:loop 同步过的有效窗口(/context、/model 都走它);输出
    // 预留认运行档案的 max_tokens(unset = 0,第二道门禁按无预留核,数字
    // 都进校验详情,不藏)。
    profile.main_window_tokens = in.agent->runtime_profile().context_window_tokens;
    profile.main_output_reserve_tokens =
        EffectiveMainOutputReserveForCompact(in.agent->runtime_profile());

    lubancode::runtime::V3CompactRunInput run_input;
    run_input.trigger = trigger;
    run_input.reason = reason;
    // T12-C(V3-GAP-07):turn 中途的 parentTurnId 递真实主轮号(账本的
    // 活动主轮簿,BeginTurn/EndTurn 之间才非空);idle 手动/阈值触发按
    // 实际无活动主轮表达(parentTurnId 落 null),不伪造 parent。
    if (midturn) {
        run_input.parent_turn_id = ledger->OpenMainTurnId();
    }
    run_input.allow_closed_step_compaction = midturn;
    run_input.requirements_snapshot = nlohmann::json::object(
        {{"requiredOpenItems", options.required_open_items}});
    run_input.focus = args;
    // 压缩专用 system:compact-handoff 模块正文 + 机器合同(与 v2 指令同源,
    // 用户可在 ~/.lubancode/prompts/features/ 覆盖);守恒待办/重点/范围
    // 由运行时拼进末尾指令(P2)。
    run_input.special_system = BuildV3CompactSpecialSystem(options.prompts_dir);

    lubancode::agent::BackgroundCallAccounting accounting;
    if (profile.compact_output_reserve_tokens == 0 ||
        profile.compact_output_reserve_tokens > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
        out << theme.error << "压缩输出预算无效，本次未发模型。" << theme.reset << "\n";
        return {};
    }
    SampleModelV3CompactClient client(*routed.backend, routed.route, effective_reasoning,
        &accounting, static_cast<int>(profile.compact_output_reserve_tokens),
        in.agent, in.normal_backend, in.trajectory_wire, tool_artifact_dir);
    // LuaHook P0-B 遗留①(P1-C 补):compact 现场先把中间件事件账/子执行账
    // 绑到本场 v3 主写者(空闲压缩不在轮内,轮起的那次绑定可能已过期);
    // 遗留②:压缩请求的输入估算切到 PreRequest/estimate 槽位(§4.36
    // "估算=内置 hook"覆盖旁路请求;purpose=compact 进匹配与事件账)。
    {
        lubancode::hooks::HookDispatcher* middleware_dispatcher = lubancode::app::HookRuntime();
        lubancode::runtime::BindMiddlewareSessionWriter(
            middleware_dispatcher, &lubancode::runtime::DefaultHookServiceCenter(), writer);
        run_input.estimate = [middleware_dispatcher](const nlohmann::json& snapshot) {
            lubancode::runtime::MiddlewareHookContext estimate_context;
            estimate_context.purpose = "compact";
            return lubancode::runtime::EstimateBypassRequestTokens(
                middleware_dispatcher, BuildSerializedCompactEstimateSnapshot(snapshot),
                estimate_context);
        };
        // AR-10(采用门禁核完整主请求):把主请求固定事实铸进采用门禁的
        // 完整主请求预算评估口。估算走 PreRequest/estimate 同一只槽——
        // 用户替换了估算器,这道门禁与压缩请求同版本;未替换回落槽内置
        // bytes/4(按完整快照计,工具定义不再漏计)。输出预留认 extra_body
        // 显式覆盖与 MainSessionOutputReserveCap 封顶口径。facts 缺席
        // (装配没接)则口留空,门禁走旧路。
        if (in.main_request_facts) {
            run_input.main_request_budget =
                [middleware_dispatcher, facts_provider = in.main_request_facts,
                 agent = in.agent, backend = in.normal_backend](const nlohmann::json& candidate)
                -> std::expected<nlohmann::json, std::string> {
                    const lubancode::app::MainRequestFacts facts =
                        facts_provider ? facts_provider() : lubancode::app::MainRequestFacts{};
                    nlohmann::json snapshot = nlohmann::json::object();
                    snapshot["model"] = agent->request_profile().model;
                    const std::string candidate_system = candidate.value("system", std::string());
                    // 最终 system 叠层压过账本根基座;facts 没拼出来才回退。
                    snapshot["system"] = facts.system.empty() ? candidate_system : facts.system;
                    snapshot["messages"] =
                        candidate.contains("messages") && candidate["messages"].is_array()
                            ? candidate["messages"]
                            : nlohmann::json::array();
                    snapshot["tools"] = facts.tools;
                    std::uint64_t reserve =
                        EffectiveMainOutputReserveForCompact(agent->runtime_profile());
                    if (backend != nullptr) {
                        lubancode::api::Request probe;
                        probe.model = agent->request_profile().model;
                        lubancode::api::ApplyRequestProfile(probe, agent->request_profile());
                        probe.max_tokens = agent->runtime_profile().max_output_tokens;
                        const lubancode::api::PreparedWireRequest prepared =
                            backend->PrepareWireRequest(probe);
                        if (prepared.output_limit_overridden && prepared.output_limit.has_value() &&
                            *prepared.output_limit >= 0) {
                            reserve = static_cast<std::uint64_t>(*prepared.output_limit);
                        } else if (!prepared.output_limit_overridden &&
                                   !agent->runtime_profile().max_output_tokens.has_value() &&
                                   prepared.output_limit.has_value() && *prepared.output_limit >= 0) {
                            reserve = static_cast<std::uint64_t>(*prepared.output_limit);
                            const std::uint64_t cap = static_cast<std::uint64_t>(
                                lubancode::agent::MainSessionOutputReserveCap(
                                    agent->runtime_profile().context_window_tokens));
                            if (reserve > cap) {
                                reserve = cap;
                            }
                        }
                    }
                    if (reserve > 0) {
                        snapshot["control"]["maxOutputTokens"] = reserve;
                    }
                    lubancode::runtime::MiddlewareHookContext estimate_context;
                    estimate_context.purpose = "compact";
                    auto estimated = lubancode::runtime::EstimateBypassRequestTokens(
                        middleware_dispatcher, snapshot, estimate_context);
                    if (!estimated.has_value()) {
                        return estimated;
                    }
                    (*estimated)["outputReserveTokens"] = reserve;
                    return estimated;
                };
        }
    }
    const lubancode::runtime::V3CompactRunResult result =
        lubancode::runtime::RunV3Compact(*writer, client, profile, std::move(run_input));

    // 分角色记账:压缩用了谁,v2 同款一行交代。
    in.record_usage(lubancode::agent::ModelRole::Cheap, routed.route, accounting);
    for (const std::string& note : result.notes) {
        out << theme.stats << note << theme.reset << "\n";
    }
    if (result.window_unknown) {
        out << theme.stats << tr("cmd.compact.window_unknown") << theme.reset << "\n";
    }
    if (result.applied) {
        // D3(§5.1.2):applied 已按 PowerLoss 落稳(RunV3Compact 返回
        // applied 即账本行持久化确认)——同一安全点把新链投影换进 loop
        // 内存,对齐 v2 的 loop.ReplaceHistory 换账位。投影重读主卷验卷,
        // 读回即确认;不携旧史、不携内部 compact 问答,后续实发与账侧
        // prepared 引用同链。
        V3CompactBranchOutcome outcome;
        outcome.persisted_applied = true;
        {
            auto swapped = ledger->ProjectV3ContextHistory();
            if (swapped.has_value()) {
                in.agent->ReplaceHistory(std::move(*swapped));
                outcome.runtime_ready = true;
                if (in.context_tracker != nullptr && result.post_compact_input_tokens.has_value()) {
                    in.context_tracker->ApplyContextEstimate(*result.post_compact_input_tokens);
                }
            } else {
                // T12-A(V3-GAP-07 P0):applied 已落稳、内存换账失败——两笔
                // 账分开记。已提交链保留(不回写旧链、不重跑摘要覆盖);
                // 本场设置会话级执行阻断,后续模型请求/新工具/自动续跑在
                // 请求最终准入处被拒(ledger 层的门,AppServer/Goal/Loop
                // 同一道)。话术照实:压缩已提交、运行态未恢复,不打印
                // "校验通过"的成功尾部;PostCompact 表达持久完成但带
                // runtimeRestored=false,SessionStart(新上下文就绪)不发。
                ledger->BlockV3Execution(swapped.error());
                out << theme.error << "压缩已提交,运行态未恢复(" << swapped.error()
                    << ");本场已停止后续模型请求,已提交链原样保留——请 /resume 沿已提交链重开。"
                    << theme.reset << "\n";
                if (in.hysteresis != nullptr) {
                    // 滞回账认持久事实:applied 已生效,自动路不得立刻再压
                    // 一次(再压也是基于新链的无意义重试)。
                    in.hysteresis->armed = true;
                    in.hysteresis->last_post_tokens = result.tokens_after;
                    in.hysteresis->map_path_held = false;
                    // T12-D:上下文已持久变小(收益校验保证严格变小),溢出
                    // 门解除——后续自动轮可以再发。
                    in.hysteresis->overflow_held = false;
                    in.hysteresis->overflow_reason.clear();
                }
                if (in.session_compact_epoch != nullptr) {
                    *in.session_compact_epoch += 1;
                }
                if (in.emit_session_hook) {
                    in.emit_session_hook(
                        lubancode::hooks::HookEvent::PostCompact,
                        nlohmann::json{{"trigger", trigger}, {"runtimeRestored", false}}, trigger);
                }
                return outcome;
            }
        }
        if (in.hysteresis != nullptr) {
            in.hysteresis->armed = true;
            in.hysteresis->last_post_tokens = result.tokens_after;
            in.hysteresis->map_path_held = false;
            // T12-D:压缩已 applied(上下文严格变小),溢出门解除。
            in.hysteresis->overflow_held = false;
            in.hysteresis->overflow_reason.clear();
        }
        if (in.session_compact_epoch != nullptr) {
            *in.session_compact_epoch += 1;
        }
        out << theme.stats
            << trf("cmd.compact.result", result.tokens_before, result.tokens_after)
            << theme.reset << "\n";
        out << theme.stats
            << trf("router.compact_flash", lubancode::cli::FormatTokenCount(result.tokens_before),
                   lubancode::cli::FormatTokenCount(result.tokens_after),
                   "cheap:" + routed.route.model)
            << theme.reset << "\n";
        if (in.last_compact_line != nullptr) {
            *in.last_compact_line =
                "v3 compact:" + routed.route.model + " · " +
                lubancode::cli::FormatTokenCount(result.tokens_before) + "→" +
                lubancode::cli::FormatTokenCount(result.tokens_after) + " · " +
                (result.retreat_steps > 0 ? "回退 " + std::to_string(result.retreat_steps) + " 步 · "
                                          : std::string()) +
                "校验通过";
        }
        if (in.emit_session_hook) {
            in.emit_session_hook(lubancode::hooks::HookEvent::PostCompact,
                                 nlohmann::json{{"trigger", trigger}}, trigger);
            in.emit_session_hook(lubancode::hooks::HookEvent::SessionStart,
                                 nlohmann::json{{"source", "compact"}}, "compact");
        }
        return outcome;
    }
    if (result.terminal_kind == "busy") {
        out << theme.stats << "已有进行中的 compact(" << result.reason << "),本次不再开场。"
            << theme.reset << "\n";
        return {};
    }
    if (trigger == "auto" && in.hysteresis != nullptr && result.tokens_before > 0) {
        in.hysteresis->armed = true;
        in.hysteresis->last_post_tokens = static_cast<std::size_t>(result.tokens_before);
    }
    if (result.terminal_kind == "rejected" && result.reason == "no_eligible_history") {
        out << theme.error << tr("cmd.compact.empty") << theme.reset << "\n";
        return {};
    }
    out << theme.error << (midturn ? trf("compact.auto_failed", result.reason)
                                   : trf("cmd.compact.failed", result.reason))
        << theme.reset << "\n";
    return {};
}

// /compact 命令:窗口预算 + manifest 守恒校验 + 热区保留,一条路走到底。
// --dry-run 只算结构压缩的可回收量与钉住项,不发请求、不改历史。
CompactCommandResult HandleCompactCommand(const std::string& args, lubancode::agent::Agent& loop,
                                          lubancode::api::Backend& raw_backend,
                                          const lubancode::agent::ModelRoute& compact_route,
                                          const lubancode::cli::Theme& theme, bool spinner_enabled,
                                          const lubancode::agent::CompactOptions& options, int& compact_epoch,
                                          lubancode::agent::BackgroundCallAccounting* accounting) {
    const std::vector<lubancode::api::Message>& history = loop.History();
    if (history.empty()) {
        TermOut() << tr("cmd.compact.empty") << "\n";
        return {};
    }

    // --dry-run [--focus 文本] / --dry-run:只算不动手。
    bool dry_run = false;
    std::string focus = args;
    if (args == "--dry-run") {
        dry_run = true;
        focus.clear();
    } else if (args.rfind("--dry-run ", 0) == 0) {
        dry_run = true;
        focus = args.substr(std::string("--dry-run ").size());
    }
    if (dry_run) {
        lubancode::agent::StructuralCompressionOptions struct_options;
        lubancode::agent::StructuralCompressionStats struct_stats;
        (void)lubancode::agent::CompressWorkingView(history, struct_options, struct_stats);  // 只要账
        const std::size_t hot_from = lubancode::agent::HotZoneStartIndex(history);
        std::vector<lubancode::api::Message> hot(history.begin() + static_cast<std::ptrdiff_t>(hot_from),
                                                 history.end());
        TermOut() << tr("cmd.compact.dryrun.header") << "\n";
        TermOut() << trf("cmd.compact.dryrun.reclaim", struct_stats.reclaimable_bytes(),
                         struct_stats.duplicate_groups, struct_stats.superseded_observations,
                         struct_stats.offloaded_results)
                  << "\n";
        TermOut() << trf("cmd.compact.dryrun.pinned", lubancode::agent::EstimateHistoryTokens(hot),
                         options.required_open_items.size())
                  << "\n";
        // ---- turn 分区计划(Compact 四分区单·阶段 1):纯计算,不调模型 ----
        // 不发请求也能说清"若现在压缩,四份各有哪些 turn、各占多少 token、
        // 哪些 ToolResult 已外置"。计量用会话现场的结构压缩口径(与触发线、
        // 压缩前后账同一把尺),预算诊断用压缩路由自己的窗口。
        lubancode::agent::TurnPartitionBudgets plan_budgets;
        plan_budgets.structural = loop.context().structural_options();
        plan_budgets.compact_model = options.budget;
        const auto plan = lubancode::agent::BuildTurnPartitionPlan(history, options.partition_count, plan_budgets);
        TermOut() << trf("cmd.compact.dryrun.turnplan", plan.turns.size(), plan.partitions.size(),
                         plan.map_calls)
                  << "\n";
        if (plan.has_prior_archive) {
            TermOut() << trf("cmd.compact.dryrun.prior",
                             lubancode::cli::FormatTokenCount(plan.prior_archive_tokens))
                      << "\n";
        }
        for (const auto& partition : plan.partitions) {
            const std::size_t first_turn =
                partition.first_turn < plan.turns.size() ? plan.turns[partition.first_turn].number : 0;
            const std::size_t last_turn =
                partition.last_turn > 0 && partition.last_turn - 1 < plan.turns.size()
                    ? plan.turns[partition.last_turn - 1].number
                    : first_turn;
            TermOut() << trf("cmd.compact.dryrun.partition", partition.label,
                             first_turn, last_turn, lubancode::cli::FormatTokenCount(partition.working_tokens),
                             partition.externalized_results, partition.is_hot ? tr("cmd.compact.dryrun.hot_tag") : std::string())
                      << (partition.over_map_budget ? tr("cmd.compact.dryrun.over_tag") : std::string()) << "\n";
        }
        TermOut() << trf("cmd.compact.dryrun.offload", lubancode::cli::FormatTokenCount(plan.total_raw_tokens),
                         lubancode::cli::FormatTokenCount(plan.total_working_tokens), plan.externalized_results)
                  << "\n";
        if (!plan.compact_input_budget.has_value()) {
            TermOut() << theme.stats << tr("cmd.compact.window_unknown") << theme.reset << "\n";
        } else if (plan.any_turn_over_map_budget) {
            TermOut() << theme.error << trf("cmd.compact.dryrun.over_turn",
                                            lubancode::cli::FormatTokenCount(*plan.compact_input_budget))
                      << theme.reset << "\n";
        } else if (plan.any_partition_over_map_budget) {
            TermOut() << theme.error << trf("cmd.compact.dryrun.over_partition",
                                            lubancode::cli::FormatTokenCount(*plan.compact_input_budget))
                      << theme.reset << "\n";
        }
        if (plan.has_incomplete_tool_exchange) {
            TermOut() << theme.stats << tr("cmd.compact.dryrun.orphan") << theme.reset << "\n";
        }
        if (!plan.WorthCompacting()) {
            TermOut() << theme.error << tr("cmd.compact.dryrun.no_gain") << theme.reset << "\n";
        }
        return {};
    }

    // 压缩前后账走压力口径(P1-1 口径统一):与触发线、自动压缩、反涨闸同
    // 一把尺——拿未压缩全量估,重复工具结果全被虚算,压完的"瘦"是假瘦,
    // 反涨断言两边不可比。反涨闸本身见 RejectGrownCompactHistory。
    const std::size_t before_tokens = PressureEstimateTokens(loop, history);

    lubancode::agent::CompactOptions run_options = options;
    run_options.focus = focus;

    lubancode::cli::Spinner spinner(theme, spinner_enabled);
    // 双账压缩(四分区单·阶段 2-4):前分区各一次 map(严格 JSON
    // TurnGroupSummary),末份热区保原文;prior archive + 全部小结 + 热区
    // 原文一道 final reduce 出 UserContract + WorkState;校验过后才换账。
    // 结构压缩口径带会话现场那份(与触发线、反涨闸同一把尺)。
    const auto result = lubancode::agent::CompactTurnPartitioned(
        raw_backend, compact_route.model, history, run_options, loop.context().structural_options(),
        compact_route.effort, accounting);
    spinner.Stop();

    if (!result.has_value()) {
        TermOut() << theme.error << trf("cmd.compact.failed", result.error().message) << theme.reset << "\n";
        return {};
    }

    const auto& new_history = result->new_history;
    const std::size_t after_tokens = PressureEstimateTokens(loop, new_history);
    // 反涨闸(阶段 0):手工 /compact 与自动 TryRunCompact 共用同一只——新史
    // (压力口径)不比旧史小便拒收换账,旧 history 一字不动、事件不落盘。
    if (RejectGrownCompactHistory(theme, before_tokens, after_tokens)) {
        return {};
    }
    loop.ReplaceHistory(new_history);
    // (P0-6:compact_v2 事件行随 SessionStore 删除;压缩的持久账是
    // trajectory 的 compact.applied,由调用方在换账后落。)
    compact_epoch += 1;

    TermOut() << trf("cmd.compact.result", before_tokens, after_tokens) << "\n";
    if (result->metrics.hierarchical) {
        TermOut() << trf("cmd.compact.hierarchical", result->metrics.chunks, result->metrics.reduce_passes)
                  << "\n";
    }
    if (!options.budget.window_tokens.has_value()) {
        TermOut() << theme.stats << tr("cmd.compact.window_unknown") << theme.reset << "\n";
    }
    TermOut() << trf("cmd.compact.manifest", result->manifest.constraints.size(),
                     result->manifest.open_items.size())
              << "\n";
    return CompactCommandResult{/*applied=*/true, before_tokens, after_tokens,
                                result->manifest.constraints.size(), result->manifest.open_items.size()};
}
// /sessions(P0-2:数据源换 workspace 可重建索引)。默认只列当前
// workspace;`all` 扫 ~/.lubancode/workspaces/*/sessions/(经索引,不为
// 每次列表重放 Journal);`archived` 是归档只读入口。
void PrintSessionsCommand(const lubancode::runtime::TrajectorySessionLedger* ledger,
                          const std::string& args) {
    if (ledger == nullptr) {
        TermOut() << tr("session.no_home") << "\n";
        return;
    }
    if (args == "archived") {
        lubancode::trajectory::SessionIndexQuery query;
        query.archived_only = true;
        query.limit = 0;
        const auto page = ledger->ListWorkspaceSessions(query);
        if (page.entries.empty()) {
            if (!page.diagnostic.empty()) {
                TermOut() << trf("cmd.sessions.query_failed", page.diagnostic) << "\n";
                return;
            }
            TermOut() << tr("cmd.sessions.archived_none") << "\n";
            return;
        }
        TermOut() << trf("cmd.sessions.archived_header", page.total) << "\n";
        for (const auto& entry : page.entries) {
            // 续场标题继承源场(fork-as-new 不改名),拼"(续)"后缀区分,
            // 不标列表里就像重复了一场。
            std::string label = !entry.title.empty() ? entry.title : entry.first_user_text;
            if (!entry.resumed_from_session_id.empty()) {
                label += " ";
                label += tr("cmd.sessions.resumed_suffix");
            }
            TermOut() << "  " << entry.session_id << "\n"
                      << trf("cmd.sessions.entry",
                              lubancode::trajectory::FormatMillisAsLocalTimestamp(entry.updated_at_ms),
                              entry.message_count,
                              label.empty() ? tr("cmd.sessions.no_text")
                                             : lubancode::tools::TruncateUtf8Chars(label, 40))
                      << "\n";
        }
        TermOut() << tr("cmd.sessions.archived_hint") << "\n";
        return;
    }
    const bool all = args == "all";
    if (!args.empty() && !all) {
        TermOut() << tr("cmd.sessions.usage") << "\n";
        return;
    }
    lubancode::trajectory::SessionIndexQuery query;
    query.all_workspaces = all;
    query.limit = 20;
    const auto page = ledger->ListWorkspaceSessions(query);
    if (page.entries.empty()) {
        // 读取失败不冒充"没有会话"(R2):diagnostic 非空先报障碍。
        if (!page.diagnostic.empty()) {
            TermOut() << trf("cmd.sessions.query_failed", page.diagnostic) << "\n";
            return;
        }
        if (all) {
            TermOut() << trf("cmd.sessions.none_all", "workspaces") << "\n";
        } else {
            TermOut() << tr("cmd.sessions.none_here") << "\n";
        }
        return;
    }
    if (!page.diagnostic.empty()) {
        // 有货也有障碍:报在表头前,列表照给(能读到的部分)。
        TermOut() << trf("cmd.sessions.query_failed", page.diagnostic) << "\n";
    }
    TermOut() << trf("cmd.sessions.header", page.entries.size(),
                      all ? tr("cmd.sessions.scope_all") : tr("cmd.sessions.scope_here"))
              << "\n";
    for (std::size_t i = 0; i < page.entries.size(); ++i) {
        const auto& entry = page.entries[i];
        // 标题优先,没设过标题回退首句摘要。续场拼"(续)"后缀:标题是
        // 从源场继承的,不标就与源场同名同预览,看着像重复了一场。
        std::string label = !entry.title.empty() ? entry.title : entry.first_user_text;
        if (!entry.resumed_from_session_id.empty()) {
            label += " ";
            label += tr("cmd.sessions.resumed_suffix");
        }
        TermOut() << "  " << (i + 1) << ") " << entry.session_id << "\n"
                  << trf("cmd.sessions.entry",
                          lubancode::trajectory::FormatMillisAsLocalTimestamp(entry.created_at_ms),
                          entry.message_count,
                          label.empty() ? tr("cmd.sessions.no_text")
                                         : lubancode::tools::TruncateUtf8Chars(label, 40))
                  << "\n";
        // 单发轨迹断档单:one_shot 场照列照标——审计可读,单发语义不续
        //(编号仍可作 /resume 的指认,七步里明拒并说原因)。v3 老档没写
        // runKind 的标"种类未知",不暗当可续(R2)。
        if (entry.run_kind == "one_shot") {
            TermOut() << tr("cmd.sessions.oneshot_line") << "\n";
        } else if (entry.run_kind_unknown) {
            TermOut() << tr("cmd.sessions.kind_unknown") << "\n";
        }
        if (all) {
            TermOut() << trf("cmd.sessions.dir_line",
                              entry.cwd.empty() ? tr("cmd.sessions.dir_unknown")
                                                 : lubancode::tools::AbbreviateUtf8Middle(entry.cwd, 48))
                       << "\n";
        }
    }
}

// ---------------------------------------------------------------------------
// /resume 裸敲的全屏选择器(SessionPicker):打开时扫一回台账,键盘搜索
// 只筛内存;Filter(Cwd/All)与 Sort(Updated/Created)切换时重查一次
// catalog(指纹缓存,没动的场不重读)。Enter 回 id 交 ResumeSession,
// Esc 原路返回不动盘。
// ---------------------------------------------------------------------------

namespace {

// Ctrl+T 转录浮层取头尾各多少行(大文件按需读,掐中间)。
constexpr std::size_t kTranscriptHalfRows = 60;

// 存档时间串("yyyy-mm-dd HH:MM:SS")-> epoch 秒。本地时间口径(与落档
// 同一时区);认不出的串折 0(相对时间按"很久以前"算,不炸)。
long long SessionTsToEpoch(const std::string& ts) {
    if (ts.size() < 19) {
        return 0;
    }
    std::tm tm_buf{};
    tm_buf.tm_year = std::atoi(ts.substr(0, 4).c_str()) - 1900;
    tm_buf.tm_mon = std::atoi(ts.substr(5, 2).c_str()) - 1;
    tm_buf.tm_mday = std::atoi(ts.substr(8, 2).c_str());
    tm_buf.tm_hour = std::atoi(ts.substr(11, 2).c_str());
    tm_buf.tm_min = std::atoi(ts.substr(14, 2).c_str());
    tm_buf.tm_sec = std::atoi(ts.substr(17, 2).c_str());
    tm_buf.tm_isdst = -1;
#ifdef _WIN32
    return _mkgmtime(&tm_buf);
#else
    return timegm(&tm_buf);
#endif
}


// Ctrl+T 转录浮层的取数:整份读进来,取头尾各 max_half 行(大文件按需
// 读——只在浮层开了且选中 id 变了时被调一回,不是每键读盘)。事件行
// (compact/title/cwd/queue)不进转录,只摆消息行;用户/助手各按首块
// 文本拼一行(工具调用摆 "[工具] 名字"),像一份压缩的流水。
// Ctrl+T 转录浮层的取数(P0-2:从 Journal 折——ledger.MakeTranscriptExcerpt
// 单遍读 main.jsonl 的 input/model.output 首行,头尾各 max_half 行)。
std::vector<std::string> MakeTranscriptExcerpt(const lubancode::runtime::TrajectorySessionLedger* ledger,
                                               const std::string& id, std::size_t max_half) {
    if (ledger == nullptr) {
        return {};
    }
    return ledger->MakeTranscriptExcerpt(id, max_half);
}

// Ctrl+T 浮层的按页取数(P3 第二棒):v3 场走账本的 seq 游标分页
//(ReadTranscriptPage:投影一次入缓存,翻页只切缓存;行带角色与上下文
// 状态,压缩标记处插"前 ~N → 后 ~M tokens"摘要);v2 场照旧头尾截断
// 一页给全(游标恒空,翻页自然到头,画面与旧版一字不变)。
lubancode::cli::SessionTranscriptPage MakeTranscriptPage(
    const lubancode::runtime::TrajectorySessionLedger* ledger,
    const lubancode::cli::SessionTranscriptPageQuery& query) {
    lubancode::cli::SessionTranscriptPage page;
    if (ledger == nullptr) {
        return page;
    }
    if (const auto v3 = ledger->ReadTranscriptPage(query.session_id, query.before_seq,
                                                   query.after_seq, query.max_lines)) {
        page.lines = std::move(v3->lines);
        page.has_older = v3->has_older;
        page.has_newer = v3->has_newer;
        page.oldest_seq = v3->oldest_seq;
        page.newest_seq = v3->newest_seq;
        return page;
    }
    // v2/找不着:老路整段一次给(头尾各 kTranscriptHalfRows 行)。
    page.lines = MakeTranscriptExcerpt(ledger, query.session_id, kTranscriptHalfRows);
    return page;
}

}  // namespace

// /resume 裸敲的全屏选择器(SessionPicker;P0-2 数据源换 workspace 索引):
// 默认范围是当前 workspace(同仓子目录/linked worktree 一把钥匙),全部
// 范围扫所有 workspace。Enter 回 id 交 resume 七步;Esc 是用户取消
//(Cancelled,调用方原地返回不动盘)——与"面板开不了"(Unavailable,
// 调用方 fallback 最近一场)分态,不许混(beta.1 反弹一:混作 nullopt
// 后 Esc 也被 fallback 误恢复)。
ResumeTargetChoice PromptResumeTarget(const lubancode::runtime::TrajectorySessionLedger* ledger,
                                      const lubancode::cli::Theme& theme) {
    ResumeTargetChoice choice;  // 缺省 Unavailable
    if (ledger == nullptr) {
        TermOut() << tr("session.no_home") << "\n";
        return choice;
    }
    if (!lubancode::platform::StdinIsInteractive() || !lubancode::platform::ProbeStdoutConsole().is_console) {
        TermOut() << tr("cmd.resume.usage") << "\n";
        return choice;
    }

    // 打开时查一回(本 workspace 与全部都空才说"没什么可恢复")。单发轨迹
    // 断档单:选择器排除 one_shot 场——单发语义不续,面板里不摆续不了的场。
    // 读取失败(diagnostic 非空)如实报障碍,不冒充"没有会话"(R2)。
    lubancode::trajectory::SessionIndexQuery query;
    query.limit = 0;  // 面板自己管视口,数据一次给全
    query.exclude_one_shot = true;
    const auto cwd_first = ledger->ListWorkspaceSessions(query);
    if (cwd_first.total == 0) {
        lubancode::trajectory::SessionIndexQuery all_query;
        all_query.all_workspaces = true;
        all_query.limit = 0;
        all_query.exclude_one_shot = true;
        const auto all_first = ledger->ListWorkspaceSessions(all_query);
        if (all_first.total == 0) {
            if (!cwd_first.diagnostic.empty() || !all_first.diagnostic.empty()) {
                TermOut() << trf("cmd.resume.query_failed",
                                 !cwd_first.diagnostic.empty() ? cwd_first.diagnostic
                                                               : all_first.diagnostic)
                          << "\n";
                return choice;
            }
            TermOut() << tr("cmd.resume.none") << "\n";
            return choice;
        }
    }

    // 面板循环:换 Filter/Sort 重查索引(指纹没动的场不重读)再进面板,
    // 选中项按 id 留住。
    lubancode::cli::SessionPickerScope scope = lubancode::cli::SessionPickerScope::Cwd;
    lubancode::cli::SessionPickerSort sort = lubancode::cli::SessionPickerSort::Updated;
    std::string keep_id;  // 换筛选前的选中项,重进面板时守住它
    for (;;) {
        lubancode::trajectory::SessionIndexQuery index_query;
        index_query.all_workspaces = scope == lubancode::cli::SessionPickerScope::All;
        index_query.sort_by_created = sort == lubancode::cli::SessionPickerSort::Created;
        index_query.limit = 0;
        index_query.exclude_one_shot = true;  // 单发场不进续聊面板(不续,审计可读)
        const auto page = ledger->ListWorkspaceSessions(index_query);
        lubancode::cli::SessionPickerFeed feed;
        feed.entries.reserve(page.entries.size());
        const std::string now_key = lubancode::tools::NowTimestamp();
        const long long now = SessionTsToEpoch(now_key);
        for (const auto& entry : page.entries) {
            lubancode::cli::SessionPickerEntry row;
            row.id = entry.session_id;
            row.title = entry.title;
            row.preview = entry.first_user_text;
            row.cwd = entry.cwd;
            row.updated_ago = lubancode::cli::FormatSessionAgo(
                now, SessionTsToEpoch(lubancode::trajectory::FormatMillisAsLocalTimestamp(entry.updated_at_ms)));
            row.created_ago = lubancode::cli::FormatSessionAgo(
                now, SessionTsToEpoch(lubancode::trajectory::FormatMillisAsLocalTimestamp(entry.created_at_ms)));
            row.damaged = entry.damaged;
            row.run_kind_unknown = entry.run_kind_unknown;
            row.resumed_from = entry.resumed_from_session_id;  // 续场:行尾"(续)"+详情"续自"
            row.created_at = lubancode::trajectory::FormatMillisAsLocalTimestamp(entry.created_at_ms);
            row.updated_at = lubancode::trajectory::FormatMillisAsLocalTimestamp(entry.updated_at_ms);
            row.model = entry.model;
            row.message_count = static_cast<std::size_t>(entry.message_count);
            feed.entries.push_back(std::move(row));
        }
        feed.total = page.entries.size();
        feed.now_epoch = now;
        feed.diagnostic = page.diagnostic;  // 空态区分"读取失败"与"没有会话"
        // Ctrl+T 转录浮层:按需读盘(选中 id 变了面板才回调;P3 第二棒起
        // 翻页按 seq 游标补页,v3 场不反复全量重读)。
        lubancode::cli::SessionTranscriptProvider transcript =
            [ledger](const lubancode::cli::SessionTranscriptPageQuery& query) {
                return MakeTranscriptPage(ledger, query);
            };
        const auto result =
            lubancode::cli::RunSessionPickerPanel(feed, theme, scope, sort, keep_id, 12, transcript);
        if (!result.picked_id.has_value()) {
            if (result.scope != scope || result.sort != sort) {
                // 只是换了形状:带着新形状重查再进面板,不算取消;
                // 选中项按 id 留住。
                scope = result.scope;
                sort = result.sort;
                keep_id = result.selected_id;
                continue;
            }
            // 用户主动退出(Esc/Ctrl+C/EOF):Cancelled——调用方原地返回,
            // 不 fallback 不 resume。
            TermOut() << theme.stats << tr("cmd.resume.cancelled") << theme.reset << "\n";
            choice.outcome = ResumeTargetChoice::Outcome::Cancelled;
            return choice;
        }
        choice.outcome = ResumeTargetChoice::Outcome::Picked;
        choice.session_id = *result.picked_id;
        return choice;
    }
}

// /resume <编号或id> 和 --continue 共用的执行逻辑。target 是编号(按
// ListSessions 的倒序编号)、会话 id、或空串(--continue:最近一场)。
// 编号和"最近一场"都只在**本目录**(meta.cwd == 当前 cwd)的场子里数;
// 直接给 id 的仍然全局能找(拼路径兜底),跨目录恢复留了这条明路。
// 成功:回放事件 + 成对修补 + ReplaceHistory + 接管文件继续追加,返回 true;
// session_title 同步成存档里最后一条 title 事件(没有就清空)。
// quiet_if_none:--continue 本目录找不到任何存档时不报错、安静开新会话。
// worktree_session(0.27.x,可空):会话档 meta.cwd(含 cwd 事件回放)若指向
// 一间还在的 worktree 房,验明正身后把会话搬回去;房没了回落启动目录并
// 说一声;马甲房(.git 指回主仓那类)拒进并报原因。非空时成功恢复后由
// 调用方做一次目录善后同步(重拼系统提示那条路)。
// (P0-6:ResumeSession——旧 SessionStore 的 /resume 执行体——已删;
// 现行路是 trajectory 的 resume-as-new 七步,在 HandleSlashResume 里。)

// /export [路径]:当前会话导出 Markdown,默认写 sessions/<id>.md。
// 有存档文件就从文件读**全量流水**导出(压缩不丢内容,发生点插一行标注);
// 没有存档文件(没落过盘)退回导内存里这份历史。/title 设过的标题当大标题。
// (P0-6:HandleExportCommand——旧 SessionStore 的 /export 执行体——已删;
// 现行路折叠本场 ReplayState 投影导出,在 HandleSlashExport 里。)

// ---------------------------------------------------------------------------
// 会话命令 handler:原样搬自会话主循环的 slash case,行为一字未改。
// ---------------------------------------------------------------------------

// (P0-6:HandleClearCommand/HandleTitleCommand/HandleResumeCommand 的旧
// 存档实现已删——现行路分别在 HandleSlashClear/HandleSlashTitle/
// HandleSlashResume 的 trajectory 分支里。)

// ---------------------------------------------------------------------------
// 归档与永久删除(第四、五步):引用解析、确认屏、顶层命令与会话内命令。
// 搬与删全经 trajectory 的 SessionAdminOutcome 自由函数,这里不直接碰 filesystem。
// ---------------------------------------------------------------------------

namespace {

// 索引摘要 -> 引用解析候选账(P0-2:候选来自 workspace 索引;file_path
// 位置放 session 目录,消歧只认 id/标题)。默认只列活动会话;
// include_archived 连归档场一起列(unarchive 的目标恰是归档场)。
std::vector<lubancode::tools::SessionRefCandidate> MakeCandidates(
    const std::filesystem::path& workspaces_root, bool include_archived) {
    std::vector<lubancode::tools::SessionRefCandidate> out;
    lubancode::trajectory::SessionIndexQuery query;
    query.all_workspaces = true;
    query.include_archived = include_archived;
    query.limit = 0;
    const auto page = lubancode::trajectory::QueryWorkspaceSessions(workspaces_root, query);
    out.reserve(page.entries.size());
    for (const auto& entry : page.entries) {
        out.push_back(
            lubancode::tools::SessionRefCandidate{entry.session_id, entry.session_dir, entry.title});
    }
    return out;
}

// 短 id(列重名用):日期时刻段。
std::string ShortSessionId(const std::string& id) {
    if (id.size() >= 15 && id[8] == '-') {
        return id.substr(0, 15);
    }
    return id;
}

// 读一行(确认屏输入)。stdin_line 回调优先(测试可钉);null 走 std::cin;
// EOF 给空串 = 取消。
std::string ReadConfirmLine(const std::function<std::string()>& stdin_line) {
    if (stdin_line != nullptr) {
        return stdin_line();
    }
    std::string line;
    if (!std::getline(std::cin, line)) {
        return std::string();  // EOF:按取消
    }
    return line;
}

// 确认答案归一:y/yes(大小写不敏感、剥尾空白)才算确认;空答/别的都取消。
bool ConfirmAnswer(const std::string& answer) {
    std::string lowered;
    for (const char c : answer) {
        lowered += c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    }
    while (!lowered.empty() && (lowered.back() == ' ' || lowered.back() == '\r' || lowered.back() == '\n')) {
        lowered.pop_back();
    }
    return lowered == "y" || lowered == "yes";
}

}  // namespace

// 引用解析(P0-2:候选来自 workspace 索引,跨 workspace 也解得出)。
bool ResolveSessionReference(const std::filesystem::path& workspaces_root, const std::string& ref,
                             const std::function<std::string()>& stdin_line, bool include_archived,
                             std::string& out_id, std::string& out_title, std::string& out_message,
                             bool& ambiguous) {
    (void)stdin_line;
    ambiguous = false;
    out_id.clear();
    out_title.clear();
    out_message.clear();
    const auto candidates = MakeCandidates(workspaces_root, include_archived);
    const auto hits = lubancode::tools::ResolveSessionRef(candidates, ref, ambiguous);
    if (!hits.has_value() || hits->empty()) {
        out_message = trf("cmd.session.ref_not_found", ref);
        return false;
    }
    if (ambiguous) {
        // 重名/多义:列短 id,叫用户点明(绝不猜一场)。
        std::string ids;
        for (const auto& hit : *hits) {
            if (!ids.empty()) {
                ids += ", ";
            }
            ids += ShortSessionId(hit.id);
        }
        out_message = trf("cmd.session.ref_ambiguous", ref, ids);
        return false;
    }
    out_id = hits->front().id;
    out_title = hits->front().title;
    return true;
}

// 顶层 `lubancode archive|unarchive|delete <SESSION>`(P0-2:不进会话也
// 能办——workspaces 根由调用方递,搬删走 trajectory 管理自由函数,lifecycle
// intent/result + 状态图 + tombstone 与 app-server 同一条路)。
int HandleSessionManagementCommand(const std::filesystem::path& workspaces_root, int kind,
                                   const std::string& ref, bool force, const lubancode::cli::Theme& theme,
                                   const std::function<std::string()>& stdin_line) {
    (void)theme;
    if (workspaces_root.empty()) {
        TermOut() << tr("session.no_home") << "\n";
        return 1;
    }
    const bool is_delete = kind == 2;
    const bool is_archive = kind == 0;
    if (ref.empty()) {
        TermOut() << tr(is_delete ? "cmd.session.delete.usage" : "cmd.session.archive.usage") << "\n";
        return 1;
    }
    std::string id;
    std::string title;
    std::string message;
    bool ambiguous = false;
    // unarchive/delete 的目标可能在归档里(单子:删除只碰验明的那一份):
    // 候选连归档一起列。archive 只在活动会话里解(已归档的重复归档无意
    // 义,幂等成功)。
    if (!ResolveSessionReference(workspaces_root, ref, stdin_line, !is_archive, id, title, message,
                                 ambiguous)) {
        TermOut() << message << "\n";
        return 1;
    }

    // 目标所在 workspace 与摘要细节(确认屏要写标题/完整 id/cwd)。
    std::string owner_workspace_key;
    std::string cwd;
    std::string first_text;
    {
        lubancode::trajectory::SessionIndexQuery query;
        query.all_workspaces = true;
        query.include_archived = true;
        query.limit = 0;
        for (const auto& entry :
             lubancode::trajectory::QueryWorkspaceSessions(workspaces_root, query).entries) {
            if (entry.session_id == id) {
                owner_workspace_key = entry.workspace_key;
                cwd = entry.cwd;
                first_text = entry.first_user_text;
                if (title.empty()) {
                    title = entry.title;
                }
                break;
            }
        }
    }
    const std::int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::system_clock::now().time_since_epoch())
                                    .count();
    // 账本制:目录名是门牌不是 key,按各房 manifest 反查(owner key 刚从
    // 索引来,房必在;反查不到按找不到处置,不猜)。
    const std::filesystem::path workspace_dir =
        workspace::index::ResolveDirByWorkspaceKey(workspaces_root, owner_workspace_key)
            .value_or(std::filesystem::path());
    if (workspace_dir.empty()) {
        TermOut() << tr("cmd.sessions.dir_unknown") << "\n";
        return 1;
    }

    if (is_delete) {
        const std::string label = !title.empty()
                                      ? title
                                      : (!first_text.empty() ? first_text : tr("cmd.sessions.no_text"));
        // 确认屏:标题/完整 id/cwd/"永久删除"。缺省取消;EOF、空答皆取消。
        // --force 只给脚本:跳过确认(帮助里写明不可恢复)。
        bool confirmed = force;
        if (!confirmed) {
            TermOut() << tr("cmd.session.delete.confirm_header") << "\n"
                      << trf("cmd.session.delete.confirm_title",
                             lubancode::tools::TruncateUtf8Chars(label, 60))
                      << "\n"
                      << trf("cmd.session.delete.confirm_id", id) << "\n"
                      << trf("cmd.session.delete.confirm_cwd",
                             cwd.empty() ? tr("cmd.sessions.dir_unknown")
                                         : lubancode::tools::AbbreviateUtf8Middle(cwd, 60))
                      << "\n"
                      << tr("cmd.session.delete.confirm_prompt");
            TermOut().flush();
            confirmed = ConfirmAnswer(ReadConfirmLine(stdin_line));
            if (!confirmed) {
                TermOut() << tr("cmd.session.delete.cancelled") << "\n";
                return 1;
            }
        }
        const auto outcome = lubancode::trajectory::DeleteSessionDir(workspace_dir, id, "user_delete",
                                                                     now_ms);
        if (!outcome.ok()) {
            TermOut() << theme.error << trf("cmd.session.delete.failed", id) << ": "
                      << outcome.error_code << ": " << outcome.message << theme.reset << "\n";
            return 1;
        }
        TermOut() << trf("cmd.session.delete.done", id) << "\n";
        return 0;
    }

    const auto outcome = is_archive
                             ? lubancode::trajectory::ArchiveSessionDir(workspace_dir, id, now_ms)
                             : lubancode::trajectory::UnarchiveSessionDir(workspace_dir, id, now_ms);
    if (!outcome.ok()) {
        TermOut() << theme.error
                  << trf(is_archive ? "cmd.session.archive.failed" : "cmd.session.unarchive.failed", id)
                  << ": " << outcome.error_code << ": " << outcome.message << theme.reset << "\n";
        return 1;
    }
    TermOut() << trf(is_archive ? "cmd.session.archive.done" : "cmd.session.unarchive.done", id) << "\n";
    return 0;
}

// /archive(P0-2:当前场先封口再归档——running 场不进状态图的归档边;
// recorder 收柄由 CloseSession 办,没有旧 SessionStore 的句柄闸)。
bool ArchiveCurrentSession(lubancode::runtime::TrajectorySessionLedger* ledger,
                           const lubancode::cli::Theme& theme) {
    (void)theme;
    if (ledger == nullptr) {
        TermOut() << tr("session.no_home") << "\n";
        return false;
    }
    const std::string id = ledger->session_id();
    if (id.empty()) {
        TermOut() << tr("cmd.archive.not_active") << "\n";
        return false;
    }
    (void)ledger->CloseSession("archive");
    const std::string error = ledger->ArchiveSessionInWorkspace(id);
    if (!error.empty()) {
        TermOut() << theme.error << trf("cmd.session.archive.failed", id) << ": " << error
                  << theme.reset << "\n";
        return false;
    }
    TermOut() << trf("cmd.session.archive.done", id) << "\n";
    return true;
}

// /delete(P0-2:确认屏后封口 + tombstone + 删目录;删的是当前场,退出
// 是调用方的事)。
bool DeleteCurrentSession(lubancode::runtime::TrajectorySessionLedger* ledger,
                          const lubancode::cli::Theme& theme, const std::string& title,
                          const std::string& cwd, const std::function<std::string()>& stdin_line) {
    (void)theme;
    if (ledger == nullptr) {
        TermOut() << tr("session.no_home") << "\n";
        return false;
    }
    const std::string id = ledger->session_id();
    if (id.empty()) {
        TermOut() << tr("cmd.delete.not_active") << "\n";
        return false;
    }
    // 确认屏:标题/完整 id/cwd/"永久删除"。缺省取消;EOF、空答皆取消。
    const std::string label =
        !title.empty() ? title : (!cwd.empty() ? cwd : tr("cmd.sessions.no_text"));
    TermOut() << tr("cmd.session.delete.confirm_header") << "\n"
              << trf("cmd.session.delete.confirm_title", lubancode::tools::TruncateUtf8Chars(label, 60))
              << "\n"
              << trf("cmd.session.delete.confirm_id", id) << "\n"
              << trf("cmd.session.delete.confirm_cwd",
                     cwd.empty() ? tr("cmd.sessions.dir_unknown")
                                 : lubancode::tools::AbbreviateUtf8Middle(cwd, 60))
              << "\n"
              << tr("cmd.session.delete.confirm_prompt");
    TermOut().flush();
    if (!ConfirmAnswer(ReadConfirmLine(stdin_line))) {
        TermOut() << tr("cmd.session.delete.cancelled") << "\n";
        return false;
    }
    (void)ledger->CloseSession("delete");
    const std::string error = ledger->DeleteSessionInWorkspace(id, "user_delete");
    if (!error.empty()) {
        TermOut() << theme.error << trf("cmd.session.delete.failed", id) << ": " << error
                  << theme.reset << "\n";
        return false;
    }
    TermOut() << trf("cmd.session.delete.done", id) << "\n";
    return true;
}

// ---- /context 会话现场收集 与 /compact 会话接线(终端接线收尾单自大类
// 搬出;输出走 TerminalPort)。函数体原文随行,行为一字不差。 ------------

// 上下文预算单(§三/§四):统一预算修改入口——/context 带参与面板保存
// 共用一只。校验同一把尺(CheckContextWindowValue:面板拦的命令也拦,
// 超限拒绝不静默截断);值有变才写账(取消/无变更不写事件,重试不重复
// 落账);写不住如实说"仅本次生效",不装"已保存、恢复可用"。
bool ApplyContextWindowToSession(lubancode::cli::ContextTracker& tracker,
                                 lubancode::runtime::TrajectorySessionLedger* trajectory,
                                 const lubancode::config::ModelCatalog* catalog,
                                 const std::string& provider, const std::string& model,
                                 std::size_t tokens, const lubancode::cli::Theme& theme) {
    std::optional<std::size_t> declared_limit;
    if (catalog != nullptr) {
        const lubancode::config::ModelCatalogEntry* entry = catalog->FindByProviderAndSlug(provider, model);
        if (entry != nullptr && entry->context_window_tokens.has_value()) {
            declared_limit = entry->context_window_tokens;
        }
    }
    const auto check = lubancode::cli::CheckContextWindowValue(declared_limit, tokens);
    if (!check.ok) {
        TermOut() << theme.error << trf("cmd.context_window.reject.over_limit", tokens, check.limit)
                  << theme.reset << "\n";
        return false;
    }
    const std::size_t old_window = tracker.window_tokens();
    tracker.SetWindowBudget(tokens, lubancode::cli::ContextWindowSource::Manual, provider, model);
    bool persisted = false;
    if (trajectory != nullptr && tokens != old_window) {
        persisted = trajectory->RecordContextWindowChanged(tokens, old_window, provider, model,
                                                           "manual");
    }
    TermOut() << trf(persisted ? "cmd.context.window_changed_persisted"
                               : "cmd.context.window_changed",
                     tokens)
              << "\n";
    // 缩到当前占用之下:只提示压力,不清历史、不立即发压缩请求(§4.2)。
    if (tracker.ShouldAutoCompact()) {
        TermOut() << tr("cmd.context.compact_hint") << "\n";
    }
    return true;
}

void ApplyResumedContextWindow(lubancode::cli::ContextTracker& tracker,
                               lubancode::runtime::TrajectorySessionLedger* trajectory,
                               const lubancode::config::ModelCatalog* model_catalog,
                               const std::string& now_provider, const std::string& now_model,
                               const lubancode::trajectory::ReplayControlState* control,
                               const lubancode::cli::Theme& theme) {
    lubancode::cli::RestoredWindowInput input;
    if (control != nullptr) {
        input.session_window_present = control->context_window.has_value();
        input.session_window_tokens =
            control->context_window.has_value()
                ? static_cast<std::size_t>(control->context_window.value_or(0))
                : 0;
        input.session_provider = control->context_window_provider;
        input.session_model = control->context_window_model;
    }
    input.manual_override = tracker.window_manually_set();
    input.now_provider = now_provider;
    input.now_model = now_model;
    if (model_catalog != nullptr) {
        const lubancode::config::ModelCatalogEntry* entry =
            model_catalog->FindByProviderAndSlug(now_provider, now_model);
        if (entry != nullptr && entry->context_window_tokens.has_value()) {
            input.declared_limit = entry->context_window_tokens;
        }
    }
    const lubancode::cli::RestoredWindowDecision decision =
        lubancode::cli::ResolveRestoredContextWindow(input);
    if (decision.apply) {
        tracker.SetWindowBudget(decision.tokens, lubancode::cli::ContextWindowSource::Resumed,
                                now_provider, now_model);
        TermOut() << theme.stats << trf("resume_window.restored", decision.tokens) << theme.reset
                  << "\n";
    } else {
        const std::string identity =
            input.session_provider + "/" + input.session_model;
        const std::string now_identity = now_provider + "/" + now_model;
        TermOut() << theme.stats
                  << trf(decision.note,
                         input.session_window_present
                             ? std::to_string(input.session_window_tokens)
                             : std::string("0"),
                         identity.empty() ? std::string("?") : identity,
                         now_identity,
                         input.declared_limit.value_or(0))
                  << theme.reset << "\n";
    }
    // 落点场的预算底账(§四"新场保存初始有效预算快照"):套用了记
    // source=resumed 的裁决结果,回落也把当前有效值记成 initial——后续
    // 再 resume 有底账可比,不靠猜。写不住明说(裁决本身已生效,只是本
    // 次进程退出后可能丢)。
    if (trajectory != nullptr) {
        const bool written = trajectory->RecordContextWindowChanged(
            tracker.window_tokens(), 0, now_provider, now_model,
            decision.apply ? "resumed" : "initial");
        if (!written) {
            TermOut() << theme.stats << tr("resume_window.snapshot_failed") << theme.reset << "\n";
        }
    }
}

void RunContextCommand(const std::string& args, const ContextEstimateInputs& in,
                       const lubancode::cli::Theme& theme) {
    // 上下文预算单(§三/§四):带参分支先走统一预算入口——校验与面板同一
    // 把尺(超限拒绝并说明,不静默截断),有效修改写窗口事件;现场材料缺
    //(单测/单发)退化为只改 tracker 不写账。明细分支(裸敲)不受影响。
    if (!args.empty()) {
        const auto parsed = lubancode::config::ParseContextWindowTokens(args);
        if (!parsed.has_value()) {
            TermOut() << parsed.error() << "\n";
            return;
        }
        ApplyContextWindowToSession(*in.context_tracker, in.trajectory, in.model_catalog,
                                    in.active_provider != nullptr ? *in.active_provider : std::string(),
                                    in.current_model != nullptr ? *in.current_model : std::string(),
                                    *parsed, theme);
        return;
    }
    lubancode::agent::Agent& loop = *in.agent;
    lubancode::cli::ContextTracker& context_tracker = *in.context_tracker;
    // 裸敲才收集三类 token 估算(带参数走切窗口分支,收了也白收)。
    // 口径对齐"实际发出的请求",token 全按统一口径
    // (agent/context.hpp:ASCII 4 字符约 1 token,非 ASCII 每字
    // 约 1.5 token)折算:
    //   系统提示 = AgentLoop 那份拼装结果 + 目录 base_instructions
    //              + 魂(几层 Backend 包装发请求前拼进 system 的);
    //   工具定义 = registry 里"会真进 tools 数组"的工具(延迟
    //              机制开着就按谓词过滤成核心+已挂载)的
    //              名字+描述+schema,外加延迟索引段;
    //   对话历史 = 压力 dry-run 视图(P1-1 口径统一):与下一次真实请求、
    //              自动压缩触发线同一本。拿全量 history 估会把重复工具
    //              结果与超长回包虚算进去,真请求 47k 时显示 189k,用户
    //              看着贴阈值、模型其实远未到。
    std::size_t sys_tokens = 0;
    std::size_t tools_tokens = 0;
    std::size_t history_tokens = 0;
    // token 估算校准(token 估算校准单):三类估算乘会话校准系数——与 loop
    // 的双闸/预检同一只 (provider,model) 桶、同一枚中位系数,/context 打的
    // 数字与触发判定才是同一本账。状态行(样本数/比率/偏差)随占用卡片
    // 交给 HandleContextCommand;没接线或样本不足时系数 1.0,行为照旧。
    lubancode::agent::TokenCalibrator& calibrator = lubancode::agent::DefaultTokenCalibrator();
    // v3 会话判定(V3-REAL-03 显示面):v3 主路不参与在线校准——估算消费
    // utf8_bytes_div4、不记样本;进程级校准器里同进程 v2 旁路/子代理记下
    // 的系数不许乘进 v3 会话的显示。系数恒 1.0,校准状态行不取(卡片改打
    // v3 估算口径行)。
    const bool v3_session = in.trajectory != nullptr && in.trajectory->v3_main_writer() != nullptr;
    const double token_calibration =
        v3_session ? 1.0 : calibrator.Coefficient(loop.provider(), loop.request_profile().model);
    lubancode::agent::TokenCalibrationStatus token_calibration_status;
    // 精细分类明细(ContextBreakdownDetail,全量对齐截图式占用面板):按
    // 来源(内置/MCP/插件)拆工具定义,系统提示/技能目录分开算。只在裸敲
    // 分支填,带参数(切窗口)分支不碰。
    lubancode::cli::ContextBreakdownDetail breakdown_detail;
    if (args.empty()) {
        const std::size_t skills_tokens_raw =
            lubancode::agent::EstimateUtf8Tokens(in.prompt_options->skills_segment);
        sys_tokens = lubancode::agent::ApplyTokenCalibration(
            lubancode::agent::EstimateUtf8Tokens(
                lubancode::agent::AssembleSystemPrompt(*in.prompt_options)) +
                lubancode::agent::EstimateUtf8Tokens(*in.model_instructions) +
                lubancode::agent::EstimateUtf8Tokens(*in.soul),
            token_calibration);
        // 系统提示细分:技能目录清单(features/skills.md 模块紧随其后的那段
        // 名字+一句话说明列表)从系统提示总量里减出来单独称重;正文 = 总量
        // 减技能(下限钉 0),两者之和恒等于 sys_tokens,不另起一本账。
        breakdown_detail.skills_tokens = lubancode::agent::ApplyTokenCalibration(skills_tokens_raw, token_calibration);
        breakdown_detail.system_prompt_tokens =
            sys_tokens > breakdown_detail.skills_tokens ? sys_tokens - breakdown_detail.skills_tokens : 0;

        // 工具定义按来源三分(内置/MCP/插件):registry->RegistrationOf 是
        // 逐枚追踪单的唯一真源,不猜——MCP 与插件的 standalone 注册路此前
        // 漏记 source_kind(默认落 builtin),已在 tool_runtime.cpp 补齐,
        // 这里才拿得到真实分类。MCP 再按 server 分组,给下面的按 server 明细。
        std::size_t system_tools_raw = 0, mcp_tools_raw = 0, plugin_tools_raw = 0;
        std::map<std::string, std::pair<std::size_t, std::size_t>> mcp_server_raw;  // server -> {个数, tokens}
        for (const auto& tool : in.registry->All()) {
            if (!(*in.tool_filter)(*tool)) {
                continue;  // 延迟未挂载:不在 tools 数组里,不算
            }
            const std::size_t tool_raw = lubancode::agent::EstimateUtf8Tokens(tool->name()) +
                                         lubancode::agent::EstimateUtf8Tokens(tool->description()) +
                                         lubancode::agent::EstimateUtf8Tokens(tool->input_schema().dump());
            tools_tokens += tool_raw;
            const lubancode::tools::ToolRegistration* registration = in.registry->RegistrationOf(tool->name());
            const lubancode::tools::ToolSourceKind kind =
                registration != nullptr ? registration->source_kind : lubancode::tools::ToolSourceKind::Builtin;
            if (kind == lubancode::tools::ToolSourceKind::Mcp) {
                mcp_tools_raw += tool_raw;
                std::string server = registration != nullptr && !registration->source_instance.empty()
                                         ? registration->source_instance
                                         : tr("cmd.context.bd.mcp_server_unknown");
                auto& slot = mcp_server_raw[server];
                slot.first += 1;
                slot.second += tool_raw;
            } else if (kind == lubancode::tools::ToolSourceKind::PluginLua ||
                       kind == lubancode::tools::ToolSourceKind::PluginNative) {
                plugin_tools_raw += tool_raw;
            } else {
                system_tools_raw += tool_raw;
            }
        }
        breakdown_detail.system_tools_tokens = lubancode::agent::ApplyTokenCalibration(system_tools_raw, token_calibration);
        breakdown_detail.mcp_tools_tokens = lubancode::agent::ApplyTokenCalibration(mcp_tools_raw, token_calibration);
        breakdown_detail.plugin_tools_tokens = lubancode::agent::ApplyTokenCalibration(plugin_tools_raw, token_calibration);
        for (const auto& [server, count_tokens] : mcp_server_raw) {
            lubancode::cli::ContextBreakdownDetail::McpServerEntry entry;
            entry.server = server;
            entry.tool_count = count_tokens.first;
            entry.tokens = lubancode::agent::ApplyTokenCalibration(count_tokens.second, token_calibration);
            breakdown_detail.mcp_servers.push_back(std::move(entry));
        }
        std::sort(breakdown_detail.mcp_servers.begin(), breakdown_detail.mcp_servers.end(),
                 [](const auto& a, const auto& b) { return a.tokens > b.tokens; });

        if (in.tool_deferral) {
            tools_tokens += lubancode::agent::EstimateUtf8Tokens(
                lubancode::tools::BuildDeferredToolsIndexSegment(*in.registry, *in.loaded_tools));
            // deferred 三分桶是独立估算(索引行按 80 字节近似截断,不追求
            // 与上面那行逐字节对账——这份细分本就不进 tools_tokens 的总量
            // 恒等式,ContextBreakdownDetail 的注释已说破),按来源三分,
            // 只服务展示。
            for (const auto& tool : in.registry->All()) {
                if (!tool->deferred() || in.loaded_tools->count(tool->name()) != 0) {
                    continue;
                }
                const std::string& desc = tool->description();
                const std::string capped_desc = desc.size() > 80 ? desc.substr(0, 80) : desc;
                const std::size_t line_raw =
                    lubancode::agent::EstimateUtf8Tokens(tool->name()) + lubancode::agent::EstimateUtf8Tokens(capped_desc);
                const lubancode::tools::ToolRegistration* registration = in.registry->RegistrationOf(tool->name());
                const lubancode::tools::ToolSourceKind kind =
                    registration != nullptr ? registration->source_kind : lubancode::tools::ToolSourceKind::Builtin;
                if (kind == lubancode::tools::ToolSourceKind::Mcp) {
                    breakdown_detail.mcp_tools_deferred_tokens += line_raw;
                } else if (kind == lubancode::tools::ToolSourceKind::PluginLua ||
                           kind == lubancode::tools::ToolSourceKind::PluginNative) {
                    breakdown_detail.plugin_tools_deferred_tokens += line_raw;
                } else {
                    breakdown_detail.system_tools_deferred_tokens += line_raw;
                }
            }
            breakdown_detail.system_tools_deferred_tokens =
                lubancode::agent::ApplyTokenCalibration(breakdown_detail.system_tools_deferred_tokens, token_calibration);
            breakdown_detail.mcp_tools_deferred_tokens =
                lubancode::agent::ApplyTokenCalibration(breakdown_detail.mcp_tools_deferred_tokens, token_calibration);
            breakdown_detail.plugin_tools_deferred_tokens =
                lubancode::agent::ApplyTokenCalibration(breakdown_detail.plugin_tools_deferred_tokens, token_calibration);
        }
        tools_tokens = lubancode::agent::ApplyTokenCalibration(tools_tokens, token_calibration);
        // v3 会话:历史估算直接量 request_history——那才是实际发给模型的
        // 那本(预览在提交边界定形,请求视图原样重放);BuildPressureDryRunView
        // 走结构压缩决策路,v3 下与实际请求不是同一副牌。v2 照旧 dry-run。
        history_tokens = lubancode::agent::EstimateHistoryTokens(
            v3_session ? loop.context().request_history() : loop.context().BuildPressureDryRunView(),
            token_calibration);
        if (!v3_session) {
            token_calibration_status =
                calibrator.StatusOf(loop.provider(), loop.request_profile().model);
        }
    }
    // 分层占用 + 预算总账(第四期,规格"/context"节):视图各层
    // 枚数从决策台账数,预算从统一公式算,/context 打的就是
    // compact 用的同一本账。
    ContextLayersReport layers;
    if (args.empty()) {
        for (const auto& [id, decision] : loop.result_view_memo().decisions) {
            (void)id;
            switch (decision.kind) {
                case lubancode::agent::ResultViewKind::Full:
                case lubancode::agent::ResultViewKind::NewVersion:
                    layers.inline_full_results += 1;
                    break;
                case lubancode::agent::ResultViewKind::Artifact:
                    layers.artifact_previews += 1;
                    break;
                case lubancode::agent::ResultViewKind::DuplicateRef:
                    break;
            }
        }
        layers.reclaimable_bytes = loop.structural_stats().reclaimable_bytes();
        lubancode::agent::ContextBudgetInputs budget_inputs;
        budget_inputs.window_tokens = context_tracker.window_tokens() > 0
                                          ? std::optional<std::size_t>(context_tracker.window_tokens())
                                          : std::nullopt;
        budget_inputs.stable_system_tokens = lubancode::agent::EstimateUtf8Tokens(
            lubancode::agent::AssembleSystemPrompt(*in.prompt_options), token_calibration);
        budget_inputs.model_instructions_tokens =
            lubancode::agent::ApplyTokenCalibration(lubancode::agent::EstimateUtf8Tokens(*in.model_instructions) +
                                                       lubancode::agent::EstimateUtf8Tokens(*in.soul),
                                                   token_calibration);
        budget_inputs.tool_schemas_tokens = tools_tokens;
        budget_inputs.current_user_turn_tokens = lubancode::agent::EstimateHistoryTokens(
            std::vector<lubancode::api::Message>(loop.History().begin() +
                                                     static_cast<std::ptrdiff_t>(
                                                         lubancode::agent::HotZoneStartIndex(loop.History())),
                                                 loop.History().end()),
            token_calibration);
        budget_inputs.protected_hot_zone_tokens = lubancode::agent::kDefaultHotZoneTokens;
        // 输出预留(V3-REAL-08):预算总账吃 loop 同款封顶口径——能力级声明
        // 是"最多能给",ConfigFile 手笔之外超 MainSessionOutputReserveCap 的
        // 收进来。旧版把声明 524288 整份当预留,与 Hook 侧 32768 同屏打架,
        // 用户看不出哪枚是"本次真留的"。
        {
            std::size_t reserve = static_cast<std::size_t>(loop.runtime_profile().max_output_tokens.value_or(
                lubancode::agent::kUnsetOutputReserveEstimateTokens));
            if (loop.runtime_profile().max_output_tokens_source !=
                    lubancode::agent::OutputBudgetSource::ConfigFile &&
                reserve > static_cast<std::size_t>(lubancode::agent::MainSessionOutputReserveCap(
                              loop.runtime_profile().context_window_tokens))) {
                reserve = static_cast<std::size_t>(lubancode::agent::MainSessionOutputReserveCap(
                    loop.runtime_profile().context_window_tokens));
            }
            budget_inputs.requested_output_reserve_tokens = reserve;
        }
        budget_inputs.compact_prompt_overhead_tokens = 512;  // 压缩指令的公开估算档
        layers.budget = lubancode::agent::BuildContextBudgetPlan(budget_inputs);
        layers.last_compact_line = *in.last_compact_line;
    }
    // deferred_tool_mode(动态工具 PromptCache 守恒单 P0 起;P1 补 proxy
    // 档):裸敲才现场扫 registry 数待检索/全部延迟工具枚数,带参数分支
    //(切窗口)不打这行,跟其余三类 token 收集同一个 args.empty() 闸门。
    // proxy 模式下 loaded 集合恒空(tool_search 不再写它),待检索枚数
    // 就是全部延迟工具——如实数,不另造口径。
    DeferredToolModeSummary deferred_tool_summary;
    const DeferredToolModeSummary* deferred_tool_summary_ptr = nullptr;
    if (args.empty() && in.registry != nullptr) {
        deferred_tool_summary.enabled = in.tool_deferral;
        deferred_tool_summary.mode_label =
            in.proxy_reference
                ? lubancode::tools::DeferredToolModeLabel(lubancode::tools::DeferredToolMode::ProxyReference,
                                                          /*deferral_enabled=*/true)
                : in.native_reference
                      ? lubancode::tools::DeferredToolModeLabel(
                            lubancode::tools::DeferredToolMode::NativeReference, /*deferral_enabled=*/true)
                      : lubancode::tools::DeferredToolModeLabel(in.tool_deferral);
        for (const auto& tool : in.registry->All()) {
            if (!tool->deferred()) {
                continue;
            }
            ++deferred_tool_summary.total;
            if (in.loaded_tools == nullptr || in.loaded_tools->count(tool->name()) == 0) {
                ++deferred_tool_summary.pending;
            }
        }
        deferred_tool_summary_ptr = &deferred_tool_summary;
    }
    // 会话事实(V3-REAL-03/07/08/A02):v3 判定、最近请求冻结预算(Agent 运行
    // 态)、v3 结果仓统计(账本扫 artifacts/res-* 元数据,一文件一结果)。
    ContextSessionFacts session_facts;
    session_facts.v3_session = v3_session;
    if (loop.has_request_budget()) {
        session_facts.last_request_budget = &loop.last_request_budget();
    }
    if (v3_session) {
        const auto result_stats = in.trajectory->V3ResultStoreStatsOf();
        if (result_stats.has_value()) {
            session_facts.has_result_store_stats = true;
            session_facts.result_store_results = result_stats->results;
            session_facts.result_store_bytes = result_stats->total_bytes;
        }
    }
    HandleContextCommand(args, context_tracker, sys_tokens, tools_tokens, history_tokens, theme,
                         loop.cache_epoch(), &loop.runtime_profile(), in.usage_ledger, &layers,
                         in.roles_table, in.compact_partition_count, deferred_tool_summary_ptr,
                         v3_session ? nullptr : &token_calibration_status, session_facts,
                         // 走到这里 args 必空(函数顶部带参分支已 return),
                         // breakdown_detail 恒已填好。
                         &breakdown_detail);
    // §三:当前预算超目录已知上限的显式警示(旧档带进来的超限值不静默
    // 截断,明说待纠正;不带目录材料的现场跳过)。挂在明细卡末尾,预算
    // 与上限同屏可比。
    if (args.empty() && in.model_catalog != nullptr && in.active_provider != nullptr &&
        in.current_model != nullptr) {
        const lubancode::config::ModelCatalogEntry* entry =
            in.model_catalog->FindByProviderAndSlug(*in.active_provider, *in.current_model);
        if (entry != nullptr && entry->context_window_tokens.has_value() &&
            context_tracker.window_tokens() > *entry->context_window_tokens) {
            TermOut() << theme.error
                      << trf("cmd.context.window_over_limit", context_tracker.window_tokens(),
                             *entry->context_window_tokens)
                      << theme.reset << "\n";
        }
    }
}

void RunCompactCommand(const std::string& args, const CompactSessionInputs& in) {
    auto& out = lubancode::cli::TermOut();
    lubancode::agent::Agent& loop = *in.agent;
    const lubancode::cli::Theme& theme = *in.theme;
    // v3 会话分支(compact 全链单):账本是 v3 卷时走 RunV3Compact 全链
    //(§1.15 followup 语义的 CLI 命令入口,本棒先接 /compact);v2 会话
    // 恒 nullptr,下面老路一字不动。T12-A:applied 与运行态两笔账在分支
    // 内分开收场(投影失败即置会话级执行阻断),此处不再只认一个 bool。
    if (in.trajectory != nullptr && in.trajectory->v3_main_writer() != nullptr) {
        const V3CompactBranchOutcome outcome =
            RunV3CompactBranch(args, in, "manual", "user_command", /*midturn=*/false);
        (void)outcome;  // 呈现与阻断都在分支内落定;调用面无后戏
        return;
    }
    // PreCompact(trigger=manual):钩子可以拦这一压(备份场景)。
    {
        lubancode::hooks::HookDispatcher* dispatcher = lubancode::app::HookRuntime();
        if (dispatcher != nullptr && !dispatcher->Empty() &&
            dispatcher->HasHandlersFor(lubancode::hooks::HookEvent::PreCompact)) {
            lubancode::hooks::HookPayload payload;
            payload.event = lubancode::hooks::HookEvent::PreCompact;
            payload.fields["trigger"] = "manual";
            payload.match_value = "manual";
            const auto merged = dispatcher->Emit(lubancode::hooks::HookEvent::PreCompact, payload);
            if (merged.blocked) {
                out << theme.error << "PreCompact 钩子拦下这次压缩: " << merged.block_reason
                    << theme.reset << "\n";
                return;
            }
        }
    }
    // 压缩路由(模型分工第一期):/compact 走 cheap 角色的有效值
    // (cheap_model 未配置回落 normal;compact_model 旧字段只在
    // 没配 cheap 时顶替压缩)。backend 可能是跨 provider 的另一只
    // client,拿不到就明说,不拿会话模型顶包。
    const auto compact_routed = in.route_compact();
    if (compact_routed.backend == nullptr) {
        out << theme.error << "压缩路由找不到 provider \"" << compact_routed.route.provider
            << "\",本次 /compact 未执行" << theme.reset << "\n";
        return;
    }
    lubancode::agent::BackgroundCallAccounting compact_accounting;
    // P0-2 轨迹:typed 状态机开卷(§14.4)。requested 先 durable,随后才
    // 动手;old epoch 与输入状态指纹随账带出。flag 关的会话零调用。
    const std::string trajectory_state_before =
        in.trajectory != nullptr ? HistoryStateHash(loop.History()) : std::string();
    if (in.trajectory != nullptr) {
        in.trajectory->RecordCompactRequested("manual", *in.session_compact_epoch, trajectory_state_before);
    }
    // Token 账本单 A1:compact 子请求的旁路桥工厂随路由烤进 options。
    lubancode::agent::CompactOptions compact_options = in.build_compact_options();
    compact_options.bypass_recorder = CompactBypassFactory(in, compact_routed.route.provider);
    const auto compact_result =
        HandleCompactCommand(args, loop, *compact_routed.backend, compact_routed.route, theme,
                             in.spinner_enabled, std::move(compact_options), *in.session_compact_epoch,
                             &compact_accounting);
    // 分角色记账 + 状态栏短闪:压缩用了谁、前后多少,一行交代。
    in.record_usage(lubancode::agent::ModelRole::Cheap, compact_routed.route, compact_accounting);
    if (compact_result.applied) {
        // §2.2:手动 /compact 不受 map 防线滞回旗限制,成功换账即解旗。
        if (in.hysteresis != nullptr) {
            in.hysteresis->map_path_held = false;
            in.hysteresis->overflow_held = false;  // T12-D:上下文已变小,溢出门解除
            in.hysteresis->overflow_reason.clear();
        }
        out << theme.stats
            << trf("router.compact_flash", lubancode::cli::FormatTokenCount(compact_result.before_tokens),
                   lubancode::cli::FormatTokenCount(compact_result.after_tokens),
                   "cheap:" + compact_routed.route.model)
            << theme.reset << "\n";
        // 最近一次 compact 的台账(/context 展示,第四期)。
        *in.last_compact_line = "cheap:" + compact_routed.route.model + " · " +
                                lubancode::cli::FormatTokenCount(compact_result.before_tokens) + "→" +
                                lubancode::cli::FormatTokenCount(compact_result.after_tokens) + " · " +
                                std::to_string(compact_accounting.duration_ms / 1000) + "." +
                                std::to_string((compact_accounting.duration_ms % 1000) / 100) +
                                "s · 校验通过(双账+守恒)";
    }
    // P0-2 轨迹:applied/failed 按 Event 投影落账;原事件不改、不抄
    //(§14.4:只改变后续 request 的引用,不重写事实)。
    if (in.trajectory != nullptr) {
        if (compact_result.applied) {
            in.trajectory->RecordCompactApplied(trajectory_state_before, HistoryStateHash(loop.History()),
                                                compact_result.before_tokens, compact_result.after_tokens,
                                                *in.session_compact_epoch);
        } else {
            in.trajectory->RecordCompactFailed("compact_not_applied");
        }
    }
    if (compact_result.applied) {
        // PostCompact 审计 + 压缩后的上下文重注入走 SessionStart
        // (source=compact),不靠 PostCompact 硬塞(规格)。
        if (in.emit_session_hook) {
            in.emit_session_hook(lubancode::hooks::HookEvent::PostCompact, nlohmann::json{{"trigger", "manual"}},
                                 "manual");
            in.emit_session_hook(lubancode::hooks::HookEvent::SessionStart, nlohmann::json{{"source", "compact"}},
                                 "compact");
        }
    }
}

// ---- 自动压缩的会话现场路(终端接线收尾单自大类搬出;原文随行) ---------

bool TryRunCompact(bool midturn, const CompactSessionInputs& in, const std::string& reason) {
    auto& out = lubancode::cli::TermOut();
    lubancode::agent::Agent& loop = *in.agent;
    const lubancode::cli::Theme& theme = *in.theme;
    // v3 会话分支(compact 全链单,§4.37 自动路):外层水位触发
    //(reason=threshold)与发送前容量门禁不通过(reason=pre_send_
    // overflow)都从这进;T12-D 接齐第三种——provider 确认输入超窗的
    // reason=context_overflow(loop 的 SendOverflow 压力相递进)。v2 会话
    // 恒 nullptr,老路一字不动。
    if (in.trajectory != nullptr && in.trajectory->v3_main_writer() != nullptr) {
        const std::string effective_reason =
            reason.empty() ? (midturn ? "pre_send_overflow" : "threshold") : reason;
        if (effective_reason != "context_overflow" && in.hysteresis != nullptr &&
            in.hysteresis->armed) {
            const std::size_t v3_before_tokens = static_cast<std::size_t>(
                lubancode::runtime::EstimateV3CurrentChainTokens(*in.trajectory->v3_main_writer()));
            if (v3_before_tokens > 0 &&
                lubancode::agent::ShouldSkipCompactForHysteresis(in.hysteresis->last_post_tokens,
                                                                 v3_before_tokens)) {
                out << theme.stats
                    << trf("compact.hysteresis_skip",
                           lubancode::cli::FormatTokenCount(v3_before_tokens),
                           lubancode::cli::FormatTokenCount(in.hysteresis->last_post_tokens))
                    << theme.reset << tr("compact.hysteresis_skip_tail") << "\n";
                return false;
            }
        }
        out << theme.stats << tr(midturn ? "compact.midturn_start" : "compact.auto_start")
            << theme.reset << "\n";
        // 旧返回语义保持:applied(持久事实)= true;运行态失败已由分支
        // 内置阻断,不把"运行态未恢复"伪装成"没压成"。
        const V3CompactBranchOutcome outcome =
            RunV3CompactBranch(std::string(), in, "auto", effective_reason, midturn);
        // T12-D:provider 超窗触发的压缩收不了场(rejected/failed/busy 一律
        // 算)——挂溢出门,goal 自动续轮不得把同一份超限输入再发一遍;门
        // 只在 compact applied(上下文严格变小)或换场时解除。
        if (effective_reason == "context_overflow" && in.hysteresis != nullptr &&
            !outcome.persisted_applied) {
            in.hysteresis->overflow_held = true;
            in.hysteresis->overflow_reason = "compact_after_overflow_not_applied";
        }
        return outcome.persisted_applied;
    }
    // §2.2 滞回旗:map 防线拒收过一次,本会话自动路不再立刻重试 map 路
    //(真机事故:拒收 → 原史重发 → 预检再爆 → 再拒,死循环)。拒收当时的
    // 失败回执已把"手动 /compact 不受限"说清,这里静默收兵不刷屏;手动
    // /compact 不走这条路,成功换账即解旗。
    if (in.hysteresis != nullptr && in.hysteresis->map_path_held) {
        return false;
    }
    // 压缩路由(模型分工第一期):cheap 角色的有效值;跨 provider 拿不到
    // backend 就直接走 normal 修一次的路(同一只),失败再报,不静默截史。
    auto compact_routed = in.route_compact();
    // Token 账本单 A1:子请求旁路桥工厂随 cheap 路由烤进 options;回退
    // 修一次时换 normal 路由重烤(见下)。
    lubancode::agent::CompactOptions options = in.build_compact_options();
    options.bypass_recorder = CompactBypassFactory(in, compact_routed.route.provider);
    // 压缩前后账走压力 dry-run 口径(P1-1 口径统一):与触发线、下一次真实
    // 请求同一本——拿未压缩全量估,重复工具结果全被虚算,压完的"瘦"也是
    // 假瘦。/context 的"最近一次压缩"行、compact_v2 的 pre/post_tokens
    // 与状态栏短闪都从这两个数出。换账前对"新历史"也用同一把尺(临时
    // memo 的 dry-run),反涨断言两边才可比。估算与反涨闸都收拢成手工/
    // 自动共用的一只(PressureEstimateTokens / RejectGrownCompactHistory)。
    const std::size_t before_tokens = PressureEstimateTokens(loop, loop.History());

    // 滞回带(P1-1 连环压缩):上次压缩收口后新增不足滞回带,再压一次榨
    // 不出新空间——热区+存档本身就有十几 k 的底。同一 turn 无进展不得连
    // 压两次;跨 turn 的新用户输入自然带来增量,不受这条拦。
    if (in.hysteresis != nullptr && in.hysteresis->armed &&
        lubancode::agent::ShouldSkipCompactForHysteresis(in.hysteresis->last_post_tokens, before_tokens)) {
        out << theme.stats
            << trf("compact.hysteresis_skip", lubancode::cli::FormatTokenCount(before_tokens),
                   lubancode::cli::FormatTokenCount(in.hysteresis->last_post_tokens))
            << theme.reset << tr("compact.hysteresis_skip_tail") << "\n";
        return false;
    }

    // PreCompact(trigger=auto):自动/中途压缩也过一遍门,可拦。
    {
        lubancode::hooks::HookDispatcher* dispatcher = lubancode::app::HookRuntime();
        if (dispatcher != nullptr && !dispatcher->Empty() &&
            dispatcher->HasHandlersFor(lubancode::hooks::HookEvent::PreCompact)) {
            lubancode::hooks::HookPayload payload;
            payload.event = lubancode::hooks::HookEvent::PreCompact;
            payload.fields["trigger"] = "auto";
            payload.match_value = "auto";
            const auto merged = dispatcher->Emit(lubancode::hooks::HookEvent::PreCompact, payload);
            if (merged.blocked) {
                out << theme.error << "PreCompact 钩子拦下这次自动压缩: " << merged.block_reason
                    << theme.reset << "\n";
                return false;  // 压缩被拦不是错误:主流程照走,旧历史不动
            }
        }
    }

    out << theme.stats << tr(midturn ? "compact.midturn_start" : "compact.auto_start") << theme.reset << "\n";
    // P0-2 轨迹:auto/midturn 与 manual 同一状态机,只差 trigger(§14.4)。
    const std::string trajectory_state_before =
        in.trajectory != nullptr ? HistoryStateHash(loop.History()) : std::string();
    if (in.trajectory != nullptr) {
        in.trajectory->RecordCompactRequested(midturn ? "midturn" : "auto", *in.session_compact_epoch,
                                              trajectory_state_before);
    }
    lubancode::cli::Spinner spinner(theme, in.spinner_enabled);
    // 走路由给的 backend(cheap 跨 provider 时是另一只裸 client,理由同
    // /compact:压缩自己把 route.model 写进 request.model)。分层路:装得下
    // 单次摘要,装不下按 episode 分块 map、归并 reduce。
    lubancode::agent::BackgroundCallAccounting compact_accounting;
    lubancode::agent::ModelRole used_role = lubancode::agent::ModelRole::Cheap;
    // 双账压缩(四分区单·阶段 2-4):与手工 /compact 同一条路、同一套校验
    // 与反涨闸;map/reduce 都走压缩路由(cheap)的模型。
    auto result = lubancode::agent::CompactTurnPartitioned(
        compact_routed.backend != nullptr ? *compact_routed.backend : *in.normal_backend,
        compact_routed.route.model, loop.History(), options, loop.context().structural_options(),
        compact_routed.route.effort, &compact_accounting);

    // cheap 失败的回退(规格"失败与安全"):配了独立 cheap 路由(与 normal
    // 不同模型)、而压缩又没成(请求/校验任一环)时,先试 normal 修一次;
    // 仍失败旧史不动。回退要留痕:状态栏打一行,台账记一笔,不悄悄换人。
    // map 防线拒收(kMapDefenseRejectMarker)不修:那是确定性的形状判定,
    // 与模型无关,换 normal 只会原样再拒一次。
    const bool map_defense_reject =
        !result.has_value() &&
        result.error().message.find(lubancode::agent::kMapDefenseRejectMarker) != std::string::npos;
    if (!result.has_value() && !map_defense_reject && compact_routed.route.model != *in.current_model) {
        const auto repair_routed = in.route_repair();
        const std::string reason = result.error().message;
        in.record_fallback(lubancode::agent::TaskKind::Compact, lubancode::agent::ModelRole::Cheap,
                           lubancode::agent::ModelRole::Normal, reason);
        out << theme.stats
            << trf("router.fallback_flash", "cheap:" + compact_routed.route.model, "normal:" + repair_routed.route.model)
            << theme.reset << "\n";
        if (repair_routed.backend != nullptr) {
            // 回退换 normal 路由:旁路桥的 identity(provider)重烤,不拿
            // cheap 的名头记 normal 的请求。
            lubancode::agent::CompactOptions repair_options = options;
            repair_options.bypass_recorder = CompactBypassFactory(in, repair_routed.route.provider);
            result = lubancode::agent::CompactTurnPartitioned(*repair_routed.backend, repair_routed.route.model,
                                                               loop.History(), repair_options,
                                                               loop.context().structural_options(),
                                                               repair_routed.route.effort, &compact_accounting);
            if (result.has_value()) {
                compact_routed.route = repair_routed.route;
                used_role = lubancode::agent::ModelRole::Normal;
            }
        }
    }
    spinner.Stop();

    // 分角色记账:成功走的哪个角色就记哪笔(回退后是 normal)。
    in.record_usage(used_role, compact_routed.route, compact_accounting);

    if (!result.has_value()) {
        out << theme.error << trf("compact.auto_failed", result.error().message) << theme.reset
            << tr("compact.auto_failed_tail") << "\n";
        if (in.trajectory != nullptr) {
            in.trajectory->RecordCompactFailed(result.error().message);
        }
        // 失败也收滞回账:本 turn 的压缩尝试到此为止——同一段历史反复发
        // 摘要请求,烧的是几分钟一轮的压缩费,循环比失败更伤。保命索
        // 仍兜底,回执已在上面给了。
        if (in.hysteresis != nullptr) {
            in.hysteresis->armed = true;
            in.hysteresis->last_post_tokens = before_tokens;
            // §2.2:map 防线拒收挂滞回旗——本会话自动路不再立刻重试 map
            // 路,提示只打这一遭(下次触发静默收兵)。
            if (map_defense_reject) {
                in.hysteresis->map_path_held = true;
                out << theme.stats << tr("compact.map_hold") << theme.reset << "\n";
            }
        }
        return false;
    }

    const auto& new_history = result->new_history;
    const std::size_t new_tokens = PressureEstimateTokens(loop, new_history);
    // 反涨断言(P1-1):压缩后的新历史必须明显小于压缩前,否则换账就是
    // 反涨——存档添在没瘦的热区头上,真机 70.8k 压成 73.7k 还标"校验通过"。
    // 闸与手工 /compact 共用(RejectGrownCompactHistory)。拒收:旧历史不动,
    // 滞回账记上,回执讲清"当前轮占大头,压缩收窄不了"。
    if (RejectGrownCompactHistory(theme, before_tokens, new_tokens)) {
        if (in.hysteresis != nullptr) {
            in.hysteresis->armed = true;
            in.hysteresis->last_post_tokens = before_tokens;
        }
        if (in.trajectory != nullptr) {
            in.trajectory->RecordCompactFailed("grown_history_rejected");
        }
        return false;
    }
    loop.ReplaceHistory(new_history);
    const std::size_t after_tokens = new_tokens;  // 同一份历史,同一把尺,不重算
    // 成功换账:滞回账记上收口点;map 防线的滞回旗一并翻篇。
    if (in.hysteresis != nullptr) {
        in.hysteresis->armed = true;
        in.hysteresis->last_post_tokens = after_tokens;
        in.hysteresis->map_path_held = false;
        in.hysteresis->overflow_held = false;  // T12-D:上下文已变小,溢出门解除
        in.hysteresis->overflow_reason.clear();
    }
    // 状态栏短闪:压缩前后与所用角色一行交代(规格"运行提示")。
    out << theme.stats
        << trf("router.compact_flash", lubancode::cli::FormatTokenCount(before_tokens),
               lubancode::cli::FormatTokenCount(after_tokens),
               (used_role == lubancode::agent::ModelRole::Normal ? std::string("normal:") : std::string("cheap:")) +
                   compact_routed.route.model)
        << theme.reset << "\n";
    // 最近一次 compact 的台账(/context"最近一次 compact"一行,规格第四期)。
    *in.last_compact_line =
        (used_role == lubancode::agent::ModelRole::Normal ? std::string("normal:") : std::string("cheap:")) +
        compact_routed.route.model + " · " + lubancode::cli::FormatTokenCount(before_tokens) + "→" +
        lubancode::cli::FormatTokenCount(after_tokens) + " · " +
        std::to_string(compact_accounting.duration_ms / 1000) + "." +
        std::to_string((compact_accounting.duration_ms % 1000) / 100) + "s · 校验通过(双账+守恒)";

    *in.session_compact_epoch += 1;
    // (P0-6:compact_v2 事件行随 SessionStore 删除;持久账是 trajectory 的
    // compact.applied,紧接着落。)

    if (!options.budget.window_tokens.has_value()) {
        out << theme.stats << tr("cmd.compact.window_unknown") << theme.reset << "\n";
    }
    if (result->metrics.hierarchical) {
        out << trf("cmd.compact.hierarchical", result->metrics.chunks, result->metrics.reduce_passes) << "\n";
    }
    out << trf("compact.done_stats", after_tokens, result->manifest.constraints.size(),
               result->manifest.open_items.size())
        << "\n";
    if (midturn) {
        out << tr("compact.midturn_done") << "\n";
    }
    // PostCompact 审计 + 压缩后的上下文重注入走 SessionStart(source=
    // compact)——自动压缩后紧接着的续请求前送达,不拖到下一条用户消息
    // (本函数就活在那个安全点里)。
    if (in.emit_session_hook) {
        in.emit_session_hook(lubancode::hooks::HookEvent::PostCompact, nlohmann::json{{"trigger", "auto"}}, "auto");
        in.emit_session_hook(lubancode::hooks::HookEvent::SessionStart, nlohmann::json{{"source", "compact"}},
                             "compact");
    }
    return true;
}

void HandleContextPressure(const lubancode::agent::ContextPressure& pressure, const CompactSessionInputs& in) {
    auto& out = lubancode::cli::TermOut();
    const lubancode::cli::Theme& theme = *in.theme;
    if (pressure.phase == lubancode::agent::ContextPressure::Phase::PreRequest) {
        // 工具结果已攒完、请求尚未发出——正是不打断工具的安全点。撞线就
        // 在这里收一次历史,不再等下一条外层用户消息。
        if (pressure.projected_overflow) {
            TryRunCompact(/*midturn=*/true, in);
        }
        return;
    }
    if (pressure.phase == lubancode::agent::ContextPressure::Phase::SendOverflow) {
        // T12-D(V3-GAP-07):provider 确认输入超窗(§4.37 第三种触发
        // reason=context_overflow)。服务端拒掉的那份请求不重发(overflow
        // 不在请求级可重试表);当场收一次压缩,压不动就挂溢出门,goal
        // 自动续轮的重发由 goal 泵认领前的门拦下。
        out << theme.stats << "服务端确认输入超窗,先收一次压缩再继续(context_overflow)。"
            << theme.reset << "\n";
        TryRunCompact(/*midturn=*/true, in, /*reason=*/"context_overflow");
        return;
    }
    // AfterHardTrim:保命索这次真截了单条巨肥工具结果。显式告警,不许静默
    // 降级——用户须知道模型眼下已经看不到那段原文;完整流水仍在存档,
    // /export 可查。
    if (pressure.hard_truncated_results) {
        out << theme.error << tr("compact.hard_trim_results") << theme.reset << "\n";
        // T12-E(V3-GAP-07):v3 会话的 hard trim 收口——把这次有损截断落到
        // 32/16/8/4 KiB 派生预览与 context 提交(context.tool_previews.
        // reduced,§4.38),后续请求的账实同链;原 artifact 不动,调用/
        // 结果配对不拆散。本次请求仍按硬截断视图发出(保命索语义),降档
        // 提交使后续请求一致。
        if (in.trajectory != nullptr && in.trajectory->v3_main_writer() != nullptr) {
            ReduceV3ToolPreviewsAfterHardTrim(in);
        }
    }
}

// ---------------------------------------------------------------------------
// 命令分派注册制(会话终章):会话域的分派位。case 体原样自
// interactive_session 的大 switch 搬来;HC-06 第三小批起材料按查询/运行/
// 生命周期三面经各自窄 context(session_commands.hpp)递入。
// ---------------------------------------------------------------------------

void PrintSlashHelp() {
    // 名单与 --help、Tab 补全同源(P3-2):正文打 cli::FormatSlashCommandListLines()
    // 生成的行,不再手抄进 i18n 表——手抄那份漏了 /plan /agents /agent。
    TermOut() << tr("slash_help.body");
    for (const std::string& line : lubancode::cli::FormatSlashCommandListLines()) {
        TermOut() << line << "\n";
    }
    TermOut() << tr("slash_help.keys");
}

CommandFlow HandleSlashHelp(const SessionLifecycleContext& ctx,
                            const lubancode::cli::ParsedSlashCommand& parsed) {
    (void)ctx;
    (void)parsed;
    PrintSlashHelp();
    return CommandFlow::Continue;
}

// ---------------------------------------------------------------------------
// P0-3 轨迹档的边界命令:/clear 八步换账、/resume 七步、/export 读 ReplayState
// ---------------------------------------------------------------------------

namespace {

// /clear 的运行时参与人(§3.3.1 第 3 步):轨迹侧 SessionManager 掌账,
// 这里只交"事实申报"。后台子代理的收口是 bounded join——CancelAllTasks
// 后限时等它们把 terminal 写进旧目录;到点仍 running 的记 unknown,不
// 装成功(closed 硬门,§3.3.2)。
class TrajectoryClearParticipant : public lubancode::trajectory::ClearParticipant {
public:
    TrajectoryClearParticipant(lubancode::runtime::TrajectorySessionLedger* ledger,
                               lubancode::tools::AgentTool* agent_tool)
        : ledger_(ledger), agent_tool_(agent_tool) {}

    std::string CancelActiveTurn() override { return {}; }  // slash 只在空闲时分派

    std::vector<ChildClosure> CancelActiveChildren() override {
        std::vector<ChildClosure> closures;
        if (agent_tool_ == nullptr) {
            return closures;
        }
        std::vector<int> running;
        for (const auto& task : agent_tool_->TaskSummaries()) {
            if (task.state == lubancode::tools::AgentTaskState::Running) {
                running.push_back(task.id);
            }
        }
        if (running.empty()) {
            return closures;
        }
        (void)agent_tool_->CancelAllTasks();
        // bounded join:至多等两秒,子代理线程各自在旧目录落 terminal。
        for (int waited_ms = 0; waited_ms < 2000; waited_ms += 50) {
            bool any_running = false;
            for (const auto& task : agent_tool_->TaskSummaries()) {
                if (task.state == lubancode::tools::AgentTaskState::Running) {
                    any_running = true;
                    break;
                }
            }
            if (!any_running) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        for (const int task_id : running) {
            ChildClosure closure;
            closure.run_id = "task-" + std::to_string(task_id);
            closure.terminal_written = true;
            closure.unknown = false;
            for (const auto& task : agent_tool_->TaskSummaries()) {
                if (task.id == task_id && task.state == lubancode::tools::AgentTaskState::Running) {
                    closure.terminal_written = false;  // 等到点还没停:unknown 不装成功
                    closure.unknown = true;
                    break;
                }
            }
            closures.push_back(std::move(closure));
        }
        return closures;
    }

    std::vector<std::string> CancelQueuedItems() override {
        // P0-4 排队账顺接:活队列里所有"等下一轮"的条目逐枚申报,clear
        // 八步在旧账里落 control.queue.item.cancelled(reason=clear)。id 用
        // 轨迹口径的 "q-<n>",与 enqueue 时记下的一致,对账才对得上。
        // TargetGone/Failed(等用户处置的)也一并算未送达——清场就是全清。
        std::vector<std::string> ids;
        for (const auto& item : lubancode::cli::SessionSteeringQueue().Snapshot()) {
            ids.push_back(lubancode::cli::QueueItemId(item.id));
        }
        return ids;
    }

    std::string ActiveRecordSelectionId() override {
        return ledger_ != nullptr && ledger_->record_selection().active()
                   ? ledger_->record_selection().record_id()
                   : std::string();
    }

    void ResetInMemoryState() override {
        // 第 8 步的清内存由调用方在 ClearSession 返回后办(UI 重建、hooks)。
    }

private:
    lubancode::runtime::TrajectorySessionLedger* ledger_ = nullptr;
    lubancode::tools::AgentTool* agent_tool_ = nullptr;
};

}  // namespace

CommandFlow HandleSlashClear(const SessionLifecycleContext& ctx,
                             const lubancode::cli::ParsedSlashCommand& parsed) {
    (void)parsed;
    const lubancode::cli::Theme& theme = *ctx.theme;
    // stash 是"还没说出口的话",不跟 history 一锅清(规格:草稿各自存账);
    // 清场时提醒一句它还在。
    if (lubancode::cli::ComposerStashHasContent()) {
        TermOut() << theme.stats << tr("stash.still_there") << theme.reset << "\n";
    }
    // Plan / Persistent 模式单:/clear 起新 thread,回默认配置。计划
    // 成品与审阅悬稿一并翻篇,不继承。
    if (ctx.session_runtime->collaboration_mode() != lubancode::runtime::CollaborationMode::Default) {
        ctx.switch_collaboration_mode(lubancode::runtime::CollaborationMode::Default, "clear");
    }
    ctx.reset_plan_review();
    SessionCommandState session_state = ctx.make_session_command_state();
    // P0-3 轨迹档(P0-2 遗留#3 收口):clear 走 SessionManager 八步换账
    //(§3.3.1)——旧账封口、新账开张,不复用 ID、不继承 history。flag 关
    // 照旧路,一字不变。
    if (ctx.trajectory != nullptr) {
        if (ctx.spinner_enabled) {
            ClearAndPrintBanner(*ctx.config, theme);
        }
        TrajectoryClearParticipant participant(ctx.trajectory, ctx.agent_tool);
        lubancode::trajectory::ClearRequest request;
        request.reason = "user_clear";
        request.user_initiated = true;
        const auto outcome = ctx.trajectory->ClearSession(request, &participant);
        if (!outcome.error_code.empty()) {
            TermOut() << theme.error << "clear 换账失败(" << outcome.error_code << "): "
                      << outcome.message << theme.reset << "\n";
            return CommandFlow::Continue;
        }
        // 第 8 步:清内存(与旧路同一套善后;store.Reset 无害——轨迹档
        // 旧档未开,原就是空操作)。
        session_state.rebuild_loop(false);
        if (session_state.on_agents_cleanup) {
            session_state.on_agents_cleanup();
        }
        session_state.start_ts = lubancode::tools::NowIdTimestamp();
        if (session_state.on_session_restarted) {
            session_state.on_session_restarted();
        }
        session_state.title.clear();
        // §五(清话统计修复):ClearSession 成功后才清统计——tracker 具名
        // 重置(窗口与来路保留,占用/缓存/累计/请求账全清,旧场迟到 usage
        // 丢弃闸上膛)、分角色用量账清零、最近压缩台账清空。失败路在上面
        // 早退,旧场统计原样保留。与 Agent 重建、新场 ID 同一成功收尾,
        // 不留"新历史配旧统计"。
        if (ctx.context_tracker != nullptr) {
            ctx.context_tracker->ResetSession();
        }
        if (ctx.model_router != nullptr) {
            ctx.model_router->ledger().Clear();  // 进程级累计不冒充新场累计
        }
        if (ctx.last_compact_line != nullptr) {
            ctx.last_compact_line->clear();  // 旧场的压缩摘要不带到新场
        }
        // §四:新场初始有效预算快照——/clear 保留窗口设置(§五明文:本项
        // 不借机改预算),把这份有效值如实落进新账,后续 resume 有底账。
        if (ctx.trajectory != nullptr && ctx.active_provider != nullptr && ctx.current_model != nullptr) {
            (void)ctx.trajectory->RecordContextWindowChanged(
                ctx.context_tracker != nullptr ? ctx.context_tracker->window_tokens() : 0, 0,
                *ctx.active_provider, *ctx.current_model, "initial");
        }
        TermOut() << tr("cmd.clear.done") << "\n";
        return CommandFlow::Continue;
    }
    // (P0-6:旧路已删;/clear 现行路是 trajectory 新场,账本恒开。)
    TermOut() << tr("session.no_home") << "\n";
    return CommandFlow::Continue;
}

CommandFlow HandleSlashContext(const SessionQueryContext& ctx,
                               const lubancode::cli::ParsedSlashCommand& parsed) {
    // /context presenter(终端接线收尾单):三类 token 与分层预算的现场收集
    // 在本文件,分派位只装材料。
    lubancode::app::ContextEstimateInputs context_in;
    context_in.prompt_options = ctx.prompt_options;
    context_in.model_instructions = ctx.current_model_instructions.get();
    // Soul 会话冻结单 P0(§六):/context 的 token 估算吃本会话实际快照
    //(真发的那份魂),不吃 configured 默认。
    context_in.soul = ctx.soul_session != nullptr ? &ctx.soul_session->content : ctx.current_soul.get();
    context_in.registry = ctx.registry;
    context_in.tool_filter = ctx.main_tool_filter;
    context_in.tool_deferral = ctx.main_deferral;
    context_in.proxy_reference = ctx.main_proxy_reference;
    context_in.native_reference = ctx.main_native_reference;
    context_in.loaded_tools = &**ctx.loaded_tools;
    context_in.agent = ctx.main_agent;
    context_in.context_tracker = ctx.context_tracker;
    context_in.usage_ledger = ctx.model_router != nullptr ? &ctx.model_router->ledger() : nullptr;
    // 三角色有效路由(问题 6):与 /model roles 同一份 ModelRouterService
    // 的 Table(),栈上存一份给本次打印用(分角色账列全三角色 + 回落口径)。
    lubancode::agent::ModelRouteTable roles_table_storage;
    if (ctx.model_router != nullptr) {
        roles_table_storage = ctx.model_router->Table();
        context_in.roles_table = &roles_table_storage;
    }
    context_in.trajectory = ctx.trajectory;
    context_in.last_compact_line = ctx.last_compact_line;
    // 上下文预算单(§三/§四):带参分支的统一预算入口材料——身份与目录。
    context_in.active_provider = ctx.active_provider;
    context_in.current_model = ctx.current_model.get();
    context_in.model_catalog = ctx.model_catalog;
    if (ctx.config != nullptr) {
        context_in.compact_partition_count = ctx.config->compact_partition_count;
    }
    RunContextCommand(parsed.args, context_in, *ctx.theme);
    if (!parsed.args.empty() && ctx.sync_request_policy) {
        ctx.sync_request_policy();
    }
    return CommandFlow::Continue;
}

// ---------------------------------------------------------------------------
// /context-window(ContextWindow交互面板单):同屏调当前模型的窗口预算与
// 思考强度。面板本体(候选生成/状态机/TTY 宿主)在 cli/context_window_
// panel;这里只做接线与应用。两项一起校验一起应用,不留半笔状态(§七)。
// ---------------------------------------------------------------------------

ContextWindowPanelValidation ValidateContextWindowPanelSelection(
    const std::string& opened_provider, const std::string& opened_model,
    const std::string& now_provider, const std::string& now_model,
    const lubancode::cli::ContextWindowCandidates& window_now,
    const lubancode::cli::ThinkEffortCapability& effort_now,
    const lubancode::config::ModelCatalogEntry* entry_now,
    lubancode::api::ReasoningHistoryMode think_history,
    const ContextWindowPanelSelection& selection) {
    ContextWindowPanelValidation out;
    // 面板打开期间模型换了:拒绝提交,不能给新模型写旧选项(§七.4)。
    if (opened_provider != now_provider || opened_model != now_model) {
        out.error = "cmd.context_window.reject.model_changed";
        out.error_arg0 = opened_provider + "/" + opened_model;
        out.error_arg1 = now_provider + "/" + now_model;
        return out;
    }
    if (selection.window_changed) {
        bool present = false;
        for (const std::size_t value : window_now.values) {
            if (value == selection.window_tokens) {
                present = true;
                break;
            }
        }
        if (!present) {
            out.error = "cmd.context_window.reject.window_stale";
            return out;
        }
    }
    if (selection.effort_changed) {
        if (effort_now.control != lubancode::cli::ThinkEffortControl::Adjustable ||
            lubancode::cli::FindThinkEffortIndex(effort_now, selection.effort_value) ==
                static_cast<std::size_t>(-1)) {
            out.error = "cmd.context_window.reject.effort_stale";
            return out;
        }
        (void)think_history;  // 关思考即可暂停回传,不再与 history all 冲突。
    }
    out.ok = true;
    return out;
}

CommandFlow HandleSlashContextWindow(const SessionQueryContext& ctx,
                                     const lubancode::cli::ParsedSlashCommand& parsed) {
    const lubancode::cli::Theme& theme = *ctx.theme;
    if (!parsed.args.empty()) {
        // 第一版不带参数(§二:不新增自定义输入框);带参数给一行用法。
        TermOut() << tr("cmd.context_window.usage") << "\n";
        return CommandFlow::Continue;
    }
    const std::string provider_at_open = *ctx.active_provider;
    const std::string model_at_open = *ctx.current_model;
    const lubancode::config::ModelCatalogEntry* entry_at_open =
        ctx.model_catalog->FindByProviderAndSlug(provider_at_open, model_at_open);

    lubancode::cli::ContextWindowPanelView view;
    view.window = lubancode::cli::BuildContextWindowCandidates(
        entry_at_open != nullptr ? entry_at_open->context_window_tokens : std::optional<std::size_t>{},
        ctx.context_tracker->window_tokens());
    view.effort = lubancode::cli::ResolveThinkEffortCapability(entry_at_open,
                                                               ctx.config->provider_think_levels,
                                                               *ctx.current_think);
    // 标题:展示名优先,附 provider 与模型 ID——不同 provider 的同名模型须
    // 能辨识,不让用户调错端点(§三)。
    {
        const std::string identity = provider_at_open + "/" + model_at_open;
        const std::string display =
            entry_at_open != nullptr && !entry_at_open->display_name.empty() &&
                    entry_at_open->display_name != model_at_open
                ? entry_at_open->display_name + "(" + identity + ")"
                : identity;
        view.model_title = trf("cw_panel.model_title", display);
    }
    // 初始索引:当前值所在(窗口/effort 候选都必含当前值;不在声明表就按
    // 未验证档兜底)。找不到钳 0(防御,正常不会走到)。
    for (std::size_t i = 0; i < view.window.values.size(); ++i) {
        if (view.window.values[i] == view.window.current_window) {
            view.window_index = i;
            break;
        }
    }
    const std::size_t effort_index =
        lubancode::cli::FindThinkEffortIndex(view.effort, *ctx.current_think);
    view.effort_index = effort_index == static_cast<std::size_t>(-1) ? 0 : effort_index;
    view.original_window_index = view.window_index;
    view.original_effort_index = view.effort_index;
    view.focus = 0;  // 默认焦点在 Context Window(§三)

    const lubancode::cli::ContextWindowPanelResult result =
        lubancode::cli::RunContextWindowPanel(view, theme);
    if (!result.opened) {
        // 非交互环境不读键、不挂起(§三):短说明指向既有命令。
        TermOut() << tr("cmd.context_window.non_tty") << "\n";
        return CommandFlow::Continue;
    }
    if (!result.saved) {
        TermOut() << tr("cmd.context_window.cancelled") << "\n";
        return CommandFlow::Continue;
    }

    // 面板确认 → 选择值(不是索引)。不可调行不会产生变更(候选数 <= 1,
    // 左右键无动作)。
    ContextWindowPanelSelection selection;
    selection.window_changed =
        result.window_index != view.original_window_index && result.window_index < view.window.values.size();
    if (selection.window_changed) {
        selection.window_tokens = view.window.values[result.window_index];
    }
    selection.effort_changed = result.effort_index != view.original_effort_index &&
                               result.effort_index < view.effort.options.size();
    if (selection.effort_changed) {
        selection.effort_value = view.effort.options[result.effort_index].value;
    }
    if (!selection.window_changed && !selection.effort_changed) {
        return CommandFlow::Continue;  // 无变更:正常关闭,不打多余的话(§三)
    }

    // 应用前重新校验(§七.4):重查当前模型与最新候选。命令在主线单线程
    // 跑、面板独占输入,身份理论上不会变;仍按合同对账,不拿旧面板的账
    // 写新模型。
    const lubancode::config::ModelCatalogEntry* entry_now =
        ctx.model_catalog->FindByProviderAndSlug(*ctx.active_provider, *ctx.current_model);
    const lubancode::cli::ContextWindowCandidates window_now = lubancode::cli::BuildContextWindowCandidates(
        entry_now != nullptr ? entry_now->context_window_tokens : std::optional<std::size_t>{},
        ctx.context_tracker->window_tokens());
    const lubancode::cli::ThinkEffortCapability effort_now =
        lubancode::cli::ResolveThinkEffortCapability(entry_now, ctx.config->provider_think_levels,
                                                     *ctx.current_think);
    const ContextWindowPanelValidation validation = ValidateContextWindowPanelSelection(
        provider_at_open, model_at_open, *ctx.active_provider, *ctx.current_model, window_now,
        effort_now, entry_now,
        ctx.current_think_history != nullptr ? *ctx.current_think_history
                                             : lubancode::api::ReasoningHistoryMode::ProviderDefault,
        selection);
    if (!validation.ok) {
        TermOut() << theme.error << trf(validation.error, validation.error_arg0, validation.error_arg1)
                  << theme.reset << "\n";
        return CommandFlow::Continue;
    }

    // 两项都过了才动手。窗口走统一预算入口(§四:/context 带参与面板保存
    // 同一处——校验同一把尺,有效修改写窗口事件,写不住如实报告;下一轮
    // 发轮前对齐进主 Agent,interactive_session.cpp 的发轮同步点);effort
    // 走 /think 同一只 current_think,sync_request_policy 让下一份请求即时
    // 带上——不是只改显示值(§七.5)。不向子代理广播,不改独立角色模型
    // 的预算。
    if (selection.window_changed) {
        ApplyContextWindowToSession(*ctx.context_tracker, ctx.trajectory, ctx.model_catalog,
                                    *ctx.active_provider, *ctx.current_model,
                                    selection.window_tokens, *ctx.theme);
    }
    if (selection.effort_changed) {
        *ctx.current_think = selection.effort_value;
        if (selection.effort_value.empty()) {
            TermOut() << tr("cmd.context_window.effort_cleared") << "\n";
        } else {
            TermOut() << trf("cmd.think.switched", selection.effort_value) << "\n";
        }
    }
    ctx.sync_request_policy();
    return CommandFlow::Continue;
}

CommandFlow HandleSlashCompact(const SessionRunContext& ctx,
                               const lubancode::cli::ParsedSlashCommand& parsed) {
    // /compact presenter:接线全在本文件,材料包由 make_compact_inputs 装好。
    lubancode::app::RunCompactCommand(parsed.args, ctx.make_compact_inputs());
    return CommandFlow::Continue;
}

CommandFlow HandleSlashRecord(const SessionRunContext& ctx,
                              const lubancode::cli::ParsedSlashCommand& parsed) {
    // 只做接线:解析/问话/起草/安装全在 cli/record_command.cpp;材料包由
    // 录制接线器装。
    lubancode::cli::RecordCommandContext record_ctx = ctx.record_wiring->MakeCommandContext();
    lubancode::cli::HandleRecordCommand(parsed.args, record_ctx, *ctx.theme);
    return CommandFlow::Continue;
}

CommandFlow HandleSlashSessions(const SessionLifecycleContext& ctx,
                                const lubancode::cli::ParsedSlashCommand& parsed) {
    PrintSessionsCommand(ctx.trajectory, parsed.args);
    return CommandFlow::Continue;
}

CommandFlow HandleSlashArchive(const SessionLifecycleContext& ctx,
                               const lubancode::cli::ParsedSlashCommand& parsed) {
    // /archive(会话管理器单第四步):刷盘关柄→搬 archive/→退出。后台子代理
    // 还在跑时拒绝——归档的是会话档,别把还在写档的代理晾在半路。
    const lubancode::cli::Theme& theme = *ctx.theme;
    if (!parsed.args.empty()) {
        TermOut() << theme.error << tr("cmd.archive.usage") << theme.reset << "\n";
        return CommandFlow::Continue;
    }
    bool busy = false;
    if (lubancode::tools::AgentTool* agent_tool = ctx.agent_tool; agent_tool != nullptr) {
        for (const auto& task : agent_tool->TaskSummaries()) {
            if (task.state == lubancode::tools::AgentTaskState::Running) {
                busy = true;
                break;
            }
        }
    }
    if (busy) {
        TermOut() << theme.error << tr("cmd.archive.busy") << theme.reset << "\n";
        return CommandFlow::Continue;
    }
    if (ArchiveCurrentSession(ctx.trajectory, theme)) {
        TermOut() << tr("cmd.archive.exiting") << "\n";
        return CommandFlow::Exit;
    }
    return CommandFlow::Continue;
}

CommandFlow HandleSlashDelete(const SessionLifecycleContext& ctx,
                              const lubancode::cli::ParsedSlashCommand& parsed) {
    // /delete(第五步):永久删除当前会话。回合在跑/工具在飞/审批悬着时拒
    // 绝——slash 分派本身只在输入线程空闲时进,但后台子代理可能在飞,这里
    // 如实拦。确认屏在 handler。
    const lubancode::cli::Theme& theme = *ctx.theme;
    if (!parsed.args.empty()) {
        TermOut() << theme.error << tr("cmd.delete.usage") << theme.reset << "\n";
        return CommandFlow::Continue;
    }
    bool busy = false;
    if (lubancode::tools::AgentTool* agent_tool = ctx.agent_tool; agent_tool != nullptr) {
        for (const auto& task : agent_tool->TaskSummaries()) {
            if (task.state == lubancode::tools::AgentTaskState::Running) {
                busy = true;
                break;
            }
        }
    }
    if (busy) {
        TermOut() << theme.error << tr("cmd.delete.busy") << theme.reset << "\n";
        return CommandFlow::Continue;
    }
    if (DeleteCurrentSession(ctx.trajectory, theme, *ctx.session_title, CurrentDirUtf8(),
                             /*stdin_line=*/nullptr)) {
        TermOut() << tr("cmd.delete.exiting") << "\n";
        return CommandFlow::Exit;
    }
    return CommandFlow::Continue;
}

CommandFlow HandleSlashResume(const SessionLifecycleContext& ctx,
                              const lubancode::cli::ParsedSlashCommand& parsed) {
    const lubancode::cli::Theme& theme = *ctx.theme;
    // P0-3 轨迹档(§10.4):resume 走七步——source 只读(验账→折叠→悬空
    // 分档),当前场以 switch_to_resume 封口,新场 start_reason=resume 开张;
    // source Journal 永不 reopen append。flag 关照旧 SessionStore 路不动。
    if (ctx.trajectory != nullptr) {
        std::string target = parsed.args;
        if (target.empty()) {
            // 裸敲:全屏选择器(真控制台)。三态分流(beta.1 反弹一):
            // 选中走七步;用户取消原地不动(不封场不建场不发请求);
            // 面板开不了(非交互/没数据)才 fallback 最近一场。
            const ResumeTargetChoice selected = PromptResumeTarget(ctx.trajectory, theme);
            if (selected.cancelled()) {
                return CommandFlow::Continue;  // "已取消恢复"已由选择器打印
            }
            if (selected.picked()) {
                target = selected.session_id;
            } else {
                target = ctx.trajectory->LatestResumableSessionId();
            }
            if (target.empty()) {
                TermOut() << tr("cmd.resume.none") << "\n";
                return CommandFlow::Continue;
            }
        } else {
            // 编号引用(按 /sessions 的列表序号,新→旧):先解编号再进七步。
            bool all_digits = true;
            for (const char c : target) {
                if (c < '0' || c > '9') {
                    all_digits = false;
                    break;
                }
            }
            if (all_digits) {
                std::size_t n = 0;
                try {
                    n = static_cast<std::size_t>(std::stoul(target));
                } catch (...) {
                    n = 0;
                }
                lubancode::trajectory::SessionIndexQuery query;
                query.limit = 20;
                const auto page = ctx.trajectory->ListWorkspaceSessions(query);
                if (n < 1 || n > page.entries.size()) {
                    TermOut() << trf("cmd.resume.out_of_range", target, page.entries.size()) << "\n";
                    return CommandFlow::Continue;
                }
                target = page.entries[n - 1].session_id;
            }
        }
        const auto summary = ctx.trajectory->ResumeInteractive(target, "resume");
        if (!summary.outcome.error_code.empty()) {
            TermOut() << theme.error << "resume 失败(" << summary.outcome.error_code
                      << "): " << summary.outcome.message << theme.reset << "\n";
            return CommandFlow::Continue;
        }
        ctx.main_agent->RestoreSessionHistory(summary.history);
        // 旧史重放(P3 显示侧):一次性铺进终端滚动缓冲——不进
        // TranscriptUiController 的 live 条目账(旧史与 live 条目 id 账分
        // 开,别把重放结果灌进 items_)。v3 源吃 RestoredHistoryView(压缩
        // 分界线带 applied 持久 token 数字、被压缩原文照铺、display.hidden
        // 默认不渲染);v2 源照旧吃有效对话投影(同渲染路,不强求压缩标记)。
        {
            const int resume_width = lubancode::cli::DetectConsoleWidth().value_or(80);
            const std::string restored_text =
                summary.restored_view.has_value()
                    ? lubancode::cli::FormatRestoredHistory(*summary.restored_view, theme, resume_width)
                    : lubancode::cli::FormatRestoredHistory(summary.history, theme, resume_width);
            if (!restored_text.empty()) {
                std::size_t restored_count = summary.history.size();
                if (summary.restored_view.has_value()) {
                    restored_count = 0;
                    for (const auto& item : summary.restored_view->items) {
                        if (item.kind == lubancode::runtime::RestoredHistoryItem::Kind::Message) {
                            ++restored_count;
                        }
                    }
                }
                TermOut() << theme.stats
                          << trf("cmd.resume.history.header", restored_count) << theme.reset << "\n";
                TermOut() << restored_text;
                TermOut() << theme.stats << tr("cmd.resume.history.end") << theme.reset << "\n";
            }
        }
        // 标题真值吃 replay 折叠(control.title.changed 的最后一条)。
        *ctx.session_title = summary.outcome.control.title.value_or(std::string());
        // Soul 会话冻结单 P0(§5.3):恢复源场已提交快照,忽略磁盘新默认值
        //——源场从未锁定过就按当前默认起未锁定草稿;整份重灌主 Agent
        //(换场即换魂,不受本会话旧锁挡)。快照材料坏的场在 ResumeInteractive
        // 里已报错拒绝,走不到这里。
        if (ctx.adopt_resumed_soul) {
            ctx.adopt_resumed_soul(summary.soul_snapshot);
        }
        if (summary.outcome.approval_mode.has_value()) {
            // resume 继承盘上档:公共值域过具名桥回 CLI 显示档(收口审计
            // 单 P1:枚举间 static_cast 禁绝)。
            lubancode::cli::SetConfirmMode(lubancode::cli::ToConfirmMode(*summary.outcome.approval_mode));
        }
        // 上下文预算单 §四:当前进程上一场统计不得混入恢复目标——tracker
        // 具名重置(窗口随后由恢复裁决重定)、分角色账与压缩台账同步清
        // 场;旧场持久记录保留,显示不把无实测写成零占用(状态栏按无实测
        // 隐藏)。
        if (ctx.context_tracker != nullptr) {
            ctx.context_tracker->ResetSession();
        }
        if (ctx.model_router != nullptr) {
            ctx.model_router->ledger().Clear();
        }
        if (ctx.last_compact_line != nullptr) {
            ctx.last_compact_line->clear();
        }
        // 上下文预算单 §四:预算恢复裁决 + 应用(与 --continue 同一处)。
        // 套用进 tracker 后由发轮前同步点对齐主 Agent——恢复值在任何请求
        // 发出前生效;不擅改 v3 同 ID 续接语义(账面只多一枚预算事实行)。
        ApplyResumedContextWindow(*ctx.context_tracker, ctx.trajectory, ctx.model_catalog,
                                  *ctx.active_provider, *ctx.current_model, &summary.outcome.control,
                                  theme);
        if (ctx.agent_tool != nullptr && ctx.context_tracker != nullptr) {
            ctx.agent_tool->SetContextWindowTokens(ctx.context_tracker->window_tokens());
        }
        // 文案按落点分派(2026-09-19 拍板):v3 源续接源场——同 id 续写,
        // 不提"新 session";v2 源 fork 迁移开新场,如实报"已迁移"。
        if (summary.outcome.source_is_v3) {
            TermOut() << trf("cmd.resume.continued", summary.outcome.source_session_id,
                             summary.history.size())
                      << "\n";
        } else {
            TermOut() << trf("cmd.resume.migrated", summary.outcome.source_session_id,
                             summary.history.size(), summary.outcome.new_session_id)
                      << "\n";
        }
        TermOut() << trf("cmd.resume.estimate", EstimateHistoryTokens(summary.history)) << "\n";
        if (!summary.outcome.dangling_tools.empty()) {
            TermOut() << theme.stats << "尾部悬空工具 " << summary.outcome.dangling_tools.size()
                      << " 道(已按三道账封存,未知副作用不重跑)" << theme.reset << "\n";
        }
        SessionCommandState session_state = ctx.make_session_command_state();
        if (session_state.on_resumed) {
            session_state.on_resumed();  // SessionStart source=resume
        }
        if (session_state.sync_worktree_directory && ctx.worktree_session != nullptr &&
            ctx.worktree_session->active()) {
            session_state.sync_worktree_directory("resume into archived worktree");
        }
        return CommandFlow::Continue;
    }
    // (P0-6:旧路已删;没有轨迹账本就无从 resume——账本恒开。)
    TermOut() << tr("session.no_home") << "\\n";
    return CommandFlow::Continue;
}

CommandFlow HandleSlashExport(const SessionLifecycleContext& ctx,
                              const lubancode::cli::ParsedSlashCommand& parsed) {
    // P0-3 轨迹档(§14.5:/export 一律读账本投影,不从旁路 history 或
    // SessionStore 取数)。轨迹 v3 收尾棒:v3 场(主账 <id>.jsonl)走显示
    // 时间线投影(ReadV3Ledger + ProjectHistoryTimeline,经 runtime 适配层
    // ProjectRestoredHistory/ProjectExportMessages)——hidden 默认不导
    //(§4.28),压缩标记折成分界位、由既有 compact 文案渲染;v2 场照旧
    // ReplayState 折叠投影,一字不动。
    if (ctx.trajectory != nullptr) {
        std::vector<lubancode::api::Message> history;
        std::vector<std::size_t> compact_positions;
        lubancode::tools::ExportSessionHeader header;
        const auto v3_stream =
            lubancode::runtime::FindV3HistoryStream(ctx.trajectory->session_dir());
        if (v3_stream.has_value()) {
            const auto view = lubancode::runtime::ProjectRestoredHistory(*v3_stream);
            const auto projection = lubancode::runtime::ProjectExportMessages(view);
            history = std::move(projection.messages);
            compact_positions = std::move(projection.compact_positions);
            header.started_at = projection.started_at;
            if (history.empty() && view.items.empty()) {
                TermOut() << trf("cmd.resume.read_failed",
                                 std::string("v3 主账读不动: ") + view.source_jsonl) << "\n";
                return CommandFlow::Continue;
            }
        } else {
            const auto fold = ctx.trajectory->FoldMainReplay();
            if (!fold.ok()) {
                TermOut() << trf("cmd.resume.read_failed", fold.message) << "\n";
                return CommandFlow::Continue;
            }
            history = lubancode::runtime::ProjectHistoryFromReplay(fold.state);
            header.cwd = fold.state.control.cwd.value_or(std::string());
        }
        if (history.empty()) {
            TermOut() << tr("cmd.export.empty") << "\n";
            return CommandFlow::Continue;
        }
        const std::string id = ctx.trajectory->session_id();
        std::string out_path = parsed.args;
        if (out_path.empty()) {
            // P0-2:出档归 session exports/(单子 §三:导出统一放 exports/)。
            out_path = (ctx.trajectory->session_dir() / "exports" / (id + ".md")).generic_string();
        }
        const std::string& title = *ctx.session_title;
        const std::string markdown =
            lubancode::tools::ExportSessionMarkdown(header, history, id, /*max_result_lines=*/30,
                                                    title, compact_positions);
        const std::filesystem::path path(
            std::u8string(reinterpret_cast<const char8_t*>(out_path.data()), out_path.size()));
        std::error_code ec;
        if (path.has_parent_path()) {
            std::filesystem::create_directories(path.parent_path(), ec);
        }
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        if (!file.is_open()) {
            TermOut() << trf("cmd.export.write_failed", out_path) << "\n";
            return CommandFlow::Continue;
        }
        file << markdown;
        TermOut() << trf("cmd.export.done", out_path) << "\n";
        return CommandFlow::Continue;
    }
    // (P0-6:旧路已删;没有轨迹账本的会话导不出——账本恒开,开不出时
    // 装配层早已失败会话启动。)
    return CommandFlow::Continue;
}

CommandFlow HandleSlashTitle(const SessionLifecycleContext& ctx,
                             const lubancode::cli::ParsedSlashCommand& parsed) {
    // P0-2:标题真账走 control.title.changed(resume 折叠回
    // ReplayControlState.title);旧 SessionStore 的 title 事件行不再写。
    if (ctx.trajectory != nullptr) {
        SessionCommandState session_state = ctx.make_session_command_state();
        if (parsed.args.empty()) {
            TermOut() << (session_state.title.empty() ? tr("cmd.title.none")
                                                      : trf("cmd.title.current", session_state.title))
                      << "\n";
            return CommandFlow::Continue;
        }
        const std::string old_title = session_state.title;
        session_state.title = parsed.args;
        ctx.trajectory->RecordTitleChanged(parsed.args, old_title);
        TermOut() << trf("cmd.title.set", session_state.title) << "\n";
        if (session_state.on_title_changed) {
            session_state.on_title_changed(session_state.title);
        }
        return CommandFlow::Continue;
    }
    // (P0-6:旧路已删;标题真账走 control.title.changed。)
    TermOut() << tr("session.no_home") << "\\n";
    return CommandFlow::Continue;
}

CommandFlow HandleSlashExit(const SessionLifecycleContext& ctx,
                            const lubancode::cli::ParsedSlashCommand& parsed) {
    (void)ctx;
    (void)parsed;
    return CommandFlow::Exit;
}

}  // namespace lubancode::app
