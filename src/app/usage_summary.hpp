// Shared CLI/SDK-aligned usage summary helpers (header-only, CLI layer).
// Reuses api::CheckedTotalInputTokens / api::CheckedTotalTokens and
// api::usage_observation::CheckedAdd so callers never silently wrap int64_t or
// conflate unreported usage with an explicitly reported zero.
#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "api/usage_totals.hpp"
#include "cli/format_utils.hpp"

namespace lubancode::app {

// Checked projection of a single usage snapshot or accumulated usage summary.
// When `usage_reported` is false, optional token counts stay empty (missing),
// distinct from an explicitly reported zero. When an arithmetic sum overflows
// int64_t, the affected field becomes std::nullopt and `overflow` is set.
struct UsageSummary {
    bool usage_reported = false;
    bool overflow = false;
    std::optional<std::int64_t> input_tokens;
    std::optional<std::int64_t> output_tokens;
    std::optional<std::int64_t> cache_read_tokens;
    std::optional<std::int64_t> cache_creation_tokens;
    std::optional<std::int64_t> reasoning_tokens;
    std::optional<std::int64_t> total_input_tokens;
    std::optional<std::int64_t> total_tokens;
};

inline void CheckedAccumulateTokenCounter(std::int64_t& total, bool& overflow,
                                          std::optional<std::int64_t> delta) noexcept {
    if (overflow) return;
    const auto next = delta ? api::usage_observation::CheckedAdd(total, *delta) : std::nullopt;
    if (next) total = *next;
    else overflow = true;
}

inline UsageSummary SummarizeUsage(const api::Usage& usage, bool usage_reported) noexcept {
    UsageSummary summary;
    summary.usage_reported = usage_reported;
    if (!usage_reported) {
        return summary;
    }
    summary.input_tokens = usage.input_tokens;
    summary.output_tokens = usage.output_tokens;
    summary.cache_read_tokens = usage.cache_read_tokens;
    summary.cache_creation_tokens = usage.cache_creation_tokens;
    summary.reasoning_tokens = usage.output_reasoning_tokens;
    summary.total_input_tokens = api::CheckedTotalInputTokens(usage);
    summary.total_tokens = api::CheckedTotalTokens(usage);
    summary.overflow = !summary.total_input_tokens.has_value() || !summary.total_tokens.has_value();
    return summary;
}

// Explicit three-way formatting:
//   - usage_reported == false  -> "未报告" (missing, never fake 0)
//   - value == std::nullopt    -> "未知（溢出）" (overflow, never wrapped)
//   - value has int64_t (0...) -> FormatTokenCount(*value)
inline std::string FormatUsageCount(std::optional<std::int64_t> value, bool usage_reported) {
    if (!usage_reported) {
        return "未报告";
    }
    return cli::FormatTokenCount(value);
}

}  // namespace lubancode::app
