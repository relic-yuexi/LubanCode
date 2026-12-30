#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "agent/user_image_store.hpp"
#include "api/types.hpp"

namespace lubancode::cli {

constexpr std::size_t kMaxImageBytes = agent::kMaxUserImageBytes;

enum class ImageInputErrorKind {
    MissingPath,
    NotFound,
    NotRegularFile,
    UnsupportedType,
    TooLarge,
    ReadFailed,
    InvalidImage,
};

struct ImageInputError {
    ImageInputErrorKind kind = ImageInputErrorKind::ReadFailed;
    std::string path;
};

struct ImageAttachmentInfo {
    std::string filename;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    int index = 0;
    std::string sha256;
    std::size_t byte_size = 0;
};

struct PreparedImageInput {
    api::Message message;
    std::vector<ImageAttachmentInfo> attachments;
};

// 内联 @图片词元在 UTF-8 输入串里的半开字节区间 [start, end) 与解包后的路径。
struct InlineImageSpan {
    std::size_t start = 0;
    std::size_t end = 0;
    std::string path;
};

// /image 兼容命令解析结果:支持 1..N 个图片路径后紧跟自然语言描述文字,
// 不再把后续提问文字误判成图片路径。
struct ParsedImageSlashCommand {
    bool is_image_command = false;
    std::vector<std::string> paths;
    std::string trailing_text;
};

// 判断路径扩展名是否属于受支持图片(png/jpg/jpeg/gif/webp,大小写不敏感)。
bool LooksLikeImagePath(std::string_view path);

// 展开路径开头的 ~/ 或 ~\ 到用户主目录(无法解析主目录时原样返回)。
std::string ExpandImageUserPath(std::string_view raw_path);

// 标准占位符文本:1 -> "[Image #1]"。
std::string FormatImagePlaceholder(int index);

// 定位普通输入里的全部内联 @图片路径 词元(支持 @path、@"a b.png"、@'a b.png'、
// @<a b.png>、@/path/a\ b.png 以及紧跟中英文句读标点)。普通代码文件/目录的 @提及不命中。
std::vector<InlineImageSpan> FindInlineImageSpans(std::string_view input);

// 抓普通输入里以空白开头的 @图片路径。
std::vector<std::string> ParseInlineImagePaths(std::string_view input);

// 识别终端拖入/Finder 粘贴的图片路径载荷(支持裸路径、含空格单双引号、POSIX 反斜杠转义、
// file:// URI 以及一次拖入多张图片)。只有整段粘贴内容全部对应磁盘上真实存在的常规图片文件时
// 才返回路径列表;普通代码或散文粘贴返回空 vector,绝不误拦常规文本粘贴。
std::vector<std::string> ParseDroppedImagePaths(std::string_view pasted_text);

// 解析 /image <路径...> [附加描述文字]。
ParsedImageSlashCommand ParseImageSlashCommand(std::string_view input);

// png/jpg/jpeg/gif/webp -> MIME;其他扩展名不给过。
std::optional<std::string> MediaTypeForPath(std::string_view path);

// 标准 base64,无换行。
std::string Base64Encode(const std::vector<std::uint8_t>& bytes);

// 统一图片入仓入口:所有输入方式(@路径、@选择器、剪贴板、拖拽、/image)共用同一套校验与缓存。
std::expected<agent::CachedUserImage, ImageInputError> IngestImageAttachment(
    std::string_view input_path, agent::UserImageStore* store = nullptr);
std::expected<agent::CachedUserImage, ImageInputError> IngestClipboardImageAttachment(
    std::span<const std::uint8_t> image_bytes, std::string_view preferred_filename = {},
    agent::UserImageStore* store = nullptr);

// 把待提交文本(含 [Image #N] 绑定附件、内联 @图片路径 或非交互 /image 命令)
// 按原始图文混排顺序组装成 api::Message。consume_binding=true 时消费提交绑定槽。
std::expected<PreparedImageInput, ImageInputError> PrepareImageInput(
    std::string_view input, bool consume_binding = false,
    agent::UserImageStore* store = nullptr);

}  // namespace lubancode::cli
