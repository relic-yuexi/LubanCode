// POSIX 实现:终端原语。语义对齐 console_win.cpp——
//   探测:isatty;宽度/高度 ioctl TIOCGWINSZ;光标位 DSR("\x1b[6n" 问、
//   "\x1b[<row>;<col>R" 答);光标定位 CUP;清行 ECH(擦 n 格);逐键读
//   termios 原始模式 + ANSI 键序列解析(方向键 CSI A-D、Home/End、
//   Shift+Tab=CSI Z、Alt+Enter=ESC+CR、退格 0x7f/0x08、Ctrl 键低位码)。
//
// 转义序列/DSR 应答都走 stdin,跟用户按键混在同一条流里:所有从 stdin 读
// 字节的路径共用一个进程级的回压队列(PendingBytes)——DSR 等应答时读到
// 的用户按键先存进队列,KeyReader 下次优先从队列取,不丢键。队列只在
// 持有 platform::ConsoleInputMutex 的读取路径上被碰(编辑器循环、监听
// 线程抢锁后的单次读、DSR 查询),天然串行,不再加锁。
//
// 流式原地重画开不开,启动时用一次 DSR 真探。GetScreenInfo 发问到收答
// 全程攥 ConsoleInputMutex；监听线程只在真有键可读后才来抢锁，故不会
// 把 CPR 应答吃成用户输入。终端不答便退回纯流式。
//
// 验证状态:WSL Ubuntu 26.04(g++ 15.2)真机编译、单测通过;交互路径经
// 两道 pty 冒烟——script(1)(终端不答 DSR,验证 ws_col=0/无应答时降级到
// ReadLineCooked、exit 干净退出)和自制 DSR 应答探针(build/itest/
// pty_probe.py:答 \x1b[6n、敲 CJK/退格/ESC/exit,逐键重画与体面退出全
// 过)。真实终端模拟器上的长期交互体验、macOS 未经真机验证,待 CI 亮灯。
#include "platform/console.hpp"
#include "platform/csi_keys.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <mutex>
#include <string_view>
#include <utility>

#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace lubancode::platform {

namespace {

// DSR 等应答时"顺手"读到的用户按键,先存这儿,KeyReader 优先取。见文件头。
std::deque<unsigned char>& PendingBytes() {
    static std::deque<unsigned char> q;
    return q;
}

// 从 stdin 读一个字节:先掏回压队列;队列空就真读。返回 -1 = EOF/出错。
int ReadByteBlocking() {
    auto& q = PendingBytes();
    if (!q.empty()) {
        const int b = q.front();
        q.pop_front();
        return b;
    }
    unsigned char b = 0;
    ssize_t n = 0;
    do {
        n = read(STDIN_FILENO, &b, 1);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) {
        return -1;
    }
    return b;
}

// 限时读一个字节(转义序列的后续字节等不等得到,用它分辨"裸 ESC"和
// "序列开头")。返回 -1 = 超时/EOF。
int ReadByteTimeout(int timeout_ms) {
    auto& q = PendingBytes();
    if (!q.empty()) {
        const int b = q.front();
        q.pop_front();
        return b;
    }
    struct pollfd pfd{STDIN_FILENO, POLLIN, 0};
    const int pr = poll(&pfd, 1, timeout_ms);
    if (pr <= 0) {
        return -1;
    }
    unsigned char b = 0;
    ssize_t n = 0;
    do {
        n = read(STDIN_FILENO, &b, 1);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) {
        return -1;
    }
    return b;
}

// 把一枚字节放回队头(Unicode/emoji 治理单 §3.5:UTF-8 坏续字节回退)。
// 已从 stdin 真读出来的字节没有"塞回终端"一说,回压队列就是它的家——
// 下一趟 ReadOne 优先从队列取,后续合法字符与取消键一个不吞。
void UnreadByte(int b) {
    PendingBytes().push_front(static_cast<unsigned char>(b));
}

// 粘贴正文循环专用的三态读:与 ReadByteTimeout 分开,EOF/错误(-1)必须
// 与"这一片暂时没等到"(-2)分开——EOF 时循环该立刻按截断收场,免得
// 对着 POLLHUP 空转到空闲期限耗尽。
// 返回 >=0 = 字节值;-1 = EOF/错误;-2 = 这一片超时。
int ReadByteSlice(int timeout_ms) {
    auto& q = PendingBytes();
    if (!q.empty()) {
        const int b = q.front();
        q.pop_front();
        return b;
    }
    struct pollfd pfd{STDIN_FILENO, POLLIN, 0};
    const int pr = poll(&pfd, 1, timeout_ms);
    if (pr <= 0) {
        return -2;
    }
    unsigned char b = 0;
    ssize_t n = 0;
    do {
        n = read(STDIN_FILENO, &b, 1);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) {
        return -1;
    }
    return b;
}

// 把 termios 调成逐键原始输入:关行缓冲、回显、信号键(Ctrl+C 变可读
// 按键,对齐 Windows 关 ENABLE_PROCESSED_INPUT),关 ICRNL(回车原样给
// \r);输出侧(OPOST)不动,std::cout 的 "\n" 照常工作。
bool EnterRawTermios(struct termios* saved) {
    if (isatty(STDIN_FILENO) == 0) {
        return false;
    }
    if (tcgetattr(STDIN_FILENO, saved) != 0) {
        return false;
    }
    struct termios raw = *saved;
    raw.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO | ISIG | IEXTEN);
    raw.c_iflag &= ~static_cast<tcflag_t>(IXON | ICRNL | INLCR);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    return tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0;
}

void RestoreTermios(const struct termios* saved) {
    tcsetattr(STDIN_FILENO, TCSANOW, saved);
}

// CSI 序列解析:ESC [ 已读掉,收集参数字节直到终止字节(0x40~0x7e),翻成
// 语义按键。认不出的序列整个吃掉、返回 None,不让参数字节漏成正文字符。
KeyInput ReadBracketedPaste(const std::atomic<bool>* cancel_flag) {
    constexpr std::string_view kEnd = "\x1b[201~";
    // §3.5/§9.3:过去这圈 ReadByteBlocking 无总时限——缺了 ESC[201~ 就把
    // 流里后续字节全当正文永远等下去,监听线程 Stop() 的 join() 也打不断。
    // 三笔界分开:总时限(kBracketedPasteTotalMs)、空闲期限
    // (kBracketedPasteIdleMs)、大小上限(kMaxPasteUnits);等待拆成
    // kPasteCancelSliceMs 的片,片间看一眼停止请求。超限/EOF/停止退出后
    // 已收正文保留交付并标 truncated,不自动提交。
    PasteByteAccumulator pasted;
    pasted.end_marker = kEnd;
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + std::chrono::milliseconds(kBracketedPasteTotalMs);
    auto last_activity = start;
    while (!pasted.finished()) {
        if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_acquire)) {
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            break;
        }
        const auto idle_left =
            std::chrono::milliseconds(kBracketedPasteIdleMs) - (now - last_activity);
        if (idle_left <= std::chrono::milliseconds(0)) {
            break;
        }
        const auto total_left = deadline - now;
        // 等待片 = min(空闲余量, 总时限余量, 取消切片) 再垫到至少 1ms,整数
        // 毫秒账(chrono 的异种 duration 进 initializer_list 推不出单一类型)。
        // 切片取小是取消可达的根:25ms 一片,停止请求最迟下一片就被看见;
        // 取成 max 会把整段空闲期限熬成一片,取消旗形同虚设(CI 看门狗册逮过)。
        const long long idle_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(idle_left).count();
        const long long total_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(total_left).count();
        const long long wait_ms =
            std::max(1LL, std::min({idle_ms, total_ms, static_cast<long long>(kPasteCancelSliceMs)}));
        const int byte = ReadByteSlice(static_cast<int>(wait_ms));
        if (byte == -2) {
            continue;  // 这一片没等到:回圈头查取消/总时限/空闲
        }
        if (byte < 0) {
            break;  // EOF/错误:按截断收场(已收正文保留)
        }
        last_activity = std::chrono::steady_clock::now();
        pasted.Feed(static_cast<char>(byte));
    }

    if (!pasted.done && pasted.text.empty()) {
        // 半包一枚正文都没收到:当这趟粘贴没来过(None,调用方 continue)。
        return KeyInput{};
    }
    KeyInput out;
    out.kind = KeyInput::Kind::Paste;
    out.text = std::move(pasted.text);
    out.truncated = !pasted.done;
    return out;
}

KeyInput ParseCsi(const std::atomic<bool>* cancel_flag) {
    std::string params;
    while (true) {
        const int b = ReadByteTimeout(50);
        if (b < 0) {
            return KeyInput{};  // 序列断在半路,丢弃
        }
        if (b >= 0x40 && b <= 0x7e) {
            // bracketed paste 要继续读后续字节,先拦;其余交给纯映射
            // (csi_keys.hpp,参数表在 Windows 上也能单测)。
            if (params == "200" && b == '~') {
                return ReadBracketedPaste(cancel_flag);
            }
            return MapCsiToKey(params, static_cast<char>(b));
        }
        params.push_back(static_cast<char>(b));
        if (params.size() > 16) {
            return KeyInput{};  // 序列长得不像话,放弃
        }
    }
}

// SS3 序列(ESC O A-D/H/F):有些终端方向键/Home/End 走这个前缀。
KeyInput ParseSs3() {
    const int b = ReadByteTimeout(50);
    KeyInput out;
    switch (b) {
        case 'A':
            out.kind = KeyInput::Kind::Up;
            break;
        case 'B':
            out.kind = KeyInput::Kind::Down;
            break;
        case 'C':
            out.kind = KeyInput::Kind::Right;
            break;
        case 'D':
            out.kind = KeyInput::Kind::Left;
            break;
        case 'H':
            out.kind = KeyInput::Kind::Home;
            break;
        case 'F':
            out.kind = KeyInput::Kind::End;
            break;
        default:
            break;  // 认不出/超时,None
    }
    return out;
}

}  // namespace

bool StdinIsInteractive() {
    if (const ConsoleTestHooks* hooks = detail::ConsoleTestHooksIfAny();
        hooks != nullptr && hooks->stdin_is_interactive) {
        return hooks->stdin_is_interactive();
    }
    return isatty(STDIN_FILENO) != 0;
}

StdoutConsoleProbe ProbeStdoutConsole() {
    StdoutConsoleProbe probe;
    probe.is_console = isatty(STDOUT_FILENO) != 0;
    // POSIX 真终端天然支持 ANSI,没有 Windows 那层 VT 开关。
    probe.vt_enabled = probe.is_console;
    return probe;
}

// DECRQM(`CSI ?2026 $ p`)一问、DECRPM(`CSI ?2026;Ps $ y`)一答。应答走
// stdin 与用户按键混流:发问、收答、回灌夹带的手艺与 GetScreenInfo 的
// DSR 循环同一套(回压队列 PendingBytes + 按序回灌,一个键不丢)。答
// Ps=1..4 是"认得这枚模式",0 是"不认得",都不再问;预算耗尽没答,按
// "不会答"定案缓存——误伤方向安全:支持的终端被误判,走的只是降级路。
bool ProbeSyncOutputSupport() {
    static std::atomic<int> cached{0};  // 0=没问过,1=确认支持,2=确认不支持
    const int state = cached.load(std::memory_order_acquire);
    if (state != 0) {
        return state == 1;
    }
    if (isatty(STDOUT_FILENO) == 0 || isatty(STDIN_FILENO) == 0) {
        cached.store(2, std::memory_order_release);
        return false;
    }
    // 应答与按键共用输入流:限时拿输入锁(拿不到=别人在读键,这轮不问也
    // 不缓存,下轮再问),堵住短促的单键读取,不跟长菜单反向死等。
    std::unique_lock<std::recursive_timed_mutex> input_lock(ConsoleInputMutex(), std::defer_lock);
    if (!input_lock.try_lock_for(std::chrono::milliseconds(120))) {
        return false;
    }
    // 行缓冲模式下应答会被压到换行才放行,先进原始模式再问(同 DSR)。
    struct termios saved_query{};
    struct termios current{};
    const bool need_raw = tcgetattr(STDIN_FILENO, &current) == 0 && (current.c_lflag & ICANON) != 0;
    if (need_raw && !EnterRawTermios(&saved_query)) {
        return false;
    }

    std::cout << "\x1b[?2026$p" << std::flush;

    bool answered = false;
    int mode_value = -1;
    std::deque<unsigned char> stray;
    const auto dump_seq = [&stray](std::deque<unsigned char>& seq) {
        for (const unsigned char c : seq) {
            stray.push_back(c);
        }
    };
    const int kTotalBudgetMs = 250;
    int spent = 0;
    while (spent < kTotalBudgetMs && !answered) {
        const int b = ReadByteTimeout(50);
        if (b < 0) {
            spent += 50;
            continue;
        }
        if (b != 0x1b) {
            stray.push_back(static_cast<unsigned char>(b));
            continue;
        }
        // 读到 ESC:配 "?2026;" 前缀,再收 <digit> $ y;哪一步走样,整段进
        // 回压账,继续等下一个 ESC。
        std::deque<unsigned char> seq{0x1b};
        const int b2 = ReadByteTimeout(50);
        if (b2 != '[') {
            if (b2 >= 0) {
                seq.push_back(static_cast<unsigned char>(b2));
            }
            dump_seq(seq);
            continue;
        }
        seq.push_back('[');
        bool prefix_ok = true;
        for (const unsigned char want : {'?', '2', '0', '2', '6', ';'}) {
            const int c = ReadByteTimeout(50);
            if (c < 0) {
                prefix_ok = false;
                break;
            }
            seq.push_back(static_cast<unsigned char>(c));
            if (c != want) {
                prefix_ok = false;
                break;
            }
        }
        if (!prefix_ok) {
            dump_seq(seq);
            continue;
        }
        const int param = ReadByteTimeout(50);
        if (param < '0' || param > '9') {
            if (param >= 0) {
                seq.push_back(static_cast<unsigned char>(param));
            }
            dump_seq(seq);
            continue;
        }
        seq.push_back(static_cast<unsigned char>(param));
        mode_value = param - '0';
        const int dollar = ReadByteTimeout(50);
        if (dollar != '$') {
            if (dollar >= 0) {
                seq.push_back(static_cast<unsigned char>(dollar));
            }
            dump_seq(seq);
            mode_value = -1;
            continue;
        }
        seq.push_back('$');
        const int final_y = ReadByteTimeout(50);
        if (final_y != 'y') {
            if (final_y >= 0) {
                seq.push_back(static_cast<unsigned char>(final_y));
            }
            dump_seq(seq);
            mode_value = -1;
            continue;
        }
        answered = true;
    }

    // 夹带的用户按键回灌队列(保持原始顺序,插在队头之前——它们比队列里
    // 已有的字节先到)。
    auto& q = PendingBytes();
    for (auto it = stray.rbegin(); it != stray.rend(); ++it) {
        q.push_front(*it);
    }

    if (need_raw) {
        RestoreTermios(&saved_query);
    }
    const bool supported = answered && mode_value >= 1 && mode_value <= 4;
    cached.store(supported ? 1 : 2, std::memory_order_release);
    return supported;
}

std::optional<int> ConsoleWidth() {
    if (const ConsoleTestHooks* hooks = detail::ConsoleTestHooksIfAny(); hooks != nullptr &&
                                        hooks->console_width) {
        return hooks->console_width();
    }
    struct winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0 || ws.ws_col == 0) {
        return std::nullopt;
    }
    return static_cast<int>(ws.ws_col);
}

bool SupportsScreenRepaint() {
    // 测试替身先查(静态缓存进程内只探一次,翻不回来,替身必须绕开)。
    if (const ConsoleTestHooks* hooks = detail::ConsoleTestHooksIfAny();
        hooks != nullptr && hooks->override_screen_repaint) {
        return hooks->wants_screen_repaint;
    }
    static const bool supported = [] {
        const char* term = std::getenv("TERM");
        if (term != nullptr && std::string_view(term) == "dumb") {
            return false;
        }
        // 不凭 isatty 猜本事：发一回 CPR，能拿到光标位才许上原地重画。
        // 静态局部只探一次，免得每处能力判断都多问终端一遍。
        return GetScreenInfo().has_value();
    }();
    return supported;
}

std::optional<ScreenInfo> GetScreenInfo() {
    if (const ConsoleTestHooks* hooks = detail::ConsoleTestHooksIfAny(); hooks != nullptr &&
                                        hooks->get_screen_info) {
        return hooks->get_screen_info();
    }
    if (isatty(STDOUT_FILENO) == 0 || isatty(STDIN_FILENO) == 0) {
        return std::nullopt;
    }
    struct winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0 || ws.ws_col == 0 || ws.ws_row == 0) {
        return std::nullopt;
    }

    // 流式画屏调用本函数时已经持 stdout 锁；前台菜单却是先持输入锁再
    // 画 stdout。这里限时等，堵住短促的单键读取(含裸 ESC 30ms / UTF-8 续字节 50ms)，
    // 又不跟长菜单反向死等。逐键编辑器本就持有同一把递归锁，同线程重入会立刻成功。
    std::unique_lock<std::recursive_timed_mutex> input_lock(ConsoleInputMutex(), std::defer_lock);
    if (!input_lock.try_lock_for(std::chrono::milliseconds(150))) {
        return std::nullopt;
    }

    // 光标位:DSR 6n 问,应答 ESC [ <row> ; <col> R(1 基)。应答走 stdin,
    // 必须在原始模式下读——调用方(逐键编辑器)通常已在原始模式里,不在
    // 的话临时进出一趟。
    struct termios saved{};
    const bool need_raw = tcgetattr(STDIN_FILENO, &saved) == 0 && (saved.c_lflag & ICANON) != 0;
    struct termios saved_for_query{};
    if (need_raw && !EnterRawTermios(&saved_for_query)) {
        return std::nullopt;
    }

    std::cout << "\x1b[6n" << std::flush;

    std::optional<ScreenInfo> result;
    // 应答之前可能夹着用户刚敲的按键字节:原样搬进回压队列,一个不丢。
    std::deque<unsigned char> stray;
    const int kTotalBudgetMs = 250;
    int spent = 0;
    while (spent < kTotalBudgetMs) {
        const int b = ReadByteTimeout(50);
        if (b < 0) {
            spent += 50;
            continue;
        }
        if (b != 0x1b) {
            stray.push_back(static_cast<unsigned char>(b));
            continue;
        }
        // 读到 ESC:看是不是 [ <digits> ; <digits> R 的应答,不是就整段进
        // 回压队列。
        std::deque<unsigned char> seq{0x1b};
        const int b2 = ReadByteTimeout(50);
        if (b2 != '[') {
            if (b2 >= 0) {
                seq.push_back(static_cast<unsigned char>(b2));
            }
            for (const unsigned char c : seq) {
                stray.push_back(c);
            }
            continue;
        }
        seq.push_back('[');
        int row = 0;
        int col = 0;
        int* cur = &row;
        bool ok = true;
        bool done = false;
        while (!done) {
            const int c = ReadByteTimeout(50);
            if (c < 0) {
                ok = false;
                break;
            }
            seq.push_back(static_cast<unsigned char>(c));
            if (c >= '0' && c <= '9') {
                *cur = *cur * 10 + (c - '0');
            } else if (c == ';') {
                cur = &col;
            } else if (c == 'R') {
                done = true;
            } else {
                ok = false;
                break;
            }
        }
        if (ok && done && row > 0 && col > 0) {
            ScreenInfo info;
            info.width = static_cast<int>(ws.ws_col);
            info.height = static_cast<int>(ws.ws_row);
            info.viewport_height = static_cast<int>(ws.ws_row);
            info.cursor_x = col - 1;
            info.cursor_y = row - 1;
            result = info;
            break;
        }
        for (const unsigned char c : seq) {
            stray.push_back(c);
        }
    }

    // 夹带的用户按键回灌队列(保持原始顺序,插在队头之前——它们比队列里
    // 已有的字节先到)。
    auto& q = PendingBytes();
    for (auto it = stray.rbegin(); it != stray.rend(); ++it) {
        q.push_front(*it);
    }

    if (need_raw) {
        RestoreTermios(&saved_for_query);
    }
    return result;
}

void SetCursorPos(int x, int y) {
    if (const ConsoleTestHooks* hooks = detail::ConsoleTestHooksIfAny(); hooks != nullptr &&
                                        hooks->set_cursor_pos) {
        hooks->set_cursor_pos(x, y);
        return;
    }

    std::cout << "\x1b[" << (y + 1) << ";" << (x + 1) << "H" << std::flush;
}

void ClearScreen() {
    // 光标归位 + 清可见区 + 清回滚缓冲——POSIX 终端天然认这三段 VT 序列,
    // 不用另外探测。main.cpp 调用点已经拿 is_console 判断过要不要调。
    std::cout << "\x1b[H\x1b[2J\x1b[3J" << std::flush;
}

void ClearRowFrom(int x, int y, int count) {
    if (const ConsoleTestHooks* hooks = detail::ConsoleTestHooksIfAny(); hooks != nullptr &&
                                        hooks->clear_row_from) {
        hooks->clear_row_from(x, y, count);
        return;
    }

    if (count <= 0) {
        return;
    }
    // CUP 定位 + ECH 擦 n 格(不动别的格、不卷屏)。
    std::cout << "\x1b[" << (y + 1) << ";" << (x + 1) << "H\x1b[" << count << "X" << std::flush;
}

void ClearRowHardFrom(int x, int y, int count) {
    if (const ConsoleTestHooks* hooks = detail::ConsoleTestHooksIfAny(); hooks != nullptr &&
                                        hooks->clear_row_hard_from) {
        hooks->clear_row_hard_from(x, y, count);
        return;
    }

    if (count <= 0) {
        return;
    }
    // 先 SGR 归零再擦,擦出来的格子带默认属性,主题色残底不留。
    std::cout << "\x1b[0m\x1b[" << (y + 1) << ";" << (x + 1) << "H\x1b[" << count << "X" << std::flush;
}

int PanViewportDown(int rows) {
    if (const ConsoleTestHooks* hooks = detail::ConsoleTestHooksIfAny(); hooks != nullptr &&
                                        hooks->pan_viewport_down) {
        return hooks->pan_viewport_down(rows);
    }

    // POSIX 坐标系里窗口即缓冲(ScreenInfo 的 height 本就是窗口行数),
    // 没有"窗口之下还有缓冲行"这回事,平移无从谈起——保锚可见退回"贴底
    // 滚内容"一条路,由 cli 层的帧账原语自理。
    (void)rows;
    return 0;
}

std::optional<std::string> ReadRowText(int row) {
    if (const ConsoleTestHooks* hooks = detail::ConsoleTestHooksIfAny(); hooks != nullptr &&
                                        hooks->read_row_text) {
        return hooks->read_row_text(row);
    }

    // POSIX 终端没有"读回屏幕一行"的可移植原语(大抵要靠 alt screen 自管
    // 帧缓冲才做得到),恒 nullopt:改宽残帧的清扫在 POSIX 退化为纯模型路
    // (窗口即缓冲,改宽重排的失配面也比 conhost 小得多),行为不劣化。
    (void)row;
    return std::nullopt;
}

bool WriteNativeRow(int x, int y, const NativeRowCell* cells, int cell_count) {
    // POSIX 终端没有可移植的"按坐标直写缓冲区"原语(一切皆字节流),原生
    // 行直写恒不可用——忙路 footer 在这平台上按 PlanInlineRepaint 走 VT 批
    // 低频档(真状态变化才落帧),批内 CUP 的中间态风险已知并接受,见
    // console.hpp 的 8.2 选路注。
    (void)x;
    (void)y;
    (void)cells;
    (void)cell_count;
    return false;
}

RawInputScope::RawInputScope() {
    if (const ConsoleTestHooks* hooks = detail::ConsoleTestHooksIfAny();
        hooks != nullptr && hooks->override_raw_input) {
        ok_ = true;
        return;
    }
    std::lock_guard<std::recursive_timed_mutex> lock(ConsoleInputMutex());
    ok_ = EnterRawTermios(&original_termios_);
}

RawInputScope::~RawInputScope() {
    if (const ConsoleTestHooks* hooks = detail::ConsoleTestHooksIfAny();
        hooks != nullptr && hooks->override_raw_input) {
        return;
    }
    if (ok_) {
        std::lock_guard<std::recursive_timed_mutex> lock(ConsoleInputMutex());
        RestoreTermios(&original_termios_);
    }
}

std::optional<KeyInput> KeyReader::ReadOne() {
    (void)surrogate_pair_;  // Windows 专用状态(UTF-16 代理对),这里闲置
    if (CancelRequested()) {
        return KeyInput{};  // 停止请求已到:不开新的解析/粘贴等待,调用方自会收口
    }
    if (const ConsoleTestHooks* hooks = detail::ConsoleTestHooksIfAny();
        hooks != nullptr && hooks->read_one_key) {
        return hooks->read_one_key();
    }
    // 后台监听线程(设了 cancel_flag_)持 ConsoleInputMutex 调用 ReadOne:
    // 首字节走有限切片读而非无限阻塞 ReadByteBlocking,即使遇上 poll 假唤醒或
    // DSR 应答被并发读走的竞态,也绝不在空 stdin 上死锁输入互斥量或卡住 Stop() join。
    const int b0 = (cancel_flag_ != nullptr) ? ReadByteSlice(kPasteCancelSliceMs) : ReadByteBlocking();
    if (b0 == -2) {
        return KeyInput{};  // 切片内无字节可读:按空事件放锁返回
    }
    if (b0 < 0) {
        return std::nullopt;
    }

    KeyInput out;
    if (b0 == 0x1b) {
        const int b1 = ReadByteTimeout(30);
        if (b1 < 0) {
            out.kind = KeyInput::Kind::Esc;  // 裸 ESC
            return out;
        }
        if (b1 == '[') {
            return ParseCsi(cancel_flag_);
        }
        if (b1 == 'O') {
            return ParseSs3();
        }
        if (b1 == '\r' || b1 == '\n') {
            out.kind = KeyInput::Kind::NewLine;  // Alt+Enter:ESC + CR
            return out;
        }
        if (b1 >= 0x21 && b1 <= 0x7e) {
            // Alt+<可打印键>(ESC + 字节):按 Char 送出并置 alt,交给
            // cli/keymap 和弦层分派。字母折小写,与 Windows 侧归一。
            out.kind = KeyInput::Kind::Char;
            out.ch = static_cast<char32_t>(b1 >= 'A' && b1 <= 'Z' ? b1 - 'A' + 'a' : b1);
            out.alt = true;
            return out;
        }
        // 其余 Alt+<控制键> 组合暂不映射,整个吃掉。
        return KeyInput{};
    }
    if (b0 == '\r' || b0 == '\n') {
        out.kind = KeyInput::Kind::Enter;
        return out;
    }
    if (b0 == 0x7f || b0 == 0x08) {
        out.kind = KeyInput::Kind::Backspace;
        return out;
    }
    if (b0 == 0x09) {
        out.kind = KeyInput::Kind::Tab;
        return out;
    }
    if (b0 == 0x03) {
        out.kind = KeyInput::Kind::CtrlC;
        return out;
    }
    if (b0 == 0x04) {
        out.kind = KeyInput::Kind::CtrlD;
        return out;
    }
    if (b0 == 0x0f) {
        out.kind = KeyInput::Kind::CtrlO;
        return out;
    }
    if (b0 == 0x05) {
        out.kind = KeyInput::Kind::CtrlE;
        return out;
    }
    if (b0 == 0x14) {
        out.kind = KeyInput::Kind::CtrlT;  // 会话选择器:转录浮层
        return out;
    }
    if (b0 == 0x18) {
        out.kind = KeyInput::Kind::CtrlX;  // 子代理面板:停止全部(两段确认第一段)
        return out;
    }
    if (b0 == 0x0c) {
        out.kind = KeyInput::Kind::CtrlL;  // 底栏自救:整屏重画
        return out;
    }
    if (b0 == 0x0b) {
        out.kind = KeyInput::Kind::CtrlK;  // 子代理面板:停止全部(两段确认第二段)
        return out;
    }
    if (b0 == 0x10) {
        out.kind = KeyInput::Kind::CtrlP;  // 历史:上一条(明确别名,不受多行位置影响)
        return out;
    }
    if (b0 == 0x0e) {
        out.kind = KeyInput::Kind::CtrlN;  // 历史:下一条
        return out;
    }
    if (b0 >= 0x01 && b0 <= 0x1a) {
        // Ctrl+字母(未列专枚举的那批):按 Char 送出并置 ctrl,交给
        // cli/keymap 和弦层分派(编辑器核心对带修饰的 Char 不当正文插)。
        out.kind = KeyInput::Kind::Char;
        out.ch = static_cast<char32_t>(b0 - 0x01 + 'a');
        out.ctrl = true;
        return out;
    }
    if (b0 < 0x20) {
        return KeyInput{};  // 其余控制字符(NUL/Ctrl+\ 那批)不映射
    }

    // UTF-8 解码:终端天然给 UTF-8 字节,按首字节定长收继续字节(50ms 等
    // 续字节不变)。坏序列的回退(§3.5)分两手:
    //   - 续字节位置来了非续字节:放回队头(UnreadByte)——它多半是紧随
    //     其后的合法字符或取消键,旧路把它直接吞掉,坏一个序列赔一枚好键;
    //   - 超时/EOF:前缀丢弃(None),取消键在下一趟照常读到;
    //   - 收齐但不是合法 scalar value(超长/代理项/超范围):按 U+FFFD
    //     可解释交付,与 Windows 侧孤立代理同口径,不往编辑器塞私货码点。
    // 孤立续字节/非法首字节(0x80..0xBF、0xF8+)消费掉即可——放回只会让
    // 下一趟原地再读一遍,死循环。
    const Utf8LeadInfo lead = DecodeUtf8Lead(b0);
    if (lead.extra < 0) {
        return KeyInput{};  // 孤立的继续字节/非法首字节
    }
    char32_t cp = lead.cp;
    for (int i = 0; i < lead.extra; ++i) {
        const int bn = ReadByteTimeout(50);
        if (bn < 0) {
            return KeyInput{};  // 断流/超时:前缀丢弃
        }
        if (!IsUtf8Continuation(bn)) {
            UnreadByte(bn);  // 非续字节放回:后续合法字符与取消键不吞
            return KeyInput{};
        }
        cp = (cp << 6) | static_cast<char32_t>(bn & 0x3f);
    }
    out.kind = KeyInput::Kind::Char;
    out.ch = IsValidUtf8Scalar(cp, lead.extra) ? cp : kReplacementCodePoint;
    return out;
}

bool WaitForKeyEvent(int timeout_ms) {
    if (const ConsoleTestHooks* hooks = detail::ConsoleTestHooksIfAny();
        hooks != nullptr && hooks->wait_for_key_event) {
        return hooks->wait_for_key_event(timeout_ms);
    }
    // PendingBytes 与 DSR 查询共账，先短拿一下所有权。抢不到说明别处正
    // 在读输入；最多候本次 poll 的同等时限再退，免得菜单持锁时监听线程
    // 空转烧 CPU。
    {
        std::unique_lock<std::recursive_timed_mutex> input_lock(ConsoleInputMutex(), std::defer_lock);
        if (!input_lock.try_lock_for(std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 0))) {
            return false;
        }
        if (!PendingBytes().empty()) {
            return true;
        }
    }
    struct pollfd pfd{STDIN_FILENO, POLLIN, 0};
    return poll(&pfd, 1, timeout_ms) > 0;
}

KeyListenScope::KeyListenScope() {
    if (const ConsoleTestHooks* hooks = detail::ConsoleTestHooksIfAny();
        hooks != nullptr && hooks->override_raw_input) {
        active_ = true;
        return;
    }
    // 与 GetScreenInfo/ProbeSyncOutputSupport 的临时原始模式进出串行,
    // 防止 macOS/POSIX 下监听线程抓到临时 raw 快照后被 DSR 恢复成 ICANON|ECHO。
    std::lock_guard<std::recursive_timed_mutex> lock(ConsoleInputMutex());
    active_ = EnterRawTermios(&original_termios_);
}

KeyListenScope::~KeyListenScope() {
    if (const ConsoleTestHooks* hooks = detail::ConsoleTestHooksIfAny();
        hooks != nullptr && hooks->override_raw_input) {
        return;
    }
    if (active_) {
        std::lock_guard<std::recursive_timed_mutex> lock(ConsoleInputMutex());
        RestoreTermios(&original_termios_);
    }
}

std::optional<std::string> ReadLineCooked() {
    // 不走 std::getline:这个兜底可能在两种模式下被调——终端还在原始模式
    // (逐键路径进去了一半、拿不到屏幕信息退回来),回车给的是裸 \r,
    // getline 等 \n 会吊死;也可能在规矩模式(行规程已把行编辑做完,读到
    // 的字节以 \n 收尾)。逐字节读、\r/\n 都算行尾,两种模式通吃;顺手
    // 处理退格(原始模式下没有行规程帮忙)。
    std::string line;
    bool got_any = false;
    while (true) {
        const int b = ReadByteBlocking();
        if (b < 0) {
            if (!got_any) {
                return std::nullopt;  // 干净的 EOF
            }
            break;  // 有内容的 EOF:先交出这一行
        }
        got_any = true;
        if (b == '\n' || b == '\r') {
            break;
        }
        if (b == 0x7f || b == 0x08) {
            if (!line.empty()) {
                line.pop_back();
            }
            continue;
        }
        if (b == 0x04 && line.empty()) {
            return std::nullopt;  // 行首 Ctrl+D:EOF 语义
        }
        line.push_back(static_cast<char>(b));
    }
    return line;
}

void SetupConsoleUtf8() {
    // POSIX 终端天然 UTF-8,不需要设代码页。
}

}  // namespace lubancode::platform
