#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <lubancore/api.hpp>
#include <lubancore/storage.hpp>

// Experimental C++23 managed session opening, atomic operation commit, and
// crash/restart recovery API. Wraps existing operation ledger and managed
// session ownership semantics without altering include/lubancore/core.hpp.
namespace lubancore::managed::v1 {

using Durability = storage::v1::Durability;
using CommitState = storage::v1::CommitState;

inline constexpr std::size_t kDefaultMaxOperationLedgerBytes = 16u * 1024u * 1024u;
inline constexpr std::size_t kMaxManagedIdBytes = 512;
inline constexpr std::size_t kMaxOperationIdBytes = 200;

struct SessionOwnership {
    std::string tenant_id;
    std::string project_id;
    std::string workspace_key;
    std::string session_id;
    std::uint64_t binding_version = 0;

    bool operator==(const SessionOwnership&) const = default;
};

struct SessionDescriptor {
    SessionOwnership ownership;
    std::string session_dir;
    std::uint32_t schema_version = 1;
    std::int64_t opened_at_ms = 0;
    bool has_operation_ledger = false;
    bool has_main_journal = false;
};

enum class RecoveryState {
    Clean,
    PendingOperations,
    IncompleteCommit,
    Rejected
};

struct RecoveryFinding {
    std::string code;
    std::string operation_id;
    std::string detail;
};

struct RecoveryPlan {
    RecoveryState state = RecoveryState::Clean;
    std::string session_dir;
    SessionOwnership expected_ownership;
    std::vector<std::string> accepted_operations;
    std::vector<std::string> dispatched_operations;
    std::vector<std::string> finalized_operations;
    std::vector<std::string> incomplete_operations;
    std::vector<RecoveryFinding> findings;
    bool can_reopen = false;
    bool requires_manual_intervention = false;
};

struct PreparedOperation {
    std::string operation_id;
    std::string client_operation_id;
    std::string input_id;
    std::string payload_hash;
    std::int64_t prepared_at_ms = 0;
    std::uint64_t sequence = 0;
    bool duplicate = false;
};

struct CommitReceipt {
    CommitState state = CommitState::NotCommitted;
    std::string session_id;
    std::string operation_id;
    std::string input_id;
    std::string turn_id;
    std::string payload_hash;
    std::optional<Durability> confirmed_durability;
    std::uint64_t sequence = 0;
    Error error;

    bool committed() const noexcept { return state == CommitState::Committed; }
};

struct OpenOptions {
    SessionOwnership ownership;
    std::string session_dir;
    bool create_if_missing = false;
    bool verify_operation_ledger = true;
    bool allow_incomplete_recovery = true;
    std::size_t max_ledger_bytes = kDefaultMaxOperationLedgerBytes;
};

class LUBANCORE_API ManagedSessionHandle {
public:
    static Result<ManagedSessionHandle> OpenSameId(OpenOptions options);

    ~ManagedSessionHandle();
    ManagedSessionHandle(const ManagedSessionHandle&) = delete;
    ManagedSessionHandle& operator=(const ManagedSessionHandle&) = delete;
    ManagedSessionHandle(ManagedSessionHandle&&) noexcept;
    ManagedSessionHandle& operator=(ManagedSessionHandle&&) noexcept;

    const SessionDescriptor& descriptor() const noexcept;
    bool is_closed() const noexcept;

    // Appends durable operation.accepted and operation.dispatched facts for
    // the given operation. Repeating an identical client_operation_id returns
    // the existing PreparedOperation with duplicate = true.
    Result<PreparedOperation> PrepareOperation(
        std::string operation_id,
        std::string client_operation_id,
        std::string input_id,
        std::string canonical_payload,
        Durability durability = Durability::ProcessCrash);

    // Appends the durable operation.final fact for a prepared operation.
    Result<CommitReceipt> CommitOperation(
        const PreparedOperation& prepared,
        std::string turn_id,
        std::string execution_status,
        std::vector<std::string> final_message_refs = {},
        bool usage_reported = false,
        Durability durability = Durability::ProcessCrash);

    // Inspects current on-disk ownership and operation ledger recovery state.
    // Remains callable as a read-only snapshot after CloseChecked().
    Result<RecoveryPlan> InspectRecovery() const;

    // Idempotent cooperative retirement. Subsequent calls return the first
    // close receipt without touching the filesystem again.
    Result<void> CloseChecked();

private:
    struct Impl;
    explicit ManagedSessionHandle(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

LUBANCORE_API Result<void> ValidateSessionOwnership(const SessionOwnership& ownership);
LUBANCORE_API Result<RecoveryPlan> InspectSessionRecovery(
    const std::string& session_dir,
    const SessionOwnership& expected_ownership);

} // namespace lubancore::managed::v1
