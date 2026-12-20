#include "sdk/dynamic_extensions.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string_view>
#include <utility>

#include "platform/bounded_read.hpp"
#include "platform/dynamic_library.hpp"
#include "platform/paths.hpp"
#include "platform/sha256.hpp"
#include "platform/text_encoding.hpp"

namespace lubancore::detail {
namespace {

bool IsSafeUtf8(const std::string& text, std::size_t max_bytes) {
    return text.size() <= max_bytes &&
           text.find('\0') == std::string::npos &&
           lubancode::platform::IsValidUtf8(text);
}

bool IsLowerHex64(const std::string& value) noexcept {
    if (value.size() != 64) {
        return false;
    }
    for (const char ch : value) {
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) {
            return false;
        }
    }
    return true;
}

bool ParseUint64Part(std::string_view part, std::uint64_t& out) noexcept {
    if (part.empty()) {
        return false;
    }
    if (part.size() > 1 && part.front() == '0') {
        return false;
    }
    std::uint64_t value = 0;
    for (const char ch : part) {
        if (ch < '0' || ch > '9') {
            return false;
        }
        const auto digit = static_cast<std::uint64_t>(ch - '0');
        if (value > ((std::numeric_limits<std::uint64_t>::max)() - digit) / 10) {
            return false;
        }
        value = value * 10 + digit;
    }
    out = value;
    return true;
}

std::int64_t NowEpochMs() noexcept {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

} // namespace

int ParsedSimpleSemVer::Compare(const ParsedSimpleSemVer& other) const noexcept {
    if (major != other.major) return major < other.major ? -1 : 1;
    if (minor != other.minor) return minor < other.minor ? -1 : 1;
    if (patch != other.patch) return patch < other.patch ? -1 : 1;
    if (prerelease == other.prerelease) return 0;
    if (prerelease.empty()) return 1;
    if (other.prerelease.empty()) return -1;
    return prerelease < other.prerelease ? -1 : 1;
}

bool ParseSimpleSemVer(const std::string& text, ParsedSimpleSemVer& out) noexcept {
    if (text.empty()) {
        return false;
    }
    std::string_view view(text);
    if (const auto plus = view.find('+'); plus != std::string_view::npos) {
        view = view.substr(0, plus);
    }
    std::string_view pre;
    if (const auto dash = view.find('-'); dash != std::string_view::npos) {
        pre = view.substr(dash + 1);
        if (pre.empty()) {
            return false;
        }
        view = view.substr(0, dash);
    }
    const auto dot1 = view.find('.');
    if (dot1 == std::string_view::npos) {
        return false;
    }
    const auto dot2 = view.find('.', dot1 + 1);
    if (dot2 == std::string_view::npos || view.find('.', dot2 + 1) != std::string_view::npos) {
        return false;
    }
    ParsedSimpleSemVer parsed;
    if (!ParseUint64Part(view.substr(0, dot1), parsed.major) ||
        !ParseUint64Part(view.substr(dot1 + 1, dot2 - dot1 - 1), parsed.minor) ||
        !ParseUint64Part(view.substr(dot2 + 1), parsed.patch)) {
        return false;
    }
    parsed.prerelease = std::string(pre);
    out = std::move(parsed);
    return true;
}

bool IsValidExtensionId(const std::string& id) noexcept {
    if (id.empty() || id.size() > dynamic_extensions::v1::kMaxExtensionIdBytes) {
        return false;
    }
    const auto is_alnum = [](char ch) noexcept {
        return (ch >= 'a' && ch <= 'z') ||
               (ch >= 'A' && ch <= 'Z') ||
               (ch >= '0' && ch <= '9');
    };
    if (!is_alnum(id.front())) {
        return false;
    }
    for (const char ch : id) {
        if (!is_alnum(ch) && ch != '-' && ch != '_' && ch != '.') {
            return false;
        }
    }
    return true;
}

} // namespace lubancore::detail

namespace lubancore::dynamic_extensions::v1 {

struct ExtensionRegistry::Impl {
    struct Entry {
        ExtensionManifest manifest;
        ExtensionHandle handle;
        LifecycleHook hook;
        lubancode::platform::ModuleHandle native_module = nullptr;
    };

    mutable std::mutex mutex;
    std::map<std::string, Entry> entries;
};

ExtensionRegistry::ExtensionRegistry() : impl_(std::make_unique<Impl>()) {}

ExtensionRegistry::~ExtensionRegistry() {
    if (impl_) {
        (void)UnloadAll();
    }
}

ExtensionRegistry::ExtensionRegistry(ExtensionRegistry&&) noexcept = default;
ExtensionRegistry& ExtensionRegistry::operator=(ExtensionRegistry&&) noexcept = default;

Result<std::vector<ExtensionIssue>> ExtensionRegistry::ValidateManifest(
    const ExtensionManifest& manifest,
    const std::string& host_version) {
    std::optional<detail::ParsedSimpleSemVer> parsed_host;
    if (!host_version.empty()) {
        if (!detail::IsSafeUtf8(host_version, 256)) {
            return std::unexpected(Error{
                "sdk.extension.invalid_host",
                "host_version must be valid UTF-8 without NUL bytes"
            });
        }
        detail::ParsedSimpleSemVer v;
        if (!detail::ParseSimpleSemVer(host_version, v)) {
            return std::unexpected(Error{
                "sdk.extension.invalid_host",
                "host_version is not a valid SemVer string"
            });
        }
        parsed_host = std::move(v);
    }

    std::vector<ExtensionIssue> issues;
    const auto add = [&issues](std::string code, std::string field, std::string message) {
        issues.push_back({std::move(code), std::move(field), std::move(message)});
    };

    if (manifest.schema_version != 1) {
        add("unsupported_schema", "schema_version", "schema_version must equal 1");
    }
    if (!detail::IsValidExtensionId(manifest.id)) {
        add("invalid_id", "id", "extension id must be 1..128 ASCII alphanumeric, '.', '-', or '_' characters");
    }
    detail::ParsedSimpleSemVer parsed_version;
    if (!detail::ParseSimpleSemVer(manifest.version, parsed_version)) {
        add("invalid_version", "version", "extension version must be a valid SemVer string");
    }
    if (!detail::IsSafeUtf8(manifest.display_name, kMaxExtensionTextBytes)) {
        add("invalid_display_name", "display_name", "display_name must be valid UTF-8 within size limit");
    }
    if (!detail::IsSafeUtf8(manifest.description, kMaxExtensionTextBytes)) {
        add("invalid_description", "description", "description must be valid UTF-8 within size limit");
    }
    if (!detail::IsSafeUtf8(manifest.entry_symbol, 256)) {
        add("invalid_entry_symbol", "entry_symbol", "entry_symbol must be valid UTF-8 within 256 bytes");
    }
    if (!detail::IsSafeUtf8(manifest.library_path, kMaxExtensionTextBytes)) {
        add("invalid_library_path", "library_path", "library_path must be valid UTF-8 within size limit");
    } else if (!manifest.library_path.empty()) {
        const auto path = lubancode::platform::Utf8ToPath(manifest.library_path);
        if (!path.is_absolute()) {
            add("relative_library_path", "library_path", "library_path must be an absolute path");
        }
        for (const auto& segment : path) {
            if (segment == "..") {
                add("unsafe_library_path", "library_path", "library_path must not contain '..' segments");
                break;
            }
        }
    }
    if (!manifest.expected_sha256.empty() && !detail::IsLowerHex64(manifest.expected_sha256)) {
        add("invalid_sha256", "expected_sha256", "expected_sha256 must be 64 lowercase hexadecimal characters");
    }
    if (manifest.capabilities.empty()) {
        add("missing_capabilities", "capabilities", "extension must declare at least one capability");
    } else {
        std::set<Capability> seen;
        for (const auto cap : manifest.capabilities) {
            if (!seen.insert(cap).second) {
                add("duplicate_capability", "capabilities", "duplicate capability: " + ToString(cap));
            }
        }
    }

    std::optional<detail::ParsedSimpleSemVer> parsed_min;
    if (manifest.min_host_version) {
        detail::ParsedSimpleSemVer v;
        if (!detail::ParseSimpleSemVer(*manifest.min_host_version, v)) {
            add("invalid_min_host_version", "min_host_version", "min_host_version must be valid SemVer");
        } else {
            parsed_min = std::move(v);
        }
    }
    std::optional<detail::ParsedSimpleSemVer> parsed_max;
    if (manifest.max_host_version) {
        detail::ParsedSimpleSemVer v;
        if (!detail::ParseSimpleSemVer(*manifest.max_host_version, v)) {
            add("invalid_max_host_version", "max_host_version", "max_host_version must be valid SemVer");
        } else {
            parsed_max = std::move(v);
        }
    }
    if (parsed_min && parsed_max && parsed_min->Compare(*parsed_max) > 0) {
        add("invalid_host_range", "max_host_version", "max_host_version must not be lower than min_host_version");
    }
    if (parsed_host) {
        if (parsed_min && parsed_host->Compare(*parsed_min) < 0) {
            add("host_version_too_old", "min_host_version", "host version is below min_host_version");
        }
        if (parsed_max && parsed_host->Compare(*parsed_max) > 0) {
            add("host_version_too_new", "max_host_version", "host version exceeds max_host_version");
        }
    }

    return issues;
}

Result<ExtensionHandle> ExtensionRegistry::Load(ExtensionManifest manifest, LoadOptions options) {
    if (!impl_) {
        return std::unexpected(Error{"sdk.extension.registry_unavailable", "registry is moved-from"});
    }
    auto issues = ValidateManifest(manifest, options.host_version);
    if (!issues) {
        return std::unexpected(std::move(issues.error()));
    }
    if (!issues->empty()) {
        return std::unexpected(Error{
            "sdk.extension.invalid_manifest",
            issues->front().field + ": " + issues->front().message
        });
    }

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->entries.contains(manifest.id)) {
            return std::unexpected(Error{
                "sdk.extension.already_loaded",
                "extension is already loaded: " + manifest.id
            });
        }
    }

    std::string content_sha256;
    const bool need_file_read =
        options.require_library_exists ||
        options.load_native_module ||
        (options.verify_sha256 && !manifest.expected_sha256.empty());

    if (need_file_read) {
        if (manifest.library_path.empty()) {
            return std::unexpected(Error{
                "sdk.extension.missing_library",
                "library_path is required when verifying or loading a native module"
            });
        }
        const auto lib_path = lubancode::platform::Utf8ToPath(manifest.library_path);
        auto bytes = lubancode::platform::ReadBoundedRegularFile(lib_path, kMaxExtensionLibraryBytes);
        if (!bytes) {
            return std::unexpected(Error{
                "sdk.extension.library_unreadable",
                "cannot read extension library: " + bytes.error()
            });
        }
        content_sha256 = lubancode::platform::Sha256Hex(*bytes);
        if (options.verify_sha256 && !manifest.expected_sha256.empty() &&
            content_sha256 != manifest.expected_sha256) {
            return std::unexpected(Error{
                "sdk.extension.checksum_mismatch",
                "extension library SHA-256 does not match expected_sha256"
            });
        }
    } else if (!manifest.expected_sha256.empty()) {
        content_sha256 = manifest.expected_sha256;
    }

    lubancode::platform::ModuleHandle native_module = nullptr;
    if (options.load_native_module) {
        const auto lib_path = lubancode::platform::Utf8ToPath(manifest.library_path);
        lubancode::platform::ModuleError err;
        native_module = lubancode::platform::OpenModule(lib_path, err);
        if (!native_module) {
            return std::unexpected(Error{
                "sdk.extension.native_load_failed",
                err.message
            });
        }
        if (!manifest.entry_symbol.empty()) {
            void* sym = lubancode::platform::FindSymbol(
                native_module, manifest.entry_symbol.c_str(), err);
            if (!sym) {
                (void)lubancode::platform::CloseModule(native_module);
                return std::unexpected(Error{
                    "sdk.extension.symbol_not_found",
                    err.message
                });
            }
        }
    }

    const auto cleanup_native = [&native_module]() {
        if (native_module) {
            (void)lubancode::platform::CloseModule(native_module);
            native_module = nullptr;
        }
    };

    if (options.on_phase_change) {
        if (auto res = options.on_phase_change(manifest, LifecyclePhase::Validated); !res) {
            cleanup_native();
            return std::unexpected(std::move(res.error()));
        }
        if (auto res = options.on_phase_change(manifest, LifecyclePhase::Loaded); !res) {
            cleanup_native();
            return std::unexpected(std::move(res.error()));
        }
    }

    ExtensionHandle handle;
    handle.id = manifest.id;
    handle.version = manifest.version;
    handle.phase = LifecyclePhase::Loaded;
    handle.capabilities = manifest.capabilities;
    handle.library_path = manifest.library_path;
    handle.content_sha256 = std::move(content_sha256);
    handle.loaded_at_ms = detail::NowEpochMs();

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->entries.contains(manifest.id)) {
            cleanup_native();
            return std::unexpected(Error{
                "sdk.extension.already_loaded",
                "extension was loaded concurrently: " + manifest.id
            });
        }
        std::string entry_id = manifest.id;
        impl_->entries.emplace(
            std::move(entry_id),
            Impl::Entry{std::move(manifest), handle, std::move(options.on_phase_change), native_module});
    }

    return handle;
}

Result<void> ExtensionRegistry::Unload(const std::string& extension_id) {
    if (!impl_) {
        return std::unexpected(Error{"sdk.extension.registry_unavailable", "registry is moved-from"});
    }
    ExtensionManifest manifest;
    LifecycleHook hook;
    lubancode::platform::ModuleHandle native_module = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto it = impl_->entries.find(extension_id);
        if (it == impl_->entries.end()) {
            return std::unexpected(Error{
                "sdk.extension.not_found",
                "extension is not loaded: " + extension_id
            });
        }
        manifest = it->second.manifest;
        hook = it->second.hook;
        native_module = it->second.native_module;
        impl_->entries.erase(it);
    }

    Result<void> first_error{};
    if (hook) {
        if (auto res = hook(manifest, LifecyclePhase::Stopping); !res && first_error) {
            first_error = std::move(res);
        }
    }
    if (native_module && !lubancode::platform::CloseModule(native_module) && first_error) {
        first_error = std::unexpected(Error{
            "sdk.extension.native_unload_failed",
            "failed to close native extension module: " + extension_id
        });
    }
    if (hook) {
        if (auto res = hook(manifest, LifecyclePhase::Unloaded); !res && first_error) {
            first_error = std::move(res);
        }
    }
    return first_error;
}

Result<ExtensionHandle> ExtensionRegistry::Get(const std::string& extension_id) const {
    if (!impl_) {
        return std::unexpected(Error{"sdk.extension.registry_unavailable", "registry is moved-from"});
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->entries.find(extension_id);
    if (it == impl_->entries.end()) {
        return std::unexpected(Error{
            "sdk.extension.not_found",
            "extension is not loaded: " + extension_id
        });
    }
    return it->second.handle;
}

std::vector<ExtensionHandle> ExtensionRegistry::List() const {
    if (!impl_) {
        return {};
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<ExtensionHandle> out;
    out.reserve(impl_->entries.size());
    for (const auto& [_, entry] : impl_->entries) {
        out.push_back(entry.handle);
    }
    return out;
}

Result<void> ExtensionRegistry::SetPhase(const std::string& extension_id, LifecyclePhase next_phase) {
    if (!impl_) {
        return std::unexpected(Error{"sdk.extension.registry_unavailable", "registry is moved-from"});
    }
    ExtensionManifest manifest;
    LifecycleHook hook;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto it = impl_->entries.find(extension_id);
        if (it == impl_->entries.end()) {
            return std::unexpected(Error{
                "sdk.extension.not_found",
                "extension is not loaded: " + extension_id
            });
        }
        if (!IsValidPhaseTransition(it->second.handle.phase, next_phase)) {
            return std::unexpected(Error{
                "sdk.extension.invalid_transition",
                "cannot transition extension " + extension_id + " from " +
                    ToString(it->second.handle.phase) + " to " + ToString(next_phase)
            });
        }
        manifest = it->second.manifest;
        hook = it->second.hook;
    }

    if (hook) {
        if (auto res = hook(manifest, next_phase); !res) {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (auto it = impl_->entries.find(extension_id); it != impl_->entries.end()) {
                it->second.handle.phase = LifecyclePhase::Failed;
                it->second.handle.last_error = res.error().message;
            }
            return res;
        }
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->entries.find(extension_id);
    if (it == impl_->entries.end()) {
        return std::unexpected(Error{
            "sdk.extension.not_found",
            "extension was unloaded during phase transition: " + extension_id
        });
    }
    it->second.handle.phase = next_phase;
    if (next_phase != LifecyclePhase::Failed) {
        it->second.handle.last_error.clear();
    }
    return {};
}

Result<void> ExtensionRegistry::UnloadAll() {
    if (!impl_) {
        return {};
    }
    std::vector<std::string> ids;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        ids.reserve(impl_->entries.size());
        for (const auto& [id, _] : impl_->entries) {
            ids.push_back(id);
        }
    }
    Result<void> first_error{};
    for (const auto& id : ids) {
        auto res = Unload(id);
        if (!res && first_error) {
            first_error = std::move(res);
        }
    }
    return first_error;
}

bool IsValidPhaseTransition(LifecyclePhase from, LifecyclePhase to) noexcept {
    if (from == to) {
        return false;
    }
    switch (from) {
        case LifecyclePhase::Unloaded:
            return to == LifecyclePhase::Validated || to == LifecyclePhase::Failed;
        case LifecyclePhase::Validated:
            return to == LifecyclePhase::Loaded || to == LifecyclePhase::Failed ||
                   to == LifecyclePhase::Unloaded;
        case LifecyclePhase::Loaded:
            return to == LifecyclePhase::Active || to == LifecyclePhase::Stopping ||
                   to == LifecyclePhase::Failed || to == LifecyclePhase::Unloaded;
        case LifecyclePhase::Active:
            return to == LifecyclePhase::Stopping || to == LifecyclePhase::Failed;
        case LifecyclePhase::Stopping:
            return to == LifecyclePhase::Unloaded || to == LifecyclePhase::Failed;
        case LifecyclePhase::Failed:
            return to == LifecyclePhase::Unloaded;
    }
    return false;
}

std::string ToString(Capability capability) {
    switch (capability) {
        case Capability::Tools: return "tools";
        case Capability::Middleware: return "middleware";
        case Capability::Storage: return "storage";
        case Capability::Workflows: return "workflows";
        case Capability::Memory: return "memory";
        case Capability::Events: return "events";
        case Capability::Commands: return "commands";
    }
    return "unknown";
}

std::string ToString(LifecyclePhase phase) {
    switch (phase) {
        case LifecyclePhase::Unloaded: return "unloaded";
        case LifecyclePhase::Validated: return "validated";
        case LifecyclePhase::Loaded: return "loaded";
        case LifecyclePhase::Active: return "active";
        case LifecyclePhase::Stopping: return "stopping";
        case LifecyclePhase::Failed: return "failed";
    }
    return "unknown";
}

std::optional<Capability> ParseCapability(const std::string& text) {
    if (text == "tools") return Capability::Tools;
    if (text == "middleware") return Capability::Middleware;
    if (text == "storage") return Capability::Storage;
    if (text == "workflows") return Capability::Workflows;
    if (text == "memory") return Capability::Memory;
    if (text == "events") return Capability::Events;
    if (text == "commands") return Capability::Commands;
    return std::nullopt;
}

} // namespace lubancore::dynamic_extensions::v1
