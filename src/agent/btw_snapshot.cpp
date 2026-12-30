#include "agent/btw_snapshot.hpp"

#include <set>
#include <utility>

namespace lubancode::agent {

namespace {

constexpr std::string_view kFallbackBtwSystemPrompt =
    "You are a helpful coding assistant answering an ephemeral side question (/btw). "
    "Answer concisely using only the provided conversation context and do not invoke any tools.";

}  // namespace

std::size_t ClosedPrefixMessageCount(const std::vector<api::Message>& messages) {
    std::set<std::string> pending_tool_use_ids;
    std::size_t last_closed_count = 0;
    for (std::size_t i = 0; i < messages.size(); ++i) {
        const api::Message& msg = messages[i];
        bool malformed = false;
        for (const auto& block : msg.content) {
            if (const auto* use = std::get_if<api::ToolUseBlock>(&block)) {
                if (msg.role != api::Role::Assistant || use->id.empty()) {
                    malformed = true;
                    break;
                }
                pending_tool_use_ids.insert(use->id);
            } else if (const auto* res = std::get_if<api::ToolResultBlock>(&block)) {
                if (res->tool_use_id.empty() ||
                    pending_tool_use_ids.erase(res->tool_use_id) == 0) {
                    malformed = true;
                    break;
                }
            }
        }
        if (malformed) {
            break;
        }
        if (pending_tool_use_ids.empty()) {
            last_closed_count = i + 1;
        }
    }
    return last_closed_count;
}

std::string BuildBtwPromptText(std::string_view question) {
    std::string prompt;
    prompt.reserve(question.size() + 360);
    prompt += "<btw_side_question>\n";
    prompt += "【系统旁路顺带一问 /btw】此问答独立于当前主线任务，不会写入主对话历史。\n";
    prompt += "请仅依据当前已有上下文直接、简明作答；【硬性禁令】绝对禁止调用任何工具"
              "（Do NOT invoke any tool / tool_use），也不要修改或中断当前主线任务计划。\n\n";
    prompt += "问题：\n";
    prompt.append(question.data(), question.size());
    prompt += "\n</btw_side_question>";
    return prompt;
}

void AppendBtwPromptToRequest(api::Request& request, std::string_view wire_name,
                              std::string_view question) {
    const std::string prompt_text = BuildBtwPromptText(question);
    if (request.messages.empty() || request.messages.back().role == api::Role::Assistant) {
        api::Message trailer;
        trailer.role = api::Role::User;
        trailer.content.push_back(api::TextBlock{prompt_text});
        request.messages.push_back(std::move(trailer));
        return;
    }
    if (request.messages.back().role == api::Role::Tool) {
        api::Message trailer;
        trailer.role = api::Role::User;
        trailer.content.push_back(api::TextBlock{prompt_text});
        request.messages.push_back(std::move(trailer));
        return;
    }
    bool has_tool_result = false;
    for (const auto& block : request.messages.back().content) {
        if (std::holds_alternative<api::ToolResultBlock>(block)) {
            has_tool_result = true;
            break;
        }
    }
    const bool separate_tool_wire =
        wire_name == "chat" || wire_name == "openai-chat-completions" ||
        wire_name == "responses" || wire_name == "openai-responses";
    if (has_tool_result && separate_tool_wire) {
        api::Message trailer;
        trailer.role = api::Role::User;
        trailer.content.push_back(api::TextBlock{prompt_text});
        request.messages.push_back(std::move(trailer));
        return;
    }
    // 追加独立 TextBlock:既保持 anthropic 等 wire 的 user/assistant 交替与前序块缓存命中,
    // 也让 TrajectoryBypassBridge::V3RequestPrepared 读取末块时只落本次 /btw 提问正文。
    request.messages.back().content.push_back(api::TextBlock{prompt_text});
}

api::Request BuildBtwRequestFromBase(api::Request base, std::string_view wire_name,
                                     std::string_view question) {
    const std::size_t closed_count = ClosedPrefixMessageCount(base.messages);
    if (closed_count < base.messages.size()) {
        base.messages.erase(base.messages.begin() + static_cast<std::ptrdiff_t>(closed_count),
                            base.messages.end());
    }
    if (base.system.empty()) {
        base.system = std::string(kFallbackBtwSystemPrompt);
    }
    AppendBtwPromptToRequest(base, wire_name, question);
    return base;
}

}  // namespace lubancode::agent
