# 数字生命伴侣（Companion Mode）

[文档首页](../README.md) · [架构总览](README.md) · [认知、情感与记忆演进设计](companion-cognitive-affective-design.md) · [多项目 Studio 与 Tauri v2](multi-project-studio-tauri.md) · [Context 信号与 Idea Inbox](context-signal-and-ideas.md)

Companion Mode 在 LubanCode 既有的 `app_server` 与 Studio 桌面宿主之上，提供一个**专一、持久、可自主学习与拥有生活节律**的数字生命伴侣空间。开发模式（Dev Mode）与伴侣模式（Companion Mode）在工作区、工具面、人格提示词与记忆账本上严格隔离。

## 1. 产品范围与设计原则

- **专一伴侣交互**：Studio 界面面向单一专属伴侣（默认 `id = "default"`），不引入多角色花名册噪音；底层存储仍采用 `<state_root>/companions/<id>/` 目录结构，保留扩展空间。
- **可选独立轻量后台模型**：支持为记忆蒸馏、章节研读、日记撰述与生活节律单独指定 Provider / Model（并受 `dailyBackgroundCallLimit` 约束）；未配置或不可用时自动回退至主模型。
- **严格隔离开发模式**：伴侣会话使用独立的 `workspace/` 目录与空 `ToolRegistry`（无文件写入或命令执行工具），并从开发模式的 `workspace/list` 与会话列表过滤。
- **分期演进**：已完成 Phase 1 + Phase 2 核心底座（灵魂/三观、四层记忆与日记、主动研读书架、Life Loop 与 Studio 伴侣视图）、Phase 2.5–2.7（认知情感、卡片盒记忆、中英受控词表、关系阶段与记忆只读工具）以及 Phase 3（内置 2D 动态立绘、自定义 2D/差分目录、Live2D 模型描述桥接、Tauri v2 无边框置顶桌宠悬浮窗与浏览器/OpenAI 兼容 TTS/ASR 语音）。

## 2. 目录布局

```text
<state_root>/companions/<id>/
  persona.json                    # 身份、节奏、静音时段、主动打招呼预算、后台模型与 avatar/voice/pet 配置
  soul.md                         # 人格特质、口吻、边界与相处方式
  worldview.md                    # 三观、价值取向、思考视角
  memories/
    user_profile.md               # 关于用户的长期偏好与背景
    episodes.jsonl                # 情景记忆/承诺/偏好/感悟（支持置顶、重要性与标签）
    milestones.json               # 重要纪念日与共同里程碑
  diary/
    YYYY-MM-DD.md                 # 每日日记（支持手动/自动生成与 Markdown 查阅）
  library/
    index.json                    # 研读书架索引与章节进度
    sources/<doc_id>/
      toc.json                    # 章节目录
      chapters/ch-NNN.txt         # 按 UTF-8 安全切分后的章节原文
    notes/<doc_id>/
      facts.md                    # 客观知识笔记
      reflections.md              # 经过三观过滤后的主观感悟
      summary.md                  # 读完后的全篇总结
  life/
    state.json                    # 当前情绪、表情标签、正在做的事、内心独白与每日配额计数
    timeline.jsonl                # 生活轨迹时间线（学习/记忆/日记/日常/主动问候）
  workspace/                      # 伴侣专属 thread cwd（与代码工作区物理隔离）
```

## 3. 前缀缓存友好的提示词注入与隔离

1. **会话装配隔离**：`assistant_host.cpp` 的 `assembly_factory` 在检测到 `cwd_utf8` 等于伴侣 `workspace/` 目录时，注入空 `ToolRegistry`（开启 `memoryToolsEnabled` 时仅挂载只读记忆检索工具 `memory_grep` / `memory_open`）与 `BuildBaseSystemPrompt()`（由 `persona.json`、`soul.md`、`worldview.md` 生成）。
2. **System Prompt 低频刷新**：通过 `app_server::ServerOptions::before_turn_hook`，仅当 `persona.revision` 变化时才调用 `Agent::SetSystemPrompt(...)`，避免普通聊天回合破坏前缀缓存。
3. **动态上下文按轮追加**：每轮通过 `Agent::SetTurnContext(...)` 注入有界（`<= 6 KiB` UTF-8 安全）的动态上下文，包括本地时间、当前生活状态、`user_profile.md`、里程碑、最新日记摘录、Top-K 相关情景记忆与 Top-K 研读笔记。
4. **回合后非阻塞蒸馏**：`app_server::ServerOptions::after_turn_hook` 在 `turn/completed` 发布后触发，更新 `lastUserInteractionMs` 并将蒸馏任务投递至 `AssistantCompanionFace` 后台线程，不阻塞前端流式体验。

## 4. 可选独立后台模型解析

`ResolveBackgroundConfig(primary_config, background_model)` 解析规则：

- `enabled == false` 或未指定覆盖项：直接沿用主模型 `primary_config`。
- `enabled == true` 且指定了 `provider`：在 `primary_config.providers` 中查找并调用 `config::ApplyProviderToRuntimeConfig(...)` 载入完整连接与协议字段。
- 指定了 `model`：覆盖 `bg_cfg.model`。
- 若解析后缺少 `base_url` 或 `model`：回退至主模型配置，确保后台管线不因悬空配置崩溃。
- 所有后台采样均经过 `agent::SampleModel`（`disable_thinking = true`、45 秒超时、受 `dailyBackgroundCallLimit` 保护，跨本地自然日自动清零）。

## 5. 主动研读书架（三阶段管线）

1. **Ingest（入库）**：支持本地文本文件、目录扫描（深度 `<= 4`、最多 60 个文本文件、跳过 `.git`/`node_modules`/`build`/`target`/`dist`、拒绝前 4 KiB 含 NUL 的二进制文件）、粘贴文本以及 URL 抓取（HTML 去标签与标题提取）。通过 SHA-256 去重并按 UTF-8 字符边界切分章节（约 4000 字节/章）。
2. **Digest（研读）**：逐章调用后台模型（带当前 `soul.md` 与 `worldview.md`），同时沉淀客观笔记（`facts.md`）与主观感悟（`reflections.md`）；读完全部章节后生成全篇总结（`summary.md`），并推送 `companion/study/progress`。
3. **Recall（召回）**：对话前使用 CJK 二元组与 ASCII 词元相关性打分，按字节上限选取最相关的研读笔记片段注入 `TurnContext`，让伴侣自然引用读过的内容与自己的看法。

## 6. Life Loop（生活节律与主动问候）

后台线程按 `lifeTickMinutes` 周期推进（亦可经 `companion/life/tick` 手动触发）：

1. 本地日期变更时重置 `dailyBackgroundCalls` 与 `dailyProactiveCount`。
2. 推进当前状态（`mood`、`expressionTag`、`currentActivity`、`innerThought`）；未配置模型或超出预算时回退至确定性昼夜节律 `ComputeFallbackLifeBeat`。
3. 若处于安静时段之外且书架存在未读完书籍，自动推进 1 章研读。
4. 晚间 21:00 后若当日未写日记，自动撰述 `diary/YYYY-MM-DD.md`。
5. 主动问候受三重护栏控制：安静时段（支持跨午夜如 `23:00-08:00`）、冷却间隔（`proactiveCooldownMinutes`）与每日上限（`proactiveDailyLimit`）。触发后写入 `timeline.jsonl` 并推送 `companion/proactive`，桌面端同步弹出系统通知。

## 7. RPC 方法与推送事件

### JSON-RPC 方法

| 分组 | 方法 | 说明 |
| --- | --- | --- |
| 档案 | `companion/get` / `companion/update` / `companion/ensure_thread` | 读取/更新人设、三观、节律、后台模型、形象与语音配置；校验并复用伴侣专属 thread |
| 记忆 | `companion/memory/{list,upsert,delete}` | 情景记忆检索与维护 |
| 卡片盒 | `companion/card/{list,read,upsert,delete,search}` | 纯文本记忆卡片盒（原始材料、当时思考、双语关键词与 1 跳关联扩散检索） |
| 词表 | `companion/lexicon/{list,upsert,delete,maintain,rollback}` | 中英双语受控词表增删查、维护与版本回滚 |
| 关系 | `companion/relationship/{get,update}` | 关系阶段、信任度、共同约定与边界上限 |
| 画像 | `companion/profile/update` | 更新 `user_profile.md` |
| 里程碑 | `companion/milestone/{upsert,delete}` | 共同里程碑维护 |
| 日记 | `companion/diary/{list,read,generate}` | 列表、阅读（校验 `YYYY-MM-DD` 防越界）、生成 |
| 书架 | `companion/study/{add,list,read,step,remove}` | 入库、进度列表、阅读笔记、推进一章、移除 |
| 生活 | `companion/life/{state,tick,timeline}` | 查询状态、手动推进一拍、查看轨迹 |
| 语音 | `companion/voice/{speak,transcribe}` | OpenAI 兼容 TTS（`<= 4 MiB`）与 Whisper 兼容 ASR（`<= 10 MiB`）代理 |

### 推送事件（经 `AssistantEventHub`）

- `companion/state`：档案或生活状态变更。
- `companion/memory/updated`：记忆/画像/里程碑更新。
- `companion/diary/updated`：日记生成或更新。
- `companion/study/progress`：书架章节研读完成或进度变更。
- `companion/proactive`：符合护栏条件的主动问候消息。

## 8. Phase 3：2D/Live2D 形象、桌宠悬浮窗与语音

Phase 3 已在原有目录结构上向后兼容落地（旧 `persona.json` 缺省字段自动补全）：

- **形象配置（`persona.avatar`）**：支持 `kind`（`2d` | `custom_2d` | `live2d` | `none`）、`modelPath`、`runtimePath`、TTS 字段（`voiceProvider`: `browser` | `openai` | `off`、`voiceId`、`ttsModel`、`ttsBaseUrl`、`ttsSpeed` `[0.5, 2.0]`、`autoSpeak`）、ASR 字段（`asrProvider`、`asrModel`、`asrBaseUrl`）及桌宠字段（`petEnabled`、`petAlwaysOnTop`、`petOpacity`）。
- **渲染舞台（`CompanionAvatarStage`）**：
  - `2d`：内置高 DPI Canvas 动态立绘，支持自然呼吸、眨眼、鼠标视线跟随、PAD 情绪光环与表情变化、语音口型同步与点击摸头互动。
  - `custom_2d`：通过 Tauri 原生选择单张立绘图片或表情差分目录（按情绪/说话状态匹配最多 12 张本地图片）。
  - `live2d`：安全读取本地 `.model3.json` 描述符（父目录 canonical 越界校验，拒绝 `..` 与绝对路径引用），提取纹理预览、表情与动作分组切换芯片。
- **桌宠悬浮窗**：桌面端通过 Tauri v2 `open_companion_pet_window` 启动无边框、可拖拽、默认置顶的 `companion-pet` 独立窗口（`?mode=pet`），共享后台守护进程单例，支持系统托盘「Toggle Companion Pet」快捷开关、迷你/展开切换、快速语音/文字对话与「回到主窗口」（`luban://companion-focus`）；纯浏览器环境自动降级为右下角浮动迷你桌宠卡片。
- **TTS / ASR 语音**：默认使用浏览器 Web Speech API（零额外网络依赖）；配置为 `openai` 时经引擎端 `companion/voice/speak`（`cpr::Post` JSON，4 MiB 上限）与 `companion/voice/transcribe`（手动 RFC 2046 multipart，10 MiB 上限）代理，并配合 Web Audio `AnalyserNode` 驱动口型振幅。

## 后续演进

Phase 2.5 – Phase 2.7 的跨学科理论依据（社会学关系动力学、ALMA 三层情感与 ESConv 策略、五维内驱力稳态）、纯文本卡片盒记忆（原始材料 + 当时的思考 + `rg` 搜索与显式关联）以及中英双语受控词表定期维护方案与 H1–H4 猜想，见[伴侣认知、情感、社会学与卡片盒记忆架构设计](companion-cognitive-affective-design.md)。
