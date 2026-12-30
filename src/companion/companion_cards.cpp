#include "companion/companion_cards.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>
#include <unordered_set>

#include "platform/atomic_write.hpp"
#include "platform/paths.hpp"
#include "platform/text_encoding.hpp"

namespace lubancode::companion {
namespace {

std::atomic<std::uint64_t> g_card_seq{1};

constexpr const char* kSectionRaw = "## 原始材料";
constexpr const char* kSectionThought = "## 当时的思考";
constexpr std::size_t kMaxAccessTimestamps = 16;

std::string Trim(std::string_view sv) {
    std::size_t s = 0;
    while (s < sv.size() && std::isspace(static_cast<unsigned char>(sv[s])) != 0) ++s;
    std::size_t e = sv.size();
    while (e > s && std::isspace(static_cast<unsigned char>(sv[e - 1])) != 0) --e;
    return std::string(sv.substr(s, e - s));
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

std::string YearMonthString(std::int64_t epoch_ms) {
    std::time_t tt = static_cast<std::time_t>((std::max)(std::int64_t{0}, epoch_ms) / 1000);
    std::tm tm{};
    if (!LocalTimeSafe(tt, tm)) return "2026-01";
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%04d-%02d", tm.tm_year + 1900, tm.tm_mon + 1);
    return std::string(buf);
}

std::string DateCompactString(std::int64_t epoch_ms) {
    std::time_t tt = static_cast<std::time_t>((std::max)(std::int64_t{0}, epoch_ms) / 1000);
    std::tm tm{};
    if (!LocalTimeSafe(tt, tm)) return "20260101-000000";
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d-%02d%02d%02d", tm.tm_year + 1900,
                  tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    return std::string(buf);
}

std::optional<std::string> ReadFileUtf8(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return std::nullopt;
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) return std::nullopt;
    return ss.str();
}

std::expected<void, std::string> WriteFileAtomic(const std::filesystem::path& path,
                                                 std::string_view content) {
    auto res = platform::AtomicWriteFile(path, content, platform::WriteDurability::AtomicVisibility);
    if (!res.has_value()) return std::unexpected(res.error().message);
    return {};
}

std::string JsonStringArrayYaml(const std::vector<std::string>& items) {
    return nlohmann::json(items).dump();
}

std::string JsonStringScalar(std::string_view s) {
    return nlohmann::json(std::string(s)).dump();
}

std::string UnquoteScalar(std::string_view raw) {
    std::string t = Trim(raw);
    if (t.empty()) return "";
    if (t.size() >= 2 && t.front() == '"' && t.back() == '"') {
        const auto parsed = nlohmann::json::parse(t, nullptr, false);
        if (parsed.is_string()) return parsed.get<std::string>();
    }
    if (t.size() >= 2 && t.front() == '\'' && t.back() == '\'') {
        return t.substr(1, t.size() - 2);
    }
    return t;
}

std::vector<std::string> ParseStringArrayValue(std::string_view raw) {
    std::vector<std::string> out;
    std::string t = Trim(raw);
    if (t.empty()) return out;
    const auto parsed = nlohmann::json::parse(t, nullptr, false);
    if (parsed.is_array()) {
        for (const auto& item : parsed) {
            if (item.is_string()) {
                std::string v = Trim(item.get<std::string>());
                if (!v.empty()) out.push_back(std::move(v));
            }
        }
        return out;
    }
    if (t.front() == '[' && t.back() == ']') {
        t = t.substr(1, t.size() - 2);
    }
    std::istringstream ss(t);
    std::string part;
    while (std::getline(ss, part, ',')) {
        std::string v = UnquoteScalar(part);
        if (!v.empty()) out.push_back(std::move(v));
    }
    return out;
}

std::vector<std::int64_t> ParseInt64ArrayValue(std::string_view raw) {
    std::vector<std::int64_t> out;
    const auto parsed = nlohmann::json::parse(Trim(raw), nullptr, false);
    if (parsed.is_array()) {
        for (const auto& item : parsed) {
            if (item.is_number_integer()) out.push_back(item.get<std::int64_t>());
        }
    }
    return out;
}

std::array<double, 3> ParsePadArrayValue(std::string_view raw) {
    std::array<double, 3> pad{0.15, -0.10, 0.10};
    const auto parsed = nlohmann::json::parse(Trim(raw), nullptr, false);
    if (parsed.is_array() && parsed.size() >= 3) {
        for (std::size_t i = 0; i < 3; ++i) {
            if (parsed[i].is_number()) pad[i] = std::clamp(parsed[i].get<double>(), -1.0, 1.0);
        }
    }
    return pad;
}

std::string MakeSlugAscii(std::string_view s) {
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c) != 0) out.push_back(static_cast<char>(std::tolower(c)));
        else if ((c == '-' || c == '_' || c == ' ') && !out.empty() && out.back() != '-') out.push_back('-');
        if (out.size() >= 20) break;
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    if (out.empty()) out = "note";
    return out;
}

std::string ReadJsonString(const nlohmann::json& j, const char* key,
                           const std::string& fallback = "") {
    if (!j.is_object() || !j.contains(key) || !j[key].is_string()) return fallback;
    return j[key].get<std::string>();
}

std::int64_t ReadJsonInt64(const nlohmann::json& j, const char* key, std::int64_t fallback = 0) {
    if (!j.is_object() || !j.contains(key) || !j[key].is_number_integer()) return fallback;
    return j[key].get<std::int64_t>();
}

bool ReadJsonBool(const nlohmann::json& j, const char* key, bool fallback = false) {
    if (!j.is_object() || !j.contains(key) || !j[key].is_boolean()) return fallback;
    return j[key].get<bool>();
}

std::vector<std::string> ReadJsonStringVec(const nlohmann::json& j, const char* key) {
    std::vector<std::string> out;
    if (!j.is_object() || !j.contains(key) || !j[key].is_array()) return out;
    for (const auto& item : j[key]) {
        if (item.is_string()) {
            std::string v = Trim(item.get<std::string>());
            if (!v.empty()) out.push_back(std::move(v));
        }
    }
    return out;
}

std::string TruncateUtf8Safe(std::string_view text, std::size_t max_bytes) {
    if (text.size() <= max_bytes) return std::string(text);
    std::size_t end = max_bytes;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) {
        --end;
    }
    return std::string(text.substr(0, end));
}

std::string ClassifyArchiveTarget(const std::filesystem::path& companion_root,
                                  const std::filesystem::path& file_path,
                                  std::string& out_scope, std::string& out_rel) {
    std::error_code ec;
    const auto rel = std::filesystem::relative(file_path, companion_root, ec);
    out_rel = ec ? platform::PathToUtf8(file_path.filename()) : platform::PathToUtf8(rel);
    std::replace(out_rel.begin(), out_rel.end(), '\\', '/');
    if (out_rel.rfind("memories/cards/", 0) == 0) {
        out_scope = "cards";
        return platform::PathToUtf8(file_path.stem());
    }
    if (out_rel.rfind("diary/", 0) == 0) {
        out_scope = "diary";
        return "diary:" + platform::PathToUtf8(file_path.stem());
    }
    if (out_rel.rfind("library/notes/", 0) == 0) {
        out_scope = "study";
        const auto parent = file_path.parent_path();
        return "study:" + platform::PathToUtf8(parent.filename());
    }
    out_scope = "cards";
    return platform::PathToUtf8(file_path.stem());
}

std::vector<std::filesystem::path> ResolveScopeRoots(const std::filesystem::path& companion_root,
                                                     std::string_view scope) {
    std::vector<std::filesystem::path> roots;
    if (scope == "cards" || scope == "all" || scope.empty()) {
        roots.push_back(CardsDir(companion_root));
    }
    if (scope == "diary" || scope == "all" || scope.empty()) {
        roots.push_back(companion_root / "diary");
    }
    if (scope == "study" || scope == "all" || scope.empty()) {
        roots.push_back(companion_root / "library" / "notes");
    }
    return roots;
}

bool LineMatchesAnyTerm(std::string_view line_lower,
                        const std::vector<std::string>& terms_lower,
                        std::size_t raw_count,
                        bool& out_exact) {
    out_exact = false;
    bool hit = false;
    for (std::size_t i = 0; i < terms_lower.size(); ++i) {
        if (terms_lower[i].empty()) continue;
        if (line_lower.find(terms_lower[i]) != std::string_view::npos) {
            hit = true;
            if (i < raw_count) {
                out_exact = true;
                return true;
            }
        }
    }
    return hit;
}

std::vector<ArchiveGrepHit> FallbackScanArchive(const std::filesystem::path& companion_root,
                                                const std::vector<std::filesystem::path>& roots,
                                                const ExpandedQuery& expanded,
                                                std::size_t max_hits) {
    std::vector<ArchiveGrepHit> hits;
    std::vector<std::string> terms_lower;
    terms_lower.reserve(expanded.expanded_terms.size());
    for (const auto& t : expanded.expanded_terms) terms_lower.push_back(ToLowerAscii(t));
    if (terms_lower.empty()) return hits;

    for (const auto& root : roots) {
        std::error_code ec;
        if (!std::filesystem::exists(root, ec) || ec) continue;
        for (std::filesystem::recursive_directory_iterator it(root, ec), end;
             it != end && hits.size() < max_hits; it.increment(ec)) {
            if (ec) {
                ec.clear();
                continue;
            }
            if (!it->is_regular_file(ec) || ec) continue;
            if (it->path().extension() != ".md" && it->path().extension() != ".txt") continue;
            const auto content = ReadFileUtf8(it->path());
            if (!content.has_value()) continue;
            std::string scope;
            std::string rel;
            const std::string target_id = ClassifyArchiveTarget(companion_root, it->path(), scope, rel);
            std::istringstream ss(*content);
            std::string line;
            long long lineno = 0;
            while (std::getline(ss, line) && hits.size() < max_hits) {
                ++lineno;
                bool exact = false;
                if (LineMatchesAnyTerm(ToLowerAscii(line), terms_lower, expanded.raw_tokens.size(), exact)) {
                    ArchiveGrepHit h;
                    h.target_id = target_id;
                    h.scope = scope;
                    h.rel_path = rel;
                    h.line_number = lineno;
                    h.snippet = TruncateUtf8Safe(Trim(line), 220);
                    h.exact_match = exact;
                    hits.push_back(std::move(h));
                }
            }
        }
    }
    return hits;
}

double PadCongruenceBonus(const PadMood& current, const std::array<double, 3>& card_pad) {
    const double dp = current.p - card_pad[0];
    const double da = current.a - card_pad[1];
    const double dd = current.d - card_pad[2];
    const double dist = std::sqrt(dp * dp + da * da + dd * dd);
    // 距离 [0, 3.46],映射到小幅加权 [0, 0.14],绝不压过核心相关与置顶记忆。
    return (std::max)(0.0, 0.14 * (1.0 - dist / 2.5));
}

}  // namespace

bool IsValidCardId(std::string_view id) {
    if (id.empty() || id.size() > 96) return false;
    for (unsigned char c : id) {
        if (std::isalnum(c) == 0 && c != '_' && c != '-') return false;
    }
    return true;
}

bool IsValidCardLinkRel(std::string_view rel) {
    return rel == "echoes" || rel == "evolves" || rel == "supersedes" ||
           rel == "contrasts" || rel == "resolves" || rel == "inspired_by";
}

bool IsValidCardKind(std::string_view kind) {
    return kind == "episode" || kind == "promise" || kind == "preference" ||
           kind == "insight" || kind == "shared_symbol" || kind == "repair";
}

nlohmann::json CardLink::ToJson() const {
    return nlohmann::json{{"to", to}, {"rel", rel}, {"reason", reason}};
}

CardLink CardLink::FromJson(const nlohmann::json& j) {
    CardLink l;
    l.to = ReadJsonString(j, "to");
    l.rel = ReadJsonString(j, "rel", "echoes");
    if (!IsValidCardLinkRel(l.rel)) l.rel = "echoes";
    l.reason = ReadJsonString(j, "reason");
    return l;
}

nlohmann::json CardBacklink::ToJson() const {
    return nlohmann::json{{"fromId", from_id}, {"rel", rel}, {"reason", reason}};
}

nlohmann::json MemoryCard::ToJson(const std::vector<CardBacklink>* backlinks) const {
    nlohmann::json link_arr = nlohmann::json::array();
    for (const auto& l : links) link_arr.push_back(l.ToJson());
    nlohmann::json back_arr = nlohmann::json::array();
    if (backlinks != nullptr) {
        for (const auto& b : *backlinks) back_arr.push_back(b.ToJson());
    }
    return nlohmann::json{
        {"id", id},
        {"createdAtMs", created_at_ms},
        {"updatedAtMs", updated_at_ms},
        {"kind", kind},
        {"title", title},
        {"summary", summary},
        {"rawMaterial", raw_material},
        {"thoughtAtTime", thought_at_time},
        {"moodAtTime", mood_at_time},
        {"padAtTime", {pad_at_time[0], pad_at_time[1], pad_at_time[2]}},
        {"importance", importance},
        {"pinned", pinned},
        {"tags", tags},
        {"keywordsZh", keywords_zh},
        {"keywordsEn", keywords_en},
        {"supersedes", supersedes},
        {"links", std::move(link_arr)},
        {"backlinks", std::move(back_arr)},
        {"accessTimestamps", access_timestamps},
        {"sourceTurnId", source_turn_id},
    };
}

MemoryCard MemoryCard::FromJson(const nlohmann::json& j) {
    MemoryCard c;
    c.id = ReadJsonString(j, "id");
    c.created_at_ms = ReadJsonInt64(j, "createdAtMs", 0);
    c.updated_at_ms = ReadJsonInt64(j, "updatedAtMs", 0);
    c.kind = ReadJsonString(j, "kind", "episode");
    if (!IsValidCardKind(c.kind)) c.kind = "episode";
    c.title = ReadJsonString(j, "title");
    c.summary = ReadJsonString(j, "summary");
    c.raw_material = ReadJsonString(j, "rawMaterial");
    c.thought_at_time = ReadJsonString(j, "thoughtAtTime");
    c.mood_at_time = ReadJsonString(j, "moodAtTime", "calm");
    if (j.is_object() && j.contains("padAtTime") && j["padAtTime"].is_array() &&
        j["padAtTime"].size() >= 3) {
        for (std::size_t i = 0; i < 3; ++i) {
            if (j["padAtTime"][i].is_number()) {
                c.pad_at_time[i] = std::clamp(j["padAtTime"][i].get<double>(), -1.0, 1.0);
            }
        }
    }
    c.importance = std::clamp(static_cast<int>(ReadJsonInt64(j, "importance", 3)), 1, 5);
    c.pinned = ReadJsonBool(j, "pinned", false);
    c.tags = ReadJsonStringVec(j, "tags");
    c.keywords_zh = ReadJsonStringVec(j, "keywordsZh");
    c.keywords_en = ReadJsonStringVec(j, "keywordsEn");
    c.supersedes = ReadJsonStringVec(j, "supersedes");
    if (j.is_object() && j.contains("links") && j["links"].is_array()) {
        for (const auto& item : j["links"]) {
            if (item.is_object()) {
                auto l = CardLink::FromJson(item);
                if (!l.to.empty()) c.links.push_back(std::move(l));
            }
        }
    }
    if (j.is_object() && j.contains("accessTimestamps") && j["accessTimestamps"].is_array()) {
        for (const auto& ts : j["accessTimestamps"]) {
            if (ts.is_number_integer()) c.access_timestamps.push_back(ts.get<std::int64_t>());
        }
    }
    c.source_turn_id = ReadJsonString(j, "sourceTurnId");
    return c;
}

nlohmann::json ArchiveGrepHit::ToJson() const {
    return nlohmann::json{
        {"targetId", target_id},
        {"scope", scope},
        {"relPath", rel_path},
        {"lineNumber", line_number},
        {"snippet", snippet},
        {"exactMatch", exact_match},
        {"linkCount", link_count},
    };
}

nlohmann::json CardSearchHit::ToJson() const {
    return nlohmann::json{
        {"card", card.ToJson(&backlinks)},
        {"score", score},
        {"matchKind", match_kind},
        {"viaCardId", via_card_id},
        {"viaReason", via_reason},
    };
}

std::string SerializeMemoryCardMarkdown(const MemoryCard& card) {
    std::ostringstream ss;
    ss << "---\n";
    ss << "id: " << JsonStringScalar(card.id) << "\n";
    ss << "created_at_ms: " << card.created_at_ms << "\n";
    ss << "updated_at_ms: " << card.updated_at_ms << "\n";
    ss << "kind: " << JsonStringScalar(card.kind) << "\n";
    ss << "title: " << JsonStringScalar(card.title) << "\n";
    ss << "summary: " << JsonStringScalar(card.summary) << "\n";
    ss << "mood_at_time: " << JsonStringScalar(card.mood_at_time) << "\n";
    ss << "pad_at_time: [" << card.pad_at_time[0] << ", " << card.pad_at_time[1] << ", "
       << card.pad_at_time[2] << "]\n";
    ss << "importance: " << std::clamp(card.importance, 1, 5) << "\n";
    ss << "pinned: " << (card.pinned ? "true" : "false") << "\n";
    ss << "tags: " << JsonStringArrayYaml(card.tags) << "\n";
    ss << "keywords_zh: " << JsonStringArrayYaml(card.keywords_zh) << "\n";
    ss << "keywords_en: " << JsonStringArrayYaml(card.keywords_en) << "\n";
    ss << "supersedes: " << JsonStringArrayYaml(card.supersedes) << "\n";
    ss << "access_timestamps: " << nlohmann::json(card.access_timestamps).dump() << "\n";
    ss << "source_turn_id: " << JsonStringScalar(card.source_turn_id) << "\n";
    if (card.links.empty()) {
        ss << "links: []\n";
    } else {
        ss << "links:\n";
        for (const auto& l : card.links) {
            ss << "  - to: " << JsonStringScalar(l.to) << "\n";
            ss << "    rel: " << JsonStringScalar(l.rel) << "\n";
            ss << "    reason: " << JsonStringScalar(l.reason) << "\n";
        }
    }
    ss << "---\n\n";
    ss << kSectionRaw << "\n";
    ss << Trim(card.raw_material) << "\n\n";
    ss << kSectionThought << "\n";
    ss << Trim(card.thought_at_time) << "\n";
    return ss.str();
}

std::expected<MemoryCard, std::string> ParseMemoryCardMarkdown(
    std::string_view markdown, std::string_view fallback_id) {
    MemoryCard card;
    card.id = std::string(fallback_id);

    std::string_view body = markdown;
    if (markdown.rfind("---", 0) == 0) {
        std::size_t line_end = markdown.find('\n');
        if (line_end != std::string_view::npos) {
            std::size_t close = markdown.find("\n---", line_end);
            if (close != std::string_view::npos) {
                std::string_view fm = markdown.substr(line_end + 1, close - (line_end + 1));
                std::size_t body_start = markdown.find('\n', close + 4);
                body = (body_start == std::string_view::npos) ? std::string_view{}
                                                              : markdown.substr(body_start + 1);

                std::istringstream fs{std::string(fm)};
                std::string line;
                bool in_links = false;
                CardLink cur_link;
                bool has_cur_link = false;
                auto flush_link = [&]() {
                    if (has_cur_link && !cur_link.to.empty()) {
                        card.links.push_back(cur_link);
                    }
                    cur_link = CardLink{};
                    has_cur_link = false;
                };

                while (std::getline(fs, line)) {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (Trim(line).empty()) continue;
                    if (in_links && (line.rfind("  - ", 0) == 0 || line.rfind("- ", 0) == 0)) {
                        flush_link();
                        has_cur_link = true;
                        std::string item = Trim(line.substr(line.find('-') + 1));
                        if (item.rfind("to:", 0) == 0) {
                            cur_link.to = UnquoteScalar(item.substr(3));
                        }
                        continue;
                    }
                    if (in_links && (line.rfind("    ", 0) == 0 || line.rfind("  ", 0) == 0)) {
                        std::string item = Trim(line);
                        if (item.rfind("to:", 0) == 0) cur_link.to = UnquoteScalar(item.substr(3));
                        else if (item.rfind("rel:", 0) == 0) {
                            std::string rel = UnquoteScalar(item.substr(4));
                            cur_link.rel = IsValidCardLinkRel(rel) ? rel : "echoes";
                        } else if (item.rfind("reason:", 0) == 0) {
                            cur_link.reason = UnquoteScalar(item.substr(7));
                        }
                        continue;
                    }
                    if (in_links) {
                        flush_link();
                        in_links = false;
                    }
                    const std::size_t colon = line.find(':');
                    if (colon == std::string::npos) continue;
                    const std::string key = Trim(line.substr(0, colon));
                    const std::string val = Trim(line.substr(colon + 1));
                    if (key == "id") card.id = UnquoteScalar(val);
                    else if (key == "created_at_ms") {
                        try { card.created_at_ms = std::stoll(val); } catch (...) {}
                    } else if (key == "updated_at_ms") {
                        try { card.updated_at_ms = std::stoll(val); } catch (...) {}
                    } else if (key == "kind") {
                        std::string k = UnquoteScalar(val);
                        card.kind = IsValidCardKind(k) ? k : "episode";
                    } else if (key == "title") card.title = UnquoteScalar(val);
                    else if (key == "summary") card.summary = UnquoteScalar(val);
                    else if (key == "mood_at_time") card.mood_at_time = UnquoteScalar(val);
                    else if (key == "pad_at_time") card.pad_at_time = ParsePadArrayValue(val);
                    else if (key == "importance") {
                        try { card.importance = std::clamp(std::stoi(val), 1, 5); } catch (...) {}
                    } else if (key == "pinned") {
                        card.pinned = (val == "true" || val == "1");
                    } else if (key == "tags") card.tags = ParseStringArrayValue(val);
                    else if (key == "keywords_zh") card.keywords_zh = ParseStringArrayValue(val);
                    else if (key == "keywords_en") card.keywords_en = ParseStringArrayValue(val);
                    else if (key == "supersedes") card.supersedes = ParseStringArrayValue(val);
                    else if (key == "access_timestamps") card.access_timestamps = ParseInt64ArrayValue(val);
                    else if (key == "source_turn_id") card.source_turn_id = UnquoteScalar(val);
                    else if (key == "links") {
                        if (val != "[]") in_links = true;
                    }
                }
                flush_link();
            }
        }
    }

    const std::size_t raw_pos = body.find(kSectionRaw);
    const std::size_t thought_pos = body.find(kSectionThought);
    if (raw_pos != std::string_view::npos && thought_pos != std::string_view::npos &&
        thought_pos > raw_pos) {
        const std::size_t raw_body_start = raw_pos + std::string_view(kSectionRaw).size();
        card.raw_material = Trim(body.substr(raw_body_start, thought_pos - raw_body_start));
        const std::size_t th_body_start = thought_pos + std::string_view(kSectionThought).size();
        card.thought_at_time = Trim(body.substr(th_body_start));
    } else if (raw_pos != std::string_view::npos) {
        card.raw_material = Trim(body.substr(raw_pos + std::string_view(kSectionRaw).size()));
    } else {
        card.raw_material = Trim(body);
    }

    if (card.id.empty() || !IsValidCardId(card.id)) {
        return std::unexpected("memory card missing valid id");
    }
    if (card.summary.empty()) {
        card.summary = !card.title.empty() ? card.title : TruncateUtf8Safe(card.raw_material, 120);
    }
    return card;
}

double ComputeActRActivation(const std::vector<std::int64_t>& access_timestamps,
                             std::int64_t created_at_ms, std::int64_t now_ms,
                             int importance, bool pinned, double pad_salience) {
    // 情绪显著性与重要性越强,衰减率 d 越小("闪光灯记忆"更持久)。
    const double imp_norm = std::clamp(static_cast<double>(importance), 1.0, 5.0) / 5.0;
    const double sal = std::clamp(pad_salience, 0.0, 1.0);
    const double decay = std::clamp(0.50 - 0.18 * imp_norm - 0.16 * sal - (pinned ? 0.10 : 0.0),
                                    0.08, 0.55);

    double sum = 0.0;
    auto add_ts = [&](std::int64_t ts) {
        const double hours = (std::max)(0.25, static_cast<double>((std::max)(std::int64_t{0}, now_ms - ts)) / 3600000.0);
        sum += std::pow(hours, -decay);
    };
    if (access_timestamps.empty()) {
        add_ts(created_at_ms > 0 ? created_at_ms : now_ms);
    } else {
        for (const auto ts : access_timestamps) add_ts(ts);
    }
    const double base_level = std::log((std::max)(1e-4, sum));
    // 归一化到友好正区间用于叠加检索分值。
    return std::clamp(0.35 + 0.12 * base_level + 0.10 * imp_norm + (pinned ? 0.65 : 0.0),
                      0.0, 1.8);
}

std::filesystem::path CardsDir(const std::filesystem::path& companion_root) {
    return companion_root / "memories" / "cards";
}

std::expected<MemoryCard, std::string> SaveMemoryCard(
    const std::filesystem::path& companion_root, MemoryCard card, std::int64_t now_ms) {
    card.created_at_ms = card.created_at_ms > 0 ? card.created_at_ms : now_ms;
    card.updated_at_ms = now_ms;
    if (!IsValidCardKind(card.kind)) card.kind = "episode";
    card.importance = std::clamp(card.importance, 1, 5);
    if (card.id.empty()) {
        const std::uint64_t seq = g_card_seq.fetch_add(1, std::memory_order_relaxed);
        card.id = "mem-" + DateCompactString(card.created_at_ms) + "-" +
                  MakeSlugAscii(card.title.empty() ? card.summary : card.title) + "-" +
                  std::to_string(seq);
    }
    if (!IsValidCardId(card.id)) {
        return std::unexpected("invalid memory card id");
    }
    if (card.title.empty()) {
        card.title = TruncateUtf8Safe(!card.summary.empty() ? card.summary : card.raw_material, 64);
    }
    if (card.summary.empty()) {
        card.summary = TruncateUtf8Safe(card.raw_material, 140);
    }
    card.raw_material = platform::SanitizeExternalText(card.raw_material);
    card.thought_at_time = platform::SanitizeExternalText(card.thought_at_time);
    card.summary = platform::SanitizeExternalText(card.summary);
    card.title = platform::SanitizeExternalText(card.title);
    if (card.access_timestamps.empty()) {
        card.access_timestamps.push_back(card.created_at_ms);
    }

    // 若已存在同 id 卡片则原位覆写(保留原 YYYY-MM 目录)。
    std::filesystem::path target_path;
    const auto base = CardsDir(companion_root);
    std::error_code ec;
    if (std::filesystem::exists(base, ec) && !ec) {
        for (std::filesystem::recursive_directory_iterator it(base, ec), end;
             it != end; it.increment(ec)) {
            if (ec) {
                ec.clear();
                continue;
            }
            if (it->is_regular_file(ec) && it->path().extension() == ".md" &&
                platform::PathToUtf8(it->path().stem()) == card.id) {
                target_path = it->path();
                break;
            }
        }
    }
    if (target_path.empty()) {
        const auto ym_dir = base / YearMonthString(card.created_at_ms);
        std::filesystem::create_directories(ym_dir, ec);
        target_path = ym_dir / (card.id + ".md");
    }
    if (auto w = WriteFileAtomic(target_path, SerializeMemoryCardMarkdown(card)); !w) {
        return std::unexpected(w.error());
    }
    return card;
}

std::expected<MemoryCard, std::string> LoadMemoryCardById(
    const std::filesystem::path& companion_root, std::string_view id) {
    if (!IsValidCardId(id)) {
        return std::unexpected("invalid memory card id");
    }
    const auto base = CardsDir(companion_root);
    std::error_code ec;
    if (!std::filesystem::exists(base, ec) || ec) {
        return std::unexpected("memory card not found");
    }
    for (std::filesystem::recursive_directory_iterator it(base, ec), end;
         it != end; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        if (it->is_regular_file(ec) && it->path().extension() == ".md" &&
            platform::PathToUtf8(it->path().stem()) == id) {
            auto raw = ReadFileUtf8(it->path());
            if (!raw.has_value()) return std::unexpected("failed to read memory card");
            return ParseMemoryCardMarkdown(*raw, id);
        }
    }
    return std::unexpected("memory card not found: " + std::string(id));
}

std::expected<bool, std::string> DeleteMemoryCard(
    const std::filesystem::path& companion_root, std::string_view id) {
    if (!IsValidCardId(id)) {
        return std::unexpected("invalid memory card id");
    }
    const auto base = CardsDir(companion_root);
    std::error_code ec;
    if (!std::filesystem::exists(base, ec) || ec) return false;
    for (std::filesystem::recursive_directory_iterator it(base, ec), end;
         it != end; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        if (it->is_regular_file(ec) && it->path().extension() == ".md" &&
            platform::PathToUtf8(it->path().stem()) == id) {
            std::filesystem::remove(it->path(), ec);
            if (ec) return std::unexpected(ec.message());
            return true;
        }
    }
    return false;
}

std::vector<MemoryCard> LoadAllMemoryCards(const std::filesystem::path& companion_root) {
    std::vector<MemoryCard> cards;
    const auto base = CardsDir(companion_root);
    std::error_code ec;
    if (!std::filesystem::exists(base, ec) || ec) return cards;
    for (std::filesystem::recursive_directory_iterator it(base, ec), end;
         it != end; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        if (!it->is_regular_file(ec) || it->path().extension() != ".md") continue;
        const auto raw = ReadFileUtf8(it->path());
        if (!raw.has_value()) continue;
        const std::string stem = platform::PathToUtf8(it->path().stem());
        if (auto parsed = ParseMemoryCardMarkdown(*raw, stem); parsed.has_value()) {
            cards.push_back(std::move(*parsed));
        }
    }
    std::sort(cards.begin(), cards.end(), [](const MemoryCard& a, const MemoryCard& b) {
        return a.created_at_ms > b.created_at_ms;
    });
    return cards;
}

std::unordered_map<std::string, std::vector<CardBacklink>> BuildBacklinksMap(
    const std::vector<MemoryCard>& cards) {
    std::unordered_map<std::string, std::vector<CardBacklink>> back;
    for (const auto& c : cards) {
        for (const auto& l : c.links) {
            back[l.to].push_back(CardBacklink{c.id, l.rel, l.reason});
        }
        for (const auto& old_id : c.supersedes) {
            back[old_id].push_back(CardBacklink{c.id, "supersedes", "更新自较新记忆"});
        }
    }
    return back;
}

void TouchCardAccess(const std::filesystem::path& companion_root,
                     const std::vector<std::string>& card_ids, std::int64_t now_ms) {
    for (const auto& id : card_ids) {
        auto card = LoadMemoryCardById(companion_root, id);
        if (!card.has_value()) continue;
        card->access_timestamps.push_back(now_ms);
        if (card->access_timestamps.size() > kMaxAccessTimestamps) {
            card->access_timestamps.erase(
                card->access_timestamps.begin(),
                card->access_timestamps.begin() +
                    static_cast<std::ptrdiff_t>(card->access_timestamps.size() - kMaxAccessTimestamps));
        }
        (void)SaveMemoryCard(companion_root, std::move(*card), card->updated_at_ms > 0 ? card->updated_at_ms : now_ms);
    }
}

int MigrateLegacyEpisodesJsonIfNeeded(const std::filesystem::path& companion_root,
                                      const std::vector<nlohmann::json>& legacy_episodes,
                                      std::int64_t now_ms) {
    if (legacy_episodes.empty()) return 0;
    const auto existing = LoadAllMemoryCards(companion_root);
    std::unordered_set<std::string> seen;
    for (const auto& c : existing) seen.insert(c.id);

    int migrated = 0;
    for (const auto& j : legacy_episodes) {
        if (!j.is_object()) continue;
        const std::string id = ReadJsonString(j, "id");
        if (id.empty() || !IsValidCardId(id) || seen.count(id) > 0) continue;
        const std::string summary = Trim(ReadJsonString(j, "summary"));
        if (summary.empty()) continue;
        MemoryCard card;
        card.id = id;
        card.created_at_ms = ReadJsonInt64(j, "createdAtMs", now_ms);
        card.updated_at_ms = ReadJsonInt64(j, "updatedAtMs", card.created_at_ms);
        const std::string k = ReadJsonString(j, "kind", "episode");
        card.kind = IsValidCardKind(k) ? k : (k == "reflection" ? "insight" : "episode");
        card.title = TruncateUtf8Safe(summary, 56);
        card.summary = summary;
        card.raw_material = summary;
        card.thought_at_time = "（自旧版情景记忆平滑迁移）";
        card.importance = std::clamp(static_cast<int>(ReadJsonInt64(j, "importance", 3)), 1, 5);
        card.pinned = ReadJsonBool(j, "pinned", false);
        card.tags = ReadJsonStringVec(j, "tags");
        card.source_turn_id = ReadJsonString(j, "sourceTurnId");
        if (SaveMemoryCard(companion_root, std::move(card), card.updated_at_ms).has_value()) {
            seen.insert(id);
            ++migrated;
        }
    }
    return migrated;
}

CardArchiveResult GrepCompanionArchive(
    const std::filesystem::path& companion_root, std::string_view query,
    std::string_view scope, const LexiconStoreData& lexicon,
    std::size_t max_hits, tools::IRipgrepRunner* runner_override) {
    CardArchiveResult res;
    res.expanded = ExpandQueryWithLexicon(query, lexicon, 12, 3, 2);
    if (res.expanded.regex_alternation.empty()) {
        return res;
    }

    const auto roots = ResolveScopeRoots(companion_root, scope);
    std::vector<std::string> raw_lower;
    for (const auto& t : res.expanded.raw_tokens) raw_lower.push_back(ToLowerAscii(t));

    // 默认走随包 BundledRipgrepRunner(显式隔离 policy,不读 .gitignore 也不跟符号链接)。
    std::unique_ptr<tools::BundledRipgrepRunner> default_runner;
    tools::IRipgrepRunner* runner = runner_override;
    if (runner == nullptr) {
        default_runner = std::make_unique<tools::BundledRipgrepRunner>();
        runner = default_runner.get();
    }

    tools::SearchPolicy policy;
    policy.include_hidden = false;
    policy.respect_ignore_files = false;
    policy.follow_symlinks = false;
    policy.search_binary = false;
    tools::ToolExecutionContext ctx;

    bool fallback_needed = false;
    for (const auto& root : roots) {
        std::error_code ec;
        if (!std::filesystem::exists(root, ec) || ec) continue;
        if (res.hits.size() >= max_hits) break;

        tools::SearchRequest req;
        req.mode = tools::SearchMode::Grep;
        req.pattern = res.expanded.regex_alternation;
        req.root = root;
        req.fixed_strings = false;
        req.ignore_case = true;
        req.output_mode = tools::SearchOutputMode::Content;
        req.max_results = (std::min)(max_hits - res.hits.size(), std::size_t{100});

        auto run = runner->Run(req, policy, ctx);
        if (!run.has_value()) {
            if (run.error().code == tools::SearchBackendError::BackendMissing ||
                run.error().code == tools::SearchBackendError::VersionMismatch ||
                run.error().code == tools::SearchBackendError::NotExecutable) {
                fallback_needed = true;
                break;
            }
            continue;
        }
        res.used_ripgrep = true;
        for (const auto& hit : run->hits) {
            if (res.hits.size() >= max_hits) break;
            if (hit.is_context) continue;
            const auto full = root / platform::Utf8ToPath(hit.path);
            std::string hit_scope;
            std::string rel;
            const std::string target_id = ClassifyArchiveTarget(companion_root, full, hit_scope, rel);
            const std::string line_lower = ToLowerAscii(hit.text);
            bool exact = false;
            for (const auto& r : raw_lower) {
                if (!r.empty() && line_lower.find(r) != std::string::npos) {
                    exact = true;
                    break;
                }
            }
            ArchiveGrepHit out_hit;
            out_hit.target_id = target_id;
            out_hit.scope = hit_scope;
            out_hit.rel_path = rel;
            out_hit.line_number = hit.line_number;
            out_hit.snippet = TruncateUtf8Safe(Trim(hit.text), 220);
            out_hit.exact_match = exact;
            res.hits.push_back(std::move(out_hit));
        }
    }

    if (fallback_needed) {
        res.used_ripgrep = false;
        res.hits = FallbackScanArchive(companion_root, roots, res.expanded, max_hits);
    }

    // 原词精确命中排前。
    std::stable_sort(res.hits.begin(), res.hits.end(), [](const auto& a, const auto& b) {
        if (a.exact_match != b.exact_match) return a.exact_match;
        return false;
    });
    return res;
}

std::vector<CardSearchHit> SearchMemoryCardsWithSpreading(
    const std::filesystem::path& companion_root, std::string_view query,
    const LexiconStoreData& lexicon, const PadMood& current_pad,
    std::int64_t now_ms, std::size_t max_results,
    tools::IRipgrepRunner* runner_override) {
    const auto cards = LoadAllMemoryCards(companion_root);
    if (cards.empty() || max_results == 0) return {};

    std::unordered_map<std::string, const MemoryCard*> by_id;
    for (const auto& c : cards) by_id[c.id] = &c;
    const auto backlinks = BuildBacklinksMap(cards);

    // 1. 直接检索(有 query 时走 rg/词表扩展;空 query 按激活度排序)。
    std::unordered_map<std::string, double> direct_scores;
    std::unordered_map<std::string, std::string> match_kinds;
    if (!Trim(query).empty()) {
        const auto archive = GrepCompanionArchive(companion_root, query, "cards", lexicon, 40, runner_override);
        for (const auto& h : archive.hits) {
            if (by_id.count(h.target_id) == 0) continue;
            const double base = h.exact_match ? 1.25 : 0.72;
            auto it = direct_scores.find(h.target_id);
            if (it == direct_scores.end() || base > it->second) {
                direct_scores[h.target_id] = base;
                match_kinds[h.target_id] = h.exact_match ? "exact" : "lexicon";
            }
        }
    }

    // 2. 合并 ACT-R 激活度 + PAD 心境一致性微调。
    std::vector<CardSearchHit> seeds;
    for (const auto& c : cards) {
        const double pad_sal = (std::fabs(c.pad_at_time[0]) + std::fabs(c.pad_at_time[1])) * 0.5;
        const double act = ComputeActRActivation(c.access_timestamps, c.created_at_ms, now_ms,
                                                 c.importance, c.pinned, pad_sal);
        const double cong = PadCongruenceBonus(current_pad, c.pad_at_time);
        const auto dit = direct_scores.find(c.id);
        double total = act * 0.55 + cong;
        std::string mkind = "activation";
        if (dit != direct_scores.end()) {
            total += dit->second;
            mkind = match_kinds[c.id];
        } else if (!Trim(query).empty() && !c.pinned) {
            // 有 query 时仅允许高激活/置顶卡作为补充种子。
            if (c.importance < 4) continue;
        }
        CardSearchHit hit;
        hit.card = c;
        hit.score = total;
        hit.match_kind = mkind;
        if (auto bit = backlinks.find(c.id); bit != backlinks.end()) {
            hit.backlinks = bit->second;
        }
        seeds.push_back(std::move(hit));
    }
    std::sort(seeds.begin(), seeds.end(), [](const auto& a, const auto& b) {
        if (a.score != b.score) return a.score > b.score;
        return a.card.updated_at_ms > b.card.updated_at_ms;
    });

    // 3. 取 Top 种子卡并沿 links + backlinks 扩散 1 跳(0.65 衰减)。
    std::vector<CardSearchHit> out;
    std::unordered_set<std::string> emitted;
    const std::size_t seed_limit = (std::min)(seeds.size(), (std::max)(std::size_t{2}, max_results / 2 + 1));
    std::vector<CardSearchHit> spread_candidates;

    for (std::size_t i = 0; i < seed_limit && out.size() < max_results; ++i) {
        const auto& s = seeds[i];
        if (!emitted.insert(s.card.id).second) continue;
        out.push_back(s);

        // 只从真正命中或置顶的种子卡扩散,防止无关联想刷屏。
        if (s.match_kind == "activation" && !s.card.pinned) continue;
        for (const auto& l : s.card.links) {
            auto tit = by_id.find(l.to);
            if (tit == by_id.end()) continue;
            CardSearchHit sh;
            sh.card = *tit->second;
            sh.score = s.score * 0.65;
            sh.match_kind = "spread";
            sh.via_card_id = s.card.id;
            sh.via_reason = l.reason.empty() ? l.rel : l.reason;
            if (auto bit = backlinks.find(sh.card.id); bit != backlinks.end()) {
                sh.backlinks = bit->second;
            }
            spread_candidates.push_back(std::move(sh));
        }
        for (const auto& bl : s.backlinks) {
            auto tit = by_id.find(bl.from_id);
            if (tit == by_id.end()) continue;
            CardSearchHit sh;
            sh.card = *tit->second;
            sh.score = s.score * 0.62;
            sh.match_kind = "spread";
            sh.via_card_id = s.card.id;
            sh.via_reason = bl.reason.empty() ? bl.rel : bl.reason;
            if (auto bit = backlinks.find(sh.card.id); bit != backlinks.end()) {
                sh.backlinks = bit->second;
            }
            spread_candidates.push_back(std::move(sh));
        }
    }

    std::sort(spread_candidates.begin(), spread_candidates.end(), [](const auto& a, const auto& b) {
        return a.score > b.score;
    });
    for (auto& sc : spread_candidates) {
        if (out.size() >= max_results) break;
        if (emitted.insert(sc.card.id).second) {
            out.push_back(std::move(sc));
        }
    }
    for (std::size_t i = seed_limit; i < seeds.size() && out.size() < max_results; ++i) {
        if (emitted.insert(seeds[i].card.id).second) {
            out.push_back(std::move(seeds[i]));
        }
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        if (a.score != b.score) return a.score > b.score;
        return a.card.updated_at_ms > b.card.updated_at_ms;
    });
    return out;
}

}  // namespace lubancode::companion
