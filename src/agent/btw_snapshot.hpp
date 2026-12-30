// /btw 旁路无痕顺带一问的前缀快照与请求构造(Persistent/Btw/Fork 设计单 §四)。
//
// 四条硬约束:
//   1. 零入主链:不调用 ContextManager::Push*/AdmitMessages,不翻 cache_epoch;
//   2. 闭环截齐:若尾部存在尚未配齐 tool_result 的悬空 tool_use,回退到最近
//      一个完整闭合的消息边界,保三种 wire(anthropic/chat/responses)都合法;
//   3. 缓存守恒:原样保留 wire_base 的 system/tools/model/prompt_cache_key,
//      仅在末尾按 wire 交替规则追加一条带禁工具约束的临时提问块;
//   4. 线程安全:主轮在飞时从 Agent 已发布的原子快照槽拷贝,不与主轮争抢
//      ContextManager。
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "api/types.hpp"

namespace lubancode::agent {

// 计算一段消息前缀中"最后一个所有 tool_use 均已配齐 tool_result"的闭合长度
// (返回值范围 0..messages.size())。遇到未知/重复 tool_result 时停止推进。
std::size_t ClosedPrefixMessageCount(const std::vector<api::Message>& messages);

// 组装 /btw 的末尾提问正文(带无工具与不改主线计划的硬边界说明)。
std::string BuildBtwPromptText(std::string_view question);

// 按目标 wire 的角色交替规则把 /btw 提问块追加到已截齐的请求末尾:
//   - 空历史或末条是 Assistant:新起一条 Role::User 消息;
//   - 末条不含 ToolResultBlock 的 User:追加独立 TextBlock(旁路桥据此取末块落账);
//   - 末条含 ToolResultBlock(或 Role::Tool):chat/responses 另起 Role::User,
//     anthropic 追加到同一 User 容器末尾保持严格 user/assistant 交替。
void AppendBtwPromptToRequest(api::Request& request, std::string_view wire_name,
                              std::string_view question);

// 由一份基础 wire 请求构造可直接塞进 SampleRequest::wire_base 的 /btw 请求:
// 自动截齐未闭合尾部、兜底非空 system(满足 V3 systemMessageRef 必填合同)、
// 按 wire 追加提问块。
api::Request BuildBtwRequestFromBase(api::Request base, std::string_view wire_name,
                                     std::string_view question);

}  // namespace lubancode::agent
