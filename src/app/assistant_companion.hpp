// 数字生命伴侣宿主门面(app 层):接线 CompanionStore、独立轻量后台模型采样、
// 回合前后钩子(低频 SystemPrompt 刷新 + 每轮动态上下文 + 后台记忆蒸馏)、
// 研读书架消化、生活节律后台循环与 companion/* JSON-RPC 方法面。
//
// 边界纪律:never #include <lubancore/*.hpp>.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "api/backend.hpp"
#include "companion/companion_store.hpp"
#include "config/config.hpp"

namespace lubancode::agent {
class Agent;
}

namespace lubancode::app_server {
class Dispatcher;
}

namespace lubancode::tools {
class ToolRegistry;
}

namespace lubancode::app {

class AssistantCompanionFace {
public:
    using EventSink = std::function<void(const std::string& method, const nlohmann::json& params)>;
    using ClockMsFn = std::function<std::int64_t()>;
    using ConfigProviderFn = std::function<config::ConfigResult()>;
    using BackendFactoryFn = std::function<std::unique_ptr<api::Backend>(const config::Config&)>;
    using UrlFetcherFn = std::function<std::expected<std::string, std::string>(const std::string& url)>;
    using TtsSpeakFn = std::function<std::expected<std::pair<std::string, std::string>, std::string>(
        const std::string& url, const std::string& api_key, const nlohmann::json& body)>;
    using AsrTranscribeFn = std::function<std::expected<std::string, std::string>(
        const std::string& url, const std::string& api_key, const std::string& audio_bytes,
        const std::string& mime_type, const std::string& model, const std::string& language)>;

    struct Options {
        std::filesystem::path state_root;
        std::filesystem::path workspaces_dir;
        std::string companion_id = "default";
        ConfigProviderFn config_provider;
        BackendFactoryFn backend_factory;
        UrlFetcherFn url_fetcher;
        TtsSpeakFn tts_speak;
        AsrTranscribeFn asr_transcribe;
        EventSink event_sink;
        ClockMsFn now_ms;
        bool start_background_worker = true;
    };

    explicit AssistantCompanionFace(Options options);
    ~AssistantCompanionFace();

    AssistantCompanionFace(const AssistantCompanionFace&) = delete;
    AssistantCompanionFace& operator=(const AssistantCompanionFace&) = delete;

    void SetEventSink(EventSink sink);

    // 解析后台任务生效的配置:若启用独立后台模型则通过 ApplyProviderToRuntimeConfig
    // 切换 provider/model;否则或配置不完整时回退主模型。
    static config::Config ResolveBackgroundConfig(const config::Config& primary,
                                                  const companion::BackgroundModelConfig& bg_cfg);

    // 判断 cwd 是否属于伴侣专属工作区(用于会话隔离与工具面清零)。
    bool IsCompanionWorkspace(const std::string& cwd_utf8) const;
    std::string WorkspaceDirUtf8() const { return store_.WorkspaceDirUtf8(); }
    std::string BuildBaseSystemPrompt();

    // 构建伴侣专属隔离工具表:禁用时为空注册表,启用时仅包含只读沙箱记忆检索工具。
    std::unique_ptr<tools::ToolRegistry> BuildCompanionToolRegistry();

    // AppServer 回合钩子:仅在伴侣工作区生效,开发模式会话零干扰。
    void OnBeforeTurn(const std::string& thread_id, const std::string& cwd_utf8,
                      const std::string& user_text, agent::Agent& agent);
    void OnAfterTurn(const std::string& thread_id, const std::string& cwd_utf8,
                     const std::string& turn_id, const std::string& user_text,
                     const std::string& assistant_text, bool succeeded);

    // 同步执行一次生活节律推进(供 RPC 与单测直驱)。
    nlohmann::json RunLifeTick(bool manual_trigger, bool digest_study, bool allow_proactive,
                               int& err_code, std::string& err_msg);

    // 供单测/后台线程调用:同步等待当前排队的后台任务处理完毕(不含定时 tick)。
    void FlushPendingJobs();

    // RPC 处理器(全部 additive,挂在助理模式 dispatcher)。
    nlohmann::json HandleGet(const nlohmann::json& params, int& err_code, std::string& err_msg);
    nlohmann::json HandleUpdate(const nlohmann::json& params, int& err_code, std::string& err_msg);
    nlohmann::json HandleEnsureThread(const nlohmann::json& params, int& err_code,
                                      std::string& err_msg);

    nlohmann::json HandleMemoryList(const nlohmann::json& params, int& err_code,
                                    std::string& err_msg);
    nlohmann::json HandleMemoryUpsert(const nlohmann::json& params, int& err_code,
                                      std::string& err_msg);
    nlohmann::json HandleMemoryDelete(const nlohmann::json& params, int& err_code,
                                      std::string& err_msg);
    nlohmann::json HandleProfileUpdate(const nlohmann::json& params, int& err_code,
                                       std::string& err_msg);
    nlohmann::json HandleMilestoneUpsert(const nlohmann::json& params, int& err_code,
                                         std::string& err_msg);
    nlohmann::json HandleMilestoneDelete(const nlohmann::json& params, int& err_code,
                                           std::string& err_msg);

    nlohmann::json HandleDiaryList(const nlohmann::json& params, int& err_code,
                                   std::string& err_msg);
    nlohmann::json HandleDiaryRead(const nlohmann::json& params, int& err_code,
                                   std::string& err_msg);
    nlohmann::json HandleDiaryGenerate(const nlohmann::json& params, int& err_code,
                                       std::string& err_msg);

    nlohmann::json HandleStudyAdd(const nlohmann::json& params, int& err_code,
                                  std::string& err_msg);
    nlohmann::json HandleStudyList(const nlohmann::json& params, int& err_code,
                                   std::string& err_msg);
    nlohmann::json HandleStudyRead(const nlohmann::json& params, int& err_code,
                                   std::string& err_msg);
    nlohmann::json HandleStudyStep(const nlohmann::json& params, int& err_code,
                                   std::string& err_msg);
    nlohmann::json HandleStudyRemove(const nlohmann::json& params, int& err_code,
                                     std::string& err_msg);

    nlohmann::json HandleLifeState(const nlohmann::json& params, int& err_code,
                                   std::string& err_msg);
    nlohmann::json HandleLifeTick(const nlohmann::json& params, int& err_code,
                                  std::string& err_msg);
    nlohmann::json HandleLifeTimeline(const nlohmann::json& params, int& err_code,
                                      std::string& err_msg);

    // Phase 2.5-2.7:卡片盒记忆、双语受控词表、关系状态机
    nlohmann::json HandleCardList(const nlohmann::json& params, int& err_code,
                                  std::string& err_msg);
    nlohmann::json HandleCardRead(const nlohmann::json& params, int& err_code,
                                  std::string& err_msg);
    nlohmann::json HandleCardUpsert(const nlohmann::json& params, int& err_code,
                                    std::string& err_msg);
    nlohmann::json HandleCardDelete(const nlohmann::json& params, int& err_code,
                                    std::string& err_msg);
    nlohmann::json HandleCardSearch(const nlohmann::json& params, int& err_code,
                                    std::string& err_msg);

    nlohmann::json HandleLexiconList(const nlohmann::json& params, int& err_code,
                                     std::string& err_msg);
    nlohmann::json HandleLexiconUpsert(const nlohmann::json& params, int& err_code,
                                       std::string& err_msg);
    nlohmann::json HandleLexiconDelete(const nlohmann::json& params, int& err_code,
                                       std::string& err_msg);
    nlohmann::json HandleLexiconMaintain(const nlohmann::json& params, int& err_code,
                                         std::string& err_msg);
    nlohmann::json HandleLexiconRollback(const nlohmann::json& params, int& err_code,
                                         std::string& err_msg);

    nlohmann::json HandleRelationshipGet(const nlohmann::json& params, int& err_code,
                                         std::string& err_msg);
    nlohmann::json HandleRelationshipUpdate(const nlohmann::json& params, int& err_code,
                                            std::string& err_msg);

    // Phase 3:OpenAI 兼容 TTS / ASR 代理(默认零网络依赖浏览器 Web Speech API)。
    nlohmann::json HandleVoiceSpeak(const nlohmann::json& params, int& err_code,
                                    std::string& err_msg);
    nlohmann::json HandleVoiceTranscribe(const nlohmann::json& params, int& err_code,
                                         std::string& err_msg);

private:
    struct DistillJob {
        std::string turn_id;
        std::string user_text;
        std::string assistant_text;
    };

    std::int64_t NowMs() const;
    void EmitEvent(const std::string& method, const nlohmann::json& params) const;
    void RolloverDailyCounters(companion::LifeState& state, std::int64_t now_ms) const;
    bool ThreadExistsOnDisk(const std::string& thread_id) const;

    // 后台单发采样(受 dailyBackgroundCallLimit 约束;未配模型返回 unexpected)。
    std::expected<std::string, std::string> SampleBackground(
        const companion::CompanionPersona& persona, const std::string& system_prompt,
        const std::string& user_prompt, int max_tokens);

    void ProcessDistillJob(const DistillJob& job);
    std::expected<companion::StudyDocument, std::string> StepStudyDocumentInternal(
        const std::string& preferred_doc_id, bool require_llm);
    std::expected<std::pair<std::string, std::string>, std::string> GenerateDiaryInternal(
        const std::string& date_key, bool allow_fallback);

    void WorkerLoop();

    Options options_;
    companion::CompanionStore store_;
    std::string companion_workspace_key_;

    mutable std::mutex callback_mutex_;
    std::mutex revision_mutex_;
    std::unordered_map<std::string, std::int64_t> thread_revisions_;

    std::mutex worker_mutex_;
    std::condition_variable worker_cv_;
    std::deque<DistillJob> pending_distill_;
    std::size_t active_jobs_ = 0;
    std::atomic<bool> stop_flag_{false};
    std::thread worker_;
    std::mutex llm_budget_mutex_;
};

// 注册全部 companion/* RPC 方法。
void RegisterAssistantCompanionMethods(app_server::Dispatcher& dispatcher,
                                       const std::shared_ptr<AssistantCompanionFace>& face);

// 返回伴侣模式注册的完整方法名清单(供 initialize capabilities.methods 同源使用)。
const std::vector<const char*>& AssistantCompanionMethodNames();

}  // namespace lubancode::app
