// Agent 的实现(骨架拆解批四:从 loop.cpp 自立门户)。构造正门只此一只
//(profile);轮次推进在 AgentLoop(loop.cpp),上下文账在 ContextManager。

#include "agent/agent.hpp"

#include <algorithm>
#include <cstddef>

#include "agent/btw_snapshot.hpp"
#include "agent/compact.hpp"
#include "agent/prompts.hpp"
#include "agent/resolved_prompt_builder.hpp"
#include "agent/tool_result_images.hpp"

namespace lubancode::agent {

Agent::Agent(api::Backend& backend, tools::ToolRegistry& registry, AgentProfile profile)
    : backend_(backend),
      registry_(registry),
      profile_(std::move(profile)),
      system_prompt_(profile_.system_prompt) {
    PublishBypassBaseRequest(BuildForkedPrefixRequest(0, /*preserve_committed_previews=*/true));
}

std::vector<api::ToolDefinition> Agent::BuildToolDefinitions() const {
    std::vector<api::ToolDefinition> defs;
    defs.reserve(registry_.All().size());
    for (const auto& tool : registry_.All()) {
        // tool_search(延迟挂载):谓词不放行的工具(延迟且未挂载)不进
        // tools 数组。没设谓词就是全量,跟从前一样。每轮现拼而不是构造时
        // 定死,是因为 tool_search 命中会在一次 Run() 中途改变 loaded 集合,
        // 下一轮请求就得看到新挂载的工具。原生路(动态工具 P3)例外:
        // 暴露过滤放行 deferred 工具(定义照发,只是标 Deferred),发现
        // 由 provider 的服务端搜索做,loaded 集合在这条路上不翻页。
        if (profile_.tool_filter && !profile_.tool_filter(*tool)) {
            continue;
        }
        api::ToolDefinition def{tool->name(), tool->description(), tool->input_schema()};
        if (profile_.native_deferred_tools && tool->deferred()) {
            // §7.1:deferred 定义每轮仍从同一稳定 catalog 生成,数量、顺序与
            // digest 不变;Deferred 只改暴露方式,不改定义正文。
            def.load_mode = api::ToolLoadMode::Deferred;
        }
        defs.push_back(std::move(def));
    }
    return defs;
}

// Soul 会话冻结单 P0(§5.1):首个请求锁定口。幂等——只在本场第一次
// 从假翻真时触发宿主回调(主线程串行:置位会话快照 locked + 持久化
// blob),此后每步再调只是空过。失败/取消/零输出不解锁,重试沿用快照。
void Agent::LockSessionSoul() {
    if (soul_locked_) {
        return;
    }
    soul_locked_ = true;
    if (wiring_.on_session_soul_locked) {
        wiring_.on_session_soul_locked();
    }
}

std::expected<RunOutcome, std::string> Agent::Run(const std::string& user_input, const TurnWiring& wiring,
                                                  const std::atomic<bool>* cancel) {
    api::Message user_message;
    user_message.role = api::Role::User;
    user_message.content.push_back(api::TextBlock{user_input});
    return AgentLoop::Run(*this, std::move(user_message), wiring, cancel);
}

std::expected<RunOutcome, std::string> Agent::Run(api::Message user_message, const TurnWiring& wiring,
                                                  const std::atomic<bool>* cancel) {
    return AgentLoop::Run(*this, std::move(user_message), wiring, cancel);
}

std::expected<RunOutcome, std::string> Agent::RunAdmittedHistory(const TurnWiring& wiring,
                                                              const std::atomic<bool>* cancel) {
    return AgentLoop::Run(*this, {}, wiring, cancel, true);
}

api::Request Agent::BuildForkedPrefixRequest(std::size_t prefix_durable_messages,
                                             bool preserve_committed_previews,
                                             const std::string& tool_artifact_dir) const {
    api::Request request;
    request.model = profile_.request.model;
    const bool resolved_prompt_in_sync =
        profile_.resolved_prompt_base.has_value() &&
        profile_.resolved_prompt_base->text == system_prompt_;
    if (resolved_prompt_in_sync) {
        const std::string deferred_index_segment =
            profile_.deferred_index_provider ? profile_.deferred_index_provider() : std::string();
        AssembledPrompt assembled = ResolveFinalPrompt(
            *profile_.resolved_prompt_base, deferred_index_segment, profile_.model_instructions,
            profile_.soul, profile_.soul_name);
        request.system = std::move(assembled.text);
    } else {
        request.system = system_prompt_;
        if (profile_.deferred_index_provider) {
            request.system =
                WithDeferredToolsIndex(request.system, profile_.deferred_index_provider());
        }
        request.system = WithModelInstructions(request.system, profile_.model_instructions);
        request.system = WithSoul(request.system, profile_.soul);
    }
    api::ApplyRequestProfile(request, profile_.request);
    if (profile_.prompt_cache_key_provider) {
        request.prompt_cache_key = profile_.prompt_cache_key_provider();
    }
    request.tools = BuildToolDefinitions();

    const std::vector<api::Message> full_view =
        preserve_committed_previews ? context_.request_history()
                                    : context_.BuildPressureDryRunView();
    const std::size_t count = (std::min)(prefix_durable_messages, full_view.size());
    request.messages.assign(full_view.begin(),
                            full_view.begin() + static_cast<std::ptrdiff_t>(count));
    for (auto& message : request.messages) {
        api::SanitizeMessage(message);
    }
    if (auto archive_head = TakeStandaloneArchiveHead(request.messages)) {
        request.system += (request.system.empty() ? std::string() : "\n\n") + *archive_head;
    }
    if (!tool_artifact_dir.empty()) {
        RehydrateToolResultImages(request, tool_artifact_dir);
    }
    return request;
}

void Agent::PublishBypassBaseRequest(api::Request snapshot) {
    const std::size_t closed_count = ClosedPrefixMessageCount(snapshot.messages);
    if (closed_count < snapshot.messages.size()) {
        snapshot.messages.erase(
            snapshot.messages.begin() + static_cast<std::ptrdiff_t>(closed_count),
            snapshot.messages.end());
    }
    std::lock_guard<std::mutex> lock(bypass_snapshot_mutex_);
    published_bypass_base_ = std::move(snapshot);
}

api::Request Agent::SnapshotBypassBaseRequest(const std::string& tool_artifact_dir,
                                              bool host_turn_busy) const {
    if (host_turn_busy || bypass_run_in_flight_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(bypass_snapshot_mutex_);
        if (published_bypass_base_.has_value()) {
            return *published_bypass_base_;
        }
        return api::Request{};
    }
    const std::size_t closed_count = ClosedPrefixMessageCount(context_.request_history());
    return BuildForkedPrefixRequest(closed_count, /*preserve_committed_previews=*/true,
                                    tool_artifact_dir);
}

}  // namespace lubancode::agent
