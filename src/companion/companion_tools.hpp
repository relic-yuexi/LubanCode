// 伴侣专属沙箱只读记忆工具(engine 层):
//   - memory_grep: 硬锁定 <companion_root>/{memories/cards,diary,library/notes}, 经受控双语词表调 rg
//   - memory_open: 读取指定卡片 id / diary:YYYY-MM-DD / study:<doc_id> 完整原文、当时思考与正反向链接
//
// 安全保证:零写入、零命令执行、严格禁止越界访问开发代码仓或任何外部路径。
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

#include "tools/registry.hpp"
#include "tools/search_ripgrep.hpp"
#include "tools/tool.hpp"

namespace lubancode::companion {

class CompanionMemoryGrepTool final : public tools::Tool {
public:
    using ClockFn = std::function<std::int64_t()>;

    CompanionMemoryGrepTool(std::filesystem::path companion_root,
                            tools::IRipgrepRunner* runner_override = nullptr,
                            ClockFn now_ms = nullptr);

    std::string name() const override { return "memory_grep"; }
    std::string description() const override;
    nlohmann::json input_schema() const override;
    bool needs_confirm() const override { return false; }
    tools::ApprovalClass approval_class() const override { return tools::ApprovalClass::None; }
    tools::EffectClass effect_class() const override { return tools::EffectClass::ReadOnlyLocal; }
    tools::Idempotency idempotency() const override { return tools::Idempotency::Idempotent; }
    tools::RecoveryCapability recovery_capability() const override {
        return tools::RecoveryCapability::Retryable;
    }
    Result execute(const nlohmann::json& input) override;

private:
    std::filesystem::path companion_root_;
    tools::IRipgrepRunner* runner_override_;
    ClockFn now_ms_;
};

class CompanionMemoryOpenTool final : public tools::Tool {
public:
    using ClockFn = std::function<std::int64_t()>;

    CompanionMemoryOpenTool(std::filesystem::path companion_root, ClockFn now_ms = nullptr);

    std::string name() const override { return "memory_open"; }
    std::string description() const override;
    nlohmann::json input_schema() const override;
    bool needs_confirm() const override { return false; }
    tools::ApprovalClass approval_class() const override { return tools::ApprovalClass::None; }
    tools::EffectClass effect_class() const override { return tools::EffectClass::ReadOnlyLocal; }
    tools::Idempotency idempotency() const override { return tools::Idempotency::Idempotent; }
    tools::RecoveryCapability recovery_capability() const override {
        return tools::RecoveryCapability::Retryable;
    }
    Result execute(const nlohmann::json& input) override;

private:
    std::filesystem::path companion_root_;
    ClockFn now_ms_;
};

// 构建伴侣专属隔离工具表:禁用时返回空注册表,启用时仅包含 memory_grep + memory_open。
std::unique_ptr<tools::ToolRegistry> BuildCompanionToolRegistry(
    const std::filesystem::path& companion_root, bool memory_tools_enabled,
    tools::IRipgrepRunner* runner_override = nullptr,
    std::function<std::int64_t()> now_ms = nullptr);

}  // namespace lubancode::companion
