#pragma once

#include <cstdint>
#include <string>

#include <lubancore/dynamic_extensions.hpp>

namespace lubancore::detail {

struct ParsedSimpleSemVer {
    std::uint64_t major = 0;
    std::uint64_t minor = 0;
    std::uint64_t patch = 0;
    std::string prerelease;

    int Compare(const ParsedSimpleSemVer& other) const noexcept;
};

bool ParseSimpleSemVer(const std::string& text, ParsedSimpleSemVer& out) noexcept;
bool IsValidExtensionId(const std::string& id) noexcept;

} // namespace lubancore::detail
