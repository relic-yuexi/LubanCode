// 逐键输入编辑器 —— 核心层:纯逻辑,吃抽象 KeyEvent、吐 RenderState,不碰
// 任何 Win32 API / 真实控制台,可以脱离终端单测。真正读键盘、按 RenderState
// 重画屏幕的活儿在终端层(console_input.cpp)。
//
// 设计成一个"跨整条交互会话存活"的对象:main.cpp 那条 `> ` 主循环、工具
// 确认提示、/model 选择、初次配置向导,全部经同一个 cli::ReadLine 入口,
// 底下共用同一个 LineEditorCore 实例(见 console_input.cpp 里的
// SharedEditor())。这样两件"会话级"的事才有地方放:
//   - 历史列表跨多轮 ReadLine 保留,上下键翻;翻到一半又开始敲字符/退格,
//     视为"就地编辑这条历史记录",历史索引落回"底部"(下次 Up 键重新从
//     最新一条历史开始翻,不接着刚才那条继续走)。
//   - 确认模式(ConfirmMode)是会话级状态,Shift+Tab 循环切换,同样跨多轮
//     ReadLine 保留。核心层完全不知道"确认模式"在应用层被用来干什么
//     (自动放行哪些工具),只管把这个三态开关轮转好、在 RenderState 里
//     告诉上层"这一下是不是切换动作、切到哪一档了"。

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "agent/user_image_store.hpp"
#include "approval_mode.hpp"
#include "cli/mention_menu.hpp"
#include "text/display_width.hpp"

namespace lubancode::cli {

// 与 Codex TUI 一致：1000 字符及以下直接显示，超过才折成 paste 附件。
inline constexpr std::size_t kLargePasteCharThreshold = 1000;

// 抽象按键事件,终端层负责把真实的 ReadConsoleInputW KEY_EVENT_RECORD
// 翻译成这个,核心层只认这个,不知道底下是 Win32 API。
enum class KeyKind {
    Char,  // 可打印字符,ch 有效(按 Unicode 码点算,不是字节、也不是 UTF-16 code unit)
    Paste,  // 多行粘贴,text 保存完整 UTF-8 内容
    Backspace,
    Left,
    Right,
    Home,
    End,
    Up,
    Down,
    Tab,
    ShiftTab,
    Enter,
    NewLine,  // UI-A:Alt+Enter / Shift+Enter——composer 模式下在光标处插换行;
              // 非 composer 模式(确认提示、/model 选择……)下等同 Enter,单行
              // 语义一个字都不变
    CtrlC,
    CtrlD,
    CtrlP,  // 0.30.x 多行历史边缘:上一条历史的明确别名——多行内 Up/Down
            // 先走行间移动,Ctrl+P/Ctrl+N 永远直翻历史
    CtrlN,  // 同上:下一条历史
    Delete,  // Del 键:composer 编辑里暂不理会(排队待发消息浏览才用);枚举
             // 与 platform::KeyInput::Kind 保持平行,终端层好搬运
    Esc,   // M10:ESC 打断/清行。终端层只在真控制台下(VK_ESCAPE)产出这个
    CtrlO,  // UI-D:紧凑/详细全局切换。核心层只在 composer 模式下置
            // toggle_expand_requested,真正重画 transcript 是 main.cpp 的事
    CtrlE,  // UI-D:聚焦查看当前焦点条目。同上,核心层只置 focus_view_requested
    CtrlT,  // 会话选择器:看所选会话的转录浮层。只在 picker 面板一处消费,
            // 编辑器核心按死键落空(枚举与 platform::KeyInput::Kind 平行)
    PageUp,  // 翻页键:会话选择器(SessionPicker)用;编辑器/菜单按死键落空
    PageDown,
};

struct KeyEvent {
    KeyKind kind;
    char32_t ch = 0;  // 只有 kind == Char 时有意义
    std::string text;  // 只有 kind == Paste 时有意义
    std::size_t replace_before = 0;  // Paste:撤掉已逐字露出的 paste 前缀
    // Ctrl/Alt 修饰(keymap 和弦层):platform 层把 Ctrl+字母/Alt+字母按
    // Char 送出并置位。编辑器对带修饰的 Char 一律不当正文插入(见
    // HandleKey 开头的守卫);分发层(console_input)在喂编辑器之前先拿
    // 它查 keymap。默认 false,老调用点语义一字不变。
    bool ctrl = false;
    bool alt = false;

    static KeyEvent Char(char32_t c) { return KeyEvent{KeyKind::Char, c, {}, 0}; }
    static KeyEvent Paste(std::string value, std::size_t replace = 0) {
        return KeyEvent{KeyKind::Paste, 0, std::move(value), replace};
    }
    static KeyEvent Simple(KeyKind k) { return KeyEvent{k, 0, {}, 0}; }
};

// Shift+Tab 循环切换的五档会话级审批模式。
enum class ConfirmMode { Confirm, AcceptEdits, Yolo, Auto, DontAsk };

// ---------------------------------------------------------------------------
// 审批档位边界(收口审计单 P1:四套审批枚举收口):cli::ConfirmMode 只持显示
// 状态(轮转、配色、文案);业务值域只有公共 lubancode::ApprovalMode 一枚。
// 两边之间只许走下面这组具名桥——枚举声明顺序不参与映射,枚举间
// static_cast 禁绝;持久化与协议边界一律按 machine name 解析。
// ---------------------------------------------------------------------------
ApprovalMode ToApprovalMode(ConfirmMode mode);
ConfirmMode ToConfirmMode(ApprovalMode mode);

// 唯一轮转顺序:默认 -> 接受编辑 -> YOLO -> 自动模式 -> 不询问 -> 默认。
ConfirmMode NextConfirmMode(ConfirmMode mode);

// 稳定机读值与兼容解析。旧 confirm 是 default 的兼容别名；未知值返回空。
const char* ConfirmModeMachineName(ConfirmMode mode);
std::optional<ConfirmMode> ParseConfirmMode(std::string_view value);

enum class ModeColorRole { Default, AcceptEdits, Yolo, Auto, DontAsk };

struct ModePresentation {
    std::string current_label;
    std::string next_label;
    std::string notice;
    std::string machine_name;
    ModeColorRole color_role = ModeColorRole::Default;
};

// 当前语言下的完整展示语义；不夹 ANSI。
ModePresentation PresentApprovalMode(ConfirmMode mode);
std::string ConfirmModeLabel(ConfirmMode mode);

// 用户 Shift+Tab 切档后的会话级说明。时间点由调用方传入，测试可用假时钟
// 精确钉住 5999/6000ms；SetConfirmMode 等启动/配置入口不经过 Show。
class ModeNoticeState {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto kDuration = std::chrono::milliseconds(6000);

    void Show(ConfirmMode mode, Clock::time_point now = Clock::now());
    std::optional<ConfirmMode> VisibleMode(Clock::time_point now = Clock::now()) const;
    void Reset();

private:
    mutable std::mutex mutex_;
    std::optional<ConfirmMode> mode_;
    Clock::time_point expires_at_{};
};

// ---------------------------------------------------------------------------
// 起手档的四源合议(单子 §七:/config、/doctor 与启动诊断列出最终档位及来源)
// ---------------------------------------------------------------------------

// 起手档来源,高到低:--yes(CLI) > LUBANCODE_CONFIRM_MODE(env) >
// settings.local.json 的 permissions.default_confirm_mode(project) > builtin。
enum class ApprovalModeSource { Cli, Env, Project, Builtin };

// 解析结果:最终档 + 来源 + 原文(原文留着给诊断行与弃用提示当证据;
// 空串 = 该源没配或来源是 CLI/builtin 这类没有原文的)。
struct ApprovalModeStart {
    ConfirmMode mode = ConfirmMode::Confirm;
    ApprovalModeSource source = ApprovalModeSource::Builtin;
    std::string raw_value;
};

// 来源的稳定机读名(诊断行直接落屏,不参与协议)。
const char* ApprovalModeSourceName(ApprovalModeSource source);

// 四源合议纯函数。env_value/project_value 空串 = 没配。非法值不悄悄当
// YOLO:回 default 并往 warnings 塞一行人话(调用方打 stderr);旧 confirm
// 别名解析为 default,同时塞一行弃用提示。warnings 可为 nullptr。
ApprovalModeStart ResolveApprovalModeStart(bool cli_yes, const std::optional<std::string>& env_value,
                                           const std::optional<std::string>& project_value,
                                           std::vector<std::string>* warnings);

// 本进程起手档的会话级记录:启动解析(cli_app)写一次,/config、/doctor
// 现读。没写过就是 builtin default(--config 等早退路径也有账可查)。
const ApprovalModeStart& ApprovalModeStartSlot();
void SetApprovalModeStart(ApprovalModeStart start);

// 来源的人话行(CLI/env/project 带原文,builtin 一句内置默认),i18n 中英
// 成对;/config 与 /doctor 的诊断行共用,不各抄一份。
std::string ApprovalModeStartSourceText(const ApprovalModeStart& start);

// 补全候选:slash 命令名 + 一句话说明,由调用方(console_input.cpp)从
// cli::slash_commands 现有的命令定义转换而来,核心层自己不认得任何具体
// 命令名字,不写第二份命令清单。
struct CompletionCandidate {
    std::string name;         // 完整命令词,比如 "/model"
    std::string description;  // 一句话说明,提示行展示用
};

// 补全候选的来源转换口在接线层(console_input.hpp 的
// BuildSlashCompletionCandidates()):由 AllSlashCommands() 现转一份
// std::vector<CompletionCandidate>,空闲 SharedEditor() 与流式监听线程的
// 本地编辑器共用,核心层自己不认得任何具体命令名字,不写第二份命令清单。

// 二级(子命令)补全候选,按一级命令词分组:多级 Tab 补全单。command 是
// 一级命令词(小写、带 '/'，比如 "/provider"),subcommands 是该命令的子
// 命令补全候选(CompletionCandidate::name 不带 '/'，比如 "switch")。查无
// 该命令 = 没有二级补全,Tab 在它的参数区维持"不动"的老规矩。来源转换口
// 同上,在 console_input.hpp 的 BuildSlashSubcommandCompletionCandidates()
// (由 slash_commands 的 AllSlashSubcommandGroups() 现转),核心层自己不认得
// 任何具体子命令词。
struct SlashSubcommandGroup {
    std::string command;
    std::vector<CompletionCandidate> subcommands;
};

// 单码点显示宽(Unicode emoji 治理单 P1 起由 grapheme.cpp 的共享表供数,
// 内嵌 Unicode 15.1 紧凑区间):CJK 统一表意、假名、韩文音节、全角标点、
// emoji 呈现区段按 2 列;组合附标/VS15/VS16/ZWJ/肤色修饰按 0 列(零宽跟
// 随者);孤立区域指示符按 1 列;其余按 1 列。注意:字素簇整簇列宽(旗帜
// 配对两列、keycap 两列、VS16 升两列)不是成员单宽之和,整簇量宽必须用
// DisplayWidth/ClusterDisplayWidth,不许拿本函数逐码点自算。
int CharDisplayWidth(char32_t codepoint);
using text::DisplayWidth;

// UTF-8 版本的显示宽度:内部解码成码点按 DisplayWidth 算。0.17.0 状态行
// 分段截宽用(先算模式段占了几列,剩余宽度才轮到信息段),跟
// TruncateUtf8ToDisplayWidth 同一套解码,不另写一份。
using text::DisplayWidthUtf8;

// 手写 UTF-32 -> UTF-8 编码,不依赖 Win32 API,核心层和终端层共用
// (核心层的 RenderState::line 按码点存,真要写到控制台/拼回 std::string
// 结果时需要转回 UTF-8)。
std::string Utf32ToUtf8(const std::u32string& text);

// UTF-8 -> UTF-32 解码(0.28.x 取回排队消息装回编辑 buffer 用)。输入都
// 是本程序自己拼的 UTF-8,非法序列按"跳过一个字节"处理,与
// TruncateUtf8ToDisplayWidth 的取舍一致。
using text::Utf8ToUtf32;

// 按显示宽度截断:从头开始按字素簇累加显示宽度,一旦下一簇会让累计宽度
// 超过 max_width 就整簇不要——绝不把一个占 2 列的宽字符切成半个字宽,
// 也不在组合序列(ZWJ/肤色/附标)中间下刀、不留孤儿零宽在尾巴。
// max_width <= 0 给空串。终端层"保证物理上永不折行"的截断落在这个纯
// 函数上,可以脱离控制台单测。
std::u32string TruncateToDisplayWidth(const std::u32string& text, int max_width);

// UTF-8 版本:内部解码成码点、按上面那个函数截断、再编码回 UTF-8。专给
// hint_lines(本来就是 UTF-8 std::string,可能夹汉字)截断用,不用另写一份
// 逻辑。遇到非法字节序列按"跳过这一个字节"处理,不中断——对内部自己拼出来
// 的字符串够用,不是给外部不可信输入准备的严格校验器。
std::string TruncateUtf8ToDisplayWidth(const std::string& utf8, int max_width);

// 按显示宽度折行(软换行):逐字素簇累加显示宽,下一簇会让本行累计宽
// 超过 max_width 就断开另起一行——绝不切半个宽字、不拆组合序列(同
// TruncateToDisplayWidth 的规矩);遇到 '\n' 强制断。恰满一行之后的零宽
// 附标仍收进当前行,不会被挤到下一行拆开簇。字符级断(CJK 友好),
// 不做英文单词边界这类启发式。返回的每段显示宽度都 <= max_width;唯一例外
// 是单个字符本身就比 max_width 宽(比如 max_width=1 碰上个 CJK 字),那种
// 情形该字独占一行(宽度可能略超 max_width),已是保内容不丢的最小代价。
// max_width <= 0 给空 vector。空文本也给空 vector(不产空行)。
std::vector<std::u32string> WrapToDisplayWidth(const std::u32string& text, int max_width);

// UTF-8 版本:内部解码成码点、折行、再编码回 UTF-8。非法字节按"跳过一个
// 字节"处理,同 TruncateUtf8ToDisplayWidth。
std::vector<std::string> WrapUtf8ToDisplayWidth(const std::string& utf8, int max_width);

// 折完再限帽:行数超过 max_lines 就只留前 max_lines 行,末行先截短(给标记
// 留足宽度)再尾补 " …" 省略号标记——标记必可见,不会被挤掉。空文本折完
// 保底一行空串,调用方面板照画一行,与单行时代口径一致;max_lines <= 0 当
// 1。问话面板多行化(0.26.80)用:问话再长也有帽,帽外全文仍可从事件账/
// 非交互路径看。
std::vector<std::string> WrapUtf8ToDisplayWidthCapped(const std::string& utf8, int max_width,
                                                      int max_lines);

// 编辑行超宽时的可视窗口:保证光标所在列落在窗口内,绝不让编辑行折行。
// content_width <= 0 时给空窗口。取舍见 console_input.cpp 里调用处的注释——
// 每帧独立按当前光标位置重算窗口,不跨帧持久化滚动偏移。
struct EditLineWindow {
    std::u32string text;                 // 窗口内的可见文本
    std::size_t cursor_display_col = 0;  // 光标在窗口内(不是整行里)的显示列
};
EditLineWindow ComputeEditLineWindow(const std::u32string& line, std::size_t cursor, int content_width);

struct EditorImageAttachment {
    int display_index = 1;  // 1-based: [Image #1]
    std::string sha256;
    std::string filename;
    std::string media_type;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::size_t byte_size = 0;
};

struct AttachImageResult {
    bool attached = false;
    bool deduplicated = false;
    int display_index = 0;
};

// 每次 HandleKey()/CurrentRenderState() 之后吐出来的"这一刻该怎么画"。
// 终端层拿这个重画:定位到编辑区域起始行、清行、按 line 重写、把光标定位
// 到 cursor_display_col 那一列、hint_lines 非空就在下面逐行展示(每个元素
// 一个逻辑行,终端层负责按控制台实际宽度截断,核心层不折行、不猜宽度)。
struct RenderState {
    // UI-A(0.11.0)多行 composer:编辑区从一行升级成 N 行。lines 至少一个
    // 元素(空 composer 就是一个空串);cursor_row/cursor_col 是光标落在第几
    // 行、行内第几个码点。单行场景 lines.size()==1,跟升级前完全一个样。
    std::vector<std::u32string> lines{std::u32string()};
    std::size_t cursor_row = 0;
    std::size_t cursor_col = 0;

    // 兼容字段:line 是全部行拼 '\n' 的整体内容(Enter 提交后终端层转
    // UTF-8 返回的就是它);cursor 是光标在这个拼接串里的码点位置。单行场景
    // 两者跟升级前语义分毫不差,老单测原样过。
    std::u32string line;
    std::size_t cursor = 0;
    std::size_t cursor_display_col = 0;  // 光标在"当前行"里的显示列宽(CJK/emoji 按 2 算),终端层定位光标直接用这个
    std::vector<std::string> hint_lines;  // line 以 / 开头时,匹配的命令逐行列出;不需要显示就是空 vector
    // 0.16.0 slash 候选菜单直选:当前被选中的候选下标(菜单选择态或 Tab 轮转
    // 里那个,标记已经打进 hint_lines 的 "> " 前缀了,这个字段是给单测/上层
    // 断言用的镜像);-1 = 没有选中任何一个。
    int selected_index = -1;
    // UI-D(0.16.0):三个"转发给应用层"的按键请求。核心层不认识 transcript,
    // 只负责在 composer 模式下把键翻成语义;终端层看到非零就调
    // SetTranscriptUiHandler 注册的回调,重画的活全在 main.cpp。
    bool toggle_expand_requested = false;  // Ctrl+O:紧凑/详细切换
    bool focus_view_requested = false;     // Ctrl+E:聚焦查看焦点条目
    int focus_move = 0;   // 焦点移动请求:+1 往旧走、-1 往新走(0.17.0 起只在焦点态
                          // 内产生,外加"空 composer Tab 进焦点态"那一下的 +1)
    // 0.17.0 键位矫正:焦点态是显式模式——空 composer 按 Tab 进入(同时发
    // focus_move=+1 选最近条目),态内 Tab=往旧、Shift+Tab=往新(不切档),
    // ESC/Enter 退出回编辑,其余按键先退出再按原语义处理。这个字段是"这一
    // 帧之后焦点态开没开"的镜像,给单测/终端层断言用。
    bool focus_active = false;
    bool submitted = false;              // Enter:line 是这一行最终提交的内容
    bool cleared = false;                // Ctrl+C 清空了非空行,留在同一次 ReadLine 里继续编辑
    bool eof_requested = false;          // Ctrl+D,或 Ctrl+C 在空行按下:整个读取应该当 EOF 处理
    bool mode_changed = false;           // 这一次事件是不是 ShiftTab 触发的模式切换
    bool esc_pressed = false;            // M10:这一下是不是 Esc 触发的(空闲态清行;终端层若在"确认
                                          // 提示"模式下读,看到这个直接把整次 ReadLine 当拒绝处理)
    ConfirmMode mode = ConfirmMode::Confirm;
    // 当前输入框中存活的待发送图片附件(按在正文中的引用顺序排列)。
    std::vector<EditorImageAttachment> active_images;
    // Enter 提交当帧携带的绑定图片附件。
    std::vector<agent::BoundImageAttachment> submitted_images;
    // 本次操作因相同图片(SHA-256 相同)触发去重时记录既有序号(如 1 表示 [Image #1])。
    std::optional<int> deduplicated_image_index;
};

class LineEditorCore {
public:
    // slash_candidates 是全部 slash 命令的补全候选,subcommand_candidates 是
    // 按命令分组的二级(子命令)补全候选,构造时各传入一次(调用方从
    // slash_commands 现有定义转换过来,核心层不重复定义)。
    explicit LineEditorCore(std::vector<CompletionCandidate> slash_candidates = {},
                             std::vector<SlashSubcommandGroup> subcommand_candidates = {});

    // 会话运行中会安装/停用 workflow alias。新一轮读取前换入最新候选，
    // 保留历史与确认档，只清掉依赖旧候选的菜单/Tab 状态。
    void SetSlashCandidates(std::vector<CompletionCandidate> slash_candidates);

    // 二级(子命令)补全候选同理:命令词汇变化(i18n 语言切换等)后重传一份,
    // 清掉依赖旧候选的菜单/Tab 状态。
    void SetSlashSubcommandCandidates(std::vector<SlashSubcommandGroup> subcommand_candidates);

    // 开始读新的一行:清空行缓冲、光标、Tab 补全会话状态、历史浏览位置
    // (回到"底部");历史列表本身和确认模式是会话级的,跨多轮 BeginLine()
    // 保留,这里不碰。
    //
    // composer=true 是 UI-A 的多行 composer 模式(只有 main.cpp 的 `> ` 主
    // 提示符走这一档):NewLine(Alt/Shift+Enter)插换行、Enter 全发、全空白
    // composer 不发送。composer=false(默认)保持升级前的单行语义一字不变:
    // NewLine 等同 Enter、空行 Enter 照样提交(确认提示 [y/a/N] 靠空行当
    // 拒绝、/model 编号选择靠空行选默认项,这两条不能破)。
    void BeginLine(bool composer = false);

    // 喂一个按键事件,返回喂完这一下之后该怎么画。
    RenderState HandleKey(const KeyEvent& event);

    // 不喂新事件,只是想拿"当前状态该怎么画"(BeginLine() 之后、还没敲任何键
    // 时,终端层用这个画出空行 + 提示符)。
    RenderState CurrentRenderState() const;

    // 0.28.x 排队消息取回编辑:把一段完整正文(多行按 '\n' 拼接)装进编辑
    // 区,光标落到末尾,补全/菜单/粘贴续跑状态一并清零——"取回排队消息"
    // 与"手敲新消息"从这一刻起走同一套光标/退格/粘贴/软换行能力,而不是
    // 塞进一只只会尾删的临时 buffer。历史浏览位也复位(取回的不是历史)。
    void LoadText(const std::u32string& joined);

    // 0.30.x 外部编辑器读回/提及插入:同 LoadText,但光标按拼接串里的
    // 码点下标落位(编辑器回来光标留在原处;@ 词元替换后光标落词元尾)。
    // cursor 越界按末尾算。
    void LoadTextWithCursor(const std::u32string& joined, std::size_t cursor);

    // ---- 图片附件原子占位符([Image #N])操作口 ----
    // 在当前光标处插入一枚图片附件占位符(相同 SHA-256 已在当前草稿中时自动去重)。
    AttachImageResult InsertImageAttachment(const agent::CachedUserImage& image,
                                            bool append_trailing_space = false);
    // 找出当前光标在原始行缓冲上的 @ 词元(不破坏同行已有的图片/粘贴 token)。
    std::optional<MentionToken> CurrentMentionToken() const;
    // 把当前光标处的 @ 词元替换为普通文件提及文本(保留同行所有既有图片/粘贴 token)。
    bool ReplaceActiveMentionWithText(const std::string& insertion);
    // 把当前光标处的 @ 词元直接折叠替换为图片附件占位符 [Image #N]。
    AttachImageResult ReplaceActiveMentionWithImage(const agent::CachedUserImage& image,
                                                    bool append_trailing_space = true);
    // 在当前光标处直接追加一段普通文本(不覆盖已有图片 token)。
    void InsertPlainText(std::string_view utf8_text);
    // 当前草稿中存活的全部待发送图片附件(按出现顺序)。
    std::vector<EditorImageAttachment> ActiveImageAttachments() const;
    std::vector<agent::BoundImageAttachment> ActiveBoundAttachments() const;

    void set_auto_fold_inline_images(bool enabled) { auto_fold_inline_images_ = enabled; }
    void set_image_store(agent::UserImageStore* store) { image_store_ = store; }

    // 忙闲切换与多页切换共用的无损草稿快照:保留全文、码点光标位,以及超千字
    // 折叠粘贴("[已粘贴 N 字符]")和图片占位("[Image #N]")的原始 token 行。
    struct DraftSnapshot {
        std::string text;
        int cursor_chars = -1;  // -1 = 默认落末尾;>=0 = 精确码点下标(含 0)
        std::vector<std::u32string> raw_lines;
        std::size_t raw_row = 0;
        std::size_t raw_col = 0;
        std::vector<std::u32string> pasted_contents;
        std::vector<EditorImageAttachment> image_attachments;

        bool empty() const { return text.empty(); }
    };

    DraftSnapshot ExportDraft() const;
    void ImportDraft(const DraftSnapshot& draft);

    // 方向键直选菜单(单行 / 开头按 ↓ 进入)开关,默认开。忙碌排队输入框
    // (TurnInputListener 的本地编辑器)关掉:流式期间 Up/Down 分给代理面
    // 板、排队条目编辑与历史浏览,方向键直选不硬塞进来(忙碌 Tab 单规格五);
    // Tab 补全/轮转不受这只开关影响。编辑器级能力开关,跨 BeginLine 存活。
    void set_menu_selection_enabled(bool enabled) { menu_select_enabled_ = enabled; }

    ConfirmMode confirm_mode() const { return confirm_mode_; }

    // 0.17.0:终端层在"焦点导航请求没被应用层消费"(比如 transcript 是空
    // 的)时调,把焦点态退掉——不然核心层还当自己在焦点态里,下一下
    // Shift+Tab 会被当成焦点移动而不是切档,状态机跟屏幕对不上。
    void ExitFocusMode() { focus_mode_ = false; }
    bool focus_mode() const { return focus_mode_; }
    // 外部强制设定确认模式(比如 --yes 等价于起手切到 Yolo)。不算"切换",
    // 不会在下一次渲染里置 mode_changed。
    void set_confirm_mode(ConfirmMode mode) { confirm_mode_ = mode; }

    // 历史列表当前有多少条,单测用来断言"Enter 提交后历史真的记了一条"。
    std::size_t history_size() const { return history_.size(); }

private:
    struct TabCycleState {
        std::vector<std::string> matches;
        int index = -1;
        std::u32string suffix;
        std::u32string prefix;
        const SlashSubcommandGroup* group = nullptr;
    };

    struct MenuSelectionState {
        std::vector<std::string> matches;
        int index = 0;
        std::u32string suffix;
    };

    struct PasteRunState {
        std::size_t token_index = 0;
        std::u32string content;
    };

    struct HistoryEntry {
        std::u32string raw_joined;
        std::vector<std::u32string> pasted_contents;
        std::vector<EditorImageAttachment> image_attachments;
    };

    std::vector<CompletionCandidate> slash_candidates_;
    std::vector<SlashSubcommandGroup> subcommand_candidates_;

    std::vector<std::u32string> lines_{std::u32string()};
    std::size_t row_ = 0;
    std::size_t col_ = 0;
    bool composer_ = false;

    static constexpr std::size_t kHistoryCapacity = 100;
    std::vector<HistoryEntry> history_;
    std::optional<std::size_t> history_index_;
    HistoryEntry draft_;

    std::optional<TabCycleState> tab_cycle_;
    std::optional<MenuSelectionState> menu_selection_;
    bool menu_select_enabled_ = true;
    std::atomic<ConfirmMode> confirm_mode_{ConfirmMode::Confirm};
    bool focus_mode_ = false;

    void ResetHistoryBrowsing();
    void InsertChar(char32_t ch);
    void InsertPaste(const std::string& text, std::size_t replace_before = 0);
    void InsertNewLine();
    void DeleteBackward();
    void ClearBuffer();
    void LoadJoined(const std::u32string& joined);
    void LoadHistoryEntry(const HistoryEntry& entry);
    void MoveHistory(bool up);
    void HandleTab();
    void CompleteToCandidate(const std::u32string& prefix, const std::string& name, const std::u32string& suffix);
    RenderState BuildRenderState(bool submitted, bool cleared, bool eof_requested, bool mode_changed) const;
    std::vector<std::string> MatchingCandidateNames(const std::u32string& word) const;
    const SlashSubcommandGroup* FindSubcommandGroup(const std::u32string& command_word) const;
    std::vector<std::string> MatchingSubcommandNames(const SlashSubcommandGroup& group,
                                                       const std::u32string& word) const;
    std::vector<std::string> BuildHintLines(const std::vector<std::string>& matches, int selected_index,
                                             const SlashSubcommandGroup* group = nullptr) const;

    agent::UserImageStore& EffectiveImageStore() const;
    std::optional<std::size_t> FindActiveImageSlotBySha(std::string_view sha256) const;
    int AllocateNextImageDisplayIndex() const;
    void PruneUnreferencedImages();
    void TryFoldInlineImagesInBuffer();
    void TryFoldInlineImagesOnRow(std::size_t r);

    std::vector<std::u32string> pasted_contents_;
    std::optional<PasteRunState> paste_run_;
    std::vector<EditorImageAttachment> image_attachments_;
    mutable std::optional<int> pending_dedup_index_;
    bool auto_fold_inline_images_ = true;
    agent::UserImageStore* image_store_ = nullptr;

    std::u32string ExpandPasteTokens(const std::u32string& text) const;
    std::u32string DisplayPasteTokens(const std::u32string& text) const;
};

}  // namespace lubancode::cli
