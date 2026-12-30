// ContextManager 的实现(骨架拆解批四·病六):双历史/前缀账/sticky 视图/
// 结构压缩台账从 AgentLoop::Run 的散装局部账搬进一只类。判定与次序一字
// 不动——前缀缓存守恒单与分层压缩单钉着的行为,搬家不改判。

#include "agent/context_manager.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <set>

#include "agent/context.hpp"
#include "agent/tool_result_images.hpp"
#include "platform/paths.hpp"

namespace lubancode::agent {

namespace {

// 两段 wire 文本的最长公共前缀字节数(与 doctor 探针的 CommonPrefixBytes
// 同一只算法;那头导出在 app 层纯函数,这里不跨层引用,自留一份三行)。
std::size_t CommonWirePrefixBytes(const std::string& a, const std::string& b) {
    const std::size_t n = a.size() < b.size() ? a.size() : b.size();
    std::size_t i = 0;
    while (i < n && a[i] == b[i]) {
        ++i;
    }
    return i;
}

std::string ToLowerAscii(std::string_view input) {
    std::string out(input);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

bool IsOuterUserMessage(const api::Message& msg) {
    if (msg.role != api::Role::User) {
        return false;
    }
    for (const auto& block : msg.content) {
        if (std::holds_alternative<api::TextBlock>(block) ||
            std::holds_alternative<api::ImageBlock>(block)) {
            return true;
        }
    }
    return false;
}

// 历史图片超出保留范围后的文本占位表示:
//   - 若有可靠描述(image.description 非空),输出 "[Image #N: <描述>]";
//   - 若无可靠描述,绝不编造内容,仅如实标记附件文件名与像素尺寸。
std::string FormatOmittedHistoryImagePlaceholder(const api::ImageBlock& img, int effective_index) {
    const std::string label =
        effective_index > 0 ? ("Image #" + std::to_string(effective_index)) : std::string("Image");
    if (!img.description.empty()) {
        return "[" + label + ": " + img.description + "]";
    }
    std::string meta = img.filename.empty() ? std::string("图片附件") : img.filename;
    if (img.width > 0 && img.height > 0) {
        meta += " · " + std::to_string(img.width) + "×" + std::to_string(img.height);
    }
    return "[" + label + ": 历史图片已省略 (" + meta + ")]";
}

// 判断当前轮用户提问是否显式提及了某张历史图片(支持按需从本地缓存恢复原图)。
bool MentionsHistoricalImage(std::string_view current_text, std::string_view current_lower,
                             const api::ImageBlock& img, int local_index, int session_ordinal,
                             bool is_most_recent_historical,
                             const std::set<int>& current_turn_attached_indices,
                             std::size_t current_turn_attached_count) {
    if (current_text.empty()) {
        return false;
    }
    // 1. 按文件名或足够具体的文件主干名精确匹配。
    if (!img.filename.empty()) {
        const std::string fname_lower = ToLowerAscii(img.filename);
        if (!fname_lower.empty() && current_lower.find(fname_lower) != std::string::npos) {
            return true;
        }
        const std::string stem = ToLowerAscii(
            platform::PathToUtf8(platform::Utf8ToPath(img.filename).stem()));
        if (stem.size() >= 5 && stem != "image" && stem.rfind("clipboard", 0) != 0 &&
            current_lower.find(stem) != std::string::npos) {
            return true;
        }
    }

    // 2. 按编号引用([Image #N] / Image #N / 图片 #N / 图 #N / 第N张图 / 第一张图)。
    auto matches_index = [&](int idx) -> bool {
        if (idx <= 0 || current_turn_attached_indices.count(idx) != 0) {
            return false;
        }
        const std::string num = std::to_string(idx);
        if (current_lower.find("[image #" + num + "]") != std::string::npos ||
            current_lower.find("image #" + num) != std::string::npos ||
            current_lower.find("image#" + num) != std::string::npos ||
            current_text.find("图片 #" + num) != std::string::npos ||
            current_text.find("图片#" + num) != std::string::npos ||
            current_text.find("图 #" + num) != std::string::npos ||
            current_text.find("图#" + num) != std::string::npos ||
            current_text.find("第" + num + "张图") != std::string::npos ||
            current_text.find("第 " + num + " 张图") != std::string::npos) {
            return true;
        }
        if (idx == 1 && (current_text.find("第一张图") != std::string::npos ||
                         current_lower.find("first image") != std::string::npos)) {
            return true;
        }
        if (idx == 2 && (current_text.find("第二张图") != std::string::npos ||
                         current_lower.find("second image") != std::string::npos)) {
            return true;
        }
        if (idx == 3 && (current_text.find("第三张图") != std::string::npos ||
                         current_lower.find("third image") != std::string::npos)) {
            return true;
        }
        return false;
    };
    if (matches_index(local_index) || matches_index(session_ordinal)) {
        return true;
    }

    // 3. 当前轮未新附图时,"上一张图 / 刚才那张图 / 之前的截图"按需恢复最近那张历史图片。
    if (is_most_recent_historical && current_turn_attached_count == 0) {
        if (current_text.find("上一张图") != std::string::npos ||
            current_text.find("刚才那张图") != std::string::npos ||
            current_text.find("刚才的图") != std::string::npos ||
            current_text.find("刚才的截图") != std::string::npos ||
            current_text.find("之前那张图") != std::string::npos ||
            current_text.find("之前的图") != std::string::npos ||
            current_text.find("之前的截图") != std::string::npos ||
            current_text.find("前面的图") != std::string::npos ||
            current_lower.find("previous image") != std::string::npos ||
            current_lower.find("earlier image") != std::string::npos ||
            current_lower.find("previous screenshot") != std::string::npos) {
            return true;
        }
    }
    return false;
}

}  // namespace

std::string FormatImageDebugStats(const ImageRequestStats& stats) {
    const std::size_t payload_kb =
        stats.payload_bytes == 0 ? 0 : (stats.payload_bytes + 1023U) / 1024U;
    std::string out = "Images: " + std::to_string(stats.cached_images) + " cached / " +
                      std::to_string(stats.current_attached_images) + " attached / " +
                      std::to_string(stats.transmitted_images) + " transmitted\n";
    out += "Image payload: " + std::to_string(payload_kb) + " KB\n";
    out += "History images omitted: " + std::to_string(stats.omitted_history_images);
    return out;
}

void ContextManager::PushUserTurn(api::Message durable, api::Message request_view) {
    history_.push_back(std::move(durable));
    request_history_.push_back(std::move(request_view));
}

void ContextManager::PushMessage(api::Message message) {
    history_.push_back(message);
    request_history_.push_back(std::move(message));
}

void ContextManager::PopMessageBack() {
    if (!history_.empty()) {
        history_.pop_back();
    }
    if (!request_history_.empty()) {
        request_history_.pop_back();
    }
}

void ContextManager::InjectIncoming(api::Message incoming) {
    InjectIncomingMessage(history_, incoming);
    InjectIncomingMessage(request_history_, std::move(incoming));
}

void ContextManager::AppendToLast(const api::ContentBlock& block) {
    if (!history_.empty()) {
        history_.back().content.push_back(block);
    }
    if (!request_history_.empty()) {
        request_history_.back().content.push_back(block);
    }
}

void ContextManager::AppendToLastRequest(const api::ContentBlock& block) {
    if (!request_history_.empty()) {
        request_history_.back().content.push_back(block);
    }
}

void ContextManager::ReplaceHistory(std::vector<api::Message> new_history) {
    history_ = std::move(new_history);
    request_history_ = history_;
    ++cache_epoch_;
    pending_epoch_break_reason_ = "history_compacted";
    last_prefix_.reset();
    last_wire_dump_.clear();  // 新 epoch:上一份 wire 文本不再可比,清掉
    result_view_memo_.decisions.clear();
    truncation_memo_.pinned.clear();
    announced_result_shapes_.clear();
    last_image_projection_modes_.clear();
}

void ContextManager::ApplyHistoryImagePolicy(
    std::vector<api::Message>& messages, std::size_t window_tokens,
    ImageRequestStats* stats_out,
    std::map<std::string, std::string>* committed_modes,
    std::string* epoch_break_out) const {
    UserImageStore& store = history_image_options_.image_store != nullptr
                                ? *history_image_options_.image_store
                                : DefaultUserImageStore();

    ImageRequestStats stats;
    stats.cached_images = store.cached_count();

    // 定位全部外层用户轮起点(排除仅携带 ToolResultBlock 的工具回执消息)。
    // 同一轮工具调用循环内不会新增外层用户轮,因此 step 0..K 的保留/省略集合恒定,
    // 工具步之间严格保持 Prompt Cache 追加律,不中途剥图。
    std::vector<std::size_t> outer_turns;
    for (std::size_t i = 0; i < messages.size(); ++i) {
        if (IsOuterUserMessage(messages[i])) {
            outer_turns.push_back(i);
        }
    }
    if (outer_turns.empty()) {
        if (stats_out != nullptr) {
            *stats_out = stats;
        }
        return;
    }

    const std::size_t current_turn_msg_idx = outer_turns.back();
    std::string current_turn_text;
    std::set<int> current_turn_indices;
    for (const auto& block : messages[current_turn_msg_idx].content) {
        if (const auto* tb = std::get_if<api::TextBlock>(&block)) {
            if (!tb->text.empty() &&
                tb->text.rfind("[PreUser ", 0) != 0 &&
                tb->text.rfind("[PostUser ", 0) != 0) {
                current_turn_text += tb->text;
                current_turn_text.push_back('\n');
            }
        } else if (const auto* ib = std::get_if<api::ImageBlock>(&block)) {
            ++stats.current_attached_images;
            if (ib->attachment_index > 0) {
                current_turn_indices.insert(ib->attachment_index);
            }
        }
    }
    const std::string current_turn_lower = ToLowerAscii(current_turn_text);

    struct ImageSite {
        std::size_t msg_idx = 0;
        std::size_t block_idx = 0;
        std::size_t turn_rank = 0;         // 0 .. outer_turns.size()-1
        std::size_t turn_distance = 0;     // 0 = 当前轮, 1 = 上一轮, ...
        int local_index = 0;               // 消息内的 [Image #N]
        int session_ordinal = 0;           // 会话内第几张用户图片(1-based)
        bool is_latest_historical = false;
        bool keep = true;
        bool recovered_on_demand = false;
    };

    std::vector<ImageSite> sites;
    int running_ordinal = 0;
    std::optional<std::size_t> latest_hist_site;
    for (std::size_t t = 0; t < outer_turns.size(); ++t) {
        const std::size_t m_idx = outer_turns[t];
        const std::size_t dist = (outer_turns.size() - 1) - t;
        int local_seq = 0;
        for (std::size_t b_idx = 0; b_idx < messages[m_idx].content.size(); ++b_idx) {
            if (const auto* img = std::get_if<api::ImageBlock>(&messages[m_idx].content[b_idx])) {
                ++running_ordinal;
                ++local_seq;
                const int local_idx =
                    img->attachment_index > 0 ? img->attachment_index : local_seq;
                if (dist > 0) {
                    latest_hist_site = sites.size();
                }
                sites.push_back(ImageSite{
                    m_idx, b_idx, t, dist, local_idx, running_ordinal, false, true, false});
            }
        }
    }
    if (sites.empty()) {
        if (stats_out != nullptr) {
            *stats_out = stats;
        }
        return;
    }
    if (latest_hist_site.has_value()) {
        sites[*latest_hist_site].is_latest_historical = true;
    }

    const HistoryImagePolicy policy = history_image_options_.policy;
    const int recent_keep_turns = ClampHistoryImageRecentTurns(history_image_options_.recent_turns);

    // 第一轮标记:当前轮恒留;超范围的历史图片检查是否被当前轮再次提及而触发按需恢复。
    for (auto& site : sites) {
        const auto& img = std::get<api::ImageBlock>(messages[site.msg_idx].content[site.block_idx]);
        if (site.turn_distance == 0 || policy == HistoryImagePolicy::Always) {
            site.keep = true;
            continue;
        }
        const bool mentioned = MentionsHistoricalImage(
            current_turn_text, current_turn_lower, img, site.local_index, site.session_ordinal,
            site.is_latest_historical, current_turn_indices, stats.current_attached_images);

        if (policy == HistoryImagePolicy::Current) {
            site.keep = mentioned;
            site.recovered_on_demand = mentioned;
        } else if (policy == HistoryImagePolicy::Recent) {
            if (site.turn_distance < static_cast<std::size_t>(recent_keep_turns)) {
                site.keep = true;
            } else {
                site.keep = mentioned;
                site.recovered_on_demand = mentioned;
            }
        } else {
            // Adaptive:先标提及项必留,其余历史项稍后从近到远按窗口/载荷预算分配。
            site.keep = mentioned;
            site.recovered_on_demand = mentioned;
        }
    }

    if (policy == HistoryImagePolicy::Adaptive) {
        const std::size_t effective_window =
            window_tokens != 0 ? window_tokens : kFallbackContextWindowTokens;
        const std::size_t max_image_tokens = (std::max)(std::size_t{4096}, effective_window / 5);
        constexpr std::size_t kMaxAdaptivePayloadBytes = 4U * 1024U * 1024U;
        const std::size_t max_adaptive_distance =
            static_cast<std::size_t>(ClampHistoryImageRecentTurns(recent_keep_turns * 2));

        std::size_t used_tokens = 0;
        std::size_t used_bytes = 0;
        for (const auto& site : sites) {
            if (!site.keep) {
                continue;
            }
            const auto& img =
                std::get<api::ImageBlock>(messages[site.msg_idx].content[site.block_idx]);
            used_tokens += EstimateImageTokensForPreflight(img.width, img.height, img.data);
            used_bytes += img.data.size();
        }
        // 从最近的历史轮往更早轮分配剩余预算。
        for (std::size_t i = sites.size(); i-- > 0;) {
            auto& site = sites[i];
            if (site.turn_distance == 0 || site.keep) {
                continue;
            }
            if (site.turn_distance > max_adaptive_distance) {
                continue;
            }
            const auto& img =
                std::get<api::ImageBlock>(messages[site.msg_idx].content[site.block_idx]);
            const std::size_t est_tokens =
                EstimateImageTokensForPreflight(img.width, img.height, img.data);
            const std::size_t est_bytes =
                !img.data.empty() ? img.data.size() : (img.byte_size * 4 / 3 + 4);
            if (used_tokens + est_tokens <= max_image_tokens &&
                used_bytes + est_bytes <= kMaxAdaptivePayloadBytes) {
                site.keep = true;
                used_tokens += est_tokens;
                used_bytes += est_bytes;
            }
        }
    }

    // 第二轮落地:保留项尝试复用服务端文件引用或从本地缓存重灌 base64;省略项替换为文本引用占位符。
    std::map<std::string, std::string> current_modes;
    bool old_projection_changed = false;
    bool any_recovered = false;

    for (const auto& site : sites) {
        auto* img = std::get_if<api::ImageBlock>(&messages[site.msg_idx].content[site.block_idx]);
        if (img == nullptr) {
            continue;
        }
        const std::string pos_key =
            std::to_string(site.msg_idx) + ":" + std::to_string(site.block_idx);
        bool keep_now = site.keep;

        if (keep_now) {
            if (!history_image_options_.provider_key.empty() && !img->sha256.empty()) {
                if (const auto file_ref = store.LookupProviderFileRef(
                        history_image_options_.provider_key, img->sha256);
                    file_ref.has_value() && !file_ref->empty()) {
                    img->provider_file_ref = *file_ref;
                }
            }
            if (img->provider_file_ref.empty() && img->data.empty() && !img->sha256.empty()) {
                if (const auto rehydrated = store.LoadBySha256(img->sha256, img->filename);
                    rehydrated.has_value()) {
                    img->data = rehydrated->base64_data;
                    if (img->media_type.empty()) img->media_type = rehydrated->media_type;
                    if (img->width == 0) img->width = rehydrated->width;
                    if (img->height == 0) img->height = rehydrated->height;
                    if (img->byte_size == 0) img->byte_size = rehydrated->byte_size;
                }
            }
            if (img->provider_file_ref.empty() && img->data.empty()) {
                // 无服务端引用且本地缓存也不在:安全降级为文本标记,绝不发空 base64。
                keep_now = false;
            }
        }

        if (keep_now) {
            ++stats.transmitted_images;
            if (!img->provider_file_ref.empty()) {
                ++stats.provider_ref_images;
                stats.payload_bytes += img->provider_file_ref.size();
                current_modes[pos_key] = "ref:" + img->provider_file_ref;
            } else {
                stats.payload_bytes += img->data.size();
                current_modes[pos_key] = "raw";
            }
            if (site.recovered_on_demand) {
                ++stats.recovered_history_images;
                any_recovered = true;
            }
        } else {
            ++stats.omitted_history_images;
            const std::string placeholder =
                FormatOmittedHistoryImagePlaceholder(*img, site.local_index);
            messages[site.msg_idx].content[site.block_idx] = api::TextBlock{placeholder};
            current_modes[pos_key] = "omitted";
        }

        if (committed_modes != nullptr) {
            const auto prev = committed_modes->find(pos_key);
            if (prev != committed_modes->end() && prev->second != current_modes[pos_key]) {
                old_projection_changed = true;
            }
        }
    }

    stats.cached_images = store.cached_count();
    if (stats_out != nullptr) {
        *stats_out = stats;
    }
    if (committed_modes != nullptr) {
        *committed_modes = std::move(current_modes);
    }
    if (old_projection_changed && epoch_break_out != nullptr && epoch_break_out->empty()) {
        *epoch_break_out =
            any_recovered ? "history_image_recovered" : "history_image_policy";
    }
}

ContextWorkingView ContextManager::BuildWorkingView(const ContextViewBudget& budget) {
    if (budget.preserve_committed_previews) {
        ContextWorkingView out{request_history_, {}};
        ApplyHistoryImagePolicy(out.messages, budget.window_tokens, &last_image_stats_,
                                &last_image_projection_modes_, &pending_epoch_break_reason_);
        return out;
    }
    std::vector<api::Message> view_source;
    if (structural_compression_enabled_) {
        view_source = CompressWorkingView(request_history_, structural_options_, structural_stats_,
                                          result_view_memo_);
    } else {
        view_source = request_history_;
    }

    ContextWorkingView out;
    out.messages = ShrinkOversizedToolResults(std::move(view_source), budget.window_tokens,
                                              budget.token_calibration, &out.trim,
                                              &truncation_memo_);
    bool newly_truncated = false;
    for (const auto& notice : out.trim.truncated_result_ids) {
        auto announced = announced_result_shapes_.find(notice.tool_use_id);
        if (announced == announced_result_shapes_.end()) {
            announced_result_shapes_.emplace(notice.tool_use_id, notice.shape_hash);
            newly_truncated = true;
        } else if (announced->second != notice.shape_hash) {
            announced->second = notice.shape_hash;
            newly_truncated = true;
        }
    }
    out.trim.truncated_results = newly_truncated;
    ApplyHistoryImagePolicy(out.messages, budget.window_tokens, &last_image_stats_,
                            &last_image_projection_modes_, &pending_epoch_break_reason_);
    return out;
}

std::vector<api::Message> ContextManager::BuildPressureDryRunView() const {
    std::vector<api::Message> view;
    if (!structural_compression_enabled_) {
        view = request_history_;
    } else {
        ResultViewMemo scratch_memo;
        StructuralCompressionStats scratch_stats;
        view = CompressWorkingView(request_history_, structural_options_, scratch_stats, scratch_memo);
    }
    ApplyHistoryImagePolicy(view, 0, nullptr, nullptr, nullptr);
    return view;
}

ContextManager::PrefixAccount ContextManager::AccountRequest(const api::Request& request, const std::string* wire_dump) {
    const PrefixFingerprint fingerprint = FingerprintRequest(request);
    PrefixAccount account;
    account.system_hash = fingerprint.system_hash;
    account.tools_hash = fingerprint.tools_hash;
    account.total_messages = fingerprint.message_hashes.size();
    if (last_prefix_.has_value()) {
        const PrefixDiff diff = DiffFingerprints(*last_prefix_, fingerprint);
        account.had_previous = true;
        account.append_only = diff.append_only();
        account.old_message_changed_at = diff.old_message_changed_at;
        account.appended_messages = diff.appended_messages;
        // 稳定消息前缀(问题 9 诊断账):只看消息层,与追加律判定分开
        // ——tools/system 换了梁,消息前缀照样可以逐条稳定。
        const StablePrefixView stable = StablePrefixOf(*last_prefix_, fingerprint);
        account.stable_prefix_messages = stable.messages;
        account.prefix_hash = stable.hash;
        if (!account.append_only) {
            account.break_reason =
                pending_epoch_break_reason_.empty() ? diff.break_reason() : pending_epoch_break_reason_;
            ++cache_epoch_;
        }
    }
    account.cache_epoch = cache_epoch_;
    // wire 公共前缀(诊断模式才有):量完即换新的一份,留待下一次比较。
    if (wire_dump != nullptr) {
        account.wire_common_prefix_bytes =
            last_wire_dump_.empty() ? -1 : static_cast<std::int64_t>(CommonWirePrefixBytes(last_wire_dump_, *wire_dump));
        last_wire_dump_ = *wire_dump;
    }
    pending_epoch_break_reason_.clear();
    last_prefix_ = std::move(fingerprint);
    return account;
}

}  // namespace lubancode::agent
