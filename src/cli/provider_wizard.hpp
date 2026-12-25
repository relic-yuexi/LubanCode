// /provider add 向导(向导重排单重写):八步不再顺次写死,改由显式 step enum
// 驱动前进/后退/跳转/取消/确认。步骤序:
//   名字 → 接口格式 → base_url → 密钥来源 → 模型 → 推理档位 → 额外参数 → 确认
// wire 先于 base_url,/v1 提示与最终探测 URL 才算得准。
//
// 每步一个纯校验函数(只回结果,不困在 while(true));IO 走 WizardIO 的
// 注入点(print/read_line/fetch_models/choose + read_event/draw_frame),
// 单测用脚本化事件序列驱动,不碰真实终端与网络。TTY 下 draw_frame 接
// WizardPanel(原地清旧画新),非 TTY 自动退化朴素逐行。
//
// 返回规矩(规格"返回规矩"节)落在状态机里:每步能回、旧值作默认、模型
// 拉取失败页可直达 wire/base_url、改了 wire/base_url/密钥旧模型列表作废
// 重拉、key 页不回显明文、第一步再退弹确认、汇总页可跳回单项修改。

#pragma once

#include <optional>
#include <string>
#include <vector>

#include "api/models.hpp"
#include "cli/setup_wizard.hpp"
#include "config/config.hpp"
#include "config/provider_catalog.hpp"

namespace lubancode::cli {

struct ProviderWizardOutcome {
    config::ProviderConfig provider;
    bool save_requested = false;  // 最后一问"确认写入?"用户是否同意
};

// 九步的显式次序(见文件头)。顺序就是枚举顺序,别乱动——进度 N/9、后退
// 目标、汇总页跳回全按这个序算。
enum class ProviderWizardStep { Name, Wire, BaseUrl, Auth, Model, Effort, ExtraBody, UserAgent, Confirm };
constexpr std::size_t kProviderWizardStepCount = 9;

// step -> 0 基下标 / 下标 -> step(越界钳到两端,进度与跳转统一走这两个)。
std::size_t ProviderWizardStepIndex(ProviderWizardStep step);
ProviderWizardStep ProviderWizardStepAt(std::size_t index);

// 向导运行态:当前步骤、各字段、字段是否已填妥、模型列表缓存与失效标记。
// 校验函数只回结果;改 wire/base_url/密钥来源的落点负责置 models_valid =
// false,前进到模型步时重拉,不沿用旧缓存。
struct ProviderWizardState {
    ProviderWizardStep step = ProviderWizardStep::Name;
    config::ProviderConfig draft;
    // 容错单:/provider edit 用。edit_mode 下全字段预填、起手直接进汇总页、
    // 名字锁死、模型步回车=保留(不拉列表);original 留着出确认页 diff。
    bool edit_mode = false;
    config::ProviderConfig original;
    std::vector<config::ProviderConfig> existing;  // 查重名用
    bool name_set = false;
    bool wire_set = false;
    bool base_url_set = false;
    bool auth_set = false;
    bool model_set = false;
    bool effort_set = false;
    bool extra_body_set = false;
    bool user_agent_set = false;
    bool models_valid = false;                 // 模型列表缓存可用
    // key_env 是不是显式给的(edit 预填、preset 带的、env 子页敲过/确认过)。
    // env 子页的回车默认值按它走:显式给的回车保留,否则按 wire 现算默认
    // (add 起手垫的那个 key_env 不算数——wire 改了它该跟着换)。
    bool key_env_explicit = false;
    std::vector<api::ModelInfo> models;        // 上次拉到的列表
    std::optional<api::Error> last_fetch_error;  // 最近一次拉模型失败(手填页的
                                                // Back 靠它回到失败页);拉成即清
    // 汇总页跳回单项修改的回程票:从确认页按项号跳回时置 Confirm,该项改完
    // 直接回汇总,后续无关步骤不重走;中途按 Back(自己往前走)即作废。
    std::optional<ProviderWizardStep> return_to;
    std::string last_error;                    // 当前步骤错误;换步/改正后清
};

// name_prefill:命令行已经给的名字(`/provider add 名字`),非空且校验通过
// 就跳过"名字"这一步;校验没过进交互问答(先打一行提示)。
// existing:当前已配的 providers,用来查重名(config::FindProvider)。
//
// 中途 EOF/Ctrl+C/退出确认,返回 std::nullopt——不写盘、不落半截配置。
// 最后一问用户回答 n/N 时返回值有值但 save_requested == false。
std::optional<ProviderWizardOutcome> RunProviderAddWizard(WizardIO& io, const std::string& name_prefill,
                                                          const std::vector<config::ProviderConfig>& existing);

// 带在线目录的入口：先选常见厂家，选中预设后 base_url/wire/model/窗口/
// 私有参数全带上，密钥来源与确认复用新向导的同一套导航原语。确认页可直接
// 保存,也可按 1-7 跳回改单项。
std::optional<ProviderWizardOutcome> RunProviderPresetWizard(
    WizardIO& io, const config::ProviderCatalog& catalog, const std::string& name_prefill,
    const std::vector<config::ProviderConfig>& existing);

// 目录选择页的条目拼装(纯函数,单测钉次序):"自定义(全手填)"在第一项,
// 目录预设依次在后。选中下标 == kPresetChoiceCustomIndex 走全手填旧向导,
// 否则 preset = catalog.providers[下标 - 1]。
inline constexpr std::size_t kPresetChoiceCustomIndex = 0;
std::vector<WizardChoiceItem> PresetChoiceItems(const config::ProviderCatalog& catalog);

// 目录选择页的默认光标位(纯函数):有预设时光标落在第一预设——自定义在
// 顶但不高亮,一回车选中的是常见厂家的现成配置,免得误进八步全手填;
// 目录空(理论上到不了选择页)退回首项。
std::size_t PresetChoiceDefaultIndex(const config::ProviderCatalog& catalog);

// /provider edit <名字>(容错单):同一套八步面板改旧 provider。draft 全字段
// 预填现有值,起手直接进汇总页——改哪项点哪项,回程票直回汇总;回车=保留,
// 改动才落。名字锁死(名字页与汇总页第 1 项都明说"不支持改名");auth=inline
// 只露掩码,重新输入才换 key。取消/EOF 返回 std::nullopt,不写盘;最后一问
// 答 n 时有值但 save_requested == false。管道(非 TTY)下走朴素逐行,与
// add 向导同一套回落,自动化照用。
std::optional<ProviderWizardOutcome> RunProviderEditWizard(WizardIO& io,
                                                            const config::ProviderConfig& provider);

// 编辑模式确认页的行(纯函数,单测钉 diff 与掩码):改了的字段打
// "N) 字段 = 旧 → 新",没改的原样;一个都没改时末尾附一句说明。key 只露
// 掩码,绝不回显明文。名字行带"(不支持改名)"尾注。
std::vector<std::string> ProviderEditDiffLines(const config::ProviderConfig& original,
                                               const config::ProviderConfig& draft);

// 从一段可能带中文/空格的输入里抽一个合法 provider 名字的建议:空白折成
// 短横线,不合规字符丢弃,折叠出的一串作名字。抽不出(全是不合规字符)回
// 空串。只建议,不暗改——名字页报错时捎带展示。
std::string SuggestProviderSlug(const std::string& raw);

// 按 wire 算默认环境变量名:anthropic 一系 ANTHROPIC_AUTH_TOKEN,OpenAI
// 兼容一系 OPENAI_API_KEY。接口格式改了,密钥页的默认值跟着刷新。
std::string DefaultKeyEnvForWire(config::Wire wire);

// base_url 是不是本机/局域网地址(127.0.0.1、localhost、192.168.*、10.*、
// 172.16-31.*):密钥页把光标默认停在"无需鉴权"那一项用。只挪光标,仍须
// 用户按 Enter 明确确认,绝不凭地址暗自判定。
bool IsLocalBaseUrl(const std::string& base_url);

// /provider test 用的纯函数:探测失败的短摘要(状态码/类别 + 一小段正文),
// 与向导拉模型失败页同一口径。
std::string ShortProviderProbeError(const api::Error& error);

// 失败原因 -> 修复建议的 i18n 键(401/403 key、404 地址或 wire、429 限流、
// 5xx 服务端、网络类、其它)。纯函数,单测钉分类。
std::string ProviderProbeHintKey(const api::Error& error);

}  // namespace lubancode::cli
