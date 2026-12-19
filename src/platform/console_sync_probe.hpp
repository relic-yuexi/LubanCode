// DEC 2026 同步输出探测策略与应答解析器(跨平台纯逻辑,供单测与 console_* 共用)。
//
// 背景(macOS Terminal.app 启动多印一枚 'p'):
//   DECRQM 查询串 `\x1b[?2026$p` 含 ECMA-48 中间字节 `$`(0x24)与终止字节 `p`
//   (0x70)。合规终端要么回 DECRPM(`\x1b[?2026;Ps$y`),要么整条静默吞掉;但
//   Apple Terminal(`TERM_PROGRAM=Apple_Terminal`)的旧式 CSI 状态机遇到 `$`
//   即提前截断序列,把末尾 `p` 当普通可见字符印到屏幕上,且不回任何应答。
//
// 双保险修法:
//   1) 被动门禁(ShouldSkipSyncOutputProbe):识别到直连 Apple Terminal(非 tmux)、
//      GNU screen、dumb/linux/vt100 等已知不支持 DEC 2026 的宿主,直接判不支持,
//      一字节查询都不发、也不付超时等待;
//   2) DSR 栅栏 + 漏字自愈(kPosixSyncProbeQuery / SyncProbeStreamParser):
//      POSIX 主动探测发 `\x1b[6n\x1b[?2026$p\x1b[6n`——前后两枚光标位置问询把
//      DECRQM 夹在中间:
//        a. 静默吞掉 DECRQM 的终端(老 VTE/Konsole 等)收到第二枚 `\x1b[6n` 立即
//           回第二条 CPR,解析器见满两枚 CPR 立判收口,省去 250ms 盲等;
//        b. 用户从 Terminal.app 经 SSH 连入远端(`TERM_PROGRAM` 未透传)时,若宿主
//           把 `p` 漏印上屏导致光标前移(原始模式下 ECHO 已关,用户按键不挪光标),
//           前后两枚 CPR 坐标差会如实捉住,当场用纯 VT100 的 CUP + 空格覆写 + CUP
//           擦净漏字并归位光标。
#pragma once

#include <cstddef>
#include <deque>
#include <string>
#include <string_view>

#include "platform/paths.hpp"

namespace lubancode::platform {

struct SyncProbeEnv {
    std::string term;
    std::string term_program;
    std::string terminal_emulator;
    std::string tmux;
    std::string sty;
};

inline SyncProbeEnv CollectSyncProbeEnv() {
    SyncProbeEnv env;
    env.term = GetEnvVar("TERM").value_or("");
    env.term_program = GetEnvVar("TERM_PROGRAM").value_or("");
    env.terminal_emulator = GetEnvVar("TERMINAL_EMULATOR").value_or("");
    env.tmux = GetEnvVar("TMUX").value_or("");
    env.sty = GetEnvVar("STY").value_or("");
    return env;
}

inline bool ShouldSkipSyncOutputProbe(const SyncProbeEnv& env) {
    if (env.term == "dumb" || env.term == "linux" || env.term == "cons25" ||
        env.term == "vt100" || env.term == "vt102") {
        return true;
    }
    if (env.tmux.empty() &&
        (env.term_program == "Apple_Terminal" || env.term_program == "JetBrains-JediTerm" ||
         env.terminal_emulator == "JetBrains-JediTerm")) {
        return true;
    }
    if (!env.sty.empty()) {
        return true;
    }
    if (env.tmux.empty() &&
        (env.term == "screen" || env.term.starts_with("screen.") || env.term.starts_with("screen-"))) {
        return true;
    }
    return false;
}

inline constexpr std::string_view kPosixSyncProbeQuery = "\x1b[6n\x1b[?2026$p\x1b[6n";

struct SyncProbeCursorPos {
    int row = 0;  // 1 基(与 CPR 应答一致);0 = 未收到
    int col = 0;  // 1 基

    bool valid() const { return row > 0 && col > 0; }
    bool operator==(const SyncProbeCursorPos&) const = default;
};

inline std::string BuildSyncProbeLeakCleanup(SyncProbeCursorPos before,
                                             SyncProbeCursorPos after,
                                             bool answered_decrpm) {
    if (answered_decrpm || !before.valid() || !after.valid() || before == after) {
        return {};
    }
    const std::string origin_cup =
        "\x1b[" + std::to_string(before.row) + ";" + std::to_string(before.col) + "H";
    if (after.row == before.row && after.col > before.col && (after.col - before.col) <= 16) {
        const std::size_t leaked = static_cast<std::size_t>(after.col - before.col);
        return "\x1b[0m" + origin_cup + std::string(leaked, ' ') + origin_cup;
    }
    if (after.row == before.row + 1 && after.col >= 1 && after.col <= 16) {
        std::string out = "\x1b[0m" + origin_cup + "\x1b[K";
        if (after.col > 1) {
            out += "\x1b[" + std::to_string(after.row) + ";1H" +
                   std::string(static_cast<std::size_t>(after.col - 1), ' ');
        }
        out += origin_cup;
        return out;
    }
    return {};
}

class SyncProbeStreamParser {
public:
    void Feed(unsigned char b) {
        if (seq_.empty()) {
            if (b == 0x1b) {
                seq_.push_back(b);
                kind_ = SeqKind::EscOnly;
            } else {
                stray_.push_back(b);
            }
            return;
        }

        // 候选序列半途再来一枚 ESC:前一段不是完整终端应答(如用户先按了裸 ESC),
        // 原样归入 stray_,新 ESC 另起一段候选序列。
        if (b == 0x1b) {
            FlushSeqToStray();
            seq_.push_back(b);
            kind_ = SeqKind::EscOnly;
            return;
        }

        seq_.push_back(b);
        switch (kind_) {
            case SeqKind::None:
                FlushSeqToStray();
                return;

            case SeqKind::EscOnly:
                if (b == '[') {
                    kind_ = SeqKind::CsiIntro;
                } else {
                    FlushSeqToStray();
                }
                return;

            case SeqKind::CsiIntro:
                if (b == '?') {
                    kind_ = SeqKind::DecrpmPrefix;
                    decrpm_idx_ = 0;
                    decrpm_param_ = 0;
                    decrpm_digits_ = 0;
                } else if (b >= '0' && b <= '9') {
                    kind_ = SeqKind::CprRow;
                    cpr_row_ = b - '0';
                    cpr_col_ = 0;
                    cpr_digits_ = 1;
                } else {
                    FlushSeqToStray();
                }
                return;

            case SeqKind::DecrpmPrefix: {
                static constexpr std::string_view kRest = "2026;";
                if (b == static_cast<unsigned char>(kRest[decrpm_idx_])) {
                    ++decrpm_idx_;
                    if (decrpm_idx_ == kRest.size()) {
                        kind_ = SeqKind::DecrpmParam;
                    }
                } else {
                    FlushSeqToStray();
                }
                return;
            }

            case SeqKind::DecrpmParam:
                if (b >= '0' && b <= '9' && decrpm_digits_ < 2) {
                    decrpm_param_ = decrpm_param_ * 10 + (b - '0');
                    ++decrpm_digits_;
                } else if (b == '$' && decrpm_digits_ > 0) {
                    kind_ = SeqKind::DecrpmDollar;
                } else {
                    FlushSeqToStray();
                }
                return;

            case SeqKind::DecrpmDollar:
                if (b == 'y') {
                    answered_decrpm_ = true;
                    mode_value_ = decrpm_param_;
                    ResetSeq();
                } else {
                    FlushSeqToStray();
                }
                return;

            case SeqKind::CprRow:
                if (b >= '0' && b <= '9' && cpr_digits_ < 5) {
                    cpr_row_ = cpr_row_ * 10 + (b - '0');
                    ++cpr_digits_;
                } else if (b == ';' && cpr_row_ > 0) {
                    kind_ = SeqKind::CprCol;
                    cpr_digits_ = 0;
                } else {
                    FlushSeqToStray();
                }
                return;

            case SeqKind::CprCol:
                if (b >= '0' && b <= '9' && cpr_digits_ < 5) {
                    cpr_col_ = cpr_col_ * 10 + (b - '0');
                    ++cpr_digits_;
                } else if (b == 'R' && cpr_digits_ > 0 && cpr_col_ > 0) {
                    if (dsr_count_ == 0) {
                        before_ = SyncProbeCursorPos{cpr_row_, cpr_col_};
                    } else if (dsr_count_ == 1) {
                        after_ = SyncProbeCursorPos{cpr_row_, cpr_col_};
                    }
                    ++dsr_count_;
                    ResetSeq();
                } else {
                    FlushSeqToStray();
                }
                return;
        }
    }

    void Finish() {
        if (!seq_.empty()) {
            FlushSeqToStray();
        }
    }

    bool done() const { return dsr_count_ >= 2; }
    bool answered_decrpm() const { return answered_decrpm_; }
    int mode_value() const { return mode_value_; }
    bool supported() const { return answered_decrpm_ && mode_value_ >= 1 && mode_value_ <= 4; }
    int dsr_count() const { return dsr_count_; }
    SyncProbeCursorPos before_cursor() const { return before_; }
    SyncProbeCursorPos after_cursor() const { return after_; }
    const std::deque<unsigned char>& stray() const { return stray_; }

    std::string CleanupSequence() const {
        return BuildSyncProbeLeakCleanup(before_, after_, answered_decrpm_);
    }

private:
    enum class SeqKind {
        None,
        EscOnly,
        CsiIntro,
        DecrpmPrefix,
        DecrpmParam,
        DecrpmDollar,
        CprRow,
        CprCol,
    };

    void ResetSeq() {
        seq_.clear();
        kind_ = SeqKind::None;
    }

    void FlushSeqToStray() {
        for (const unsigned char c : seq_) {
            stray_.push_back(c);
        }
        ResetSeq();
    }

    std::deque<unsigned char> seq_;
    std::deque<unsigned char> stray_;
    SeqKind kind_ = SeqKind::None;
    std::size_t decrpm_idx_ = 0;
    int decrpm_param_ = 0;
    int decrpm_digits_ = 0;
    int cpr_row_ = 0;
    int cpr_col_ = 0;
    int cpr_digits_ = 0;
    int dsr_count_ = 0;
    SyncProbeCursorPos before_{};
    SyncProbeCursorPos after_{};
    bool answered_decrpm_ = false;
    int mode_value_ = -1;
};

}  // namespace lubancode::platform
