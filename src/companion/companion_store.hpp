// 数字生命伴侣领域存储(engine 层纯库):人设/灵魂/三观、四层记忆与日记、
// 主动研读书架、生活节律状态机与前缀缓存友好的提示词拼装。
//
// 边界纪律:
//   - 不碰 std::cin/cout/cerr/clog,不 include cli/*、app/* 或 lubancore/*。
//   - 全部路径经 platform::Utf8ToPath / PathToUtf8 进出,写盘走 AtomicWriteFile。
//   - 底层目录按 <state_root>/companions/<companion_id>/ 组织(缺省 "default"),
//     界面面向专一伴侣,存储保留可扩展结构。
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "companion/companion_cards.hpp"
#include "companion/companion_cognition.hpp"
#include "companion/companion_lexicon.hpp"

namespace lubancode::companion {

// 单段伴侣标识校验:[A-Za-z0-9_-]{1,64}。
bool IsValidCompanionId(std::string_view id);

// 日期键校验:严格 YYYY-MM-DD(防止路径穿越)。
bool IsValidDateKey(std::string_view date);

// 单段文档/记忆/里程碑标识校验:[A-Za-z0-9_-]{1,96}。
bool IsValidEntryId(std::string_view id);

// 时间与静音时段纯函数(跨平台线程安全 localtime)。
std::string LocalDateString(std::int64_t epoch_ms);
std::string LocalDateTimeString(std::int64_t epoch_ms);
int LocalHour(std::int64_t epoch_ms);
bool IsInQuietHours(int hour, int start, int end);

// UTF-8 安全工具与文本处理纯函数。
std::string TruncateUtf8(std::string_view text, std::size_t max_bytes);
std::string StripHtmlToReadableText(std::string_view html, std::string* extracted_title = nullptr);
std::vector<std::pair<std::string, std::string>> SplitIntoChapters(std::string_view text,
                                                                   std::size_t target_bytes = 4000,
                                                                   std::size_t max_chapters = 200);
double ScoreTextRelevance(std::string_view query, std::string_view doc);

struct BackgroundModelConfig {
    bool enabled = false;
    std::string provider;
    std::string model;

    nlohmann::json ToJson() const;
    static BackgroundModelConfig FromJson(const nlohmann::json& j);
};

// Phase 3:2D/Live2D 形象、桌宠悬浮窗与 TTS/ASR 语音配置(完全向后兼容旧 persona.json)。
struct AvatarPlaceholderConfig {
    std::string kind = "2d";  // "2d" | "custom_2d" | "live2d" | "none"
    std::string model_path;
    std::string runtime_path;
    std::string voice_provider = "browser";  // "browser" | "openai" | "off"
    std::string voice_id;
    std::string tts_model = "tts-1";
    std::string tts_base_url;
    double tts_speed = 1.0;
    bool auto_speak = false;
    std::string asr_provider = "browser";  // "browser" | "openai" | "off"
    std::string asr_model = "whisper-1";
    std::string asr_base_url;
    bool pet_enabled = false;
    bool pet_always_on_top = true;
    double pet_opacity = 0.96;

    nlohmann::json ToJson() const;
    static AvatarPlaceholderConfig FromJson(const nlohmann::json& j);
};

struct CompanionPersona {
    std::string id = "default";
    std::string name = "林汐";
    std::string user_call_name = "你";
    std::string language = "zh-CN";
    std::string relationship_style = "温暖、平等、有独立思考的长期伴侣";
    std::int64_t revision = 1;
    std::string thread_id;
    bool life_loop_enabled = true;
    int life_tick_minutes = 30;
    int quiet_hours_start = 23;
    int quiet_hours_end = 8;
    bool proactive_enabled = true;
    int proactive_cooldown_minutes = 180;
    int proactive_daily_limit = 3;
    int daily_background_call_limit = 20;
    BackgroundModelConfig background_model;
    AvatarPlaceholderConfig avatar;
    BigFiveTraits traits;
    bool memory_tools_enabled = false;
    bool onboarding_completed = false;
    std::int64_t created_at_ms = 0;
    std::int64_t updated_at_ms = 0;

    nlohmann::json ToJson() const;
    static CompanionPersona FromJson(const nlohmann::json& j, const std::string& default_id);
};

struct EpisodeMemory {
    std::string id;
    std::string kind = "episode";  // "episode" | "preference" | "promise" | "reflection"
    std::string summary;
    std::vector<std::string> tags;
    int importance = 3;  // 1..5
    bool pinned = false;
    std::int64_t created_at_ms = 0;
    std::int64_t updated_at_ms = 0;
    std::string source_turn_id;

    nlohmann::json ToJson() const;
    static EpisodeMemory FromJson(const nlohmann::json& j);
};

struct Milestone {
    std::string id;
    std::string title;
    std::string date;  // YYYY-MM-DD
    std::string note;
    std::int64_t created_at_ms = 0;

    nlohmann::json ToJson() const;
    static Milestone FromJson(const nlohmann::json& j);
};

struct StudyDocument {
    std::string doc_id;
    std::string title;
    std::string source_kind = "text";  // "file" | "directory" | "text" | "url"
    std::string source_ref;
    std::string content_sha256;
    std::string status = "queued";  // "queued" | "reading" | "completed" | "paused"
    int total_chapters = 0;
    int completed_chapters = 0;
    std::vector<std::string> chapter_titles;
    std::int64_t created_at_ms = 0;
    std::int64_t updated_at_ms = 0;
    std::string last_error;

    nlohmann::json ToJson() const;
    static StudyDocument FromJson(const nlohmann::json& j);
};

struct StudyDetail {
    StudyDocument doc;
    std::string facts_md;
    std::string reflections_md;
    std::string summary_md;

    nlohmann::json ToJson() const;
};

struct AddStudyResult {
    StudyDocument doc;
    bool deduplicated = false;
};

struct DiaryEntrySummary {
    std::string date;
    std::string preview;
    std::size_t bytes = 0;

    nlohmann::json ToJson() const;
};

struct LifeState {
    std::string mood = "calm";
    std::string expression_tag = "gentle";
    std::string current_activity;
    std::string inner_thought;
    std::string current_study_doc_id;
    std::string current_study_title;
    std::int64_t last_tick_ms = 0;
    std::int64_t last_user_interaction_ms = 0;
    std::int64_t last_proactive_ms = 0;
    std::string counter_date;
    int daily_proactive_count = 0;
    int daily_background_calls = 0;
    std::string last_diary_date;
    std::string latest_proactive_message;
    std::int64_t latest_proactive_at_ms = 0;
    PadMood pad;
    DriveState drives;
    std::vector<InnerThought> inner_thoughts;
    double proactive_threshold = 0.45;
    int consecutive_ignored_proactives = 0;

    nlohmann::json ToJson() const;
    static LifeState FromJson(const nlohmann::json& j);
};

struct TimelineEvent {
    std::string id;
    std::string kind = "life";  // "life" | "study" | "memory" | "diary" | "proactive"
    std::string title;
    std::string detail;
    std::string mood;
    std::int64_t timestamp_ms = 0;

    nlohmann::json ToJson() const;
    static TimelineEvent FromJson(const nlohmann::json& j);
};

struct CompanionSnapshot {
    CompanionPersona persona;
    std::string soul_md;
    std::string worldview_md;
    std::string user_profile_md;
    std::string workspace_dir;
    LifeState life_state;
    RelationshipState relationship;
    std::size_t episode_count = 0;
    std::size_t milestone_count = 0;
    std::size_t study_doc_count = 0;
    std::size_t diary_count = 0;
    std::size_t card_count = 0;
    std::size_t lexicon_count = 0;
    std::size_t grep_miss_count = 0;

    nlohmann::json ToJson() const;
};

struct FallbackLifeBeat {
    std::string mood;
    std::string expression_tag;
    std::string current_activity;
    std::string inner_thought;
};

FallbackLifeBeat ComputeFallbackLifeBeat(int local_hour, const StudyDocument* active_doc);

class CompanionStore {
public:
    CompanionStore(std::filesystem::path state_root, std::string companion_id = "default");

    const std::string& companion_id() const { return companion_id_; }
    const std::filesystem::path& root_dir() const { return root_dir_; }
    const std::filesystem::path& workspace_dir() const { return workspace_dir_; }
    std::string WorkspaceDirUtf8() const;

    // 首次访问时创建目录并写入默认种子(绝不覆盖用户已有文件)。
    std::expected<void, std::string> EnsureSeeded(std::int64_t now_ms);

    // 档案与灵魂/三观
    std::expected<CompanionSnapshot, std::string> LoadSnapshot(std::int64_t now_ms);
    std::expected<CompanionPersona, std::string> LoadPersona(std::int64_t now_ms);
    std::expected<CompanionSnapshot, std::string> UpdatePersonaAndSoul(const nlohmann::json& patch,
                                                                       std::int64_t now_ms);
    std::expected<void, std::string> SetThreadId(const std::string& thread_id, std::int64_t now_ms);

    // 记忆层:情景记忆、用户画像、里程碑
    std::expected<std::vector<EpisodeMemory>, std::string> ListEpisodes(std::string_view query = "",
                                                                        std::size_t limit = 100);
    std::expected<EpisodeMemory, std::string> UpsertEpisode(EpisodeMemory memory,
                                                            std::int64_t now_ms);
    std::expected<bool, std::string> DeleteEpisode(std::string_view id);

    std::expected<std::string, std::string> ReadUserProfile();
    std::expected<void, std::string> UpdateUserProfile(const std::string& markdown);
    std::expected<void, std::string> AppendUserProfileBullets(
        const std::vector<std::string>& bullets);

    std::expected<std::vector<Milestone>, std::string> ListMilestones();
    std::expected<Milestone, std::string> UpsertMilestone(Milestone milestone, std::int64_t now_ms);
    std::expected<bool, std::string> DeleteMilestone(std::string_view id);

    // 日记
    std::expected<std::vector<DiaryEntrySummary>, std::string> ListDiaries();
    std::expected<std::string, std::string> ReadDiary(std::string_view date);
    std::expected<void, std::string> WriteDiary(std::string_view date, const std::string& content);

    // 研读书架
    std::expected<AddStudyResult, std::string> AddStudyText(const std::string& title,
                                                            const std::string& source_kind,
                                                            const std::string& source_ref,
                                                            const std::string& raw_text,
                                                            std::int64_t now_ms);
    std::expected<AddStudyResult, std::string> AddStudyFromFile(
        const std::string& path_utf8, const std::optional<std::string>& title_opt,
        std::int64_t now_ms);
    std::expected<AddStudyResult, std::string> AddStudyFromDirectory(
        const std::string& dir_utf8, const std::optional<std::string>& title_opt,
        std::int64_t now_ms);
    std::expected<std::vector<StudyDocument>, std::string> ListStudyDocs();
    std::expected<StudyDetail, std::string> ReadStudyDetail(std::string_view doc_id);
    std::expected<std::string, std::string> ReadStudyChapter(std::string_view doc_id,
                                                             int chapter_index_1based);
    std::expected<StudyDocument, std::string> RecordChapterDigestion(
        std::string_view doc_id, int chapter_index_1based, const std::string& chapter_title,
        const std::string& facts_md_chunk, const std::string& reflection_md_chunk,
        const std::optional<std::string>& summary_md, std::int64_t now_ms);
    std::expected<void, std::string> SetStudyError(std::string_view doc_id,
                                                   const std::string& error_msg,
                                                   std::int64_t now_ms);
    std::expected<bool, std::string> RemoveStudyDoc(std::string_view doc_id);
    std::expected<std::optional<StudyDocument>, std::string> FindNextActiveStudyDoc(
        std::string_view preferred_doc_id = "");

    // 生活节律与时间线
    std::expected<LifeState, std::string> LoadLifeState(std::int64_t now_ms);
    std::expected<void, std::string> SaveLifeState(const LifeState& state);
    std::expected<void, std::string> AppendTimeline(TimelineEvent event, std::int64_t now_ms);
    std::expected<std::vector<TimelineEvent>, std::string> ListTimeline(std::size_t limit = 60);

    // 卡片盒记忆(原文 + 当时思考 + 显式关联 + rg 扩散检索)
    std::expected<std::vector<MemoryCard>, std::string> ListCards(std::size_t limit = 100);
    std::expected<std::pair<MemoryCard, std::vector<CardBacklink>>, std::string> ReadCard(
        std::string_view id);
    std::expected<MemoryCard, std::string> UpsertCard(MemoryCard card, std::int64_t now_ms);
    std::expected<bool, std::string> DeleteCard(std::string_view id);
    std::expected<std::vector<CardSearchHit>, std::string> SearchCards(
        std::string_view query, std::int64_t now_ms, std::size_t limit = 6,
        tools::IRipgrepRunner* runner_override = nullptr);
    std::expected<CardArchiveResult, std::string> GrepArchive(
        std::string_view query, std::string_view scope, std::int64_t now_ms,
        std::size_t max_hits = 20, tools::IRipgrepRunner* runner_override = nullptr);

    // 中英双语受控词表与定期维护
    std::expected<LexiconStoreData, std::string> GetLexicon(std::int64_t now_ms);
    std::expected<LexiconEntry, std::string> UpsertLexicon(LexiconEntry entry,
                                                           std::int64_t now_ms);
    std::expected<bool, std::string> DeleteLexicon(std::string_view id);
    std::expected<LexiconMaintenanceReport, std::string> MaintainLexiconStore(
        const std::vector<LexiconSuggestion>& suggestions, std::int64_t now_ms);
    std::expected<LexiconStoreData, std::string> RollbackLexiconStore();
    std::vector<GrepMissRecord> ListGrepMisses(std::size_t limit = 50);

    // 社会学关系状态机、私密词源与双轨用户状态
    std::expected<RelationshipState, std::string> GetRelationship(std::int64_t now_ms);
    std::expected<void, std::string> SaveRelationship(const RelationshipState& rel,
                                                      std::int64_t now_ms);

    // 提示词构建:BaseSystemPrompt 仅在 persona.revision 变动时更新以保住前缀缓存;
    // TurnContext 每轮随 user 消息追加,有界 <= max_bytes 且 UTF-8 安全。
    std::expected<std::string, std::string> BuildBaseSystemPrompt(std::int64_t now_ms);
    std::expected<std::string, std::string> BuildTurnContext(
        std::string_view user_query, std::int64_t now_ms, std::size_t max_bytes = 6144,
        tools::IRipgrepRunner* runner_override = nullptr);

private:
    std::expected<void, std::string> EnsureSeededLocked(std::int64_t now_ms);
    std::filesystem::path PersonaPath() const { return root_dir_ / "persona.json"; }
    std::filesystem::path SoulPath() const { return root_dir_ / "soul.md"; }
    std::filesystem::path WorldviewPath() const { return root_dir_ / "worldview.md"; }
    std::filesystem::path MemoriesDir() const { return root_dir_ / "memories"; }
    std::filesystem::path UserProfilePath() const { return MemoriesDir() / "user_profile.md"; }
    std::filesystem::path EpisodesPath() const { return MemoriesDir() / "episodes.jsonl"; }
    std::filesystem::path MilestonesPath() const { return MemoriesDir() / "milestones.json"; }
    std::filesystem::path DiaryDir() const { return root_dir_ / "diary"; }
    std::filesystem::path LibraryDir() const { return root_dir_ / "library"; }
    std::filesystem::path LibraryIndexPath() const { return LibraryDir() / "index.json"; }
    std::filesystem::path StudySourceDir(std::string_view doc_id) const {
        return LibraryDir() / "sources" / std::string(doc_id);
    }
    std::filesystem::path StudyNotesDir(std::string_view doc_id) const {
        return LibraryDir() / "notes" / std::string(doc_id);
    }
    std::filesystem::path LifeDir() const { return root_dir_ / "life"; }
    std::filesystem::path LifeStatePath() const { return LifeDir() / "state.json"; }
    std::filesystem::path TimelinePath() const { return LifeDir() / "timeline.jsonl"; }

    CompanionPersona LoadPersonaLocked(std::int64_t now_ms) const;
    LifeState LoadLifeStateLocked(std::int64_t now_ms) const;
    std::vector<EpisodeMemory> LoadEpisodesLocked() const;
    std::expected<void, std::string> SaveEpisodesLocked(
        const std::vector<EpisodeMemory>& items) const;
    std::vector<Milestone> LoadMilestonesLocked() const;
    std::vector<StudyDocument> LoadStudyIndexLocked() const;
    std::expected<void, std::string> SaveStudyIndexLocked(
        const std::vector<StudyDocument>& docs) const;
    std::vector<TimelineEvent> LoadTimelineLocked() const;
    std::expected<void, std::string> AppendTimelineLocked(TimelineEvent event,
                                                          std::int64_t now_ms) const;
    std::vector<DiaryEntrySummary> ListDiariesLocked() const;

    std::string companion_id_;
    std::filesystem::path root_dir_;
    std::filesystem::path workspace_dir_;
    mutable std::mutex mutex_;
};

}  // namespace lubancode::companion
