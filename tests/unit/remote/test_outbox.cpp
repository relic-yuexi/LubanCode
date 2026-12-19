#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include "platform/paths.hpp"
#include "remote/outbox.hpp"

namespace {

using namespace lubancode::remote;

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const char* name) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               lubancode::platform::Utf8ToPath(std::string("lubancode_") + name + "_" +
                                               std::to_string(stamp));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

}  // namespace

TEST_CASE("outbox: idempotency returns original receipt and payload mismatch conflicts") {
    TempDir dir("outbox_idem");
    const auto journal = dir.path / "outbox.jsonl";

    auto box = PersistentOutbox::Open(journal, 1000);
    REQUIRE(box.has_value());

    const auto cmd1 =
        BuildOutboxCommand("cmd-1", "node-a", "sess-1", "worker.open", {{"mode", "preview"}});
    REQUIRE(cmd1.has_value());

    const auto first = box->Enqueue(*cmd1, 1, 1001);
    REQUIRE(first.has_value());
    CHECK(first->state == CommandState::Pending);
    CHECK_FALSE(first->deduplicated);
    CHECK(first->connection_epoch == 1);

    // Same key, same canonical payload (even with different input JSON key order).
    const auto cmd1_dup = BuildOutboxCommand("cmd-1", "node-a", "sess-1", "worker.open",
                                             nlohmann::json::parse(R"({"mode":"preview"})"));
    REQUIRE(cmd1_dup.has_value());
    const auto second = box->Enqueue(*cmd1_dup, 1, 1002);
    REQUIRE(second.has_value());
    CHECK(second->deduplicated);
    CHECK(second->seq == first->seq);
    CHECK(second->state == CommandState::Pending);

    // Same key, different payload => Conflicted, original entry stays Pending.
    const auto cmd1_conflict =
        BuildOutboxCommand("cmd-1", "node-a", "sess-1", "worker.open", {{"mode", "full"}});
    REQUIRE(cmd1_conflict.has_value());
    const auto conflict_receipt = box->Enqueue(*cmd1_conflict, 1, 1003);
    REQUIRE(conflict_receipt.has_value());
    CHECK(conflict_receipt->state == CommandState::Conflicted);
    CHECK_FALSE(conflict_receipt->deduplicated);

    const auto preserved = box->Get("cmd-1");
    REQUIRE(preserved.has_value());
    CHECK(preserved->state == CommandState::Pending);
    CHECK(preserved->payload_sha256 == cmd1->payload_sha256);
}

TEST_CASE("outbox: stale connection epoch fencing and reconnect reconciliation") {
    TempDir dir("outbox_epoch");
    const auto journal = dir.path / "outbox.jsonl";

    auto box = PersistentOutbox::Open(journal, 1000);
    REQUIRE(box.has_value());

    const auto c_pending =
        BuildOutboxCommand("cmd-pending", "node-a", "s1", "session.open", {{"a", 1}});
    const auto c_inflight =
        BuildOutboxCommand("cmd-inflight", "node-a", "s1", "session.send", {{"b", 2}});
    const auto c_done =
        BuildOutboxCommand("cmd-done", "node-a", "s1", "session.stop", {{"c", 3}});
    REQUIRE(c_pending.has_value());
    REQUIRE(c_inflight.has_value());
    REQUIRE(c_done.has_value());

    REQUIRE(box->Enqueue(*c_pending, 2, 1010).has_value());
    REQUIRE(box->Enqueue(*c_inflight, 2, 1011).has_value());
    REQUIRE(box->MarkDispatched("cmd-inflight", 2, 1012).has_value());
    REQUIRE(box->ApplyAck("cmd-inflight", CommandState::Accepted, 2, "accepted", 1013).has_value());
    REQUIRE(box->Enqueue(*c_done, 2, 1014).has_value());
    REQUIRE(box->MarkDispatched("cmd-done", 2, 1015).has_value());
    REQUIRE(box->ApplyAck("cmd-done", CommandState::Completed, 2, "ok", 1016).has_value());

    // Older epoch (1 < 2) rejected.
    const auto c_stale = BuildOutboxCommand("cmd-stale", "node-a", "s1", "op", {{"x", 0}});
    REQUIRE(c_stale.has_value());
    CHECK(box->Enqueue(*c_stale, 1, 1020).error() == OutboxError::StaleConnectionEpoch);
    CHECK(box->MarkDispatched("cmd-pending", 1, 1020).error() == OutboxError::StaleConnectionEpoch);
    CHECK(box->ApplyAck("cmd-inflight", CommandState::Completed, 1, "ok", 1020).error() ==
          OutboxError::StaleConnectionEpoch);

    // Reconnect advances epoch to 3: in-flight becomes NeedsVerification,
    // never-dispatched stays Pending, Completed stays Completed.
    const auto summary = box->BeginReconnect(3, 2000);
    REQUIRE(summary.has_value());
    CHECK(summary->new_epoch == 3);
    CHECK(summary->unchanged_terminal_count == 1);
    REQUIRE(summary->pending_ids.size() == 1);
    CHECK(summary->pending_ids[0] == "cmd-pending");
    REQUIRE(summary->needs_verification_ids.size() == 1);
    CHECK(summary->needs_verification_ids[0] == "cmd-inflight");

    // NeedsVerification must NOT be auto-replayed.
    CHECK(box->MarkDispatched("cmd-inflight", 3, 2001).error() == OutboxError::NeedsVerification);
    // Explicit reconciliation to Completed is allowed.
    const auto reconciled =
        box->ApplyAck("cmd-inflight", CommandState::Completed, 3, "verified_done", 2002);
    REQUIRE(reconciled.has_value());
    CHECK(reconciled->state == CommandState::Completed);

    // Terminal state cannot regress.
    CHECK(box->ApplyAck("cmd-done", CommandState::Cancelled, 3, "late", 2003).error() ==
          OutboxError::InvalidTransition);
}

TEST_CASE("outbox: crash recovery marks dispatched-without-terminal as NeedsVerification") {
    TempDir dir("outbox_recover");
    const auto journal = dir.path / "outbox.jsonl";

    {
        auto box = PersistentOutbox::Open(journal, 1000);
        REQUIRE(box.has_value());
        const auto unsent = BuildOutboxCommand("cmd-unsent", "node-a", "s1", "op", {{"k", 1}});
        const auto sent = BuildOutboxCommand("cmd-sent", "node-a", "s1", "op", {{"k", 2}});
        const auto done = BuildOutboxCommand("cmd-done", "node-a", "s1", "op", {{"k", 3}});
        REQUIRE(unsent.has_value());
        REQUIRE(sent.has_value());
        REQUIRE(done.has_value());

        REQUIRE(box->Enqueue(*unsent, 1, 1001).has_value());
        REQUIRE(box->Enqueue(*sent, 1, 1002).has_value());
        REQUIRE(box->MarkDispatched("cmd-sent", 1, 1003).has_value());
        REQUIRE(box->Enqueue(*done, 1, 1004).has_value());
        REQUIRE(box->MarkDispatched("cmd-done", 1, 1005).has_value());
        REQUIRE(box->ApplyAck("cmd-done", CommandState::Completed, 1, "ok", 1006).has_value());
        REQUIRE(box->Close().has_value());
    }

    auto reopened = PersistentOutbox::Open(journal, 5000);
    REQUIRE(reopened.has_value());
    CHECK(reopened->current_epoch() == 1);

    const auto unsent = reopened->Get("cmd-unsent");
    REQUIRE(unsent.has_value());
    CHECK(unsent->state == CommandState::Pending);
    CHECK_FALSE(unsent->dispatched);

    const auto sent = reopened->Get("cmd-sent");
    REQUIRE(sent.has_value());
    CHECK(sent->state == CommandState::NeedsVerification);
    CHECK(reopened->MarkDispatched("cmd-sent", 1, 5001).error() == OutboxError::NeedsVerification);

    const auto done = reopened->Get("cmd-done");
    REQUIRE(done.has_value());
    CHECK(done->state == CommandState::Completed);

    // Truncated trailing journal line is rejected loudly as CorruptJournal.
    REQUIRE(reopened->Close().has_value());
    {
        std::ofstream corrupt(journal, std::ios::binary | std::ios::app);
        corrupt << "{\"schema\":\"lubancore.remote.outbox.v1\"";  // missing newline
    }
    const auto failed = PersistentOutbox::Open(journal, 6000);
    REQUIRE_FALSE(failed.has_value());
    CHECK(failed.error() == OutboxError::CorruptJournal);
}
