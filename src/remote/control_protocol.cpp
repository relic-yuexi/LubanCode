#include "remote/control_protocol.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <limits>
#include <set>
#include <utility>

#include "platform/atomic_write.hpp"
#include "platform/bounded_read.hpp"
#include "platform/paths.hpp"
#include "platform/secure_file.hpp"
#include "platform/sha256.hpp"
#include "platform/text_encoding.hpp"
#include "trajectory/canonical_json.hpp"

namespace lubancode::remote {
namespace {

constexpr std::size_t kSha256BlockBytes = 64;

bool IsValidIdChar(char raw) noexcept {
    const auto ch = static_cast<unsigned char>(raw);
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == ':';
}

bool IsValidId(std::string_view value, std::size_t max_len = 128) noexcept {
    if (value.empty() || value.size() > max_len) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), IsValidIdChar);
}

bool IsValidReasonCode(std::string_view value) noexcept {
    if (value.size() > 64) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char raw) {
        const auto ch = static_cast<unsigned char>(raw);
        return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
               ch == '_' || ch == '.' || ch == '-';
    });
}

bool IsLowerHex64(std::string_view value) noexcept {
    if (value.size() != 64) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
}

bool HasNul(std::string_view value) noexcept {
    return value.find('\0') != std::string_view::npos;
}

bool HasCrLfOrNul(std::string_view value) noexcept {
    return value.find_first_of("\r\n\0", 0, 3) != std::string_view::npos;
}

bool HasControlChars(std::string_view value) noexcept {
    return std::any_of(value.begin(), value.end(), [](char raw) {
        const auto ch = static_cast<unsigned char>(raw);
        return ch < 0x20 || ch == 0x7f;
    });
}

bool CheckClosedKeys(const nlohmann::json& obj, const std::set<std::string_view>& allowed) {
    if (!obj.is_object() || obj.size() != allowed.size()) {
        return false;
    }
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        if (!allowed.contains(it.key())) {
            return false;
        }
    }
    return true;
}

std::string DigestToHex(const std::array<std::byte, 32>& digest) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (const std::byte b : digest) {
        const auto v = static_cast<unsigned char>(b);
        out.push_back(kHex[(v >> 4) & 0x0f]);
        out.push_back(kHex[v & 0x0f]);
    }
    return out;
}

bool ConstantTimeEqualBytes(const std::array<std::byte, 32>& a,
                            const std::array<std::byte, 32>& b) noexcept {
    unsigned diff = 0;
    for (std::size_t i = 0; i < 32; ++i) {
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    }
    return diff == 0;
}

bool ReadStrictUint32(const nlohmann::json& v, std::uint32_t& out) noexcept {
    std::uint64_t tmp = 0;
    if (v.is_number_unsigned()) {
        tmp = v.get<std::uint64_t>();
    } else if (v.is_number_integer()) {
        const auto s = v.get<std::int64_t>();
        if (s < 0) {
            return false;
        }
        tmp = static_cast<std::uint64_t>(s);
    } else {
        return false;
    }
    if (tmp > std::numeric_limits<std::uint32_t>::max()) {
        return false;
    }
    out = static_cast<std::uint32_t>(tmp);
    return true;
}

bool ReadStrictUint64(const nlohmann::json& v, std::uint64_t& out) noexcept {
    if (v.is_number_unsigned()) {
        out = v.get<std::uint64_t>();
        return true;
    }
    if (v.is_number_integer()) {
        const auto s = v.get<std::int64_t>();
        if (s < 0) {
            return false;
        }
        out = static_cast<std::uint64_t>(s);
        return true;
    }
    return false;
}

bool ReadStrictInt64(const nlohmann::json& v, std::int64_t& out) noexcept {
    if (v.is_number_integer()) {
        out = v.get<std::int64_t>();
        return true;
    }
    if (v.is_number_unsigned()) {
        const auto u = v.get<std::uint64_t>();
        if (u > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return false;
        }
        out = static_cast<std::int64_t>(u);
        return true;
    }
    return false;
}

}  // namespace

std::string_view ProtocolErrorCode(ProtocolError error) noexcept {
    switch (error) {
        case ProtocolError::InvalidIdentity: return "protocol_invalid_identity";
        case ProtocolError::InvalidCredentialFingerprint:
            return "protocol_invalid_credential_fingerprint";
        case ProtocolError::InvalidSchema: return "protocol_invalid_schema";
        case ProtocolError::InvalidPayload: return "protocol_invalid_payload";
        case ProtocolError::InvalidState: return "protocol_invalid_state";
        case ProtocolError::InvalidUtf8: return "protocol_invalid_utf8";
        case ProtocolError::ContainsNul: return "protocol_contains_nul";
        case ProtocolError::PayloadTooLarge: return "protocol_payload_too_large";
        case ProtocolError::IoFailed: return "protocol_io_failed";
        case ProtocolError::InvalidSseFrame: return "protocol_invalid_sse_frame";
        case ProtocolError::SseBufferOverflow: return "protocol_sse_buffer_overflow";
        case ProtocolError::InvalidSignature: return "protocol_invalid_signature";
        case ProtocolError::InvalidTimestamp: return "protocol_invalid_timestamp";
        case ProtocolError::SignatureMismatch: return "protocol_signature_mismatch";
        case ProtocolError::InvalidBearerToken: return "protocol_invalid_bearer_token";
    }
    return "protocol_invalid_error";
}

std::string ComputeCredentialFingerprint(std::string_view credential) {
    return platform::Sha256Hex(credential);
}

std::expected<void, ProtocolError> ValidateNodeIdentity(const NodeIdentity& identity) {
    if (!IsValidId(identity.controller_id) || !IsValidId(identity.node_id)) {
        return std::unexpected(ProtocolError::InvalidIdentity);
    }
    if (!IsLowerHex64(identity.credential_fingerprint)) {
        return std::unexpected(ProtocolError::InvalidCredentialFingerprint);
    }
    return {};
}

std::expected<NodeIdentity, ProtocolError> LoadNodeIdentity(const std::filesystem::path& path) {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (ec || !std::filesystem::exists(status)) {
        return std::unexpected(ProtocolError::IoFailed);
    }
    if (!platform::RejectReparsePoint(path)) {
        return std::unexpected(ProtocolError::IoFailed);
    }
    auto bytes = platform::ReadBoundedRegularFile(platform::FileIoPath(path), kMaxIdentityFileBytes);
    if (!bytes) {
        return std::unexpected(ProtocolError::IoFailed);
    }
    if (HasNul(*bytes)) {
        return std::unexpected(ProtocolError::ContainsNul);
    }
    if (!platform::IsValidUtf8(*bytes)) {
        return std::unexpected(ProtocolError::InvalidUtf8);
    }
    const auto parsed = nlohmann::json::parse(*bytes, nullptr, false);
    if (parsed.is_discarded()) {
        return std::unexpected(ProtocolError::InvalidPayload);
    }
    static const std::set<std::string_view> kFields{
        "schema", "controllerId", "nodeId", "credentialFingerprint"};
    if (!CheckClosedKeys(parsed, kFields)) {
        return std::unexpected(ProtocolError::InvalidSchema);
    }
    if (!parsed["schema"].is_string() ||
        parsed["schema"].get_ref<const std::string&>() != kNodeIdentitySchema) {
        return std::unexpected(ProtocolError::InvalidSchema);
    }
    if (!parsed["controllerId"].is_string() || !parsed["nodeId"].is_string() ||
        !parsed["credentialFingerprint"].is_string()) {
        return std::unexpected(ProtocolError::InvalidPayload);
    }
    NodeIdentity identity{
        parsed["controllerId"].get<std::string>(),
        parsed["nodeId"].get<std::string>(),
        parsed["credentialFingerprint"].get<std::string>(),
    };
    if (auto ok = ValidateNodeIdentity(identity); !ok) {
        return std::unexpected(ok.error());
    }
    return identity;
}

std::expected<NodeIdentity, ProtocolError> LoadNodeIdentityUtf8(const std::string& utf8_path) {
    if (utf8_path.empty() || HasNul(utf8_path) || !platform::IsValidUtf8(utf8_path)) {
        return std::unexpected(ProtocolError::IoFailed);
    }
    return LoadNodeIdentity(platform::Utf8ToPath(utf8_path));
}

std::expected<void, ProtocolError> SaveNodeIdentity(const std::filesystem::path& path,
                                                    const NodeIdentity& identity) {
    if (auto ok = ValidateNodeIdentity(identity); !ok) {
        return std::unexpected(ok.error());
    }
    if (path.empty()) {
        return std::unexpected(ProtocolError::IoFailed);
    }
    std::error_code ec;
    const auto existing = std::filesystem::symlink_status(path, ec);
    if (!ec && std::filesystem::exists(existing)) {
        if (!platform::RejectReparsePoint(path)) {
            return std::unexpected(ProtocolError::IoFailed);
        }
    }
    const auto parent = path.parent_path();
    if (!parent.empty()) {
        if (!platform::CreateSecureDirectory(parent)) {
            return std::unexpected(ProtocolError::IoFailed);
        }
    }
    nlohmann::json obj{
        {"schema", std::string(kNodeIdentitySchema)},
        {"controllerId", identity.controller_id},
        {"nodeId", identity.node_id},
        {"credentialFingerprint", identity.credential_fingerprint},
    };
    auto canonical = trajectory::CanonicalJsonDump(obj);
    if (!canonical) {
        return std::unexpected(ProtocolError::InvalidPayload);
    }
    if (canonical->size() > kMaxIdentityFileBytes) {
        return std::unexpected(ProtocolError::PayloadTooLarge);
    }
    auto written = platform::AtomicWriteFile(
        path, *canonical, platform::WriteDurability::ProcessCrashDurability);
    if (!written) {
        return std::unexpected(ProtocolError::IoFailed);
    }
    return {};
}

std::expected<void, ProtocolError> SaveNodeIdentityUtf8(const std::string& utf8_path,
                                                        const NodeIdentity& identity) {
    if (utf8_path.empty() || HasNul(utf8_path) || !platform::IsValidUtf8(utf8_path)) {
        return std::unexpected(ProtocolError::IoFailed);
    }
    return SaveNodeIdentity(platform::Utf8ToPath(utf8_path), identity);
}

std::expected<nlohmann::json, ProtocolError> BuildHelloPayload(const HelloMessage& msg) {
    if (msg.protocol_version != kControlProtocolVersion) {
        return std::unexpected(ProtocolError::InvalidSchema);
    }
    if (auto ok = ValidateNodeIdentity(msg.identity); !ok) {
        return std::unexpected(ok.error());
    }
    if (!IsValidId(msg.program_version, 64) || !IsValidId(msg.boot_id) ||
        !IsValidId(msg.os, 64) || !IsValidId(msg.arch, 64) ||
        msg.worker_concurrency_limit == 0) {
        return std::unexpected(ProtocolError::InvalidPayload);
    }
    if (HasNul(msg.node_label) || HasControlChars(msg.node_label) ||
        !platform::IsValidUtf8(msg.node_label) || msg.node_label.size() > 128) {
        return std::unexpected(ProtocolError::InvalidPayload);
    }
    if (msg.allowed_projects.size() > 64) {
        return std::unexpected(ProtocolError::PayloadTooLarge);
    }
    for (const auto& proj : msg.allowed_projects) {
        if (!IsValidId(proj, 128)) {
            return std::unexpected(ProtocolError::InvalidPayload);
        }
    }
    return nlohmann::json{
        {"type", "HELLO"},
        {"protocolVersion", msg.protocol_version},
        {"programVersion", msg.program_version},
        {"controllerId", msg.identity.controller_id},
        {"nodeId", msg.identity.node_id},
        {"credentialFingerprint", msg.identity.credential_fingerprint},
        {"bootId", msg.boot_id},
        {"os", msg.os},
        {"arch", msg.arch},
        {"workerConcurrencyLimit", msg.worker_concurrency_limit},
        {"nodeLabel", msg.node_label},
        {"allowedProjects", msg.allowed_projects},
    };
}

std::expected<HelloMessage, ProtocolError> ParseHelloPayload(const nlohmann::json& json) {
    static const std::set<std::string_view> kFields{
        "type",
        "protocolVersion",
        "programVersion",
        "controllerId",
        "nodeId",
        "credentialFingerprint",
        "bootId",
        "os",
        "arch",
        "workerConcurrencyLimit",
        "nodeLabel",
        "allowedProjects",
    };
    if (!CheckClosedKeys(json, kFields)) {
        return std::unexpected(ProtocolError::InvalidSchema);
    }
    if (!json["type"].is_string() || json["type"].get_ref<const std::string&>() != "HELLO") {
        return std::unexpected(ProtocolError::InvalidSchema);
    }
    std::uint32_t proto = 0;
    std::uint32_t limit = 0;
    if (!ReadStrictUint32(json["protocolVersion"], proto) ||
        proto != static_cast<std::uint32_t>(kControlProtocolVersion) ||
        !ReadStrictUint32(json["workerConcurrencyLimit"], limit) || limit == 0) {
        return std::unexpected(ProtocolError::InvalidPayload);
    }
    for (const char* key : {"programVersion", "controllerId", "nodeId", "credentialFingerprint",
                            "bootId", "os", "arch", "nodeLabel"}) {
        if (!json[key].is_string()) {
            return std::unexpected(ProtocolError::InvalidPayload);
        }
    }
    if (!json["allowedProjects"].is_array() || json["allowedProjects"].size() > 64) {
        return std::unexpected(ProtocolError::InvalidPayload);
    }
    HelloMessage msg;
    msg.protocol_version = static_cast<int>(proto);
    msg.program_version = json["programVersion"].get<std::string>();
    msg.identity.controller_id = json["controllerId"].get<std::string>();
    msg.identity.node_id = json["nodeId"].get<std::string>();
    msg.identity.credential_fingerprint = json["credentialFingerprint"].get<std::string>();
    msg.boot_id = json["bootId"].get<std::string>();
    msg.os = json["os"].get<std::string>();
    msg.arch = json["arch"].get<std::string>();
    msg.worker_concurrency_limit = limit;
    msg.node_label = json["nodeLabel"].get<std::string>();
    for (const auto& item : json["allowedProjects"]) {
        if (!item.is_string()) {
            return std::unexpected(ProtocolError::InvalidPayload);
        }
        msg.allowed_projects.push_back(item.get<std::string>());
    }
    auto verified = BuildHelloPayload(msg);
    if (!verified) {
        return std::unexpected(verified.error());
    }
    return msg;
}

std::expected<nlohmann::json, ProtocolError> BuildWelcomePayload(const WelcomeMessage& msg) {
    if (msg.protocol_version != kControlProtocolVersion) {
        return std::unexpected(ProtocolError::InvalidSchema);
    }
    if (!IsValidId(msg.controller_id) || !IsValidId(msg.node_id) ||
        !IsValidId(msg.connection_id) || msg.connection_epoch == 0 ||
        msg.heartbeat_interval_ms == 0) {
        return std::unexpected(ProtocolError::InvalidPayload);
    }
    return nlohmann::json{
        {"type", "WELCOME"},
        {"protocolVersion", msg.protocol_version},
        {"controllerId", msg.controller_id},
        {"nodeId", msg.node_id},
        {"connectionId", msg.connection_id},
        {"connectionEpoch", msg.connection_epoch},
        {"heartbeatIntervalMs", msg.heartbeat_interval_ms},
        {"resumeCursor", msg.resume_cursor},
    };
}

std::expected<WelcomeMessage, ProtocolError> ParseWelcomePayload(const nlohmann::json& json) {
    static const std::set<std::string_view> kFields{
        "type",
        "protocolVersion",
        "controllerId",
        "nodeId",
        "connectionId",
        "connectionEpoch",
        "heartbeatIntervalMs",
        "resumeCursor",
    };
    if (!CheckClosedKeys(json, kFields)) {
        return std::unexpected(ProtocolError::InvalidSchema);
    }
    if (!json["type"].is_string() || json["type"].get_ref<const std::string&>() != "WELCOME") {
        return std::unexpected(ProtocolError::InvalidSchema);
    }
    std::uint32_t proto = 0;
    if (!ReadStrictUint32(json["protocolVersion"], proto) ||
        proto != static_cast<std::uint32_t>(kControlProtocolVersion)) {
        return std::unexpected(ProtocolError::InvalidSchema);
    }
    for (const char* key : {"controllerId", "nodeId", "connectionId"}) {
        if (!json[key].is_string()) {
            return std::unexpected(ProtocolError::InvalidPayload);
        }
    }
    WelcomeMessage msg;
    msg.protocol_version = static_cast<int>(proto);
    msg.controller_id = json["controllerId"].get<std::string>();
    msg.node_id = json["nodeId"].get<std::string>();
    msg.connection_id = json["connectionId"].get<std::string>();
    if (!ReadStrictUint64(json["connectionEpoch"], msg.connection_epoch) ||
        !ReadStrictUint64(json["heartbeatIntervalMs"], msg.heartbeat_interval_ms) ||
        !ReadStrictUint64(json["resumeCursor"], msg.resume_cursor)) {
        return std::unexpected(ProtocolError::InvalidPayload);
    }
    auto verified = BuildWelcomePayload(msg);
    if (!verified) {
        return std::unexpected(verified.error());
    }
    return msg;
}

std::string_view NodeHealthStateName(NodeHealthState state) noexcept {
    switch (state) {
        case NodeHealthState::Healthy: return "healthy";
        case NodeHealthState::Degraded: return "degraded";
        case NodeHealthState::Busy: return "busy";
        case NodeHealthState::Recovering: return "recovering";
        case NodeHealthState::Offline: return "offline";
    }
    return "offline";
}

std::optional<NodeHealthState> ParseNodeHealthState(std::string_view name) noexcept {
    if (name == "healthy") return NodeHealthState::Healthy;
    if (name == "degraded") return NodeHealthState::Degraded;
    if (name == "busy") return NodeHealthState::Busy;
    if (name == "recovering") return NodeHealthState::Recovering;
    if (name == "offline") return NodeHealthState::Offline;
    return std::nullopt;
}

std::expected<void, ProtocolError> ValidateNodeReadiness(const NodeReadiness& r) {
    if (!IsValidReasonCode(r.reason_code)) {
        return std::unexpected(ProtocolError::InvalidPayload);
    }
    // Online requires process liveness.
    if (r.online && !r.alive) {
        return std::unexpected(ProtocolError::InvalidState);
    }
    // Offline cannot be online or accepting work.
    if (r.state == NodeHealthState::Offline && (r.online || r.accepting_work)) {
        return std::unexpected(ProtocolError::InvalidState);
    }
    // Non-healthy states cannot accept new work.
    if (r.state != NodeHealthState::Healthy && r.accepting_work) {
        return std::unexpected(ProtocolError::InvalidState);
    }
    // Accepting new work requires alive, online, Healthy, and spare concurrency.
    if (r.accepting_work) {
        if (!r.alive || !r.online || r.worker_concurrency_limit == 0 ||
            r.active_workers >= r.worker_concurrency_limit) {
            return std::unexpected(ProtocolError::InvalidState);
        }
    }
    return {};
}

std::expected<nlohmann::json, ProtocolError> BuildHeartbeatPayload(const HeartbeatPayload& hb) {
    if (hb.protocol_version != kControlProtocolVersion) {
        return std::unexpected(ProtocolError::InvalidSchema);
    }
    if (!IsValidId(hb.controller_id) || !IsValidId(hb.node_id) || !IsValidId(hb.boot_id) ||
        hb.connection_epoch == 0 || hb.timestamp_ms <= 0) {
        return std::unexpected(ProtocolError::InvalidPayload);
    }
    if (auto ok = ValidateNodeReadiness(hb.readiness); !ok) {
        return std::unexpected(ok.error());
    }
    return nlohmann::json{
        {"type", "HEARTBEAT"},
        {"protocolVersion", hb.protocol_version},
        {"controllerId", hb.controller_id},
        {"nodeId", hb.node_id},
        {"bootId", hb.boot_id},
        {"connectionEpoch", hb.connection_epoch},
        {"seq", hb.seq},
        {"timestampMs", hb.timestamp_ms},
        {"readiness",
         {
             {"alive", hb.readiness.alive},
             {"online", hb.readiness.online},
             {"acceptingWork", hb.readiness.accepting_work},
             {"state", std::string(NodeHealthStateName(hb.readiness.state))},
             {"activeWorkers", hb.readiness.active_workers},
             {"workerConcurrencyLimit", hb.readiness.worker_concurrency_limit},
             {"activeExperiments", hb.readiness.active_experiments},
             {"lastContactMs", hb.readiness.last_contact_ms},
             {"reasonCode", hb.readiness.reason_code},
         }},
    };
}

std::expected<HeartbeatPayload, ProtocolError> ParseHeartbeatPayload(const nlohmann::json& json) {
    static const std::set<std::string_view> kTopFields{
        "type",
        "protocolVersion",
        "controllerId",
        "nodeId",
        "bootId",
        "connectionEpoch",
        "seq",
        "timestampMs",
        "readiness",
    };
    static const std::set<std::string_view> kReadinessFields{
        "alive",
        "online",
        "acceptingWork",
        "state",
        "activeWorkers",
        "workerConcurrencyLimit",
        "activeExperiments",
        "lastContactMs",
        "reasonCode",
    };
    if (!CheckClosedKeys(json, kTopFields)) {
        return std::unexpected(ProtocolError::InvalidSchema);
    }
    if (!json["type"].is_string() || json["type"].get_ref<const std::string&>() != "HEARTBEAT") {
        return std::unexpected(ProtocolError::InvalidSchema);
    }
    const auto& rj = json["readiness"];
    if (!CheckClosedKeys(rj, kReadinessFields)) {
        return std::unexpected(ProtocolError::InvalidSchema);
    }
    std::uint32_t proto = 0;
    if (!ReadStrictUint32(json["protocolVersion"], proto) ||
        proto != static_cast<std::uint32_t>(kControlProtocolVersion)) {
        return std::unexpected(ProtocolError::InvalidSchema);
    }
    for (const char* key : {"controllerId", "nodeId", "bootId"}) {
        if (!json[key].is_string()) {
            return std::unexpected(ProtocolError::InvalidPayload);
        }
    }
    if (!rj["alive"].is_boolean() || !rj["online"].is_boolean() ||
        !rj["acceptingWork"].is_boolean() || !rj["state"].is_string() ||
        !rj["reasonCode"].is_string()) {
        return std::unexpected(ProtocolError::InvalidPayload);
    }
    const auto state = ParseNodeHealthState(rj["state"].get_ref<const std::string&>());
    if (!state.has_value()) {
        return std::unexpected(ProtocolError::InvalidState);
    }
    HeartbeatPayload hb;
    hb.protocol_version = static_cast<int>(proto);
    hb.controller_id = json["controllerId"].get<std::string>();
    hb.node_id = json["nodeId"].get<std::string>();
    hb.boot_id = json["bootId"].get<std::string>();
    if (!ReadStrictUint64(json["connectionEpoch"], hb.connection_epoch) ||
        !ReadStrictUint64(json["seq"], hb.seq) ||
        !ReadStrictInt64(json["timestampMs"], hb.timestamp_ms)) {
        return std::unexpected(ProtocolError::InvalidPayload);
    }
    hb.readiness.alive = rj["alive"].get<bool>();
    hb.readiness.online = rj["online"].get<bool>();
    hb.readiness.accepting_work = rj["acceptingWork"].get<bool>();
    hb.readiness.state = *state;
    hb.readiness.reason_code = rj["reasonCode"].get<std::string>();
    if (!ReadStrictUint32(rj["activeWorkers"], hb.readiness.active_workers) ||
        !ReadStrictUint32(rj["workerConcurrencyLimit"], hb.readiness.worker_concurrency_limit) ||
        !ReadStrictUint32(rj["activeExperiments"], hb.readiness.active_experiments) ||
        !ReadStrictUint64(rj["lastContactMs"], hb.readiness.last_contact_ms)) {
        return std::unexpected(ProtocolError::InvalidPayload);
    }
    auto verified = BuildHeartbeatPayload(hb);
    if (!verified) {
        return std::unexpected(verified.error());
    }
    return hb;
}

// ---------------------------------------------------------------------------
// SSE encoder & incremental parser
// ---------------------------------------------------------------------------

std::expected<std::string, ProtocolError> FormatSseEvent(const SseEvent& event) {
    if (HasCrLfOrNul(event.event) || HasCrLfOrNul(event.id)) {
        return std::unexpected(ProtocolError::InvalidSseFrame);
    }
    if (HasNul(event.data)) {
        return std::unexpected(ProtocolError::ContainsNul);
    }
    if (event.data.find('\r') != std::string::npos) {
        return std::unexpected(ProtocolError::InvalidSseFrame);
    }
    if (!platform::IsValidUtf8(event.event) || !platform::IsValidUtf8(event.id) ||
        !platform::IsValidUtf8(event.data)) {
        return std::unexpected(ProtocolError::InvalidUtf8);
    }

    std::string out;
    if (!event.id.empty()) {
        out.append("id: ");
        out.append(event.id);
        out.push_back('\n');
    }
    if (!event.event.empty()) {
        out.append("event: ");
        out.append(event.event);
        out.push_back('\n');
    }
    if (event.retry_ms.has_value()) {
        out.append("retry: ");
        out.append(std::to_string(*event.retry_ms));
        out.push_back('\n');
    }

    std::size_t pos = 0;
    while (true) {
        const std::size_t nl = event.data.find('\n', pos);
        if (nl == std::string::npos) {
            out.append("data: ");
            out.append(event.data, pos, std::string::npos);
            out.push_back('\n');
            break;
        }
        out.append("data: ");
        out.append(event.data, pos, nl - pos);
        out.push_back('\n');
        pos = nl + 1;
    }
    out.push_back('\n');

    if (out.size() > kMaxSseFrameBytes) {
        return std::unexpected(ProtocolError::PayloadTooLarge);
    }
    return out;
}

SseParser::SseParser(std::size_t max_buffer_bytes, std::size_t max_event_bytes)
    : max_buffer_bytes_(max_buffer_bytes), max_event_bytes_(max_event_bytes) {}

void SseParser::Reset() {
    current_line_.clear();
    current_event_.clear();
    current_id_.clear();
    current_data_.clear();
    current_retry_.reset();
    pending_cr_ = false;
    has_data_ = false;
}

std::size_t SseParser::buffered_bytes() const noexcept {
    return current_line_.size() + current_event_.size() + current_id_.size() + current_data_.size();
}

std::expected<void, ProtocolError> SseParser::DispatchEvent(std::vector<SseEvent>& out) {
    if (has_data_) {
        if (!platform::IsValidUtf8(current_event_) || !platform::IsValidUtf8(current_id_) ||
            !platform::IsValidUtf8(current_data_)) {
            Reset();
            return std::unexpected(ProtocolError::InvalidUtf8);
        }
        SseEvent ev;
        ev.event = std::move(current_event_);
        ev.id = current_id_;  // last-event-id sticks only if overwritten? clear per event DTO
        ev.data = std::move(current_data_);
        ev.retry_ms = current_retry_;
        out.push_back(std::move(ev));
    }
    current_event_.clear();
    current_id_.clear();
    current_data_.clear();
    current_retry_.reset();
    has_data_ = false;
    return {};
}

std::expected<void, ProtocolError> SseParser::ProcessLine(std::string_view line,
                                                          std::vector<SseEvent>& out) {
    if (line.empty()) {
        return DispatchEvent(out);
    }
    if (HasNul(line)) {
        Reset();
        return std::unexpected(ProtocolError::ContainsNul);
    }
    // Comment / keepalive line.
    if (line.front() == ':') {
        return {};
    }
    std::string_view field = line;
    std::string_view value;
    const std::size_t colon = line.find(':');
    if (colon != std::string_view::npos) {
        field = line.substr(0, colon);
        value = line.substr(colon + 1);
        if (!value.empty() && value.front() == ' ') {
            value.remove_prefix(1);
        }
    }
    if (field == "data") {
        const std::size_t extra = has_data_ ? 1 + value.size() : value.size();
        if (current_data_.size() + extra > max_event_bytes_) {
            Reset();
            return std::unexpected(ProtocolError::PayloadTooLarge);
        }
        if (has_data_) {
            current_data_.push_back('\n');
        }
        current_data_.append(value);
        has_data_ = true;
    } else if (field == "event") {
        if (value.size() > max_event_bytes_) {
            Reset();
            return std::unexpected(ProtocolError::PayloadTooLarge);
        }
        current_event_.assign(value);
    } else if (field == "id") {
        if (value.size() > max_event_bytes_) {
            Reset();
            return std::unexpected(ProtocolError::PayloadTooLarge);
        }
        current_id_.assign(value);
    } else if (field == "retry") {
        if (value.empty()) {
            Reset();
            return std::unexpected(ProtocolError::InvalidSseFrame);
        }
        std::uint64_t ms = 0;
        const auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), ms);
        if (ec != std::errc() || ptr != value.data() + value.size()) {
            Reset();
            return std::unexpected(ProtocolError::InvalidSseFrame);
        }
        current_retry_ = ms;
    }
    // Unknown field names are ignored per W3C SSE spec.
    return {};
}

std::expected<std::vector<SseEvent>, ProtocolError> SseParser::Feed(std::string_view chunk) {
    std::vector<SseEvent> events;
    std::size_t i = 0;
    if (pending_cr_ && !chunk.empty()) {
        pending_cr_ = false;
        if (chunk[0] == '\n') {
            i = 1;
        }
    }
    for (; i < chunk.size(); ++i) {
        const char ch = chunk[i];
        if (ch == '\0') {
            Reset();
            return std::unexpected(ProtocolError::ContainsNul);
        }
        if (ch == '\r') {
            auto ok = ProcessLine(current_line_, events);
            current_line_.clear();
            if (!ok) {
                return std::unexpected(ok.error());
            }
            if (i + 1 < chunk.size()) {
                if (chunk[i + 1] == '\n') {
                    ++i;
                }
            } else {
                pending_cr_ = true;
            }
            continue;
        }
        if (ch == '\n') {
            auto ok = ProcessLine(current_line_, events);
            current_line_.clear();
            if (!ok) {
                return std::unexpected(ok.error());
            }
            continue;
        }
        if (buffered_bytes() + 1 > max_buffer_bytes_) {
            Reset();
            return std::unexpected(ProtocolError::SseBufferOverflow);
        }
        current_line_.push_back(ch);
    }
    return events;
}

// ---------------------------------------------------------------------------
// Auth & integrity primitives
// ---------------------------------------------------------------------------

std::array<std::byte, 32> HmacSha256Digest(std::string_view key, std::string_view message) {
    std::array<std::byte, kSha256BlockBytes> key_block{};
    if (key.size() > kSha256BlockBytes) {
        const auto hashed = platform::Sha256Digest(key);
        std::copy(hashed.begin(), hashed.end(), key_block.begin());
    } else {
        for (std::size_t i = 0; i < key.size(); ++i) {
            key_block[i] = static_cast<std::byte>(key[i]);
        }
    }

    std::array<std::byte, kSha256BlockBytes> ipad{};
    std::array<std::byte, kSha256BlockBytes> opad{};
    for (std::size_t i = 0; i < kSha256BlockBytes; ++i) {
        const auto b = static_cast<unsigned char>(key_block[i]);
        ipad[i] = static_cast<std::byte>(b ^ 0x36);
        opad[i] = static_cast<std::byte>(b ^ 0x5c);
    }

    platform::Sha256Stream inner;
    inner.Update(ipad);
    inner.Update(message);
    const auto inner_digest = inner.FinalDigest();

    platform::Sha256Stream outer;
    outer.Update(opad);
    outer.Update(inner_digest);
    return outer.FinalDigest();
}

std::string HmacSha256Hex(std::string_view key, std::string_view message) {
    return DigestToHex(HmacSha256Digest(key, message));
}

bool ConstantTimeEqual(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    unsigned diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    }
    return diff == 0;
}

bool VerifyBearerToken(std::string_view authorization_header,
                       std::string_view expected_token) noexcept {
    if (expected_token.empty() || authorization_header.size() <= 7) {
        return false;
    }
    // RFC 6750 scheme comparison (ASCII case-insensitive "Bearer ").
    constexpr std::string_view kScheme = "bearer";
    for (std::size_t i = 0; i < 6; ++i) {
        if (std::tolower(static_cast<unsigned char>(authorization_header[i])) != kScheme[i]) {
            return false;
        }
    }
    if (authorization_header[6] != ' ') {
        return false;
    }
    const std::string_view given = authorization_header.substr(7);
    if (given.empty() || HasNul(given) || HasControlChars(given) ||
        given.find(' ') != std::string_view::npos) {
        return false;
    }
    // Compare SHA-256 digests in constant time so token length is not leaked.
    const auto given_digest = platform::Sha256Digest(given);
    const auto expected_digest = platform::Sha256Digest(expected_token);
    return ConstantTimeEqualBytes(given_digest, expected_digest);
}

std::string BuildCanonicalAuthMessage(std::string_view method, std::string_view path,
                                      std::int64_t timestamp_ms,
                                      std::string_view body_sha256_hex) {
    std::string upper_method;
    upper_method.reserve(method.size());
    for (const char ch : method) {
        upper_method.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
    }
    std::string out;
    out.reserve(upper_method.size() + path.size() + body_sha256_hex.size() + 32);
    out.append(upper_method);
    out.push_back('\n');
    out.append(path);
    out.push_back('\n');
    out.append(std::to_string(timestamp_ms));
    out.push_back('\n');
    out.append(body_sha256_hex);
    return out;
}

std::string SignRequestHmac(std::string_view secret_key, std::string_view method,
                            std::string_view path, std::int64_t timestamp_ms,
                            std::string_view body) {
    const std::string body_hash = platform::Sha256Hex(body);
    const std::string canonical = BuildCanonicalAuthMessage(method, path, timestamp_ms, body_hash);
    return HmacSha256Hex(secret_key, canonical);
}

std::expected<void, ProtocolError> VerifyRequestHmac(
    std::string_view secret_key, std::string_view method, std::string_view path,
    std::int64_t timestamp_ms, std::string_view body, std::string_view signature_hex,
    std::int64_t now_ms, std::int64_t max_skew_ms) {
    if (secret_key.empty() || !IsLowerHex64(signature_hex)) {
        return std::unexpected(ProtocolError::InvalidSignature);
    }
    if (timestamp_ms <= 0 || now_ms <= 0 || max_skew_ms < 0) {
        return std::unexpected(ProtocolError::InvalidTimestamp);
    }
    const std::int64_t diff =
        timestamp_ms >= now_ms ? (timestamp_ms - now_ms) : (now_ms - timestamp_ms);
    if (diff > max_skew_ms) {
        return std::unexpected(ProtocolError::InvalidTimestamp);
    }
    const std::string expected = SignRequestHmac(secret_key, method, path, timestamp_ms, body);
    if (!ConstantTimeEqual(signature_hex, expected)) {
        return std::unexpected(ProtocolError::SignatureMismatch);
    }
    return {};
}

}  // namespace lubancode::remote
