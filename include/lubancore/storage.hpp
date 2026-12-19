#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <lubancore/api.hpp>
#include <lubancore/memory_blobs.hpp>

// Experimental C++23 public storage SPI for LubanCore.
// Extends the memory_blobs::v1 durability and receipt model to JournalStore
// and content-addressed BlobStore implementations.
namespace lubancore::storage::v1 {

using Scope = memory_blobs::v1::Scope;
using Durability = memory_blobs::v1::Durability;
using CommitState = memory_blobs::v1::CommitState;

inline constexpr std::size_t kMaxScopeFieldBytes = 200;
inline constexpr std::size_t kMaxMediaTypeBytes = 200;
inline constexpr std::size_t kMaxStreamIdBytes = 256;
inline constexpr std::size_t kMaxRecordKindBytes = 128;
inline constexpr std::size_t kMaxSha256HexBytes = 64;
inline constexpr std::size_t kDefaultMaxJournalRecords = 4096;
inline constexpr std::size_t kDefaultMaxJournalBytes = 16u * 1024u * 1024u;
inline constexpr std::size_t kDefaultMaxJournalRecordBytes = 1024u * 1024u;
inline constexpr std::size_t kDefaultMaxBlobBytes = 64u * 1024u * 1024u;
inline constexpr std::size_t kMaxMetadataJsonBytes = 64u * 1024u;

// Atomic receipt returned by JournalStore::Append and BlobStore::Put.
// A thrown write may already have published bytes and is classified as
// CommitState::Indeterminate.
struct WriteReceipt {
    CommitState state = CommitState::NotCommitted;
    std::optional<Durability> confirmed_durability;
    std::uint64_t sequence = 0;
    std::string sha256;
    std::uint64_t bytes = 0;
    Error error;

    bool committed() const noexcept { return state == CommitState::Committed; }
};

struct JournalRecord {
    std::uint64_t sequence = 0;
    std::string stream_id;
    std::string kind;
    std::int64_t timestamp_ms = 0;
    std::string payload_json;
    std::string sha256;
    std::uint64_t bytes = 0;

    bool operator==(const JournalRecord&) const = default;
};

struct JournalReadLimits {
    std::size_t max_records = kDefaultMaxJournalRecords;
    std::size_t max_bytes = kDefaultMaxJournalBytes;
    std::size_t max_record_bytes = kDefaultMaxJournalRecordBytes;
};

struct JournalReadRange {
    std::string stream_id;
    std::uint64_t from_sequence = 0;
    std::uint64_t to_sequence_exclusive = 0; // 0 means open upper bound.
    JournalReadLimits limits{};
};

struct JournalRangeResult {
    std::vector<JournalRecord> records;
    std::uint64_t next_sequence = 0;
    bool truncated = false;
    std::size_t total_bytes = 0;
};

struct BlobDescriptor {
    Scope scope;
    std::string sha256;
    std::uint64_t bytes = 0;
    std::string media_type;
    std::string metadata_json;

    bool operator==(const BlobDescriptor&) const = default;
};

struct BlobMetadata {
    BlobDescriptor descriptor;
    bool exists = false;
    std::int64_t created_at_ms = 0;
};

struct BlobPutRequest {
    BlobDescriptor descriptor;
    std::string bytes;
    Durability required_durability = Durability::ProcessCrash;
};

// Synchronous cooperative journal storage SPI.
// Implementations enforce monotonic sequence assignment per stream, honor read
// byte/record caps, and keep CloseChecked() idempotent.
class JournalStore {
public:
    virtual ~JournalStore() = default;
    virtual WriteReceipt Append(
        const JournalRecord& record,
        Durability required_durability = Durability::ProcessCrash) = 0;
    virtual Result<JournalRangeResult> ReadRange(const JournalReadRange& range) const = 0;
    virtual Result<std::uint64_t> HeadSequence() const = 0;
    virtual Result<void> CloseChecked() = 0;
};

// Synchronous cooperative content-addressed blob storage SPI.
// Implementations validate scope, enforce byte caps, verify SHA-256 digests,
// and retain the first cooperative close result from CloseChecked().
class BlobStore {
public:
    virtual ~BlobStore() = default;
    virtual WriteReceipt Put(const BlobPutRequest& request) = 0;
    virtual Result<std::string> Get(
        const BlobDescriptor& descriptor,
        std::size_t byte_cap) const = 0;
    virtual Result<BlobMetadata> Head(const BlobDescriptor& descriptor) const = 0;
    virtual Result<void> Delete(const BlobDescriptor& descriptor) = 0;
    virtual Result<void> CloseChecked() = 0;
};

class JournalStoreProvider {
public:
    virtual ~JournalStoreProvider() = default;
    virtual Result<std::unique_ptr<JournalStore>> Open(const Scope& scope) = 0;
};

class BlobStoreProvider {
public:
    virtual ~BlobStoreProvider() = default;
    virtual Result<std::unique_ptr<BlobStore>> Open(const Scope& scope) = 0;
};

LUBANCORE_API Result<void> ValidateScope(const Scope& scope);
LUBANCORE_API Result<void> ValidateSha256Hex(const std::string& sha256);
LUBANCORE_API std::string ComputeSha256Hex(std::string_view bytes);
LUBANCORE_API bool DurabilitySatisfies(Durability confirmed, Durability required) noexcept;
LUBANCORE_API Result<void> VerifyWriteReceipt(
    const WriteReceipt& receipt,
    Durability required_durability,
    std::uint64_t expected_bytes,
    const std::string& expected_sha256);

LUBANCORE_API std::unique_ptr<JournalStore> CreateInMemoryJournalStore(Scope scope);
LUBANCORE_API std::unique_ptr<BlobStore> CreateInMemoryBlobStore(
    Scope scope,
    std::size_t max_blob_bytes = kDefaultMaxBlobBytes);
LUBANCORE_API std::unique_ptr<JournalStore> CreateCheckedJournalStore(
    std::unique_ptr<JournalStore> inner,
    Scope scope);
LUBANCORE_API std::unique_ptr<BlobStore> CreateCheckedBlobStore(
    std::unique_ptr<BlobStore> inner,
    Scope scope,
    std::size_t max_blob_bytes = kDefaultMaxBlobBytes);

} // namespace lubancore::storage::v1
