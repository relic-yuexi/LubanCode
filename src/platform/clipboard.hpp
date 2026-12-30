// 剪贴板薄壳(交互抛光总账第二批 /copy、第三批贴图共用):
//   - Windows:Win32 Unicode clipboard(CF_UNICODETEXT),开箱即用;
//   - POSIX:OSC 52 转义(base64 载荷)写进终端,由终端转交本机剪贴板——
//     支不支持取决于终端,调用方先问 ClipboardLikelyAvailable。
// 纯管道/重定向场景:IsClipboardAvailable 恒 No——不往管道里写转义。
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace lubancode::platform {

enum class ClipboardResult {
    Ok,
    Unsupported,  // 平台/环境没有这条路(如 POSIX 下非真终端)
    Failure,      // 有路但没走通(剪贴板被占、写失败……)
};

// 把一段 UTF-8 文本送上剪贴板。error_detail 在非 Ok 时写给人看的短错
// (已本地化由调用方拼 i18n,这里给原因词)。
ClipboardResult CopyTextToClipboard(const std::string& utf8_text, std::string& error_detail);

// 剪贴板这条路像不像走得通(能力探测,不许真写):Windows 恒真;POSIX
// 看 stdout 是不是真终端(OSC 52 只往终端写)。tmux/SSH 下一律真——
// 终端会自己决定转不转发,写失败由 CopyTextToClipboard 如实报。
bool ClipboardLikelyAvailable();

// 剪贴板图片读取结果:保留紧凑原生编码(PNG / JPEG / WebP / GIF),
// 仅在剪贴板只有 TIFF / DIB / HEIC / BMP 等非直传格式时转换为 PNG。
struct ClipboardImage {
    std::vector<unsigned char> bytes;
    std::string media_type;  // 如 "image/png", "image/jpeg"
    std::string extension;   // 如 "png", "jpg"
};

// 读剪贴板中的图片(Ctrl+V / Alt+V / ⌘+V 直贴主入口)。
//   - macOS:通过 NSPasteboard.generalPasteboard 主动按优先级读取 ——
//     优先 PNG(直读),其次 JPEG(直读),最后尝试将 TIFF 等位图经 ImageIO 转为 PNG;
//   - Windows:优先 "PNG" 注册格式,否则将 CF_DIB 经 WIC 转为 PNG;
//   - 其他 POSIX(Linux 终端无原生接入):OSC 52 只写不读,明确返回 nullopt。
// max_bytes:最终输出字节数上限,超限拒绝并在 error 写明原因。
std::optional<ClipboardImage> ReadClipboardImage(std::size_t max_bytes, std::string& error);

// 读剪贴板里的一张位图,返回 PNG 字节(兼容旧调用方)。
std::optional<std::vector<unsigned char>> ReadClipboardImagePng(std::size_t max_bytes, std::string& error);

// 只探"剪贴板里有没有位图"(查格式可用性,不搬数据,快)。Ctrl+V 智能
// 粘贴先问这个:有图才走读图路,没图再读文本——免得"没图"也得等一遍转码。
// Windows 查 "PNG" 与 CF_DIB;macOS 查 NSPasteboard 位图类型(排除普通文件的 Finder 图标);
// 其他 POSIX 恒 false。
bool ClipboardHasImage();

// 读剪贴板文本(UTF-8)。Windows:CF_UNICODETEXT;macOS:NSPasteboardTypeString;
// 其他 POSIX 明确不支持(OSC 52 只写不读),返回空并写明原因。
std::optional<std::string> ReadClipboardTextUtf8(std::string& error);

}  // namespace lubancode::platform
