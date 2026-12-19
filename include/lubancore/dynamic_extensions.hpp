#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <lubancore/api.hpp>

// Experimental C++23 dynamic extension manifest descriptor, validation, and
// lifecycle registry surface.
namespace lubancore::dynamic_extensions::v1 {

inline constexpr std::size_t kMaxExtensionIdBytes = 128;
inline constexpr std::size_t kMaxExtensionTextBytes = 4096;
inline constexpr std::size_t kMaxExtensionLibraryBytes = 128u * 1024u * 1024u;

enum class Capability {
    Tools,
    Middleware,
    Storage,
    Workflows,
    Memory,
    Events,
    Commands
};

enum class LifecyclePhase {
    Unloaded,
    Validated,
    Loaded,
    Active,
    Stopping,
    Failed
};

struct ExtensionIssue {
    std::string code;
    std::string field;
    std::string message;
};

struct ExtensionManifest {
    std::uint32_t schema_version = 1;
    std::string id;
    std::string version;
    std::string display_name;
    std::string description;
    std::string entry_symbol;
    std::string library_path;
    std::string expected_sha256;
    std::vector<Capability> capabilities;
    std::optional<std::string> min_host_version;
    std::optional<std::string> max_host_version;
    bool requires_approval = true;

    bool operator==(const ExtensionManifest&) const = default;
};

struct ExtensionHandle {
    std::string id;
    std::string version;
    LifecyclePhase phase = LifecyclePhase::Unloaded;
    std::vector<Capability> capabilities;
    std::string library_path;
    std::string content_sha256;
    std::int64_t loaded_at_ms = 0;
    std::string last_error;
};

using LifecycleHook = std::function<Result<void>(const ExtensionManifest&, LifecyclePhase)>;

struct LoadOptions {
    bool verify_sha256 = true;
    bool require_library_exists = false;
    bool load_native_module = false;
    std::string host_version;
    LifecycleHook on_phase_change;
};

class LUBANCORE_API ExtensionRegistry {
public:
    ExtensionRegistry();
    ~ExtensionRegistry();
    ExtensionRegistry(const ExtensionRegistry&) = delete;
    ExtensionRegistry& operator=(const ExtensionRegistry&) = delete;
    ExtensionRegistry(ExtensionRegistry&&) noexcept;
    ExtensionRegistry& operator=(ExtensionRegistry&&) noexcept;

    static Result<std::vector<ExtensionIssue>> ValidateManifest(
        const ExtensionManifest& manifest,
        const std::string& host_version = {});

    Result<ExtensionHandle> Load(ExtensionManifest manifest, LoadOptions options = {});
    Result<void> Unload(const std::string& extension_id);
    Result<ExtensionHandle> Get(const std::string& extension_id) const;
    std::vector<ExtensionHandle> List() const;
    Result<void> SetPhase(const std::string& extension_id, LifecyclePhase next_phase);
    Result<void> UnloadAll();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

LUBANCORE_API bool IsValidPhaseTransition(LifecyclePhase from, LifecyclePhase to) noexcept;
LUBANCORE_API std::string ToString(Capability capability);
LUBANCORE_API std::string ToString(LifecyclePhase phase);
LUBANCORE_API std::optional<Capability> ParseCapability(const std::string& text);

} // namespace lubancore::dynamic_extensions::v1
