// macOS NSPasteboard 剪贴板图片格式主动优选纯函数(跨平台可单测)。
//
// 背景:
//   macOS 原生截图、PixPin、CleanShot X、浏览器等复制图片时,通常会在同一剪贴板项上
//   同时放入未压缩/低压缩的 `public.tiff`(例如 6.55 MB)与高压缩的 `public.png`
//   (例如 888 KB)或 `public.jpeg`,且 `pasteboard.types` 往往把 `public.tiff` 排在最前!
//   若直接读取剪贴板返回的第一种图片格式,不仅会平白增加约 7~10 倍的数据量,甚至可能
//   撞上 5 MB 附件上限导致贴图失败。
//
// 优选顺序(严格主动挑格式,绝不按 pasteboard.types 原始顺序盲取首个):
//   1. PNG 直读 (`public.png` / `Apple PNG pasteboard type`) —— 零重编码,体积远小于 TIFF;
//   2. JPEG 直读 (`public.jpeg` / `public.jpg` / `Apple JPEG pasteboard type` /
//      `CorePasteboardFlavorType 0x4A504547`) —— 零重编码,避免 JPEG 转 PNG 体积暴涨;
//   3. Finder 复制的本地图片文件 (`public.file-url` 指向真实存在的本地图片:
//      png/jpg/jpeg/gif/webp 直读原字节,tiff/heic/bmp 经 ImageIO 转 PNG);
//   4. 若 `public.file-url` 指向真实存在的本地非图片文件或目录(如复制 `main.cpp`),
//      则判定为普通文件复制而非图片(忽略 Finder 附带的 64x64 文件图标 TIFF,交由文本粘贴处理);
//   5. WebP / GIF 直读 (`org.webmproject.webp` / `com.compuserve.gif`);
//   6. TIFF 及其他系统位图 (`public.tiff` / `NeXT TIFF v4.0 pasteboard type` /
//      `public.heic` / `public.heif` / `com.microsoft.bmp`) —— 最后才经 ImageIO 转为 PNG。
#pragma once

#include <cctype>
#include <string>
#include <string_view>
#include <vector>

namespace lubancode::platform {

enum class MacPasteboardFileUrlKind {
    None,                  // 剪贴板上无本地文件 URL(或仅为未落盘的临时引用)
    ExistingImageFile,     // 指向磁盘上真实存在的图片文件(.png/.jpg/.tiff 等)
    ExistingNonImageItem,  // 指向磁盘上真实存在的非图片文件或目录(Finder 复制代码文件/文件夹)
};

enum class MacPasteboardImageStrategy {
    None,              // 剪贴板不含图片(走普通文本粘贴)
    DirectPng,         // 直接读取原始 PNG 字节(image/png)
    DirectJpeg,        // 直接读取原始 JPEG 字节(image/jpeg)
    DirectWebp,        // 直接读取原始 WebP 字节(image/webp)
    DirectGif,         // 直接读取原始 GIF 字节(image/gif)
    ReadImageFileUrl,  // 读取本地图片文件(原生支持格式直读,其余转 PNG)
    TranscodeToPng,    // 读取 TIFF / HEIC / BMP 等并经 ImageIO 编码为 PNG
};

struct MacPasteboardImagePlan {
    MacPasteboardImageStrategy strategy = MacPasteboardImageStrategy::None;
    std::string selected_type;  // 选中的 NSPasteboardType(ReadImageFileUrl / None 时可为空)

    bool has_image() const { return strategy != MacPasteboardImageStrategy::None; }
};

namespace detail {

inline std::string LowerAsciiCopy(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

inline std::string FindFirstMatchingPasteboardType(
    const std::vector<std::string>& available_types,
    std::initializer_list<std::string_view> candidates) {
    for (std::string_view wanted : candidates) {
        const std::string wanted_lower = LowerAsciiCopy(wanted);
        for (const std::string& actual : available_types) {
            if (LowerAsciiCopy(actual) == wanted_lower) {
                return actual;
            }
        }
    }
    return {};
}

}  // namespace detail

inline bool IsDirectWireImageExtension(std::string_view path) {
    const std::size_t dot = path.find_last_of('.');
    if (dot == std::string_view::npos) {
        return false;
    }
    const std::string ext = detail::LowerAsciiCopy(path.substr(dot));
    return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".gif" || ext == ".webp";
}

inline bool IsSupportedClipboardImageExtension(std::string_view path) {
    if (IsDirectWireImageExtension(path)) {
        return true;
    }
    const std::size_t dot = path.find_last_of('.');
    if (dot == std::string_view::npos) {
        return false;
    }
    const std::string ext = detail::LowerAsciiCopy(path.substr(dot));
    return ext == ".tiff" || ext == ".tif" || ext == ".bmp" || ext == ".heic" || ext == ".heif";
}

// 根据 NSPasteboard 当前声明的 types 列表(无论原始排列顺序如何)与本地文件 URL 状态,
// 主动挑选最优图片读取方案。
inline MacPasteboardImagePlan SelectMacPasteboardImagePlan(
    const std::vector<std::string>& available_types,
    MacPasteboardFileUrlKind file_url_kind = MacPasteboardFileUrlKind::None) {
    // 1. 第一优先级:PNG(避免同时存在 6.55 MB TIFF + 888 KB PNG 时误取 TIFF)。
    if (std::string png_type = detail::FindFirstMatchingPasteboardType(
            available_types, {"public.png", "Apple PNG pasteboard type"});
        !png_type.empty()) {
        return {MacPasteboardImageStrategy::DirectPng, std::move(png_type)};
    }

    // 2. 第二优先级:JPEG(避免复制 JPEG 时误取系统合成的巨型未压缩 TIFF 或重编码膨胀为 PNG)。
    if (std::string jpeg_type = detail::FindFirstMatchingPasteboardType(
            available_types,
            {"public.jpeg", "public.jpg", "Apple JPEG pasteboard type",
             "CorePasteboardFlavorType 0x4A504547"});
        !jpeg_type.empty()) {
        return {MacPasteboardImageStrategy::DirectJpeg, std::move(jpeg_type)};
    }

    // 3. Finder 复制本地图片文件 / 排除 Finder 复制普通代码文件附带的文件图标 TIFF。
    if (file_url_kind == MacPasteboardFileUrlKind::ExistingImageFile) {
        return {MacPasteboardImageStrategy::ReadImageFileUrl, {}};
    }
    if (file_url_kind == MacPasteboardFileUrlKind::ExistingNonImageItem) {
        return {MacPasteboardImageStrategy::None, {}};
    }

    // 4. WebP / GIF 原生压缩格式直读(优于未压缩 TIFF)。
    if (std::string webp_type = detail::FindFirstMatchingPasteboardType(
            available_types, {"org.webmproject.webp", "public.webp"});
        !webp_type.empty()) {
        return {MacPasteboardImageStrategy::DirectWebp, std::move(webp_type)};
    }
    if (std::string gif_type = detail::FindFirstMatchingPasteboardType(
            available_types, {"com.compuserve.gif"});
        !gif_type.empty()) {
        return {MacPasteboardImageStrategy::DirectGif, std::move(gif_type)};
    }

    // 5. 最后兜底:TIFF / HEIC / BMP 等经 ImageIO 转换为 PNG。
    if (std::string bitmap_type = detail::FindFirstMatchingPasteboardType(
            available_types,
            {"public.tiff", "NeXT TIFF v4.0 pasteboard type", "public.heic", "public.heif",
             "com.microsoft.bmp", "com.apple.pict"});
        !bitmap_type.empty()) {
        return {MacPasteboardImageStrategy::TranscodeToPng, std::move(bitmap_type)};
    }

    return {MacPasteboardImageStrategy::None, {}};
}

}  // namespace lubancode::platform
