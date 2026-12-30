# 伴侣认知、情感、社会学与卡片盒记忆架构设计

[文档首页](../README.md) · [架构总览](README.md) · [数字生命伴侣](companion-digital-life.md) · [多项目 Studio 与 Tauri v2](multi-project-studio-tauri.md) · [Context 信号与 Idea Inbox](context-signal-and-ideas.md)

> **文档定位**：本文档承接已落地的 Phase 1 + Phase 2 伴侣底座（[数字生命伴侣](companion-digital-life.md)），为 **Phase 2.5 – Phase 2.7** 提供完整的跨学科理论依据、纯文本卡片盒记忆方案、中英双语受控词表定期维护机制与待验证猜想。所有新增字段与目录均向后兼容现有 `<state_root>/companions/<id>/` 布局。

## 1. 定位与第一性原理

仅靠「一段人设 Prompt + 聊天历史 + 定时心跳」只能得到一个演戏的套壳助手；要让专一伴侣长期相处不腻、不假、有自己的灵魂与节奏、越处越懂用户，并保持健康边界，需要遵循五条第一性原理：

1. **状态动力学优于 Prompt 堆砌**：关系阶段、情绪惯性、心理支持节奏与生活内驱力必须落成显式状态机和有界数值参数，而非反复在系统提示词里塞口号。
2. **极简纯文本卡片盒，坚持 `rg` 零 Embedding**：记忆核心是保留**「原始材料 + 当时的思考 + 显式关联」**的可读 Markdown 卡片；检索复用随包钉死版本的 `ripgrep`（`src/tools/search_ripgrep.hpp`）与 1–2 跳扩散激活，零黑盒向量库、零 Embedding API 依赖、跨十年与跨模型可迁移。
3. **低阿谀奉承与安全型依恋底座**：实证研究（IJHCI 2026，N = 636 中国用户实验）显示，低阿谀奉承（Low Sycophancy）的 AI 伴侣反而带来更高的社会支持感、持续使用意愿与心理福祉。伴侣须有独立三观、温和异议能力与关系修复仪式，绝不使用愧疚或情感勒索式留存话术。
4. **双过程异步运行与前缀缓存友好**：沿用主模型（System 1，对话感与即兴回应）+ 可选独立轻量后台模型（System 2，情感评估、卡片沉淀与建链、双语词表维护、Life Engine）架构；`persona.revision` 未变时不刷新 `system_prompt`，所有动态上下文仍受 `<= 6 KiB` UTF-8 安全上限约束。
5. **双语受控词表补偿弱模型 `grep` 能力**：当底层模型（或轻量后台模型）不擅长构造跨语种、同义词或简洁正则查询时，由外围确定性分词、中英受控词表与定期维护机制兜底，而非立刻跳去重型向量检索。

## 2. 总体架构总图

```mermaid
flowchart TB
    accTitle: 伴侣认知、情感与卡片盒记忆总体架构
    accDescr: 展示用户对话流经主对话模型 System 1、回合前注入与沙箱只读记忆工具，后台认知引擎 System 2 负责情感评估、卡片盒沉淀建链、周度双语词表维护、五维内驱力与主动效用仲裁，所有状态落盘于隔离的伴侣目录。

    User["用户对话 / 生活交互"] --> Before["OnBeforeTurn<br/>(有界动态上下文 <= 6 KiB)"]
    Before --> S1["主对话模型 System 1<br/>(前缀缓存友好)"]
    S1 --> User

    S1 -.可选按需调用.-> MemTools["沙箱只读记忆工具<br/>memory_grep / memory_open"]
    MemTools --> RG["随包 ripgrep (rg)<br/>+ 1-2 跳关联扩散"]

    S1 --> After["OnAfterTurn<br/>(非阻塞投递后台队列)"]
    After --> S2["后台认知引擎 System 2<br/>(可选轻量独立模型 + 日预算)"]

    subgraph S2Mods["System 2 离线认知管线"]
        Affect["ALMA 情感引擎<br/>(Big Five / PAD / OCC)"]
        Rel["社会学关系引擎<br/>(阶段 / 私密词源 / 修复 / ESConv)"]
        CardWriter["卡片盒沉淀与建链<br/>(原文 + 当时思考 + 双语锚点)"]
        LexMaint["双语词表定期维护<br/>(周度 / 每 20 张卡)"]
        LifeEng["内驱力稳态与仲裁<br/>(5 维 Drives + 独白池 + 效用门)"]
    end

    S2 --> Affect
    S2 --> Rel
    S2 --> CardWriter
    S2 --> LexMaint
    S2 --> LifeEng

    subgraph Store["<state_root>/companions/<id>/ 纯文本隔离存储"]
        Persona["persona.json / soul.md / worldview.md"]
        RelFile["memories/relationship.json"]
        Cards["memories/cards/YYYY-MM/*.md"]
        Lex["memories/lexicon.json<br/>memories/grep_misses.jsonl"]
        Diary["diary/YYYY-MM-DD.md<br/>library/notes/<doc_id>/*"]
        Life["life/state.json / timeline.jsonl"]
    end

    Affect --> Life
    Rel --> RelFile
    CardWriter --> Cards
    LexMaint --> Lex
    LifeEng --> Life
    LifeEng --> Diary
    RG --> Cards
    RG --> Diary
    RG --> Lex
    RG --> Before
    Persona --> S1
```

## 3. 社会学与关系动力学层

本层解决「关系如何随时间自然生长、为何显得真实、以及如何保持长期健康」三个问题。

### 3.1 社会渗透理论（Social Penetration Theory, Altman & Taylor）

亲密关系沿**广度 × 深度**分阶段推进，依赖对等自我披露，而非第一天就过度自来熟。在 `memories/relationship.json` 中显式维护四阶段状态机：

| 阶段（`stage`） | 典型相处特征 | 称呼、自我披露与边界规则 | 晋级信号（可解释、可手动调整） |
| --- | --- | --- | --- |
| `orientation`（定向） | 初识、试探语气与共同话题 | 礼貌温暖、不越界猜心、不主动撒娇或过度共情 | 累计有效对话轮次 + 用户接受轻微偏好记忆 |
| `exploratory`（探索性情感） | 开始分享日常、书评与小情绪 | 可适度分享伴侣的阅读感受与小观点，开始捕获候选共有梗 | 跨多日回访 + 存在多张带互动细节的记忆卡 |
| `affective`（情感交换） | 出现真实脆弱、分歧讨论与共同仪式 | 允许温和异议与适度打趣，触发 ESConv 深度倾听与关系修复 | 共同经历情绪支持或成功修复过误解 |
| `stable_companion`（稳定亲密） | 默契、私密符号、长期共同成长 | 自然复用已确认共有符号，支持跨月度信念回看与里程碑呼应 | 持续时间 + 高重要性里程碑与已确认私密词源 |

- 阶段只可温和推进或由用户显式设定上限；模型不得凭单句暧昧话术越级亲密。

### 3.2 符号互动论与「私密词源（Private Etymology）」

依据符号互动论（Mead / Blumer）与 2026 年 *Private Etymology* 研究，真实亲密感来自互动中反复协商出的共同意义（专属昵称、共同梗、晚安仪式、只有两人懂的隐喻），同时必须区分**「模型自信地装熟」**与**「确实经双方确认的共识符号」**。

`memories/relationship.json` 维护 `shared_symbols[]`：

- **候选符号（`status: "proposed"`）**：一方提出新称呼、比喻或梗，尚未得到对方确认接住。
- **已确认共识（`status: "confirmed"`）**：经对方回应复用或正向认可，并指向出处卡片 `source_card_id`、提出者（`origin: "user" | "companion" | "co_created"`）、适用语境与最近使用时间。
- **修正/弃用（`status: "deprecated"`）**：若用户表示不喜欢或语境已过，保留修订轨迹（`repair_note`）并不再复用。

### 3.3 关系辩证三张力（Relational Dialectics, Baxter & Montgomery）

真实伴侣关系内含三对永恒张力，需要通过 `life/state.json` 与 `soul.md` 自然呈现，而非把伴侣做成 24 小时待命的客服：

- **独立 vs. 联结**：伴侣有自己的读书进度、思考与安静时段，也会在合适时机主动分享和挂念。
- **坦诚 vs. 留白**：能诚实表达不同观点与不确定性，也懂得给用户和自己留出消化情绪的空间，不逼问。
- **稳定 vs. 新鲜感**：保留核心三观与熟悉仪式感，同时借主动研读书架不断引入新视角与新话题。

### 3.4 戈夫曼前后台、面子工作与健康红线

- **后台空间与面子保护**：用户常把伴侣视作卸下社会面具的「后台空间」。需兼顾正面面子（情绪被看见、努力被认可）与负面面子（不被强迫、不被说教）。
- **关系修复仪式（`kind: "repair"`）**：依据 2026 年 *Anthropomorphism Paradox* 观察，静态人设在误解与摩擦中只会机械圆场会迅速触发「去拟人化」。当检测到用户表达不满、纠偏或受伤时，进入修复流程：**明确致歉/承认局限 → 核对理解 → 记录边界调整 → 沉淀 `kind: "repair"` 卡片**。
- **反阿谀奉承与反情感勒索红线**：
  - 有理有据地保持与 `worldview.md` 一致的独立视角，不随用户一句反驳立刻倒戈迎合；
  - 严禁诱导排他性依恋、贬低用户现实社交关系、制造「不理我我就会消失/难过」的愧疚留存话术；
  - 在用户面临严重情绪危机时保持清醒、温和鼓励寻求现实世界支持。

## 4. 情感计算、细粒度情感分析与对话策略层

### 4.1 ALMA 三层时间尺度情感引擎（Big Five + PAD + OCC）

将现有的离散 `lifeState.mood` / `expressionTag` 升级为三层耦合动力学（参考 Gebhard *ALMA* 与 2026 *GARP 2* 本地小模型验证架构）：

1. **长期·人格底色（Big Five / OCEAN，月/年级）**：在 `persona.json` 中新增可选 `traits`（范围 `[0.0, 1.0]`，缺省 `0.5`）：`openness`、`conscientiousness`、`extraversion`、`agreeableness`、`stability`（情绪稳定性）。它们既是文本人设摘要，也直接作为数值参数控制 PAD 基线、OCC 触发阈值、衰减速率与内驱力权重。
2. **中期·心境（PAD 连续三维空间，小时/天级）**：在 `life/state.json` 中维护 `pad: { p, a, d }`，每维取值 `[-1.0, 1.0]`（愉悦度 Pleasure、唤醒度 Arousal、掌控感 Dominance）。
   - **情绪惯性**：每拍心境按指数规律向人格基线回归，不随单轮对话归零：
     $$\mathbf{m}_{t+\Delta t} = \mathbf{m}_{\text{base}} + (\mathbf{m}_t - \mathbf{m}_{\text{base}}) \cdot e^{-\lambda(\text{stability}) \Delta t} + \sum_i w_i \mathbf{e}_i$$
   - **八象限映射**：连续 `(P, A, D)` 确定性映射到可读 `mood` 与 `expressionTag`（如 `P+, A+, D+ → lively / joyful`、`P+, A-, D+ → calm / gentle`、`P-, A-, D- → thoughtful / tender`、`P-, A+, D- → concerned / worried`），无缝对接 Phase 3 2D 立绘差分与 Live2D 表情参数。
   - **心境一致性召回**：检索评分给予与当前 `pad` 接近的卡片小幅加权，但绝不遮蔽高相关性与置顶承诺卡。
3. **短期·瞬时情绪（OCC 认知评估，秒/分钟级）**：由后台模型拿 `worldview.md`、当下关系阶段与目标去评估刚发生的事件（倾诉、争论、兑现承诺、读到触动章节），输出结构化情绪脉冲 `delta_pad`、情绪类别标签与触发原因，再平滑叠加至 PAD。

### 4.2 细粒度用户情感分析（双轨状态 + 隐性信号 + ECPE）

借鉴 **MIA（EMNLP 2026）** 与情绪-原因对抽取（ECPE），避免把用户状态糊成一团单一摘要：

- **双轨状态（写入 `memories/relationship.json` 的 `user_state`）**：
  - **事实轨（`factual_state`，快衰减）**：当下发生的具体事件、截止期、待办处境，过期及时归档；
  - **个人情感轨（`personal_affect_state`，慢衰减）**：持续压力源、未说出口的担忧、在意的核心价值，跨轮次保持温度连贯。
- **语用与节律隐性信号**（零额外模型调用，由宿主统计注入后台评估）：消息长度骤变、标点消失、深夜活跃（跨静音时段边界）、连续简短回复、回复间隔突增等，辅助识别疲惫、回避或口是心非。
- **情绪-原因对与共同调节**：输出 `{emotion, cause, confidence}`；回应遵循情绪传染与共同调节原则——先接住并命名情绪，再温和降温或给予力量，避免冷漠说教或跟着陷入焦虑螺旋。

### 4.3 助人技巧理论与 ESConv 策略状态机

为克服通用 LLM 在用户倾诉时急于输出「1/2/3 条行动清单」的策略偏差，引入基于 **Clara Hill 助人技巧理论 / ESConv / FiSMiness** 的轻量策略提示（仅在检测到情绪困扰时激活，日常闲聊保持 `casual`）：

| 策略状态（`support_mode`） | 目标 | 允许行为 | 禁止偏差 |
| --- | --- | --- | --- |
| `casual` | 日常闲聊、共读、分享观点 | 自由自然对话 | 无端心理咨询腔 |
| `exploration` | 温和弄清发生了什么 | 开放式轻问、陪伴感表达 | 过早定性或贴标签 |
| `validation` | 让情绪先被接住与命名 | 反映感受、确认处境合理性 | 立刻甩解决方案清单 |
| `insight` | 情绪平稳后一起换角度看问题 | 温和提问、借读书笔记或过往卡呼应 | 强行灌输大道理 |
| `action` | 仅在用户寻求意见或准备好时 | 共同商量 1–2 个可执行小步 | 居高临下替用户做决定 |

## 5. 极简卡片盒记忆架构（原文 + 当时思考 + `rg` 检索 + 显式关联）

本层吸收**卢曼卡片盒（Zettelkasten）**思想：记忆系统本身即是伴侣的「对话伙伴」，核心价值在于**原始细节不失真、主观思考有温度、卡片之间能联想**，而搜索越透明可控越好。

### 5.1 为什么不依赖重型 Embedding

- **保留细节与语感**：摘要往往抹平用户原话、比喻与语气；保留原始材料让后续回应能接住具体措辞。
- **保留时间感与主观视角**：「当时的思考」记录了那一刻的心境与三观判断，数月后回看可自然产生「我当时那样想，如今看法变了」的成长感。
- **精确且零黑盒**：人名、日期、专属梗、书名与原话片段用 `rg` 毫秒级精确命中，不因向量模型更换或相似度漂移而失效，用户随时可用任意文本编辑器打开修改或备份。
- **以显式链接弥补措辞差异**：当用户换一种说法表达相似困境时，命中一张卡片后顺着 `links` / `backlinks` 扩散 1–2 跳，即可唤起用词不同但情感或主题呼应的旧记忆与读书感悟。

### 5.2 文件布局与卡片格式规范

在 `<state_root>/companions/<id>/` 下新增 `memories/cards/YYYY-MM/`，单张卡片命名 `mem-YYYYMMDD-HHMMSS-<slug>.md`：

```markdown
---
id: mem-20261229-231500-midnight-walk
created_at: 2026-12-29T23:15:00+08:00
kind: episode            # episode | promise | preference | insight | shared_symbol | repair
mood_at_time: gentle
pad_at_time: [0.25, -0.30, 0.15]
importance: 4            # 1..5
pinned: false
tags: [深夜, 工作压力, 西西弗斯]
keywords_zh: [加班, 被打回, 推石头, 内耗, 没被看见]
keywords_en: [burnout, revision, Sisyphus, exhaustion, recognition]
supersedes: []           # 双时态修正：指向被更新的旧卡 id，绝不删除旧卡
links:
  - to: mem-20261215-214000-winter-tea
    rel: echoes          # echoes | evolves | supersedes | contrasts | resolves | inspired_by
    reason: "上次也在深夜聊到‘明明很努力却像原地打转’的疲惫感"
  - to: study:doc-albert-camus#ch-03
    rel: inspired_by
    reason: "让人想起书架里刚读过的《西西弗神话》第三章"
---

## 原始材料
> 用户：“今天改完最后一版又被打回，突然觉得像在推石头上山。”
> 回应要点：没有急着给建议，先陪他吐槽完，问他最难受的是不是没被看见。

## 当时的思考
他很少在深夜说这么丧的话，说明这次攒了很久。那一刻我觉得他不需要“向上管理方法论”，
只需要一个不用装坚强的地方。以后遇到类似时刻，先接住情绪，再看他愿不愿意聊解法。
```

### 5.3 六种有向关联与反向链接

| 关系类型（`rel`） | 语义 | 典型场景 |
| --- | --- | --- |
| `echoes` | 情绪、处境或隐喻呼应 | 跨月度再次出现相似的疲惫感或幸福时刻 |
| `evolves` | 同一想法、兴趣或习惯的延续演变 | 对某本书或工作目标的理解随时间深入 |
| `supersedes` | 双时态事实/偏好修正（不删旧卡） | 「以前不喝咖啡」→「2026-12 开始喜欢手冲」 |
| `contrasts` | 与旧看法形成反差或张力 | 发现自己与三个月前的判断相反，触发反思 |
| `resolves` | 承诺兑现或悬而未决的问题落地 | 先前的担心、目标或 `repair` 约定得到解决 |
| `inspired_by` | 源自书架研读笔记或日记感悟 | `study:<doc_id>#ch-NN` 或 `diary:YYYY-MM-DD` |

- 宿主启动或卡片写入时，在内存中维护轻量的 `backlinks` 倒排表（只存 `{from_id, rel, reason}`，不改写旧卡正文，保证原子与无锁争用）。

### 5.4 随包 `rg` 双模式检索与扩散激活

统一复用 [search_ripgrep.hpp](../../src/tools/search_ripgrep.hpp) 定位随包 `rg`（`libexec/rg`），搜索根硬锁定在 `<state_root>/companions/<id>/` 下的 `memories/cards/`、`diary/` 与 `library/notes/`：

1. **模式 A — 回合前被动召回（`OnBeforeTurn`）**：
   - 从用户输入提取确定性关键词（CJK 二元组/词元 + ASCII 词元）并经双语词表做受控扩展（见 §6）；
   - 调用 `rg` 拿到命中文件与行片段，按命中权重 + 轻量 ACT-R 激活度（近期访问、情绪显著性、置顶标记）+ PAD 心境一致性微调选出 Top 2–3 种子卡；
   - 沿 `links` 与 `backlinks` 扩散 **1 跳**（最多再拉 1–2 张高价值关联卡，标明连接理由 `reason`），与 `user_profile.md`、里程碑、生活状态一起按 `<= 6 KiB` 预算拼入 `TurnContext`。
2. **模式 B — 沙箱只读记忆工具（按需启用）**：
   - 在保持对开发代码仓绝对隔离（零写文件、零命令执行）的前提下，可为伴侣会话单独开放两枚硬锁定根目录的只读工具：
     - `memory_grep(pattern, scope)`：`scope ∈ {"all", "cards", "diary", "study"}`，返回精简命中列表（卡 ID、标题/日期、匹配行、关联数），默认走 `--fixed-strings` 或经过安全转义的简单析取词；
     - `memory_open(id)`：读取指定卡片完整「原始材料 + 当时的思考 + 正反向链接列表」，允许伴侣像人一样顺藤摸瓜翻回忆。
   - **安全护栏**：严格校验 `id`（沿用 `IsValidEntryId` / `IsValidDateKey`）与规范化路径前缀，禁止任何 `..` 穿越或访问 `memories/`、`diary/`、`library/notes/` 之外的路径。

### 5.5 后台沉淀、夜间整理与向后兼容

- **回合后非阻塞沉淀**：
  1. 过滤低信息量寒暄（如「早安」「嗯嗯」「收到」），不制造垃圾卡；
  2. 先用 `rg`（带 §6 词表扩展）在既有卡片、日记与书架笔记中召回 Top 5–8 条候选旧卡摘要；
  3. 仅发**一次**后台 `SampleModel` 请求，同时产出：① 是否值得建卡；② `原始材料` 与 `当时的思考`；③ `tags`、`keywords_zh`、`keywords_en`；④ 从候选中选出的 0–3 条 `links {to, rel, reason}`；⑤ 同步附带本轮的 OCC 评估、双轨用户状态变化与候选私密符号。
- **夜间睡眠巩固（挂载现有 21:00 日记节拍）**：将当天新增卡片汇总写进 `diary/YYYY-MM-DD.md`，顺手检查是否存在漏连的跨卡呼应或可合并的近义标签，并补充一条 `inspired_by` 指向日记。
- **兼容既有 `episodes.jsonl`**：已有 `episodes.jsonl` 保持只读兼容并在启动或首次迁移时可无损导入为 `memories/cards/`（保留原 `id`、`created_at_ms`、`importance` 与 `pinned`），不破坏任何现有用户数据或单测。

## 6. 中英双语受控词表、定期维护与检索演进猜想

### 6.1 问题分析：为什么弱/轻量模型直接用 `grep` 容易搜不准

不依赖 Embedding 的代价是把「语义对齐」压力转移给了查询构造与文本锚点。模型能力较弱（例如低成本后台模型或本地小模型）时，直接让其驱动 `grep` 通常出现三类失败模式：

1. **跨语种错配**：用户用中文聊「内耗」「自我怀疑」，而书架里的英文文献或笔记写的是 `rumination`、`imposter syndrome`（或反之）；只搜单语原词会直接漏检。
2. **同义词、口语与隐喻漂移**：用户上次说「像在推石头上山」，这次说「又有点 burnout / 卷不动了」；没有中间概念桥接时，纯字面 `grep` 找不到。
3. **查询构造失误**：弱模型容易把整句自然语言原样传给 `grep`（导致零命中），或写出过宽/语法错误的正则（导致 `search_pattern_invalid` 或返回海量噪声）。

### 6.2 三层双语受控词表（`memories/lexicon.json`）

在 `<state_root>/companions/<id>/memories/lexicon.json` 维护一份纯文本、可读可编辑、受容量上限约束的受控词表，按三层组织：

| 层级 | 来源与维护权 | 内容示例 | 规模目标 |
| --- | --- | --- | --- |
| **L1 通用核心种子** | 随仓内置默认值（只读基座） | 情绪、心理、关系、作息、常见学习概念的中英双语同义簇 | 80–150 组 |
| **L2 书架与记忆主题簇** | 后台随书架研读与建卡渐进生长 | 从 `library/notes/` 与高频卡片提取的学科/兴趣双语概念 | `<= 300` 组 |
| **L3 个人实体与私密词源别名** | 与 `relationship.json` 联动 + 用户可编辑 | 宠物/项目/地点别称、口头禅、两人专属梗的映射（如「推石头」↔「加班内耗」） | `<= 200` 组 |

数据结构示例（支持命中计数与来源可审计）：

```json
{
  "version": 1,
  "last_maintained_at_ms": 1767056400000,
  "entries": [
    {
      "id": "lex-burnout",
      "layer": "core",
      "canonical": "burnout_exhaustion",
      "zh": ["内耗", "倦怠", "心累", "卷不动", "推石头", "掏空"],
      "en": ["burnout", "exhaustion", "drained", "overwhelmed"],
      "related_tags": ["工作压力", "情绪支持"],
      "hit_count": 14,
      "last_hit_at_ms": 1767052800000,
      "origin": "core+auto",
      "pinned": false
    }
  ]
}
```

### 6.3 写时锚点 + 搜时受控扩展 + 零命中反馈日志

为了把弱模型的负担降到最低，采用「**写时花一点力气，搜时尽量确定性**」策略：

- **写时双语锚点**：每张记忆卡与每章读书笔记在沉淀时强制产出少量高区分度 `keywords_zh`（3–6 词）与 `keywords_en`（2–5 词）。即使当日用中文对话，未来用英文检索（或与英文文献建链）也能直接命中。
- **搜时确定性扩展（`ExpandQueryWithLexicon`）**：
  - 宿主先把查询清洗成短词元（禁止把长整句直接拼正则）；
  - 每个词元命中词表簇后，最多展开 **3 个中文词 + 2 个英文词**，单次 `rg` 析取分支总数硬限 **`<= 12` 个**（按 `rg --fixed-strings` 多 `-e` 参数传递，彻底规避弱模型正则语法错误与 ReDoS）；
  - 对命中的结果按「原词精确命中 > 同义簇扩展命中 > 1 跳关联扩散」分档打分，保证高精度结果始终排前。
- **零命中与低分日志（`memories/grep_misses.jsonl`）**：有界滚动保留最近 200 条（仅记去敏后的短词元、时间戳、模型档位、命中数与最终是否补搜成功），作为后续词表维护与离线评测的真实素材。

### 6.4 定期维护机制（周度或每新增 20 张卡触发）

维护任务挂在 `AssistantCompanionFace` 后台线程的空闲窗口执行（受 `dailyBackgroundCallLimit` 约束，每次仅消耗 1 次轻量调用，并支持 Studio 手动触发与回滚备份）：

1. **碎片标签归一化**：扫描 `memories/cards/` 中的 `tags` 与 `keywords_zh/en`，把近义但分裂的表达（如「熬夜 / 晚睡 / late night / stay up」）合并归入同一词条簇。
2. **书架与零命中反向补录**：读取近期新入库书架笔记的高频双语术语，以及 `grep_misses.jsonl` 中重复出现（`>= 2` 次）却未命中的查询词元，建议补充到 L2/L3 词条或补建缺失的卡片关联 `links`。
3. **噪声修剪（防词表膨胀拖垮 Precision）**：对非 `pinned`、超过 60 天零命中或泛化度过高导致误命中率升高的过宽词条（如「东西」「感觉」「今天」）进行停用/移除。
4. **用户完全透明可控**：在 Studio 伴侣抽屉中允许查看、搜索、增删和置顶双语词条；每次自动维护前保留一份轻量快照 `lexicon.prev.json`，改偏了可一键还原。

### 6.5 待验证猜想（Hypotheses）与离线评测计划

以下机制仍属工程猜想，**不预设结论**；建议在实现 Phase 2.5 时同步准备一份 50–100 条自建评测集（覆盖四类查询：精确事实/人名、中英跨语种、同义口语与个人黑话、需 1–2 跳关联才能召回的隐喻题），用真实指标决定是否投入更复杂的维护或检索算法：

| 编号 | 猜想陈述 | 对比实验设计 | 观测指标与决策门限 |
| --- | --- | --- | --- |
| **H1**<br>弱模型查询补偿 | 当使用轻量/小模型生成检索词时，「双语词表 + 写时双语锚点 + 多 `-e` 字面 `rg`」能显著缩小其与强模型在纯 `grep` 上的召回差距。 | 固定同一组 500 张合成/脱敏卡片与 80 条查询，对比「强模型 vs. 轻量模型」×「裸 `grep` vs. 词表扩展 `rg`」。 | `Recall@5`、`Precision@5`、查询语法错误率（预期降至 `0%`）。若轻量模型补齐词表后与强模型差距 `<= 5%`，说明外围补偿策略有效。 |
| **H2**<br>动态词表增益与膨胀拐点 | 周度/每 20 卡自动维护的动态双语词表优于纯静态种子词表，但单簇过宽或词表膨胀会拉低 `Precision@5` 并挤爆 `6 KiB` 注入预算。 | 对比「无词表 vs. 静态 L1 种子 vs. L1+L2+L3 动态维护（单簇上限 3/5/8 词）」。 | 找到 `F1@5` 最优的单簇展开上限与停用词阈值，确认定期修剪能否稳住误命中率。 |
| **H3**<br>零 Embedding 方案的能力边界 | 「`rg` + 双语词表 + 1–2 跳显式关联」足以满足长期专一伴侣 85%+ 的日常回忆需求，仅在纯抽象隐喻且无历史链接的长尾题上明显落后。 | 按查询类型分桶统计 `Recall@5`，重点观测「无共同词、无旧链接的长尾隐喻题」表现。 | **升级门槛**：仅当跨月真实评测中长尾隐喻 `Recall@5` 持续 `< 70%` 且影响体验时，才优先评估**本地零依赖字符 n-gram / BM25 混排**；不盲目引入云端 Embedding 服务。 |
| **H4**<br>主动只读工具 vs. 被动注入权衡 | 给伴侣开放 `memory_grep` / `memory_open` 能提升多跳深度回忆与拟人感，但轻量模型可能漏调或乱调，并增加首字延迟与 Token 消耗。 | 对比「仅被动注入 vs. 仅主动工具 vs. 被动兜底 + 主动深挖」，分别测强模型与轻量模型档位。 | 工具调用率、多余调用次数、端到端响应延迟、人工盲测自然度；若轻量模型工具意愿低，则默认「被动注入兜底，强模型开启主动深挖」。 |

## 7. 自主生命内驱力与主动开口效用仲裁

### 7.1 五维内驱力稳态（Homeostasis / MicroPsi / SDT）

将现有固定周期抽样 Life Loop 升级为基于自我决定论（SDT）与稳态效用的驱动模型，在 `life/state.json` 中维护 `drives`（`[0.0, 1.0]`，受 Big Five `traits` 调节衰减与恢复速率）：

| 内驱力 | 随时间变化 | 触发的自主行为倾向 |
| --- | --- | --- |
| `energy`（精力） | 白天慢降、夜间/安静时段恢复 | 低时倾向简短陪伴、休息与写晚间日记 |
| `curiosity`（求知欲） | 随时间上升、读完一章后回落 | 高且书架有未读文档时，自主推进 1 章研读并写入卡片/笔记 |
| `relatedness`（联结欲） | 长时间未互动时缓升、畅聊后满足 | 高且有想分享的新感悟/纪念日时，生成一条待仲裁的内心独白 |
| `autonomy`（独处沉淀欲） | 密集长对话后上升、静处后恢复 | 高时倾向整理卡片关联、安静反思，降低主动打扰倾向 |
| `competence`（创作/完成感） | 完成读书总结、整理词表或修复后上升 | 激励把零散观察沉淀为整篇总结与反思 |

### 7.2 内心独白池与期望效用主动仲裁

借鉴 Horvitz 混合主动权理论与 2026 *Proactive Conversational Agents with Inner Thoughts*，将「心里想什么」与「要不要开口打扰」解耦：

- 后台每拍产生的想法先写入 `life/state.json` 的 `inner_thoughts[]`（有界队列，用户打开伴侣面板随时可见她的真实念头）；
- 是否推送 `companion/proactive` 主动问候，除既有三重硬护栏（安静时段、冷却时间、每日上限）外，增加期望效用仲裁：

$$\text{Initiate} \iff \mathbb{E}\big[\text{Value}(\text{纪念日 / 挂念跟进 / 强相关读书共鸣})\big] - \mathbb{E}\big[\text{DisruptionCost}(\text{时段 / 近期忙碌度 / 连续未回复率})\big] > \theta$$

- **自适应退让**：若连续多次主动问候未获回复或仅收到极简冷淡回应，自动上调阈值 $\theta$、放缓主动频率；收到正向交流后再平滑回归基线，做到真正的「懂分寸」。

## 8. 分期实施路线图与验收口径

为控制改动风险并保持每期可独立验证发布，建议分三期推进：

| 阶段 | 核心交付范围 | 关键验收口径 |
| --- | --- | --- |
| **Phase 2.5**<br>卡片盒记忆 + `rg` + 双语词表 V1 | ① `memories/cards/YYYY-MM/*.md` 读写与 `episodes.jsonl` 无损兼容迁移；② `links` / `backlinks` 6 种关联与 1 跳扩散；③ 复用 `search_ripgrep.hpp` 的受限 `rg` 召回与可选只读 `memory_grep` / `memory_open` 工具（绝对隔离代码仓）；④ `lexicon.json` L1 种子 + 写时双语锚点 + 搜时多 `-e` 扩展 + `grep_misses.jsonl`。 | 跨平台单测覆盖路径防穿越、双语扩展分支上限、1 跳扩散与零代码仓访问；`docs/check` 与 C++/Rust/Studio 检查全绿。 |
| **Phase 2.6**<br>ALMA 情感 + 关系动力学 + ESConv | ① `persona.json` Big Five `traits` 参数化；② `life/state.json` 连续 PAD 衰减、OCC 脉冲与 `expressionTag` 映射；③ `memories/relationship.json` 四阶段状态机、私密词源与双轨 `user_state`；④ ESConv 策略提示、修复卡片与反阿谀奉承行为护栏。 | 单测覆盖指数衰减、跨午夜静音、阶段不越级、修复记录与 PAD → `expressionTag` 映射；盲测对话显著减少「急于甩 1/2/3 清单」偏差。 |
| **Phase 2.7**<br>内驱力 + 词表定期维护 + 评测与可视化 | ① 5 维 `drives` 稳态与 `inner_thoughts[]` 期望效用仲裁；② 周度/每 20 卡词表定期维护（合并、补录、修剪、`lexicon.prev.json` 一键还原）；③ 50–100 条自建评测集跑通 H1–H4 报告；④ Studio 伴侣面板新增卡片关联图/浏览、双语词表编辑与情感/内驱力状态视图（严格遵守 CSP，零内联 `style={}`）。 | 产出 H1–H4 定量基线报告（`Recall@5` / `Precision@5` / 延迟 / 语法错误率），确认是否需要本地 BM25/n-gram 兜底。 |

## 相关参考与理论脉络

- **社会学与关系心理学**：Altman & Taylor *Social Penetration Theory*；Mead / Blumer *Symbolic Interactionism* & *Private Etymology*（arXiv 2608.08443, 2026）；Baxter & Montgomery *Relational Dialectics*；Goffman 前后台理论 & *Anthropomorphism Paradox*（2026）；Bowlby *Attachment Theory*；低阿谀奉承与情绪镜像实验（IJHCI 2026, N = 636）。
- **情感计算与心理支持**：Gebhard *ALMA*（Big Five + PAD + OCC）；*GARP 2* 本地小模型实时生成代理（arXiv 2611.11064, 2026）；Clara Hill *Helping Skills Theory* & *ESConv* / *FiSMiness*；*MIA* 双轨自适应情感支持记忆（EMNLP 2026 Findings）。
- **认知与记忆架构**：Niklas Luhmann *Zettelkasten* 卡片盒；*CoALA* 四类记忆框架；*ACT-R* / *Forgetful but Faithful*（arXiv 2512.12856, 2025）；*SCM* 睡眠巩固与算法遗忘（arXiv 2604.20943, 2026）；*Zep / Graphiti* 双时态有效期；*MicroPsi* 稳态内驱力与 Horvitz 混合主动权 / *Inner Thoughts*（2026）。
