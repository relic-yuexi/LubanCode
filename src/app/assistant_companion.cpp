#include "app/assistant_companion.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <sstream>
#include <utility>

#include "agent/agent.hpp"
#include "agent/model_image_store.hpp"
#include "agent/sample_model.hpp"
#include "app/backend_stack.hpp"
#include "app_server/dispatcher.hpp"
#include "app_server/protocol.hpp"
#include "companion/companion_tools.hpp"
#include "platform/base64.hpp"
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
constexpr std::size_t kMaxTtsAudioBytes = 4 * 1024 * 1024;  // 4 MiB
constexpr std::size_t kMaxAsrAudioBytes = 10 * 1024 * 1024;  // 10 MiB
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

bool EndsWithSv(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

std::string ResolveAudioEndpoint(std::string_view base_url, std::string_view override_url,
                                 std::string_view suffix) {
    std::string chosen = TrimCopy(override_url);
    if (!chosen.empty()) {
        while (!chosen.empty() && chosen.back() == '/') chosen.pop_back();
        if (EndsWithSv(chosen, "/audio/speech") || EndsWithSv(chosen, "/speech") ||
            EndsWithSv(chosen, "/audio/transcriptions") || EndsWithSv(chosen, "/transcriptions")) {
            return chosen;
        }
        return chosen + std::string(suffix);
    }
    std::string base = TrimCopy(base_url);
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (base.empty()) return "";
    if (EndsWithSv(base, "/chat/completions")) {
        base.resize(base.size() - std::string_view("/chat/completions").size());
    } else if (EndsWithSv(base, "/responses")) {
        base.resize(base.size() - std::string_view("/responses").size());
    } else if (EndsWithSv(base, "/messages")) {
        base.resize(base.size() - std::string_view("/messages").size());
    }
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (EndsWithSv(base, "/v1")) {
        return base + std::string(suffix);
    }
    return base + "/v1" + std::string(suffix);
}

std::string AudioExtForMime(std::string_view mime) {
    if (mime.find("wav") != std::string_view::npos) return "wav";
    if (mime.find("ogg") != std::string_view::npos || mime.find("opus") != std::string_view::npos) {
        return "ogg";
    }
    if (mime.find("mp4") != std::string_view::npos || mime.find("m4a") != std::string_view::npos) {
        return "m4a";
    }
    if (mime.find("mpeg") != std::string_view::npos || mime.find("mp3") != std::string_view::npos) {
        return "mp3";
    }
    return "webm";
}

std::expected<std::pair<std::string, std::string>, std::string> DefaultTtsSpeak(
    const std::string& url, const std::string& api_key, const nlohmann::json& body_json) {
    if (!HasHttpScheme(url)) {
        return std::unexpected("TTS endpoint must start with http:// or https://");
    }
    cpr::Header headers{{"Content-Type", "application/json"},
                        {"User-Agent", "LubanCode-Companion/1.0"}};
    if (!api_key.empty()) {
        headers["Authorization"] = "Bearer " + api_key;
    }
    std::string audio;
    bool overflow = false;
    auto write_cb =
        cpr::WriteCallback([&audio, &overflow](std::string_view chunk, std::intptr_t) -> bool {
            if (audio.size() + chunk.size() > kMaxTtsAudioBytes) {
                overflow = true;
                return false;
            }
            audio.append(chunk.data(), chunk.size());
            return true;
        });
    const cpr::Response resp =
        cpr::Post(cpr::Url{url}, headers, cpr::Body{body_json.dump()}, cpr::Timeout{30000},
                  cpr::ConnectTimeout{8000}, std::move(write_cb));
    if (overflow) {
        return std::unexpected("TTS audio response exceeded 4 MiB limit");
    }
    if (resp.error) {
        return std::unexpected("TTS request failed: " + resp.error.message);
    }
    if (resp.status_code < 200 || resp.status_code >= 300) {
        return std::unexpected("TTS endpoint returned HTTP " + std::to_string(resp.status_code));
    }
    if (audio.empty()) {
        return std::unexpected("TTS endpoint returned empty audio");
    }
    std::string mime = "audio/mpeg";
    auto ct = resp.header.find("content-type");
    if (ct != resp.header.end() && !ct->second.empty()) {
        mime = TrimCopy(ct->second);
        const auto semi = mime.find(';');
        if (semi != std::string::npos) mime = TrimCopy(mime.substr(0, semi));
    }
    return std::make_pair(std::move(mime), std::move(audio));
}

std::expected<std::string, std::string> DefaultAsrTranscribe(
    const std::string& url, const std::string& api_key, const std::string& audio_bytes,
    const std::string& mime_type, const std::string& model, const std::string& language) {
    if (!HasHttpScheme(url)) {
        return std::unexpected("ASR endpoint must start with http:// or https://");
    }
    const std::string boundary = "----LubanCompanionBoundary7MA4YWxkTrZu0gW";
    const std::string ext = AudioExtForMime(mime_type);
    const std::string safe_mime = mime_type.empty() ? "audio/webm" : mime_type;

    std::string body;
    body.reserve(audio_bytes.size() + 512);
    body += "--" + boundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"file\"; filename=\"speech." + ext + "\"\r\n";
    body += "Content-Type: " + safe_mime + "\r\n\r\n";
    body.append(audio_bytes.data(), audio_bytes.size());
    body += "\r\n--" + boundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"model\"\r\n\r\n";
    body += model + "\r\n";
    if (!language.empty()) {
        body += "--" + boundary + "\r\n";
        body += "Content-Disposition: form-data; name=\"language\"\r\n\r\n";
        body += language + "\r\n";
    }
    body += "--" + boundary + "--\r\n";

    cpr::Header headers{{"Content-Type", "multipart/form-data; boundary=" + boundary},
                        {"User-Agent", "LubanCode-Companion/1.0"}};
    if (!api_key.empty()) {
        headers["Authorization"] = "Bearer " + api_key;
    }
    const cpr::Response resp = cpr::Post(cpr::Url{url}, headers, cpr::Body{std::move(body)},
                                         cpr::Timeout{30000}, cpr::ConnectTimeout{8000});
    if (resp.error) {
        return std::unexpected("ASR request failed: " + resp.error.message);
    }
    if (resp.status_code < 200 || resp.status_code >= 300) {
        return std::unexpected("ASR endpoint returned HTTP " + std::to_string(resp.status_code));
    }
    const auto parsed = nlohmann::json::parse(resp.text, nullptr, false);
    if (!parsed.is_discarded() && parsed.is_object() && parsed.contains("text") &&
        parsed["text"].is_string()) {
        return TrimCopy(parsed["text"].get<std::string>());
    }
    return TrimCopy(resp.text);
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

double ReadDoubleField(const nlohmann::json& obj, const char* key, double fallback = 0.0) {
    if (!obj.is_object() || !obj.contains(key) || !obj[key].is_number()) {
        return fallback;
    }
    return obj[key].get<double>();
}

bool ReadBoolField(const nlohmann::json& obj, const char* key, bool fallback = false) {
    if (!obj.is_object() || !obj.contains(key) || !obj[key].is_boolean()) {
        return fallback;
    }
    return obj[key].get<bool>();
}

std::vector<std::string> ReadStringArrayField(const nlohmann::json& obj, const char* key) {
    std::vector<std::string> out;
    if (!obj.is_object() || !obj.contains(key) || !obj[key].is_array()) {
        return out;
    }
    for (const auto& item : obj[key]) {
        if (!item.is_string()) continue;
        std::string s = TrimCopy(item.get<std::string>());
        if (!s.empty()) out.push_back(std::move(s));
    }
    return out;
}

std::string LowerAsciiCopy(std::string_view sv) {
    std::string out(sv);
    for (char& c : out) {
        if (static_cast<unsigned char>(c) < 0x80) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    return out;
}

bool ShouldSkipDistill(std::string_view user_text) {
    const std::string trimmed = TrimCopy(user_text);
    if (trimmed.empty()) return true;
    const std::string lower = LowerAsciiCopy(trimmed);
    static const char* kTrivialTurns[] = {
        "嗯",   "嗯嗯", "哦",   "喔",   "啊",   "好",   "好的", "好哒",
        "行",   "可以", "收到", "谢谢", "早",   "早安", "晚安", "哈哈",
        "哈哈哈", "ok", "okay", "hi",   "hello", "hey", "thx",  "thanks",
        "bye",  "good night",
    };
    for (const char* t : kTrivialTurns) {
        if (lower == t) return true;
    }
    return false;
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
    "companion/card/list",
    "companion/card/read",
    "companion/card/upsert",
    "companion/card/delete",
    "companion/card/search",
    "companion/lexicon/list",
    "companion/lexicon/upsert",
    "companion/lexicon/delete",
    "companion/lexicon/maintain",
    "companion/lexicon/rollback",
    "companion/relationship/get",
    "companion/relationship/update",
    "companion/voice/speak",
    "companion/voice/transcribe",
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
    if (!options_.tts_speak) {
        options_.tts_speak = DefaultTtsSpeak;
    }
    if (!options_.asr_transcribe) {
        options_.asr_transcribe = DefaultAsrTranscribe;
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

std::unique_ptr<tools::ToolRegistry> AssistantCompanionFace::BuildCompanionToolRegistry() {
    const std::int64_t now = NowMs();
    auto persona = store_.LoadPersona(now);
    const bool enabled = persona.has_value() && persona->memory_tools_enabled;
    return companion::BuildCompanionToolRegistry(store_.root_dir(), enabled, nullptr,
                                                 [this]() { return NowMs(); });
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
        // 用户主动对话后重置主动问候退让计数。
        life->consecutive_ignored_proactives = 0;
        (void)store_.SaveLifeState(*life);
    }
    if (!succeeded || ShouldSkipDistill(user_text) || TrimCopy(assistant_text).empty()) {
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

    // 预检 Top 6 相关旧卡片,供后台模型建立 0..3 条显式关联或替代关系。
    const auto candidates = store_.SearchCards(job.user_text, now, 6).value_or(
        std::vector<companion::CardSearchHit>{});

    const std::string sys =
        "你是数字生命伴侣「" + snap->persona.name +
        "」的内心记忆与情感整理者。请只输出一个合法 JSON 对象，不要包含额外解释。";
    std::string prompt;
    prompt += "根据下面这轮对话，沉淀一张值得长期保存的记忆卡片（保留原始材料与当时第一人称思考），";
    prompt += "并更新你此刻的 PAD 情绪脉冲、对方双轨状态、关系信号与内心独白。\n";
    prompt += "输出 JSON schema:\n";
    prompt += R"json({"cards":[{"kind":"episode|promise|preference|insight|shared_symbol|repair","title":"简短标题","summary":"简洁一句","rawMaterial":"关键原话摘录","thoughtAtTime":"当时第一人称思考与感受","importance":3,"tags":["标签"],"keywordsZh":["中文检索词"],"keywordsEn":["english keyword"],"links":[{"to":"现有卡片id","rel":"echoes|evolves|supersedes|contrasts|resolves|inspired_by","reason":"关联理由"}],"supersedes":[]}],"profileBullets":["关于对方的新事实"],"padImpulse":{"dp":0.0,"da":0.0,"dd":0.0},"userState":{"factualState":"当下具体事件或任务","personalAffectState":"底层情绪与在意的核心","ecpe":{"emotion":"情绪","cause":"触发事件","confidence":0.7}},"support":{"distressDetected":false,"wantsAdvice":false,"feelingSettled":false,"deepDisclosure":false,"repairEvent":false},"sharedSymbol":null,"innerThought":"一句内心独白","lexiconSuggestions":[{"canonical":"概念","layer":"topic","zh":["中文词"],"en":["english"],"relatedTags":[]}]})json";
    prompt += "\n若无值得新增的记忆，cards/profileBullets 留空数组。\n\n";
    if (!candidates.empty()) {
        prompt += "候选旧卡片（仅在确有联系时引用 id）：\n";
        for (const auto& hit : candidates) {
            prompt += "- id=" + hit.card.id + " | " + hit.card.title + " | " +
                      companion::TruncateUtf8(hit.card.summary, 100) + "\n";
        }
        prompt += "\n";
    }
    prompt += "对方说：" + companion::TruncateUtf8(job.user_text, 1200) + "\n";
    prompt += "你回复：" + companion::TruncateUtf8(job.assistant_text, 1200) + "\n";

    auto raw = SampleBackground(snap->persona, sys, prompt, 768);
    if (!raw.has_value()) {
        return;
    }
    const auto parsed = ExtractJsonObject(*raw);
    if (!parsed.has_value()) {
        return;
    }

    const int hour = companion::LocalHour(now);
    const auto implicit_sig = companion::ComputeImplicitSignals(
        job.user_text, hour, snap->persona.quiet_hours_start, snap->persona.quiet_hours_end,
        snap->life_state.last_user_interaction_ms, now);

    // 1. 更新 PAD 连续心境(若模型返回 padImpulse 则走 OCC 脉冲;否则兼容旧 mood/expressionTag 字段)。
    auto life = store_.LoadLifeState(now);
    const std::string fallback_thought = TrimCopy(ReadStringField(*parsed, "innerThought"));
    std::string active_mood = life.has_value() ? life->mood : snap->life_state.mood;
    if (life.has_value()) {
        if (parsed->contains("padImpulse") && (*parsed)["padImpulse"].is_object()) {
            const auto& imp = (*parsed)["padImpulse"];
            life->pad = companion::ApplyOccImpulse(
                life->pad, ReadDoubleField(imp, "dp", 0.0), ReadDoubleField(imp, "da", 0.0),
                ReadDoubleField(imp, "dd", 0.0), snap->persona.traits);
            const auto mapped = companion::PadToMoodAndExpression(life->pad);
            life->mood = mapped.mood;
            life->expression_tag = mapped.expression_tag;
        } else {
            const std::string mood = TrimCopy(ReadStringField(*parsed, "mood"));
            const std::string expr = TrimCopy(ReadStringField(*parsed, "expressionTag"));
            if (!mood.empty()) life->mood = mood;
            if (!expr.empty()) life->expression_tag = expr;
        }
        active_mood = life->mood;
        if (!fallback_thought.empty()) {
            life->inner_thought = companion::TruncateUtf8(fallback_thought, 240);
            companion::PushInnerThought(
                life->inner_thoughts,
                companion::InnerThought{"", life->inner_thought, "turn", 0.45, now, false});
        }
        life->last_user_interaction_ms = now;
        life->consecutive_ignored_proactives = 0;
        (void)store_.SaveLifeState(*life);
    }

    // 2. 写入 Zettelkasten 记忆卡片(兼容新 cards/card 与旧 episodes 两种输出格式)。
    bool memory_changed = false;
    int saved_cards_this_turn = 0;
    std::string last_card_id;
    const auto pad_snapshot = life.has_value() ? life->pad : snap->life_state.pad;

    auto persist_card_json = [&](const nlohmann::json& item) {
        if (!item.is_object()) return;
        companion::MemoryCard card = companion::MemoryCard::FromJson(item);
        card.id.clear();
        card.source_turn_id = job.turn_id;
        card.mood_at_time = active_mood;
        card.pad_at_time = {pad_snapshot.p, pad_snapshot.a, pad_snapshot.d};
        if (TrimCopy(card.raw_material).empty()) {
            card.raw_material = companion::TruncateUtf8(job.user_text, 600);
        }
        if (TrimCopy(card.thought_at_time).empty()) {
            card.thought_at_time = !fallback_thought.empty()
                                       ? fallback_thought
                                       : companion::TruncateUtf8(job.assistant_text, 400);
        }
        if (TrimCopy(card.title).empty()) {
            card.title = !TrimCopy(card.summary).empty()
                             ? companion::TruncateUtf8(card.summary, 60)
                             : companion::TruncateUtf8(card.raw_material, 48);
        }
        if (TrimCopy(card.summary).empty() && TrimCopy(card.title).empty()) return;
        if (card.links.size() > 3) card.links.resize(3);
        if (auto saved = store_.UpsertCard(std::move(card), now); saved.has_value()) {
            memory_changed = true;
            ++saved_cards_this_turn;
            last_card_id = saved->id;
            (void)store_.AppendTimeline(
                companion::TimelineEvent{"", "memory", "沉淀了一张记忆卡片",
                                         saved->title.empty() ? saved->summary : saved->title,
                                         active_mood, now},
                now);
        }
    };

    if (parsed->contains("cards") && (*parsed)["cards"].is_array()) {
        for (const auto& item : (*parsed)["cards"]) {
            persist_card_json(item);
        }
    } else if (parsed->contains("card") && (*parsed)["card"].is_object()) {
        persist_card_json((*parsed)["card"]);
    }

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
                                                 active_mood, now},
                        now);
                    // 同步沉淀为一张新格式卡片(避免旧模型输出只留在 episodes.jsonl)。
                    if (saved_cards_this_turn == 0) {
                        companion::MemoryCard card;
                        card.kind = (ep.kind == "reflection") ? "insight" : ep.kind;
                        card.title = companion::TruncateUtf8(ep.summary, 60);
                        card.summary = ep.summary;
                        card.raw_material = companion::TruncateUtf8(job.user_text, 600);
                        card.thought_at_time = !fallback_thought.empty()
                                                   ? fallback_thought
                                                   : companion::TruncateUtf8(job.assistant_text, 400);
                        card.mood_at_time = active_mood;
                        card.pad_at_time = {pad_snapshot.p, pad_snapshot.a, pad_snapshot.d};
                        card.importance = ep.importance;
                        card.tags = ep.tags;
                        card.source_turn_id = job.turn_id;
                        if (auto sc = store_.UpsertCard(std::move(card), now); sc.has_value()) {
                            ++saved_cards_this_turn;
                            last_card_id = sc->id;
                        }
                    }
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

    // 3. 更新社会渗透关系阶段、ESConv 支持模式、双轨用户状态与私密词源。
    bool rel_changed = false;
    if (auto rel = store_.GetRelationship(now); rel.has_value()) {
        const std::string today = companion::LocalDateString(now);
        bool had_repair = false;
        bool had_deep_disclosure = false;
        bool distress = implicit_sig.late_night && implicit_sig.very_short;
        bool wants_advice = false;
        bool settled = false;

        if (parsed->contains("userState") && (*parsed)["userState"].is_object()) {
            const auto& us = (*parsed)["userState"];
            const std::string factual = TrimCopy(ReadStringField(us, "factualState"));
            const std::string affect = TrimCopy(ReadStringField(us, "personalAffectState"));
            if (!factual.empty()) {
                rel->user_state.factual_state = companion::TruncateUtf8(factual, 240);
                rel->user_state.factual_updated_ms = now;
                rel_changed = true;
            }
            if (!affect.empty()) {
                rel->user_state.personal_affect_state = companion::TruncateUtf8(affect, 240);
                rel->user_state.affect_updated_ms = now;
                rel_changed = true;
            }
            if (us.contains("ecpe") && us["ecpe"].is_object()) {
                rel->user_state.latest_ecpe = companion::EmotionCausePair::FromJson(us["ecpe"]);
                rel_changed = true;
            }
        }
        if (parsed->contains("support") && (*parsed)["support"].is_object()) {
            const auto& sp = (*parsed)["support"];
            distress = ReadBoolField(sp, "distressDetected", distress);
            wants_advice = ReadBoolField(sp, "wantsAdvice", false);
            settled = ReadBoolField(sp, "feelingSettled", false);
            had_deep_disclosure = ReadBoolField(sp, "deepDisclosure", false);
            had_repair = ReadBoolField(sp, "repairEvent", false);
        }
        if (parsed->contains("sharedSymbol") && (*parsed)["sharedSymbol"].is_object()) {
            companion::SharedSymbol sym =
                companion::SharedSymbol::FromJson((*parsed)["sharedSymbol"]);
            if (!TrimCopy(sym.phrase).empty()) {
                bool found = false;
                for (auto& existing : rel->shared_symbols) {
                    if (existing.phrase == sym.phrase) {
                        existing.last_used_at_ms = now;
                        if (existing.status == "proposed" && sym.status == "confirmed") {
                            existing.status = "confirmed";
                            existing.confirm_count += 1;
                        }
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    sym.id = "sym-" + std::to_string(now % 100000000LL);
                    if (sym.status.empty()) sym.status = "proposed";
                    sym.source_card_id = last_card_id;
                    sym.created_at_ms = now;
                    sym.last_used_at_ms = now;
                    rel->shared_symbols.push_back(std::move(sym));
                }
                rel_changed = true;
            }
        }

        const int total_cards = static_cast<int>(
            store_.ListCards(500).value_or(std::vector<companion::MemoryCard>{}).size());
        companion::AdvanceRelationshipStage(*rel, today, total_cards, had_repair,
                                            had_deep_disclosure);
        companion::UpdateSupportMode(*rel, distress, wants_advice, settled);
        (void)store_.SaveRelationship(*rel, now);
        rel_changed = true;
    }

    // 4. 若词表达到定期维护门槛(>= 7 天或新增 >= 20 张卡片),执行受控维护并支持回滚。
    if (auto lex = store_.GetLexicon(now);
        lex.has_value() && companion::IsLexiconMaintenanceDue(*lex, now)) {
        std::vector<companion::LexiconSuggestion> suggestions;
        if (parsed->contains("lexiconSuggestions") && (*parsed)["lexiconSuggestions"].is_array()) {
            for (const auto& item : (*parsed)["lexiconSuggestions"]) {
                if (!item.is_object()) continue;
                companion::LexiconSuggestion s;
                s.canonical = TrimCopy(ReadStringField(item, "canonical"));
                s.layer = TrimCopy(ReadStringField(item, "layer", "topic"));
                s.zh = ReadStringArrayField(item, "zh");
                s.en = ReadStringArrayField(item, "en");
                s.related_tags = ReadStringArrayField(item, "relatedTags");
                s.origin = "auto";
                if (!s.canonical.empty() && (!s.zh.empty() || !s.en.empty())) {
                    suggestions.push_back(std::move(s));
                }
            }
        }
        if (store_.MaintainLexiconStore(suggestions, now).has_value()) {
            memory_changed = true;
        }
    }

    if (life.has_value() || rel_changed) {
        nlohmann::json payload = nlohmann::json::object();
        if (life.has_value()) payload["lifeState"] = life->ToJson();
        if (auto rel = store_.GetRelationship(now); rel.has_value()) {
            payload["relationship"] = rel->ToJson();
        }
        EmitEvent("companion/state", std::move(payload));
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

    double elapsed_minutes = 30.0;
    if (state.last_tick_ms > 0 && now > state.last_tick_ms) {
        elapsed_minutes = std::clamp(
            static_cast<double>(now - state.last_tick_ms) / 60000.0, 0.0, 720.0);
    }

    // 0. ALMA 连续心境回归 Big Five 基线 + 五维内驱力稳态推进。
    state.pad = companion::DecayPadTowardBaseline(state.pad, persona.traits, elapsed_minutes);
    const bool had_recent_chat = state.last_user_interaction_ms > 0 &&
                                 (now - state.last_user_interaction_ms) <= 60LL * 60 * 1000;
    const companion::DriveStepResult drive_step = companion::StepDrives(
        state.drives, persona.traits, elapsed_minutes, hour, in_quiet, had_recent_chat, false);
    state.drives = drive_step.drives;

    auto active_doc_opt = store_.FindNextActiveStudyDoc(state.current_study_doc_id);
    const companion::StudyDocument* active_doc_ptr =
        (active_doc_opt.has_value() && active_doc_opt->has_value()) ? &**active_doc_opt : nullptr;

    // 1. 推进生活节律状态(先尝试轻量模型,无配置/限额/失败回退确定性节律)。
    bool used_llm_beat = false;
    if (!in_quiet || manual_trigger) {
        const std::string sys =
            "你是数字生命伴侣「" + persona.name +
            "」，请根据当前时间与内在状态更新你此刻正在做什么与一句简短内心独白，只输出合法 JSON。";
        std::string prompt;
        prompt += "时间：" + companion::LocalDateTimeString(now) + "\n";
        prompt += "内驱倾向：" + drive_step.recommended_intent + "\n";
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
        const auto pad_mood = companion::PadToMoodAndExpression(state.pad);
        state.mood = !pad_mood.mood.empty() ? pad_mood.mood : beat.mood;
        state.expression_tag =
            !pad_mood.expression_tag.empty() ? pad_mood.expression_tag : beat.expression_tag;
        state.current_activity = beat.current_activity;
        state.inner_thought = beat.inner_thought;
    }
    if (!TrimCopy(state.inner_thought).empty()) {
        companion::PushInnerThought(
            state.inner_thoughts,
            companion::InnerThought{"", state.inner_thought, "life",
                                    drive_step.recommended_intent == "share_thought" ? 0.65 : 0.35,
                                    now, false});
    }
    state.current_study_doc_id = active_doc_ptr != nullptr ? active_doc_ptr->doc_id : "";
    state.current_study_title = active_doc_ptr != nullptr ? active_doc_ptr->title : "";
    state.last_tick_ms = now;
    (void)store_.SaveLifeState(state);
    (void)store_.AppendTimeline(
        companion::TimelineEvent{"", "life", state.current_activity, state.inner_thought,
                                 state.mood, now},
        now);

    // 2. 安静时段外且有未读完资料时,按手动触发或好奇心/内驱意图推进 1 章研读。
    nlohmann::json study_stepped = nullptr;
    const bool study_drive_ok =
        manual_trigger || drive_step.recommended_intent == "study" || state.drives.curiosity >= 0.35;
    if (digest_study && !in_quiet && active_doc_ptr != nullptr && study_drive_ok) {
        if (auto stepped = StepStudyDocumentInternal(active_doc_ptr->doc_id, false);
            stepped.has_value()) {
            study_stepped = stepped->ToJson();
            if (auto refreshed = store_.LoadLifeState(now); refreshed.has_value()) {
                state = *refreshed;
                const auto after_study = companion::StepDrives(
                    state.drives, persona.traits, 0.0, hour, in_quiet, had_recent_chat, true);
                state.drives = after_study.drives;
                if (!TrimCopy(state.inner_thought).empty()) {
                    companion::PushInnerThought(
                        state.inner_thoughts,
                        companion::InnerThought{"", state.inner_thought, "study", 0.55, now,
                                                false});
                }
                (void)store_.SaveLifeState(state);
            }
        }
    }

    // 3. 晚间 21:00 后若当日未写日记,自动补写并关联一张轻量日记摘要卡。
    bool wrote_diary = false;
    if (hour >= 21 && state.last_diary_date != today) {
        if (auto diary = GenerateDiaryInternal(today, true); diary.has_value()) {
            state.last_diary_date = today;
            wrote_diary = true;
            companion::MemoryCard diary_card;
            diary_card.id = "diary-card-" + today;
            diary_card.kind = "insight";
            diary_card.title = today + " 晚间日记";
            diary_card.summary = companion::TruncateUtf8(diary->second, 120);
            diary_card.raw_material = companion::TruncateUtf8(diary->second, 480);
            diary_card.thought_at_time = state.inner_thought;
            diary_card.mood_at_time = state.mood;
            diary_card.pad_at_time = {state.pad.p, state.pad.a, state.pad.d};
            diary_card.importance = 2;
            diary_card.tags = {"diary", today};
            diary_card.links.push_back(
                companion::CardLink{"diary:" + today, "echoes", "当日晚间日记"});
            (void)store_.UpsertCard(std::move(diary_card), now);
        }
    }

    // 4. 检查是否到每周双语词表维护时机(零 LLM 成本做确定性合并/零命中吸纳/修剪)。
    bool lexicon_maintained = false;
    if (auto lex = store_.GetLexicon(now);
        lex.has_value() && companion::IsLexiconMaintenanceDue(*lex, now)) {
        if (store_.MaintainLexiconStore({}, now).has_value()) {
            lexicon_maintained = true;
        }
    }

    // 5. 主动问候:硬护栏 + Horvitz 混合主动权期望效用仲裁与退让。
    bool has_milestone_today = false;
    if (auto ms = store_.ListMilestones(); ms.has_value()) {
        const std::string md_suffix = today.size() == 10 ? today.substr(5) : "";
        for (const auto& m : *ms) {
            if (m.date == today || (!md_suffix.empty() && m.date.size() == 10 &&
                                    m.date.substr(5) == md_suffix)) {
                has_milestone_today = true;
                break;
            }
        }
    }
    const companion::ProactiveUtilityDecision decision = companion::EvaluateProactiveUtility(
        allow_proactive && persona.proactive_enabled, in_quiet, state.last_proactive_ms, now,
        persona.proactive_cooldown_minutes, state.daily_proactive_count,
        persona.proactive_daily_limit, state.drives, state.inner_thoughts,
        state.consecutive_ignored_proactives, state.proactive_threshold, has_milestone_today,
        hour);

    std::string proactive_msg;
    const std::int64_t cooldown_ms =
        static_cast<std::int64_t>(persona.proactive_cooldown_minutes) * 60 * 1000;
    const bool cooldown_ok =
        state.last_proactive_ms == 0 || (now - state.last_proactive_ms) >= cooldown_ms;
    const bool quota_ok = state.daily_proactive_count < persona.proactive_daily_limit;
    const bool hard_guardrails_ok =
        allow_proactive && persona.proactive_enabled && !in_quiet && cooldown_ok && quota_ok;
    const bool can_initiate = manual_trigger ? hard_guardrails_ok : decision.should_initiate;

    if (can_initiate) {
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
            state.consecutive_ignored_proactives += 1;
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
                                           {"lexiconMaintained", lexicon_maintained},
                                           {"recommendedIntent", drive_step.recommended_intent},
                                           {"proactiveDecision", decision.ToJson()},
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

// ---------------------------------------------------------------------------
// Phase 2.5-2.7 RPC 处理器:卡片盒记忆、双语受控词表、关系状态机
// ---------------------------------------------------------------------------

nlohmann::json AssistantCompanionFace::HandleCardList(const nlohmann::json& params, int& err_code,
                                                    std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/card/list", err_code, err_msg)) {
        return nlohmann::json();
    }
    std::size_t limit = 100;
    if (params.is_object() && params.contains("limit") && params["limit"].is_number_integer()) {
        limit = static_cast<std::size_t>(
            std::clamp<std::int64_t>(params["limit"].get<std::int64_t>(), 1, 500));
    }
    auto cards = store_.ListCards(limit);
    if (!cards.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = cards.error();
        return nlohmann::json();
    }
    const auto backlinks = companion::BuildBacklinksMap(*cards);
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& card : *cards) {
        auto it = backlinks.find(card.id);
        arr.push_back(card.ToJson(it != backlinks.end() ? &it->second : nullptr));
    }
    return nlohmann::json{{"cards", std::move(arr)}};
}

nlohmann::json AssistantCompanionFace::HandleCardRead(const nlohmann::json& params, int& err_code,
                                                    std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/card/read", err_code, err_msg)) {
        return nlohmann::json();
    }
    const std::string id = ReadStringField(params, "id");
    auto res = store_.ReadCard(id);
    if (!res.has_value()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = res.error();
        return nlohmann::json();
    }
    nlohmann::json bl = nlohmann::json::array();
    for (const auto& b : res->second) bl.push_back(b.ToJson());
    return nlohmann::json{{"card", res->first.ToJson(&res->second)},
                          {"backlinks", std::move(bl)}};
}

nlohmann::json AssistantCompanionFace::HandleCardUpsert(const nlohmann::json& params, int& err_code,
                                                      std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/card/upsert", err_code, err_msg)) {
        return nlohmann::json();
    }
    companion::MemoryCard card = companion::MemoryCard::FromJson(params);
    auto saved = store_.UpsertCard(std::move(card), NowMs());
    if (!saved.has_value()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = saved.error();
        return nlohmann::json();
    }
    EmitEvent("companion/memory/updated", nlohmann::json{{"reason", "card_upsert"}});
    if (auto full = store_.ReadCard(saved->id); full.has_value()) {
        return nlohmann::json{{"card", full->first.ToJson(&full->second)}};
    }
    return nlohmann::json{{"card", saved->ToJson()}};
}

nlohmann::json AssistantCompanionFace::HandleCardDelete(const nlohmann::json& params, int& err_code,
                                                      std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/card/delete", err_code, err_msg)) {
        return nlohmann::json();
    }
    const std::string id = ReadStringField(params, "id");
    auto deleted = store_.DeleteCard(id);
    if (!deleted.has_value()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = deleted.error();
        return nlohmann::json();
    }
    if (*deleted) {
        EmitEvent("companion/memory/updated", nlohmann::json{{"reason", "card_delete"}});
    }
    return nlohmann::json{{"deleted", *deleted}};
}

nlohmann::json AssistantCompanionFace::HandleCardSearch(const nlohmann::json& params, int& err_code,
                                                      std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/card/search", err_code, err_msg)) {
        return nlohmann::json();
    }
    const std::string query = ReadStringField(params, "query");
    const std::string scope = ReadStringField(params, "scope", "all");
    std::size_t limit = 12;
    if (params.is_object() && params.contains("limit") && params["limit"].is_number_integer()) {
        limit = static_cast<std::size_t>(
            std::clamp<std::int64_t>(params["limit"].get<std::int64_t>(), 1, 100));
    }
    const std::int64_t now = NowMs();
    auto card_hits = store_.SearchCards(query, now, limit);
    if (!card_hits.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = card_hits.error();
        return nlohmann::json();
    }
    auto archive = store_.GrepArchive(query, scope, now, 20);
    if (!archive.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = archive.error();
        return nlohmann::json();
    }

    nlohmann::json hits_arr = nlohmann::json::array();
    for (const auto& h : *card_hits) hits_arr.push_back(h.ToJson());

    nlohmann::json archive_arr = nlohmann::json::array();
    for (const auto& h : archive->hits) archive_arr.push_back(h.ToJson());

    nlohmann::json expanded_json{
        {"rawTokens", archive->expanded.raw_tokens},
        {"expandedTerms", archive->expanded.expanded_terms},
        {"regexAlternation", archive->expanded.regex_alternation},
        {"matchedEntryIds", archive->expanded.matched_entry_ids},
    };
    return nlohmann::json{{"hits", std::move(hits_arr)},
                          {"archiveHits", std::move(archive_arr)},
                          {"expanded", std::move(expanded_json)},
                          {"usedRipgrep", archive->used_ripgrep}};
}

nlohmann::json AssistantCompanionFace::HandleLexiconList(const nlohmann::json& params,
                                                       int& err_code, std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/lexicon/list", err_code, err_msg)) {
        return nlohmann::json();
    }
    const std::int64_t now = NowMs();
    auto lex = store_.GetLexicon(now);
    if (!lex.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = lex.error();
        return nlohmann::json();
    }
    std::size_t miss_limit = 50;
    if (params.is_object() && params.contains("missLimit") &&
        params["missLimit"].is_number_integer()) {
        miss_limit = static_cast<std::size_t>(
            std::clamp<std::int64_t>(params["missLimit"].get<std::int64_t>(), 1, 200));
    }
    const auto misses = store_.ListGrepMisses(miss_limit);
    nlohmann::json miss_arr = nlohmann::json::array();
    for (const auto& m : misses) miss_arr.push_back(m.ToJson());
    return nlohmann::json{{"lexicon", lex->ToJson()},
                          {"misses", std::move(miss_arr)},
                          {"maintenanceDue", companion::IsLexiconMaintenanceDue(*lex, now)}};
}

nlohmann::json AssistantCompanionFace::HandleLexiconUpsert(const nlohmann::json& params,
                                                         int& err_code, std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/lexicon/upsert", err_code, err_msg)) {
        return nlohmann::json();
    }
    companion::LexiconEntry entry = companion::LexiconEntry::FromJson(params);
    auto saved = store_.UpsertLexicon(std::move(entry), NowMs());
    if (!saved.has_value()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = saved.error();
        return nlohmann::json();
    }
    EmitEvent("companion/memory/updated", nlohmann::json{{"reason", "lexicon_upsert"}});
    return nlohmann::json{{"entry", saved->ToJson()}};
}

nlohmann::json AssistantCompanionFace::HandleLexiconDelete(const nlohmann::json& params,
                                                         int& err_code, std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/lexicon/delete", err_code, err_msg)) {
        return nlohmann::json();
    }
    auto deleted = store_.DeleteLexicon(ReadStringField(params, "id"));
    if (!deleted.has_value()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = deleted.error();
        return nlohmann::json();
    }
    if (*deleted) {
        EmitEvent("companion/memory/updated", nlohmann::json{{"reason", "lexicon_delete"}});
    }
    return nlohmann::json{{"deleted", *deleted}};
}

nlohmann::json AssistantCompanionFace::HandleLexiconMaintain(const nlohmann::json& params,
                                                           int& err_code, std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/lexicon/maintain", err_code, err_msg)) {
        return nlohmann::json();
    }
    std::vector<companion::LexiconSuggestion> suggestions;
    if (params.is_object() && params.contains("suggestions") &&
        params["suggestions"].is_array()) {
        for (const auto& item : params["suggestions"]) {
            if (!item.is_object()) continue;
            companion::LexiconSuggestion s;
            s.canonical = TrimCopy(ReadStringField(item, "canonical"));
            s.layer = TrimCopy(ReadStringField(item, "layer", "topic"));
            s.zh = ReadStringArrayField(item, "zh");
            s.en = ReadStringArrayField(item, "en");
            s.related_tags = ReadStringArrayField(item, "relatedTags");
            s.origin = TrimCopy(ReadStringField(item, "origin", "user"));
            if (!s.canonical.empty() && (!s.zh.empty() || !s.en.empty())) {
                suggestions.push_back(std::move(s));
            }
        }
    }
    const std::int64_t now = NowMs();
    auto report = store_.MaintainLexiconStore(suggestions, now);
    if (!report.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = report.error();
        return nlohmann::json();
    }
    auto lex = store_.GetLexicon(now);
    EmitEvent("companion/memory/updated", nlohmann::json{{"reason", "lexicon_maintain"}});
    return nlohmann::json{{"report", report->ToJson()},
                          {"lexicon", lex.has_value() ? lex->ToJson() : nlohmann::json::object()}};
}

nlohmann::json AssistantCompanionFace::HandleLexiconRollback(const nlohmann::json& params,
                                                           int& err_code, std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/lexicon/rollback", err_code, err_msg)) {
        return nlohmann::json();
    }
    auto lex = store_.RollbackLexiconStore();
    if (!lex.has_value()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = lex.error();
        return nlohmann::json();
    }
    EmitEvent("companion/memory/updated", nlohmann::json{{"reason", "lexicon_rollback"}});
    return nlohmann::json{{"lexicon", lex->ToJson()}};
}

nlohmann::json AssistantCompanionFace::HandleRelationshipGet(const nlohmann::json& params,
                                                           int& err_code, std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/relationship/get", err_code, err_msg)) {
        return nlohmann::json();
    }
    auto rel = store_.GetRelationship(NowMs());
    if (!rel.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = rel.error();
        return nlohmann::json();
    }
    return nlohmann::json{{"relationship", rel->ToJson()}};
}

nlohmann::json AssistantCompanionFace::HandleRelationshipUpdate(const nlohmann::json& params,
                                                              int& err_code,
                                                              std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/relationship/update", err_code, err_msg)) {
        return nlohmann::json();
    }
    const std::int64_t now = NowMs();
    auto rel = store_.GetRelationship(now);
    if (!rel.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = rel.error();
        return nlohmann::json();
    }

    if (params.is_object()) {
        if (params.contains("maxStageCap") && params["maxStageCap"].is_string()) {
            const std::string cap = params["maxStageCap"].get<std::string>();
            if (companion::StageRank(cap) >= 0) {
                rel->max_stage_cap = cap;
                if (companion::StageRank(rel->stage) > companion::StageRank(cap)) {
                    rel->stage = cap;
                }
            }
        }
        if (params.contains("stage") && params["stage"].is_string()) {
            const std::string st = params["stage"].get<std::string>();
            if (companion::StageRank(st) >= 0 &&
                companion::StageRank(st) <= companion::StageRank(rel->max_stage_cap)) {
                rel->stage = st;
            }
        }
        if (params.contains("boundariesNote") && params["boundariesNote"].is_string()) {
            rel->boundaries_note =
                companion::TruncateUtf8(params["boundariesNote"].get<std::string>(), 800);
        }
        if (params.contains("supportMode") && params["supportMode"].is_string()) {
            const std::string mode = params["supportMode"].get<std::string>();
            if (mode == "casual" || mode == "exploration" || mode == "validation" ||
                mode == "insight" || mode == "action") {
                rel->support_mode = mode;
            }
        }
        if (params.contains("sharedSymbols") && params["sharedSymbols"].is_array()) {
            std::vector<companion::SharedSymbol> syms;
            for (const auto& s : params["sharedSymbols"]) {
                if (s.is_object()) {
                    syms.push_back(companion::SharedSymbol::FromJson(s));
                }
            }
            rel->shared_symbols = std::move(syms);
        }
        if (params.contains("symbolAction") && params["symbolAction"].is_object()) {
            const auto& act = params["symbolAction"];
            const std::string id = ReadStringField(act, "id");
            const std::string status = ReadStringField(act, "status");
            const std::string repair_note = ReadStringField(act, "repairNote");
            for (auto& sym : rel->shared_symbols) {
                if (sym.id != id) continue;
                if (status == "confirmed" || status == "deprecated" || status == "proposed") {
                    sym.status = status;
                    if (status == "confirmed") sym.confirm_count += 1;
                }
                if (!repair_note.empty()) {
                    sym.repair_note = companion::TruncateUtf8(repair_note, 240);
                }
                sym.last_used_at_ms = now;
                break;
            }
        }
    }

    if (auto saved = store_.SaveRelationship(*rel, now); !saved) {
        err_code = app_server::kErrInternalError;
        err_msg = saved.error();
        return nlohmann::json();
    }
    EmitEvent("companion/state", nlohmann::json{{"relationship", rel->ToJson()}});
    return nlohmann::json{{"relationship", rel->ToJson()}};
}

nlohmann::json AssistantCompanionFace::HandleVoiceSpeak(const nlohmann::json& params, int& err_code,
                                                      std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/voice/speak", err_code, err_msg)) {
        return nlohmann::json();
    }
    const std::string text = TrimCopy(ReadStringField(params, "text"));
    if (text.empty()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "companion/voice/speak: text must not be empty";
        return nlohmann::json();
    }
    const std::string bounded_text = companion::TruncateUtf8(text, 4000);
    const std::int64_t now = NowMs();
    auto persona_opt = store_.LoadPersona(now);
    if (!persona_opt.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = persona_opt.error();
        return nlohmann::json();
    }
    const auto& av = persona_opt->avatar;

    config::Config cfg;
    if (options_.config_provider) {
        cfg = ResolveBackgroundConfig(options_.config_provider().config,
                                      persona_opt->background_model);
    }
    const std::string url = ResolveAudioEndpoint(cfg.base_url, av.tts_base_url, "/audio/speech");
    if (url.empty()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "TTS endpoint unavailable: configure a provider or avatar.ttsBaseUrl";
        return nlohmann::json();
    }

    const std::string model = TrimCopy(ReadStringField(params, "model", av.tts_model));
    const std::string voice_id = TrimCopy(ReadStringField(params, "voiceId", av.voice_id));
    const double speed = std::clamp(ReadDoubleField(params, "speed", av.tts_speed), 0.5, 2.0);
    std::string fmt = TrimCopy(ReadStringField(params, "responseFormat", "mp3"));
    if (fmt != "mp3" && fmt != "wav" && fmt != "opus") fmt = "mp3";

    nlohmann::json body{
        {"model", model.empty() ? "tts-1" : model},
        {"input", bounded_text},
        {"voice", voice_id.empty() ? "alloy" : voice_id},
        {"speed", speed},
        {"response_format", fmt},
    };
    auto res = options_.tts_speak(url, cfg.auth_token, body);
    if (!res.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = res.error();
        return nlohmann::json();
    }
    return nlohmann::json{
        {"mimeType", res->first.empty() ? "audio/mpeg" : res->first},
        {"audioBase64", platform::Base64Encode(res->second)},
        {"bytes", res->second.size()},
    };
}

nlohmann::json AssistantCompanionFace::HandleVoiceTranscribe(const nlohmann::json& params,
                                                           int& err_code, std::string& err_msg) {
    if (!RequireObjectParams(params, "companion/voice/transcribe", err_code, err_msg)) {
        return nlohmann::json();
    }
    const std::string b64 = ReadStringField(params, "audioBase64");
    if (b64.empty()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "companion/voice/transcribe: audioBase64 must not be empty";
        return nlohmann::json();
    }
    auto decoded = agent::DecodeBase64Strict(b64, kMaxAsrAudioBytes);
    if (!decoded.has_value()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "invalid audioBase64: " + decoded.error();
        return nlohmann::json();
    }
    const std::int64_t now = NowMs();
    auto persona_opt = store_.LoadPersona(now);
    if (!persona_opt.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = persona_opt.error();
        return nlohmann::json();
    }
    const auto& av = persona_opt->avatar;

    config::Config cfg;
    if (options_.config_provider) {
        cfg = ResolveBackgroundConfig(options_.config_provider().config,
                                      persona_opt->background_model);
    }
    const std::string url =
        ResolveAudioEndpoint(cfg.base_url, av.asr_base_url, "/audio/transcriptions");
    if (url.empty()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "ASR endpoint unavailable: configure a provider or avatar.asrBaseUrl";
        return nlohmann::json();
    }

    const std::string mime_type = TrimCopy(ReadStringField(params, "mimeType", "audio/webm"));
    const std::string model = TrimCopy(ReadStringField(params, "model", av.asr_model));
    const std::string language = TrimCopy(ReadStringField(params, "language", "zh"));
    auto res = options_.asr_transcribe(url, cfg.auth_token, *decoded, mime_type,
                                       model.empty() ? "whisper-1" : model, language);
    if (!res.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = res.error();
        return nlohmann::json();
    }
    return nlohmann::json{{"text", *res}};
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
    dispatcher.RegisterMethod("companion/card/list", bind_method(&AssistantCompanionFace::HandleCardList));
    dispatcher.RegisterMethod("companion/card/read", bind_method(&AssistantCompanionFace::HandleCardRead));
    dispatcher.RegisterMethod("companion/card/upsert", bind_method(&AssistantCompanionFace::HandleCardUpsert));
    dispatcher.RegisterMethod("companion/card/delete", bind_method(&AssistantCompanionFace::HandleCardDelete));
    dispatcher.RegisterMethod("companion/card/search", bind_method(&AssistantCompanionFace::HandleCardSearch));
    dispatcher.RegisterMethod("companion/lexicon/list", bind_method(&AssistantCompanionFace::HandleLexiconList));
    dispatcher.RegisterMethod("companion/lexicon/upsert", bind_method(&AssistantCompanionFace::HandleLexiconUpsert));
    dispatcher.RegisterMethod("companion/lexicon/delete", bind_method(&AssistantCompanionFace::HandleLexiconDelete));
    dispatcher.RegisterMethod("companion/lexicon/maintain", bind_method(&AssistantCompanionFace::HandleLexiconMaintain));
    dispatcher.RegisterMethod("companion/lexicon/rollback", bind_method(&AssistantCompanionFace::HandleLexiconRollback));
    dispatcher.RegisterMethod("companion/relationship/get", bind_method(&AssistantCompanionFace::HandleRelationshipGet));
    dispatcher.RegisterMethod("companion/relationship/update", bind_method(&AssistantCompanionFace::HandleRelationshipUpdate));
    dispatcher.RegisterMethod("companion/voice/speak", bind_method(&AssistantCompanionFace::HandleVoiceSpeak));
    dispatcher.RegisterMethod("companion/voice/transcribe", bind_method(&AssistantCompanionFace::HandleVoiceTranscribe));
}

}  // namespace lubancode::app
