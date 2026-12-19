#include <doctest/doctest.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "platform/sha256.hpp"
#include "platform/text_encoding.hpp"
#include "remote/result_chunker.hpp"
#include "runtime/secret_resolver.hpp"

namespace {

using namespace lubancode::remote;
using lubancode::runtime::SecretRedactor;
using lubancode::runtime::SecretValue;

const ResultSyncIdentity kId{
    "20261219-120000-CHUNK1", "call-1", "res-1", "op-1", "turn-1", "evt-1"};

NodeResultSyncPolicy MakeNode(bool allow_full, std::string version = "node-p1") {
    auto parsed = ParseNodeResultSyncPolicy({{"allow_full_tool_results", allow_full}}, std::move(version));
    REQUIRE(parsed.has_value());
    return std::move(*parsed);
}

SessionResultSyncPolicy MakeSession(ResultSyncMode mode = ResultSyncMode::Full,
                                    std::uint64_t version = 1,
                                    std::string session_id = kId.session_id) {
    return {std::move(session_id), mode, version};
}

SavedToolResult MakeText(std::string_view text) {
    SavedToolResult r;
    r.text = text;
    return r;
}

void RegisterSecret(SecretRedactor& redactor, std::string value) {
    const SecretValue secret(std::move(value));
    redactor.Register(secret);
}

}  // namespace

TEST_CASE("result chunker: enforces both node and session full gates") {
    SecretRedactor secrets;
    const auto node_off = MakeNode(false);
    const auto node_on = MakeNode(true);

    auto denied_node = ChunkReader::Create(node_off, MakeSession(ResultSyncMode::Full), kId, MakeText("hello"), secrets);
    REQUIRE_FALSE(denied_node.has_value());
    CHECK(denied_node.error() == ResultChunkError::FullSyncDisabled);
    CHECK(ResultChunkErrorCode(denied_node.error()) == "full_result_sync_disabled");

    auto denied_session = ChunkReader::Create(node_on, MakeSession(ResultSyncMode::Preview), kId, MakeText("hello"), secrets);
    REQUIRE_FALSE(denied_session.has_value());
    CHECK(denied_session.error() == ResultChunkError::FullSyncDisabled);

    auto wrong_session = ChunkReader::Create(node_on, MakeSession(ResultSyncMode::Full, 1, "other-session"), kId, MakeText("hello"), secrets);
    REQUIRE_FALSE(wrong_session.has_value());
    CHECK(wrong_session.error() == ResultChunkError::SessionMismatch);

    SavedToolResult binary;
    binary.kind = ResultContentKind::Binary;
    binary.original_bytes = 128;
    auto bin_denied = ChunkReader::Create(node_on, MakeSession(), kId, binary, secrets);
    REQUIRE_FALSE(bin_denied.has_value());
    CHECK(bin_denied.error() == ResultChunkError::ResultNotText);

    SavedToolResult incomplete = MakeText("partial");
    incomplete.capture_complete = false;
    auto inc_denied = ChunkReader::Create(node_on, MakeSession(), kId, incomplete, secrets);
    REQUIRE_FALSE(inc_denied.has_value());
    CHECK(inc_denied.error() == ResultChunkError::ResultIncomplete);
}

TEST_CASE("result chunker: redacts full UTF-8 input before chunking without splitting secrets or codepoints") {
    SecretRedactor secrets;
    const std::string known = "FAKE_SECRET_CROSSING_BOUNDARY_0123456789";
    RegisterSecret(secrets, known);
    const auto node = MakeNode(true);
    const auto session = MakeSession();

    // A + 3-byte CJK + 4-byte emoji + secret spanning chunk boundaries + B.
    const std::string raw = "A\xE4\xB8\xAD\xF0\x9F\x98\x80" + known + "\xE4\xB8\xAD" "B";
    ResultChunkOptions opts;
    opts.chunk_max_bytes = 5;

    auto reader = ChunkReader::Create(node, session, kId, MakeText(raw), secrets, opts);
    REQUIRE(reader.has_value());
    CHECK(reader->redacted() == true);
    CHECK(reader->original_bytes() == raw.size());
    CHECK(reader->total_chunks() >= 2);

    // Determinism check: creating a second reader yields identical transfer metadata.
    auto reader2 = ChunkReader::Create(node, session, kId, MakeText(raw), secrets, opts);
    REQUIRE(reader2.has_value());
    CHECK(reader2->transfer_id() == reader->transfer_id());
    CHECK(reader2->total_sha256() == reader->total_sha256());
    CHECK(reader2->total_chunks() == reader->total_chunks());

    auto reassembler = ChunkReassembler::Create(kId, node.version(), session.version);
    REQUIRE(reassembler.has_value());

    while (reader->has_next()) {
        auto chunk = reader->NextChunk(node, session, secrets);
        REQUIRE(chunk.has_value());
        CHECK(lubancode::platform::IsValidUtf8(chunk->data));
        CHECK(chunk->data.size() <= opts.chunk_max_bytes);
        CHECK(chunk->chunk_sha256 == lubancode::platform::Sha256Hex(chunk->data));
        CHECK(chunk->data.find("FAKE_SECRET") == std::string::npos);

        // Verify JSON wire round-trip.
        auto roundtrip = ResultChunk::FromJson(chunk->ToJson());
        REQUIRE(roundtrip.has_value());
        CHECK(*roundtrip == *chunk);

        auto accepted = reassembler->AcceptChunk(*roundtrip, node, session);
        REQUIRE(accepted.has_value());
    }

    REQUIRE(reassembler->is_complete());
    auto assembled = reassembler->Finalize();
    REQUIRE(assembled.has_value());
    CHECK(assembled->text == "A\xE4\xB8\xAD\xF0\x9F\x98\x80[REDACTED]\xE4\xB8\xAD" "B");
    CHECK(assembled->total_sha256 == lubancode::platform::Sha256Hex(assembled->text));
    CHECK(assembled->redacted == true);
    CHECK(assembled->original_bytes == raw.size());
}

TEST_CASE("result chunker: empty full result transfers cleanly in one chunk") {
    SecretRedactor secrets;
    const auto node = MakeNode(true);
    const auto session = MakeSession();

    auto reader = ChunkReader::Create(node, session, kId, MakeText(""), secrets);
    REQUIRE(reader.has_value());
    CHECK(reader->total_chunks() == 1);
    CHECK(reader->total_bytes() == 0);
    CHECK(reader->total_sha256() == lubancode::platform::Sha256Hex(""));

    auto chunk = reader->NextChunk(node, session, secrets);
    REQUIRE(chunk.has_value());
    CHECK(chunk->data.empty());

    auto reassembler = ChunkReassembler::Create(kId, node.version(), session.version);
    REQUIRE(reassembler.has_value());
    REQUIRE(reassembler->AcceptChunk(*chunk, node, session).has_value());
    auto assembled = reassembler->Finalize();
    REQUIRE(assembled.has_value());
    CHECK(assembled->text.empty());
    CHECK(assembled->total_sha256 == lubancode::platform::Sha256Hex(""));
}

TEST_CASE("result chunker: rejects policy downgrade, new secrets, ordering errors, duplicates, and tampering") {
    SecretRedactor secrets;
    const auto node_on = MakeNode(true, "node-p1");
    const auto node_off = MakeNode(false, "node-p1");
    const auto node_p2 = MakeNode(true, "node-p2");
    const auto session_full = MakeSession(ResultSyncMode::Full, 1);
    const auto session_preview = MakeSession(ResultSyncMode::Preview, 1);

    ResultChunkOptions opts;
    opts.chunk_max_bytes = 8;
    const std::string text = "01234567abcdefgh90123456";
    auto reader = ChunkReader::Create(node_on, session_full, kId, MakeText(text), secrets, opts);
    REQUIRE(reader.has_value());
    REQUIRE(reader->total_chunks() == 3);

    auto c0 = reader->ReadChunk(0, node_on, session_full, secrets);
    auto c1 = reader->ReadChunk(1, node_on, session_full, secrets);
    auto c2 = reader->ReadChunk(2, node_on, session_full, secrets);
    REQUIRE(c0.has_value());
    REQUIRE(c1.has_value());
    REQUIRE(c2.has_value());

    // Reader rejects policy downgrade on subsequent chunk.
    auto reader_downgraded = reader->ReadChunk(1, node_off, session_full, secrets);
    REQUIRE_FALSE(reader_downgraded.has_value());
    CHECK(reader_downgraded.error() == ResultChunkError::FullSyncDisabled);

    auto reader_policy_changed = reader->ReadChunk(1, node_p2, session_full, secrets);
    REQUIRE_FALSE(reader_policy_changed.has_value());
    CHECK(reader_policy_changed.error() == ResultChunkError::PolicyChanged);

    // Newly registered secret blocks subsequent chunk reads.
    SecretRedactor updated_secrets;
    RegisterSecret(updated_secrets, "abcdefgh");
    auto reader_new_secret = reader->ReadChunk(1, node_on, session_full, updated_secrets);
    REQUIRE_FALSE(reader_new_secret.has_value());
    CHECK(reader_new_secret.error() == ResultChunkError::RedactionChanged);

    // Reassembler rejects out-of-order first chunk.
    auto r_order = ChunkReassembler::Create(kId, node_on.version(), session_full.version);
    REQUIRE(r_order.has_value());
    auto first_wrong = r_order->AcceptChunk(*c1, node_on, session_full);
    REQUIRE_FALSE(first_wrong.has_value());
    CHECK(first_wrong.error() == ResultChunkError::OutOfOrder);

    // Accept c0, then test duplicate, out-of-order c2, and policy downgrades on c1.
    REQUIRE(r_order->AcceptChunk(*c0, node_on, session_full).has_value());
    auto dup = r_order->AcceptChunk(*c0, node_on, session_full);
    REQUIRE_FALSE(dup.has_value());
    CHECK(dup.error() == ResultChunkError::DuplicateChunk);

    auto skip = r_order->AcceptChunk(*c2, node_on, session_full);
    REQUIRE_FALSE(skip.has_value());
    CHECK(skip.error() == ResultChunkError::OutOfOrder);

    auto down_node = r_order->AcceptChunk(*c1, node_off, session_full);
    REQUIRE_FALSE(down_node.has_value());
    CHECK(down_node.error() == ResultChunkError::FullSyncDisabled);

    auto down_session = r_order->AcceptChunk(*c1, node_on, session_preview);
    REQUIRE_FALSE(down_session.has_value());
    CHECK(down_session.error() == ResultChunkError::FullSyncDisabled);

    // Incomplete finalize rejected.
    auto incomplete = r_order->Finalize();
    REQUIRE_FALSE(incomplete.has_value());
    CHECK(incomplete.error() == ResultChunkError::IncompleteTransfer);

    // Tampered chunk data fails chunk digest check.
    ResultChunk tampered = *c1;
    tampered.data[0] = 'Z';
    auto bad_digest = r_order->AcceptChunk(tampered, node_on, session_full);
    REQUIRE_FALSE(bad_digest.has_value());
    CHECK(bad_digest.error() == ResultChunkError::DigestMismatch);

    // Consistent chunk digest but wrong overall digest fails Finalize.
    ResultChunk evil = *c1;
    evil.data = "ZZZZZZZZ";
    evil.chunk_sha256 = lubancode::platform::Sha256Hex(evil.data);
    REQUIRE(r_order->AcceptChunk(evil, node_on, session_full).has_value());
    REQUIRE(r_order->AcceptChunk(*c2, node_on, session_full).has_value());
    auto bad_total = r_order->Finalize();
    REQUIRE_FALSE(bad_total.has_value());
    CHECK(bad_total.error() == ResultChunkError::DigestMismatch);
}

TEST_CASE("result chunker: enforces bounded chunk and total size caps") {
    SecretRedactor secrets;
    const auto node = MakeNode(true);
    const auto session = MakeSession();

    ResultChunkOptions tiny_chunk;
    tiny_chunk.chunk_max_bytes = 3;
    auto bad_opts = ChunkReader::Create(node, session, kId, MakeText("abc"), secrets, tiny_chunk);
    REQUIRE_FALSE(bad_opts.has_value());
    CHECK(bad_opts.error() == ResultChunkError::InvalidOptions);

    ResultChunkOptions small_total;
    small_total.chunk_max_bytes = 8;
    small_total.max_total_bytes = 10;
    auto too_big = ChunkReader::Create(node, session, kId, MakeText("0123456789ABCDEF"), secrets, small_total);
    REQUIRE_FALSE(too_big.has_value());
    CHECK(too_big.error() == ResultChunkError::ResultTooLarge);
}
