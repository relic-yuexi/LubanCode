#include <doctest/doctest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "platform/paths.hpp"
#include "remote/ui_stream.hpp"
#include "runtime/secret_resolver.hpp"

namespace {

using namespace lubancode::remote;
using lubancode::runtime::SecretRedactor;
using lubancode::runtime::SecretValue;

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const char* label) {
        static std::atomic<std::uint64_t> counter{0};
        const auto id = ++counter;
        path = std::filesystem::temp_directory_path() /
               (std::string("lubancode_test_ui_stream_") + label + "_" + std::to_string(id));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
        REQUIRE_FALSE(ec);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void RegisterSecret(SecretRedactor& redactor, std::string value) {
    const SecretValue secret(std::move(value));
    redactor.Register(secret);
}

UiStreamOpenOptions MakeOptions(const std::filesystem::path& ledger_path,
                                std::string policy_version = "policy-1",
                                std::uint64_t retained_from = 0) {
    UiStreamOpenOptions opts;
    opts.ledger_path = ledger_path;
    opts.node_id = "node-a";
    opts.session_id = "20261219-120000-ABC123";
    opts.policy_version = std::move(policy_version);
    opts.retained_from_ui_seq = retained_from;
    return opts;
}

}  // namespace

TEST_CASE("ui stream: decoupled source_cursor skips tool facts with zero ui_seq gaps") {
    TempDir tmp("cursor");
    const auto ledger_path = tmp.path / "ui.jsonl";
    SecretRedactor secrets;

    auto opened = UiStreamLedger::Open(MakeOptions(ledger_path), secrets);
    REQUIRE(opened.has_value());
    auto& ledger = *opened;
    const std::string initial_stream = ledger.ui_stream_id();
    CHECK(ledger.generation() == 1);
    CHECK(ledger.last_ui_seq() == 0);
    CHECK(ledger.source_cursor() == 0);

    // Skip 10 internal tool facts without emitting any UI records.
    auto advanced = ledger.AdvanceSourceCursor(10);
    REQUIRE(advanced.has_value());
    CHECK(*advanced == 10);
    CHECK(ledger.last_ui_seq() == 0);

    auto r1 = ledger.Append({
        "src-11",
        11,
        "user_message",
        {{"messageId", "m1"}, {"text", "hello"}},
    }, secrets);
    REQUIRE(r1.has_value());
    CHECK(r1->ui_seq == 1);
    CHECK(r1->source_cursor == 11);
    CHECK(r1->ui_stream_id == initial_stream);

    // Skip 10 more facts between UI records 1 and 2.
    REQUIRE(ledger.AdvanceSourceCursor(21).has_value());
    auto r2 = ledger.Append({
        "src-22",
        22,
        "assistant_message",
        {{"messageId", "m2"}, {"text", "world"}},
    }, secrets);
    REQUIRE(r2.has_value());
    CHECK(r2->ui_seq == 2);
    CHECK(r2->source_cursor == 22);

    // Regressing source_cursor is rejected.
    auto backward = ledger.AdvanceSourceCursor(5);
    REQUIRE_FALSE(backward.has_value());
    CHECK(backward.error() == UiStreamError::InvalidSourceCursor);

    // Restart preserves stream id, source_cursor, and monotonic ui_seq.
    auto reopened = UiStreamLedger::Open(MakeOptions(ledger_path), secrets);
    REQUIRE(reopened.has_value());
    CHECK(reopened->ui_stream_id() == initial_stream);
    CHECK(reopened->source_cursor() == 22);
    CHECK(reopened->last_ui_seq() == 2);
    CHECK(reopened->record_count() == 2);
}

TEST_CASE("ui stream: idempotent source_id deduplication and conflict rejection") {
    TempDir tmp("dedup");
    const auto ledger_path = tmp.path / "ui.jsonl";
    SecretRedactor secrets;

    auto opened = UiStreamLedger::Open(MakeOptions(ledger_path), secrets);
    REQUIRE(opened.has_value());

    const UiStreamAppendInput first{
        "event-42",
        42,
        "tool_card",
        {{"toolCallId", "call-1"}, {"name", "read_file"}, {"status", "completed"}},
    };
    auto r1 = opened->Append(first, secrets);
    REQUIRE(r1.has_value());
    CHECK(r1->ui_seq == 1);

    // Replaying identical source_id + payload returns exact same record.
    auto replay = opened->Append(first, secrets);
    REQUIRE(replay.has_value());
    CHECK(*replay == *r1);
    CHECK(opened->last_ui_seq() == 1);
    CHECK(opened->record_count() == 1);

    // Replaying same source_id with different payload reports conflict.
    UiStreamAppendInput mutated = first;
    mutated.payload["status"] = "failed";
    auto conflict = opened->Append(mutated, secrets);
    REQUIRE_FALSE(conflict.has_value());
    CHECK(conflict.error() == UiStreamError::Conflict);
    CHECK(UiStreamErrorCode(conflict.error()) == "ui_stream_conflict");
}

TEST_CASE("ui stream: allowlist, forbidden keys, and secret redaction before write") {
    TempDir tmp("redact");
    const auto ledger_path = tmp.path / "ui.jsonl";
    SecretRedactor secrets;
    const std::string known = "FAKE_STREAM_SECRET_987654";
    RegisterSecret(secrets, known);

    auto opened = UiStreamLedger::Open(MakeOptions(ledger_path), secrets);
    REQUIRE(opened.has_value());

    auto bad_type = opened->Append({"src-1", 1, "raw_app_server_frame", {{"text", "x"}}}, secrets);
    REQUIRE_FALSE(bad_type.has_value());
    CHECK(bad_type.error() == UiStreamError::InvalidRecordType);

    for (const char* forbidden : {"reasoning", "tool_args", "lineHash", "system_prompt", "env"}) {
        nlohmann::json payload{{"text", "ok"}};
        payload[forbidden] = "must-not-leave-node";
        auto bad = opened->Append({"src-bad", 1, "assistant_message", payload}, secrets);
        REQUIRE_FALSE(bad.has_value());
        CHECK(bad.error() == UiStreamError::InvalidPayload);
    }

    auto sensitive_id = opened->Append({known, 1, "assistant_message", {{"text", "ok"}}}, secrets);
    REQUIRE_FALSE(sensitive_id.has_value());
    CHECK(sensitive_id.error() == UiStreamError::SensitiveIdentity);

    auto appended = opened->Append({
        "src-secret",
        2,
        "assistant_message",
        {{"text", "before " + known + " sk-FAKEabcdefghijklmnopqrst after"}},
    }, secrets);
    REQUIRE(appended.has_value());
    const std::string persisted_text = appended->payload["text"].get<std::string>();
    CHECK(persisted_text.find(known) == std::string::npos);
    CHECK(persisted_text.find("sk-FAKE") == std::string::npos);

    // Confirm raw secret never hit the backing JSONL file either.
    std::ifstream in(lubancode::platform::FileIoPath(ledger_path), std::ios::binary);
    const std::string raw_file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(raw_file.find(known) == std::string::npos);
    CHECK(raw_file.find("sk-FAKE") == std::string::npos);
}

TEST_CASE("ui stream: StartNewGeneration preserves prior ui_seq and supports ListAfter queries") {
    TempDir tmp("generation");
    const auto ledger_path = tmp.path / "ui.jsonl";
    SecretRedactor secrets;

    auto opened = UiStreamLedger::Open(MakeOptions(ledger_path, "policy-1"), secrets);
    REQUIRE(opened.has_value());
    const std::string gen1_id = opened->ui_stream_id();

    auto r1 = opened->Append({"s1", 1, "user_message", {{"text", "one"}}}, secrets);
    auto r2 = opened->Append({"s2", 2, "assistant_message", {{"text", "two"}}}, secrets);
    REQUIRE(r1.has_value());
    REQUIRE(r2.has_value());

    auto gen2 = opened->StartNewGeneration("policy-2", secrets);
    REQUIRE(gen2.has_value());
    CHECK(gen2->generation == 2);
    CHECK(gen2->previous_ui_stream_id == gen1_id);
    CHECK(gen2->start_after_ui_seq == 2);
    CHECK(gen2->ui_stream_id != gen1_id);
    CHECK(gen2->policy_version == "policy-2");

    auto r3 = opened->Append({"s3", 3, "assistant_message", {{"text", "three"}}}, secrets);
    REQUIRE(r3.has_value());
    CHECK(r3->ui_seq == 3);
    CHECK(r3->ui_stream_id == gen2->ui_stream_id);
    CHECK(r3->policy_version == "policy-2");

    // Pagination across the whole ledger.
    const auto page1 = opened->ListAfter(0, 2);
    REQUIRE(page1.records.size() == 2);
    CHECK(page1.records[0].ui_seq == 1);
    CHECK(page1.records[1].ui_seq == 2);
    CHECK(page1.has_more == true);
    CHECK(page1.history_gap == false);

    const auto page2 = opened->ListAfter(2, 2);
    REQUIRE(page2.records.size() == 1);
    CHECK(page2.records[0].ui_seq == 3);
    CHECK(page2.records[0].ui_stream_id == gen2->ui_stream_id);
    CHECK(page2.has_more == false);

    // Original generation records remain untouched and queryable by stream id.
    auto old_stream_page = opened->ListAfterForStream(gen1_id, 0, 10);
    REQUIRE(old_stream_page.has_value());
    REQUIRE(old_stream_page->records.size() == 2);
    CHECK(old_stream_page->records[0].ui_seq == 1);
    CHECK(old_stream_page->records[1].ui_seq == 2);
    CHECK(old_stream_page->policy_version == "policy-1");

    auto missing = opened->ListAfterForStream("uis-nonexistent-g9", 0, 10);
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error() == UiStreamError::UnknownStream);

    // Reopen preserves both generations and active policy_version.
    auto reopened = UiStreamLedger::Open(MakeOptions(ledger_path, "policy-1"), secrets);
    REQUIRE(reopened.has_value());
    CHECK(reopened->generation() == 2);
    CHECK(reopened->ui_stream_id() == gen2->ui_stream_id);
    CHECK(reopened->policy_version() == "policy-2");
    CHECK(reopened->last_ui_seq() == 3);
    CHECK(reopened->generations().size() == 2);

    // Retention floor flags history_gap honestly.
    auto gapped = UiStreamLedger::Open(MakeOptions(ledger_path, "policy-1", 3), secrets);
    REQUIRE(gapped.has_value());
    const auto gap_page = gapped->ListAfter(0, 10);
    CHECK(gap_page.history_gap == true);
    CHECK(gap_page.earliest_available_ui_seq == 3);
}

TEST_CASE("ui stream: detects truncated and corrupted JSONL tails on reopen") {
    TempDir tmp("corrupt_tail");
    const auto ledger_path = tmp.path / "ui.jsonl";
    SecretRedactor secrets;

    {
        auto opened = UiStreamLedger::Open(MakeOptions(ledger_path), secrets);
        REQUIRE(opened.has_value());
        REQUIRE(opened->Append({"s1", 1, "user_message", {{"text", "ok"}}}, secrets).has_value());
    }

    // Append a partial truncated tail without newline.
    {
        std::ofstream out(lubancode::platform::FileIoPath(ledger_path),
                          std::ios::app | std::ios::binary);
        out << "{\"schema\":\"lubancore.ui-stream.jsonl.v1\",\"body\":";
    }
    auto truncated = UiStreamLedger::Open(MakeOptions(ledger_path), secrets);
    REQUIRE_FALSE(truncated.has_value());
    CHECK(truncated.error() == UiStreamError::CorruptedTail);
    CHECK(UiStreamErrorCode(truncated.error()) == "ui_stream_corrupted_tail");

    // Corrupted final line WITH trailing newline (digest mismatch).
    TempDir tmp2("corrupt_digest");
    const auto ledger_path2 = tmp2.path / "ui.jsonl";
    {
        auto opened = UiStreamLedger::Open(MakeOptions(ledger_path2), secrets);
        REQUIRE(opened.has_value());
        REQUIRE(opened->Append({"s1", 1, "user_message", {{"text", "ok"}}}, secrets).has_value());
    }
    {
        std::ofstream out(lubancode::platform::FileIoPath(ledger_path2),
                          std::ios::app | std::ios::binary);
        out << "{\"schema\":\"lubancore.ui-stream.jsonl.v1\",\"body\":{\"kind\":\"cursor\",\"nodeId\":\"node-a\",\"sessionId\":\"20261219-120000-ABC123\",\"sourceCursor\":99},\"sha256\":\"0000000000000000000000000000000000000000000000000000000000000000\"}\n";
    }
    auto bad_digest = UiStreamLedger::Open(MakeOptions(ledger_path2), secrets);
    REQUIRE_FALSE(bad_digest.has_value());
    CHECK(bad_digest.error() == UiStreamError::CorruptedTail);
}
