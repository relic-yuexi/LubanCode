#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include <lubancore/storage.hpp>

namespace lubancore::detail {

// Tracks whether the calling thread is inside a synchronous storage SPI callback.
bool InStorageProvider() noexcept;

// Internal validation helpers reused by storage adapters and managed persistence.
Result<void> ValidateJournalRecord(
    const storage::v1::JournalRecord& record,
    const storage::v1::JournalReadLimits& limits);

Result<void> ValidateBlobDescriptor(
    const storage::v1::BlobDescriptor& descriptor,
    std::size_t max_blob_bytes);

bool IsLowerHexDigest(const std::string& value, std::size_t expected_length) noexcept;

} // namespace lubancore::detail
