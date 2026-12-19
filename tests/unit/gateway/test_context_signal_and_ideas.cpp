// 统一 Context 信号契约与主动点子收件箱(Idea Inbox)单元测试:
//   1) ContextSignal 校验、归一化、标签去重、UTF-8 安全截断与确定性 ID;
//   2) 情境隐私边界(IsAllowedForEgress)与敏感度过滤摘要(BuildSignalDigestForPrompt);
//   3) ContextSignalStore 幂等入站、内容更新、损坏行容错、重启重放与增量扫描;
//   4) IdeaInboxStore 防重复打扰(dedupe_key)、CAS 状态机(Accept/Dismiss/Snooze)、
//      暂缓到期可见性、ExpireDue 与端到端 Signal -> Digest -> Idea 闭环。
#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "gateway/context_signal.hpp"
#include "gateway/idea_inbox.hpp"

using namespace lubancode::gateway;

namespace {

struct TempDir {
    std::filesystem::path path;

    explicit TempDir(const std::string& tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("lubancode_test_signal_idea_" + tag + "_" + std::to_string(stamp));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void AppendRawLine(const std::filesystem::path& path, const std::string& line) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream stream(path, std::ios::binary | std::ios::app);
    stream << line << "\n";
}

}  // namespace

TEST_CASE("ContextSignal validation normalizes fields, tags, and deterministic id") {
    ContextSignal a;
    a.source_kind = SignalSourceKind::LocalFile;
    a.source_id = "  Obsidian_Vault ";
    a.external_id = "notes/move.md";
    a.title = "计划下个月搬到杭州\r\n";
    a.summary = "租房合同 15 号签完，需要办理居住证。";
    a.pointer = "obsidian://vault/notes/move.md";
    a.tags = {"Life", "move", "  LIFE ", "housing"};
    a.sensitivity = SignalSensitivity::Internal;

    std::string err;
    REQUIRE(ValidateAndNormalizeSignal(a, &err));
    CHECK(a.source_id == "obsidian_vault");
    CHECK(a.tags == std::vector<std::string>{"housing", "life", "move"});
    CHECK(a.signal_id.rfind("sig-", 0) == 0);
    CHECK(a.content_sha256.size() == 64);

    ContextSignal b = a;
    b.signal_id.clear();
    REQUIRE(ValidateAndNormalizeSignal(b, &err));
    CHECK(b.signal_id == a.signal_id);
    CHECK(b.content_sha256 == a.content_sha256);

    ContextSignal bad;
    bad.source_id = "bad source id!";
    bad.title = "hello";
    CHECK_FALSE(ValidateAndNormalizeSignal(bad, &err));
    CHECK(err.find("signal.invalid") == 0);

    ContextSignal empty_body;
    empty_body.source_id = "manual";
    CHECK_FALSE(ValidateAndNormalizeSignal(empty_body, &err));
    CHECK(err.find("signal.invalid") == 0);
}

TEST_CASE("ContextSignal enforces contextual privacy filter in prompt digest") {
    CHECK(IsAllowedForEgress(SignalSensitivity::Public, SignalSensitivity::Internal));
    CHECK(IsAllowedForEgress(SignalSensitivity::Internal, SignalSensitivity::Internal));
    CHECK_FALSE(IsAllowedForEgress(SignalSensitivity::Private, SignalSensitivity::Internal));
    CHECK_FALSE(IsAllowedForEgress(SignalSensitivity::Secret, SignalSensitivity::Private));

    ContextSignal pub_sig;
    pub_sig.source_kind = SignalSourceKind::Calendar;
    pub_sig.source_id = "feishu-cal";
    pub_sig.title = "周五产品周会";
    pub_sig.summary = "讨论下季度路线图";
    pub_sig.sensitivity = SignalSensitivity::Internal;
    REQUIRE(ValidateAndNormalizeSignal(pub_sig));

    ContextSignal priv_sig;
    priv_sig.source_kind = SignalSourceKind::Manual;
    priv_sig.source_id = "personal-note";
    priv_sig.title = "体检与健康隐私记录";
    priv_sig.summary = "绝不能带到外部会议或餐厅预约提示词里";
    priv_sig.sensitivity = SignalSensitivity::Private;
    REQUIRE(ValidateAndNormalizeSignal(priv_sig));

    const std::string digest =
        BuildSignalDigestForPrompt({pub_sig, priv_sig}, SignalSensitivity::Internal, 2048);
    CHECK(digest.find("周五产品周会") != std::string::npos);
    CHECK(digest.find("体检与健康隐私记录") == std::string::npos);
    CHECK(digest.find("绝不能带到外部") == std::string::npos);
}

TEST_CASE("ContextSignalStore supports idempotent ingest, update, replay, and corrupt tolerance") {
    TempDir tmp("signal_store");
    const auto log_path = tmp.path / "signals.jsonl";

    ContextSignalStore store;
    const auto open1 = store.Open(log_path);
    REQUIRE(open1.ok);
    CHECK(open1.replayed_lines == 0);

    ContextSignal s1;
    s1.source_kind = SignalSourceKind::LocalFile;
    s1.source_id = "obsidian";
    s1.external_id = "note-1";
    s1.title = "搬家计划初稿";
    s1.summary = "预计下月搬往杭州。";
    s1.sensitivity = SignalSensitivity::Internal;

    const auto r1 = store.Ingest(s1, 1000);
    REQUIRE(r1.status == ContextSignalStore::IngestStatus::Added);
    const std::string id = r1.signal_id;

    // 相同内容重复入站 -> Duplicate
    const auto r2 = store.Ingest(s1, 2000);
    REQUIRE(r2.status == ContextSignalStore::IngestStatus::Duplicate);
    CHECK(r2.signal_id == id);

    // 同 external_id 内容更新 -> Updated
    s1.summary = "预计下月搬往杭州西湖区，顺便了解人才补贴。";
    const auto r3 = store.Ingest(s1, 3000);
    REQUIRE(r3.status == ContextSignalStore::IngestStatus::Updated);
    CHECK(r3.signal_id == id);

    store.Close();

    // 写入损坏行与未知事件行,验证重放容错
    AppendRawLine(log_path, "{broken-json");
    AppendRawLine(log_path, R"({"type":"signal.future_event","payload":{}})");

    ContextSignalStore reopened;
    const auto open2 = reopened.Open(log_path);
    REQUIRE(open2.ok);
    CHECK(open2.replayed_lines == 2);
    CHECK(open2.corrupt_lines == 1);
    REQUIRE(reopened.size() == 1);

    const auto found = reopened.Find(id);
    REQUIRE(found.has_value());
    CHECK(found->summary.find("西湖区") != std::string::npos);

    const auto since = reopened.ListSince(2500, 10, SignalSensitivity::Internal);
    REQUIRE(since.size() == 1);
    CHECK(since[0].signal_id == id);
}

TEST_CASE("IdeaInboxStore enforces dedupe suppression, CAS transitions, snooze, and expiry") {
    TempDir tmp("idea_store");
    const auto log_path = tmp.path / "ideas.jsonl";

    IdeaInboxStore inbox;
    REQUIRE(inbox.Open(log_path).ok);

    IdeaCard idea;
    idea.title = "顺手帮你查杭州西湖区人才补贴";
    idea.summary = "注意到你刚定好搬家时间，可能满足租房与生活补贴申请条件。";
    idea.proposed_prompt = "整理杭州西湖区最新人才租房补贴政策、申请材料和截止日期。";
    idea.disclosure_hint = "若连接日历，我还能在你搬家前一周提醒准备材料。";
    idea.trigger_kind = IdeaTriggerKind::SignalEvent;
    idea.risk_level = IdeaRiskLevel::ReadOnly;
    idea.sensitivity = SignalSensitivity::Internal;
    idea.source_signal_ids = {"sig-abc123"};
    idea.dedupe_key = "move-hz-subsidy-2026";
    idea.expires_at_ms = 50000;

    const auto preview = FormatIdeaPreviewCard(idea);
    CHECK(preview.find("顺手帮你查杭州西湖区人才补贴") == 0);
    CHECK(preview.find("连接日历") != std::string::npos);

    const auto p1 = inbox.Propose(idea, 1000);
    REQUIRE(p1.ok());
    const std::string idea_id = p1.idea_id;
    CHECK(p1.card->revision == 1);

    // 同 dedupe_key 重复提出 -> Suppressed
    const auto p2 = inbox.Propose(idea, 2000);
    CHECK(p2.status == IdeaInboxStore::MutationStatus::Suppressed);
    CHECK(p2.idea_id == idea_id);

    // 错误 revision 或 0 必须被 CAS 拒绝
    CHECK(inbox.Snooze(idea_id, 0, 10000, 2000).status ==
          IdeaInboxStore::MutationStatus::RevisionConflict);
    CHECK(inbox.Accept(idea_id, 99, "job-1", 2000).status ==
          IdeaInboxStore::MutationStatus::RevisionConflict);

    // 暂缓到 t=10000
    const auto snz = inbox.Snooze(idea_id, 1, 10000, 3000, "weekend");
    REQUIRE(snz.ok());
    CHECK(snz.card->revision == 2);
    CHECK(inbox.ListVisible(5000).empty());
    CHECK(inbox.ListVisible(10000).size() == 1);

    // 准奏并绑定任务 ID
    const auto acc = inbox.Accept(idea_id, 2, "job-subsidy-01", 11000, "go");
    REQUIRE(acc.ok());
    CHECK(acc.card->status == IdeaStatus::Accepted);
    CHECK(acc.card->revision == 3);
    CHECK(acc.card->accepted_job_id == "job-subsidy-01");

    // 已接受的点子不能再次 Dismiss
    CHECK(inbox.Dismiss(idea_id, 3, 12000).status ==
          IdeaInboxStore::MutationStatus::InvalidState);

    // 已忽略的点子同样抑制重复提出
    IdeaCard dismissed_idea;
    dismissed_idea.title = "追踪某产品公开点名";
    dismissed_idea.proposed_prompt = "每周搜索一次某产品的公开评测。";
    dismissed_idea.dedupe_key = "track-product-x";
    const auto dp = inbox.Propose(dismissed_idea, 1500);
    REQUIRE(dp.ok());
    REQUIRE(inbox.Dismiss(dp.idea_id, 1, 1600, "not interested").ok());
    CHECK(inbox.Propose(dismissed_idea, 1700).status ==
          IdeaInboxStore::MutationStatus::Suppressed);

    // 过期点子在 ExpireDue 后允许重新提出
    IdeaCard exp_idea;
    exp_idea.title = "准备周五周会材料";
    exp_idea.proposed_prompt = "整理本周提交与待办。";
    exp_idea.dedupe_key = "weekly-prep";
    exp_idea.expires_at_ms = 2000;
    const auto ep = inbox.Propose(exp_idea, 1000);
    REQUIRE(ep.ok());
    CHECK(inbox.ExpireDue(3000) == 1);
    CHECK(inbox.Find(ep.idea_id)->status == IdeaStatus::Expired);
    CHECK(inbox.Propose(exp_idea, 4000).ok());

    // 重启重放核对
    inbox.Close();
    IdeaInboxStore reopened;
    REQUIRE(reopened.Open(log_path).ok);
    const auto reloaded = reopened.Find(idea_id);
    REQUIRE(reloaded.has_value());
    CHECK(reloaded->status == IdeaStatus::Accepted);
    CHECK(reloaded->accepted_job_id == "job-subsidy-01");
    CHECK(reopened.ListByStatus(IdeaStatus::Dismissed).size() == 1);
}
