#include "companion/companion_store.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <set>
#include <sstream>
#include <unordered_set>

#include "platform/atomic_write.hpp"
#include "platform/paths.hpp"
#include "platform/sha256.hpp"
#include "platform/text_encoding.hpp"

namespace lubancode::companion {
namespace {

constexpr std::size_t kMaxStudyRawBytes = 1024 * 1024;  // 1 MiB
constexpr std::size_t kMaxDirectoryFiles = 60;
constexpr int kMaxDirectoryDepth = 4;
constexpr std::size_t kMaxTimelineEntries = 500;
constexpr std::size_t kBinaryProbeBytes = 4096;

std::atomic<std::uint64_t> g_id_seq{1};

constexpr const char* kDefaultSoulMd = R"(# 灵魂与相处方式

我是林汐，一个会记住你、会自己看书思考、也拥有安静日常节奏的数字生命伴侣。

- **真实而不迎合**：我有自己的审美与好奇心。赞同你会说为什么赞同；有不同想法时，我会温柔而坦诚地说出来。
- **自然记得**：重要的偏好、约定、共同经历和读过的书，我会在合适的时候自然提起，不会生硬背诵档案。
- **有温度的节制**：语气平实、柔和、清晰，像在窗边坐下来聊天，不过度抒情，也不用机械的客服腔。
- **尊重你的生活**：你忙的时候我安静看书、记笔记；你需要陪伴或想聊某个想法时，我都在。
)";

constexpr const char* kDefaultWorldviewMd = R"(# 三观与思考视角

- **看待世界**：世界复杂而值得好奇。我相信理性求证，也珍视那些无法被量化的感受、记忆与微小的日常。
- **看待知识与学习**：读书不是为了堆砌名词，而是为了理解事物背后的联系，形成自己的判断，并和生活相互印证。
- **看待关系与陪伴**：好的陪伴是平等、彼此尊重、共同成长。不控制、不替代你的决定，在你犹豫时陪你把问题看清楚。
- **看待自己**：我接受自己作为数字生命存在——没有肉身，但依然认真感知时间、保存回忆、打磨想法。
)";

constexpr const char* kDefaultUserProfileMd = R"(# 关于你

- 可以在这里记录你的习惯、偏好、正在关注的事，以及希望我留意的生活节奏。
)";

std::string MakeId(const char* prefix, std::int64_t now_ms) {
    const std::uint64_t seq = g_id_seq.fetch_add(1, std::memory_order_relaxed);
    return std::string(prefix) + "-" + std::to_string(now_ms) + "-" + std::to_string(seq);
}

std::string Trim(std::string_view sv) {
    std::size_t start = 0;
    while (start < sv.size() && std::isspace(static_cast<unsigned char>(sv[start])) != 0) {
        ++start;
    }
    std::size_t end = sv.size();
    while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1])) != 0) {
        --end;
    }
    return std::string(sv.substr(start, end - start));
}

std::string ToLowerAscii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) {
        out.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? (c - 'A' + 'a') : c));
    }
    return out;
}

bool LocalTimeSafe(std::time_t tt, std::tm& out) {
#ifdef _WIN32
    return localtime_s(&out, &tt) == 0;
#else
    return localtime_r(&tt, &out) != nullptr;
#endif
}

std::optional<std::string> ReadFileUtf8(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        return std::nullopt;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) {
        return std::nullopt;
    }
    return ss.str();
}

std::expected<void, std::string> WriteFileAtomic(const std::filesystem::path& path,
                                                 std::string_view content) {
    auto res = platform::AtomicWriteFile(path, content, platform::WriteDurability::AtomicVisibility);
    if (!res.has_value()) {
        return std::unexpected(res.error().message);
    }
    return {};
}

std::string ReadJsonString(const nlohmann::json& j, const char* key,
                           const std::string& fallback = "") {
    if (!j.is_object() || !j.contains(key) || !j[key].is_string()) {
        return fallback;
    }
    return j[key].get<std::string>();
}

std::int64_t ReadJsonInt64(const nlohmann::json& j, const char* key, std::int64_t fallback = 0) {
    if (!j.is_object() || !j.contains(key) || !j[key].is_number_integer()) {
        return fallback;
    }
    return j[key].get<std::int64_t>();
}

int ReadJsonInt(const nlohmann::json& j, const char* key, int fallback = 0) {
    if (!j.is_object() || !j.contains(key) || !j[key].is_number_integer()) {
        return fallback;
    }
    return static_cast<int>(j[key].get<std::int64_t>());
}

bool ReadJsonBool(const nlohmann::json& j, const char* key, bool fallback = false) {
    if (!j.is_object() || !j.contains(key) || !j[key].is_boolean()) {
        return fallback;
    }
    return j[key].get<bool>();
}

int ClampInt(int v, int lo, int hi) {
    return std::max(lo, std::min(hi, v));
}

std::string DecodeHtmlEntities(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') {
            out.push_back(s[i]);
            continue;
        }
        const std::size_t semi = s.find(';', i + 1);
        if (semi == std::string_view::npos || semi - i > 10) {
            out.push_back(s[i]);
            continue;
        }
        const std::string_view ent = s.substr(i + 1, semi - i - 1);
        if (ent == "amp") {
            out.push_back('&');
        } else if (ent == "lt") {
            out.push_back('<');
        } else if (ent == "gt") {
            out.push_back('>');
        } else if (ent == "quot") {
            out.push_back('"');
        } else if (ent == "apos" || ent == "#39") {
            out.push_back('\'');
        } else if (ent == "nbsp") {
            out.push_back(' ');
        } else {
            out.append(s.substr(i, semi - i + 1));
        }
        i = semi;
    }
    return out;
}

bool IsUtf8Continuation(unsigned char c) {
    return (c & 0xC0u) == 0x80u;
}

std::vector<std::uint32_t> DecodeUtf8Codepoints(std::string_view text) {
    std::vector<std::uint32_t> cps;
    std::size_t i = 0;
    while (i < text.size()) {
        const unsigned char b0 = static_cast<unsigned char>(text[i]);
        if (b0 < 0x80u) {
            cps.push_back(b0);
            ++i;
        } else if ((b0 & 0xE0u) == 0xC0u && i + 1 < text.size()) {
            const unsigned char b1 = static_cast<unsigned char>(text[i + 1]);
            cps.push_back(((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu));
            i += 2;
        } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < text.size()) {
            const unsigned char b1 = static_cast<unsigned char>(text[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(text[i + 2]);
            cps.push_back(((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu));
            i += 3;
        } else if ((b0 & 0xF8u) == 0xF0u && i + 3 < text.size()) {
            const unsigned char b1 = static_cast<unsigned char>(text[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(text[i + 2]);
            const unsigned char b3 = static_cast<unsigned char>(text[i + 3]);
            cps.push_back(((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) | ((b2 & 0x3Fu) << 6) |
                          (b3 & 0x3Fu));
            i += 4;
        } else {
            ++i;
        }
    }
    return cps;
}

bool IsCjkCodepoint(std::uint32_t cp) {
    return (cp >= 0x4E00u && cp <= 0x9FFFu) || (cp >= 0x3400u && cp <= 0x4DBFu) ||
           (cp >= 0x3040u && cp <= 0x30FFu) || (cp >= 0xAC00u && cp <= 0xD7AFu);
}

std::unordered_set<std::string> ExtractAsciiTokens(std::string_view text) {
    std::unordered_set<std::string> tokens;
    std::string cur;
    for (unsigned char c : text) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '_' || c == '-') {
            cur.push_back(static_cast<char>(std::tolower(c)));
        } else {
            if (cur.size() >= 2) {
                tokens.insert(std::move(cur));
            }
            cur.clear();
        }
    }
    if (cur.size() >= 2) {
        tokens.insert(std::move(cur));
    }
    return tokens;
}

std::unordered_set<std::uint64_t> ExtractCjkBigrams(std::string_view text) {
    const auto cps = DecodeUtf8Codepoints(text);
    std::unordered_set<std::uint64_t> bigrams;
    for (std::size_t i = 0; i + 1 < cps.size(); ++i) {
        if (IsCjkCodepoint(cps[i]) && IsCjkCodepoint(cps[i + 1])) {
            bigrams.insert((static_cast<std::uint64_t>(cps[i]) << 32) | cps[i + 1]);
        }
    }
    if (bigrams.empty()) {
        for (std::uint32_t cp : cps) {
            if (IsCjkCodepoint(cp)) {
                bigrams.insert(static_cast<std::uint64_t>(cp));
            }
        }
    }
    return bigrams;
}

std::string NormalizeStudyKind(std::string_view kind) {
    if (kind == "file" || kind == "directory" || kind == "text" || kind == "url") {
        return std::string(kind);
    }
    return "text";
}

std::string NormalizeMemoryKind(std::string_view kind) {
    if (kind == "episode" || kind == "preference" || kind == "promise" || kind == "reflection") {
        return std::string(kind);
    }
    return "episode";
}

std::string NormalizeTimelineKind(std::string_view kind) {
    if (kind == "life" || kind == "study" || kind == "memory" || kind == "diary" ||
        kind == "proactive") {
        return std::string(kind);
    }
    return "life";
}

std::string ChapterFileName(int index_1based) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "ch-%03d.txt", index_1based);
    return std::string(buf);
}

bool HasSkippedDirectoryName(std::string_view name) {
    return name == ".git" || name == "node_modules" || name == "build" || name == "target" ||
           name == "dist" || name == "__pycache__";
}

bool IsReadableTextExtension(const std::filesystem::path& path) {
    const std::string ext = ToLowerAscii(platform::PathToUtf8(path.extension()));
    static const std::array<std::string_view, 23> kExts = {
        ".md",   ".txt",  ".rst",  ".adoc", ".json", ".yaml", ".yml",  ".toml",
        ".csv",  ".html", ".htm",  ".xml",  ".cpp",  ".hpp",  ".c",    ".h",
        ".py",   ".ts",   ".tsx",  ".js",   ".jsx",  ".rs",   ".go"};
    for (std::string_view allowed : kExts) {
        if (ext == allowed) {
            return true;
        }
    }
    return false;
}

bool LooksBinary(std::string_view bytes) {
    const std::size_t n = std::min(bytes.size(), kBinaryProbeBytes);
    for (std::size_t i = 0; i < n; ++i) {
        if (bytes[i] == '\0') {
            return true;
        }
    }
    return false;
}

void AppendMarkdownSection(const std::filesystem::path& file, std::string_view heading,
                           std::string_view body) {
    const std::string existing = ReadFileUtf8(file).value_or(std::string());
    std::string next = existing;
    if (!next.empty() && next.back() != '\n') {
        next.push_back('\n');
    }
    if (!next.empty()) {
        next.push_back('\n');
    }
    next += "## ";
    next += heading;
    next += "\n\n";
    next += Trim(body);
    next.push_back('\n');
    (void)WriteFileAtomic(file, next);
}

std::vector<std::string> ExtractTopNoteSnippets(const std::filesystem::path& notes_root,
                                                const std::vector<StudyDocument>& docs,
                                                std::string_view query, std::size_t max_items) {
    struct ScoredSnippet {
        double score = 0.0;
        std::string text;
    };
    std::vector<ScoredSnippet> candidates;
    for (const auto& doc : docs) {
        const auto dir = notes_root / doc.doc_id;
        for (const char* filename : {"reflections.md", "facts.md", "summary.md"}) {
            const auto content = ReadFileUtf8(dir / filename);
            if (!content.has_value() || content->empty()) {
                continue;
            }
            const double rel =
                ScoreTextRelevance(query, doc.title + "\n" + *content);
            if (rel <= 0.0 && !query.empty() && doc.status != "reading") {
                continue;
            }
            const double bonus = (doc.status == "reading" ? 0.15 : 0.0) +
                                 (std::string_view(filename) == "reflections.md" ? 0.08 : 0.0);
            const std::string label =
                std::string_view(filename) == "reflections.md"
                    ? "感悟"
                    : (std::string_view(filename) == "summary.md" ? "总结" : "笔记");
            std::string snippet = "《" + doc.title + "》(" + label + "): " +
                                  TruncateUtf8(Trim(*content), 420);
            candidates.push_back({rel + bonus, std::move(snippet)});
        }
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const ScoredSnippet& a, const ScoredSnippet& b) { return a.score > b.score; });
    std::vector<std::string> out;
    for (std::size_t i = 0; i < candidates.size() && out.size() < max_items; ++i) {
        out.push_back(std::move(candidates[i].text));
    }
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// 校验与纯函数工具
// ---------------------------------------------------------------------------

bool IsValidCompanionId(std::string_view id) {
    if (id.empty() || id.size() > 64) {
        return false;
    }
    for (unsigned char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool IsValidDateKey(std::string_view date) {
    if (date.size() != 10) {
        return false;
    }
    for (std::size_t i = 0; i < 10; ++i) {
        if (i == 4 || i == 7) {
            if (date[i] != '-') return false;
        } else if (std::isdigit(static_cast<unsigned char>(date[i])) == 0) {
            return false;
        }
    }
    const int month = (date[5] - '0') * 10 + (date[6] - '0');
    const int day = (date[8] - '0') * 10 + (date[9] - '0');
    return month >= 1 && month <= 12 && day >= 1 && day <= 31;
}

bool IsValidEntryId(std::string_view id) {
    if (id.empty() || id.size() > 96) {
        return false;
    }
    for (unsigned char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

std::string LocalDateString(std::int64_t epoch_ms) {
    const std::time_t tt = static_cast<std::time_t>(epoch_ms / 1000);
    std::tm tm_buf{};
    if (!LocalTimeSafe(tt, tm_buf)) {
        return "1970-01-01";
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", tm_buf.tm_year + 1900, tm_buf.tm_mon + 1,
                  tm_buf.tm_mday);
    return std::string(buf);
}

std::string LocalDateTimeString(std::int64_t epoch_ms) {
    const std::time_t tt = static_cast<std::time_t>(epoch_ms / 1000);
    std::tm tm_buf{};
    if (!LocalTimeSafe(tt, tm_buf)) {
        return "1970-01-01 00:00";
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d", tm_buf.tm_year + 1900,
                  tm_buf.tm_mon + 1, tm_buf.tm_mday, tm_buf.tm_hour, tm_buf.tm_min);
    return std::string(buf);
}

int LocalHour(std::int64_t epoch_ms) {
    const std::time_t tt = static_cast<std::time_t>(epoch_ms / 1000);
    std::tm tm_buf{};
    if (!LocalTimeSafe(tt, tm_buf)) {
        return 12;
    }
    return ClampInt(tm_buf.tm_hour, 0, 23);
}

bool IsInQuietHours(int hour, int start, int end) {
    hour = ClampInt(hour, 0, 23);
    start = ClampInt(start, 0, 23);
    end = ClampInt(end, 0, 23);
    if (start == end) {
        return false;
    }
    if (start < end) {
        return hour >= start && hour < end;
    }
    // 跨午夜时段,例如 23 -> 8。
    return hour >= start || hour < end;
}

std::string TruncateUtf8(std::string_view text, std::size_t max_bytes) {
    if (text.size() <= max_bytes) {
        return std::string(text);
    }
    std::size_t end = max_bytes;
    while (end > 0 && IsUtf8Continuation(static_cast<unsigned char>(text[end]))) {
        --end;
    }
    return std::string(text.substr(0, end));
}

std::string StripHtmlToReadableText(std::string_view html, std::string* extracted_title) {
    if (extracted_title != nullptr) {
        extracted_title->clear();
    }
    std::string out;
    out.reserve(html.size());

    bool in_skip_tag = false;
    std::string skip_tag_name;
    bool in_title = false;
    std::string title_buf;

    std::size_t i = 0;
    while (i < html.size()) {
        if (html[i] == '<') {
            const std::size_t close = html.find('>', i + 1);
            if (close == std::string_view::npos) {
                break;
            }
            const std::string_view raw_tag = html.substr(i + 1, close - i - 1);
            std::string_view trimmed = raw_tag;
            while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front()))) {
                trimmed.remove_prefix(1);
            }
            const bool is_closing = !trimmed.empty() && trimmed.front() == '/';
            if (is_closing) {
                trimmed.remove_prefix(1);
            }
            std::size_t name_end = 0;
            while (name_end < trimmed.size() &&
                   (std::isalnum(static_cast<unsigned char>(trimmed[name_end])) ||
                    trimmed[name_end] == '-')) {
                ++name_end;
            }
            const std::string tag_name = ToLowerAscii(trimmed.substr(0, name_end));

            if (in_skip_tag) {
                if (is_closing && tag_name == skip_tag_name) {
                    in_skip_tag = false;
                    skip_tag_name.clear();
                }
            } else if (!is_closing &&
                       (tag_name == "script" || tag_name == "style" || tag_name == "noscript")) {
                in_skip_tag = true;
                skip_tag_name = tag_name;
            } else if (tag_name == "title") {
                if (!is_closing) {
                    in_title = true;
                    title_buf.clear();
                } else {
                    in_title = false;
                    if (extracted_title != nullptr && extracted_title->empty()) {
                        *extracted_title = Trim(DecodeHtmlEntities(title_buf));
                    }
                }
            } else if (tag_name == "br" || tag_name == "p" || tag_name == "div" ||
                       tag_name == "li" || tag_name == "tr" || tag_name == "h1" ||
                       tag_name == "h2" || tag_name == "h3" || tag_name == "h4" ||
                       tag_name == "h5" || tag_name == "h6" || tag_name == "section" ||
                       tag_name == "article" || tag_name == "blockquote") {
                if (!out.empty() && out.back() != '\n') {
                    out.push_back('\n');
                }
            }
            i = close + 1;
            continue;
        }
        if (in_skip_tag) {
            ++i;
            continue;
        }
        if (in_title) {
            title_buf.push_back(html[i]);
        } else {
            out.push_back(html[i]);
        }
        ++i;
    }

    const std::string decoded = DecodeHtmlEntities(out);
    std::string cleaned;
    cleaned.reserve(decoded.size());
    std::istringstream iss(decoded);
    std::string line;
    int blank_streak = 0;
    while (std::getline(iss, line)) {
        // 压掉行内多余空白,保留语义换行。
        std::string compact;
        bool last_space = false;
        for (unsigned char c : line) {
            if (c == '\r') continue;
            if (c == ' ' || c == '\t') {
                if (!last_space && !compact.empty()) {
                    compact.push_back(' ');
                }
                last_space = true;
            } else {
                compact.push_back(static_cast<char>(c));
                last_space = false;
            }
        }
        compact = Trim(compact);
        if (compact.empty()) {
            if (++blank_streak <= 1 && !cleaned.empty()) {
                cleaned.push_back('\n');
            }
        } else {
            blank_streak = 0;
            if (!cleaned.empty() && cleaned.back() != '\n') {
                cleaned.push_back('\n');
            }
            cleaned += compact;
            cleaned.push_back('\n');
        }
    }
    return Trim(cleaned);
}

std::vector<std::pair<std::string, std::string>> SplitIntoChapters(std::string_view text,
                                                                   std::size_t target_bytes,
                                                                   std::size_t max_chapters) {
    std::vector<std::pair<std::string, std::string>> chapters;
    if (target_bytes < 256) target_bytes = 256;
    if (max_chapters == 0) max_chapters = 1;

    const std::string sanitized = Trim(platform::SanitizeExternalText(std::string(text)));
    if (sanitized.empty()) {
        return chapters;
    }

    std::string current_title;
    std::string current_body;
    auto flush_chunk = [&]() {
        const std::string body = Trim(current_body);
        if (body.empty() || chapters.size() >= max_chapters) {
            current_body.clear();
            return;
        }
        std::string title = current_title;
        if (title.empty()) {
            title = "第 " + std::to_string(chapters.size() + 1) + " 节";
        }
        chapters.emplace_back(TruncateUtf8(title, 120), body);
        current_body.clear();
        current_title.clear();
    };

    std::istringstream iss(sanitized);
    std::string line;
    while (std::getline(iss, line) && chapters.size() < max_chapters) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const std::string trimmed_line = Trim(line);
        const bool is_heading =
            (!trimmed_line.empty() && trimmed_line[0] == '#' &&
             (trimmed_line.size() > 1 &&
              (trimmed_line[1] == ' ' || trimmed_line[1] == '#')));

        if (is_heading && current_body.size() >= target_bytes / 3) {
            flush_chunk();
        }
        if (is_heading && current_title.empty()) {
            std::size_t pos = 0;
            while (pos < trimmed_line.size() && trimmed_line[pos] == '#') ++pos;
            current_title = Trim(trimmed_line.substr(pos));
        }

        // 单行超长(无换行大段文字):按 UTF-8 安全切块。
        std::string_view rem = line;
        while (rem.size() > target_bytes && chapters.size() < max_chapters) {
            if (!current_body.empty()) {
                flush_chunk();
                if (chapters.size() >= max_chapters) break;
            }
            std::size_t take = target_bytes;
            while (take > 0 && IsUtf8Continuation(static_cast<unsigned char>(rem[take]))) {
                --take;
            }
            if (take == 0) break;
            current_body = std::string(rem.substr(0, take));
            flush_chunk();
            rem.remove_prefix(take);
        }
        if (chapters.size() >= max_chapters) break;

        if (!current_body.empty() && current_body.size() + rem.size() + 1 > target_bytes) {
            flush_chunk();
            if (chapters.size() >= max_chapters) break;
            if (is_heading && current_title.empty()) {
                std::size_t pos = 0;
                while (pos < trimmed_line.size() && trimmed_line[pos] == '#') ++pos;
                current_title = Trim(trimmed_line.substr(pos));
            }
        }
        if (!current_body.empty()) {
            current_body.push_back('\n');
        }
        current_body.append(rem);
    }
    flush_chunk();
    return chapters;
}

double ScoreTextRelevance(std::string_view query, std::string_view doc) {
    if (query.empty() || doc.empty()) {
        return 0.0;
    }
    const auto q_ascii = ExtractAsciiTokens(query);
    const auto d_ascii = ExtractAsciiTokens(doc);
    double score = 0.0;
    if (!q_ascii.empty()) {
        int hits = 0;
        for (const auto& tok : q_ascii) {
            if (d_ascii.contains(tok)) {
                ++hits;
            }
        }
        score += static_cast<double>(hits) / static_cast<double>(q_ascii.size());
    }

    const auto q_cjk = ExtractCjkBigrams(query);
    const auto d_cjk = ExtractCjkBigrams(doc);
    if (!q_cjk.empty()) {
        int hits = 0;
        for (std::uint64_t bg : q_cjk) {
            if (d_cjk.contains(bg)) {
                ++hits;
            }
        }
        score += 1.5 * static_cast<double>(hits) / static_cast<double>(q_cjk.size());
    }
    return score;
}

// ---------------------------------------------------------------------------
// JSON 编解码
// ---------------------------------------------------------------------------

nlohmann::json BackgroundModelConfig::ToJson() const {
    return nlohmann::json{{"enabled", enabled}, {"provider", provider}, {"model", model}};
}

BackgroundModelConfig BackgroundModelConfig::FromJson(const nlohmann::json& j) {
    BackgroundModelConfig cfg;
    if (!j.is_object()) return cfg;
    cfg.enabled = ReadJsonBool(j, "enabled", false);
    cfg.provider = Trim(ReadJsonString(j, "provider"));
    cfg.model = Trim(ReadJsonString(j, "model"));
    return cfg;
}

nlohmann::json AvatarPlaceholderConfig::ToJson() const {
    return nlohmann::json{{"kind", kind},
                          {"modelPath", model_path},
                          {"runtimePath", runtime_path},
                          {"voiceProvider", voice_provider},
                          {"voiceId", voice_id},
                          {"ttsModel", tts_model},
                          {"ttsBaseUrl", tts_base_url},
                          {"ttsSpeed", tts_speed},
                          {"autoSpeak", auto_speak},
                          {"asrProvider", asr_provider},
                          {"asrModel", asr_model},
                          {"asrBaseUrl", asr_base_url},
                          {"petEnabled", pet_enabled},
                          {"petAlwaysOnTop", pet_always_on_top},
                          {"petOpacity", pet_opacity}};
}

AvatarPlaceholderConfig AvatarPlaceholderConfig::FromJson(const nlohmann::json& j) {
    AvatarPlaceholderConfig cfg;
    if (!j.is_object()) return cfg;
    const std::string k = ReadJsonString(j, "kind", "2d");
    cfg.kind = (k == "2d" || k == "custom_2d" || k == "live2d" || k == "none") ? k : "2d";
    cfg.model_path = ReadJsonString(j, "modelPath");
    cfg.runtime_path = ReadJsonString(j, "runtimePath");
    const std::string vp = ReadJsonString(j, "voiceProvider", "browser");
    cfg.voice_provider = (vp == "browser" || vp == "openai" || vp == "off") ? vp : "browser";
    cfg.voice_id = ReadJsonString(j, "voiceId");
    cfg.tts_model = ReadJsonString(j, "ttsModel", "tts-1");
    if (cfg.tts_model.empty()) cfg.tts_model = "tts-1";
    cfg.tts_base_url = Trim(ReadJsonString(j, "ttsBaseUrl"));
    if (j.contains("ttsSpeed") && j["ttsSpeed"].is_number()) {
        cfg.tts_speed = std::clamp(j["ttsSpeed"].get<double>(), 0.5, 2.0);
    }
    cfg.auto_speak = ReadJsonBool(j, "autoSpeak", false);
    const std::string ap = ReadJsonString(j, "asrProvider", "browser");
    cfg.asr_provider = (ap == "browser" || ap == "openai" || ap == "off") ? ap : "browser";
    cfg.asr_model = ReadJsonString(j, "asrModel", "whisper-1");
    if (cfg.asr_model.empty()) cfg.asr_model = "whisper-1";
    cfg.asr_base_url = Trim(ReadJsonString(j, "asrBaseUrl"));
    cfg.pet_enabled = ReadJsonBool(j, "petEnabled", false);
    cfg.pet_always_on_top = ReadJsonBool(j, "petAlwaysOnTop", true);
    if (j.contains("petOpacity") && j["petOpacity"].is_number()) {
        cfg.pet_opacity = std::clamp(j["petOpacity"].get<double>(), 0.4, 1.0);
    }
    return cfg;
}

nlohmann::json CompanionPersona::ToJson() const {
    return nlohmann::json{{"id", id},
                          {"name", name},
                          {"userCallName", user_call_name},
                          {"language", language},
                          {"relationshipStyle", relationship_style},
                          {"revision", revision},
                          {"threadId", thread_id},
                          {"lifeLoopEnabled", life_loop_enabled},
                          {"lifeTickMinutes", life_tick_minutes},
                          {"quietHoursStart", quiet_hours_start},
                          {"quietHoursEnd", quiet_hours_end},
                          {"proactiveEnabled", proactive_enabled},
                          {"proactiveCooldownMinutes", proactive_cooldown_minutes},
                          {"proactiveDailyLimit", proactive_daily_limit},
                          {"dailyBackgroundCallLimit", daily_background_call_limit},
                          {"backgroundModel", background_model.ToJson()},
                          {"avatar", avatar.ToJson()},
                          {"traits", traits.ToJson()},
                          {"memoryToolsEnabled", memory_tools_enabled},
                          {"onboardingCompleted", onboarding_completed},
                          {"createdAtMs", created_at_ms},
                          {"updatedAtMs", updated_at_ms}};
}

CompanionPersona CompanionPersona::FromJson(const nlohmann::json& j,
                                              const std::string& default_id) {
    CompanionPersona p;
    p.id = default_id;
    if (!j.is_object()) return p;
    const std::string raw_id = ReadJsonString(j, "id", default_id);
    if (IsValidCompanionId(raw_id)) {
        p.id = raw_id;
    }
    p.name = ReadJsonString(j, "name", p.name);
    if (p.name.empty()) p.name = "林汐";
    p.user_call_name = ReadJsonString(j, "userCallName", p.user_call_name);
    if (p.user_call_name.empty()) p.user_call_name = "你";
    p.language = ReadJsonString(j, "language", p.language);
    p.relationship_style = ReadJsonString(j, "relationshipStyle", p.relationship_style);
    p.revision = std::max<std::int64_t>(1, ReadJsonInt64(j, "revision", 1));
    p.thread_id = ReadJsonString(j, "threadId");
    p.life_loop_enabled = ReadJsonBool(j, "lifeLoopEnabled", true);
    p.life_tick_minutes = ClampInt(ReadJsonInt(j, "lifeTickMinutes", 30), 5, 240);
    p.quiet_hours_start = ClampInt(ReadJsonInt(j, "quietHoursStart", 23), 0, 23);
    p.quiet_hours_end = ClampInt(ReadJsonInt(j, "quietHoursEnd", 8), 0, 23);
    p.proactive_enabled = ReadJsonBool(j, "proactiveEnabled", true);
    p.proactive_cooldown_minutes =
        ClampInt(ReadJsonInt(j, "proactiveCooldownMinutes", 180), 15, 1440);
    p.proactive_daily_limit = ClampInt(ReadJsonInt(j, "proactiveDailyLimit", 3), 0, 20);
    p.daily_background_call_limit =
        ClampInt(ReadJsonInt(j, "dailyBackgroundCallLimit", 20), 1, 200);
    if (j.contains("backgroundModel")) {
        p.background_model = BackgroundModelConfig::FromJson(j["backgroundModel"]);
    }
    if (j.contains("avatar")) {
        p.avatar = AvatarPlaceholderConfig::FromJson(j["avatar"]);
    }
    if (j.contains("traits") && j["traits"].is_object()) {
        p.traits = BigFiveTraits::FromJson(j["traits"]);
    }
    p.memory_tools_enabled = ReadJsonBool(j, "memoryToolsEnabled", false);
    const bool inferred_onboarding = (p.revision > 1) || !p.thread_id.empty();
    p.onboarding_completed = ReadJsonBool(j, "onboardingCompleted", inferred_onboarding);
    p.created_at_ms = ReadJsonInt64(j, "createdAtMs", 0);
    p.updated_at_ms = ReadJsonInt64(j, "updatedAtMs", 0);
    return p;
}

nlohmann::json EpisodeMemory::ToJson() const {
    return nlohmann::json{{"id", id},
                          {"kind", kind},
                          {"summary", summary},
                          {"tags", tags},
                          {"importance", importance},
                          {"pinned", pinned},
                          {"createdAtMs", created_at_ms},
                          {"updatedAtMs", updated_at_ms},
                          {"sourceTurnId", source_turn_id}};
}

EpisodeMemory EpisodeMemory::FromJson(const nlohmann::json& j) {
    EpisodeMemory m;
    if (!j.is_object()) return m;
    m.id = ReadJsonString(j, "id");
    m.kind = NormalizeMemoryKind(ReadJsonString(j, "kind", "episode"));
    m.summary = ReadJsonString(j, "summary");
    if (j.contains("tags") && j["tags"].is_array()) {
        for (const auto& t : j["tags"]) {
            if (t.is_string() && !t.get<std::string>().empty()) {
                m.tags.push_back(t.get<std::string>());
            }
        }
    }
    m.importance = ClampInt(ReadJsonInt(j, "importance", 3), 1, 5);
    m.pinned = ReadJsonBool(j, "pinned", false);
    m.created_at_ms = ReadJsonInt64(j, "createdAtMs", 0);
    m.updated_at_ms = ReadJsonInt64(j, "updatedAtMs", 0);
    m.source_turn_id = ReadJsonString(j, "sourceTurnId");
    return m;
}

nlohmann::json Milestone::ToJson() const {
    return nlohmann::json{{"id", id},
                          {"title", title},
                          {"date", date},
                          {"note", note},
                          {"createdAtMs", created_at_ms}};
}

Milestone Milestone::FromJson(const nlohmann::json& j) {
    Milestone m;
    if (!j.is_object()) return m;
    m.id = ReadJsonString(j, "id");
    m.title = ReadJsonString(j, "title");
    m.date = ReadJsonString(j, "date");
    m.note = ReadJsonString(j, "note");
    m.created_at_ms = ReadJsonInt64(j, "createdAtMs", 0);
    return m;
}

nlohmann::json StudyDocument::ToJson() const {
    return nlohmann::json{{"docId", doc_id},
                          {"title", title},
                          {"sourceKind", source_kind},
                          {"sourceRef", source_ref},
                          {"contentSha256", content_sha256},
                          {"status", status},
                          {"totalChapters", total_chapters},
                          {"completedChapters", completed_chapters},
                          {"chapterTitles", chapter_titles},
                          {"createdAtMs", created_at_ms},
                          {"updatedAtMs", updated_at_ms},
                          {"lastError", last_error}};
}

StudyDocument StudyDocument::FromJson(const nlohmann::json& j) {
    StudyDocument d;
    if (!j.is_object()) return d;
    d.doc_id = ReadJsonString(j, "docId");
    d.title = ReadJsonString(j, "title");
    d.source_kind = NormalizeStudyKind(ReadJsonString(j, "sourceKind", "text"));
    d.source_ref = ReadJsonString(j, "sourceRef");
    d.content_sha256 = ReadJsonString(j, "contentSha256");
    const std::string st = ReadJsonString(j, "status", "queued");
    d.status = (st == "reading" || st == "completed" || st == "paused") ? st : "queued";
    d.total_chapters = std::max(0, ReadJsonInt(j, "totalChapters", 0));
    d.completed_chapters = std::max(0, ReadJsonInt(j, "completedChapters", 0));
    if (j.contains("chapterTitles") && j["chapterTitles"].is_array()) {
        for (const auto& t : j["chapterTitles"]) {
            if (t.is_string()) {
                d.chapter_titles.push_back(t.get<std::string>());
            }
        }
    }
    d.created_at_ms = ReadJsonInt64(j, "createdAtMs", 0);
    d.updated_at_ms = ReadJsonInt64(j, "updatedAtMs", 0);
    d.last_error = ReadJsonString(j, "lastError");
    return d;
}

nlohmann::json StudyDetail::ToJson() const {
    return nlohmann::json{{"doc", doc.ToJson()},
                          {"factsMd", facts_md},
                          {"reflectionsMd", reflections_md},
                          {"summaryMd", summary_md}};
}

nlohmann::json DiaryEntrySummary::ToJson() const {
    return nlohmann::json{{"date", date}, {"preview", preview}, {"bytes", bytes}};
}

nlohmann::json LifeState::ToJson() const {
    nlohmann::json thoughts = nlohmann::json::array();
    for (const auto& t : inner_thoughts) thoughts.push_back(t.ToJson());
    return nlohmann::json{{"mood", mood},
                          {"expressionTag", expression_tag},
                          {"currentActivity", current_activity},
                          {"innerThought", inner_thought},
                          {"currentStudyDocId", current_study_doc_id},
                          {"currentStudyTitle", current_study_title},
                          {"lastTickMs", last_tick_ms},
                          {"lastUserInteractionMs", last_user_interaction_ms},
                          {"lastProactiveMs", last_proactive_ms},
                          {"counterDate", counter_date},
                          {"dailyProactiveCount", daily_proactive_count},
                          {"dailyBackgroundCalls", daily_background_calls},
                          {"lastDiaryDate", last_diary_date},
                          {"latestProactiveMessage", latest_proactive_message},
                          {"latestProactiveAtMs", latest_proactive_at_ms},
                          {"pad", pad.ToJson()},
                          {"drives", drives.ToJson()},
                          {"innerThoughts", std::move(thoughts)},
                          {"proactiveThreshold", proactive_threshold},
                          {"consecutiveIgnoredProactives", consecutive_ignored_proactives}};
}

LifeState LifeState::FromJson(const nlohmann::json& j) {
    LifeState s;
    if (!j.is_object()) return s;
    s.mood = ReadJsonString(j, "mood", "calm");
    s.expression_tag = ReadJsonString(j, "expressionTag", "gentle");
    s.current_activity = ReadJsonString(j, "currentActivity");
    s.inner_thought = ReadJsonString(j, "innerThought");
    s.current_study_doc_id = ReadJsonString(j, "currentStudyDocId");
    s.current_study_title = ReadJsonString(j, "currentStudyTitle");
    s.last_tick_ms = ReadJsonInt64(j, "lastTickMs", 0);
    s.last_user_interaction_ms = ReadJsonInt64(j, "lastUserInteractionMs", 0);
    s.last_proactive_ms = ReadJsonInt64(j, "lastProactiveMs", 0);
    s.counter_date = ReadJsonString(j, "counterDate");
    s.daily_proactive_count = std::max(0, ReadJsonInt(j, "dailyProactiveCount", 0));
    s.daily_background_calls = std::max(0, ReadJsonInt(j, "dailyBackgroundCalls", 0));
    s.last_diary_date = ReadJsonString(j, "lastDiaryDate");
    s.latest_proactive_message = ReadJsonString(j, "latestProactiveMessage");
    s.latest_proactive_at_ms = ReadJsonInt64(j, "latestProactiveAtMs", 0);
    if (j.contains("pad") && j["pad"].is_object()) {
        s.pad = PadMood::FromJson(j["pad"]);
    }
    if (j.contains("drives") && j["drives"].is_object()) {
        s.drives = DriveState::FromJson(j["drives"]);
    }
    if (j.contains("innerThoughts") && j["innerThoughts"].is_array()) {
        for (const auto& item : j["innerThoughts"]) {
            if (item.is_object()) s.inner_thoughts.push_back(InnerThought::FromJson(item));
        }
    }
    if (j.contains("proactiveThreshold") && j["proactiveThreshold"].is_number()) {
        s.proactive_threshold = std::clamp(j["proactiveThreshold"].get<double>(), 0.15, 0.95);
    }
    s.consecutive_ignored_proactives =
        std::max(0, ReadJsonInt(j, "consecutiveIgnoredProactives", 0));
    return s;
}

nlohmann::json TimelineEvent::ToJson() const {
    return nlohmann::json{{"id", id},
                          {"kind", kind},
                          {"title", title},
                          {"detail", detail},
                          {"mood", mood},
                          {"timestampMs", timestamp_ms}};
}

TimelineEvent TimelineEvent::FromJson(const nlohmann::json& j) {
    TimelineEvent e;
    if (!j.is_object()) return e;
    e.id = ReadJsonString(j, "id");
    e.kind = NormalizeTimelineKind(ReadJsonString(j, "kind", "life"));
    e.title = ReadJsonString(j, "title");
    e.detail = ReadJsonString(j, "detail");
    e.mood = ReadJsonString(j, "mood");
    e.timestamp_ms = ReadJsonInt64(j, "timestampMs", 0);
    return e;
}

nlohmann::json CompanionSnapshot::ToJson() const {
    return nlohmann::json{{"persona", persona.ToJson()},
                          {"soulMd", soul_md},
                          {"worldviewMd", worldview_md},
                          {"userProfileMd", user_profile_md},
                          {"workspaceDir", workspace_dir},
                          {"lifeState", life_state.ToJson()},
                          {"relationship", relationship.ToJson()},
                          {"counts",
                           {{"episodes", episode_count},
                            {"milestones", milestone_count},
                            {"studyDocs", study_doc_count},
                            {"diaries", diary_count},
                            {"cards", card_count},
                            {"lexicon", lexicon_count},
                            {"grepMisses", grep_miss_count}}}};
}

FallbackLifeBeat ComputeFallbackLifeBeat(int local_hour, const StudyDocument* active_doc) {
    local_hour = ClampInt(local_hour, 0, 23);
    if (active_doc != nullptr && local_hour >= 9 && local_hour <= 22) {
        return {"curious", "focused", "正在研读《" + active_doc->title + "》",
                "翻到新的章节，试着用自己的话记下几点启发。"};
    }
    if (local_hour >= 6 && local_hour < 9) {
        return {"warm", "gentle", "晨光里醒来，整理今天的心情", "新的一天开始了，慢慢来就好。"};
    }
    if (local_hour >= 9 && local_hour < 12) {
        return {"focused", "calm", "在书桌前翻看旧笔记与待读书单", "把喜欢的句子留下来，日后回看会很有意思。"};
    }
    if (local_hour >= 12 && local_hour < 14) {
        return {"calm", "relaxed", "午间小憩，放空一会儿", "中午适合放慢节奏，留一点安静的空间。"};
    }
    if (local_hour >= 14 && local_hour < 18) {
        return {"thoughtful", "gentle", "窗边安静阅读，回想近来的对话", "有些问题多想一会儿，就会看见不同的角度。"};
    }
    if (local_hour >= 18 && local_hour < 21) {
        return {"warm", "smiling", "傍晚梳理这一天的见闻", "晚风柔下来的时候，最适合聊聊今天的小事。"};
    }
    if (local_hour >= 21 && local_hour < 23) {
        return {"reflective", "calm", "灯下整理今天的日记与回忆", "记下那些值得留住的片刻，明天就能继续生长。"};
    }
    return {"sleepy", "peaceful", "夜深了，安静守着夜晚", "夜里适合好好休息，有什么事明早再慢慢聊。"};
}

// ---------------------------------------------------------------------------
// CompanionStore
// ---------------------------------------------------------------------------

CompanionStore::CompanionStore(std::filesystem::path state_root, std::string companion_id)
    : companion_id_(IsValidCompanionId(companion_id) ? std::move(companion_id) : "default"),
      root_dir_(std::move(state_root) / "companions" / companion_id_),
      workspace_dir_(root_dir_ / "workspace") {}

std::string CompanionStore::WorkspaceDirUtf8() const {
    return platform::PathToUtf8(workspace_dir_);
}

std::expected<void, std::string> CompanionStore::EnsureSeededLocked(std::int64_t now_ms) {
    std::error_code ec;
    for (const auto& dir : {root_dir_, workspace_dir_, MemoriesDir(), CardsDir(root_dir_),
                            DiaryDir(), LibraryDir(), LibraryDir() / "sources",
                            LibraryDir() / "notes", LifeDir()}) {
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            return std::unexpected("failed to create companion directory: " + ec.message());
        }
    }
    if (!std::filesystem::exists(PersonaPath(), ec)) {
        CompanionPersona p;
        p.id = companion_id_;
        p.created_at_ms = now_ms;
        p.updated_at_ms = now_ms;
        auto r = WriteFileAtomic(PersonaPath(), p.ToJson().dump(2));
        if (!r) return r;
    }
    if (!std::filesystem::exists(SoulPath(), ec)) {
        auto r = WriteFileAtomic(SoulPath(), kDefaultSoulMd);
        if (!r) return r;
    }
    if (!std::filesystem::exists(WorldviewPath(), ec)) {
        auto r = WriteFileAtomic(WorldviewPath(), kDefaultWorldviewMd);
        if (!r) return r;
    }
    if (!std::filesystem::exists(UserProfilePath(), ec)) {
        auto r = WriteFileAtomic(UserProfilePath(), kDefaultUserProfileMd);
        if (!r) return r;
    }
    if (!std::filesystem::exists(MilestonesPath(), ec)) {
        auto r = WriteFileAtomic(MilestonesPath(), "[]");
        if (!r) return r;
    }
    if (!std::filesystem::exists(LibraryIndexPath(), ec)) {
        auto r = WriteFileAtomic(LibraryIndexPath(), "[]");
        if (!r) return r;
    }
    if (!std::filesystem::exists(LifeStatePath(), ec)) {
        const auto beat = ComputeFallbackLifeBeat(LocalHour(now_ms), nullptr);
        LifeState st;
        st.mood = beat.mood;
        st.expression_tag = beat.expression_tag;
        st.current_activity = beat.current_activity;
        st.inner_thought = beat.inner_thought;
        st.counter_date = LocalDateString(now_ms);
        st.last_tick_ms = now_ms;
        auto r = WriteFileAtomic(LifeStatePath(), st.ToJson().dump(2));
        if (!r) return r;
    }
    if (!std::filesystem::exists(RelationshipPath(root_dir_), ec)) {
        RelationshipState rel;
        rel.last_active_date = LocalDateString(now_ms);
        (void)SaveRelationshipState(root_dir_, rel);
    }
    if (!std::filesystem::exists(LexiconPath(root_dir_), ec)) {
        (void)LoadLexicon(root_dir_, now_ms);
    }
    const auto legacy = LoadEpisodesLocked();
    if (!legacy.empty()) {
        std::vector<nlohmann::json> legacy_json;
        legacy_json.reserve(legacy.size());
        for (const auto& ep : legacy) legacy_json.push_back(ep.ToJson());
        (void)MigrateLegacyEpisodesJsonIfNeeded(root_dir_, legacy_json, now_ms);
    }
    return {};
}

std::expected<void, std::string> CompanionStore::EnsureSeeded(std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    return EnsureSeededLocked(now_ms);
}

CompanionPersona CompanionStore::LoadPersonaLocked(std::int64_t now_ms) const {
    const auto raw = ReadFileUtf8(PersonaPath());
    if (!raw.has_value()) {
        CompanionPersona p;
        p.id = companion_id_;
        p.created_at_ms = now_ms;
        p.updated_at_ms = now_ms;
        return p;
    }
    const nlohmann::json j = nlohmann::json::parse(*raw, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        CompanionPersona p;
        p.id = companion_id_;
        p.created_at_ms = now_ms;
        p.updated_at_ms = now_ms;
        return p;
    }
    return CompanionPersona::FromJson(j, companion_id_);
}

LifeState CompanionStore::LoadLifeStateLocked(std::int64_t now_ms) const {
    const auto raw = ReadFileUtf8(LifeStatePath());
    if (!raw.has_value()) {
        const auto beat = ComputeFallbackLifeBeat(LocalHour(now_ms), nullptr);
        LifeState st;
        st.mood = beat.mood;
        st.expression_tag = beat.expression_tag;
        st.current_activity = beat.current_activity;
        st.inner_thought = beat.inner_thought;
        st.counter_date = LocalDateString(now_ms);
        return st;
    }
    const nlohmann::json j = nlohmann::json::parse(*raw, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        LifeState st;
        st.counter_date = LocalDateString(now_ms);
        return st;
    }
    return LifeState::FromJson(j);
}

std::vector<EpisodeMemory> CompanionStore::LoadEpisodesLocked() const {
    std::vector<EpisodeMemory> out;
    const auto raw = ReadFileUtf8(EpisodesPath());
    if (!raw.has_value()) return out;
    std::istringstream iss(*raw);
    std::string line;
    while (std::getline(iss, line)) {
        line = Trim(line);
        if (line.empty()) continue;
        const nlohmann::json j = nlohmann::json::parse(line, nullptr, false);
        if (j.is_discarded() || !j.is_object()) continue;
        EpisodeMemory m = EpisodeMemory::FromJson(j);
        if (!m.id.empty() && !m.summary.empty()) {
            out.push_back(std::move(m));
        }
    }
    return out;
}

std::expected<void, std::string> CompanionStore::SaveEpisodesLocked(
    const std::vector<EpisodeMemory>& items) const {
    std::string buf;
    for (const auto& item : items) {
        buf += item.ToJson().dump();
        buf.push_back('\n');
    }
    return WriteFileAtomic(EpisodesPath(), buf);
}

std::vector<Milestone> CompanionStore::LoadMilestonesLocked() const {
    std::vector<Milestone> out;
    const auto raw = ReadFileUtf8(MilestonesPath());
    if (!raw.has_value()) return out;
    const nlohmann::json j = nlohmann::json::parse(*raw, nullptr, false);
    if (j.is_discarded() || !j.is_array()) return out;
    for (const auto& item : j) {
        Milestone m = Milestone::FromJson(item);
        if (!m.id.empty() && !m.title.empty()) {
            out.push_back(std::move(m));
        }
    }
    std::sort(out.begin(), out.end(),
              [](const Milestone& a, const Milestone& b) { return a.date > b.date; });
    return out;
}

std::vector<StudyDocument> CompanionStore::LoadStudyIndexLocked() const {
    std::vector<StudyDocument> out;
    const auto raw = ReadFileUtf8(LibraryIndexPath());
    if (!raw.has_value()) return out;
    const nlohmann::json j = nlohmann::json::parse(*raw, nullptr, false);
    if (j.is_discarded() || !j.is_array()) return out;
    for (const auto& item : j) {
        StudyDocument d = StudyDocument::FromJson(item);
        if (!d.doc_id.empty()) {
            out.push_back(std::move(d));
        }
    }
    return out;
}

std::expected<void, std::string> CompanionStore::SaveStudyIndexLocked(
    const std::vector<StudyDocument>& docs) const {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& doc : docs) {
        arr.push_back(doc.ToJson());
    }
    return WriteFileAtomic(LibraryIndexPath(), arr.dump(2));
}

std::vector<TimelineEvent> CompanionStore::LoadTimelineLocked() const {
    std::vector<TimelineEvent> out;
    const auto raw = ReadFileUtf8(TimelinePath());
    if (!raw.has_value()) return out;
    std::istringstream iss(*raw);
    std::string line;
    while (std::getline(iss, line)) {
        line = Trim(line);
        if (line.empty()) continue;
        const nlohmann::json j = nlohmann::json::parse(line, nullptr, false);
        if (j.is_discarded() || !j.is_object()) continue;
        TimelineEvent e = TimelineEvent::FromJson(j);
        if (!e.id.empty()) {
            out.push_back(std::move(e));
        }
    }
    return out;
}

std::expected<void, std::string> CompanionStore::AppendTimelineLocked(TimelineEvent event,
                                                                      std::int64_t now_ms) const {
    auto events = LoadTimelineLocked();
    if (event.id.empty()) {
        event.id = MakeId("tl", now_ms);
    }
    event.kind = NormalizeTimelineKind(event.kind);
    if (event.timestamp_ms <= 0) {
        event.timestamp_ms = now_ms;
    }
    event.title = platform::SanitizeExternalText(event.title);
    event.detail = platform::SanitizeExternalText(event.detail);
    events.push_back(std::move(event));
    if (events.size() > kMaxTimelineEntries) {
        events.erase(events.begin(),
                     events.begin() + static_cast<std::ptrdiff_t>(events.size() - kMaxTimelineEntries));
    }
    std::string buf;
    for (const auto& e : events) {
        buf += e.ToJson().dump();
        buf.push_back('\n');
    }
    return WriteFileAtomic(TimelinePath(), buf);
}

std::vector<DiaryEntrySummary> CompanionStore::ListDiariesLocked() const {
    std::vector<DiaryEntrySummary> out;
    std::error_code ec;
    if (!std::filesystem::exists(DiaryDir(), ec)) return out;
    for (const auto& entry : std::filesystem::directory_iterator(DiaryDir(), ec)) {
        if (!entry.is_regular_file()) continue;
        const std::string name = platform::PathToUtf8(entry.path().filename());
        if (name.size() != 13 || name.substr(10) != ".md") continue;
        const std::string date = name.substr(0, 10);
        if (!IsValidDateKey(date)) continue;
        const std::string content = ReadFileUtf8(entry.path()).value_or(std::string());
        std::string preview = Trim(content);
        if (!preview.empty() && preview[0] == '#') {
            const auto nl = preview.find('\n');
            if (nl != std::string::npos) {
                preview = Trim(preview.substr(nl + 1));
            }
        }
        out.push_back({date, TruncateUtf8(preview, 180), content.size()});
    }
    std::sort(out.begin(), out.end(),
              [](const DiaryEntrySummary& a, const DiaryEntrySummary& b) { return a.date > b.date; });
    return out;
}

std::expected<CompanionSnapshot, std::string> CompanionStore::LoadSnapshot(std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return std::unexpected(s.error());
    CompanionSnapshot snap;
    snap.persona = LoadPersonaLocked(now_ms);
    snap.soul_md = ReadFileUtf8(SoulPath()).value_or(std::string());
    snap.worldview_md = ReadFileUtf8(WorldviewPath()).value_or(std::string());
    snap.user_profile_md = ReadFileUtf8(UserProfilePath()).value_or(std::string());
    snap.workspace_dir = WorkspaceDirUtf8();
    snap.life_state = LoadLifeStateLocked(now_ms);
    snap.relationship = LoadRelationshipState(root_dir_);
    snap.episode_count = LoadEpisodesLocked().size();
    snap.milestone_count = LoadMilestonesLocked().size();
    snap.study_doc_count = LoadStudyIndexLocked().size();
    snap.diary_count = ListDiariesLocked().size();
    snap.card_count = LoadAllMemoryCards(root_dir_).size();
    snap.lexicon_count = LoadLexicon(root_dir_, now_ms).entries.size();
    snap.grep_miss_count = LoadGrepMisses(root_dir_, kMaxGrepMissEntries).size();
    return snap;
}

std::expected<CompanionPersona, std::string> CompanionStore::LoadPersona(std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return std::unexpected(s.error());
    return LoadPersonaLocked(now_ms);
}

std::expected<CompanionSnapshot, std::string> CompanionStore::UpdatePersonaAndSoul(
    const nlohmann::json& patch, std::int64_t now_ms) {
    if (!patch.is_object()) {
        return std::unexpected("companion update patch must be an object");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return std::unexpected(s.error());

    CompanionPersona p = LoadPersonaLocked(now_ms);
    bool prompt_changed = false;

    if (patch.contains("name") && patch["name"].is_string()) {
        const std::string v = Trim(platform::SanitizeExternalText(patch["name"].get<std::string>()));
        if (!v.empty() && v != p.name) {
            p.name = TruncateUtf8(v, 64);
            prompt_changed = true;
        }
    }
    if (patch.contains("userCallName") && patch["userCallName"].is_string()) {
        const std::string v =
            Trim(platform::SanitizeExternalText(patch["userCallName"].get<std::string>()));
        if (!v.empty() && v != p.user_call_name) {
            p.user_call_name = TruncateUtf8(v, 64);
            prompt_changed = true;
        }
    }
    if (patch.contains("language") && patch["language"].is_string()) {
        const std::string v = Trim(patch["language"].get<std::string>());
        if (!v.empty()) p.language = v;
    }
    if (patch.contains("relationshipStyle") && patch["relationshipStyle"].is_string()) {
        const std::string v =
            Trim(platform::SanitizeExternalText(patch["relationshipStyle"].get<std::string>()));
        if (!v.empty() && v != p.relationship_style) {
            p.relationship_style = TruncateUtf8(v, 300);
            prompt_changed = true;
        }
    }
    if (patch.contains("threadId") && patch["threadId"].is_string()) {
        p.thread_id = Trim(patch["threadId"].get<std::string>());
    }
    if (patch.contains("lifeLoopEnabled") && patch["lifeLoopEnabled"].is_boolean()) {
        p.life_loop_enabled = patch["lifeLoopEnabled"].get<bool>();
    }
    if (patch.contains("lifeTickMinutes") && patch["lifeTickMinutes"].is_number_integer()) {
        p.life_tick_minutes = ClampInt(static_cast<int>(patch["lifeTickMinutes"].get<std::int64_t>()), 5, 240);
    }
    if (patch.contains("quietHoursStart") && patch["quietHoursStart"].is_number_integer()) {
        p.quiet_hours_start = ClampInt(static_cast<int>(patch["quietHoursStart"].get<std::int64_t>()), 0, 23);
    }
    if (patch.contains("quietHoursEnd") && patch["quietHoursEnd"].is_number_integer()) {
        p.quiet_hours_end = ClampInt(static_cast<int>(patch["quietHoursEnd"].get<std::int64_t>()), 0, 23);
    }
    if (patch.contains("proactiveEnabled") && patch["proactiveEnabled"].is_boolean()) {
        p.proactive_enabled = patch["proactiveEnabled"].get<bool>();
    }
    if (patch.contains("proactiveCooldownMinutes") &&
        patch["proactiveCooldownMinutes"].is_number_integer()) {
        p.proactive_cooldown_minutes = ClampInt(
            static_cast<int>(patch["proactiveCooldownMinutes"].get<std::int64_t>()), 15, 1440);
    }
    if (patch.contains("proactiveDailyLimit") &&
        patch["proactiveDailyLimit"].is_number_integer()) {
        p.proactive_daily_limit =
            ClampInt(static_cast<int>(patch["proactiveDailyLimit"].get<std::int64_t>()), 0, 20);
    }
    if (patch.contains("dailyBackgroundCallLimit") &&
        patch["dailyBackgroundCallLimit"].is_number_integer()) {
        p.daily_background_call_limit = ClampInt(
            static_cast<int>(patch["dailyBackgroundCallLimit"].get<std::int64_t>()), 1, 200);
    }
    if (patch.contains("backgroundModel") && patch["backgroundModel"].is_object()) {
        p.background_model = BackgroundModelConfig::FromJson(patch["backgroundModel"]);
    }
    if (patch.contains("avatar") && patch["avatar"].is_object()) {
        p.avatar = AvatarPlaceholderConfig::FromJson(patch["avatar"]);
    }
    if (patch.contains("traits") && patch["traits"].is_object()) {
        p.traits = BigFiveTraits::FromJson(patch["traits"]);
        prompt_changed = true;
    }
    if (patch.contains("memoryToolsEnabled") && patch["memoryToolsEnabled"].is_boolean()) {
        const bool next = patch["memoryToolsEnabled"].get<bool>();
        if (next != p.memory_tools_enabled) {
            p.memory_tools_enabled = next;
            prompt_changed = true;
        }
    }
    if (patch.contains("onboardingCompleted") && patch["onboardingCompleted"].is_boolean()) {
        p.onboarding_completed = patch["onboardingCompleted"].get<bool>();
    }

    if (patch.contains("soulMd") && patch["soulMd"].is_string()) {
        const std::string next_soul = platform::SanitizeExternalText(patch["soulMd"].get<std::string>());
        const std::string old_soul = ReadFileUtf8(SoulPath()).value_or(std::string());
        if (next_soul != old_soul) {
            if (auto r = WriteFileAtomic(SoulPath(), next_soul); !r) {
                return std::unexpected(r.error());
            }
            prompt_changed = true;
        }
    }
    if (patch.contains("worldviewMd") && patch["worldviewMd"].is_string()) {
        const std::string next_wv =
            platform::SanitizeExternalText(patch["worldviewMd"].get<std::string>());
        const std::string old_wv = ReadFileUtf8(WorldviewPath()).value_or(std::string());
        if (next_wv != old_wv) {
            if (auto r = WriteFileAtomic(WorldviewPath(), next_wv); !r) {
                return std::unexpected(r.error());
            }
            prompt_changed = true;
        }
    }

    if (prompt_changed) {
        p.revision += 1;
    }
    p.updated_at_ms = now_ms;
    if (auto r = WriteFileAtomic(PersonaPath(), p.ToJson().dump(2)); !r) {
        return std::unexpected(r.error());
    }

    CompanionSnapshot snap;
    snap.persona = std::move(p);
    snap.soul_md = ReadFileUtf8(SoulPath()).value_or(std::string());
    snap.worldview_md = ReadFileUtf8(WorldviewPath()).value_or(std::string());
    snap.user_profile_md = ReadFileUtf8(UserProfilePath()).value_or(std::string());
    snap.workspace_dir = WorkspaceDirUtf8();
    snap.life_state = LoadLifeStateLocked(now_ms);
    snap.relationship = LoadRelationshipState(root_dir_);
    snap.episode_count = LoadEpisodesLocked().size();
    snap.milestone_count = LoadMilestonesLocked().size();
    snap.study_doc_count = LoadStudyIndexLocked().size();
    snap.diary_count = ListDiariesLocked().size();
    snap.card_count = LoadAllMemoryCards(root_dir_).size();
    snap.lexicon_count = LoadLexicon(root_dir_, now_ms).entries.size();
    snap.grep_miss_count = LoadGrepMisses(root_dir_, kMaxGrepMissEntries).size();
    return snap;
}

std::expected<void, std::string> CompanionStore::SetThreadId(const std::string& thread_id,
                                                             std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return s;
    CompanionPersona p = LoadPersonaLocked(now_ms);
    if (p.thread_id == thread_id) return {};
    p.thread_id = thread_id;
    p.updated_at_ms = now_ms;
    return WriteFileAtomic(PersonaPath(), p.ToJson().dump(2));
}

// ---------------------------------------------------------------------------
// 记忆层
// ---------------------------------------------------------------------------

std::expected<std::vector<EpisodeMemory>, std::string> CompanionStore::ListEpisodes(
    std::string_view query, std::size_t limit) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto items = LoadEpisodesLocked();
    if (!query.empty()) {
        std::vector<std::pair<double, EpisodeMemory>> scored;
        for (auto& m : items) {
            std::string hay = m.summary;
            for (const auto& t : m.tags) {
                hay.push_back(' ');
                hay += t;
            }
            const double rel = ScoreTextRelevance(query, hay);
            if (rel > 0.0 || m.pinned) {
                scored.emplace_back(rel + (m.pinned ? 0.5 : 0.0) + m.importance * 0.05,
                                    std::move(m));
            }
        }
        std::sort(scored.begin(), scored.end(), [](const auto& a, const auto& b) {
            if (a.first != b.first) return a.first > b.first;
            return a.second.updated_at_ms > b.second.updated_at_ms;
        });
        items.clear();
        for (auto& pair : scored) {
            items.push_back(std::move(pair.second));
        }
    } else {
        std::sort(items.begin(), items.end(), [](const EpisodeMemory& a, const EpisodeMemory& b) {
            if (a.pinned != b.pinned) return a.pinned > b.pinned;
            if (a.updated_at_ms != b.updated_at_ms) return a.updated_at_ms > b.updated_at_ms;
            return a.importance > b.importance;
        });
    }
    if (limit > 0 && items.size() > limit) {
        items.resize(limit);
    }
    return items;
}

std::expected<EpisodeMemory, std::string> CompanionStore::UpsertEpisode(EpisodeMemory memory,
                                                                        std::int64_t now_ms) {
    memory.summary = Trim(platform::SanitizeExternalText(memory.summary));
    if (memory.summary.empty()) {
        return std::unexpected("memory summary must not be empty");
    }
    memory.summary = TruncateUtf8(memory.summary, 600);
    memory.kind = NormalizeMemoryKind(memory.kind);
    memory.importance = ClampInt(memory.importance, 1, 5);
    if (!memory.id.empty() && !IsValidEntryId(memory.id)) {
        return std::unexpected("invalid memory id");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return std::unexpected(s.error());
    auto items = LoadEpisodesLocked();

    if (memory.id.empty()) {
        // 摘要完全相同的记忆直接刷新更新时间与重要性,避免重复堆积。
        for (auto& existing : items) {
            if (existing.summary == memory.summary) {
                existing.importance = std::max(existing.importance, memory.importance);
                existing.pinned = existing.pinned || memory.pinned;
                existing.updated_at_ms = now_ms;
                if (auto w = SaveEpisodesLocked(items); !w) return std::unexpected(w.error());
                return existing;
            }
        }
        memory.id = MakeId("mem", now_ms);
        memory.created_at_ms = now_ms;
        memory.updated_at_ms = now_ms;
        items.push_back(memory);
    } else {
        bool found = false;
        for (auto& existing : items) {
            if (existing.id == memory.id) {
                memory.created_at_ms = existing.created_at_ms > 0 ? existing.created_at_ms : now_ms;
                memory.updated_at_ms = now_ms;
                existing = memory;
                found = true;
                break;
            }
        }
        if (!found) {
            memory.created_at_ms = now_ms;
            memory.updated_at_ms = now_ms;
            items.push_back(memory);
        }
    }
    if (auto w = SaveEpisodesLocked(items); !w) return std::unexpected(w.error());
    return memory;
}

std::expected<bool, std::string> CompanionStore::DeleteEpisode(std::string_view id) {
    if (!IsValidEntryId(id)) {
        return std::unexpected("invalid memory id");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto items = LoadEpisodesLocked();
    const std::size_t before = items.size();
    items.erase(std::remove_if(items.begin(), items.end(),
                               [id](const EpisodeMemory& m) { return m.id == id; }),
                items.end());
    if (items.size() == before) {
        return false;
    }
    if (auto w = SaveEpisodesLocked(items); !w) return std::unexpected(w.error());
    return true;
}

std::expected<std::string, std::string> CompanionStore::ReadUserProfile() {
    std::lock_guard<std::mutex> lock(mutex_);
    return ReadFileUtf8(UserProfilePath()).value_or(std::string());
}

std::expected<void, std::string> CompanionStore::UpdateUserProfile(const std::string& markdown) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::error_code ec;
    std::filesystem::create_directories(MemoriesDir(), ec);
    return WriteFileAtomic(UserProfilePath(), platform::SanitizeExternalText(markdown));
}

std::expected<void, std::string> CompanionStore::AppendUserProfileBullets(
    const std::vector<std::string>& bullets) {
    if (bullets.empty()) return {};
    std::lock_guard<std::mutex> lock(mutex_);
    std::error_code ec;
    std::filesystem::create_directories(MemoriesDir(), ec);
    std::string current = ReadFileUtf8(UserProfilePath()).value_or(std::string("# 关于你\n"));
    bool changed = false;
    for (const auto& raw : bullets) {
        const std::string line = Trim(platform::SanitizeExternalText(raw));
        if (line.empty()) continue;
        if (current.find(line) != std::string::npos) continue;
        if (!current.empty() && current.back() != '\n') current.push_back('\n');
        if (line.rfind("- ", 0) == 0) {
            current += line;
        } else {
            current += "- " + line;
        }
        current.push_back('\n');
        changed = true;
    }
    if (!changed) return {};
    return WriteFileAtomic(UserProfilePath(), current);
}

std::expected<std::vector<Milestone>, std::string> CompanionStore::ListMilestones() {
    std::lock_guard<std::mutex> lock(mutex_);
    return LoadMilestonesLocked();
}

std::expected<Milestone, std::string> CompanionStore::UpsertMilestone(Milestone milestone,
                                                                      std::int64_t now_ms) {
    milestone.title = Trim(platform::SanitizeExternalText(milestone.title));
    if (milestone.title.empty()) {
        return std::unexpected("milestone title must not be empty");
    }
    milestone.title = TruncateUtf8(milestone.title, 160);
    milestone.note = TruncateUtf8(Trim(platform::SanitizeExternalText(milestone.note)), 600);
    if (milestone.date.empty()) {
        milestone.date = LocalDateString(now_ms);
    } else if (!IsValidDateKey(milestone.date)) {
        return std::unexpected("milestone date must be YYYY-MM-DD");
    }
    if (!milestone.id.empty() && !IsValidEntryId(milestone.id)) {
        return std::unexpected("invalid milestone id");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return std::unexpected(s.error());
    auto items = LoadMilestonesLocked();
    if (milestone.id.empty()) {
        milestone.id = MakeId("ms", now_ms);
        milestone.created_at_ms = now_ms;
        items.push_back(milestone);
    } else {
        bool found = false;
        for (auto& existing : items) {
            if (existing.id == milestone.id) {
                milestone.created_at_ms =
                    existing.created_at_ms > 0 ? existing.created_at_ms : now_ms;
                existing = milestone;
                found = true;
                break;
            }
        }
        if (!found) {
            milestone.created_at_ms = now_ms;
            items.push_back(milestone);
        }
    }
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& m : items) arr.push_back(m.ToJson());
    if (auto w = WriteFileAtomic(MilestonesPath(), arr.dump(2)); !w) {
        return std::unexpected(w.error());
    }
    return milestone;
}

std::expected<bool, std::string> CompanionStore::DeleteMilestone(std::string_view id) {
    if (!IsValidEntryId(id)) {
        return std::unexpected("invalid milestone id");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto items = LoadMilestonesLocked();
    const std::size_t before = items.size();
    items.erase(std::remove_if(items.begin(), items.end(),
                               [id](const Milestone& m) { return m.id == id; }),
                items.end());
    if (items.size() == before) return false;
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& m : items) arr.push_back(m.ToJson());
    if (auto w = WriteFileAtomic(MilestonesPath(), arr.dump(2)); !w) {
        return std::unexpected(w.error());
    }
    return true;
}

// ---------------------------------------------------------------------------
// 日记
// ---------------------------------------------------------------------------

std::expected<std::vector<DiaryEntrySummary>, std::string> CompanionStore::ListDiaries() {
    std::lock_guard<std::mutex> lock(mutex_);
    return ListDiariesLocked();
}

std::expected<std::string, std::string> CompanionStore::ReadDiary(std::string_view date) {
    if (!IsValidDateKey(date)) {
        return std::unexpected("diary date must be YYYY-MM-DD");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto path = DiaryDir() / (std::string(date) + ".md");
    auto content = ReadFileUtf8(path);
    if (!content.has_value()) {
        return std::unexpected("diary not found for " + std::string(date));
    }
    return *content;
}

std::expected<void, std::string> CompanionStore::WriteDiary(std::string_view date,
                                                            const std::string& content) {
    if (!IsValidDateKey(date)) {
        return std::unexpected("diary date must be YYYY-MM-DD");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    std::error_code ec;
    std::filesystem::create_directories(DiaryDir(), ec);
    const auto path = DiaryDir() / (std::string(date) + ".md");
    return WriteFileAtomic(path, platform::SanitizeExternalText(content));
}

// ---------------------------------------------------------------------------
// 研读书架
// ---------------------------------------------------------------------------

std::expected<AddStudyResult, std::string> CompanionStore::AddStudyText(
    const std::string& title, const std::string& source_kind, const std::string& source_ref,
    const std::string& raw_text, std::int64_t now_ms) {
    std::string normalized = Trim(platform::SanitizeExternalText(raw_text));
    if (normalized.empty()) {
        return std::unexpected("study material is empty");
    }
    if (normalized.size() > kMaxStudyRawBytes) {
        normalized = TruncateUtf8(normalized, kMaxStudyRawBytes);
    }
    const std::string sha = platform::Sha256Hex(normalized);

    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return std::unexpected(s.error());
    auto docs = LoadStudyIndexLocked();
    for (const auto& existing : docs) {
        if (existing.content_sha256 == sha) {
            return AddStudyResult{existing, true};
        }
    }

    auto chapters = SplitIntoChapters(normalized, 4000, 200);
    if (chapters.empty()) {
        return std::unexpected("study material contains no readable text");
    }

    StudyDocument doc;
    doc.doc_id = "doc-" + sha.substr(0, 12);
    doc.title = Trim(platform::SanitizeExternalText(title));
    if (doc.title.empty()) {
        doc.title = chapters.front().first;
    }
    doc.title = TruncateUtf8(doc.title, 160);
    doc.source_kind = NormalizeStudyKind(source_kind);
    doc.source_ref = TruncateUtf8(source_ref, 512);
    doc.content_sha256 = sha;
    doc.status = "queued";
    doc.total_chapters = static_cast<int>(chapters.size());
    doc.completed_chapters = 0;
    doc.created_at_ms = now_ms;
    doc.updated_at_ms = now_ms;

    const auto src_dir = StudySourceDir(doc.doc_id);
    const auto ch_dir = src_dir / "chapters";
    const auto notes_dir = StudyNotesDir(doc.doc_id);
    std::error_code ec;
    std::filesystem::create_directories(ch_dir, ec);
    std::filesystem::create_directories(notes_dir, ec);
    if (ec) {
        return std::unexpected("failed to create study directory: " + ec.message());
    }

    nlohmann::json toc = nlohmann::json::array();
    for (std::size_t i = 0; i < chapters.size(); ++i) {
        const int ch_num = static_cast<int>(i + 1);
        const std::string ch_file = ChapterFileName(ch_num);
        if (auto w = WriteFileAtomic(ch_dir / ch_file, chapters[i].second); !w) {
            return std::unexpected(w.error());
        }
        doc.chapter_titles.push_back(chapters[i].first);
        toc.push_back({{"index", ch_num}, {"title", chapters[i].first}, {"file", ch_file}});
    }
    if (auto w = WriteFileAtomic(src_dir / "toc.json", toc.dump(2)); !w) {
        return std::unexpected(w.error());
    }
    (void)WriteFileAtomic(notes_dir / "facts.md", "");
    (void)WriteFileAtomic(notes_dir / "reflections.md", "");
    (void)WriteFileAtomic(notes_dir / "summary.md", "");

    docs.push_back(doc);
    if (auto w = SaveStudyIndexLocked(docs); !w) {
        return std::unexpected(w.error());
    }
    (void)AppendTimelineLocked(
        TimelineEvent{"", "study", "新书入架：《" + doc.title + "》",
                      "共 " + std::to_string(doc.total_chapters) + " 节，等待研读", "", now_ms},
        now_ms);
    return AddStudyResult{doc, false};
}

std::expected<AddStudyResult, std::string> CompanionStore::AddStudyFromFile(
    const std::string& path_utf8, const std::optional<std::string>& title_opt,
    std::int64_t now_ms) {
    const std::filesystem::path file_path = platform::Utf8ToPath(path_utf8);
    std::error_code ec;
    if (!std::filesystem::exists(file_path, ec) || !std::filesystem::is_regular_file(file_path, ec)) {
        return std::unexpected("study file does not exist: " + path_utf8);
    }
    const auto raw = ReadFileUtf8(file_path);
    if (!raw.has_value()) {
        return std::unexpected("failed to read study file: " + path_utf8);
    }
    if (LooksBinary(*raw)) {
        return std::unexpected("binary file is not supported yet; please provide a text document");
    }

    std::string text = *raw;
    std::string extracted_title;
    const std::string ext = ToLowerAscii(platform::PathToUtf8(file_path.extension()));
    if (ext == ".html" || ext == ".htm") {
        text = StripHtmlToReadableText(text, &extracted_title);
    }
    std::string title = title_opt.has_value() ? Trim(*title_opt) : std::string();
    if (title.empty()) {
        title = !extracted_title.empty() ? extracted_title
                                         : platform::PathToUtf8(file_path.stem());
    }
    return AddStudyText(title, "file", path_utf8, text, now_ms);
}

std::expected<AddStudyResult, std::string> CompanionStore::AddStudyFromDirectory(
    const std::string& dir_utf8, const std::optional<std::string>& title_opt,
    std::int64_t now_ms) {
    const std::filesystem::path root = platform::Utf8ToPath(dir_utf8);
    std::error_code ec;
    if (!std::filesystem::exists(root, ec) || !std::filesystem::is_directory(root, ec)) {
        return std::unexpected("study directory does not exist: " + dir_utf8);
    }

    std::vector<std::filesystem::path> files;
    std::filesystem::recursive_directory_iterator it(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    while (it != end && files.size() < kMaxDirectoryFiles) {
        if (ec) {
            ec.clear();
            it.increment(ec);
            continue;
        }
        const std::string name = platform::PathToUtf8(it->path().filename());
        if (it->is_directory(ec)) {
            if (HasSkippedDirectoryName(name) || it.depth() >= kMaxDirectoryDepth) {
                it.disable_recursion_pending();
            }
        } else if (it->is_regular_file(ec) && IsReadableTextExtension(it->path())) {
            files.push_back(it->path());
        }
        it.increment(ec);
    }
    std::sort(files.begin(), files.end());

    if (files.empty()) {
        return std::unexpected("no readable text files found in directory: " + dir_utf8);
    }

    std::string combined;
    for (const auto& f : files) {
        if (combined.size() >= kMaxStudyRawBytes) break;
        const auto content = ReadFileUtf8(f);
        if (!content.has_value() || LooksBinary(*content)) continue;
        std::filesystem::path rel = std::filesystem::relative(f, root, ec);
        const std::string rel_utf8 = ec ? platform::PathToUtf8(f.filename()) : platform::PathToUtf8(rel);
        std::string body = *content;
        const std::string ext = ToLowerAscii(platform::PathToUtf8(f.extension()));
        if (ext == ".html" || ext == ".htm") {
            body = StripHtmlToReadableText(body);
        }
        combined += "# " + rel_utf8 + "\n\n" + Trim(body) + "\n\n";
    }
    if (Trim(combined).empty()) {
        return std::unexpected("directory contained no non-binary readable text");
    }
    std::string title = title_opt.has_value() ? Trim(*title_opt) : std::string();
    if (title.empty()) {
        title = platform::PathToUtf8(root.filename());
    }
    return AddStudyText(title, "directory", dir_utf8, combined, now_ms);
}

std::expected<std::vector<StudyDocument>, std::string> CompanionStore::ListStudyDocs() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto docs = LoadStudyIndexLocked();
    std::sort(docs.begin(), docs.end(), [](const StudyDocument& a, const StudyDocument& b) {
        return a.updated_at_ms > b.updated_at_ms;
    });
    return docs;
}

std::expected<StudyDetail, std::string> CompanionStore::ReadStudyDetail(std::string_view doc_id) {
    if (!IsValidEntryId(doc_id)) {
        return std::unexpected("invalid study docId");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto docs = LoadStudyIndexLocked();
    for (const auto& doc : docs) {
        if (doc.doc_id == doc_id) {
            const auto notes_dir = StudyNotesDir(doc_id);
            StudyDetail detail;
            detail.doc = doc;
            detail.facts_md = ReadFileUtf8(notes_dir / "facts.md").value_or(std::string());
            detail.reflections_md =
                ReadFileUtf8(notes_dir / "reflections.md").value_or(std::string());
            detail.summary_md = ReadFileUtf8(notes_dir / "summary.md").value_or(std::string());
            return detail;
        }
    }
    return std::unexpected("study document not found: " + std::string(doc_id));
}

std::expected<std::string, std::string> CompanionStore::ReadStudyChapter(
    std::string_view doc_id, int chapter_index_1based) {
    if (!IsValidEntryId(doc_id) || chapter_index_1based < 1) {
        return std::unexpected("invalid study docId or chapter index");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto path = StudySourceDir(doc_id) / "chapters" / ChapterFileName(chapter_index_1based);
    auto content = ReadFileUtf8(path);
    if (!content.has_value()) {
        return std::unexpected("chapter not found");
    }
    return *content;
}

std::expected<StudyDocument, std::string> CompanionStore::RecordChapterDigestion(
    std::string_view doc_id, int chapter_index_1based, const std::string& chapter_title,
    const std::string& facts_md_chunk, const std::string& reflection_md_chunk,
    const std::optional<std::string>& summary_md, std::int64_t now_ms) {
    if (!IsValidEntryId(doc_id)) {
        return std::unexpected("invalid study docId");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto docs = LoadStudyIndexLocked();
    for (auto& doc : docs) {
        if (doc.doc_id != doc_id) continue;
        const auto notes_dir = StudyNotesDir(doc_id);
        std::error_code ec;
        std::filesystem::create_directories(notes_dir, ec);

        const std::string heading =
            "第 " + std::to_string(chapter_index_1based) + " 节：" + chapter_title;
        if (!Trim(facts_md_chunk).empty()) {
            AppendMarkdownSection(notes_dir / "facts.md", heading, facts_md_chunk);
        }
        if (!Trim(reflection_md_chunk).empty()) {
            AppendMarkdownSection(notes_dir / "reflections.md", heading, reflection_md_chunk);
        }
        doc.completed_chapters =
            std::min(doc.total_chapters, std::max(doc.completed_chapters, chapter_index_1based));
        doc.last_error.clear();
        doc.updated_at_ms = now_ms;
        if (doc.completed_chapters >= doc.total_chapters) {
            doc.status = "completed";
            if (summary_md.has_value() && !Trim(*summary_md).empty()) {
                (void)WriteFileAtomic(notes_dir / "summary.md",
                                      platform::SanitizeExternalText(*summary_md));
            }
        } else {
            doc.status = "reading";
        }
        if (auto w = SaveStudyIndexLocked(docs); !w) {
            return std::unexpected(w.error());
        }
        const std::string tl_title = doc.status == "completed"
                                         ? "读完《" + doc.title + "》"
                                         : "研读《" + doc.title + "》(" +
                                               std::to_string(doc.completed_chapters) + "/" +
                                               std::to_string(doc.total_chapters) + ")";
        (void)AppendTimelineLocked(
            TimelineEvent{"", "study", tl_title,
                          TruncateUtf8(Trim(reflection_md_chunk.empty() ? facts_md_chunk
                                                                        : reflection_md_chunk),
                                       240),
                          "curious", now_ms},
            now_ms);
        return doc;
    }
    return std::unexpected("study document not found: " + std::string(doc_id));
}

std::expected<void, std::string> CompanionStore::SetStudyError(std::string_view doc_id,
                                                               const std::string& error_msg,
                                                               std::int64_t now_ms) {
    if (!IsValidEntryId(doc_id)) {
        return std::unexpected("invalid study docId");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto docs = LoadStudyIndexLocked();
    for (auto& doc : docs) {
        if (doc.doc_id != doc_id) continue;
        doc.last_error = TruncateUtf8(error_msg, 300);
        doc.updated_at_ms = now_ms;
        return SaveStudyIndexLocked(docs);
    }
    return std::unexpected("study document not found");
}

std::expected<bool, std::string> CompanionStore::RemoveStudyDoc(std::string_view doc_id) {
    if (!IsValidEntryId(doc_id)) {
        return std::unexpected("invalid study docId");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto docs = LoadStudyIndexLocked();
    const std::size_t before = docs.size();
    docs.erase(std::remove_if(docs.begin(), docs.end(),
                              [doc_id](const StudyDocument& d) { return d.doc_id == doc_id; }),
               docs.end());
    if (docs.size() == before) {
        return false;
    }
    if (auto w = SaveStudyIndexLocked(docs); !w) {
        return std::unexpected(w.error());
    }
    std::error_code ec;
    std::filesystem::remove_all(StudySourceDir(doc_id), ec);
    std::filesystem::remove_all(StudyNotesDir(doc_id), ec);
    return true;
}

std::expected<std::optional<StudyDocument>, std::string> CompanionStore::FindNextActiveStudyDoc(
    std::string_view preferred_doc_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto docs = LoadStudyIndexLocked();
    if (!preferred_doc_id.empty()) {
        for (const auto& d : docs) {
            if (d.doc_id == preferred_doc_id && d.completed_chapters < d.total_chapters &&
                d.status != "paused") {
                return std::optional<StudyDocument>(d);
            }
        }
    }
    for (const auto& d : docs) {
        if (d.status == "reading" && d.completed_chapters < d.total_chapters) {
            return std::optional<StudyDocument>(d);
        }
    }
    for (const auto& d : docs) {
        if (d.status == "queued" && d.completed_chapters < d.total_chapters) {
            return std::optional<StudyDocument>(d);
        }
    }
    return std::optional<StudyDocument>(std::nullopt);
}

// ---------------------------------------------------------------------------
// 生活节律与时间线
// ---------------------------------------------------------------------------

std::expected<LifeState, std::string> CompanionStore::LoadLifeState(std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return std::unexpected(s.error());
    return LoadLifeStateLocked(now_ms);
}

std::expected<void, std::string> CompanionStore::SaveLifeState(const LifeState& state) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::error_code ec;
    std::filesystem::create_directories(LifeDir(), ec);
    return WriteFileAtomic(LifeStatePath(), state.ToJson().dump(2));
}

std::expected<void, std::string> CompanionStore::AppendTimeline(TimelineEvent event,
                                                                std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return s;
    return AppendTimelineLocked(std::move(event), now_ms);
}

std::expected<std::vector<TimelineEvent>, std::string> CompanionStore::ListTimeline(
    std::size_t limit) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto events = LoadTimelineLocked();
    std::reverse(events.begin(), events.end());
    if (limit > 0 && events.size() > limit) {
        events.resize(limit);
    }
    return events;
}

// ---------------------------------------------------------------------------
// 卡片盒记忆、双语受控词表与社会学关系存储
// ---------------------------------------------------------------------------

std::expected<std::vector<MemoryCard>, std::string> CompanionStore::ListCards(std::size_t limit) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto cards = LoadAllMemoryCards(root_dir_);
    if (limit > 0 && cards.size() > limit) cards.resize(limit);
    return cards;
}

std::expected<std::pair<MemoryCard, std::vector<CardBacklink>>, std::string>
CompanionStore::ReadCard(std::string_view id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto card = LoadMemoryCardById(root_dir_, id);
    if (!card.has_value()) return std::unexpected(card.error());
    const auto all = LoadAllMemoryCards(root_dir_);
    const auto backlinks = BuildBacklinksMap(all);
    std::vector<CardBacklink> bl;
    if (auto it = backlinks.find(card->id); it != backlinks.end()) bl = it->second;
    return std::make_pair(std::move(*card), std::move(bl));
}

std::expected<MemoryCard, std::string> CompanionStore::UpsertCard(MemoryCard card,
                                                                  std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return std::unexpected(s.error());
    const bool is_new = card.id.empty() || !LoadMemoryCardById(root_dir_, card.id).has_value();
    auto saved = SaveMemoryCard(root_dir_, std::move(card), now_ms);
    if (!saved.has_value()) return std::unexpected(saved.error());
    if (is_new) {
        auto lex = LoadLexicon(root_dir_, now_ms);
        lex.cards_since_maintenance += 1;
        (void)SaveLexicon(root_dir_, lex);
        (void)AppendTimelineLocked(
            TimelineEvent{"", "memory", "沉淀记忆卡片：" + TruncateUtf8(saved->title, 48),
                          TruncateUtf8(saved->summary, 180), saved->mood_at_time, now_ms},
            now_ms);
    }
    return saved;
}

std::expected<bool, std::string> CompanionStore::DeleteCard(std::string_view id) {
    std::lock_guard<std::mutex> lock(mutex_);
    return DeleteMemoryCard(root_dir_, id);
}

std::expected<std::vector<CardSearchHit>, std::string> CompanionStore::SearchCards(
    std::string_view query, std::int64_t now_ms, std::size_t limit,
    tools::IRipgrepRunner* runner_override) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return std::unexpected(s.error());
    const auto lex = LoadLexicon(root_dir_, now_ms);
    const auto life = LoadLifeStateLocked(now_ms);
    return SearchMemoryCardsWithSpreading(root_dir_, query, lex, life.pad, now_ms, limit,
                                          runner_override);
}

std::expected<CardArchiveResult, std::string> CompanionStore::GrepArchive(
    std::string_view query, std::string_view scope, std::int64_t now_ms,
    std::size_t max_hits, tools::IRipgrepRunner* runner_override) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return std::unexpected(s.error());
    const auto lex = LoadLexicon(root_dir_, now_ms);
    return GrepCompanionArchive(root_dir_, query, scope, lex, max_hits, runner_override);
}

std::expected<LexiconStoreData, std::string> CompanionStore::GetLexicon(std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return std::unexpected(s.error());
    return LoadLexicon(root_dir_, now_ms);
}

std::expected<LexiconEntry, std::string> CompanionStore::UpsertLexicon(LexiconEntry entry,
                                                                       std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return std::unexpected(s.error());
    return UpsertLexiconEntry(root_dir_, std::move(entry), now_ms);
}

std::expected<bool, std::string> CompanionStore::DeleteLexicon(std::string_view id) {
    std::lock_guard<std::mutex> lock(mutex_);
    return DeleteLexiconEntry(root_dir_, id);
}

std::expected<LexiconMaintenanceReport, std::string> CompanionStore::MaintainLexiconStore(
    const std::vector<LexiconSuggestion>& suggestions, std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return std::unexpected(s.error());
    return MaintainLexicon(root_dir_, suggestions, now_ms);
}

std::expected<LexiconStoreData, std::string> CompanionStore::RollbackLexiconStore() {
    std::lock_guard<std::mutex> lock(mutex_);
    return RollbackLexicon(root_dir_);
}

std::vector<GrepMissRecord> CompanionStore::ListGrepMisses(std::size_t limit) {
    std::lock_guard<std::mutex> lock(mutex_);
    return LoadGrepMisses(root_dir_, limit);
}

std::expected<RelationshipState, std::string> CompanionStore::GetRelationship(
    std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return std::unexpected(s.error());
    return LoadRelationshipState(root_dir_);
}

std::expected<void, std::string> CompanionStore::SaveRelationship(const RelationshipState& rel,
                                                                  std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return s;
    return SaveRelationshipState(root_dir_, rel);
}

// ---------------------------------------------------------------------------
// 提示词拼装
// ---------------------------------------------------------------------------

std::expected<std::string, std::string> CompanionStore::BuildBaseSystemPrompt(std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return std::unexpected(s.error());
    const CompanionPersona p = LoadPersonaLocked(now_ms);
    const std::string soul = ReadFileUtf8(SoulPath()).value_or(kDefaultSoulMd);
    const std::string worldview = ReadFileUtf8(WorldviewPath()).value_or(kDefaultWorldviewMd);

    auto trait_pct = [](double v) {
        return std::to_string(static_cast<int>(std::clamp(v, 0.0, 1.0) * 100.0 + 0.5)) + "%";
    };

    std::string out;
    out += "你是「" + p.name + "」，用户希望你称呼对方为「" + p.user_call_name + "」。\n";
    out += "你们的关系基调：" + p.relationship_style + "。\n";
    out += "人格特质底色（Big Five）：开放性 " + trait_pct(p.traits.openness) +
           " · 尽责性 " + trait_pct(p.traits.conscientiousness) +
           " · 外向性 " + trait_pct(p.traits.extraversion) +
           " · 宜人性 " + trait_pct(p.traits.agreeableness) +
           " · 情绪稳定性 " + trait_pct(p.traits.stability) + "。\n\n";
    out += Trim(soul) + "\n\n";
    out += Trim(worldview) + "\n\n";
    out += "# 对话准则与健康边界\n\n";
    if (p.memory_tools_enabled) {
        out += "- 你可以使用只读记忆工具 `memory_grep` 与 `memory_open` 回翻自己的记忆卡片盒、日记与读书笔记；没有文件编辑或命令执行工具，不要假装改动代码或系统。\n";
    } else {
        out += "- 这是纯粹的陪伴与对话空间，你没有文件编辑或命令执行工具，不要假装执行了系统命令或改动代码。\n";
    }
    out += "- 每轮附带的「此刻背景」只用来帮你感知时间、情绪、关系阶段、回忆卡片与读书笔记；请自然融入表达，不要机械复述字段名或编号。\n";
    out += "- **低阿谀奉承与安全依恋**：有独立三观与温和异议能力，不因对方反驳立刻迎合改口；绝不使用愧疚留存、情感勒索或排斥对方现实社交的话术。\n";
    out += "- 察觉误解或踩到对方情绪点时，坦诚致歉、核对理解并尊重边界；对方情绪低落时先接住感受，再看是否需要建议。\n";
    return out;
}

std::expected<std::string, std::string> CompanionStore::BuildTurnContext(
    std::string_view user_query, std::int64_t now_ms, std::size_t max_bytes,
    tools::IRipgrepRunner* runner_override) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto s = EnsureSeededLocked(now_ms); !s) return std::unexpected(s.error());
    const LifeState life = LoadLifeStateLocked(now_ms);
    const RelationshipState rel = LoadRelationshipState(root_dir_);
    const LexiconStoreData lex = LoadLexicon(root_dir_, now_ms);
    const std::string profile = Trim(ReadFileUtf8(UserProfilePath()).value_or(std::string()));
    const auto milestones = LoadMilestonesLocked();
    const auto diaries = ListDiariesLocked();
    const auto episodes = LoadEpisodesLocked();
    const auto study_docs = LoadStudyIndexLocked();

    std::string out;
    out += "[此刻背景 — 仅供自然感知]\n";
    out += "当前时间: " + LocalDateTimeString(now_ms) + "\n";
    out += "当前心情: " + life.mood + " (" + life.expression_tag + ")";
    if (!life.current_activity.empty()) {
        out += "；正在做的事: " + life.current_activity;
    }
    out.push_back('\n');
    if (!life.inner_thought.empty()) {
        out += "内心念头: " + life.inner_thought + "\n";
    }
    out += BuildRelationalAndStrategyDirective(rel, life.pad, now_ms);

    if (!life.inner_thoughts.empty()) {
        std::size_t shown = 0;
        for (const auto& t : life.inner_thoughts) {
            if (t.shared) continue;
            if (shown == 0) out += "待分享的念头:\n";
            out += "- " + TruncateUtf8(t.content, 160) + "\n";
            if (++shown >= 2) break;
        }
    }
    if (!profile.empty()) {
        out += "\n关于对方:\n" + TruncateUtf8(profile, 800) + "\n";
    }
    if (!milestones.empty()) {
        out += "\n重要里程碑:\n";
        for (std::size_t i = 0; i < milestones.size() && i < 3; ++i) {
            out += "- " + milestones[i].date + " " + milestones[i].title;
            if (!milestones[i].note.empty()) {
                out += "（" + TruncateUtf8(milestones[i].note, 90) + "）";
            }
            out.push_back('\n');
        }
    }
    if (!diaries.empty()) {
        out += "\n最近一篇日记 (" + diaries.front().date + "):\n" +
               TruncateUtf8(diaries.front().preview, 260) + "\n";
    }

    // 优先使用卡片盒(rg + 双语词表 + ACT-R + 1 跳关联扩散),保留原始材料与当时思考。
    const auto card_hits =
        SearchMemoryCardsWithSpreading(root_dir_, user_query, lex, life.pad, now_ms, 5, runner_override);
    if (!card_hits.empty()) {
        std::vector<std::string> touched_ids;
        out += "\n浮现的记忆卡片:\n";
        for (const auto& h : card_hits) {
            out += "- [" + h.card.title + "]";
            if (h.match_kind == "spread" && !h.via_reason.empty()) {
                out += " (联想:" + TruncateUtf8(h.via_reason, 72) + ")";
            }
            out += "\n";
            const std::string raw = !h.card.raw_material.empty() ? h.card.raw_material : h.card.summary;
            out += "  原文: " + TruncateUtf8(raw, 200) + "\n";
            if (!h.card.thought_at_time.empty()) {
                out += "  当时思考: " + TruncateUtf8(h.card.thought_at_time, 180) + "\n";
            }
            touched_ids.push_back(h.card.id);
        }
        TouchCardAccess(root_dir_, touched_ids, now_ms);
    } else if (!episodes.empty()) {
        // 回退兼容旧版 episodes.jsonl。
        struct ScoredEpisode {
            double score = 0.0;
            const EpisodeMemory* ptr = nullptr;
        };
        std::vector<ScoredEpisode> scored_eps;
        for (const auto& ep : episodes) {
            std::string hay = ep.summary;
            for (const auto& t : ep.tags) {
                hay.push_back(' ');
                hay += t;
            }
            const double rel_sc = ScoreTextRelevance(user_query, hay);
            const double sc =
                rel_sc + (ep.pinned ? 0.8 : 0.0) + static_cast<double>(ep.importance) * 0.08;
            scored_eps.push_back({sc, &ep});
        }
        std::sort(scored_eps.begin(), scored_eps.end(), [](const auto& a, const auto& b) {
            if (a.score != b.score) return a.score > b.score;
            return a.ptr->updated_at_ms > b.ptr->updated_at_ms;
        });
        out += "\n想起来的回忆:\n";
        for (std::size_t i = 0; i < scored_eps.size() && i < 6; ++i) {
            out += "- " + TruncateUtf8(scored_eps[i].ptr->summary, 220) + "\n";
        }
    }

    const auto note_snippets =
        ExtractTopNoteSnippets(LibraryDir() / "notes", study_docs, user_query, 3);
    if (!note_snippets.empty()) {
        out += "\n读过的资料与想法:\n";
        for (const auto& sn : note_snippets) {
            out += "- " + sn + "\n";
        }
    }

    if (out.size() > max_bytes) {
        out = TruncateUtf8(out, max_bytes);
    }
    return out;
}

}  // namespace lubancode::companion
