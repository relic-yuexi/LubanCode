// clipboard.hpp 的 macOS 原生实现:基于 NSPasteboard.generalPasteboard 的剪贴板图片与文本读写。
//
// 设计要点:
//   1. 不依赖 OSC 52 读剪贴板,也不依赖 pngpaste 等任何外部第三方命令行工具。
//   2. 主动按格式优先级挑选(见 clipboard_image_select.hpp),绝不直接读取 pasteboard.types
//      返回的第一种图片格式(PixPin / 系统截图常把 6.55 MB 的 public.tiff 排在 888 KB 的
//      public.png 前面):
//        - 第一优先:PNG 直读(public.png,零重编码,保持紧凑原始体积);
//        - 第二优先:JPEG 直读(public.jpeg,零重编码,避免转 PNG 体积暴涨);
//        - 第三优先:Finder 复制的本地图片文件(原生格式直读,TIFF/HEIC/BMP 转 PNG);
//        - 最后兜底:将 TIFF(public.tiff)等位图经 ImageIO 转换为 PNG。
//   3. Finder 复制普通代码文件/目录时自动忽略附带的 64x64 文件图标 TIFF,交由文本粘贴处理。

#include "platform/clipboard.hpp"
#include "platform/clipboard_image_select.hpp"

#if defined(__APPLE__)

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "platform/base64.hpp"
#include "platform/console.hpp"
#include "platform/paths.hpp"

namespace lubancode::platform {

namespace {

// 未压缩 Retina TIFF 原始缓冲安全上限(64 MB):6.55 MB 等常规高分屏 TIFF 压缩成 PNG 后
// 往往不到 1 MB,因此必须允许先读入原始 TIFF 转 PNG,再对产出的 PNG 校验 max_bytes(5 MB)。
constexpr std::size_t kMaxRawPasteboardBitmapBytes = 64U * 1024U * 1024U;

std::mutex& ClipboardMutex() {
    static std::mutex m;
    return m;
}

bool IsRemoteSshSession() {
    if (const auto conn = GetEnvVar("SSH_CONNECTION"); conn.has_value() && !conn->empty()) {
        // 本机回环 SSH(127.0.0.1 / ::1)仍在同一台 Mac 上,保留原生 NSPasteboard 访问。
        if (conn->rfind("127.0.0.1 ", 0) == 0 || conn->rfind("::1 ", 0) == 0) {
            return false;
        }
        return true;
    }
    return GetEnvVar("SSH_TTY").has_value();
}

bool HasPngSignature(const unsigned char* bytes, std::size_t len) {
    static constexpr unsigned char kPngSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    return len >= 24 && std::equal(std::begin(kPngSig), std::end(kPngSig), bytes);
}

bool HasJpegSignature(const unsigned char* bytes, std::size_t len) {
    return len >= 4 && bytes[0] == 0xFF && bytes[1] == 0xD8 && bytes[2] == 0xFF;
}

bool HasGifSignature(const unsigned char* bytes, std::size_t len) {
    return len >= 10 && bytes[0] == 'G' && bytes[1] == 'I' && bytes[2] == 'F' &&
           bytes[3] == '8' && (bytes[4] == '7' || bytes[4] == '9') && bytes[5] == 'a';
}

bool HasWebpSignature(const unsigned char* bytes, std::size_t len) {
    return len >= 16 && bytes[0] == 'R' && bytes[1] == 'I' && bytes[2] == 'F' &&
           bytes[3] == 'F' && bytes[8] == 'W' && bytes[9] == 'E' && bytes[10] == 'B' &&
           bytes[11] == 'P';
}

// 经 ImageIO(CGImageSource -> CGImageDestination "public.png")将 TIFF / HEIC / BMP 等编码为 PNG。
std::optional<std::vector<unsigned char>> TranscodeDataToPng(NSData* data, std::string& error) {
    if (data == nil || [data length] == 0) {
        error = "剪贴板图片数据为空";
        return std::nullopt;
    }
    const std::size_t raw_len = static_cast<std::size_t>([data length]);
    if (raw_len > kMaxRawPasteboardBitmapBytes) {
        error = "剪贴板原始位图超过安全上限";
        return std::nullopt;
    }
    const auto* raw = static_cast<const unsigned char*>([data bytes]);
    if (HasPngSignature(raw, raw_len)) {
        return std::vector<unsigned char>(raw, raw + raw_len);
    }

    CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef)data, nullptr);
    if (source == nullptr) {
        error = "无法解析剪贴板图片格式";
        return std::nullopt;
    }
    CGImageRef cg_image = CGImageSourceCreateImageAtIndex(source, 0, nullptr);
    CFRelease(source);
    if (cg_image == nullptr) {
        error = "无法解码剪贴板位图帧";
        return std::nullopt;
    }

    CFMutableDataRef png_data = CFDataCreateMutable(kCFAllocatorDefault, 0);
    if (png_data == nullptr) {
        CGImageRelease(cg_image);
        error = "分配 PNG 缓冲区失败";
        return std::nullopt;
    }
    CGImageDestinationRef dest =
        CGImageDestinationCreateWithData(png_data, CFSTR("public.png"), 1, nullptr);
    if (dest == nullptr) {
        CFRelease(png_data);
        CGImageRelease(cg_image);
        error = "初始化 PNG 编码器失败";
        return std::nullopt;
    }
    CGImageDestinationAddImage(dest, cg_image, nullptr);
    const bool ok = CGImageDestinationFinalize(dest);
    CFRelease(dest);
    CGImageRelease(cg_image);
    if (!ok) {
        CFRelease(png_data);
        error = "剪贴板 TIFF/位图转 PNG 失败";
        return std::nullopt;
    }

    const UInt8* ptr = CFDataGetBytePtr(png_data);
    const CFIndex length = CFDataGetLength(png_data);
    std::vector<unsigned char> out;
    if (ptr != nullptr && length > 0) {
        out.assign(ptr, ptr + static_cast<std::size_t>(length));
    }
    CFRelease(png_data);
    if (out.empty()) {
        error = "PNG 编码结果为空";
        return std::nullopt;
    }
    return out;
}

std::vector<std::string> CollectPasteboardTypes(NSPasteboard* pb) {
    std::vector<std::string> out;
    if (pb == nil) {
        return out;
    }
    NSArray<NSPasteboardType>* types = [pb types];
    if (types == nil) {
        return out;
    }
    out.reserve([types count]);
    for (NSPasteboardType t in types) {
        if (t == nil) {
            continue;
        }
        const char* utf8 = [t UTF8String];
        if (utf8 != nullptr && utf8[0] != '\0') {
            out.emplace_back(utf8);
        }
    }
    return out;
}

struct PasteboardFileInspection {
    MacPasteboardFileUrlKind kind = MacPasteboardFileUrlKind::None;
    std::string local_path;
};

PasteboardFileInspection InspectPasteboardFileUrl(NSPasteboard* pb) {
    PasteboardFileInspection info;
    if (pb == nil) {
        return info;
    }
    NSArray<Class>* classes = @[ [NSURL class] ];
    NSDictionary* options = @{NSPasteboardURLReadingFileURLsOnlyKey : @YES};
    NSArray<NSURL*>* urls = [pb readObjectsForClasses:classes options:options];
    if (urls == nil || [urls count] == 0) {
        return info;
    }
    NSURL* first = [urls firstObject];
    if (first == nil || ![first isFileURL]) {
        return info;
    }
    NSString* ns_path = [first path];
    if (ns_path == nil || [ns_path length] == 0) {
        return info;
    }
    const char* utf8 = [ns_path UTF8String];
    if (utf8 == nullptr || utf8[0] == '\0') {
        return info;
    }
    BOOL is_dir = NO;
    if (![[NSFileManager defaultManager] fileExistsAtPath:ns_path isDirectory:&is_dir]) {
        // 文件尚未落盘或仅为临时 promise URL:不阻断剪贴板上同时存在的 PNG/JPEG/TIFF 位图。
        return info;
    }
    info.local_path = utf8;
    if (is_dir) {
        info.kind = MacPasteboardFileUrlKind::ExistingNonImageItem;
        return info;
    }
    if (IsSupportedClipboardImageExtension(info.local_path)) {
        info.kind = MacPasteboardFileUrlKind::ExistingImageFile;
    } else {
        info.kind = MacPasteboardFileUrlKind::ExistingNonImageItem;
    }
    return info;
}

std::optional<ClipboardImage> TryReadDirectTypedBytes(NSPasteboard* pb,
                                                      const std::string& type_utf8,
                                                      MacPasteboardImageStrategy strategy,
                                                      std::size_t max_bytes,
                                                      std::string& error,
                                                      bool* exceeded_limit) {
    if (exceeded_limit != nullptr) {
        *exceeded_limit = false;
    }
    NSString* ns_type = [NSString stringWithUTF8String:type_utf8.c_str()];
    if (ns_type == nil) {
        return std::nullopt;
    }
    NSData* data = [pb dataForType:ns_type];
    if (data == nil || [data length] == 0) {
        return std::nullopt;
    }
    const auto* raw = static_cast<const unsigned char*>([data bytes]);
    const std::size_t len = static_cast<std::size_t>([data length]);

    std::string media_type;
    std::string extension;
    switch (strategy) {
        case MacPasteboardImageStrategy::DirectPng:
            if (!HasPngSignature(raw, len)) return std::nullopt;
            media_type = "image/png";
            extension = "png";
            break;
        case MacPasteboardImageStrategy::DirectJpeg:
            if (!HasJpegSignature(raw, len)) return std::nullopt;
            media_type = "image/jpeg";
            extension = "jpg";
            break;
        case MacPasteboardImageStrategy::DirectWebp:
            if (!HasWebpSignature(raw, len)) return std::nullopt;
            media_type = "image/webp";
            extension = "webp";
            break;
        case MacPasteboardImageStrategy::DirectGif:
            if (!HasGifSignature(raw, len)) return std::nullopt;
            media_type = "image/gif";
            extension = "gif";
            break;
        default:
            return std::nullopt;
    }

    if (len > max_bytes) {
        error = "剪贴板图片超过大小上限";
        if (exceeded_limit != nullptr) {
            *exceeded_limit = true;
        }
        return std::nullopt;
    }
    return ClipboardImage{std::vector<unsigned char>(raw, raw + len), std::move(media_type),
                          std::move(extension)};
}

std::optional<ClipboardImage> ReadLocalImageFileFromPasteboard(const std::string& path_utf8,
                                                               std::size_t max_bytes,
                                                               std::string& error) {
    NSString* ns_path = [NSString stringWithUTF8String:path_utf8.c_str()];
    NSData* file_data = ns_path != nil ? [NSData dataWithContentsOfFile:ns_path] : nil;
    if (file_data == nil || [file_data length] == 0) {
        error = "无法读取剪贴板中的图片文件";
        return std::nullopt;
    }
    const auto* raw = static_cast<const unsigned char*>([file_data bytes]);
    const std::size_t len = static_cast<std::size_t>([file_data length]);
    if (IsDirectWireImageExtension(path_utf8)) {
        if (HasPngSignature(raw, len)) {
            if (len > max_bytes) {
                error = "剪贴板图片超过大小上限";
                return std::nullopt;
            }
            return ClipboardImage{std::vector<unsigned char>(raw, raw + len), "image/png", "png"};
        }
        if (HasJpegSignature(raw, len)) {
            if (len > max_bytes) {
                error = "剪贴板图片超过大小上限";
                return std::nullopt;
            }
            return ClipboardImage{std::vector<unsigned char>(raw, raw + len), "image/jpeg", "jpg"};
        }
        if (HasWebpSignature(raw, len)) {
            if (len > max_bytes) {
                error = "剪贴板图片超过大小上限";
                return std::nullopt;
            }
            return ClipboardImage{std::vector<unsigned char>(raw, raw + len), "image/webp", "webp"};
        }
        if (HasGifSignature(raw, len)) {
            if (len > max_bytes) {
                error = "剪贴板图片超过大小上限";
                return std::nullopt;
            }
            return ClipboardImage{std::vector<unsigned char>(raw, raw + len), "image/gif", "gif"};
        }
    }

    auto png = TranscodeDataToPng(file_data, error);
    if (!png.has_value()) {
        return std::nullopt;
    }
    if (png->size() > max_bytes) {
        error = "剪贴板图片转 PNG 后超过大小上限";
        return std::nullopt;
    }
    return ClipboardImage{std::move(*png), "image/png", "png"};
}

}  // namespace

bool ClipboardLikelyAvailable() {
    if (IsRemoteSshSession()) {
        return StdinIsInteractive();
    }
    return true;
}

ClipboardResult CopyTextToClipboard(const std::string& utf8_text, std::string& error_detail) {
    if (IsRemoteSshSession()) {
        if (!StdinIsInteractive()) {
            error_detail = "stdin 不是终端";
            return ClipboardResult::Unsupported;
        }
        if (utf8_text.size() > 100 * 1024) {
            error_detail = "文本超长(OSC 52 大载荷多数终端拒收)";
            return ClipboardResult::Failure;
        }
        const std::string sequence =
            "\x1b]52;c;" + platform::Base64Encode(std::string_view(utf8_text)) + "\x07";
        if (std::fwrite(sequence.data(), 1, sequence.size(), stdout) != sequence.size()) {
            error_detail = "写终端失败";
            return ClipboardResult::Failure;
        }
        std::fflush(stdout);
        error_detail = "OSC 52 序列已写入,剪贴板是否更新取决于终端设置";
        return ClipboardResult::Ok;
    }

    std::lock_guard<std::mutex> lock(ClipboardMutex());
    @autoreleasepool {
        NSPasteboard* pb = NSPasteboard.generalPasteboard;
        if (pb == nil) {
            error_detail = "无法访问 macOS NSPasteboard";
            return ClipboardResult::Failure;
        }
        NSString* ns_text = [[NSString alloc] initWithBytes:utf8_text.data()
                                                     length:utf8_text.size()
                                                   encoding:NSUTF8StringEncoding];
        if (ns_text == nil) {
            error_detail = "UTF-8 文本转换 NSString 失败";
            return ClipboardResult::Failure;
        }
        [pb clearContents];
        if (![pb setString:ns_text forType:NSPasteboardTypeString]) {
            error_detail = "写入 NSPasteboard 失败";
            return ClipboardResult::Failure;
        }
        return ClipboardResult::Ok;
    }
}

bool ClipboardHasImage() {
    if (IsRemoteSshSession()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(ClipboardMutex());
    @autoreleasepool {
        NSPasteboard* pb = NSPasteboard.generalPasteboard;
        if (pb == nil) {
            return false;
        }
        const std::vector<std::string> types = CollectPasteboardTypes(pb);
        const PasteboardFileInspection file_info = InspectPasteboardFileUrl(pb);
        const MacPasteboardImagePlan plan = SelectMacPasteboardImagePlan(types, file_info.kind);
        return plan.has_image();
    }
}

std::optional<ClipboardImage> ReadClipboardImage(std::size_t max_bytes, std::string& error) {
    if (IsRemoteSshSession()) {
        error = "SSH 远程会话无法直接读取本机 macOS 剪贴板图片(可直接拖拽图片或粘贴本地路径)";
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(ClipboardMutex());
    @autoreleasepool {
        NSPasteboard* pb = NSPasteboard.generalPasteboard;
        if (pb == nil) {
            error = "无法访问 macOS NSPasteboard";
            return std::nullopt;
        }

        std::vector<std::string> remaining_types = CollectPasteboardTypes(pb);
        const PasteboardFileInspection file_info = InspectPasteboardFileUrl(pb);

        // 按严格优先级尝试:1) PNG -> 2) JPEG -> 3) 本地图片文件 -> 4) WebP/GIF -> 5) TIFF 转 PNG。
        // 若高优先类型数据损坏/为空则移除该类型顺延下一优先级;若确实超限则立即返回超限错误,不退回更大 TIFF。
        while (true) {
            const MacPasteboardImagePlan plan =
                SelectMacPasteboardImagePlan(remaining_types, file_info.kind);
            if (!plan.has_image()) {
                break;
            }
            if (plan.strategy == MacPasteboardImageStrategy::ReadImageFileUrl) {
                return ReadLocalImageFileFromPasteboard(file_info.local_path, max_bytes, error);
            }
            if (plan.strategy == MacPasteboardImageStrategy::DirectPng ||
                plan.strategy == MacPasteboardImageStrategy::DirectJpeg ||
                plan.strategy == MacPasteboardImageStrategy::DirectWebp ||
                plan.strategy == MacPasteboardImageStrategy::DirectGif) {
                bool exceeded = false;
                if (auto direct = TryReadDirectTypedBytes(pb, plan.selected_type, plan.strategy,
                                                          max_bytes, error, &exceeded);
                    direct.has_value()) {
                    return direct;
                }
                if (exceeded) {
                    return std::nullopt;
                }
            } else if (plan.strategy == MacPasteboardImageStrategy::TranscodeToPng) {
                NSString* ns_type = [NSString stringWithUTF8String:plan.selected_type.c_str()];
                NSData* raw_data = ns_type != nil ? [pb dataForType:ns_type] : nil;
                if (raw_data != nil && [raw_data length] > 0) {
                    auto png = TranscodeDataToPng(raw_data, error);
                    if (png.has_value()) {
                        if (png->size() > max_bytes) {
                            error = "剪贴板图片转 PNG 后超过大小上限";
                            return std::nullopt;
                        }
                        return ClipboardImage{std::move(*png), "image/png", "png"};
                    }
                }
            }

            // 当前选中的表示无效:剔除该类型继续按优先级尝试下一项(例如空 PNG 回退 JPEG/TIFF)。
            remaining_types.erase(
                std::remove(remaining_types.begin(), remaining_types.end(), plan.selected_type),
                remaining_types.end());
        }

        // 最后兜底:对部分仅提供自定义 NSImage 表示的第三方应用合成 TIFF -> PNG
        // (Finder 复制非图片文件时跳过,避免把普通文件图标当截图贴出)。
        if (file_info.kind != MacPasteboardFileUrlKind::ExistingNonImageItem) {
            NSImage* image = [[NSImage alloc] initWithPasteboard:pb];
            if (image != nil) {
                NSData* tiff = [image TIFFRepresentation];
                if (tiff != nil && [tiff length] > 0) {
                    auto png = TranscodeDataToPng(tiff, error);
                    if (png.has_value()) {
                        if (png->size() > max_bytes) {
                            error = "剪贴板图片转 PNG 后超过大小上限";
                            return std::nullopt;
                        }
                        return ClipboardImage{std::move(*png), "image/png", "png"};
                    }
                }
            }
        }

        if (file_info.kind == MacPasteboardFileUrlKind::ExistingNonImageItem) {
            error = "剪贴板中是普通文件而非图片";
        } else if (error.empty()) {
            error = "剪贴板里没有图片";
        }
        return std::nullopt;
    }
}

std::optional<std::vector<unsigned char>> ReadClipboardImagePng(std::size_t max_bytes,
                                                                std::string& error) {
    auto img = ReadClipboardImage(max_bytes, error);
    if (!img.has_value()) {
        return std::nullopt;
    }
    if (img->media_type == "image/png") {
        return std::move(img->bytes);
    }
    @autoreleasepool {
        NSData* data = [NSData dataWithBytes:img->bytes.data() length:img->bytes.size()];
        auto png = TranscodeDataToPng(data, error);
        if (!png.has_value()) {
            return std::nullopt;
        }
        if (png->size() > max_bytes) {
            error = "剪贴板图片转 PNG 后超过大小上限";
            return std::nullopt;
        }
        return png;
    }
}

std::optional<std::string> ReadClipboardTextUtf8(std::string& error) {
    if (IsRemoteSshSession()) {
        error = "SSH 远程会话无法直接读取剪贴板文本(请使用终端粘贴快捷键)";
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(ClipboardMutex());
    @autoreleasepool {
        NSPasteboard* pb = NSPasteboard.generalPasteboard;
        if (pb == nil) {
            error = "无法访问 macOS NSPasteboard";
            return std::nullopt;
        }
        NSString* str = [pb stringForType:NSPasteboardTypeString];
        if (str != nil && [str length] > 0) {
            const char* utf8 = [str UTF8String];
            if (utf8 != nullptr && utf8[0] != '\0') {
                return std::string(utf8);
            }
        }
        const PasteboardFileInspection file_info = InspectPasteboardFileUrl(pb);
        if (file_info.kind == MacPasteboardFileUrlKind::ExistingNonImageItem &&
            !file_info.local_path.empty()) {
            return file_info.local_path;
        }
        error = "剪贴板里没有文本";
        return std::nullopt;
    }
}

}  // namespace lubancode::platform

#endif  // __APPLE__
