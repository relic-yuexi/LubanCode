#include <doctest/doctest.h>

#include <stdexcept>
#include <string>
#include <utility>

#include <lubancore/storage.hpp>

using namespace lubancore::storage::v1;
using lubancore::Error;
using lubancore::Result;

namespace {

class ThrowingBlobStore final : public BlobStore {
public:
    explicit ThrowingBlobStore(bool throw_on_put, bool throw_on_close)
        : throw_on_put_(throw_on_put), throw_on_close_(throw_on_close) {}

    WriteReceipt Put(const BlobPutRequest&) override {
        if (throw_on_put_) {
            throw std::runtime_error("simulated crash mid-write");
        }
        return {};
    }

    Result<std::string> Get(const BlobDescriptor&, std::size_t) const override {
        return std::unexpected(Error{"test.not_found", "missing"});
    }

    Result<BlobMetadata> Head(const BlobDescriptor& descriptor) const override {
        return BlobMetadata{descriptor, false, 0};
    }

    Result<void> Delete(const BlobDescriptor&) override { return {}; }

    Result<void> CloseChecked() override {
        ++close_calls;
        if (throw_on_close_) {
            throw std::runtime_error("simulated close error");
        }
        return {};
    }

    int close_calls = 0;

private:
    bool throw_on_put_;
    bool throw_on_close_;
};

class BadReceiptJournalStore final : public JournalStore {
public:
    WriteReceipt Append(const JournalRecord& record, Durability) override {
        WriteReceipt receipt;
        receipt.state = CommitState::Committed;
        receipt.confirmed_durability = Durability::Buffered; // weaker than ProcessCrash
        receipt.sequence = 1;
        receipt.bytes = record.payload_json.size();
        receipt.sha256 = ComputeSha256Hex(record.payload_json);
        return receipt;
    }

    Result<JournalRangeResult> ReadRange(const JournalReadRange&) const override {
        return JournalRangeResult{};
    }

    Result<std::uint64_t> HeadSequence() const override { return 0; }
    Result<void> CloseChecked() override { return {}; }
};

} // namespace

TEST_CASE("storage.v1.JournalStore append, range caps, and idempotent CloseChecked") {
    Scope scope{"ws-alpha", "sess-001"};
    REQUIRE(ValidateScope(scope).has_value());
    REQUIRE_FALSE(ValidateScope({"", "sess-001"}).has_value());

    auto store = CreateInMemoryJournalStore(scope);
    REQUIRE(store != nullptr);

    auto head0 = store->HeadSequence();
    REQUIRE(head0.has_value());
    CHECK(*head0 == 0);

    for (int i = 0; i < 4; ++i) {
        JournalRecord rec;
        rec.stream_id = "main";
        rec.kind = "turn.event";
        rec.payload_json = std::string(R"({"idx":)") + std::to_string(i) + "}";
        const auto receipt = store->Append(rec, Durability::ProcessCrash);
        REQUIRE(receipt.committed());
        REQUIRE(receipt.confirmed_durability.has_value());
        CHECK(*receipt.confirmed_durability == Durability::ProcessCrash);
        CHECK(receipt.sequence == static_cast<std::uint64_t>(i + 1));
        CHECK(receipt.bytes == rec.payload_json.size());
        CHECK(receipt.sha256 == ComputeSha256Hex(rec.payload_json));
    }

    JournalReadRange range;
    range.stream_id = "main";
    range.from_sequence = 1;
    range.limits.max_records = 2;
    auto page1 = store->ReadRange(range);
    REQUIRE(page1.has_value());
    CHECK(page1->records.size() == 2);
    CHECK(page1->truncated);
    CHECK(page1->next_sequence == 3);

    range.from_sequence = page1->next_sequence;
    range.limits.max_records = 10;
    auto page2 = store->ReadRange(range);
    REQUIRE(page2.has_value());
    CHECK(page2->records.size() == 2);
    CHECK_FALSE(page2->truncated);
    CHECK(page2->next_sequence == 5);

    // Byte cap enforcement.
    JournalReadRange tiny_cap;
    tiny_cap.from_sequence = 1;
    tiny_cap.limits.max_bytes = 12;
    tiny_cap.limits.max_record_bytes = 12;
    auto capped = store->ReadRange(tiny_cap);
    REQUIRE(capped.has_value());
    CHECK(capped->records.size() == 1);
    CHECK(capped->truncated);

    // Checksum mismatch rejected before append.
    JournalRecord bad;
    bad.stream_id = "main";
    bad.kind = "turn.event";
    bad.payload_json = R"({"ok":true})";
    bad.sha256 = std::string(64, '0');
    const auto bad_receipt = store->Append(bad);
    CHECK(bad_receipt.state == CommitState::NotCommitted);
    CHECK(bad_receipt.error.code == "storage.journal.checksum_mismatch");

    REQUIRE(store->CloseChecked().has_value());
    REQUIRE(store->CloseChecked().has_value());
    CHECK_FALSE(store->HeadSequence().has_value());
}

TEST_CASE("storage.v1.BlobStore put, get, head, delete, and verification") {
    Scope scope{"ws-beta", "sess-002"};
    auto store = CreateInMemoryBlobStore(scope, 1024);
    REQUIRE(store != nullptr);

    const std::string payload = "content-addressed-payload-data";
    const std::string digest = ComputeSha256Hex(payload);
    BlobDescriptor desc{scope, digest, payload.size(), "text/plain", "{}"};

    auto head_before = store->Head(desc);
    REQUIRE(head_before.has_value());
    CHECK_FALSE(head_before->exists);

    const auto put_receipt = store->Put({desc, payload, Durability::PowerLoss});
    REQUIRE(put_receipt.committed());
    CHECK(put_receipt.sha256 == digest);
    CHECK(put_receipt.bytes == payload.size());
    REQUIRE(put_receipt.confirmed_durability.has_value());
    CHECK(*put_receipt.confirmed_durability == Durability::PowerLoss);

    auto head_after = store->Head(desc);
    REQUIRE(head_after.has_value());
    CHECK(head_after->exists);

    auto fetched = store->Get(desc, 128);
    REQUIRE(fetched.has_value());
    CHECK(*fetched == payload);

    auto too_small_cap = store->Get(desc, 4);
    CHECK_FALSE(too_small_cap.has_value());
    CHECK(too_small_cap.error().code == "storage.blob.too_large");

    // Wrong scope rejected.
    BlobDescriptor wrong_scope = desc;
    wrong_scope.scope = {"ws-other", "sess-002"};
    CHECK(store->Put({wrong_scope, payload, Durability::Buffered}).error.code ==
          "storage.scope_mismatch");
    CHECK_FALSE(store->Head(wrong_scope).has_value());

    // Wrong checksum rejected.
    BlobDescriptor wrong_sha = desc;
    wrong_sha.sha256 = std::string(64, 'a');
    CHECK(store->Put({wrong_sha, payload, Durability::Buffered}).error.code ==
          "storage.blob.checksum_mismatch");

    REQUIRE(store->Delete(desc).has_value());
    auto head_deleted = store->Head(desc);
    REQUIRE(head_deleted.has_value());
    CHECK_FALSE(head_deleted->exists);
    CHECK_FALSE(store->Get(desc, 128).has_value());

    REQUIRE(store->CloseChecked().has_value());
    CHECK_FALSE(store->Delete(desc).has_value());
}

TEST_CASE("storage.v1.Checked wrappers convert throws and weak durability to Indeterminate") {
    Scope scope{"ws-check", "sess-check"};
    const std::string payload = "hello";
    const std::string digest = ComputeSha256Hex(payload);
    BlobDescriptor desc{scope, digest, payload.size(), "text/plain", ""};

    auto throwing = std::make_unique<ThrowingBlobStore>(true, true);
    auto* raw = throwing.get();
    auto checked_blobs = CreateCheckedBlobStore(std::move(throwing), scope, 1024);

    const auto put_res = checked_blobs->Put({desc, payload, Durability::ProcessCrash});
    CHECK(put_res.state == CommitState::Indeterminate);
    CHECK(put_res.error.code == "storage.blob.put_threw");

    const auto close1 = checked_blobs->CloseChecked();
    CHECK_FALSE(close1.has_value());
    const auto close2 = checked_blobs->CloseChecked();
    CHECK_FALSE(close2.has_value());
    CHECK(raw->close_calls == 1);

    auto bad_journal = std::make_unique<BadReceiptJournalStore>();
    auto checked_journal = CreateCheckedJournalStore(std::move(bad_journal), scope);
    JournalRecord rec;
    rec.stream_id = "s";
    rec.kind = "k";
    rec.payload_json = "{}";
    const auto jres = checked_journal->Append(rec, Durability::ProcessCrash);
    CHECK(jres.state == CommitState::Indeterminate);
    CHECK(jres.error.code == "storage.receipt_durability_mismatch");
    REQUIRE(checked_journal->CloseChecked().has_value());
}
