// Proactive signal & idea inbox RPC facade for Assistant / Studio mode.
//
// Wires the existing engine-layer ContextSignalStore (<state_root>/signals.jsonl)
// and IdeaInboxStore (<state_root>/ideas.jsonl) into the app_server JSON-RPC
// dispatcher so both dev-productivity sources (CI, remote runner, git) and
// personal-assistant sources (notes, calendar, IM, MCP, webhooks) can feed the
// same protocol-neutral pipe.
//
// Boundary rule: never #include <lubancore/*.hpp>.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include <nlohmann/json.hpp>

#include "gateway/context_signal.hpp"
#include "gateway/idea_inbox.hpp"

namespace lubancode::app_server {
class Dispatcher;
}

namespace lubancode::app {

class AssistantProactiveFace {
public:
    using EventSink = std::function<void(const std::string& method, const nlohmann::json& params)>;
    using ClockMsFn = std::function<std::int64_t()>;

    struct Options {
        std::filesystem::path state_root;
        EventSink event_sink;
        ClockMsFn now_ms;
    };

    explicit AssistantProactiveFace(Options options);

    void SetEventSink(EventSink sink);

    // signal/ingest: validates, normalizes, and appends a ContextSignal.
    nlohmann::json HandleSignalIngest(const nlohmann::json& params, int& err_code,
                                      std::string& err_msg);

    // signal/list: lists recent signals filtered by sourceKind/sourceId/maxSensitivity.
    nlohmann::json HandleSignalList(const nlohmann::json& params, int& err_code,
                                    std::string& err_msg);

    // signal/digest: returns bounded prompt-ready digest filtered by maxSensitivity.
    nlohmann::json HandleSignalDigest(const nlohmann::json& params, int& err_code,
                                      std::string& err_msg);

    // idea/propose: validates and proposes an IdeaCard (dedupe-safe).
    nlohmann::json HandleIdeaPropose(const nlohmann::json& params, int& err_code,
                                     std::string& err_msg);

    // idea/list: expires due cards and returns filtered items + status counts.
    nlohmann::json HandleIdeaList(const nlohmann::json& params, int& err_code,
                                  std::string& err_msg);

    // idea/accept: CAS Pending/Snoozed -> Accepted.
    nlohmann::json HandleIdeaAccept(const nlohmann::json& params, int& err_code,
                                    std::string& err_msg);

    // idea/snooze: CAS Pending/Snoozed -> Snoozed (requires snoozeUntilMs > now).
    nlohmann::json HandleIdeaSnooze(const nlohmann::json& params, int& err_code,
                                    std::string& err_msg);

    // idea/dismiss: CAS Pending/Snoozed -> Dismissed (keeps dedupe suppression).
    nlohmann::json HandleIdeaDismiss(const nlohmann::json& params, int& err_code,
                                     std::string& err_msg);

private:
    bool EnsureSignalStoreLocked(std::string& err_msg);
    bool EnsureIdeaStoreLocked(std::string& err_msg);
    std::int64_t NowMs() const;
    void EmitEvent(const std::string& method, const nlohmann::json& params) const;

    static nlohmann::json SignalToJson(const gateway::ContextSignal& s);
    static nlohmann::json IdeaToJson(const gateway::IdeaCard& card);
    static nlohmann::json IdeaCountsLocked(const gateway::IdeaInboxStore& store);

    Options options_;
    mutable std::mutex callback_mutex_;
    mutable std::mutex store_mutex_;
    gateway::ContextSignalStore signal_store_;
    gateway::IdeaInboxStore idea_store_;
};

// Registers signal/{ingest,list,digest} and idea/{propose,list,accept,snooze,dismiss}
// on dispatcher (assistant/studio mode).
void RegisterAssistantProactiveMethods(app_server::Dispatcher& dispatcher,
                                       const std::shared_ptr<AssistantProactiveFace>& face);

}  // namespace lubancode::app
