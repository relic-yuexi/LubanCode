#include "agent/user_image_store.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <fstream>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#include "agent/model_image_store.hpp"
#include "config/runtime_paths.hpp"
#include "platform/base64.hpp"
#include "platform/paths.hpp"
#include "platform/sha256.hpp"

namespace lubancode::agent {

namespace {

namespace fs = std::filesystem;

std::string ToLowerAscii(std::string text) {
    for (char& c : text) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

std::string ExtensionForMime(std::string_view mime) {
    if (mime == "image/png") return "png";
    if (mime == "image/jpeg") return "jpg";
    if (mime == "image/gif") return "gif";
    if (mime == "image/webp") return "webp";
    return {};
}

bool IsValidSha256Hex(std::string_view sha) {
    if (sha.size() != 64) {
        return false;
    }
    for (char c : sha) {
        const bool digit = c >= '0' && c <= '9';
        const bool lower_hex = c >= 'a' && c <= 'f';
        const bool upper_hex = c >= 'A' && c <= 'F';
        if (!digit && !lower_hex && !upper_hex) {
            return false;
        }
    }
    return true;
}

}  // namespace

std::optional<std::string> UserImageMediaTypeForPath(std::string_view path) {
    const std::string ext =
        ToLowerAscii(platform::PathToUtf8(platform::Utf8ToPath(std::string(path)).extension()));
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".gif") return "image/gif";
    if (ext == ".webp") return "image/webp";
    return std::nullopt;
}

UserImageStore::UserImageStore(std::optional<std::filesystem::path> explicit_cache_dir)
    : cache_dir_override_(std::move(explicit_cache_dir)) {}

void UserImageStore::SetCacheDirOverride(std::optional<std::filesystem::path> dir) {
    std::lock_guard<std::mutex> lock(mutex_);
    cache_dir_override_ = std::move(dir);
}

std::filesystem::path UserImageStore::CacheDir() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ResolveCacheDirLocked();
}

std::filesystem::path UserImageStore::ResolveCacheDirLocked() const {
    if (cache_dir_override_.has_value()) {
        return *cache_dir_override_;
    }
    const auto env = config::CaptureProcessEnv();
    if (const auto resolved = config::ResolveRuntimePaths(env);
        resolved.has_value() && resolved->app_root_active && resolved->data_root.has_value()) {
        return *resolved->data_root / "cache" / "images";
    }
    if (const auto home = platform::HomeDir(); home.has_value() && !home->empty()) {
        return platform::Utf8ToPath(*home) / ".lubancode" / "cache" / "images";
    }
    std::error_code ec;
    const fs::path tmp = fs::temp_directory_path(ec);
    if (!ec && !tmp.empty()) {
        return tmp / "lubancode-image-cache";
    }
    return fs::path("lubancode-image-cache");
}

void UserImageStore::PersistToDiskBestEffortLocked(CachedUserImage& entry,
                                                   std::span<const std::uint8_t> raw_bytes) {
    if (entry.sha256.empty() || entry.extension.empty() || raw_bytes.empty()) {
        return;
    }
    const fs::path dir = ResolveCacheDirLocked();
    std::error_code ec;
    fs::create_directories(platform::FileIoPath(dir), ec);
    if (ec) {
        return;
    }
    const fs::path target = dir / (entry.sha256 + "." + entry.extension);
    if (fs::exists(platform::FileIoPath(target), ec) && !ec) {
        entry.cache_path = target;
        return;
    }
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path temp =
        dir / (entry.sha256 + ".tmp-" + std::to_string(stamp) + "." + entry.extension);
    {
        std::ofstream out(platform::FileIoPath(temp), std::ios::binary | std::ios::trunc);
        if (!out) {
            return;
        }
        out.write(reinterpret_cast<const char*>(raw_bytes.data()),
                  static_cast<std::streamsize>(raw_bytes.size()));
        out.flush();
        if (!out) {
            out.close();
            fs::remove(platform::FileIoPath(temp), ec);
            return;
        }
    }
#ifndef _WIN32
    ::chmod(temp.c_str(), S_IRUSR | S_IWUSR);
#endif
    if (const auto replaced = platform::ReplaceFileAtomically(temp, target); replaced.has_value()) {
        entry.cache_path = target;
    } else {
        fs::remove(platform::FileIoPath(temp), ec);
        if (fs::exists(platform::FileIoPath(target), ec) && !ec) {
            entry.cache_path = target;
        }
    }
}

std::expected<CachedUserImage, UserImageError> UserImageStore::IngestBytes(
    std::span<const std::uint8_t> bytes, std::string_view preferred_filename,
    std::string_view declared_media_type) {
    if (bytes.size() > kMaxUserImageBytes) {
        return std::unexpected(
            UserImageError{UserImageErrorKind::TooLarge, std::string(preferred_filename)});
    }
    if (bytes.empty()) {
        return std::unexpected(
            UserImageError{UserImageErrorKind::InvalidImage, std::string(preferred_filename)});
    }

    const std::span<const std::byte> byte_span(reinterpret_cast<const std::byte*>(bytes.data()),
                                               bytes.size());
    const std::string sha256 = platform::Sha256Hex(byte_span);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto found = memory_cache_.find(sha256); found != memory_cache_.end()) {
            ++cache_hits_;
            CachedUserImage out = found->second;
            if (!preferred_filename.empty()) {
                out.filename = std::string(preferred_filename);
            }
            if (out.cache_path.empty() || !fs::exists(platform::FileIoPath(out.cache_path))) {
                PersistToDiskBestEffortLocked(found->second, bytes);
                out.cache_path = found->second.cache_path;
            }
            return out;
        }
    }

    const std::string raw_str(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    const ImageFormat sniffed = SniffImageFormat(raw_str);
    if (sniffed.mime_type.empty()) {
        return std::unexpected(
            UserImageError{UserImageErrorKind::InvalidImage, std::string(preferred_filename)});
    }
    if (!declared_media_type.empty() && sniffed.mime_type != declared_media_type) {
        return std::unexpected(
            UserImageError{UserImageErrorKind::InvalidImage, std::string(preferred_filename)});
    }
    const ImageDimensions dims = ReadImageDimensions(raw_str, sniffed.mime_type);
    if (dims.width == 0 || dims.height == 0) {
        return std::unexpected(
            UserImageError{UserImageErrorKind::InvalidImage, std::string(preferred_filename)});
    }

    CachedUserImage entry;
    entry.sha256 = sha256;
    entry.media_type = sniffed.mime_type;
    entry.extension = sniffed.extension;
    entry.base64_data = platform::Base64Encode(byte_span);
    entry.filename = preferred_filename.empty() ? ("image-" + sha256.substr(0, 8) + "." + sniffed.extension)
                                                : std::string(preferred_filename);
    entry.width = dims.width;
    entry.height = dims.height;
    entry.byte_size = bytes.size();

    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto raced = memory_cache_.find(sha256); raced != memory_cache_.end()) {
        ++cache_hits_;
        CachedUserImage out = raced->second;
        if (!preferred_filename.empty()) {
            out.filename = std::string(preferred_filename);
        }
        return out;
    }
    ++base64_encodes_;
    PersistToDiskBestEffortLocked(entry, bytes);
    memory_cache_.emplace(sha256, entry);
    return entry;
}

std::expected<CachedUserImage, UserImageError> UserImageStore::IngestFile(
    std::string_view utf8_path) {
    if (utf8_path.empty()) {
        return std::unexpected(UserImageError{UserImageErrorKind::MissingPath, {}});
    }
    const std::string input_path(utf8_path);
    const std::optional<std::string> media_type = UserImageMediaTypeForPath(input_path);
    if (!media_type.has_value()) {
        return std::unexpected(UserImageError{UserImageErrorKind::UnsupportedType, input_path});
    }

    const fs::path path = platform::Utf8ToPath(input_path);
    const fs::path io_path = platform::FileIoPath(path);
    std::error_code ec;
    if (!fs::exists(io_path, ec) || ec) {
        return std::unexpected(UserImageError{UserImageErrorKind::NotFound, input_path});
    }
    if (!fs::is_regular_file(io_path, ec) || ec) {
        return std::unexpected(UserImageError{UserImageErrorKind::NotRegularFile, input_path});
    }
    const std::uintmax_t file_size = fs::file_size(io_path, ec);
    if (ec) {
        return std::unexpected(UserImageError{UserImageErrorKind::ReadFailed, input_path});
    }
    if (file_size > kMaxUserImageBytes) {
        return std::unexpected(UserImageError{UserImageErrorKind::TooLarge, input_path});
    }

    const std::string filename = platform::PathToUtf8(path.filename());
    const std::string path_key = platform::PathComparisonKey(path);
    std::int64_t mtime_ticks = 0;
    if (const auto ftime = fs::last_write_time(io_path, ec); !ec) {
        mtime_ticks = static_cast<std::int64_t>(ftime.time_since_epoch().count());
    }

    // 快速命中:相同路径、相同大小与修改时间且仍在内存缓存中,连磁盘文件重读都省掉。
    if (!path_key.empty() && mtime_ticks != 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto stat_it = path_stat_cache_.find(path_key);
            stat_it != path_stat_cache_.end() &&
            stat_it->second.size == static_cast<std::size_t>(file_size) &&
            stat_it->second.mtime_ticks == mtime_ticks) {
            if (const auto mem_it = memory_cache_.find(stat_it->second.sha256);
                mem_it != memory_cache_.end()) {
                ++cache_hits_;
                CachedUserImage out = mem_it->second;
                if (!filename.empty()) {
                    out.filename = filename;
                }
                return out;
            }
        }
    }

    std::ifstream file(io_path, std::ios::binary);
    if (!file) {
        return std::unexpected(UserImageError{UserImageErrorKind::ReadFailed, input_path});
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(file_size));
    if (!bytes.empty()) {
        file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    if (!file && !bytes.empty()) {
        return std::unexpected(UserImageError{UserImageErrorKind::ReadFailed, input_path});
    }

    auto ingested = IngestBytes(bytes, filename, *media_type);
    if (!ingested.has_value()) {
        UserImageError err = ingested.error();
        err.path = input_path;
        return std::unexpected(std::move(err));
    }

    if (!path_key.empty() && mtime_ticks != 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        path_stat_cache_[path_key] =
            FileStatKey{static_cast<std::size_t>(file_size), mtime_ticks, ingested->sha256};
    }
    return ingested;
}

std::optional<CachedUserImage> UserImageStore::LoadBySha256(std::string_view sha256,
                                                            std::string_view fallback_filename) {
    if (!IsValidSha256Hex(sha256)) {
        return std::nullopt;
    }
    const std::string key = ToLowerAscii(std::string(sha256));
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = memory_cache_.find(key); it != memory_cache_.end()) {
            ++cache_hits_;
            CachedUserImage out = it->second;
            if (!fallback_filename.empty()) {
                out.filename = std::string(fallback_filename);
            }
            return out;
        }
    }

    // 内存未命中(例如新进程 /resume 恢复会话):从磁盘内容寻址缓存读回并严格验算 SHA-256。
    const fs::path dir = CacheDir();
    static constexpr const char* kExts[] = {"png", "jpg", "gif", "webp"};
    for (const char* ext : kExts) {
        const fs::path candidate = dir / (key + "." + ext);
        const fs::path io_candidate = platform::FileIoPath(candidate);
        std::error_code ec;
        if (!fs::is_regular_file(io_candidate, ec) || ec) {
            continue;
        }
        const std::uintmax_t size = fs::file_size(io_candidate, ec);
        if (ec || size == 0 || size > kMaxUserImageBytes) {
            continue;
        }
        std::ifstream file(io_candidate, std::ios::binary);
        if (!file) {
            continue;
        }
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
        file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!file) {
            continue;
        }
        const std::span<const std::byte> byte_span(reinterpret_cast<const std::byte*>(bytes.data()),
                                                   bytes.size());
        if (platform::Sha256Hex(byte_span) != key) {
            continue;  // 磁盘缓存被篡改或损坏,绝不采用
        }
        auto loaded = IngestBytes(bytes, fallback_filename);
        if (loaded.has_value()) {
            return *loaded;
        }
    }
    return std::nullopt;
}

api::ImageBlock UserImageStore::ToImageBlock(const CachedUserImage& cached, int attachment_index,
                                             std::string_view override_filename) {
    api::ImageBlock block;
    block.media_type = cached.media_type;
    block.data = cached.base64_data;
    block.filename =
        override_filename.empty() ? cached.filename : std::string(override_filename);
    block.width = cached.width;
    block.height = cached.height;
    block.sha256 = cached.sha256;
    block.byte_size = cached.byte_size;
    block.attachment_index = attachment_index;
    return block;
}

void UserImageStore::BindSubmission(std::string submitted_text,
                                    std::vector<BoundImageAttachment> attachments) {
    if (attachments.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& att : attachments) {
        if (att.index > 0) {
            recent_by_index_[att.index] = att;
        }
    }
    pending_submissions_.push_back(
        PendingSubmissionEntry{std::move(submitted_text), std::move(attachments)});
    while (pending_submissions_.size() > 64) {
        pending_submissions_.pop_front();
    }
}

std::optional<std::vector<BoundImageAttachment>> UserImageStore::PeekSubmission(
    std::string_view submitted_text) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : pending_submissions_) {
        if (entry.text == submitted_text) {
            return entry.attachments;
        }
    }
    return std::nullopt;
}

std::optional<std::vector<BoundImageAttachment>> UserImageStore::ConsumeSubmission(
    std::string_view submitted_text) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = pending_submissions_.begin(); it != pending_submissions_.end(); ++it) {
        if (it->text == submitted_text) {
            auto out = std::move(it->attachments);
            pending_submissions_.erase(it);
            return out;
        }
    }
    return std::nullopt;
}

std::optional<BoundImageAttachment> UserImageStore::LookupRecentIndex(int index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = recent_by_index_.find(index);
    if (it == recent_by_index_.end()) {
        return std::nullopt;
    }
    return it->second;
}

void UserImageStore::RememberProviderFileRef(std::string_view provider_key, std::string_view sha256,
                                             std::string file_ref) {
    if (provider_key.empty() || sha256.empty() || file_ref.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    provider_file_refs_[std::pair{std::string(provider_key), ToLowerAscii(std::string(sha256))}] =
        std::move(file_ref);
}

std::optional<std::string> UserImageStore::LookupProviderFileRef(std::string_view provider_key,
                                                                 std::string_view sha256) const {
    if (provider_key.empty() || sha256.empty()) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = provider_file_refs_.find(
        std::pair{std::string(provider_key), ToLowerAscii(std::string(sha256))});
    if (it == provider_file_refs_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::size_t UserImageStore::cached_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return memory_cache_.size();
}

std::size_t UserImageStore::cache_hit_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cache_hits_;
}

std::size_t UserImageStore::base64_encode_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return base64_encodes_;
}

void UserImageStore::ClearForTest() {
    std::lock_guard<std::mutex> lock(mutex_);
    memory_cache_.clear();
    path_stat_cache_.clear();
    pending_submissions_.clear();
    recent_by_index_.clear();
    provider_file_refs_.clear();
    cache_hits_ = 0;
    base64_encodes_ = 0;
}

UserImageStore& DefaultUserImageStore() {
    static UserImageStore instance;
    return instance;
}

}  // namespace lubancode::agent
