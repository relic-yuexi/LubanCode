#include "remote/experiment_bridge.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <limits>
#include <set>
#include <thread>
#include <utility>

#include "platform/atomic_write.hpp"
#include "platform/paths.hpp"
#include "platform/secure_file.hpp"
#include "platform/sha256.hpp"

#if defined(_WIN32)
#include <random>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace lubancode::remote {
namespace {

using Json = nlohmann::json;
namespace fs = std::filesystem;

constexpr std::size_t kMaxArgvCount = 256;
constexpr std::size_t kMaxArgvTotalBytes = 32768;
constexpr std::size_t kMaxEnvRefCount = 64;
constexpr std::size_t kMaxEnvRefLength = 128;
constexpr std::size_t kMaxDescriptionBytes = 4096;
constexpr std::size_t kMaxIdentityLength = 128;

bool IsHexCharLower(char ch) noexcept {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
}

bool IsHexId32(std::string_view value) noexcept {
    return value.size() == 32 &&
           std::all_of(value.begin(), value.end(), IsHexCharLower);
}

bool IsSha256Hex(std::string_view value) noexcept {
    return value.size() == 64 &&
           std::all_of(value.begin(), value.end(), IsHexCharLower);
}

bool IsValidIdentity(std::string_view value) noexcept {
    return !value.empty() && value.size() <= kMaxIdentityLength &&
           std::all_of(value.begin(), value.end(), [](char ch) {
               return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                      (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
                      ch == '.' || ch == ':';
           });
}

bool IsValidEnvRefName(std::string_view name) noexcept {
    return !name.empty() && name.size() <= kMaxEnvRefLength &&
           std::all_of(name.begin(), name.end(), [](char ch) {
               return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                      (ch >= '0' && ch <= '9') || ch == '_';
           });
}

bool ContainsNul(std::string_view value) noexcept {
    return value.find('\0') != std::string_view::npos;
}

bool IsTerminalJobState(std::string_view state) noexcept {
    return state == "succeeded" || state == "failed" ||
           state == "cancelled" || state == "indeterminate";
}

bool IsKnownJobState(std::string_view state) noexcept {
    return state == "starting" || state == "running" ||
           state == "needs_verification" || IsTerminalJobState(state);
}

bool IsActiveJobState(std::string_view state) noexcept {
    return state == "starting" || state == "running";
}

std::string LedgerKey(std::string_view session_id, std::string_view client_job_id) {
    std::string input;
    input.reserve(session_id.size() + 1 + client_job_id.size());
    input.append(session_id);
    input.push_back('\0');
    input.append(client_job_id);
    return platform::Sha256Hex(input);
}

std::int64_t CurrentEpochMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::optional<std::string> RandomHex32() {
    std::array<unsigned char, 16> bytes{};
#if defined(_WIN32)
    try {
        std::random_device rd;
        for (std::size_t i = 0; i < bytes.size(); i += 4) {
            const unsigned int word = rd();
            bytes[i] = static_cast<unsigned char>((word >> 24) & 0xFFU);
            bytes[i + 1] = static_cast<unsigned char>((word >> 16) & 0xFFU);
            bytes[i + 2] = static_cast<unsigned char>((word >> 8) & 0xFFU);
            bytes[i + 3] = static_cast<unsigned char>(word & 0xFFU);
        }
    } catch (...) {
        return std::nullopt;
    }
#else
    const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return std::nullopt;
    }
    std::size_t done = 0;
    while (done < bytes.size()) {
        const ssize_t count = ::read(fd, bytes.data() + done, bytes.size() - done);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            ::close(fd);
            return std::nullopt;
        }
        done += static_cast<std::size_t>(count);
    }
    ::close(fd);
#endif
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (unsigned char b : bytes) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0FU]);
    }
    return out;
}

bool VerifyMailboxPrivateDir(const fs::path& dir) {
    const fs::path io_dir = platform::FileIoPath(dir);
    if (!platform::RejectReparsePoint(io_dir)) {
        return false;
    }
#if defined(_WIN32)
    std::error_code ec;
    return fs::is_directory(io_dir, ec) && !ec;
#else
    struct stat info {};
    if (::lstat(io_dir.c_str(), &info) != 0) {
        return false;
    }
    return S_ISDIR(info.st_mode) && info.st_uid == ::geteuid() && (info.st_mode & 0077) == 0;
#endif
}

std::expected<Json, ExperimentBridgeError> ReadBoundedJsonFile(const fs::path& path,
                                                               std::size_t max_bytes) {
    const fs::path io_path = platform::FileIoPath(path);
    if (!platform::RejectReparsePoint(io_path)) {
        return std::unexpected(ExperimentBridgeError::IoFailed);
    }
    std::error_code ec;
    const auto size = fs::file_size(io_path, ec);
    if (ec || size > max_bytes) {
        return std::unexpected(ExperimentBridgeError::IoFailed);
    }
    std::ifstream input(io_path, std::ios::binary);
    if (!input) {
        return std::unexpected(ExperimentBridgeError::IoFailed);
    }
    std::string bytes(static_cast<std::size_t>(size), '\0');
    if (!bytes.empty()) {
        input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    if (!input || input.peek() != std::char_traits<char>::eof()) {
        return std::unexpected(ExperimentBridgeError::IoFailed);
    }
    Json parsed = Json::parse(bytes, nullptr, false);
    if (parsed.is_discarded()) {
        return std::unexpected(ExperimentBridgeError::CorruptLedger);
    }
    return parsed;
}

bool PublishMailboxJson(const fs::path& directory, const std::string& filename, const Json& value) {
    const auto suffix = RandomHex32();
    if (!suffix.has_value()) {
        return false;
    }
    const fs::path temporary = platform::FileIoPath(directory / (filename + ".tmp-" + *suffix));
    const fs::path target = platform::FileIoPath(directory / filename);
    if (!platform::RejectReparsePoint(target)) {
        return false;
    }
    if (!platform::WriteNewSecureFile(temporary, value.dump())) {
        return false;
    }
    std::error_code ec;
    fs::rename(temporary, target, ec);
    if (ec) {
        std::error_code remove_ec;
        fs::remove(temporary, remove_ec);
        return false;
    }
    return true;
}

std::string GetStringOrEmpty(const Json& obj, const char* key) {
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) {
        return {};
    }
    return it->get<std::string>();
}

bool GetBoolOrFalse(const Json& obj, const char* key) noexcept {
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_boolean()) {
        return false;
    }
    return it->get<bool>();
}

std::string ExtractErrorCode(const Json& reply) {
    if (!reply.is_object()) {
        return {};
    }
    const auto err_it = reply.find("error");
    if (err_it == reply.end() || !err_it->is_object()) {
        return {};
    }
    return GetStringOrEmpty(*err_it, "code");
}

ExperimentBridgeError MapRunnerErrorCode(std::string_view code) noexcept {
    if (code == "runner.invalid_identity") {
        return ExperimentBridgeError::InvalidIdentity;
    }
    if (code == "runner.invalid_spec" || code == "runner.absolute_path_required" ||
        code == "runner.environment_reference_missing" || code == "runner.invalid_request" ||
        code == "runner.unsupported_method") {
        return ExperimentBridgeError::InvalidConfig;
    }
    if (code == "runner.idempotency_conflict") {
        return ExperimentBridgeError::IdempotencyConflict;
    }
    if (code == "runner.identity_mismatch" || code == "runner.reply_identity_mismatch") {
        return ExperimentBridgeError::RunnerMismatch;
    }
    if (code == "runner.unavailable" || code == "runner.stale_boot" ||
        code == "runner.unauthorized") {
        return ExperimentBridgeError::RunnerUnavailable;
    }
    if (code == "runner.busy") {
        return ExperimentBridgeError::Busy;
    }
    if (code == "runner.retention_limit") {
        return ExperimentBridgeError::RetentionLimit;
    }
    if (code == "runner.job_not_owned") {
        return ExperimentBridgeError::JobNotOwned;
    }
    if (code == "runner.job_indeterminate") {
        return ExperimentBridgeError::JobIndeterminate;
    }
    if (code == "runner.full_log_sync_disabled") {
        return ExperimentBridgeError::FullLogSyncDisabled;
    }
    if (code == "runner.request_timeout") {
        return ExperimentBridgeError::TransportError;
    }
    return ExperimentBridgeError::TransportError;
}

bool IsDefinitivePreExecutionRejection(std::string_view code) noexcept {
    return code == "runner.busy" || code == "runner.retention_limit" ||
           code == "runner.idempotency_conflict" || code == "runner.invalid_spec" ||
           code == "runner.invalid_identity" || code == "runner.absolute_path_required" ||
           code == "runner.environment_reference_missing" ||
           code == "runner.invalid_request" || code == "runner.unsupported_method";
}

struct NormalizedExperimentSpec {
    std::string executable;
    std::vector<std::string> args;
    std::string cwd;
    std::vector<std::string> env_refs;  // sorted unique reference names
    std::uint64_t timeout_ms = 0;
    std::string description;
};

std::expected<NormalizedExperimentSpec, ExperimentBridgeError> ValidateAndNormalizeSpec(
    const ExperimentJobSpec& spec) {
    if (spec.executable.empty() || spec.cwd.empty() ||
        ContainsNul(spec.executable) || ContainsNul(spec.cwd) ||
        ContainsNul(spec.description) || spec.description.size() > kMaxDescriptionBytes) {
        return std::unexpected(ExperimentBridgeError::InvalidConfig);
    }
    if (1 + spec.args.size() > kMaxArgvCount) {
        return std::unexpected(ExperimentBridgeError::InvalidConfig);
    }
    if (spec.env.size() > kMaxEnvRefCount) {
        return std::unexpected(ExperimentBridgeError::InvalidConfig);
    }

    const auto is_posix_abs = [](std::string_view p) {
        return !p.empty() && p[0] == '/';
    };
    const auto is_win_abs = [](std::string_view p) {
        return p.size() >= 3 &&
               ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) &&
               p[1] == ':' && (p[2] == '\\' || p[2] == '/');
    };
    const auto normalize_abs_path = [&](const std::string& raw) -> std::string {
        const fs::path p = platform::Utf8ToPath(raw);
        if (is_posix_abs(raw)) {
            std::string normalized = p.lexically_normal().generic_string();
            if (normalized.empty() || normalized[0] != '/') {
                normalized.insert(normalized.begin(), '/');
            }
            return normalized;
        }
        return platform::PathToUtf8(p.lexically_normal());
    };
    const bool exe_abs = is_posix_abs(spec.executable) || is_win_abs(spec.executable) ||
                         platform::Utf8ToPath(spec.executable).is_absolute();
    const bool cwd_abs = is_posix_abs(spec.cwd) || is_win_abs(spec.cwd) ||
                         platform::Utf8ToPath(spec.cwd).is_absolute();
    if (!exe_abs || !cwd_abs) {
        return std::unexpected(ExperimentBridgeError::InvalidConfig);
    }

    NormalizedExperimentSpec out;
    out.executable = normalize_abs_path(spec.executable);
    out.cwd = normalize_abs_path(spec.cwd);
    std::size_t total_argv_bytes = out.executable.size();

    out.args.reserve(spec.args.size());
    for (const std::string& arg : spec.args) {
        if (ContainsNul(arg)) {
            return std::unexpected(ExperimentBridgeError::InvalidConfig);
        }
        total_argv_bytes += arg.size();
        if (total_argv_bytes > kMaxArgvTotalBytes) {
            return std::unexpected(ExperimentBridgeError::InvalidConfig);
        }
        out.args.push_back(arg);
    }

    std::set<std::string> env_names;
    for (const std::string& ref : spec.env) {
        if (!IsValidEnvRefName(ref) || !env_names.insert(ref).second) {
            return std::unexpected(ExperimentBridgeError::InvalidConfig);
        }
    }
    out.env_refs.assign(env_names.begin(), env_names.end());
    out.timeout_ms = spec.timeout_ms;
    out.description = spec.description;
    return out;
}

Json RecordToJson(const ExperimentJobRecord& record) {
    return Json{
        {"session_id", record.session_id},
        {"project_id", record.project_id},
        {"client_job_id", record.client_job_id},
        {"spec_sha256", record.spec_sha256},
        {"runner_id", record.runner_id},
        {"job_id", record.job_id},
        {"job_nonce", record.job_nonce},
        {"state", record.state},
        {"dispatch_state", std::string(ExperimentDispatchStateName(record.dispatch_state))},
        {"exit_code", record.exit_code.has_value() ? Json(*record.exit_code) : Json(nullptr)},
        {"error_code", record.error_code},
        {"cancel_requested", record.cancel_requested},
        {"cancel_delivered", record.cancel_delivered},
        {"created_at_ms", record.created_at_ms},
        {"updated_at_ms", record.updated_at_ms},
    };
}

std::expected<ExperimentJobRecord, ExperimentBridgeError> RecordFromJson(
    const std::string& key,
    const Json& value,
    std::string_view pinned_runner_id) {
    if (!value.is_object()) {
        return std::unexpected(ExperimentBridgeError::CorruptLedger);
    }
    try {
        ExperimentJobRecord record;
        record.session_id = value.at("session_id").get<std::string>();
        record.project_id = value.at("project_id").get<std::string>();
        record.client_job_id = value.at("client_job_id").get<std::string>();
        record.spec_sha256 = value.at("spec_sha256").get<std::string>();
        record.runner_id = value.at("runner_id").get<std::string>();
        record.job_id = value.at("job_id").get<std::string>();
        record.job_nonce = value.at("job_nonce").get<std::string>();
        record.state = value.at("state").get<std::string>();
        const auto dispatch_name = value.at("dispatch_state").get<std::string>();
        const auto parsed_dispatch = ParseExperimentDispatchState(dispatch_name);
        if (!parsed_dispatch.has_value()) {
            return std::unexpected(ExperimentBridgeError::CorruptLedger);
        }
        record.dispatch_state = *parsed_dispatch;

        if (!value.contains("exit_code")) {
            return std::unexpected(ExperimentBridgeError::CorruptLedger);
        }
        if (value["exit_code"].is_null()) {
            record.exit_code = std::nullopt;
        } else if (value["exit_code"].is_number_integer()) {
            const auto code = value["exit_code"].get<std::int64_t>();
            if (code < std::numeric_limits<int>::min() || code > std::numeric_limits<int>::max()) {
                return std::unexpected(ExperimentBridgeError::CorruptLedger);
            }
            record.exit_code = static_cast<int>(code);
        } else {
            return std::unexpected(ExperimentBridgeError::CorruptLedger);
        }

        record.error_code = value.at("error_code").get<std::string>();
        record.cancel_requested = value.at("cancel_requested").get<bool>();
        record.cancel_delivered = value.at("cancel_delivered").get<bool>();
        record.created_at_ms = value.at("created_at_ms").get<std::int64_t>();
        record.updated_at_ms = value.at("updated_at_ms").get<std::int64_t>();

        if (!IsValidIdentity(record.session_id) || !IsValidIdentity(record.project_id) ||
            !IsValidIdentity(record.client_job_id) || !IsSha256Hex(record.spec_sha256) ||
            record.runner_id != pinned_runner_id || !IsKnownJobState(record.state) ||
            key != LedgerKey(record.session_id, record.client_job_id)) {
            return std::unexpected(ExperimentBridgeError::CorruptLedger);
        }
        if (!record.job_id.empty() || !record.job_nonce.empty()) {
            if (!IsHexId32(record.job_id) || !IsHexId32(record.job_nonce)) {
                return std::unexpected(ExperimentBridgeError::CorruptLedger);
            }
        }
        if (record.dispatch_state == ExperimentDispatchState::Confirmed &&
            (record.job_id.empty() || record.job_nonce.empty())) {
            return std::unexpected(ExperimentBridgeError::CorruptLedger);
        }
        if (record.cancel_delivered && !record.cancel_requested) {
            return std::unexpected(ExperimentBridgeError::CorruptLedger);
        }
        return record;
    } catch (...) {
        return std::unexpected(ExperimentBridgeError::CorruptLedger);
    }
}

}  // namespace

std::string_view ExperimentDispatchStateName(ExperimentDispatchState state) noexcept {
    switch (state) {
        case ExperimentDispatchState::PendingIntent:
            return "pending_intent";
        case ExperimentDispatchState::DispatchedUnconfirmed:
            return "dispatched_unconfirmed";
        case ExperimentDispatchState::Confirmed:
            return "confirmed";
        case ExperimentDispatchState::NeedsVerification:
            return "needs_verification";
        case ExperimentDispatchState::Completed:
            return "completed";
    }
    return "needs_verification";
}

std::optional<ExperimentDispatchState> ParseExperimentDispatchState(
    std::string_view name) noexcept {
    if (name == "pending_intent") {
        return ExperimentDispatchState::PendingIntent;
    }
    if (name == "dispatched_unconfirmed") {
        return ExperimentDispatchState::DispatchedUnconfirmed;
    }
    if (name == "confirmed") {
        return ExperimentDispatchState::Confirmed;
    }
    if (name == "needs_verification") {
        return ExperimentDispatchState::NeedsVerification;
    }
    if (name == "completed") {
        return ExperimentDispatchState::Completed;
    }
    return std::nullopt;
}

std::string_view ExperimentBridgeErrorCode(ExperimentBridgeError error) noexcept {
    switch (error) {
        case ExperimentBridgeError::InvalidConfig:
            return "runner.invalid_config";
        case ExperimentBridgeError::InvalidIdentity:
            return "runner.invalid_identity";
        case ExperimentBridgeError::IdempotencyConflict:
            return "runner.idempotency_conflict";
        case ExperimentBridgeError::RunnerMismatch:
            return "runner.identity_mismatch";
        case ExperimentBridgeError::RunnerUnavailable:
            return "runner.unavailable";
        case ExperimentBridgeError::Busy:
            return "runner.busy";
        case ExperimentBridgeError::RetentionLimit:
            return "runner.retention_limit";
        case ExperimentBridgeError::JobNotOwned:
            return "runner.job_not_owned";
        case ExperimentBridgeError::JobIndeterminate:
            return "runner.job_indeterminate";
        case ExperimentBridgeError::FullLogSyncDisabled:
            return "runner.full_log_sync_disabled";
        case ExperimentBridgeError::IoFailed:
            return "runner.io_failed";
        case ExperimentBridgeError::CorruptLedger:
            return "runner.corrupt_ledger";
        case ExperimentBridgeError::TransportError:
            return "runner.transport_error";
    }
    return "runner.transport_error";
}

std::expected<Json, ExperimentBridgeError> CanonicalExperimentSpecJson(
    const ExperimentJobSpec& spec) {
    auto normalized = ValidateAndNormalizeSpec(spec);
    if (!normalized) {
        return std::unexpected(normalized.error());
    }
    // nlohmann::json object uses std::map so keys serialize in deterministic sorted order.
    return Json{
        {"args", normalized->args},
        {"cwd", normalized->cwd},
        {"description", normalized->description},
        {"env", normalized->env_refs},
        {"executable", normalized->executable},
        {"timeout_ms", normalized->timeout_ms},
    };
}

std::expected<std::string, ExperimentBridgeError> ComputeExperimentSpecSha256(
    const ExperimentJobSpec& spec) {
    auto canonical = CanonicalExperimentSpecJson(spec);
    if (!canonical) {
        return std::unexpected(canonical.error());
    }
    return platform::Sha256Hex(canonical->dump());
}

std::expected<Json, ExperimentBridgeError> BuildRunnerWireSpecJson(
    const ExperimentJobSpec& spec) {
    auto normalized = ValidateAndNormalizeSpec(spec);
    if (!normalized) {
        return std::unexpected(normalized.error());
    }
    Json argv = Json::array();
    argv.push_back(normalized->executable);
    for (const std::string& arg : normalized->args) {
        argv.push_back(arg);
    }
    // Matches src/job_runner/common.cpp NormalizeSpec strictly: {"argv", "cwd", "env_refs"}.
    return Json{
        {"argv", std::move(argv)},
        {"cwd", normalized->cwd},
        {"env_refs", normalized->env_refs},
    };
}

RunnerRpcTransport MakeLocalMailboxRunnerTransport(
    fs::path runner_state_root,
    int timeout_ms) {
    return [root = std::move(runner_state_root), timeout_ms](
               const std::string& expected_runner_id,
               const Json& request_body) -> std::expected<Json, ExperimentBridgeError> {
        if (!IsHexId32(expected_runner_id)) {
            return std::unexpected(ExperimentBridgeError::InvalidIdentity);
        }
        if (timeout_ms < 1 || timeout_ms > 30000 || !request_body.is_object() ||
            request_body.dump().size() > kMaxExperimentRequestBytes / 2) {
            return std::unexpected(ExperimentBridgeError::InvalidConfig);
        }
        if (!VerifyMailboxPrivateDir(root) ||
            !VerifyMailboxPrivateDir(root / "requests") ||
            !VerifyMailboxPrivateDir(root / "responses")) {
            return std::unexpected(ExperimentBridgeError::RunnerUnavailable);
        }

        // Read-only verification of identity.json (never modified by clients).
        auto identity = ReadBoundedJsonFile(root / "identity.json", kMaxExperimentRequestBytes);
        if (!identity) {
            return std::unexpected(identity.error() == ExperimentBridgeError::CorruptLedger
                                       ? ExperimentBridgeError::CorruptLedger
                                       : ExperimentBridgeError::RunnerUnavailable);
        }
        if (!identity->is_object() ||
            !identity->contains("schemaVersion") ||
            !(*identity)["schemaVersion"].is_number_integer() ||
            (*identity)["schemaVersion"] != 1 ||
            !IsHexId32(GetStringOrEmpty(*identity, "runner_id")) ||
            !IsHexId32(GetStringOrEmpty(*identity, "auth_token"))) {
            return std::unexpected(ExperimentBridgeError::CorruptLedger);
        }
        if (GetStringOrEmpty(*identity, "runner_id") != expected_runner_id) {
            return std::unexpected(ExperimentBridgeError::RunnerMismatch);
        }

        auto endpoint = ReadBoundedJsonFile(root / "endpoint.json", kMaxExperimentRequestBytes);
        if (!endpoint) {
            return std::unexpected(endpoint.error() == ExperimentBridgeError::CorruptLedger
                                       ? ExperimentBridgeError::CorruptLedger
                                       : ExperimentBridgeError::RunnerUnavailable);
        }
        if (!endpoint->is_object() ||
            GetStringOrEmpty(*endpoint, "runner_id") != expected_runner_id ||
            !IsHexId32(GetStringOrEmpty(*endpoint, "boot_id"))) {
            return std::unexpected(ExperimentBridgeError::RunnerMismatch);
        }

        const auto request_id = RandomHex32();
        if (!request_id.has_value()) {
            return std::unexpected(ExperimentBridgeError::IoFailed);
        }
        const std::string filename = *request_id + ".json";
        const fs::path request_path = platform::FileIoPath(root / "requests" / filename);
        const fs::path response_path = platform::FileIoPath(root / "responses" / filename);

        const Json envelope{
            {"schemaVersion", 1},
            {"runner_id", expected_runner_id},
            {"boot_id", (*endpoint)["boot_id"]},
            {"auth_token", (*identity)["auth_token"]},
            {"request_id", *request_id},
            {"expires_at_ms", CurrentEpochMs() + timeout_ms},
            {"body", request_body},
        };
        if (!PublishMailboxJson(root / "requests", filename, envelope)) {
            return std::unexpected(ExperimentBridgeError::IoFailed);
        }

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            std::error_code ec;
            if (fs::exists(response_path, ec) && !ec) {
                auto response = ReadBoundedJsonFile(root / "responses" / filename,
                                                    kMaxExperimentRequestBytes);
                std::error_code remove_ec;
                fs::remove(response_path, remove_ec);
                fs::remove(request_path, remove_ec);
                if (!response) {
                    return std::unexpected(ExperimentBridgeError::TransportError);
                }
                if (!response->is_object() ||
                    GetStringOrEmpty(*response, "runner_id") != expected_runner_id ||
                    GetStringOrEmpty(*response, "request_id") != *request_id) {
                    return std::unexpected(ExperimentBridgeError::RunnerMismatch);
                }
                response->erase("request_id");
                return *response;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        std::error_code ignored;
        fs::remove(request_path, ignored);
        // Delivery may already have occurred; callers must reconcile instead of replaying start.
        return std::unexpected(ExperimentBridgeError::TransportError);
    };
}

std::expected<ExperimentJobBridge, ExperimentBridgeError> ExperimentJobBridge::Open(
    fs::path node_state_dir,
    std::string pinned_runner_id,
    RunnerRpcTransport transport,
    std::size_t max_jobs) {
    if (!IsHexId32(pinned_runner_id)) {
        return std::unexpected(ExperimentBridgeError::InvalidIdentity);
    }
    if (node_state_dir.empty() || !transport || max_jobs == 0) {
        return std::unexpected(ExperimentBridgeError::InvalidConfig);
    }

    const fs::path io_dir = platform::FileIoPath(node_state_dir);
    if (!platform::RejectReparsePoint(io_dir)) {
        return std::unexpected(ExperimentBridgeError::IoFailed);
    }
    if (!platform::CreateSecureDirectory(io_dir)) {
        return std::unexpected(ExperimentBridgeError::IoFailed);
    }

    ExperimentJobBridge bridge;
    bridge.node_state_dir_ = std::move(node_state_dir);
    bridge.ledger_path_ = bridge.node_state_dir_ / "experiments_ledger.json";
    bridge.pinned_runner_id_ = std::move(pinned_runner_id);
    bridge.transport_ = std::move(transport);
    bridge.max_jobs_ = max_jobs;

    const fs::path io_ledger = platform::FileIoPath(bridge.ledger_path_);
    if (!platform::RejectReparsePoint(io_ledger)) {
        return std::unexpected(ExperimentBridgeError::IoFailed);
    }

    std::error_code ec;
    const bool exists = fs::exists(io_ledger, ec);
    if (ec) {
        return std::unexpected(ExperimentBridgeError::IoFailed);
    }

    if (exists) {
        auto parsed = ReadBoundedJsonFile(bridge.ledger_path_, kMaxExperimentLedgerBytes);
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        if (!parsed->is_object() ||
            !parsed->contains("schemaVersion") ||
            !(*parsed)["schemaVersion"].is_number_integer() ||
            (*parsed)["schemaVersion"] != kExperimentLedgerSchemaVersion ||
            !parsed->contains("runner_id") ||
            !(*parsed)["runner_id"].is_string() ||
            !parsed->contains("records") ||
            !(*parsed)["records"].is_object() ||
            !parsed->contains("sha256") ||
            !(*parsed)["sha256"].is_string()) {
            return std::unexpected(ExperimentBridgeError::CorruptLedger);
        }
        if ((*parsed)["runner_id"].get<std::string>() != bridge.pinned_runner_id_) {
            return std::unexpected(ExperimentBridgeError::RunnerMismatch);
        }
        const Json& records = (*parsed)["records"];
        if ((*parsed)["sha256"].get<std::string>() != platform::Sha256Hex(records.dump())) {
            return std::unexpected(ExperimentBridgeError::CorruptLedger);
        }

        std::set<std::string> seen_job_ids;
        for (auto it = records.begin(); it != records.end(); ++it) {
            auto record = RecordFromJson(it.key(), it.value(), bridge.pinned_runner_id_);
            if (!record) {
                return std::unexpected(record.error());
            }
            if (!record->job_id.empty() && !seen_job_ids.insert(record->job_id).second) {
                return std::unexpected(ExperimentBridgeError::CorruptLedger);
            }
            bridge.records_.emplace(it.key(), std::move(*record));
        }
    } else {
        auto saved = bridge.SaveLedger();
        if (!saved) {
            return std::unexpected(saved.error());
        }
    }

    return bridge;
}

std::expected<void, ExperimentBridgeError> ExperimentJobBridge::SaveLedger() const {
    const fs::path io_ledger = platform::FileIoPath(ledger_path_);
    if (!platform::RejectReparsePoint(io_ledger)) {
        return std::unexpected(ExperimentBridgeError::IoFailed);
    }

    Json records = Json::object();
    for (const auto& [key, record] : records_) {
        records[key] = RecordToJson(record);
    }
    const Json envelope{
        {"schemaVersion", kExperimentLedgerSchemaVersion},
        {"runner_id", pinned_runner_id_},
        {"records", records},
        {"sha256", platform::Sha256Hex(records.dump())},
    };
    const std::string bytes = envelope.dump();
    if (bytes.size() > kMaxExperimentLedgerBytes) {
        return std::unexpected(ExperimentBridgeError::RetentionLimit);
    }
    auto written = platform::AtomicWriteFile(
        ledger_path_, bytes, platform::WriteDurability::ProcessCrashDurability);
    if (!written) {
        return std::unexpected(ExperimentBridgeError::IoFailed);
    }
    return {};
}

std::string* ExperimentJobBridge::FindKeyByJobId(std::string_view job_id) noexcept {
    if (job_id.empty()) {
        return nullptr;
    }
    for (auto& [key, record] : records_) {
        if (record.job_id == job_id) {
            return const_cast<std::string*>(&key);
        }
    }
    return nullptr;
}

const std::string* ExperimentJobBridge::FindKeyByJobId(std::string_view job_id) const noexcept {
    if (job_id.empty()) {
        return nullptr;
    }
    for (const auto& [key, record] : records_) {
        if (record.job_id == job_id) {
            return &key;
        }
    }
    return nullptr;
}

std::expected<void, ExperimentBridgeError> ExperimentJobBridge::ApplyRunnerJobSnapshot(
    ExperimentJobRecord& record,
    const Json& reply,
    bool expect_existing_identity,
    std::int64_t now_ms) {
    if (!reply.is_object() || !reply.contains("job") || !reply["job"].is_object()) {
        return std::unexpected(ExperimentBridgeError::TransportError);
    }
    const Json& job = reply["job"];
    const std::string job_id = GetStringOrEmpty(job, "job_id");
    const std::string job_nonce = GetStringOrEmpty(job, "job_nonce");
    const std::string session_id = GetStringOrEmpty(job, "session_id");
    const std::string raw_state = GetStringOrEmpty(job, "state");

    if (!IsHexId32(job_id) || !IsHexId32(job_nonce) ||
        session_id != record.session_id || !IsKnownJobState(raw_state) ||
        raw_state == "needs_verification") {
        return std::unexpected(ExperimentBridgeError::TransportError);
    }

    if (expect_existing_identity) {
        if (record.job_id != job_id || record.job_nonce != job_nonce) {
            return std::unexpected(ExperimentBridgeError::RunnerMismatch);
        }
    } else {
        if (const std::string* existing_key = FindKeyByJobId(job_id);
            existing_key != nullptr &&
            *existing_key != LedgerKey(record.session_id, record.client_job_id)) {
            return std::unexpected(ExperimentBridgeError::CorruptLedger);
        }
        record.job_id = job_id;
        record.job_nonce = job_nonce;
    }

    std::optional<int> exit_code;
    if (job.contains("exit_code") && !job["exit_code"].is_null()) {
        if (!job["exit_code"].is_number_integer()) {
            return std::unexpected(ExperimentBridgeError::TransportError);
        }
        const auto code = job["exit_code"].get<std::int64_t>();
        if (code < std::numeric_limits<int>::min() || code > std::numeric_limits<int>::max()) {
            return std::unexpected(ExperimentBridgeError::TransportError);
        }
        exit_code = static_cast<int>(code);
    }

    const bool has_cancel_delivered_field =
        job.contains("cancel_delivered") && job["cancel_delivered"].is_boolean();
    const bool reply_cancel_delivered =
        has_cancel_delivered_field ? job["cancel_delivered"].get<bool>() : false;

    if (job.contains("cancel_requested") && job["cancel_requested"].is_boolean()) {
        record.cancel_requested = record.cancel_requested || job["cancel_requested"].get<bool>();
    }
    if (job.contains("error_code") && job["error_code"].is_string()) {
        record.error_code = job["error_code"].get<std::string>();
    }

    if (raw_state == "cancelled") {
        // Never mark a job cancelled without exit evidence from the Runner.
        // Note: src/job_runner/server.cpp Snapshot() omits `cancel_delivered`
        // and only transitions to "cancelled" once cancel_delivered && exit_code
        // are persisted. Reject explicit `cancel_delivered: false` or missing `exit_code`.
        const bool cancel_confirmed =
            exit_code.has_value() && (!has_cancel_delivered_field || reply_cancel_delivered);
        if (cancel_confirmed) {
            record.state = "cancelled";
            record.exit_code = exit_code;
            record.cancel_requested = true;
            record.cancel_delivered = true;
            record.dispatch_state = ExperimentDispatchState::Completed;
        } else {
            record.cancel_requested = true;
            if (record.state == "cancelled" || record.state == "needs_verification") {
                record.state = "running";
            }
            record.dispatch_state = ExperimentDispatchState::Confirmed;
        }
    } else {
        record.state = raw_state;
        record.exit_code = exit_code;
        if (reply_cancel_delivered) {
            record.cancel_requested = true;
            record.cancel_delivered = true;
        }
        record.dispatch_state = IsTerminalJobState(raw_state)
                                    ? ExperimentDispatchState::Completed
                                    : ExperimentDispatchState::Confirmed;
    }

    record.updated_at_ms = now_ms;
    return {};
}

std::expected<RunnerInfo, ExperimentBridgeError> ExperimentJobBridge::QueryRunnerInfo() {
    auto reply = transport_(pinned_runner_id_, Json{{"method", "runner.info"}});
    if (!reply) {
        return std::unexpected(reply.error());
    }
    if (!reply->is_object()) {
        return std::unexpected(ExperimentBridgeError::TransportError);
    }
    if (!GetBoolOrFalse(*reply, "ok")) {
        const std::string code = ExtractErrorCode(*reply);
        return std::unexpected(MapRunnerErrorCode(code));
    }
    const std::string reply_runner_id = GetStringOrEmpty(*reply, "runner_id");
    if (!IsHexId32(reply_runner_id) || reply_runner_id != pinned_runner_id_) {
        return std::unexpected(ExperimentBridgeError::RunnerMismatch);
    }

    RunnerInfo info;
    info.runner_id = reply_runner_id;
    info.boot_id = GetStringOrEmpty(*reply, "boot_id");
    if (reply->contains("active_jobs")) {
        const auto& active_val = (*reply)["active_jobs"];
        if (active_val.is_number_unsigned()) {
            info.active_jobs = active_val.get<std::size_t>();
        } else if (active_val.is_number_integer()) {
            const auto signed_jobs = active_val.get<std::int64_t>();
            if (signed_jobs >= 0) {
                info.active_jobs = static_cast<std::size_t>(signed_jobs);
            }
        }
    }
    if (reply->contains("capabilities") && (*reply)["capabilities"].is_object()) {
        info.capabilities = (*reply)["capabilities"];
    }
    return info;
}

std::expected<ExperimentJobRecord, ExperimentBridgeError> ExperimentJobBridge::StartJob(
    std::string_view session_id,
    std::string_view project_id,
    std::string_view client_job_id,
    const ExperimentJobSpec& spec,
    std::int64_t now_ms) {
    if (!IsValidIdentity(session_id) || !IsValidIdentity(project_id) ||
        !IsValidIdentity(client_job_id)) {
        return std::unexpected(ExperimentBridgeError::InvalidIdentity);
    }

    auto spec_sha = ComputeExperimentSpecSha256(spec);
    if (!spec_sha) {
        return std::unexpected(spec_sha.error());
    }
    auto wire_spec = BuildRunnerWireSpecJson(spec);
    if (!wire_spec) {
        return std::unexpected(wire_spec.error());
    }

    const std::string key = LedgerKey(session_id, client_job_id);
    if (const auto it = records_.find(key); it != records_.end()) {
        if (it->second.spec_sha256 != *spec_sha || it->second.project_id != project_id) {
            return std::unexpected(ExperimentBridgeError::IdempotencyConflict);
        }
        // Idempotent hit: never re-send job.start (especially for
        // DispatchedUnconfirmed or NeedsVerification entries).
        return it->second;
    }

    if (records_.size() >= max_jobs_) {
        return std::unexpected(ExperimentBridgeError::RetentionLimit);
    }

    ExperimentJobRecord pending;
    pending.session_id = std::string(session_id);
    pending.project_id = std::string(project_id);
    pending.client_job_id = std::string(client_job_id);
    pending.spec_sha256 = std::move(*spec_sha);
    pending.runner_id = pinned_runner_id_;
    pending.state = "starting";
    pending.dispatch_state = ExperimentDispatchState::DispatchedUnconfirmed;
    pending.created_at_ms = now_ms;
    pending.updated_at_ms = now_ms;

    auto [it, inserted] = records_.emplace(key, std::move(pending));
    (void)inserted;
    // Persist DispatchedUnconfirmed BEFORE calling transport so a crash or lost
    // receipt can never cause duplicate execution on retry or recovery.
    if (auto saved = SaveLedger(); !saved) {
        records_.erase(it);
        return std::unexpected(saved.error());
    }

    const Json request{
        {"method", "job.start"},
        {"session_id", it->second.session_id},
        {"client_job_id", it->second.client_job_id},
        {"spec", std::move(*wire_spec)},
    };
    auto reply = transport_(pinned_runner_id_, request);
    if (!reply) {
        it->second.error_code = std::string(ExperimentBridgeErrorCode(reply.error()));
        it->second.updated_at_ms = now_ms;
        (void)SaveLedger();
        return std::unexpected(reply.error());
    }
    if (!reply->is_object()) {
        it->second.error_code = std::string(ExperimentBridgeErrorCode(ExperimentBridgeError::TransportError));
        it->second.updated_at_ms = now_ms;
        (void)SaveLedger();
        return std::unexpected(ExperimentBridgeError::TransportError);
    }
    if (reply->contains("runner_id") && GetStringOrEmpty(*reply, "runner_id") != pinned_runner_id_) {
        it->second.error_code = std::string(ExperimentBridgeErrorCode(ExperimentBridgeError::RunnerMismatch));
        it->second.updated_at_ms = now_ms;
        (void)SaveLedger();
        return std::unexpected(ExperimentBridgeError::RunnerMismatch);
    }
    if (!GetBoolOrFalse(*reply, "ok")) {
        const std::string code = ExtractErrorCode(*reply);
        const ExperimentBridgeError mapped = MapRunnerErrorCode(code);
        it->second.error_code = code.empty() ? std::string(ExperimentBridgeErrorCode(mapped)) : code;
        it->second.updated_at_ms = now_ms;
        if (IsDefinitivePreExecutionRejection(code)) {
            it->second.state = "failed";
            it->second.dispatch_state = ExperimentDispatchState::Completed;
        }
        (void)SaveLedger();
        return std::unexpected(mapped);
    }

    if (auto applied = ApplyRunnerJobSnapshot(it->second, *reply, false, now_ms); !applied) {
        it->second.error_code = std::string(ExperimentBridgeErrorCode(applied.error()));
        it->second.updated_at_ms = now_ms;
        (void)SaveLedger();
        return std::unexpected(applied.error());
    }
    if (auto saved = SaveLedger(); !saved) {
        return std::unexpected(saved.error());
    }
    return it->second;
}

std::expected<ExperimentJobRecord, ExperimentBridgeError> ExperimentJobBridge::GetJob(
    std::string_view session_id,
    std::string_view job_id,
    std::int64_t now_ms) {
    if (!IsValidIdentity(session_id) || job_id.empty()) {
        return std::unexpected(ExperimentBridgeError::InvalidIdentity);
    }
    std::string* key = FindKeyByJobId(job_id);
    if (key == nullptr) {
        return std::unexpected(ExperimentBridgeError::JobNotOwned);
    }
    ExperimentJobRecord& record = records_.at(*key);
    if (record.session_id != session_id) {
        return std::unexpected(ExperimentBridgeError::JobNotOwned);
    }

    if (record.dispatch_state == ExperimentDispatchState::Confirmed &&
        !IsTerminalJobState(record.state)) {
        const Json request{
            {"method", "job.get"},
            {"session_id", record.session_id},
            {"job_id", record.job_id},
            {"job_nonce", record.job_nonce},
        };
        auto reply = transport_(pinned_runner_id_, request);
        if (!reply) {
            return std::unexpected(reply.error());
        }
        if (!reply->is_object()) {
            return std::unexpected(ExperimentBridgeError::TransportError);
        }
        if (reply->contains("runner_id") && GetStringOrEmpty(*reply, "runner_id") != pinned_runner_id_) {
            return std::unexpected(ExperimentBridgeError::RunnerMismatch);
        }
        if (!GetBoolOrFalse(*reply, "ok")) {
            const std::string code = ExtractErrorCode(*reply);
            return std::unexpected(MapRunnerErrorCode(code));
        }
        if (auto applied = ApplyRunnerJobSnapshot(record, *reply, true, now_ms); !applied) {
            return std::unexpected(applied.error());
        }
        if (auto saved = SaveLedger(); !saved) {
            return std::unexpected(saved.error());
        }
    }
    return record;
}

std::vector<ExperimentJobRecord> ExperimentJobBridge::ListSessionJobs(
    std::string_view session_id) const {
    std::vector<ExperimentJobRecord> result;
    for (const auto& [key, record] : records_) {
        (void)key;
        if (record.session_id == session_id) {
            result.push_back(record);
        }
    }
    std::sort(result.begin(), result.end(),
              [](const ExperimentJobRecord& a, const ExperimentJobRecord& b) {
                  if (a.created_at_ms != b.created_at_ms) {
                      return a.created_at_ms < b.created_at_ms;
                  }
                  return a.client_job_id < b.client_job_id;
              });
    return result;
}

std::expected<ExperimentJobRecord, ExperimentBridgeError> ExperimentJobBridge::CancelJob(
    std::string_view session_id,
    std::string_view job_id,
    std::int64_t now_ms) {
    if (!IsValidIdentity(session_id) || job_id.empty()) {
        return std::unexpected(ExperimentBridgeError::InvalidIdentity);
    }
    std::string* key = FindKeyByJobId(job_id);
    if (key == nullptr) {
        return std::unexpected(ExperimentBridgeError::JobNotOwned);
    }
    ExperimentJobRecord& record = records_.at(*key);
    if (record.session_id != session_id) {
        return std::unexpected(ExperimentBridgeError::JobNotOwned);
    }
    if (record.dispatch_state == ExperimentDispatchState::DispatchedUnconfirmed ||
        record.dispatch_state == ExperimentDispatchState::NeedsVerification ||
        record.state == "indeterminate" || record.state == "needs_verification") {
        return std::unexpected(ExperimentBridgeError::JobIndeterminate);
    }
    if (IsTerminalJobState(record.state)) {
        return record;
    }

    const bool prev_cancel_requested = record.cancel_requested;
    const std::int64_t prev_updated_at = record.updated_at_ms;
    record.cancel_requested = true;
    record.updated_at_ms = now_ms;
    if (auto saved = SaveLedger(); !saved) {
        record.cancel_requested = prev_cancel_requested;
        record.updated_at_ms = prev_updated_at;
        return std::unexpected(saved.error());
    }

    const Json request{
        {"method", "job.cancel"},
        {"session_id", record.session_id},
        {"job_id", record.job_id},
        {"job_nonce", record.job_nonce},
    };
    auto reply = transport_(pinned_runner_id_, request);
    if (!reply) {
        return std::unexpected(reply.error());
    }
    if (!reply->is_object()) {
        return std::unexpected(ExperimentBridgeError::TransportError);
    }
    if (reply->contains("runner_id") && GetStringOrEmpty(*reply, "runner_id") != pinned_runner_id_) {
        return std::unexpected(ExperimentBridgeError::RunnerMismatch);
    }
    if (!GetBoolOrFalse(*reply, "ok")) {
        const std::string code = ExtractErrorCode(*reply);
        const ExperimentBridgeError mapped = MapRunnerErrorCode(code);
        if (mapped == ExperimentBridgeError::JobIndeterminate) {
            record.state = "indeterminate";
            record.error_code = code;
            record.dispatch_state = ExperimentDispatchState::Completed;
            record.updated_at_ms = now_ms;
            (void)SaveLedger();
        }
        return std::unexpected(mapped);
    }

    if (auto applied = ApplyRunnerJobSnapshot(record, *reply, true, now_ms); !applied) {
        return std::unexpected(applied.error());
    }
    if (auto saved = SaveLedger(); !saved) {
        return std::unexpected(saved.error());
    }
    return record;
}

std::expected<std::string, ExperimentBridgeError> ExperimentJobBridge::ReadFullJobLogs(
    std::string_view session_id,
    std::string_view job_id) const {
    (void)session_id;
    (void)job_id;
    return std::unexpected(ExperimentBridgeError::FullLogSyncDisabled);
}

std::expected<ExperimentReconcileSummary, ExperimentBridgeError>
ExperimentJobBridge::ReconcileOnNodeRecovery(std::int64_t now_ms) {
    ExperimentReconcileSummary summary;
    bool changed = false;

    for (auto& [key, record] : records_) {
        (void)key;
        if (record.dispatch_state == ExperimentDispatchState::DispatchedUnconfirmed) {
            record.dispatch_state = ExperimentDispatchState::NeedsVerification;
            record.state = "needs_verification";
            record.updated_at_ms = now_ms;
            summary.needs_verification_keys.push_back(record.client_job_id);
            changed = true;
            continue;
        }
        if (record.dispatch_state == ExperimentDispatchState::NeedsVerification) {
            summary.needs_verification_keys.push_back(record.client_job_id);
            continue;
        }
        if (record.dispatch_state == ExperimentDispatchState::Confirmed &&
            !IsTerminalJobState(record.state)) {
            const Json request{
                {"method", "job.get"},
                {"session_id", record.session_id},
                {"job_id", record.job_id},
                {"job_nonce", record.job_nonce},
            };
            auto reply = transport_(pinned_runner_id_, request);
            if (!reply) {
                if (reply.error() == ExperimentBridgeError::RunnerMismatch) {
                    record.dispatch_state = ExperimentDispatchState::NeedsVerification;
                    record.state = "needs_verification";
                    record.error_code =
                        std::string(ExperimentBridgeErrorCode(ExperimentBridgeError::RunnerMismatch));
                    record.updated_at_ms = now_ms;
                    summary.needs_verification_keys.push_back(record.client_job_id);
                    changed = true;
                } else {
                    record.error_code = std::string(ExperimentBridgeErrorCode(reply.error()));
                    record.updated_at_ms = now_ms;
                    summary.unreachable_job_ids.push_back(record.job_id);
                    changed = true;
                }
                continue;
            }
            if (!reply->is_object()) {
                record.error_code =
                    std::string(ExperimentBridgeErrorCode(ExperimentBridgeError::TransportError));
                record.updated_at_ms = now_ms;
                summary.unreachable_job_ids.push_back(record.job_id);
                changed = true;
                continue;
            }
            if (reply->contains("runner_id") && GetStringOrEmpty(*reply, "runner_id") != pinned_runner_id_) {
                record.dispatch_state = ExperimentDispatchState::NeedsVerification;
                record.state = "needs_verification";
                record.error_code =
                    std::string(ExperimentBridgeErrorCode(ExperimentBridgeError::RunnerMismatch));
                record.updated_at_ms = now_ms;
                summary.needs_verification_keys.push_back(record.client_job_id);
                changed = true;
                continue;
            }
            if (!GetBoolOrFalse(*reply, "ok")) {
                const std::string code = ExtractErrorCode(*reply);
                const ExperimentBridgeError mapped = MapRunnerErrorCode(code);
                if (mapped == ExperimentBridgeError::RunnerUnavailable ||
                    mapped == ExperimentBridgeError::TransportError) {
                    record.error_code =
                        code.empty() ? std::string(ExperimentBridgeErrorCode(mapped)) : code;
                    record.updated_at_ms = now_ms;
                    summary.unreachable_job_ids.push_back(record.job_id);
                } else {
                    record.dispatch_state = ExperimentDispatchState::NeedsVerification;
                    record.state = "needs_verification";
                    record.error_code =
                        code.empty() ? std::string(ExperimentBridgeErrorCode(mapped)) : code;
                    record.updated_at_ms = now_ms;
                    summary.needs_verification_keys.push_back(record.client_job_id);
                }
                changed = true;
                continue;
            }

            if (auto applied = ApplyRunnerJobSnapshot(record, *reply, true, now_ms); !applied) {
                record.dispatch_state = ExperimentDispatchState::NeedsVerification;
                record.state = "needs_verification";
                record.error_code = std::string(ExperimentBridgeErrorCode(applied.error()));
                record.updated_at_ms = now_ms;
                summary.needs_verification_keys.push_back(record.client_job_id);
                changed = true;
                continue;
            }
            changed = true;
            if (IsTerminalJobState(record.state)) {
                summary.completed_job_ids.push_back(record.job_id);
            } else {
                summary.reattached_job_ids.push_back(record.job_id);
            }
        }
    }

    if (changed) {
        if (auto saved = SaveLedger(); !saved) {
            return std::unexpected(saved.error());
        }
    }
    return summary;
}

std::size_t ExperimentJobBridge::ActiveJobCount() const noexcept {
    std::size_t count = 0;
    for (const auto& [key, record] : records_) {
        (void)key;
        if (record.dispatch_state == ExperimentDispatchState::Confirmed &&
            IsActiveJobState(record.state)) {
            ++count;
        }
    }
    return count;
}

}  // namespace lubancode::remote
