// 平台抽象层:控制台/终端(v0.20.x 跨平台单)。
//
// 接口从现有 Windows 代码提炼——cli/console_input.cpp 的
// GetConsoleScreenBufferInfo/SetConsoleCursorPosition/FillConsoleOutputCharacterW/
// ReadConsoleInputW 那套、cli/theme.cpp 的 VT 探测、main.cpp 的
// TranscriptPainter/StreamBodyTracker 锚点记账,全部收拢到这几个原语上;
// 业务层(console_input/main/theme)只认这里,不再直接碰 windows.h。
//
// 坐标约定:统一 0 基,(x, y) = (列, 行)。Windows 下 height 是控制台缓冲区
// 总高(dwSize.Y,含回滚),y 是缓冲区绝对行号;POSIX 下 height 是可视
// 窗口行数(TIOCGWINSZ),y 是窗口内行号(DSR 6n 应答,转成 0 基)。两边
// 的"锚点 + 探底滚屏"算法在各自坐标系里同样成立:写到最后一行会整体
// 上滚,调用方(EnsureRoomForRows 那套账)自己滚够、自己修正锚点。
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>

#include "platform/input_recovery.hpp"  // SurrogatePairState:逐键 UTF-16 代理对配对(纯状态机)

#ifndef _WIN32
#include <termios.h>
#endif

namespace lubancode::platform {

// ---------------------------------------------------------------------------
// 探测
// ---------------------------------------------------------------------------

// stdin 是不是挂着一个真控制台/终端(不是管道、不是重定向的磁盘文件)。
bool StdinIsInteractive();

// stdout 探测 + VT 开启:Windows 下顺手把 ENABLE_VIRTUAL_TERMINAL_PROCESSING
// 打开(搬自 cli/theme.cpp 的 DetectConsoleCapability);POSIX 真终端天然
// 支持 ANSI,vt_enabled 恒真。
//
// 三档能力分开建模(终端思考活动条单):is_console(是不是真控制台)、
// vt_enabled(吃不吃 VT 转义)、sync_output(DEC 2026 同步输出)各是各的
// 事,不得拿 vt_enabled 代替同步输出能力。这份被动探针只答前两档——
// sync_output 要向终端主动发问,走 ProbeSyncOutputSupport(),这里恒 false
// 占位。
struct StdoutConsoleProbe {
    bool is_console = false;
    bool vt_enabled = false;
    bool sync_output = false;  // 恒 false:被动探针不问终端,主动结论在 ProbeSyncOutputSupport
};
StdoutConsoleProbe ProbeStdoutConsole();

// DEC 2026 同步输出的主动一问:发 DECRQM(`CSI ?2026 $ p`)问终端认不认
// 这枚私有模式,应答 DECRPM(`CSI ?2026;Ps $ y`):Ps=0 是"不认得",
// 1..4 是"认得"(set/reset/permanently set/permanently reset)。答过话就是
// 确定性结论,进程内缓存;问不出(输入锁没抢到,监听线程/编辑器正读键)
// 这轮不缓存、下轮再问。答不上/夹着用户按键,一律当不支持——认不出就
// 写不知,不静默假装支持(应答里夹带的用户按键按原序还回,一个不丢)。
// 只在真控制台且 VT 已开时发问(VT 不开的宿主会把查询串当正文印出来);
// 管道/重定向直接 false。调用方注意:应答走 stdin,与按键混流,须在输入
// 队列安静时问(交互会话开场已预热,见 RunInteractiveSession)。
bool ProbeSyncOutputSupport();

// 原地重画的选路计划(终端思考活动条单·P0 治根;单 2 二轮按 8.2 裁决重裁):
// 绘制方(忙路 footer/空闲 composer)据这份计划决定走哪条路——
//   vt_batch=true:VT 批,定位/擦行/正文/归光标攒成一段字节一次写出;
//   sync_output=true:批外包 `CSI ? 2026 h/l`;
//   native_rows=true:Windows 真 console,行级重画走 WriteConsoleOutput 直写
//   (vt_batch 恒 false 时的正路;管道/重定向没有缓冲区可直写,恒 false)。
struct InlineRepaintPlan {
    bool vt_batch = false;
    bool sync_output = false;
    // 扫光档位门(思考活动条扫光复活单):逐字扫光只在"整行直写、光标
    // 一步不挪"的原生档跑才有意义——VT 批内 CUP 会搬光标(一轮病根),
    // 降级档维持静态蓝点+秒钟。footer 在 BeginStreamFooter 探一次存住。
    bool native_rows = false;
};
// 选路规矩(8.2 二轮重裁,"2026 保护光标"的前提已被实验否定):
//   8.1 取证实锤——conhost 手搓 DECRQM 答 `CSI ?2026;2$y`(认得 2026),
//   driver 高频轨迹(几十 kHz)仍录得每秒换帧时光标真实经过活动行行首再
//   回输入行:conhost/WT 对 2026 的实现只缓冲文本渲染,不缓冲光标位置,
//   VT 批内 CUP 照样把 buffer 光标搬去活动行。故:
//   Windows 真 console -> vt_batch 恒 false:行级重画走原生 WriteConsoleOutput
//                         直写(WriteNativeRow,字符+属性按坐标一次落,光标
//                         原地不动),footer 帧序列里不再有 CUP;
//   POSIX              -> 没有原生缓冲区 API,保留 VT 批低频档(真状态变化
//                         才落帧),批内 CUP 的中间态风险已知并接受——动画
//                         已撤,一秒至多一帧,肉眼可忍;确认 2026 的终端照包
//                         (文本撕裂它还是防得住的)。
// 能力探测(ProbeStdoutConsole/ProbeSyncOutputSupport)照旧保留:POSIX 选
// 路还要用 sync 结论,Windows 侧留作诊断档案——只是选路不再信"2026=原子"。
InlineRepaintPlan PlanInlineRepaint(const StdoutConsoleProbe& probe);

// ---------------------------------------------------------------------------
// 原生行直写(单 2 二轮·8.2):Windows 真 console 上 footer 行级重画的正路
// ---------------------------------------------------------------------------

// 一个单元格 = 一个字符 + 一份 16 色属性。attr 的低 8 位是颜色位,取值与
// Windows 控制台的 FOREGROUND_*/BACKGROUND_* 完全同值(见 console_win.cpp
// 的 static_assert);attr==0 是"默认属性"记号,WriteNativeRow 落盘时换成
// 控制台当前默认(黑底上请求"纯黑前景"本就与默认不可分,footer 行从不请
// 求,撞了也不亏)。高 10 位可携带宽字半格旗标(kNativeCellLeading/
// kNativeCellTrailing),与 COMMON_LVB_LEADING_BYTE/TRAILING_BYTE 同值。
constexpr std::uint16_t kNativeFgBlue = 0x01;
constexpr std::uint16_t kNativeFgGreen = 0x02;
constexpr std::uint16_t kNativeFgRed = 0x04;
constexpr std::uint16_t kNativeFgIntensity = 0x08;
constexpr std::uint16_t kNativeBgBlue = 0x10;
constexpr std::uint16_t kNativeBgGreen = 0x20;
constexpr std::uint16_t kNativeBgRed = 0x40;
constexpr std::uint16_t kNativeBgIntensity = 0x80;
constexpr std::uint16_t kNativeCellLeading = 0x0100;  // 宽字前半格
constexpr std::uint16_t kNativeCellTrailing = 0x0200;  // 宽字后半格

struct NativeRowCell {
    char32_t ch = U' ';
    std::uint16_t attr = 0;  // 0 = 默认属性(落盘时替换);否则为颜色位|半格旗标
};

// 把 cells 从缓冲区坐标 (x, y) 起整行直写进控制台(Windows: WriteConsole
// OutputW 的 CHAR_INFO 块)。字符与属性一次落,**全程不碰光标**——这正是
// 8.2 裁决要的原生行写入:CUP 从帧序列里清出去,buffer 光标一步不挪。
// 返回 false = 这台宿主没有原生路(POSIX 无缓冲区 API/Windows 下 stdout
// 不是真控制台/写失败),调用方退各自的兜底写路。
// cells 应当已经铺满整行的清写宽度(尾部空格补齐,构建器 BuildNativeRow
// Cells 负责包办);越出缓冲区的部分自动按交集裁剪,交集为空不算失败。
bool WriteNativeRow(int x, int y, const NativeRowCell* cells, int cell_count);

// 真控制台此刻的显示宽度(列数),查 stdout。探测不到返回 std::nullopt,
// 调用方按 80 列兜底。
std::optional<int> ConsoleWidth();

// stdin 字节流的进程级所有权。POSIX 的按键与 DSR 光标应答走同一条
// 输入流，逐键编辑器、后台监听和 GetScreenInfo 必须共用这把锁；Windows
// 也走同一接口，免得 cli 层另养一把平台外的锁。
//
// 用 recursive_timed_mutex 有两层缘故：逐键编辑器会持锁调用
// GetScreenInfo，同线程须能重入；流式画屏彼时已持 stdout 锁，若前台菜单
// 正攥着输入锁，DSR 查询只候一小会儿便退，不能反向等成死锁。
std::recursive_timed_mutex& ConsoleInputMutex();

// 流式期间的原地重画(TranscriptPainter 工具条目改写、StreamBodyTracker
// markdown 收束重画)在这个平台上开不开。Windows 用控制台 API 真探；
// POSIX 真终端发一次 DSR 实探，答得上才开。DSR 与按键的输入争用由
// ConsoleInputMutex 串开，探不到便退回纯流式，信息不丢。
bool SupportsScreenRepaint();

// ---------------------------------------------------------------------------
// 屏幕(光标/清行)
// ---------------------------------------------------------------------------

struct ScreenInfo {
    int width = 0;     // 缓冲区宽(列)
    int height = 0;    // Windows: 缓冲区总高;POSIX: 窗口行数(见文件头坐标约定)
    int cursor_x = 0;  // 光标列,0 基
    int cursor_y = 0;  // 光标行,0 基
    int viewport_x = 0;  // Windows 可视窗口左上角在缓冲区里的坐标;POSIX 恒 0
    int viewport_y = 0;
    int viewport_height = 0;  // 可视窗口行数;0 = 未知(调用方兜底用 height)
};

// 拿不到(非真控制台、查询失败)返回 std::nullopt,调用方这一帧放弃定位。
std::optional<ScreenInfo> GetScreenInfo();

void SetCursorPos(int x, int y);

// 清屏 + 清回滚缓冲(VT `\x1b[H\x1b[2J\x1b[3J`):光标归位、可见区清空、
// 历史回滚一并抹掉——对齐 Claude Code /clear 的"真清屏"体验。不探测
// is_console/VT 支持,调用方(main.cpp)自己判断要不要在非真终端/管道场景
// 跳过(ANSI 转义混进管道输出会污染脚本消费者)。
void ClearScreen();

// 从 (x, y) 起把 count 个单元格清成空格(不动光标语义:调用方随后总会
// SetCursorPos,不依赖清行后的光标位置)。
void ClearRowFrom(int x, int y, int count);

// 同上,但连字符属性(背景色等)一起还原成当前默认——CollapseBoxOnSubmit
// 擦框用,免得主题色的残底留在屏上。
void ClearRowHardFrom(int x, int y, int count);

// 把可视窗口往下平移 rows 行(内容一个字节不动,缓冲区绝对行号全部保真)。
// 经典 conhost 长缓冲里"绝对定位画帧画到窗口底下"全靠它救——写换行只会
// 在缓冲区末尾滚内容,救不了窗口中间的视野。返回实际平移的行数(贴到
// 缓冲区底就停);POSIX 无此原语(窗口即缓冲),恒 0。
int PanViewportDown(int rows);

// 读缓冲区绝对行 row 的可见文本(行尾空格剥掉),改宽残帧清扫用:改宽后
// conhost 重排旧行,按模型算出来的旧帧位置可能对不上真实落点,须现读
// 现比对才能把"冻结的活动行"这类残影扫净。读不到(非真控制台/越界/
// 查询失败)返回 std::nullopt;POSIX 无缓冲区可读,恒 nullopt(清扫自然
// 退化为模型路,行为不劣化)。
std::optional<std::string> ReadRowText(int row);

// ---------------------------------------------------------------------------
// 逐键输入
// ---------------------------------------------------------------------------

// 语义化按键,跟 cli::KeyKind 一一平行(platform 不依赖 cli,镜像一份)。
// None = 消费了一个底层事件但没有可用按键(修饰键、鼠标/窗口事件、半个
// 代理对/转义序列……),调用方 continue 即可。
struct KeyInput {
    enum class Kind {
        None,
        Char,  // ch 有效(Unicode 码点)
        Paste,  // text 是 bracketed paste 捕获的完整 UTF-8 内容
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
        NewLine,  // Alt+Enter / Shift+Enter / Ctrl+J(POSIX: ESC+CR、CSI 27;2/3;13~、CSI 13;2/3u、0x0a)
        // 0.28.x 排队消息"取回编辑":Shift+Left(VK_LEFT+SHIFT_PRESSED / CSI 1;2D)
        // 与备用的 Ctrl+Left(CSI 1;5D)。编辑器本身没有"按词选择"语义,别处
        // 收到这两个键一律当普通 Left 处理(console 层 MapKey 的缺省映射),
        // 只有"composer 空、队列非空、非编辑态"那一处才当取回键(纯函数
        // ShouldRecallQueuedMessage 钉规矩,见 cli/queue_model.hpp)。
        ShiftLeft,
        CtrlLeft,
        CtrlC,
        CtrlD,
        CtrlO,
        CtrlE,
        // 会话选择器 Ctrl+T:看所选会话的转录浮层(开/收都在 picker 这一处
        // 消费,别处按死键处理,跟 Ctrl+O/Ctrl+E 的规矩一样)。
        CtrlT,
        // 0.28.x 子代理面板:Ctrl+X -> Ctrl+K 两段确认"停止全部代理"。
        // 只在面板这一处消费,别处按 Ctrl+X/Ctrl+K 仍是死键,跟升级前一样。
        CtrlX,
        CtrlK,
        // 0.30.x 多行历史边缘:Ctrl+P/Ctrl+N 是"上一条/下一条历史"的明确
        // 别名,不受多行光标位置影响(Up/Down 在多行里先走行间移动)。
        CtrlP,
        CtrlN,
        // 0.29.x 底栏自救:Ctrl+L 整屏重画(作废锚点、清可视区、从状态重建)。
        CtrlL,
        Esc,
        Delete,  // Del 键(排队待发消息浏览里"删当前项"用;两平台键序都认)
        // PageUp/PageDown(VK_PRIOR/VK_NEXT、CSI 5~/6~):会话选择器翻页用。
        // 只在 SessionPicker 一处消费,别处按死键处理,跟升级前一样。
        PageUp,
        PageDown,
    };
    Kind kind = Kind::None;
    char32_t ch = 0;
    std::string text;
    std::size_t replace_before = 0;  // Paste:先撤掉光标前多少个码点，再放附件
    // Paste 专用(Unicode/emoji 治理单 §3.5/§9.3):这枚粘贴没等到结束标记
    // (总时限/空闲期限/大小上限/停止请求所致),已收正文保留交付,调用方
    // 据此打一行截断告知。不自动提交——提交永远走用户自己的 Enter。
    bool truncated = false;
    // 修饰键标志(交互抛光总账:keymap 和弦层)。只对 Kind::Char 有意义:
    // 平台层把 Ctrl+字母/Alt+字母 这类"没有专枚举"的组合按 Char 送出并
    // 置位修饰键;编辑器核心对带修饰的 Char 一律不当正文插入,键位分发层
    // (cli/keymap)拿它匹配和弦。专枚举键(CtrlC/CtrlO……)不置位——它们
    // 自带语义,别处不该再当和弦二次匹配。
    bool ctrl = false;
    bool alt = false;
    bool shift = false;
};

// 原始逐键模式的进入/退出(RAII)。Windows: SetConsoleMode 关掉
// ENABLE_LINE_INPUT/ECHO_INPUT/PROCESSED_INPUT;POSIX: termios 关掉
// ICANON/ECHO/ISIG(Ctrl+C 变成可读按键,对齐 Windows 关 PROCESSED_INPUT
// 的语义)。ok() 为假表示进不去(非标准终端),调用方退回整行读入。
class RawInputScope {
public:
    RawInputScope();
    ~RawInputScope();

    RawInputScope(const RawInputScope&) = delete;
    RawInputScope& operator=(const RawInputScope&) = delete;

    bool ok() const { return ok_; }

private:
    bool ok_ = false;
#ifdef _WIN32
    unsigned long original_mode_ = 0;
#else
    struct termios original_termios_ {};
#endif
};

// 读一个底层输入事件,翻成语义按键。阻塞;返回 std::nullopt = EOF/读失败。
// Kind::None = 这个事件没产出按键(调用方 continue)。一次调用最多消费
// "一个"底层事件(Windows: 一条 INPUT_RECORD;POSIX: 一个按键的字节序列)
// ——后台监听线程靠这一点做到"读一下就放锁",绝不长期攥着输入流。
//
// 有跨事件状态(Windows 的 UTF-16 代理对配对),所以是个类;每段读取
// 逻辑(一次 ReadLine 调用、一条监听线程)各建各的实例。
class KeyReader {
public:
    // 停止口径(Unicode/emoji 治理单 §9.3):监听线程 Stop() 置旗后 join,
    // 长等待路径(bracketed paste 半包)每个等待切片看一眼这枚旗,见旗即
    // 弃等待、按截断收场返回——join 不必干等满期限。空指针 = 无停止口径
    // (空闲 composer 等读取照旧,等待本身也有上限)。
    void set_cancel_flag(const std::atomic<bool>* flag) { cancel_flag_ = flag; }

    std::optional<KeyInput> ReadOne();

    bool CancelRequested() const {
        return cancel_flag_ != nullptr && cancel_flag_->load(std::memory_order_acquire);
    }

private:
    SurrogatePairState surrogate_pair_;  // 逐键 UTF-16 代理对账;POSIX 下闲置
    const std::atomic<bool>* cancel_flag_ = nullptr;
    std::wstring rapid_text_run_;                     // Windows:高速到达、尚未遇到编辑键的正文
#ifdef _WIN32
    // 仅 console_win.cpp 用;POSIX 下编译掉——平凡类型闲置会报
    // -Wunused-private-field(rapid_text_run_ 非平凡,构造/析构即"使用",不报)。
    std::size_t rapid_char_count_ = 0;
    std::uint64_t last_text_tick_ = 0;
    std::wstring recent_paste_prefix_;
    std::uint64_t last_paste_tick_ = 0;
#endif
};

// 监听线程探测:timeout_ms 内 stdin 有没有输入事件可读(只问不消费)。
bool WaitForKeyEvent(int timeout_ms);

// M10 监听线程的会话档位:两边都须进逐键、无回显模式。Windows 虽用
// ReadConsoleInputW,但 ENABLE_LINE_INPUT/ECHO_INPUT 留着时字符仍会等回车
// 才放行,还会被控制台自行画到 footer 光标处;POSIX 同理受 termios 行规程
// 管。RAII 进出,监听收场后原样恢复。
class KeyListenScope {
public:
    KeyListenScope();
    ~KeyListenScope();

    KeyListenScope(const KeyListenScope&) = delete;
    KeyListenScope& operator=(const KeyListenScope&) = delete;

private:
    bool active_ = false;
#ifdef _WIN32
    unsigned long original_mode_ = 0;
#else
    struct termios original_termios_ {};
#endif
};

// 整行读入的兜底(逐键模式进不去时用):Windows 用 ReadConsoleW 读宽字符
// 一整行再转 UTF-8(conhost 的行编辑器处理退格/输入法);POSIX 直接
// std::getline。EOF 返回 std::nullopt;行尾 \r\n 已剥掉。
std::optional<std::string> ReadLineCooked();

// 进程启动时的控制台编码初始化:Windows 把输入/输出代码页都设成 UTF-8
// (搬自 main.cpp 的 wmain);POSIX 天然 UTF-8,空操作。
void SetupConsoleUtf8();

// ---------------------------------------------------------------------------
// 控制台原语的测试替身注入口(按代理状态投影单 P0:混屏取证)
//
// 真实终端行为只有真终端才有;CI(管道 stdout)上原语全部降级——
// GetScreenInfo 空、SupportsScreenRepaint 假,坐标类断言无从谈起。这一口
// 让测试装一块"虚拟屏":GetScreenInfo/SetCursorPos/ClearRowFrom/
// PanViewportDown/ConsoleWidth 改走替身,整套既有写屏栈(StreamBodyTracker
// 的锚点账、TranscriptPainter 的原地改写、帧账原语)原封不动地跑在虚拟
// 屏上——写屏的坐标、次序、末帧内容全部可断言,不再只看最终字符串。
//
// 规矩:
//   - 只给测试用。生产路径永不安装;安装是进程级的,测试收尾必须
//     SetConsoleTestHooks({}) 拆掉,别把替身漏给同进程的其他册。
//   - SupportsScreenRepaint 每次调用先查替身(POSIX 侧有进程级缓存,
//     静态初始化后翻不回来,替身必须绕开缓存)。
//   - TermOut 的字节流另走 TerminalPort::Redirect;替身只管屏幕原语。
//     两配合即成"带坐标的写屏观察器"。
// ---------------------------------------------------------------------------
struct ConsoleTestHooks {
    // 空 std::function = 这一项不接管,走真实实现。
    std::function<std::optional<ScreenInfo>()> get_screen_info;
    std::function<void(int, int)> set_cursor_pos;
    std::function<void(int, int, int)> clear_row_from;      // (x, y, count)
    std::function<void(int, int, int)> clear_row_hard_from; // (x, y, count)
    std::function<int(int)> pan_viewport_down;              // rows -> 实际平移
    std::function<std::optional<int>()> console_width;
    std::function<std::optional<std::string>(int)> read_row_text;
    // SupportsScreenRepaint 的替身结论(没有函数,直接是布尔;false 时
    // 这一项也不接管——用 wants_screen_repaint 区分"没填"与"填 false")。
    bool wants_screen_repaint = false;
    bool override_screen_repaint = false;
    // 交互输入替身:让单测驱动 TurnInputListener + ReadLineKeyByKey 的完整忙闲交接。
    std::function<bool()> stdin_is_interactive;
    std::function<bool(int)> wait_for_key_event;
    std::function<std::optional<KeyInput>()> read_one_key;
    bool override_raw_input = false;
};

// 安装(整份替换);传默认值即拆净。读写内部有锁,但安装/拆卸应当只在
// 测试的 setup/teardown 做,不在渲染途中换屏。
void SetConsoleTestHooks(ConsoleTestHooks hooks);

namespace detail {
// 当前替身(没有装返回 nullptr)。热路径上一枚原子读。
const ConsoleTestHooks* ConsoleTestHooksIfAny();
}  // namespace detail

}  // namespace lubancode::platform
