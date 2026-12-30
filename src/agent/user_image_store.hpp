// 用户输入图片的本地内容寻址缓存、去重、提交绑定与服务端文件引用登记。
//
// 职责:
//   1. 内容寻址缓存与去重:图片首次进入时算原始字节 SHA-256,命中内存缓存时直接
//      复用已有尺寸校验结果与 Base64 编码(零重读、零重编码);未命中则原子落盘到
//      <cache_dir>/<sha256>.<ext>,供跨轮按需恢复与 /resume 会话恢复使用。
//   2. 输入框待发送附件绑定:[Image #1] 等折叠占位在编辑器提交(或入忙碌队列)时
//      按提交正文绑定附件引用清单,TurnRunner / PrepareImageInput 据此还原图片块,
//      保证聊天记录、转录、滚屏与 JSONL 不暴露冗长绝对路径或 Base64。
//   3. Provider 文件引用登记:支持 file_id / file_uri 的有状态 Provider 可按
//      (provider_key, sha256) 登记并复用服务端文件引用。
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "api/types.hpp"

namespace lubancode::agent {

inline constexpr std::size_t kMaxUserImageBytes = 5U * 1024U * 1024U;

enum class UserImageErrorKind {
    MissingPath,
    NotFound,
    NotRegularFile,
    UnsupportedType,
    TooLarge,
    ReadFailed,
    InvalidImage,
};

struct UserImageError {
    UserImageErrorKind kind = UserImageErrorKind::ReadFailed;
    std::string path;
};

struct CachedUserImage {
    std::string sha256;
    std::string media_type;
    std::string extension;  // "png" / "jpg" / "gif" / "webp"
    std::string base64_data;
    std::string filename;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::size_t byte_size = 0;
    std::filesystem::path cache_path;
};

struct BoundImageAttachment {
    int index = 1;  // 1-based: [Image #1] -> 1
    std::string sha256;
    std::string filename;
    std::string media_type;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::size_t byte_size = 0;
};

class UserImageStore {
public:
    explicit UserImageStore(std::optional<std::filesystem::path> explicit_cache_dir = std::nullopt);

    // 覆盖落盘目录(单测隔离用;传 nullopt 恢复默认路径解析)。不会清空内存缓存,
    // 需要干净环境可配合 ClearForTest()。
    void SetCacheDirOverride(std::optional<std::filesystem::path> dir);
    std::filesystem::path CacheDir() const;

    // 从本地路径读入并缓存图片(相同路径或不同路径但内容相同均按 SHA-256 复用缓存)。
    std::expected<CachedUserImage, UserImageError> IngestFile(std::string_view utf8_path);

    // 从内存字节(如剪贴板 PNG)读入并缓存图片。declared_media_type 为空时按魔数自动识别。
    std::expected<CachedUserImage, UserImageError> IngestBytes(
        std::span<const std::uint8_t> bytes, std::string_view preferred_filename,
        std::string_view declared_media_type = {});

    // 按 SHA-256 取回缓存图片(先查内存,未命中再从磁盘缓存校验 SHA-256 读回)。
    std::optional<CachedUserImage> LoadBySha256(std::string_view sha256,
                                                std::string_view fallback_filename = {});

    // 转成可直接进 api::Message 的 ImageBlock。
    static api::ImageBlock ToImageBlock(const CachedUserImage& cached, int attachment_index = 0,
                                        std::string_view override_filename = {});

    // ---- 输入框提交/排队的 [Image #N] 绑定账 ----
    void BindSubmission(std::string submitted_text, std::vector<BoundImageAttachment> attachments);
    std::optional<std::vector<BoundImageAttachment>> PeekSubmission(
        std::string_view submitted_text) const;
    std::optional<std::vector<BoundImageAttachment>> ConsumeSubmission(
        std::string_view submitted_text);
    // 最近一次提交里的 #N 映射兜底(PreUser 钩子改写提交正文、仅保留 [Image #N] 时用)。
    std::optional<BoundImageAttachment> LookupRecentIndex(int index) const;

    // ---- Provider 服务端文件引用缓存(file_id / file_uri) ----
    void RememberProviderFileRef(std::string_view provider_key, std::string_view sha256,
                                 std::string file_ref);
    std::optional<std::string> LookupProviderFileRef(std::string_view provider_key,
                                                     std::string_view sha256) const;

    // ---- 统计与测试观测口 ----
    std::size_t cached_count() const;
    std::size_t cache_hit_count() const;
    std::size_t base64_encode_count() const;
    void ClearForTest();

private:
    std::filesystem::path ResolveCacheDirLocked() const;
    void PersistToDiskBestEffortLocked(CachedUserImage& entry,
                                       std::span<const std::uint8_t> raw_bytes);

    mutable std::mutex mutex_;
    std::optional<std::filesystem::path> cache_dir_override_;
    std::map<std::string, CachedUserImage> memory_cache_;
    // (path, file_size, mtime_ns) -> sha256:同路径未改动的文件连磁盘重读都省掉。
    struct FileStatKey {
        std::size_t size = 0;
        std::int64_t mtime_ticks = 0;
        std::string sha256;
    };
    std::map<std::string, FileStatKey> path_stat_cache_;

    struct PendingSubmissionEntry {
        std::string text;
        std::vector<BoundImageAttachment> attachments;
    };
    std::deque<PendingSubmissionEntry> pending_submissions_;
    std::map<int, BoundImageAttachment> recent_by_index_;

    // (provider_key, sha256) -> file_id / file_uri
    std::map<std::pair<std::string, std::string>, std::string> provider_file_refs_;

    std::size_t cache_hits_ = 0;
    std::size_t base64_encodes_ = 0;
};

// 进程级共享图片缓存仓。
UserImageStore& DefaultUserImageStore();

// 支持的用户图片扩展名 -> 标准 MIME(png/jpg/jpeg/gif/webp)。
std::optional<std::string> UserImageMediaTypeForPath(std::string_view path);

}  // namespace lubancode::agent
