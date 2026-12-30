// CSI 转义序列 -> 语义按键的纯映射(0.28.x 排队消息取回键一单)。
//
// 为什么单独抽出来:POSIX 的序列解析住在 console_posix.cpp(只有 POSIX 才
// 编),而"CSI 1;2D = Shift+Left、CSI 1;5D = Ctrl+Left"这套参数表是纯逻辑,
// Windows 上也该能单测钉死(规格"测试"节点名要验 POSIX CSI)。于是把
// "参数串 + 终止字节 -> KeyInput"提成头文件内联的纯函数,console_posix.cpp
// 负责收字节(带超时/回压那套 IO),这里只管翻;两边都不重复写参数表。
//
// 认不出的序列整个翻成 Kind::None,参数字节绝不漏成正文字符(与
// console_posix.cpp 原 ParseCsi 的取舍一致)。bracketed paste(CSI 200~)要
// 继续读后续字节,是 IO 层的事,这里按"认不出"返回 None,由调用方先拦。
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "platform/console.hpp"

namespace lubancode::platform {

namespace detail {

inline int ParseNonNegDecimal(std::string_view s) {
    if (s.empty()) {
        return -1;
    }
    long long v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') {
            return -1;
        }
        v = v * 10 + (c - '0');
        if (v > 0x10ffff) {
            return -1;
        }
    }
    return static_cast<int>(v);
}

inline std::vector<std::string_view> SplitView(std::string_view s, char sep) {
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    while (start <= s.size()) {
        const std::size_t pos = s.find(sep, start);
        if (pos == std::string_view::npos) {
            parts.push_back(s.substr(start));
            break;
        }
        parts.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return parts;
}

// 解析修饰码与事件类型(Kitty CSI-u: `<mods>[:<event_type>]`,modifyOtherKeys: `<mods>`):
// Kitty 修饰位:1=Shift, 2=Alt/Option, 4=Ctrl, 8=Super(⌘), 16=Hyper, 32=Meta, 64=CapsLock, 128=NumLock。
// 返回 false 表示该事件应忽略(如 event_type==3 的松键事件,避免按下+松开粘贴两次)。
inline bool DecodeExtendedKeyModifiers(std::string_view mod_field, int* effective_mod_bits) {
    if (mod_field.empty()) {
        *effective_mod_bits = 0;
        return true;
    }
    const auto sub = SplitView(mod_field, ':');
    const int raw_mod = ParseNonNegDecimal(sub[0]);
    if (raw_mod < 1) {
        return false;
    }
    if (sub.size() >= 2 && !sub[1].empty()) {
        const int event_type = ParseNonNegDecimal(sub[1]);
        if (event_type == 3) {
            return false;  // key release:忽略
        }
    }
    // 剥掉 CapsLock(64) 与 NumLock(128) 锁状态位,避免开启大写锁定时 Ctrl+V 失效。
    *effective_mod_bits = (raw_mod - 1) & ~(64 | 128);
    return true;
}

inline bool KeySubparamsMatchCodepoint(std::string_view key_field, int lower_cp, int upper_cp) {
    for (std::string_view part : SplitView(key_field, ':')) {
        const int cp = ParseNonNegDecimal(part);
        if (cp == lower_cp || cp == upper_cp) {
            return true;
        }
    }
    return false;
}

}  // namespace detail

// params:CSI 序列里终止字节之前的参数字节串(比如 "1;2"、"200");可为空
// (裸 CSI D)。final_byte:终止字节(0x40~0x7e)。
inline KeyInput MapCsiToKey(const std::string& params, char final_byte) {
    KeyInput out;
    switch (final_byte) {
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
            // xterm 修饰键约定:首个参数 1 = 方向键,第二个参数是修饰位
            // (2=Shift、5=Ctrl、6=Shift+Ctrl)。这里只拆左右两档:Shift+Left
            // 是排队消息取回主键,Ctrl+Left 是终端不报 Shift 时的备用键;
            // 其余修饰组合(含 Shift+Ctrl)一律退回普通 Left,不当取回键,
            // 免得"想按词跳"的终端习惯被误伤。
            if (params == "1;2") {
                out.kind = KeyInput::Kind::ShiftLeft;
            } else if (params == "1;5") {
                out.kind = KeyInput::Kind::CtrlLeft;
            } else {
                out.kind = KeyInput::Kind::Left;
            }
            break;
        case 'H':
            out.kind = KeyInput::Kind::Home;
            break;
        case 'F':
            out.kind = KeyInput::Kind::End;
            break;
        case 'Z':
            out.kind = KeyInput::Kind::ShiftTab;
            break;
        case '~': {
            // VT 风格:1~/7~ = Home,4~/8~ = End,3~ = Delete,5~/6~ =
            // PageUp/PageDown;xterm modifyOtherKeys:27;<mods>;<key>~。
            // 200~ 是 bracketed paste 的开头,由 IO 层先拦,这里不认。
            if (params == "1" || params == "7") {
                out.kind = KeyInput::Kind::Home;
            } else if (params == "4" || params == "8") {
                out.kind = KeyInput::Kind::End;
            } else if (params == "3") {
                out.kind = KeyInput::Kind::Delete;
            } else if (params == "5") {
                out.kind = KeyInput::Kind::PageUp;
            } else if (params == "6") {
                out.kind = KeyInput::Kind::PageDown;
            } else {
                const auto fields = detail::SplitView(params, ';');
                if (fields.size() == 3 && fields[0] == "27") {
                    int mod_bits = 0;
                    if (detail::DecodeExtendedKeyModifiers(fields[1], &mod_bits)) {
                        const int key_cp = detail::ParseNonNegDecimal(fields[2]);
                        if (key_cp == 13 && (mod_bits == 1 || mod_bits == 2 || mod_bits == 3)) {
                            out.kind = KeyInput::Kind::NewLine;
                        } else if (key_cp == 118 || key_cp == 86) {
                            if ((mod_bits & 4) != 0 || (mod_bits & 8) != 0) {
                                // Ctrl+V(bit 4)或 ⌘+V/Super+V(bit 8) -> 智能粘贴
                                out.kind = KeyInput::Kind::Char;
                                out.ch = U'v';
                                out.ctrl = true;
                            } else if ((mod_bits & 2) != 0) {
                                out.kind = KeyInput::Kind::Char;
                                out.ch = U'v';
                                out.alt = true;
                            }
                        }
                    }
                }
            }
            break;
        }
        case 'u': {
            // Kitty 键盘协议 / CSI u(Ghostty、Kitty、WezTerm、iTerm2 CSI-u、VS Code 终端):
            // 完整语法 `CSI <key>[:<shifted>][:<base>] ; <mods>[:<event>] [; <text>] u`。
            const auto fields = detail::SplitView(params, ';');
            if (fields.empty() || fields[0].empty()) {
                break;
            }
            int mod_bits = 0;
            if (fields.size() >= 2 && !detail::DecodeExtendedKeyModifiers(fields[1], &mod_bits)) {
                break;
            }
            if (detail::KeySubparamsMatchCodepoint(fields[0], 13, 13)) {
                if (mod_bits == 0) {
                    out.kind = KeyInput::Kind::Enter;
                } else if (mod_bits == 1 || mod_bits == 2 || mod_bits == 3) {
                    out.kind = KeyInput::Kind::NewLine;
                }
            } else if (detail::KeySubparamsMatchCodepoint(fields[0], 118, 86)) {
                if ((mod_bits & 4) != 0 || (mod_bits & 8) != 0) {
                    // Ctrl+V(含 CapsLock/Shift 等修饰)或 ⌘+V -> 智能粘贴
                    out.kind = KeyInput::Kind::Char;
                    out.ch = U'v';
                    out.ctrl = true;
                } else if ((mod_bits & 2) != 0) {
                    out.kind = KeyInput::Kind::Char;
                    out.ch = U'v';
                    out.alt = true;
                }
            }
            break;
        }
        default:
            break;  // 认不出,None
    }
    return out;
}

}  // namespace lubancode::platform
