#include "sdk/storage.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

#include "platform/sha256.hpp"
#include "platform/text_encoding.hpp"

namespace lubancore::detail {
namespace {

thread_local bool in_storage_provider = false;

class StorageProviderScope {
public:
    StorageProviderScope() noexcept : previous_(in_storage_provider) {
        in_storage_provider = true;
    }
    ~StorageProviderScope() {
        in_storage_provider = previous_;
    }

private:
    bool previous_;
};

bool SafeUtf8Text(const std::string& text, std::size_t max_bytes) {
    return text.size() <= max_bytes &&
           text.find('\0') == std::string::npos &&
           lubancode::platform::IsValidUtf8(text);
}

std::int64_t NowEpochMs() noexcept {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

int DurabilityRank(storage::v1::Durability value) noexcept {
    switch (value) {
        case storage::v1::Durability::Buffered: return 1;
        case storage::v1::Durability::ProcessCrash: return 2;
        case storage::v1::Durability::PowerLoss: return 3;
    }
    return 0;
}

bool IsValidDurability(storage::v1::Durability value) noexcept {
    return DurabilityRank(value) != 0;
}

bool IsValidCommitState(storage::v1::CommitState value) noexcept {
    switch (value) {
        case storage::v1::CommitState::NotCommitted:
        case storage::v1::CommitState::Committed:
        case storage::v1::CommitState::Indeterminate:
            return true;
    }
    return false;
}

Result<void> ValidateReadLimits(const storage::v1::JournalReadLimits& limits) {
    if (limits.max_records == 0 || limits.max_bytes == 0 || limits.max_record_bytes == 0) {
        return std::unexpected(Error{
            "storage.journal.invalid_limits",
            "journal read limits must be strictly positive"
        });
    }
    if (limits.max_record_bytes > limits.max_bytes) {
        return std::unexpected(Error{
            "storage.journal.invalid_limits",
            "max_record_bytes must not exceed max_bytes"
        });
    }
    return {};
}

storage::v1::WriteReceipt MakeFailureReceipt(
    storage::v1::CommitState state,
    std::string code,
    std::string message) {
    storage::v1::WriteReceipt receipt;
    receipt.state = state;
    receipt.error = {std::move(code), std::move(message)};
    return receipt;
}

} // namespace

bool InStorageProvider() noexcept {
    return in_storage_provider;
}

bool IsLowerHexDigest(const std::string& value, std::size_t expected_length) noexcept {
    if (value.size() != expected_length) {
        return false;
    }
    for (const char ch : value) {
        const bool is_digit = (ch >= '0' && ch <= '9');
        const bool is_lower_hex = (ch >= 'a' && ch <= 'f');
        if (!is_digit && !is_lower_hex) {
            return false;
        }
    }
    return true;
}

Result<void> ValidateJournalRecord(
    const storage::v1::JournalRecord& record,
    const storage::v1::JournalReadLimits& limits) {
    if (record.stream_id.empty() ||
        !SafeUtf8Text(record.stream_id, storage::v1::kMaxStreamIdBytes)) {
        return std::unexpected(Error{
            "storage.journal.invalid_stream",
            "stream_id must be nonempty valid UTF-8 within size limit"
        });
    }
    if (record.kind.empty() ||
        !SafeUtf8Text(record.kind, storage::v1::kMaxRecordKindBytes)) {
        return std::unexpected(Error{
            "storage.journal.invalid_kind",
            "record kind must be nonempty valid UTF-8 within size limit"
        });
    }
    if (record.payload_json.size() > limits.max_record_bytes) {
        return std::unexpected(Error{
            "storage.journal.record_too_large",
            "record payload exceeds max_record_bytes"
        });
    }
    if (!SafeUtf8Text(record.payload_json, limits.max_record_bytes)) {
        return std::unexpected(Error{
            "storage.journal.invalid_payload",
            "record payload must be valid UTF-8 without NUL bytes"
        });
    }
    if (!record.sha256.empty()) {
        auto digest_check = storage::v1::ValidateSha256Hex(record.sha256);
        if (!digest_check) {
            return digest_check;
        }
        const auto computed = lubancode::platform::Sha256Hex(record.payload_json);
        if (computed != record.sha256) {
            return std::unexpected(Error{
                "storage.journal.checksum_mismatch",
                "record sha256 does not match payload bytes"
            });
        }
    }
    return {};
}

Result<void> ValidateBlobDescriptor(
    const storage::v1::BlobDescriptor& descriptor,
    std::size_t max_blob_bytes) {
    auto scope_check = storage::v1::ValidateScope(descriptor.scope);
    if (!scope_check) {
        return scope_check;
    }
    auto sha_check = storage::v1::ValidateSha256Hex(descriptor.sha256);
    if (!sha_check) {
        return sha_check;
    }
    if (descriptor.bytes > max_blob_bytes) {
        return std::unexpected(Error{
            "storage.blob.too_large",
            "blob byte count exceeds configured cap"
        });
    }
    if (!SafeUtf8Text(descriptor.media_type, storage::v1::kMaxMediaTypeBytes)) {
        return std::unexpected(Error{
            "storage.blob.invalid_media_type",
            "media_type must be valid UTF-8 within size limit"
        });
    }
    if (!SafeUtf8Text(descriptor.metadata_json, storage::v1::kMaxMetadataJsonBytes)) {
        return std::unexpected(Error{
            "storage.blob.invalid_metadata",
            "metadata_json must be valid UTF-8 within size limit"
        });
    }
    return {};
}

} // namespace lubancore::detail

namespace lubancore::storage::v1 {
namespace {

class InMemoryJournalStore final : public JournalStore {
public:
    explicit InMemoryJournalStore(Scope scope) : scope_(std::move(scope)) {}

    WriteReceipt Append(const JournalRecord& record, Durability required_durability) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                "storage.journal.closed",
                "journal store is closed");
        }
        if (!detail::IsValidDurability(required_durability)) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                "storage.invalid_durability",
                "unknown durability requirement");
        }
        const JournalReadLimits write_limits{};
        if (auto ok = detail::ValidateJournalRecord(record, write_limits); !ok) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                std::move(ok.error().code),
                std::move(ok.error().message));
        }

        JournalRecord stored = record;
        stored.sequence = ++head_sequence_;
        stored.bytes = stored.payload_json.size();
        if (stored.timestamp_ms == 0) {
            stored.timestamp_ms = detail::NowEpochMs();
        }
        if (stored.sha256.empty()) {
            stored.sha256 = lubancode::platform::Sha256Hex(stored.payload_json);
        }

        records_.push_back(stored);

        WriteReceipt receipt;
        receipt.state = CommitState::Committed;
        receipt.confirmed_durability = required_durability;
        receipt.sequence = stored.sequence;
        receipt.sha256 = stored.sha256;
        receipt.bytes = stored.bytes;
        return receipt;
    }

    Result<JournalRangeResult> ReadRange(const JournalReadRange& range) const override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return std::unexpected(Error{"storage.journal.closed", "journal store is closed"});
        }
        if (auto ok = detail::ValidateReadLimits(range.limits); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        if (range.to_sequence_exclusive != 0 &&
            range.to_sequence_exclusive < range.from_sequence) {
            return std::unexpected(Error{
                "storage.journal.invalid_range",
                "to_sequence_exclusive must be zero or >= from_sequence"
            });
        }
        if (!range.stream_id.empty() &&
            !detail::SafeUtf8Text(range.stream_id, kMaxStreamIdBytes)) {
            return std::unexpected(Error{
                "storage.journal.invalid_stream",
                "stream_id must be valid UTF-8 within size limit"
            });
        }

        JournalRangeResult result;
        result.next_sequence = range.from_sequence;
        for (const auto& record : records_) {
            if (record.sequence < range.from_sequence) {
                continue;
            }
            if (range.to_sequence_exclusive != 0 &&
                record.sequence >= range.to_sequence_exclusive) {
                break;
            }
            if (!range.stream_id.empty() && record.stream_id != range.stream_id) {
                continue;
            }
            if (record.payload_json.size() > range.limits.max_record_bytes) {
                return std::unexpected(Error{
                    "storage.journal.record_too_large",
                    "stored record exceeds max_record_bytes"
                });
            }
            if (result.records.size() >= range.limits.max_records ||
                record.payload_json.size() > range.limits.max_bytes - result.total_bytes) {
                result.truncated = true;
                result.next_sequence = record.sequence;
                return result;
            }
            result.total_bytes += record.payload_json.size();
            result.next_sequence = record.sequence + 1;
            result.records.push_back(record);
        }
        return result;
    }

    Result<std::uint64_t> HeadSequence() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return std::unexpected(Error{"storage.journal.closed", "journal store is closed"});
        }
        return head_sequence_;
    }

    Result<void> CloseChecked() override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!closed_) {
            closed_ = true;
            close_result_ = Result<void>{};
        }
        return close_result_;
    }

private:
    Scope scope_;
    mutable std::mutex mutex_;
    std::vector<JournalRecord> records_;
    std::uint64_t head_sequence_ = 0;
    bool closed_ = false;
    Result<void> close_result_{};
};

class InMemoryBlobStore final : public BlobStore {
public:
    InMemoryBlobStore(Scope scope, std::size_t max_blob_bytes)
        : scope_(std::move(scope)), max_blob_bytes_(max_blob_bytes) {}

    WriteReceipt Put(const BlobPutRequest& request) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                "storage.blob.closed",
                "blob store is closed");
        }
        if (!detail::IsValidDurability(request.required_durability)) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                "storage.invalid_durability",
                "unknown durability requirement");
        }
        if (request.descriptor.scope != scope_) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                "storage.scope_mismatch",
                "blob scope does not match store owner scope");
        }
        if (auto ok = detail::ValidateBlobDescriptor(request.descriptor, max_blob_bytes_); !ok) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                std::move(ok.error().code),
                std::move(ok.error().message));
        }
        if (request.bytes.size() > max_blob_bytes_) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                "storage.blob.too_large",
                "blob payload exceeds max_blob_bytes");
        }
        if (request.descriptor.bytes != request.bytes.size()) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                "storage.blob.size_mismatch",
                "descriptor byte count does not match payload size");
        }
        const auto computed = lubancode::platform::Sha256Hex(request.bytes);
        if (computed != request.descriptor.sha256) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                "storage.blob.checksum_mismatch",
                "blob sha256 does not match payload bytes");
        }

        auto it = entries_.find(request.descriptor.sha256);
        if (it == entries_.end()) {
            Entry entry;
            entry.descriptor = request.descriptor;
            entry.bytes = request.bytes;
            entry.created_at_ms = detail::NowEpochMs();
            entries_.emplace(request.descriptor.sha256, std::move(entry));
        }

        WriteReceipt receipt;
        receipt.state = CommitState::Committed;
        receipt.confirmed_durability = request.required_durability;
        receipt.sha256 = computed;
        receipt.bytes = request.bytes.size();
        return receipt;
    }

    Result<std::string> Get(const BlobDescriptor& descriptor, std::size_t byte_cap) const override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return std::unexpected(Error{"storage.blob.closed", "blob store is closed"});
        }
        if (descriptor.scope != scope_) {
            return std::unexpected(Error{
                "storage.scope_mismatch",
                "blob scope does not match store owner scope"
            });
        }
        if (auto ok = detail::ValidateBlobDescriptor(descriptor, max_blob_bytes_); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        const auto it = entries_.find(descriptor.sha256);
        if (it == entries_.end()) {
            return std::unexpected(Error{"storage.blob.not_found", "blob not found"});
        }
        const auto& entry = it->second;
        if (entry.bytes.size() > byte_cap) {
            return std::unexpected(Error{
                "storage.blob.too_large",
                "blob payload exceeds caller byte_cap"
            });
        }
        if (descriptor.bytes != 0 && entry.bytes.size() != descriptor.bytes) {
            return std::unexpected(Error{
                "storage.blob.size_mismatch",
                "stored blob size does not match descriptor"
            });
        }
        const auto computed = lubancode::platform::Sha256Hex(entry.bytes);
        if (computed != descriptor.sha256) {
            return std::unexpected(Error{
                "storage.blob.checksum_mismatch",
                "stored blob failed SHA-256 verification"
            });
        }
        return entry.bytes;
    }

    Result<BlobMetadata> Head(const BlobDescriptor& descriptor) const override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return std::unexpected(Error{"storage.blob.closed", "blob store is closed"});
        }
        if (descriptor.scope != scope_) {
            return std::unexpected(Error{
                "storage.scope_mismatch",
                "blob scope does not match store owner scope"
            });
        }
        if (auto ok = detail::ValidateBlobDescriptor(descriptor, max_blob_bytes_); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        BlobMetadata meta;
        meta.descriptor = descriptor;
        const auto it = entries_.find(descriptor.sha256);
        if (it != entries_.end()) {
            meta.descriptor = it->second.descriptor;
            meta.exists = true;
            meta.created_at_ms = it->second.created_at_ms;
        }
        return meta;
    }

    Result<void> Delete(const BlobDescriptor& descriptor) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return std::unexpected(Error{"storage.blob.closed", "blob store is closed"});
        }
        if (descriptor.scope != scope_) {
            return std::unexpected(Error{
                "storage.scope_mismatch",
                "blob scope does not match store owner scope"
            });
        }
        if (auto ok = detail::ValidateBlobDescriptor(descriptor, max_blob_bytes_); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        entries_.erase(descriptor.sha256);
        return {};
    }

    Result<void> CloseChecked() override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!closed_) {
            closed_ = true;
            close_result_ = Result<void>{};
        }
        return close_result_;
    }

private:
    struct Entry {
        BlobDescriptor descriptor;
        std::string bytes;
        std::int64_t created_at_ms = 0;
    };

    Scope scope_;
    std::size_t max_blob_bytes_ = kDefaultMaxBlobBytes;
    mutable std::mutex mutex_;
    std::map<std::string, Entry> entries_;
    bool closed_ = false;
    Result<void> close_result_{};
};

class CheckedJournalStore final : public JournalStore {
public:
    CheckedJournalStore(std::unique_ptr<JournalStore> inner, Scope scope)
        : inner_(std::move(inner)), scope_(std::move(scope)) {}

    ~CheckedJournalStore() override {
        detail::StorageProviderScope guard;
        inner_.reset();
    }

    WriteReceipt Append(const JournalRecord& record, Durability required_durability) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                "storage.journal.closed",
                "journal store is closed");
        }
        if (!inner_) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                "storage.journal.unavailable",
                "inner journal store is null");
        }
        const JournalReadLimits write_limits{};
        if (auto ok = detail::ValidateJournalRecord(record, write_limits); !ok) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                std::move(ok.error().code),
                std::move(ok.error().message));
        }
        const std::string expected_sha = record.sha256.empty()
            ? lubancode::platform::Sha256Hex(record.payload_json)
            : record.sha256;
        WriteReceipt receipt;
        try {
            detail::StorageProviderScope guard;
            receipt = inner_->Append(record, required_durability);
        } catch (const std::exception& ex) {
            return detail::MakeFailureReceipt(
                CommitState::Indeterminate,
                "storage.journal.append_threw",
                ex.what());
        } catch (...) {
            return detail::MakeFailureReceipt(
                CommitState::Indeterminate,
                "storage.journal.append_threw",
                "inner journal store threw an unknown exception");
        }
        if (receipt.state == CommitState::Committed) {
            if (auto ok = VerifyWriteReceipt(receipt, required_durability, record.payload_json.size(), expected_sha); !ok) {
                receipt.state = CommitState::Indeterminate;
                receipt.error = std::move(ok.error());
            }
        } else if (!detail::IsValidCommitState(receipt.state)) {
            return detail::MakeFailureReceipt(
                CommitState::Indeterminate,
                "storage.receipt_invalid",
                "provider returned an unknown commit state");
        }
        return receipt;
    }

    Result<JournalRangeResult> ReadRange(const JournalReadRange& range) const override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return std::unexpected(Error{"storage.journal.closed", "journal store is closed"});
        }
        if (!inner_) {
            return std::unexpected(Error{"storage.journal.unavailable", "inner journal store is null"});
        }
        if (auto ok = detail::ValidateReadLimits(range.limits); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        Result<JournalRangeResult> res;
        {
            detail::StorageProviderScope guard;
            res = inner_->ReadRange(range);
        }
        if (!res) {
            return res;
        }
        if (res->records.size() > range.limits.max_records) {
            return std::unexpected(Error{
                "storage.journal.limit_violated",
                "provider returned more records than max_records"
            });
        }
        std::size_t total_bytes = 0;
        for (const auto& record : res->records) {
            if (auto ok = detail::ValidateJournalRecord(record, range.limits); !ok) {
                return std::unexpected(std::move(ok.error()));
            }
            if (record.payload_json.size() > range.limits.max_bytes - total_bytes) {
                return std::unexpected(Error{
                    "storage.journal.limit_violated",
                    "provider returned more bytes than max_bytes"
                });
            }
            total_bytes += record.payload_json.size();
        }
        return res;
    }

    Result<std::uint64_t> HeadSequence() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return std::unexpected(Error{"storage.journal.closed", "journal store is closed"});
        }
        if (!inner_) {
            return std::unexpected(Error{"storage.journal.unavailable", "inner journal store is null"});
        }
        detail::StorageProviderScope guard;
        return inner_->HeadSequence();
    }

    Result<void> CloseChecked() override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return close_result_;
        }
        closed_ = true;
        if (!inner_) {
            close_result_ = Result<void>{};
            return close_result_;
        }
        try {
            detail::StorageProviderScope guard;
            close_result_ = inner_->CloseChecked();
        } catch (const std::exception& ex) {
            close_result_ = std::unexpected(Error{"storage.journal.close_threw", ex.what()});
        } catch (...) {
            close_result_ = std::unexpected(Error{
                "storage.journal.close_threw",
                "inner journal store threw during CloseChecked"
            });
        }
        return close_result_;
    }

private:
    std::unique_ptr<JournalStore> inner_;
    Scope scope_;
    mutable std::mutex mutex_;
    bool closed_ = false;
    Result<void> close_result_{};
};

class CheckedBlobStore final : public BlobStore {
public:
    CheckedBlobStore(std::unique_ptr<BlobStore> inner, Scope scope, std::size_t max_blob_bytes)
        : inner_(std::move(inner)), scope_(std::move(scope)), max_blob_bytes_(max_blob_bytes) {}

    ~CheckedBlobStore() override {
        detail::StorageProviderScope guard;
        inner_.reset();
    }

    WriteReceipt Put(const BlobPutRequest& request) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                "storage.blob.closed",
                "blob store is closed");
        }
        if (!inner_) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                "storage.blob.unavailable",
                "inner blob store is null");
        }
        if (request.descriptor.scope != scope_) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                "storage.scope_mismatch",
                "blob scope does not match store owner scope");
        }
        if (auto ok = detail::ValidateBlobDescriptor(request.descriptor, max_blob_bytes_); !ok) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                std::move(ok.error().code),
                std::move(ok.error().message));
        }
        if (request.bytes.size() > max_blob_bytes_) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                "storage.blob.too_large",
                "blob payload exceeds max_blob_bytes");
        }
        if (request.descriptor.bytes != request.bytes.size()) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                "storage.blob.size_mismatch",
                "descriptor byte count does not match payload size");
        }
        const auto computed = lubancode::platform::Sha256Hex(request.bytes);
        if (computed != request.descriptor.sha256) {
            return detail::MakeFailureReceipt(
                CommitState::NotCommitted,
                "storage.blob.checksum_mismatch",
                "blob sha256 does not match payload bytes");
        }

        WriteReceipt receipt;
        try {
            detail::StorageProviderScope guard;
            receipt = inner_->Put(request);
        } catch (const std::exception& ex) {
            return detail::MakeFailureReceipt(
                CommitState::Indeterminate,
                "storage.blob.put_threw",
                ex.what());
        } catch (...) {
            return detail::MakeFailureReceipt(
                CommitState::Indeterminate,
                "storage.blob.put_threw",
                "inner blob store threw an unknown exception");
        }
        if (receipt.state == CommitState::Committed) {
            if (auto ok = VerifyWriteReceipt(receipt, request.required_durability, request.bytes.size(), computed); !ok) {
                receipt.state = CommitState::Indeterminate;
                receipt.error = std::move(ok.error());
            }
        } else if (!detail::IsValidCommitState(receipt.state)) {
            return detail::MakeFailureReceipt(
                CommitState::Indeterminate,
                "storage.receipt_invalid",
                "provider returned an unknown commit state");
        }
        return receipt;
    }

    Result<std::string> Get(const BlobDescriptor& descriptor, std::size_t byte_cap) const override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return std::unexpected(Error{"storage.blob.closed", "blob store is closed"});
        }
        if (!inner_) {
            return std::unexpected(Error{"storage.blob.unavailable", "inner blob store is null"});
        }
        if (descriptor.scope != scope_) {
            return std::unexpected(Error{
                "storage.scope_mismatch",
                "blob scope does not match store owner scope"
            });
        }
        if (auto ok = detail::ValidateBlobDescriptor(descriptor, max_blob_bytes_); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        const auto effective_cap = (std::min)(byte_cap, max_blob_bytes_);
        Result<std::string> bytes;
        {
            detail::StorageProviderScope guard;
            bytes = inner_->Get(descriptor, effective_cap);
        }
        if (!bytes) {
            return bytes;
        }
        if (bytes->size() > effective_cap) {
            return std::unexpected(Error{
                "storage.blob.too_large",
                "provider returned more bytes than byte_cap"
            });
        }
        if (descriptor.bytes != 0 && bytes->size() != descriptor.bytes) {
            return std::unexpected(Error{
                "storage.blob.size_mismatch",
                "returned blob size does not match descriptor"
            });
        }
        if (lubancode::platform::Sha256Hex(*bytes) != descriptor.sha256) {
            return std::unexpected(Error{
                "storage.blob.checksum_mismatch",
                "returned blob failed SHA-256 verification"
            });
        }
        return bytes;
    }

    Result<BlobMetadata> Head(const BlobDescriptor& descriptor) const override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return std::unexpected(Error{"storage.blob.closed", "blob store is closed"});
        }
        if (!inner_) {
            return std::unexpected(Error{"storage.blob.unavailable", "inner blob store is null"});
        }
        if (descriptor.scope != scope_) {
            return std::unexpected(Error{
                "storage.scope_mismatch",
                "blob scope does not match store owner scope"
            });
        }
        if (auto ok = detail::ValidateBlobDescriptor(descriptor, max_blob_bytes_); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        detail::StorageProviderScope guard;
        return inner_->Head(descriptor);
    }

    Result<void> Delete(const BlobDescriptor& descriptor) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return std::unexpected(Error{"storage.blob.closed", "blob store is closed"});
        }
        if (!inner_) {
            return std::unexpected(Error{"storage.blob.unavailable", "inner blob store is null"});
        }
        if (descriptor.scope != scope_) {
            return std::unexpected(Error{
                "storage.scope_mismatch",
                "blob scope does not match store owner scope"
            });
        }
        if (auto ok = detail::ValidateBlobDescriptor(descriptor, max_blob_bytes_); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        detail::StorageProviderScope guard;
        return inner_->Delete(descriptor);
    }

    Result<void> CloseChecked() override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return close_result_;
        }
        closed_ = true;
        if (!inner_) {
            close_result_ = Result<void>{};
            return close_result_;
        }
        try {
            detail::StorageProviderScope guard;
            close_result_ = inner_->CloseChecked();
        } catch (const std::exception& ex) {
            close_result_ = std::unexpected(Error{"storage.blob.close_threw", ex.what()});
        } catch (...) {
            close_result_ = std::unexpected(Error{
                "storage.blob.close_threw",
                "inner blob store threw during CloseChecked"
            });
        }
        return close_result_;
    }

private:
    std::unique_ptr<BlobStore> inner_;
    Scope scope_;
    std::size_t max_blob_bytes_ = kDefaultMaxBlobBytes;
    mutable std::mutex mutex_;
    bool closed_ = false;
    Result<void> close_result_{};
};

} // namespace

Result<void> ValidateScope(const Scope& scope) {
    if (scope.workspace_key.empty() ||
        !detail::SafeUtf8Text(scope.workspace_key, kMaxScopeFieldBytes)) {
        return std::unexpected(Error{
            "storage.invalid_scope",
            "workspace_key must be nonempty valid UTF-8 within size limit"
        });
    }
    if (scope.session_id.empty() ||
        !detail::SafeUtf8Text(scope.session_id, kMaxScopeFieldBytes)) {
        return std::unexpected(Error{
            "storage.invalid_scope",
            "session_id must be nonempty valid UTF-8 within size limit"
        });
    }
    return {};
}

Result<void> ValidateSha256Hex(const std::string& sha256) {
    if (!detail::IsLowerHexDigest(sha256, kMaxSha256HexBytes)) {
        return std::unexpected(Error{
            "storage.invalid_sha256",
            "sha256 must be exactly 64 lowercase hexadecimal characters"
        });
    }
    return {};
}

std::string ComputeSha256Hex(std::string_view bytes) {
    return lubancode::platform::Sha256Hex(bytes);
}

bool DurabilitySatisfies(Durability confirmed, Durability required) noexcept {
    const int confirmed_rank = detail::DurabilityRank(confirmed);
    const int required_rank = detail::DurabilityRank(required);
    return confirmed_rank != 0 && required_rank != 0 && confirmed_rank >= required_rank;
}

Result<void> VerifyWriteReceipt(
    const WriteReceipt& receipt,
    Durability required_durability,
    std::uint64_t expected_bytes,
    const std::string& expected_sha256) {
    if (receipt.state != CommitState::Committed) {
        return std::unexpected(Error{
            "storage.receipt_not_committed",
            "write receipt state is not Committed"
        });
    }
    if (!receipt.confirmed_durability ||
        !DurabilitySatisfies(*receipt.confirmed_durability, required_durability)) {
        return std::unexpected(Error{
            "storage.receipt_durability_mismatch",
            "confirmed durability does not satisfy required durability"
        });
    }
    if (receipt.bytes != expected_bytes) {
        return std::unexpected(Error{
            "storage.receipt_size_mismatch",
            "receipt byte count does not match expected payload size"
        });
    }
    if (receipt.sha256 != expected_sha256) {
        return std::unexpected(Error{
            "storage.receipt_checksum_mismatch",
            "receipt sha256 does not match expected digest"
        });
    }
    return {};
}

std::unique_ptr<JournalStore> CreateInMemoryJournalStore(Scope scope) {
    return std::make_unique<InMemoryJournalStore>(std::move(scope));
}

std::unique_ptr<BlobStore> CreateInMemoryBlobStore(Scope scope, std::size_t max_blob_bytes) {
    return std::make_unique<InMemoryBlobStore>(std::move(scope), max_blob_bytes);
}

std::unique_ptr<JournalStore> CreateCheckedJournalStore(
    std::unique_ptr<JournalStore> inner,
    Scope scope) {
    return std::make_unique<CheckedJournalStore>(std::move(inner), std::move(scope));
}

std::unique_ptr<BlobStore> CreateCheckedBlobStore(
    std::unique_ptr<BlobStore> inner,
    Scope scope,
    std::size_t max_blob_bytes) {
    return std::make_unique<CheckedBlobStore>(std::move(inner), std::move(scope), max_blob_bytes);
}

} // namespace lubancore::storage::v1
