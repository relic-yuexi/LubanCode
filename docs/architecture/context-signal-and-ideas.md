# 统一 Context 信号与主动点子收件箱(Idea Inbox)

本文档定义个人助理(PA)演进中「窄腰宽边」的第一份稳定合同，对应源码：

- [context_signal.hpp](../../src/gateway/context_signal.hpp) / [context_signal.cpp](../../src/gateway/context_signal.cpp)
- [idea_inbox.hpp](../../src/gateway/idea_inbox.hpp) / [idea_inbox.cpp](../../src/gateway/idea_inbox.cpp)
- 单元测试：[test_context_signal_and_ideas.cpp](../../tests/unit/gateway/test_context_signal_and_ideas.cpp)

## 一、设计原则：窄腰宽边

内核不为每一个外部 App 编写专用适配器，只守住一条中立的入站信号管道与一条可审计的点子确认流：

```text
Obsidian / 本地文件 / 日历 MCP / 渠道随手记 / 记忆变更 / Webhook
                           |
                           v
           ContextSignal (统一归一化 + 敏感度标签)
                           |
                           v
         ContextSignalStore (signals.jsonl 只追加账)
                           |
        IsAllowedForEgress + BuildSignalDigestForPrompt
                           |
                           v
         IdeaCard (结论前置 + 风险分级 + 渐进式披露提示)
                           |
                           v
          IdeaInboxStore (ideas.jsonl 只追加账 + CAS)
                 /         |         \
              Accept     Snooze     Dismiss
                |
        绑定 AutomationJob 或会话任务
```

## 二、情境隐私边界

`SignalSensitivity` 采用严格全序：`Public < Internal < Private < Secret`。

- 默认等级为 `Internal`，避免未知来源被错误当作公开信息。
- `IsAllowedForEgress(sensitivity, max_allowed)` 作为外发和提示词装配的统一闸门。
- `BuildSignalDigestForPrompt` 只会拼接不超过 `max_sensitivity` 的信号，并执行 UTF-8 安全字节封顶。

## 三、防骚扰与渐进式披露

- `ContextSignalStore::Ingest` 按确定性 `signal_id` 去重；内容未变返回 `Duplicate`，内容变更追加 `Updated`。
- `IdeaInboxStore::Propose` 按 `dedupe_key` 抑制重复提议：只要同键点子处于 `Pending`、`Accepted`、`Snoozed` 或 `Dismissed`，就不会再次打扰用户；仅当旧点子已 `Expired` 时才允许重提。
- 所有用户决策(`Accept`、`Dismiss`、`Snooze`)都要求显式 `expected_revision`（CAS），零值或过期版本返回 `RevisionConflict`。
- `FormatIdeaPreviewCard` 按「前 30% 看懂核心」输出：标题前置、风险提示清晰、附可选 `disclosure_hint` 引导用户低成本补充更多 Context。

## 四、后续接线路径

1. **连接器侧**：本地文件夹监听器、MCP 轮询或 IM 随手记统一调用 `ContextSignalStore::Ingest`。
2. **主动巡检侧**：在 `GatewayAutomationPump` 周期任务或 `HEARTBEAT` 巡检中调用 `ListSince` 与 `BuildSignalDigestForPrompt`，生成候选 `IdeaCard` 写入 `IdeaInboxStore`。
3. **交互侧**：`web/assistant` 与飞书/QQ 渠道暴露 `ListVisible` 与 `Accept`/`Dismiss`/`Snooze` 操作；`Accept` 时把 `proposed_prompt` 投递进 `AutomationStore` 或会话执行器并回填 `accepted_job_id`。
