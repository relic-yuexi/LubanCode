#pragma once

#include <string>

#include <lubancore/workflow.hpp>

namespace lubancore::detail {

// Internal workflow facade helpers. Kept decoupled from src/workflow/ so
// lubancore_sdk links strictly against lubancode_runtime/lubancode_engine
// without introducing a dependency on CLI/app target sources.
bool IsSafeWorkflowRunId(const std::string& run_id) noexcept;
bool IsValidWorkflowAlias(const std::string& alias);

} // namespace lubancore::detail
