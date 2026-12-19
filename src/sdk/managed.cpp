#include "sdk/managed.hpp"

#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "platform/atomic_write.hpp"
#include "platform/bounded_read.hpp"
#include "platform/paths.hpp"
#include "platform/secure_file.hpp"
#include "platform/sha256.hpp"
#include "platform/text_encoding.hpp"
#include "sdk/operation_ledger.hpp"
#include "trajectory/managed_session_ownership.hpp"

namespace lubancore::detail {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

bool IsValidOpaqueManagedId(const std::string& value) {
    if (value.empty() || value.size() > managed::v1::kMaxManagedIdBytes ||
        !lubancode::platform::IsValidUtf8(value)) {
        return false;
    }
    for (const unsigned char ch : value) {
        if (ch < 0x20 || ch == 0x7f) {
            return false;
        }
    }
    return true;
}

bool IsValidLedgerId(const std::string& value) {
    return !value.empty() &&
           value.size() <= managed::v1::kMaxOperationIdBytes &&
           value.find_first_not_of(
               "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") ==
               std::string::npos;
}

bool IsSafeUtf8NoNul(const std::string& value) {
    return value.find('\0') == std::string::npos && lubancode::platform::IsValidUtf8(value);
}

std::int64_t NowEpochMs() noexcept {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

lubancode::trajectory::ManagedSessionOwnership ToNativeOwnership(
    const managed::v1::SessionOwnership& ownership) {
    return {
        ownership.tenant_id,
        ownership.project_id,
        ownership.workspace_key,
        ownership.session_id,
        ownership.binding_version
    };
}

enum class LedgerStage { Accepted, Dispatched, Final };

struct ParsedOperationRecord {
    LedgerStage stage = LedgerStage::Accepted;
    std::string operation_id;
    std::string client_operation_id;
    std::string input_id;
    std::string payload_hash;
    std::string turn_id;
    std::uint64_t sequence = 0;
};

struct LedgerSnapshot {
    std::string raw_bytes;
    std::map<std::string, ParsedOperationRecord> operations;
    std::map<std::string, std::string> client_key_to_operation;
    std::set<std::string> bound_turns;
    std::uint64_t next_sequence = 0;
    std::vector<std::string> accepted_order;
    std::vector<std::string> dispatched_order;
    std::vector<std::string> finalized_order;
    std::vector<std::string> incomplete_order;
};

Result<LedgerSnapshot> ParseLedgerBytes(const std::string& bytes) {
    LedgerSnapshot snap;
    snap.raw_bytes = bytes;
    if (bytes.empty()) {
        return snap;
    }

    std::size_t pos = 0;
    while (pos < bytes.size()) {
        const auto nl = bytes.find('\n', pos);
        if (nl == std::string::npos) {
            return std::unexpected(Error{
                "managed.ledger.incomplete_line",
                "operation ledger ends with a truncated line"
            });
        }
        const std::string line = bytes.substr(pos, nl - pos);
        pos = nl + 1;
        if (line.empty()) {
            return std::unexpected(Error{
                "managed.ledger.invalid_line",
                "operation ledger contains an empty line"
            });
        }
        const auto row = Json::parse(line, nullptr, false);
        if (!row.is_object() || !row.contains("schemaVersion") ||
            !row.at("schemaVersion").is_number_integer() ||
            (row.at("schemaVersion") != 1 && row.at("schemaVersion") != 2) ||
            !row.contains("kind") || !row.at("kind").is_string() ||
            !row.contains("operationId") || !row.at("operationId").is_string()) {
            return std::unexpected(Error{
                "managed.ledger.invalid_shape",
                "operation ledger row has an invalid shape"
            });
        }

        const auto id = row.at("operationId").get<std::string>();
        const auto kind = row.at("kind").get<std::string>();
        if (!IsValidLedgerId(id)) {
            return std::unexpected(Error{
                "managed.ledger.invalid_operation_id",
                "operation ledger contains an invalid operationId"
            });
        }

        auto it = snap.operations.find(id);
        if (kind == "operation.accepted") {
            if (it != snap.operations.end() ||
                !row.contains("inputId") || !row.at("inputId").is_string() ||
                row.at("inputId").get_ref<const std::string&>().empty() ||
                !row.contains("clientOperationId") || !row.at("clientOperationId").is_string() ||
                !row.contains("payloadHash") || !row.at("payloadHash").is_string()) {
                return std::unexpected(Error{
                    "managed.ledger.invalid_accepted",
                    "invalid or duplicate operation.accepted fact"
                });
            }
            ParsedOperationRecord rec;
            rec.stage = LedgerStage::Accepted;
            rec.operation_id = id;
            rec.client_operation_id = row.at("clientOperationId").get<std::string>();
            rec.input_id = row.at("inputId").get<std::string>();
            rec.payload_hash = row.at("payloadHash").get<std::string>();
            rec.sequence = ++snap.next_sequence;
            if (!rec.client_operation_id.empty()) {
                if (!snap.client_key_to_operation.emplace(rec.client_operation_id, id).second) {
                    return std::unexpected(Error{
                        "managed.ledger.duplicate_client_key",
                        "duplicate clientOperationId in operation ledger"
                    });
                }
            }
            snap.operations.emplace(id, std::move(rec));
            snap.accepted_order.push_back(id);
        } else if (kind == "operation.dispatched") {
            if (it == snap.operations.end() || it->second.stage != LedgerStage::Accepted) {
                return std::unexpected(Error{
                    "managed.ledger.invalid_dispatched",
                    "operation.dispatched without preceding operation.accepted"
                });
            }
            it->second.stage = LedgerStage::Dispatched;
            snap.dispatched_order.push_back(id);
        } else if (kind == "operation.final") {
            if (it == snap.operations.end() || it->second.stage != LedgerStage::Dispatched ||
                !row.contains("turnId") || !row.at("turnId").is_string() ||
                !row.contains("executionStatus") || !row.at("executionStatus").is_string() ||
                row.at("executionStatus").get_ref<const std::string&>().empty()) {
                return std::unexpected(Error{
                    "managed.ledger.invalid_final",
                    "operation.final without preceding operation.dispatched"
                });
            }
            const auto turn_id = row.at("turnId").get<std::string>();
            if (!turn_id.empty() && (!IsValidLedgerId(turn_id) || !snap.bound_turns.insert(turn_id).second)) {
                return std::unexpected(Error{
                    "managed.ledger.invalid_turn_id",
                    "invalid or duplicate turnId in operation.final"
                });
            }
            it->second.stage = LedgerStage::Final;
            it->second.turn_id = turn_id;
            snap.finalized_order.push_back(id);
        } else {
            return std::unexpected(Error{
                "managed.ledger.unknown_kind",
                "unknown operation ledger fact kind"
            });
        }
    }

    for (const auto& id : snap.accepted_order) {
        const auto& rec = snap.operations.at(id);
        if (rec.stage != LedgerStage::Final) {
            snap.incomplete_order.push_back(id);
        }
    }
    return snap;
}

managed::v1::RecoveryPlan BuildRecoveryPlan(
    const fs::path& session_dir,
    const managed::v1::SessionOwnership& expected,
    std::size_t max_ledger_bytes) {
    managed::v1::RecoveryPlan plan;
    plan.session_dir = lubancode::platform::PathToUtf8(session_dir);
    plan.expected_ownership = expected;

    auto capture = lubancode::trajectory::CaptureManagedSessionOwnership(session_dir);
    if (!capture) {
        plan.state = managed::v1::RecoveryState::Rejected;
        plan.requires_manual_intervention = true;
        plan.findings.push_back({"managed.ownership.capture_failed", {}, capture.error()});
        return plan;
    }
    if (capture->state == lubancode::trajectory::ManagedSessionOwnershipCapture::State::Absent) {
        plan.state = managed::v1::RecoveryState::Rejected;
        plan.requires_manual_intervention = true;
        plan.findings.push_back({
            "managed.ownership.missing",
            {},
            "managed session ownership marker is absent"
        });
        return plan;
    }
    auto match = lubancode::trajectory::CheckManagedSessionOwnership(
        *capture, ToNativeOwnership(expected));
    if (!match) {
        plan.state = managed::v1::RecoveryState::Rejected;
        plan.requires_manual_intervention = true;
        plan.findings.push_back({"managed.ownership.mismatch", {}, match.error()});
        return plan;
    }

    auto ledger_valid = ValidateOperationLedger(session_dir);
    if (!ledger_valid) {
        plan.state = managed::v1::RecoveryState::Rejected;
        plan.requires_manual_intervention = true;
        plan.findings.push_back({
            ledger_valid.error().code,
            {},
            ledger_valid.error().message
        });
        return plan;
    }

    const auto ledger_path = session_dir / "operations.jsonl";
    std::error_code ec;
    if (!fs::exists(ledger_path, ec) || ec) {
        if (ec) {
            plan.state = managed::v1::RecoveryState::Rejected;
            plan.requires_manual_intervention = true;
            plan.findings.push_back({
                "managed.ledger.stat_failed",
                {},
                "cannot inspect operations.jsonl"
            });
            return plan;
        }
        plan.state = managed::v1::RecoveryState::Clean;
        plan.can_reopen = true;
        return plan;
    }

    auto bytes = lubancode::platform::ReadBoundedRegularFile(ledger_path, max_ledger_bytes);
    if (!bytes) {
        plan.state = managed::v1::RecoveryState::Rejected;
        plan.requires_manual_intervention = true;
        plan.findings.push_back({"managed.ledger.read_failed", {}, bytes.error()});
        return plan;
    }

    auto parsed = ParseLedgerBytes(*bytes);
    if (!parsed) {
        plan.state = managed::v1::RecoveryState::Rejected;
        plan.requires_manual_intervention = true;
        plan.findings.push_back({parsed.error().code, {}, parsed.error().message});
        return plan;
    }

    plan.accepted_operations = parsed->accepted_order;
    plan.dispatched_operations = parsed->dispatched_order;
    plan.finalized_operations = parsed->finalized_order;
    plan.incomplete_operations = parsed->incomplete_order;
    plan.can_reopen = true;

    bool has_dispatched_incomplete = false;
    bool has_accepted_only = false;
    for (const auto& op_id : plan.incomplete_operations) {
        const auto& rec = parsed->operations.at(op_id);
        if (rec.stage == LedgerStage::Dispatched) {
            has_dispatched_incomplete = true;
            plan.findings.push_back({
                "managed.recovery.incomplete_commit",
                op_id,
                "operation was dispatched without a matching operation.final fact"
            });
        } else {
            has_accepted_only = true;
            plan.findings.push_back({
                "managed.recovery.pending_operation",
                op_id,
                "operation was accepted but not yet dispatched or finalized"
            });
        }
    }

    if (has_dispatched_incomplete) {
        plan.state = managed::v1::RecoveryState::IncompleteCommit;
    } else if (has_accepted_only) {
        plan.state = managed::v1::RecoveryState::PendingOperations;
    } else {
        plan.state = managed::v1::RecoveryState::Clean;
    }
    return plan;
}

Result<lubancode::platform::WriteDurability> MapAtomicDurability(
    managed::v1::Durability durability) {
    switch (durability) {
        case managed::v1::Durability::Buffered:
            return lubancode::platform::WriteDurability::AtomicVisibility;
        case managed::v1::Durability::ProcessCrash:
            return lubancode::platform::WriteDurability::ProcessCrashDurability;
        case managed::v1::Durability::PowerLoss:
            return std::unexpected(Error{
                "managed.durability.unsupported",
                "local atomic ledger persistence supports up to ProcessCrash durability"
            });
    }
    return std::unexpected(Error{
        "managed.durability.invalid",
        "unknown durability level"
    });
}

} // namespace

std::string SerializeManagedOwnershipCanonical(const managed::v1::SessionOwnership& ownership) {
    Json value = {
        {"schemaVersion", 1},
        {"mode", "Managed"},
        {"tenantId", ownership.tenant_id},
        {"projectId", ownership.project_id},
        {"workspaceKey", ownership.workspace_key},
        {"sessionId", ownership.session_id},
        {"bindingVersion", ownership.binding_version}
    };
    return value.dump();
}

Result<fs::path> NormalizeManagedSessionDir(const std::string& session_dir) {
    if (session_dir.empty() || !IsSafeUtf8NoNul(session_dir)) {
        return std::unexpected(Error{
            "managed.invalid_directory",
            "session_dir must be nonempty valid UTF-8 without NUL bytes"
        });
    }
    fs::path path = lubancode::platform::Utf8ToPath(session_dir);
    if (!path.is_absolute()) {
        return std::unexpected(Error{
            "managed.invalid_directory",
            "session_dir must be an absolute path"
        });
    }
    for (const auto& component : path) {
        if (component == "." || component == "..") {
            return std::unexpected(Error{
                "managed.invalid_directory",
                "session_dir must not contain '.' or '..' components"
            });
        }
    }
    while (path != path.root_path() && path.filename().empty()) {
        path = path.parent_path();
    }
    if (path == path.root_path()) {
        return std::unexpected(Error{
            "managed.invalid_directory",
            "session_dir cannot be a filesystem root"
        });
    }
    std::error_code ec;
    const auto native = lubancode::platform::FileIoPath(path);
    const bool exists = fs::exists(fs::symlink_status(native, ec));
    if (!ec && exists) {
        if (!lubancode::platform::RejectReparsePoint(native)) {
            return std::unexpected(Error{
                "managed.directory_is_link",
                "session_dir must not be a symlink or reparse point"
            });
        }
        const auto status = fs::symlink_status(native, ec);
        if (ec || fs::is_symlink(status) || !fs::is_directory(status)) {
            return std::unexpected(Error{
                "managed.invalid_directory",
                "session_dir exists and is not a regular directory"
            });
        }
    }
    return path;
}

} // namespace lubancore::detail

namespace lubancore::managed::v1 {

struct ManagedSessionHandle::Impl {
    SessionDescriptor descriptor;
    std::filesystem::path session_dir;
    std::size_t max_ledger_bytes = kDefaultMaxOperationLedgerBytes;
    mutable std::mutex mutex;
    detail::LedgerSnapshot ledger;
    bool closed = false;
    Result<void> close_result{};
};

Result<void> ValidateSessionOwnership(const SessionOwnership& ownership) {
    if (!detail::IsValidOpaqueManagedId(ownership.tenant_id) ||
        !detail::IsValidOpaqueManagedId(ownership.project_id) ||
        !detail::IsValidOpaqueManagedId(ownership.workspace_key) ||
        !detail::IsValidOpaqueManagedId(ownership.session_id)) {
        return std::unexpected(Error{
            "managed.ownership.invalid",
            "tenant_id, project_id, workspace_key, and session_id must be nonempty UTF-8 without control characters"
        });
    }
    if (ownership.binding_version == 0) {
        return std::unexpected(Error{
            "managed.ownership.invalid_binding_version",
            "binding_version must be strictly positive"
        });
    }
    return {};
}

Result<RecoveryPlan> InspectSessionRecovery(
    const std::string& session_dir,
    const SessionOwnership& expected_ownership) {
    if (auto ok = ValidateSessionOwnership(expected_ownership); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    auto normalized = detail::NormalizeManagedSessionDir(session_dir);
    if (!normalized) {
        return std::unexpected(std::move(normalized.error()));
    }
    return detail::BuildRecoveryPlan(
        *normalized,
        expected_ownership,
        kDefaultMaxOperationLedgerBytes);
}

ManagedSessionHandle::ManagedSessionHandle(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

ManagedSessionHandle::~ManagedSessionHandle() {
    if (impl_) {
        (void)CloseChecked();
    }
}

ManagedSessionHandle::ManagedSessionHandle(ManagedSessionHandle&&) noexcept = default;
ManagedSessionHandle& ManagedSessionHandle::operator=(ManagedSessionHandle&&) noexcept = default;

Result<ManagedSessionHandle> ManagedSessionHandle::OpenSameId(OpenOptions options) {
    if (auto ok = ValidateSessionOwnership(options.ownership); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (options.max_ledger_bytes == 0) {
        return std::unexpected(Error{
            "managed.invalid_limits",
            "max_ledger_bytes must be strictly positive"
        });
    }
    auto normalized = detail::NormalizeManagedSessionDir(options.session_dir);
    if (!normalized) {
        return std::unexpected(std::move(normalized.error()));
    }
    const auto& dir = *normalized;

    std::error_code ec;
    const auto native_dir = lubancode::platform::FileIoPath(dir);
    if (!std::filesystem::exists(native_dir, ec) || ec) {
        if (!options.create_if_missing) {
            return std::unexpected(Error{
                "managed.session.not_found",
                "managed session directory does not exist"
            });
        }
        std::filesystem::create_directories(native_dir, ec);
        if (ec) {
            return std::unexpected(Error{
                "managed.session.mkdir_failed",
                "failed to create managed session directory"
            });
        }
    }

    auto capture = lubancode::trajectory::CaptureManagedSessionOwnership(dir);
    if (!capture) {
        return std::unexpected(Error{"managed.ownership.capture_failed", capture.error()});
    }

    if (capture->state == lubancode::trajectory::ManagedSessionOwnershipCapture::State::Absent) {
        if (!options.create_if_missing) {
            return std::unexpected(Error{
                "managed.ownership.missing",
                "managed session ownership marker is missing"
            });
        }
        const auto marker_bytes = detail::SerializeManagedOwnershipCanonical(options.ownership);
        const auto marker_path = dir / lubancode::trajectory::kManagedSessionOwnershipFile;
        auto write = lubancode::platform::AtomicWriteFile(
            marker_path,
            marker_bytes,
            lubancode::platform::WriteDurability::ProcessCrashDurability);
        if (!write) {
            return std::unexpected(Error{
                "managed.ownership.write_failed",
                write.error().message
            });
        }
        if (write->outcome != lubancode::platform::WriteOutcome::CommittedDurable) {
            return std::unexpected(Error{
                "managed.ownership.durability_unconfirmed",
                "ownership marker write did not confirm process-crash durability"
            });
        }
    } else {
        auto match = lubancode::trajectory::CheckManagedSessionOwnership(
            *capture, detail::ToNativeOwnership(options.ownership));
        if (!match) {
            return std::unexpected(Error{"managed.ownership.mismatch", match.error()});
        }
    }

    const auto plan = detail::BuildRecoveryPlan(dir, options.ownership, options.max_ledger_bytes);
    if (options.verify_operation_ledger && plan.state == RecoveryState::Rejected) {
        const auto& finding = plan.findings.empty()
            ? RecoveryFinding{"managed.recovery.rejected", {}, "session recovery rejected"}
            : plan.findings.front();
        return std::unexpected(Error{finding.code, finding.detail});
    }
    if (!options.allow_incomplete_recovery &&
        (plan.state == RecoveryState::PendingOperations ||
         plan.state == RecoveryState::IncompleteCommit)) {
        return std::unexpected(Error{
            "managed.recovery.incomplete",
            "managed session has incomplete operations requiring recovery"
        });
    }

    auto impl = std::make_unique<Impl>();
    impl->session_dir = dir;
    impl->max_ledger_bytes = options.max_ledger_bytes;
    impl->descriptor.ownership = options.ownership;
    impl->descriptor.session_dir = lubancode::platform::PathToUtf8(dir);
    impl->descriptor.schema_version = 1;
    impl->descriptor.opened_at_ms = detail::NowEpochMs();

    const auto ledger_path = dir / "operations.jsonl";
    impl->descriptor.has_operation_ledger =
        std::filesystem::exists(ledger_path, ec) && !ec;
    const auto journal_path = dir / (options.ownership.session_id + ".jsonl");
    impl->descriptor.has_main_journal =
        std::filesystem::exists(journal_path, ec) && !ec;

    if (impl->descriptor.has_operation_ledger) {
        auto bytes = lubancode::platform::ReadBoundedRegularFile(
            ledger_path, options.max_ledger_bytes);
        if (!bytes) {
            return std::unexpected(Error{"managed.ledger.read_failed", bytes.error()});
        }
        auto parsed = detail::ParseLedgerBytes(*bytes);
        if (!parsed) {
            return std::unexpected(std::move(parsed.error()));
        }
        impl->ledger = std::move(*parsed);
    }

    return ManagedSessionHandle(std::move(impl));
}

const SessionDescriptor& ManagedSessionHandle::descriptor() const noexcept {
    static const SessionDescriptor kEmpty{};
    return impl_ ? impl_->descriptor : kEmpty;
}

bool ManagedSessionHandle::is_closed() const noexcept {
    if (!impl_) {
        return true;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->closed;
}

Result<PreparedOperation> ManagedSessionHandle::PrepareOperation(
    std::string operation_id,
    std::string client_operation_id,
    std::string input_id,
    std::string canonical_payload,
    Durability durability) {
    if (!impl_) {
        return std::unexpected(Error{"managed.session.closed", "session handle is moved-from"});
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->closed) {
        return std::unexpected(Error{"managed.session.closed", "managed session is closed"});
    }
    if (!detail::IsValidLedgerId(operation_id)) {
        return std::unexpected(Error{
            "managed.operation.invalid_id",
            "operation_id must be 1..200 ASCII alphanumeric, '-' or '_' characters"
        });
    }
    if (input_id.empty() || !detail::IsSafeUtf8NoNul(input_id)) {
        return std::unexpected(Error{
            "managed.operation.invalid_input_id",
            "input_id must be nonempty valid UTF-8 without NUL bytes"
        });
    }
    if (!detail::IsSafeUtf8NoNul(client_operation_id) ||
        !detail::IsSafeUtf8NoNul(canonical_payload)) {
        return std::unexpected(Error{
            "managed.operation.invalid_payload",
            "client_operation_id and canonical_payload must be valid UTF-8 without NUL bytes"
        });
    }

    auto atomic_durability = detail::MapAtomicDurability(durability);
    if (!atomic_durability) {
        return std::unexpected(std::move(atomic_durability.error()));
    }

    const std::string payload_hash = lubancode::platform::Sha256Hex(canonical_payload);

    if (!client_operation_id.empty()) {
        auto key_it = impl_->ledger.client_key_to_operation.find(client_operation_id);
        if (key_it != impl_->ledger.client_key_to_operation.end()) {
            const auto& existing = impl_->ledger.operations.at(key_it->second);
            if (existing.payload_hash != payload_hash) {
                return std::unexpected(Error{
                    "managed.operation.idempotency_conflict",
                    "client_operation_id was already accepted with a different payload"
                });
            }
            return PreparedOperation{
                existing.operation_id,
                existing.client_operation_id,
                existing.input_id,
                existing.payload_hash,
                detail::NowEpochMs(),
                existing.sequence,
                true
            };
        }
    }

    if (auto op_it = impl_->ledger.operations.find(operation_id);
        op_it != impl_->ledger.operations.end()) {
        if (op_it->second.payload_hash != payload_hash) {
            return std::unexpected(Error{
                "managed.operation.conflict",
                "operation_id already exists with a different payload"
            });
        }
        return PreparedOperation{
            op_it->second.operation_id,
            op_it->second.client_operation_id,
            op_it->second.input_id,
            op_it->second.payload_hash,
            detail::NowEpochMs(),
            op_it->second.sequence,
            true
        };
    }

    nlohmann::json accepted = {
        {"schemaVersion", 2},
        {"kind", "operation.accepted"},
        {"operationId", operation_id},
        {"inputId", input_id},
        {"clientOperationId", client_operation_id},
        {"payloadHash", payload_hash}
    };
    nlohmann::json dispatched = {
        {"schemaVersion", 2},
        {"kind", "operation.dispatched"},
        {"operationId", operation_id}
    };
    const std::string appended = accepted.dump() + "\n" + dispatched.dump() + "\n";
    if (impl_->ledger.raw_bytes.size() + appended.size() > impl_->max_ledger_bytes) {
        return std::unexpected(Error{
            "managed.ledger.limit_exceeded",
            "operation ledger would exceed max_ledger_bytes"
        });
    }

    std::string next_bytes = impl_->ledger.raw_bytes + appended;
    const auto ledger_path = impl_->session_dir / "operations.jsonl";
    auto write = lubancode::platform::AtomicWriteFile(ledger_path, next_bytes, *atomic_durability);
    if (!write) {
        if (write.error().outcome == lubancode::platform::WriteOutcome::CommittedDurabilityUnconfirmed) {
            return std::unexpected(Error{
                "managed.operation.durability_unconfirmed",
                write.error().message
            });
        }
        return std::unexpected(Error{
            "managed.operation.write_failed",
            write.error().message
        });
    }

    detail::ParsedOperationRecord rec;
    rec.stage = detail::LedgerStage::Dispatched;
    rec.operation_id = operation_id;
    rec.client_operation_id = client_operation_id;
    rec.input_id = input_id;
    rec.payload_hash = payload_hash;
    rec.sequence = ++impl_->ledger.next_sequence;

    impl_->ledger.raw_bytes = std::move(next_bytes);
    if (!client_operation_id.empty()) {
        impl_->ledger.client_key_to_operation.emplace(client_operation_id, operation_id);
    }
    impl_->ledger.accepted_order.push_back(operation_id);
    impl_->ledger.dispatched_order.push_back(operation_id);
    impl_->ledger.operations.emplace(operation_id, rec);
    impl_->descriptor.has_operation_ledger = true;

    return PreparedOperation{
        std::move(operation_id),
        std::move(client_operation_id),
        std::move(input_id),
        std::move(payload_hash),
        detail::NowEpochMs(),
        rec.sequence,
        false
    };
}

Result<CommitReceipt> ManagedSessionHandle::CommitOperation(
    const PreparedOperation& prepared,
    std::string turn_id,
    std::string execution_status,
    std::vector<std::string> final_message_refs,
    bool usage_reported,
    Durability durability) {
    if (!impl_) {
        return std::unexpected(Error{"managed.session.closed", "session handle is moved-from"});
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->closed) {
        return std::unexpected(Error{"managed.session.closed", "managed session is closed"});
    }

    auto it = impl_->ledger.operations.find(prepared.operation_id);
    if (it == impl_->ledger.operations.end()) {
        return std::unexpected(Error{
            "managed.operation.unknown",
            "cannot commit an operation that was not prepared in this session"
        });
    }
    if (it->second.stage == detail::LedgerStage::Final) {
        return std::unexpected(Error{
            "managed.operation.already_finalized",
            "operation has already been finalized"
        });
    }
    if (it->second.stage != detail::LedgerStage::Dispatched) {
        return std::unexpected(Error{
            "managed.operation.not_dispatched",
            "operation must be dispatched before committing final state"
        });
    }
    if (it->second.payload_hash != prepared.payload_hash ||
        it->second.input_id != prepared.input_id) {
        return std::unexpected(Error{
            "managed.operation.identity_mismatch",
            "prepared operation identity does not match ledger record"
        });
    }
    if (!turn_id.empty()) {
        if (!detail::IsValidLedgerId(turn_id)) {
            return std::unexpected(Error{
                "managed.operation.invalid_turn_id",
                "turn_id must be empty or 1..200 ASCII alphanumeric, '-' or '_' characters"
            });
        }
        if (impl_->ledger.bound_turns.contains(turn_id)) {
            return std::unexpected(Error{
                "managed.operation.turn_already_bound",
                "turn_id is already bound to another finalized operation"
            });
        }
    }
    if (execution_status.empty() || !detail::IsSafeUtf8NoNul(execution_status)) {
        return std::unexpected(Error{
            "managed.operation.invalid_status",
            "execution_status must be nonempty valid UTF-8 without NUL bytes"
        });
    }
    for (const auto& ref : final_message_refs) {
        if (!detail::IsSafeUtf8NoNul(ref)) {
            return std::unexpected(Error{
                "managed.operation.invalid_message_ref",
                "final_message_refs entries must be valid UTF-8 without NUL bytes"
            });
        }
    }

    auto atomic_durability = detail::MapAtomicDurability(durability);
    if (!atomic_durability) {
        return std::unexpected(std::move(atomic_durability.error()));
    }

    nlohmann::json final_row = {
        {"schemaVersion", 2},
        {"kind", "operation.final"},
        {"operationId", prepared.operation_id},
        {"turnId", turn_id},
        {"executionStatus", execution_status},
        {"finalMessageRefs", final_message_refs},
        {"usageReported", usage_reported}
    };
    const std::string appended = final_row.dump() + "\n";
    if (impl_->ledger.raw_bytes.size() + appended.size() > impl_->max_ledger_bytes) {
        return std::unexpected(Error{
            "managed.ledger.limit_exceeded",
            "operation ledger would exceed max_ledger_bytes"
        });
    }

    std::string next_bytes = impl_->ledger.raw_bytes + appended;
    const auto ledger_path = impl_->session_dir / "operations.jsonl";
    auto write = lubancode::platform::AtomicWriteFile(ledger_path, next_bytes, *atomic_durability);

    CommitReceipt receipt;
    receipt.session_id = impl_->descriptor.ownership.session_id;
    receipt.operation_id = prepared.operation_id;
    receipt.input_id = prepared.input_id;
    receipt.turn_id = turn_id;
    receipt.payload_hash = prepared.payload_hash;
    receipt.sequence = it->second.sequence;

    if (!write) {
        if (write.error().outcome == lubancode::platform::WriteOutcome::CommittedDurabilityUnconfirmed) {
            receipt.state = CommitState::Indeterminate;
            receipt.error = {"managed.operation.durability_unconfirmed", write.error().message};
            return receipt;
        }
        receipt.state = CommitState::NotCommitted;
        receipt.error = {write.error().code, write.error().message};
        return receipt;
    }

    it->second.stage = detail::LedgerStage::Final;
    it->second.turn_id = turn_id;
    if (!turn_id.empty()) {
        impl_->ledger.bound_turns.insert(turn_id);
    }
    impl_->ledger.raw_bytes = std::move(next_bytes);
    impl_->ledger.finalized_order.push_back(prepared.operation_id);

    receipt.state = CommitState::Committed;
    receipt.confirmed_durability =
        (write->outcome == lubancode::platform::WriteOutcome::CommittedDurable)
            ? Durability::ProcessCrash
            : Durability::Buffered;
    return receipt;
}

Result<RecoveryPlan> ManagedSessionHandle::InspectRecovery() const {
    if (!impl_) {
        return std::unexpected(Error{"managed.session.closed", "session handle is moved-from"});
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return detail::BuildRecoveryPlan(
        impl_->session_dir,
        impl_->descriptor.ownership,
        impl_->max_ledger_bytes);
}

Result<void> ManagedSessionHandle::CloseChecked() {
    if (!impl_) {
        return {};
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->closed) {
        impl_->closed = true;
        impl_->close_result = Result<void>{};
    }
    return impl_->close_result;
}

} // namespace lubancore::managed::v1
