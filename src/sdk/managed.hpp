#pragma once

#include <filesystem>
#include <string>

#include <lubancore/managed.hpp>

namespace lubancore::detail {

// Serializes ownership metadata in the exact canonical JSON byte shape checked
// by lubancode::trajectory::CaptureManagedSessionOwnership.
std::string SerializeManagedOwnershipCanonical(const managed::v1::SessionOwnership& ownership);

// Validates a managed session directory path (absolute, UTF-8, no dot segments,
// no reparse point/symlink when present).
Result<std::filesystem::path> NormalizeManagedSessionDir(const std::string& session_dir);

} // namespace lubancore::detail
