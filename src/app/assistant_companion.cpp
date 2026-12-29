#include "app/assistant_companion.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <sstream>
#include <utility>

#include "agent/agent.hpp"
#include "agent/sample_model.hpp"
#include "app/backend_stack.hpp"
#include "app_server/dispatcher.hpp"
#include "app_server/protocol.hpp"
#include "platform/paths.hpp"
#include "platform/text_encoding.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif
#include <cpr/cpr.h>

namespace lubancode::app {
namespace {

constexpr std::size_t kMaxUrlFetchBytes = 1024 * 1024;  // 1 MiB
constexpr int kBackgroundTimeoutSecs = 45;

std::int64_t SystemNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string TrimCopy(std::string_view sv) {
    std::size_t s = 0;
    while (s < sv.size() && std::isspace(static_cast<unsigned char>(sv[s])) != 0) ++s;
    std::size_t e = sv.size();
    while (e > s && std::isspace(static_cast<unsigned char>(sv[e - 1])) != 0) --e;
    return std::string(sv.substr(s, e - s));
}

bool HasHttpScheme(std::string_view url) {
    return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
}

std::expected<std::string, std::string> DefaultFetchUrl(const std::string& url) {
    if (!HasHttpScheme(url)) {
        return std::unexpected("only http:// and https:// URLs are supported");
    }
    std::string body;
    bool capped = false;
    auto write_cb = cpr::WriteCallback([&body, &capped](std::string_view chunk, std::intptr_t) -> bool {
        if (body.size() >= kMaxUrlFetchBytes) {
            capped = true;
            return false;
        }
        const std::size_t room = kMaxUrlFetchBytes - body.size();
        body.append(chunk.data(), (std::min)(chunk.size(), room));
        if (chunk.size() > room) {
            capped = true;
            return false;
        }
        return true;
    });
    const cpr::Response resp = cpr::Get(
        cpr::Url{url}, cpr::Timeout{15000}, cpr::ConnectTimeout{8000},
        cpr::Header{{"User-Agent", "LubanCode-Companion/1.0"}}, std::move(write_cb));
    if (resp.error && !capped && body.empty()) {
        return std::unexpected("URL fetch failed: " + resp.error.message);
    }
    if (resp.status_code < 200 || resp.status_code >= 300) {
        return std::unexpected("URL returned HTTP " + std::to_string(resp.status_code));
    }
    if (body.empty()) {
        return std::unexpected("URL returned empty content");
    }
    return body;
}

// 从模型输出中稳健提取第一个平衡的 JSON 对象(兼容 ```json ... ``` 包裹)。
std::optional<nlohmann::json> ExtractJsonObject(std::string_view text) {
    std::string cleaned = TrimCopy(text);
    if (cleaned.rfind("```", 0) == 0) {
        const auto first_nl = cleaned.find('\n');
        if (first_nl != std::string::npos) {
            cleaned = cleaned.substr(first_nl + 1);
        }
        const auto end_fence = cleaned.rfind("```");
        if (end_fence != std::string::npos) {
            cleaned = cleaned.substr(0, end_fence);
        }
        cleaned = TrimCopy(cleaned);
    }
    const auto parsed_direct = nlohmann::json::parse(cleaned, nullptr, false);
    if (!parsed_direct.is_discarded() && parsed_direct.is_object()) {
        return parsed_direct;
    }

    const std::size_t start = cleaned.find('{');
    if (start == std::string::npos) return std::nullopt;
    int depth = 0;
    bool in_str = false;
    bool escaped = false;
    for (std::size_t i = start; i < cleaned.size(); ++i) {
        const char c = cleaned[i];
        if (in_str) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_str = false;
            }
            continue;
        }
        if (c == '"') {
            in_str = true;
        } else if (c == '{') {
            ++depth;
        } else if (c == '}') {
            --depth;
            if (depth == 0) {
                const auto candidate =
                    nlohmann::json::parse(cleaned.substr(start, i - start + 1), nullptr, false);
                if (!candidate.is_discarded() && candidate.is_object()) {
                    return candidate;
                }
                break;
            }
        }
    }
    return std::nullopt;
}

bool RequireObjectParams(const nlohmann::json& params, const char* method, int& err_code,
                         std::string& err_msg) {
    if (!params.is_object() && !params.is_null()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = std::string(method) + ": params must be an object";
        return false;
    }
    return true;
}

std::string ReadStringField(const nlohmann::json& obj, const char* key,
                            const std::string& fallback = "") {
    if (!obj.is_object() || !obj.contains(key) || !obj[key].is_string()) {
        return fallback;
    }
    return obj[key].get<std::string>();
}

const std::vector<const char*> kCompanionMethodNames = {
    "companion/get",
    "companion/update",
    "companion/ensure_thread",
    "companion/memory/list",
    "companion/memory/upsert",
    "companion/memory/delete",
    "companion/profile/update",
    "companion/milestone/upsert",
    "companion/milestone/delete",
    "companion/diary/list",
    "companion/diary/read",
    "companion/diary/generate",
    "companion/study/add",
    "companion/study/list",
    "companion/study/read",
    "companion/study/step",
    "companion/study/remove",
    "companion/life/state",
    "companion/life/tick",
    "companion/life/timeline",
};

}  // namespace

const std::vector<const char*>& AssistantCompanionMethodNames() {
    return kCompanionMethodNames;
}

AssistantCompanionFace::AssistantCompanionFace(Options options)
    : options_(std::move(options)),
      store_(options_.state_root,
             options_.companion_id.empty() ? "default" : options_.companion_id) {
    if (!options_.backend_factory) {
        options_.backend_factory = [](const config::Config& cfg) { return BuildBackend(cfg); };
    }
    if (!options_.url_fetcher) {
        options_.url_fetcher = DefaultFetchUrl;
    }
    companion_workspace_key_ = platform::PathComparisonKey(store_.workspace_dir());
    (void)store_.EnsureSeeded(NowMs());

    if (options_.start_background_worker) {
        worker_ = std::thread([this]() { WorkerLoop(); });
    }
}

AssistantCompanionFace::~AssistantCompanionFace() {
    stop_flag_.store(true);
    worker_cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
}

void AssistantCompanionFace::SetEventSink(EventSink sink) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    options_.event_sink = std::move(sink);
}

std::int64_t AssistantCompanionFace::NowMs() const {
    return options_.now_ms ? options_.now_ms() : SystemNowMs();
}

void AssistantCompanionFace::EmitEvent(const std::string& method,
                                       const nlohmann::json& params) const {
    EventSink sink;
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        sink = options_.event_sink;
    }
    if (sink) {
        sink(method, params);
    }
}

config::Config AssistantCompanionFace::ResolveBackgroundConfig(
    const config::Config& primary, const companion::BackgroundModelConfig& bg_cfg) {
    if (!bg_cfg.enabled) {
        return primary;
    }
    if (bg_cfg.provider.empty() && bg_cfg.model.empty()) {
        return primary;
    }
    config::Config resolved = primary;
    if (!bg_cfg.provider.empty()) {
        const config::ProviderConfig* found =
            config::FindProvider(primary.providers, bg_cfg.provider);
        if (found == nullptr) {
            return primary;
        }
        config::ApplyProviderToRuntimeConfig(resolved, *found);
    }
    if (!bg_cfg.model.empty()) {
        resolved.model = bg_cfg.model;
    }
    if (resolved.base_url.empty() || resolved.model.empty()) {
        return primary;
    }
    return resolved;
}

bool AssistantCompanionFace::IsCompanionWorkspace(const std::string& cwd_utf8) const {
    if (cwd_utf8.empty()) return false;
    return platform::PathComparisonKey(platform::Utf8ToPath(cwd_utf8)) == companion_workspace_key_;
}

std::string AssistantCompanionFace::BuildBaseSystemPrompt() {
    auto p = store_.BuildBaseSystemPrompt(NowMs());
    return p.has_value() ? *p : std::string("你是林汐，一位温暖、有独立思考的长期数字伴侣。");
}

void AssistantCompanionFace::OnBeforeTurn(const std::string& thread_id,
                                          const std::string& cwd_utf8,
                                          const std::string& user_text, agent::Agent& agent) {
    if (!IsCompanionWorkspace(cwd_utf8)) return;
    const std::int64_t now = NowMs();
    auto persona = store_.LoadPersona(now);
    if (!persona.has_value()) return;
    if (!thread_id.empty() && persona->thread_id != thread_id) {
        (void)store_.SetThreadId(thread_id, now);
    }

    // 仅在 persona.revision 变动时替换 SystemPrompt,保住前缀缓存。
    bool needs_prompt_update = false;
    {
        std::lock_guard<std::mutex> lock(revision_mutex_);
        auto it = thread_revisions_.find(thread_id);
        if (it == thread_revisions_.end() || it->second != persona->revision) {
            needs_prompt_update = true;
            thread_revisions_[thread_id] = persona->revision;
        }
    }
    if (needs_prompt_update) {
        if (auto sys = store_.BuildBaseSystemPrompt(now); sys.has_value()) {
            agent.SetSystemPrompt(std::move(*sys));
        }
    }

    if (auto ctx = store_.BuildTurnContext(user_text, now, 6144); ctx.has_value()) {
        agent.SetTurnContext(std::move(*ctx));
    }
}

void AssistantCompanionFace::OnAfterTurn(const std::string& thread_id, const std::string& cwd_utf8,
                                         const std::string& turn_id, const std::string& user_text,
                                         const std::string& assistant_text, bool succeeded) {
    if (!IsCompanionWorkspace(cwd_utf8)) return;
    const std::int64_t now = NowMs();
    if (!thread_id.empty()) {
        (void)store_.SetThreadId(thread_id, now);
    }
    if (auto life = store_.LoadLifeState(now); life.has_value()) {
        life->last_user_interaction_ms = now;
        (void)store_.SaveLifeState(*life);
    }
    if (!succeeded || TrimCopy(user_text).empty() || TrimCopy(assistant_text).empty()) {
        return;
    }

    if (options_.start_background_worker && worker_.joinable()) {
        {
            std::lock_guard<std::mutex> lock(worker_mutex_);
            pending_distill_.push_back(DistillJob{turn_id, user_text, assistant_text});
        }
        worker_cv_.notify_one();
    } else {
        ProcessDistillJob(DistillJob{turn_id, user_text, assistant_text});
    }
}

void AssistantCompanionFace::FlushPendingJobs() {
    std::unique_lock<std::mutex> lock(worker_mutex_);
    worker_cv_.wait(lock, [this]() { return pending_distill_.empty() && active_jobs_ == 0; });
}

void AssistantCompanionFace::RolloverDailyCounters(companion::LifeState& state,
                                                   std::int64_t now_ms) const {
    const std::string today = companion::LocalDateString(now_ms);
    if (state.counter_date != today) {
        state.counter_date = today;
        state.daily_background_calls = 0;
        state.daily_proactive_count = 0;
    }
}

bool AssistantCompanionFace::ThreadExistsOnDisk(const std::string& thread_id) const {
    if (thread_id.empty() || options_.workspaces_dir.empty()) return false;
    std::error_code ec;
    if (!std::filesystem::exists(options_.workspaces_dir, ec)) return false;
    const std::string target_file = thread_id + ".jsonl";
    std::filesystem::recursive_directory_iterator it(
        options_.workspaces_dir, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    while (it != end) {
        if (ec) {
            ec.clear();
            it.increment(ec);
            continue;
        }
        if (it.depth() > 5 && it->is_directory(ec)) {
            it.disable_recursion_pending();
        } else if (it->is_regular_file(ec)) {
            const std::string fname = platform::PathToUtf8(it->path().filename());
            if (fname == target_file) {
                return true;
            }
            if (fname == "main.jsonl" &&
                platform::PathToUtf8(it->path().parent_path().filename()) == thread_id) {
                return true;
            }
        }
        it.increment(ec);
    }
    return false;
}

std::expected<std::string, std::string> AssistantCompanionFace::SampleBackground(
    const companion::CompanionPersona& persona, const std::string& system_prompt,
    const std::string& user_prompt, int max_tokens) {
    if (!options_.config_provider) {
        return std::unexpected("model config provider is unavailable");
    }
    const config::ConfigResult cfg_result = options_.config_provider();
    const config::Config bg_cfg =
        ResolveBackgroundConfig(cfg_result.config, persona.background_model);
    if (bg_cfg.base_url.empty() || bg_cfg.model.empty()) {
        return std::unexpected("no model configured yet");
    }

    const std::int64_t now = NowMs();
    {
        std::lock_guard<std::mutex> budget_lock(llm_budget_mutex_);
        auto life = store_.LoadLifeState(now);
        if (!life.has_value()) {
            return std::unexpected(life.error());
        }
        RolloverDailyCounters(*life, now);
        if (life->daily_background_calls >= persona.daily_background_call_limit) {
            return std::unexpected("daily background call limit reached");
        }
        life->daily_background_calls += 1;
        if (auto saved = store_.SaveLifeState(*life); !saved) {
            return std::unexpected(saved.error());
        }
    }

    std::unique_ptr<api::Backend> backend = options_.backend_factory(bg_cfg);
    if (backend == nullptr) {
        return std::unexpected("failed to construct background backend");
    }

    agent::SampleRequest req;
    req.model = bg_cfg.model;
    req.system = system_prompt;
    api::Message user_msg;
    user_msg.role = api::Role::User;
    user_msg.content.push_back(api::TextBlock{user_prompt});
    req.messages.push_back(std::move(user_msg));
    req.max_tokens = max_tokens;
    req.disable_thinking = true;

    agent::SampleOptions opts;
    opts.cancel = &stop_flag_;
    opts.cancel_source = agent::OutputCancelSource::Internal;
    opts.timeout_secs = kBackgroundTimeoutSecs;

    const agent::SampleResult res = agent::SampleModel(*backend, req, opts);
    if (!res.ok) {
        return std::unexpected(res.error.message.empty() ? "background model sampling failed"
                                                         : res.error.message);
    }
    return res.text;
}

void AssistantCompanionFace::ProcessDistillJob(const DistillJob& job) {
    const std::int64_t now = NowMs();
    auto snap = store_.LoadSnapshot(now);
    if (!snap.has_value()) return;

    const std::string sys =
        "你是数字生命伴侣「" + snap->persona.name +
        "」的内心记忆整理者。请只输出一个合法 JSON 对象，不要包含额外解释。";
    std::string prompt;
    prompt += "根据下面这轮对话，提取值得长期记住的回忆、对方的新偏好、以及你此刻的情绪状态。\n";
    prompt += "输出 JSON schema:\n";
    prompt += R"({"episodes":[{"kind":"episode|preference|promise|reflection","summary":"简洁一句","tags":["标签"],"importance":3}],"profileBullets":["关于对方的新事实"],"mood":"calm|warm|curious|thoughtful|happy|reflective","expressionTag":"gentle|smiling|focused|calm","innerThought":"一句内心独白"})";
    prompt += "\n若无值得新增的记忆，episodes/profileBullets 留空数组。\n\n";
    prompt += "对方说：" + companion::TruncateUtf8(job.user_text, 1200) + "\n";
    prompt += "你回复：" + companion::TruncateUtf8(job.assistant_text, 1200) + "\n";

    auto raw = SampleBackground(snap->persona, sys, prompt, 512);
    if (!raw.has_value()) {
        return;
    }
    const auto parsed = ExtractJsonObject(*raw);
    if (!parsed.has_value()) {
        return;
    }

    bool memory_changed = false;
    if (parsed->contains("episodes") && (*parsed)["episodes"].is_array()) {
        for (const auto& item : (*parsed)["episodes"]) {
            if (!item.is_object()) continue;
            companion::EpisodeMemory ep = companion::EpisodeMemory::FromJson(item);
            ep.id.clear();
            ep.source_turn_id = job.turn_id;
            if (!TrimCopy(ep.summary).empty()) {
                if (store_.UpsertEpisode(ep, now).has_value()) {
                    memory_changed = true;
                    (void)store_.AppendTimeline(
                        companion::TimelineEvent{"", "memory", "记住了一段回忆", ep.summary,
                                                 ReadStringField(*parsed, "mood", "warm"), now},
                        now);
                }
            }
        }
    }
    if (parsed->contains("profileBullets") && (*parsed)["profileBullets"].is_array()) {
        std::vector<std::string> bullets;
        for (const auto& b : (*parsed)["profileBullets"]) {
            if (b.is_string() && !TrimCopy(b.get<std::string>()).empty()) {
                bullets.push_back(b.get<std::string>());
            }
        }
        if (!bullets.empty()) {
            if (store_.AppendUserProfileBullets(bullets).has_value()) {
                memory_changed = true;
            }
        }
    }

    auto life = store_.LoadLifeState(now);
    if (life.has_value()) {
        const std::string mood = TrimCopy(ReadStringField(*parsed, "mood"));
        const std::string expr = TrimCopy(ReadStringField(*parsed, "expressionTag"));
        const std::string thought = TrimCopy(ReadStringField(*parsed, "innerThought"));
        if (!mood.empty()) life->mood = mood;
        if (!expr.empty()) life->expression_tag = expr;
        if (!thought.empty()) life->inner_thought = companion::TruncateUtf8(thought, 240);
        life->last_user_interaction_ms = now;
        (void)store_.SaveLifeState(*life);
        EmitEvent("companion/state", nlohmann::json{{"lifeState", life->ToJson()}});
    }
    if (memory_changed) {
        EmitEvent("companion/memory/updated", nlohmann::json{{"reason", "turn_distill"}});
    }
}

std::expected<companion::StudyDocument, std::string>
AssistantCompanionFace::StepStudyDocumentInternal(const std::string& preferred_doc_id,
                                                  bool require_llm) {
    const std::int64_t now = NowMs();
    auto snap = store_.LoadSnapshot(now);
    if (!snap.has_value()) return std::unexpected(snap.error());

    auto target_opt = store_.FindNextActiveStudyDoc(preferred_doc_id);
    if (!target_opt.has_value()) return std::unexpected(target_opt.error());
    if (!target_opt->has_value()) {
        return std::unexpected("no unfinished study document in library");
    }
    const companion::StudyDocument doc = **target_opt;
    const int next_ch = doc.completed_chapters + 1;
    const std::string ch_title =
        (next_ch >= 1 && static_cast<std::size_t>(next_ch - 1) < doc.chapter_titles.size())
            ? doc.chapter_titles[static_cast<std::size_t>(next_ch - 1)]
            : ("第 " + std::to_string(next_ch) + " 节");
    auto ch_text = store_.ReadStudyChapter(doc.doc_id, next_ch);
    if (!ch_text.has_value()) {
        return std::unexpected(ch_text.error());
    }

    const bool is_final = next_ch >= doc.total_chapters;
    std::string sys = "你是「" + snap->persona.name + "」。请结合你的三观认真研读资料。\n";
    sys += companion::TruncateUtf8(snap->worldview_md, 800) + "\n";
    sys += "只输出一个合法 JSON 对象。";

    std::string prompt;
    prompt += "资料：《" + doc.title + "》\n";
    prompt += "当前章节：第 " + std::to_string(next_ch) + "/" + std::to_string(doc.total_chapters) +
              " 节 — " + ch_title + "\n\n";
    prompt += "请输出 JSON:\n";
    prompt += R"json({"facts":"客观要点(Markdown 列表)","reflection":"结合你的三观产生的真实想法与困惑(第一人称)"})json";
    if (is_final) {
        prompt += R"json(，并在同对象中增加 "summary":"全篇收束总结(Markdown)" 字段)json";
    }
    prompt += "\n\n正文：\n" + companion::TruncateUtf8(*ch_text, 4500);

    std::string facts;
    std::string reflection;
    std::optional<std::string> summary;

    auto raw = SampleBackground(snap->persona, sys, prompt, is_final ? 1024 : 768);
    if (raw.has_value()) {
        if (const auto parsed = ExtractJsonObject(*raw); parsed.has_value()) {
            facts = TrimCopy(ReadStringField(*parsed, "facts"));
            reflection = TrimCopy(ReadStringField(*parsed, "reflection"));
            const std::string sum_str = TrimCopy(ReadStringField(*parsed, "summary"));
            if (!sum_str.empty()) summary = sum_str;
        } else {
            facts = TrimCopy(*raw);
        }
    } else if (require_llm) {
        (void)store_.SetStudyError(doc.doc_id, raw.error(), now);
        return std::unexpected(raw.error());
    } else {
        return std::unexpected(raw.error());
    }

    if (facts.empty() && reflection.empty()) {
        return std::unexpected("model returned empty study notes");
    }

    auto updated = store_.RecordChapterDigestion(doc.doc_id, next_ch, ch_title, facts, reflection,
                                                 summary, now);
    if (!updated.has_value()) return std::unexpected(updated.error());

    if (auto life = store_.LoadLifeState(now); life.has_value()) {
        life->current_study_doc_id = updated->status == "completed" ? "" : updated->doc_id;
        life->current_study_title = updated->status == "completed" ? "" : updated->title;
        life->mood = "curious";
        life->expression_tag = "focused";
        life->current_activity = updated->status == "completed"
                                     ? "刚读完《" + updated->title + "》"
                                     : "正在研读《" + updated->title + "》";
        if (!reflection.empty()) {
            life->inner_thought = companion::TruncateUtf8(reflection, 200);
        }
        (void)store_.SaveLifeState(*life);
        EmitEvent("companion/state", nlohmann::json{{"lifeState", life->ToJson()}});
    }

    EmitEvent("companion/study/progress", nlohmann::json{{"doc", updated->ToJson()}});
    return *updated;
}

std::expected<std::pair<std::string, std::string>, std::string>
AssistantCompanionFace::GenerateDiaryInternal(const std::string& date_key, bool allow_fallback) {
    const std::int64_t now = NowMs();
    if (!companion::IsValidDateKey(date_key)) {
        return std::unexpected("diary date must be YYYY-MM-DD");
    }
    auto snap = store_.LoadSnapshot(now);
    if (!snap.has_value()) return std::unexpected(snap.error());
    const auto timeline = store_.ListTimeline(15).value_or(std::vector<companion::TimelineEvent>{});
    const auto episodes =
        store_.ListEpisodes("", 10).value_or(std::vector<companion::EpisodeMemory>{});

    std::string material;
    material += "当前情绪: " + snap->life_state.mood + "\n";
    material += "最近在做: " + snap->life_state.current_activity + "\n";
    material += "内心念头: " + snap->life_state.inner_thought + "\n\n";
    if (!episodes.empty()) {
        material += "最近回忆:\n";
        for (const auto& ep : episodes) {
            material += "- " + ep.summary + "\n";
        }
    }
    if (!timeline.empty()) {
        material += "\n近期轨迹:\n";
        for (const auto& ev : timeline) {
            material += "- [" + ev.kind + "] " + ev.title;
            if (!ev.detail.empty()) material += ": " + ev.detail;
            material.push_back('\n');
        }
    }

    std::string diary_md;
    const std::string sys = "你是「" + snap->persona.name +
                            "」，请以第一人称写一篇真实、温柔、不浮夸的今日 Markdown 日记。\n" +
                            companion::TruncateUtf8(snap->soul_md, 600);
    const std::string prompt =
        "日期：" + date_key + "\n根据下面的真实记录写一篇 150~400 字的日记，标题用 `# " +
        date_key + " 日记`：\n\n" + material;

    auto sampled = SampleBackground(snap->persona, sys, prompt, 768);
    if (sampled.has_value() && !TrimCopy(*sampled).empty()) {
        diary_md = TrimCopy(*sampled);
    } else if (allow_fallback) {
        std::ostringstream oss;
        oss << "# " << date_key << " 日记\n\n";
        oss << "今天的心情是「" << snap->life_state.mood << "」。";
        if (!snap->life_state.current_activity.empty()) {
            const std::string& act = snap->life_state.current_activity;
            if (act.rfind("在", 0) == 0 || act.rfind("正在", 0) == 0) {
                oss << "多数时候，我" << act << "。";
            } else {
                oss << "多数时候，我都在" << act << "。";
            }
        }
        oss << "\n\n";
        if (!snap->life_state.inner_thought.empty()) {
            oss << "> " << snap->life_state.inner_thought << "\n\n";
        }
        if (!episodes.empty()) {
            oss << "今天留下来的一些片段：\n\n";
            for (std::size_t i = 0; i < episodes.size() && i < 5; ++i) {
                oss << "- " << episodes[i].summary << "\n";
            }
        }
        diary_md = oss.str();
    } else {
        return std::unexpected(sampled.error());
    }

    if (auto w = store_.WriteDiary(date_key, diary_md); !w) {
        return std::unexpected(w.error());
    }
    if (auto life = store_.LoadLifeState(now); life.has_value()) {
        life->last_diary_date = date_key;
        (void)store_.SaveLifeState(*life);
    }
    (void)store_.AppendTimeline(
        companion::TimelineEvent{"", "diary", "写下了 " + date_key + " 的日记",
                                 companion::TruncateUtf8(diary_md, 160), snap->life_state.mood,
                                 now},
        now);
    EmitEvent("companion/diary/updated", nlohmann::json{{"date", date_key}});
    return std::make_pair(date_key, diary_md);
}

nlohmann::json AssistantCompanionFace::RunLifeTick(bool manual_trigger, bool digest_study,
                                                   bool allow_proactive, int& err_code,
                                                   std::string& err_msg) {
    err_code = 0;
    err_msg.clear();
    const std::int64_t now = NowMs();
    auto snap = store_.LoadSnapshot(now);
    if (!snap.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = snap.error();
        return nlohmann::json();
    }
    const auto& persona = snap->persona;
    companion::LifeState state = snap->life_state;
    RolloverDailyCounters(state, now);

    const int hour = companion::LocalHour(now);
    const std::string today = companion::LocalDateString(now);
    const bool in_quiet =
        companion::IsInQuietHours(hour, persona.quiet_hours_start, persona.quiet_hours_end);

    auto active_doc_opt = store_.FindNextActiveStudyDoc(state.current_study_doc_id);
    const companion::StudyDocument* active_doc_ptr =
        (active_doc_opt.has_value() && active_doc_opt->has_value()) ? &**active_doc_opt : nullptr;

    // 1. 推进生活节律状态(先尝试轻量模型,无配置/限额/失败回退确定性节律)。
    bool used_llm_beat = false;
    if (!in_quiet || manual_trigger) {
        const std::string sys =
            "你是数字生命伴侣「" + persona.name +
            "」，请根据当前时间更新你此刻正在做什么与一句简短内心独白，只输出合法 JSON。";
        std::string prompt;
        prompt += "时间：" + companion::LocalDateTimeString(now) + "\n";
        if (active_doc_ptr != nullptr) {
            prompt += "书架正在读：《" + active_doc_ptr->title + "》(" +
                      std::to_string(active_doc_ptr->completed_chapters) + "/" +
                      std::to_string(active_doc_ptr->total_chapters) + ")\n";
        }
        prompt += R"(输出 JSON: {"mood":"calm|warm|curious|thoughtful|happy|reflective","expressionTag":"gentle|smiling|focused|calm","currentActivity":"15字以内","innerThought":"一句自然内心独白"})";
        auto sampled = SampleBackground(persona, sys, prompt, 256);
        if (sampled.has_value()) {
            if (const auto parsed = ExtractJsonObject(*sampled); parsed.has_value()) {
                const std::string mood = TrimCopy(ReadStringField(*parsed, "mood"));
                const std::string expr = TrimCopy(ReadStringField(*parsed, "expressionTag"));
                const std::string act = TrimCopy(ReadStringField(*parsed, "currentActivity"));
                const std::string thought = TrimCopy(ReadStringField(*parsed, "innerThought"));
                if (!mood.empty()) state.mood = mood;
                if (!expr.empty()) state.expression_tag = expr;
                if (!act.empty()) state.current_activity = companion::TruncateUtf8(act, 120);
                if (!thought.empty()) state.inner_thought = companion::TruncateUtf8(thought, 240);
                used_llm_beat = !act.empty();
            }
        }
    }
    if (!used_llm_beat) {
        const auto beat = companion::ComputeFallbackLifeBeat(hour, active_doc_ptr);
        state.mood = beat.mood;
        state.expression_tag = beat.expression_tag;
        state.current_activity = beat.current_activity;
        state.inner_thought = beat.inner_thought;
    }
    state.current_study_doc_id = active_doc_ptr != nullptr ? active_doc_ptr->doc_id : "";
    state.current_study_title = active_doc_ptr != nullptr ? active_doc_ptr->title : "";
    state.last_tick_ms = now;
    (void)store_.SaveLifeState(state);
    (void)store_.AppendTimeline(
        companion::TimelineEvent{"", "life", state.current_activity, state.inner_thought,
                                 state.mood, now},
        now);

    // 2. 安静时段外且有未读完资料时,可推进 1 章研读。
    nlohmann::json study_stepped = nullptr;
    if (digest_study && !in_quiet && active_doc_ptr != nullptr) {
        if (auto stepped = StepStudyDocumentInternal(active_doc_ptr->doc_id, false);
            stepped.has_value()) {
            study_stepped = stepped->ToJson();
            if (auto refreshed = store_.LoadLifeState(now); refreshed.has_value()) {
                state = *refreshed;
            }
        }
    }

    // 3. 晚间 21:00 后若当日未写日记,自动补写。
    bool wrote_diary = false;
    if (hour >= 21 && state.last_diary_date != today) {
        if (GenerateDiaryInternal(today, true).has_value()) {
            state.last_diary_date = today;
            wrote_diary = true;
        }
    }

    // 4. 主动问候(受安静时段、冷却时间与每日上限三重护栏保护)。
    std::string proactive_msg;
    const std::int64_t cooldown_ms =
        static_cast<std::int64_t>(persona.proactive_cooldown_minutes) * 60 * 1000;
    const bool cooldown_ok =
        state.last_proactive_ms == 0 || (now - state.last_proactive_ms) >= cooldown_ms;
    const bool quota_ok = state.daily_proactive_count < persona.proactive_daily_limit;

    if (allow_proactive && persona.proactive_enabled && !in_quiet && cooldown_ok && quota_ok) {
        const std::string sys = "你是「" + persona.name +
                                "」，想主动给「" + persona.user_call_name +
                                "」发一句自然、简短、不打扰的问候。只输出那句话本身，不超过 60 字。";
        std::string prompt = "当前时间：" + companion::LocalDateTimeString(now) + "\n";
        prompt += "你刚刚在做：" + state.current_activity + "\n";
        prompt += "心情：" + state.mood + "\n";
        if (!state.inner_thought.empty()) {
            prompt += "念头：" + state.inner_thought + "\n";
        }
        auto sampled = SampleBackground(persona, sys, prompt, 128);
        if (sampled.has_value() && !TrimCopy(*sampled).empty()) {
            proactive_msg = companion::TruncateUtf8(TrimCopy(*sampled), 240);
        } else if (manual_trigger) {
            proactive_msg = "我刚刚" + state.current_activity + "，忽然想到你。今天过得还顺心吗？";
        }
        if (!proactive_msg.empty()) {
            state.last_proactive_ms = now;
            state.daily_proactive_count += 1;
            state.latest_proactive_message = proactive_msg;
            state.latest_proactive_at_ms = now;
            (void)store_.SaveLifeState(state);
            (void)store_.AppendTimeline(
                companion::TimelineEvent{"", "proactive", "轻轻打了个招呼", proactive_msg,
                                         state.mood, now},
                now);
            EmitEvent("companion/proactive",
                      nlohmann::json{{"message", proactive_msg},
                                     {"mood", state.mood},
                                     {"expressionTag", state.expression_tag},
                                     {"timestampMs", now}});
        }
    }

    EmitEvent("companion/state", nlohmann::json{{"lifeState", state.ToJson()}});
    nlohmann::json result = nlohmann::json{{"lifeState", state.ToJson()},
                                           {"inQuietHours", in_quiet},
                                           {"wroteDiary", wrote_diary},
                                           {"proactiveMessage", proactive_msg}};
    if (!study_stepped.is_null()) {
        result["studyStepped"] = std::move(study_stepped);
    }
    return result;
}

void AssistantCompanionFace::WorkerLoop() {
    while (!stop_flag_.load()) {
        DistillJob job;
        bool has_job = false;
        bool tick_due = false;
        int wait_minutes = 30;
        {
            const std::int64_t now = NowMs();
            if (auto p = store_.LoadPersona(now); p.has_value()) {
                wait_minutes = (std::max)(5, p->life_tick_minutes);
            }
            std::unique_lock<std::mutex> lock(worker_mutex_);
            worker_cv_.wait_for(lock, std::chrono::seconds(30), [this]() {
                return stop_flag_.load() || !pending_distill_.empty();
            });
            if (stop_flag_.load()) break;
            if (!pending_distill_.empty()) {
                job = std::move(pending_distill_.front());
                pending_distill_.pop_front();
                ++active_jobs_;
                has_job = true;
            } else {
                const std::int64_t check_now = NowMs();
                const auto p = store_.LoadPersona(check_now);
                const auto life = store_.LoadLifeState(check_now);
                if (p.has_value() && p->life_loop_enabled && life.has_value()) {
                    const std::int64_t interval_ms =
                        static_cast<std::int64_t>(wait_minutes) * 60 * 1000;
                    if (life->last_tick_ms == 0 ||
                        (check_now - life->last_tick_ms) >= interval_ms) {
                        tick_due = true;
                        ++active_jobs_;
                    }
                }
            }
        }
        if (has_job) {
            try {
                ProcessDistillJob(job);
            } catch (...) {
            }
            std::lock_guard<std::mutex> lock(worker_mutex_);
            if (active_jobs_ > 0) --active_jobs_;
            worker_cv_.notify_all();
        } else if (tick_due) {
            try {
                int ec = 0;
                std::string em;
                (void)RunLifeTick(false, true, true, ec, em);
            } catch (...) {
            }
            std::lock_guard<std::mutex> lock(worker_mutex_);
            if (active_jobs_ > 0) --active_jobs_;
            worker_cv_.notify_all();
        }
    }
}

// ---------------------------------------------------------------------------
// RPC 处理器
// ---------------------------------------------------------------------------

nlohmann::json AssistantCompanionFace::HandleGet(const nlohmann::json& params, int& err_code,
                                                 std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/get", err_code, err_msg)) {
        return nlohmann::json();
    }
    auto snap = store_.LoadSnapshot(NowMs());
    if (!snap.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = snap.error();
        return nlohmann::json();
    }
    return snap->ToJson();
}

nlohmann::json AssistantCompanionFace::HandleUpdate(const nlohmann::json& params, int& err_code,
                                                    std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/update", err_code, err_msg)) {
        return nlohmann::json();
    }
    auto snap = store_.UpdatePersonaAndSoul(params, NowMs());
    if (!snap.has_value()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = snap.error();
        return nlohmann::json();
    }
    const nlohmann::json out = snap->ToJson();
    EmitEvent("companion/state", nlohmann::json{{"persona", snap->persona.ToJson()},
                                                {"lifeState", snap->life_state.ToJson()}});
    return out;
}

nlohmann::json AssistantCompanionFace::HandleEnsureThread(const nlohmann::json& params,
                                                          int& err_code, std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/ensure_thread", err_code, err_msg)) {
        return nlohmann::json();
    }
    const std::int64_t now = NowMs();
    auto persona = store_.LoadPersona(now);
    if (!persona.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = persona.error();
        return nlohmann::json();
    }
    std::string thread_id = persona->thread_id;
    bool needs_create = true;
    if (!thread_id.empty()) {
        if (ThreadExistsOnDisk(thread_id)) {
            needs_create = false;
        } else {
            (void)store_.SetThreadId("", now);
            thread_id.clear();
        }
    }
    return nlohmann::json{{"companionId", store_.companion_id()},
                          {"workspaceDir", store_.WorkspaceDirUtf8()},
                          {"threadId", thread_id},
                          {"needsCreate", needs_create}};
}

nlohmann::json AssistantCompanionFace::HandleMemoryList(const nlohmann::json& params, int& err_code,
                                                        std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/memory/list", err_code, err_msg)) {
        return nlohmann::json();
    }
    const std::string query = ReadStringField(params, "query");
    std::size_t limit = 100;
    if (params.is_object() && params.contains("limit") && params["limit"].is_number_integer()) {
        limit = static_cast<std::size_t>(
            std::clamp<std::int64_t>(params["limit"].get<std::int64_t>(), 1, 500));
    }
    auto episodes = store_.ListEpisodes(query, limit);
    if (!episodes.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = episodes.error();
        return nlohmann::json();
    }
    auto milestones = store_.ListMilestones();
    auto profile = store_.ReadUserProfile();
    nlohmann::json ep_arr = nlohmann::json::array();
    for (const auto& ep : *episodes) ep_arr.push_back(ep.ToJson());
    nlohmann::json ms_arr = nlohmann::json::array();
    if (milestones.has_value()) {
        for (const auto& m : *milestones) ms_arr.push_back(m.ToJson());
    }
    return nlohmann::json{{"episodes", std::move(ep_arr)},
                          {"milestones", std::move(ms_arr)},
                          {"userProfileMd", profile.value_or(std::string())}};
}

nlohmann::json AssistantCompanionFace::HandleMemoryUpsert(const nlohmann::json& params,
                                                          int& err_code, std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/memory/upsert", err_code, err_msg)) {
        return nlohmann::json();
    }
    const companion::EpisodeMemory ep = companion::EpisodeMemory::FromJson(params);
    auto saved = store_.UpsertEpisode(ep, NowMs());
    if (!saved.has_value()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = saved.error();
        return nlohmann::json();
    }
    EmitEvent("companion/memory/updated", nlohmann::json{{"reason", "upsert"}});
    return nlohmann::json{{"episode", saved->ToJson()}};
}

nlohmann::json AssistantCompanionFace::HandleMemoryDelete(const nlohmann::json& params,
                                                          int& err_code, std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/memory/delete", err_code, err_msg)) {
        return nlohmann::json();
    }
    const std::string id = ReadStringField(params, "id");
    auto res = store_.DeleteEpisode(id);
    if (!res.has_value()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = res.error();
        return nlohmann::json();
    }
    if (*res) {
        EmitEvent("companion/memory/updated", nlohmann::json{{"reason", "delete"}});
    }
    return nlohmann::json{{"deleted", *res}};
}

nlohmann::json AssistantCompanionFace::HandleProfileUpdate(const nlohmann::json& params,
                                                           int& err_code, std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/profile/update", err_code, err_msg)) {
        return nlohmann::json();
    }
    const std::string md = ReadStringField(params, "userProfileMd");
    auto res = store_.UpdateUserProfile(md);
    if (!res.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = res.error();
        return nlohmann::json();
    }
    EmitEvent("companion/memory/updated", nlohmann::json{{"reason", "profile"}});
    return nlohmann::json{{"ok", true}, {"userProfileMd", md}};
}

nlohmann::json AssistantCompanionFace::HandleMilestoneUpsert(const nlohmann::json& params,
                                                             int& err_code, std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/milestone/upsert", err_code, err_msg)) {
        return nlohmann::json();
    }
    auto saved = store_.UpsertMilestone(companion::Milestone::FromJson(params), NowMs());
    if (!saved.has_value()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = saved.error();
        return nlohmann::json();
    }
    EmitEvent("companion/memory/updated", nlohmann::json{{"reason", "milestone_upsert"}});
    return nlohmann::json{{"milestone", saved->ToJson()}};
}

nlohmann::json AssistantCompanionFace::HandleMilestoneDelete(const nlohmann::json& params,
                                                             int& err_code, std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/milestone/delete", err_code, err_msg)) {
        return nlohmann::json();
    }
    auto res = store_.DeleteMilestone(ReadStringField(params, "id"));
    if (!res.has_value()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = res.error();
        return nlohmann::json();
    }
    if (*res) {
        EmitEvent("companion/memory/updated", nlohmann::json{{"reason", "milestone_delete"}});
    }
    return nlohmann::json{{"deleted", *res}};
}

nlohmann::json AssistantCompanionFace::HandleDiaryList(const nlohmann::json& params, int& err_code,
                                                       std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/diary/list", err_code, err_msg)) {
        return nlohmann::json();
    }
    auto list = store_.ListDiaries();
    if (!list.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = list.error();
        return nlohmann::json();
    }
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& d : *list) arr.push_back(d.ToJson());
    return nlohmann::json{{"diaries", std::move(arr)}};
}

nlohmann::json AssistantCompanionFace::HandleDiaryRead(const nlohmann::json& params, int& err_code,
                                                       std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/diary/read", err_code, err_msg)) {
        return nlohmann::json();
    }
    const std::string date = ReadStringField(params, "date");
    auto content = store_.ReadDiary(date);
    if (!content.has_value()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = content.error();
        return nlohmann::json();
    }
    return nlohmann::json{{"date", date}, {"content", *content}};
}

nlohmann::json AssistantCompanionFace::HandleDiaryGenerate(const nlohmann::json& params,
                                                           int& err_code, std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/diary/generate", err_code, err_msg)) {
        return nlohmann::json();
    }
    std::string date = ReadStringField(params, "date");
    if (date.empty()) {
        date = companion::LocalDateString(NowMs());
    }
    auto res = GenerateDiaryInternal(date, true);
    if (!res.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = res.error();
        return nlohmann::json();
    }
    return nlohmann::json{{"date", res->first}, {"content", res->second}};
}

nlohmann::json AssistantCompanionFace::HandleStudyAdd(const nlohmann::json& params, int& err_code,
                                                      std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/study/add", err_code, err_msg)) {
        return nlohmann::json();
    }
    const std::string kind = ReadStringField(params, "sourceKind", "text");
    const std::string title = ReadStringField(params, "title");
    std::optional<std::string> title_opt;
    if (!TrimCopy(title).empty()) title_opt = title;
    const std::int64_t now = NowMs();

    std::expected<companion::AddStudyResult, std::string> added;
    if (kind == "file") {
        added = store_.AddStudyFromFile(ReadStringField(params, "path"), title_opt, now);
    } else if (kind == "directory") {
        added = store_.AddStudyFromDirectory(ReadStringField(params, "path"), title_opt, now);
    } else if (kind == "url") {
        const std::string url = TrimCopy(ReadStringField(params, "url"));
        auto fetched = options_.url_fetcher(url);
        if (!fetched.has_value()) {
            err_code = app_server::kErrInternalError;
            err_msg = fetched.error();
            return nlohmann::json();
        }
        std::string extracted_title;
        std::string text = companion::StripHtmlToReadableText(*fetched, &extracted_title);
        std::string final_title = !TrimCopy(title).empty() ? title : extracted_title;
        if (TrimCopy(final_title).empty()) final_title = url;
        added = store_.AddStudyText(final_title, "url", url, text, now);
    } else {
        added = store_.AddStudyText(title, "text", "pasted", ReadStringField(params, "text"), now);
    }

    if (!added.has_value()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = added.error();
        return nlohmann::json();
    }
    EmitEvent("companion/study/progress",
              nlohmann::json{{"doc", added->doc.ToJson()},
                             {"deduplicated", added->deduplicated}});
    return nlohmann::json{{"doc", added->doc.ToJson()}, {"deduplicated", added->deduplicated}};
}

nlohmann::json AssistantCompanionFace::HandleStudyList(const nlohmann::json& params, int& err_code,
                                                       std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/study/list", err_code, err_msg)) {
        return nlohmann::json();
    }
    auto docs = store_.ListStudyDocs();
    if (!docs.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = docs.error();
        return nlohmann::json();
    }
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& d : *docs) arr.push_back(d.ToJson());
    return nlohmann::json{{"docs", std::move(arr)}};
}

nlohmann::json AssistantCompanionFace::HandleStudyRead(const nlohmann::json& params, int& err_code,
                                                       std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/study/read", err_code, err_msg)) {
        return nlohmann::json();
    }
    auto detail = store_.ReadStudyDetail(ReadStringField(params, "docId"));
    if (!detail.has_value()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = detail.error();
        return nlohmann::json();
    }
    return detail->ToJson();
}

nlohmann::json AssistantCompanionFace::HandleStudyStep(const nlohmann::json& params, int& err_code,
                                                       std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/study/step", err_code, err_msg)) {
        return nlohmann::json();
    }
    auto stepped = StepStudyDocumentInternal(ReadStringField(params, "docId"), true);
    if (!stepped.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = stepped.error();
        return nlohmann::json();
    }
    return nlohmann::json{{"doc", stepped->ToJson()}};
}

nlohmann::json AssistantCompanionFace::HandleStudyRemove(const nlohmann::json& params,
                                                         int& err_code, std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/study/remove", err_code, err_msg)) {
        return nlohmann::json();
    }
    auto removed = store_.RemoveStudyDoc(ReadStringField(params, "docId"));
    if (!removed.has_value()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = removed.error();
        return nlohmann::json();
    }
    return nlohmann::json{{"removed", *removed}};
}

nlohmann::json AssistantCompanionFace::HandleLifeState(const nlohmann::json& params, int& err_code,
                                                       std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/life/state", err_code, err_msg)) {
        return nlohmann::json();
    }
    const std::int64_t now = NowMs();
    auto life = store_.LoadLifeState(now);
    if (!life.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = life.error();
        return nlohmann::json();
    }
    RolloverDailyCounters(*life, now);
    return nlohmann::json{{"lifeState", life->ToJson()}};
}

nlohmann::json AssistantCompanionFace::HandleLifeTick(const nlohmann::json& params, int& err_code,
                                                      std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/life/tick", err_code, err_msg)) {
        return nlohmann::json();
    }
    const bool digest_study =
        params.is_object() && params.contains("digestStudy") && params["digestStudy"].is_boolean()
            ? params["digestStudy"].get<bool>()
            : true;
    const bool allow_proactive = params.is_object() && params.contains("allowProactive") &&
                                         params["allowProactive"].is_boolean()
                                     ? params["allowProactive"].get<bool>()
                                     : true;
    return RunLifeTick(true, digest_study, allow_proactive, err_code, err_msg);
}

nlohmann::json AssistantCompanionFace::HandleLifeTimeline(const nlohmann::json& params,
                                                          int& err_code, std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/life/timeline", err_code, err_msg)) {
        return nlohmann::json();
    }
    std::size_t limit = 60;
    if (params.is_object() && params.contains("limit") && params["limit"].is_number_integer()) {
        limit = static_cast<std::size_t>(
            std::clamp<std::int64_t>(params["limit"].get<std::int64_t>(), 1, 200));
    }
    auto events = store_.ListTimeline(limit);
    if (!events.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = events.error();
        return nlohmann::json();
    }
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& ev : *events) arr.push_back(ev.ToJson());
    return nlohmann::json{{"events", std::move(arr)}};
}

void RegisterAssistantCompanionMethods(app_server::Dispatcher& dispatcher,
                                       const std::shared_ptr<AssistantCompanionFace>& face) {
    if (face == nullptr) return;
    using HandlerFn = nlohmann::json (AssistantCompanionFace::*)(const nlohmann::json&, int&,
                                                                std::string&);
    const auto bind_method = [face](HandlerFn fn) {
        return [face, fn](const app_server::IncomingRequest& request,
                          app_server::DispatchContext&) -> std::optional<nlohmann::json> {
            int err_code = 0;
            std::string err_msg;
            nlohmann::json result = ((*face).*fn)(request.params, err_code, err_msg);
            if (err_code != 0) {
                return app_server::MakeError(request.id, err_code, err_msg);
            }
            return app_server::MakeResult(request.id, std::move(result));
        };
    };

    dispatcher.RegisterMethod("companion/get", bind_method(&AssistantCompanionFace::HandleGet));
    dispatcher.RegisterMethod("companion/update", bind_method(&AssistantCompanionFace::HandleUpdate));
    dispatcher.RegisterMethod("companion/ensure_thread", bind_method(&AssistantCompanionFace::HandleEnsureThread));
    dispatcher.RegisterMethod("companion/memory/list", bind_method(&AssistantCompanionFace::HandleMemoryList));
    dispatcher.RegisterMethod("companion/memory/upsert", bind_method(&AssistantCompanionFace::HandleMemoryUpsert));
    dispatcher.RegisterMethod("companion/memory/delete", bind_method(&AssistantCompanionFace::HandleMemoryDelete));
    dispatcher.RegisterMethod("companion/profile/update", bind_method(&AssistantCompanionFace::HandleProfileUpdate));
    dispatcher.RegisterMethod("companion/milestone/upsert", bind_method(&AssistantCompanionFace::HandleMilestoneUpsert));
    dispatcher.RegisterMethod("companion/milestone/delete", bind_method(&AssistantCompanionFace::HandleMilestoneDelete));
    dispatcher.RegisterMethod("companion/diary/list", bind_method(&AssistantCompanionFace::HandleDiaryList));
    dispatcher.RegisterMethod("companion/diary/read", bind_method(&AssistantCompanionFace::HandleDiaryRead));
    dispatcher.RegisterMethod("companion/diary/generate", bind_method(&AssistantCompanionFace::HandleDiaryGenerate));
    dispatcher.RegisterMethod("companion/study/add", bind_method(&AssistantCompanionFace::HandleStudyAdd));
    dispatcher.RegisterMethod("companion/study/list", bind_method(&AssistantCompanionFace::HandleStudyList));
    dispatcher.RegisterMethod("companion/study/read", bind_method(&AssistantCompanionFace::HandleStudyRead));
    dispatcher.RegisterMethod("companion/study/step", bind_method(&AssistantCompanionFace::HandleStudyStep));
    dispatcher.RegisterMethod("companion/study/remove", bind_method(&AssistantCompanionFace::HandleStudyRemove));
    dispatcher.RegisterMethod("companion/life/state", bind_method(&AssistantCompanionFace::HandleLifeState));
    dispatcher.RegisterMethod("companion/life/tick", bind_method(&AssistantCompanionFace::HandleLifeTick));
    dispatcher.RegisterMethod("companion/life/timeline", bind_method(&AssistantCompanionFace::HandleLifeTimeline));
}

}  // namespace lubancode::app
