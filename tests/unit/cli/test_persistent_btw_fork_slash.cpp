// /persistent、/btw、/fork 斜杠命令解析、忙时即席白名单与协作模式枚举单测。

#include <doctest/doctest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "cli/slash_commands.hpp"
#include "runtime/plan_mode.hpp"

using namespace lubancode;

TEST_CASE("CollaborationMode::Persistent: 字符串序列化与反序列化往返") {
    CHECK(runtime::ToString(runtime::CollaborationMode::Default) == "default");
    CHECK(runtime::ToString(runtime::CollaborationMode::Plan) == "plan");
    CHECK(runtime::ToString(runtime::CollaborationMode::Persistent) == "persistent");

    runtime::CollaborationMode parsed = runtime::CollaborationMode::Default;
    CHECK(runtime::ParseCollaborationMode("persistent", parsed));
    CHECK(parsed == runtime::CollaborationMode::Persistent);
    CHECK_FALSE(runtime::ParseCollaborationMode("unknown_mode", parsed));
}

TEST_CASE("ParseSlashCommand: /persistent、/btw、/fork 入主表与二级补全表") {
    CHECK(cli::ParseSlashCommand("/persistent").command == cli::SlashCommand::Persistent);
    CHECK(cli::ParseSlashCommand("/PERSISTENT on").command == cli::SlashCommand::Persistent);
    CHECK(cli::ParseSlashCommand("/btw 你好").command == cli::SlashCommand::Btw);
    CHECK(cli::ParseSlashCommand("/fork --stay").command == cli::SlashCommand::Fork);

    const auto& all = cli::AllSlashCommands();
    const auto has_cmd = [&](const std::string& name) {
        return std::any_of(all.begin(), all.end(), [&](const auto& c) { return c.name == name; });
    };
    CHECK(has_cmd("/persistent"));
    CHECK(has_cmd("/btw"));
    CHECK(has_cmd("/fork"));
}

TEST_CASE("ParsePersistentCommand: toggle/on/off/status/--max-nudges 范围校验") {
    CHECK(cli::ParsePersistentCommand("").action == cli::PersistentCommandAction::Toggle);
    CHECK(cli::ParsePersistentCommand("status").action == cli::PersistentCommandAction::Status);
    CHECK(cli::ParsePersistentCommand("off").action == cli::PersistentCommandAction::Off);

    const auto on_with_max = cli::ParsePersistentCommand("on --max-nudges 6");
    CHECK(on_with_max.action == cli::PersistentCommandAction::On);
    REQUIRE(on_with_max.max_nudges.has_value());
    CHECK(*on_with_max.max_nudges == 6);

    const auto cfg = cli::ParsePersistentCommand("--max-nudges 10");
    CHECK(cfg.action == cli::PersistentCommandAction::Configure);
    REQUIRE(cfg.max_nudges.has_value());
    CHECK(*cfg.max_nudges == 10);

    // 越界(0 或 11)及未知词拒绝。
    CHECK(cli::ParsePersistentCommand("--max-nudges 0").action ==
          cli::PersistentCommandAction::Invalid);
    CHECK(cli::ParsePersistentCommand("--max-nudges 11").action ==
          cli::PersistentCommandAction::Invalid);
    CHECK(cli::ParsePersistentCommand("bogus").action == cli::PersistentCommandAction::Invalid);
}

TEST_CASE("ParseBtwCommand: 提问、cancel 与 -- 逃逸消歧") {
    CHECK(cli::ParseBtwCommand("").action == cli::BtwCommandAction::Invalid);
    CHECK(cli::ParseBtwCommand("   ").action == cli::BtwCommandAction::Invalid);
    CHECK(cli::ParseBtwCommand("--   ").action == cli::BtwCommandAction::Invalid);

    const auto cancel = cli::ParseBtwCommand("cancel");
    CHECK(cancel.action == cli::BtwCommandAction::Cancel);

    const auto ask = cli::ParseBtwCommand("这段正则为什么回溯爆炸?");
    CHECK(ask.action == cli::BtwCommandAction::Ask);
    CHECK(ask.prompt == "这段正则为什么回溯爆炸?");

    // 以 cancel 开头的真实问题经 `--` 消歧。
    const auto escaped = cli::ParseBtwCommand("-- cancel token 在哪里释放?");
    CHECK(escaped.action == cli::BtwCommandAction::Ask);
    CHECK(escaped.dashdash);
    CHECK(escaped.prompt == "cancel token 在哪里释放?");
}

TEST_CASE("ParseForkCommand: 标题、--at 切点、--worktree、--stay 组合解析") {
    const auto plain = cli::ParseForkCommand("");
    CHECK(plain.valid);
    CHECK(plain.title.empty());
    CHECK(plain.cut_turn_spec.empty());
    CHECK_FALSE(plain.use_worktree);
    CHECK_FALSE(plain.stay);

    const auto full = cli::ParseForkCommand("方案B实验 --at turn-3 --worktree --stay");
    CHECK(full.valid);
    CHECK(full.title == "方案B实验");
    CHECK(full.cut_turn_spec == "turn-3");
    CHECK(full.use_worktree);
    CHECK(full.stay);

    const auto rel = cli::ParseForkCommand("--at -2 回退两轮");
    CHECK(rel.valid);
    CHECK(rel.cut_turn_spec == "-2");
    CHECK(rel.title == "回退两轮");

    CHECK_FALSE(cli::ParseForkCommand("--at").valid);
    CHECK_FALSE(cli::ParseForkCommand("--at badspec").valid);
    CHECK_FALSE(cli::ParseForkCommand("--unknown-flag").valid);
}

TEST_CASE("IsBusyImmediateSlashCommand: 仅放行 /btw 与带 --stay 的合法 /fork") {
    CHECK(cli::IsBusyImmediateSlashCommand("/btw 现在改到哪一步了?"));
    CHECK(cli::IsBusyImmediateSlashCommand("  /BTW cancel  "));
    CHECK(cli::IsBusyImmediateSlashCommand("/btw"));  // 空参也即席拦截提示用法,不误排进主轮队列
    CHECK(cli::IsBusyImmediateSlashCommand("/fork 留档分支 --stay"));
    CHECK(cli::IsBusyImmediateSlashCommand("/fork --at -1 --worktree --stay"));

    // 不带 --stay 的 /fork 会切换当前会话,忙时不得即席抢跑。
    CHECK_FALSE(cli::IsBusyImmediateSlashCommand("/fork 方案B"));
    CHECK_FALSE(cli::IsBusyImmediateSlashCommand("/persistent on"));
    CHECK_FALSE(cli::IsBusyImmediateSlashCommand("普通用户排队补充说明"));
}
