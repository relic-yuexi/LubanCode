#include "cli/image_input.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <map>
#include <span>
#include <utility>

#include "platform/base64.hpp"
#include "platform/paths.hpp"

namespace lubancode::cli {

namespace {

namespace fs = std::filesystem;

bool IsSpace(char c) {
    return std::isspace(static_cast<unsigned char>(c)) != 0;
}

std::string Trim(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size() && IsSpace(text[begin])) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin && IsSpace(text[end - 1])) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

std::string ToLower(std::string text) {
    for (char& c : text) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

ImageInputError MapStoreError(const agent::UserImageError& err) {
    ImageInputErrorKind kind = ImageInputErrorKind::ReadFailed;
    switch (err.kind) {
        case agent::UserImageErrorKind::MissingPath:
            kind = ImageInputErrorKind::MissingPath;
            break;
        case agent::UserImageErrorKind::NotFound:
            kind = ImageInputErrorKind::NotFound;
            break;
        case agent::UserImageErrorKind::NotRegularFile:
            kind = ImageInputErrorKind::NotRegularFile;
            break;
        case agent::UserImageErrorKind::UnsupportedType:
            kind = ImageInputErrorKind::UnsupportedType;
            break;
        case agent::UserImageErrorKind::TooLarge:
            kind = ImageInputErrorKind::TooLarge;
            break;
        case agent::UserImageErrorKind::ReadFailed:
            kind = ImageInputErrorKind::ReadFailed;
            break;
        case agent::UserImageErrorKind::InvalidImage:
            kind = ImageInputErrorKind::InvalidImage;
            break;
    }
    return ImageInputError{kind, err.path};
}

int HexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::string DecodePercentUri(std::string_view encoded) {
    std::string out;
    out.reserve(encoded.size());
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == '%' && i + 2 < encoded.size()) {
            const int hi = HexValue(encoded[i + 1]);
            const int lo = HexValue(encoded[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(encoded[i]);
    }
    return out;
}

// 把 file:///Users/a/b.png 或 file://localhost/Users/a/b.png 还原成本地 UTF-8 路径。
std::optional<std::string> TryDecodeFileUri(std::string_view token) {
    constexpr std::string_view kPrefix = "file://";
    if (token.size() <= kPrefix.size() ||
        ToLower(std::string(token.substr(0, kPrefix.size()))) != kPrefix) {
        return std::nullopt;
    }
    std::string_view rest = token.substr(kPrefix.size());
    if (rest.rfind("localhost/", 0) == 0) {
        rest.remove_prefix(9);  // 保留前导 '/'
    }
#ifdef _WIN32
    // Windows file:///C:/foo/bar.png -> C:/foo/bar.png
    if (rest.size() >= 3 && rest[0] == '/' &&
        std::isalpha(static_cast<unsigned char>(rest[1])) != 0 && rest[2] == ':') {
        rest.remove_prefix(1);
    }
#endif
    return DecodePercentUri(rest);
}

// POSIX 终端拖拽转义判定:仅把 `\ `(反斜杠+空格)以及常见 shell 转义标点还原,
// 绝不碰 Windows 盘符/目录分隔符 `C:\Users\shot.png` 里的普通反斜杠。
bool IsPosixShellEscapedChar(char next) {
    switch (next) {
        case ' ':
        case '\'':
        case '"':
        case '(':
        case ')':
        case '[':
        case ']':
        case '&':
        case ';':
        case '!':
        case '$':
        case '`':
            return true;
        default:
            return false;
    }
}

// 从 input[pos] 起读一枚 shell 风格或引号包裹的路径 token,推进 pos。
// 支持:
//   - "double quoted path"
//   - 'single quoted path'(兼容 POSIX '\'' 拼接)
//   - <angle bracketed path>
//   - POSIX 反斜杠转义空格(/Users/a/My\ Shot\ \(1\).png)
struct ScannedPathToken {
    std::string value;
    std::size_t token_begin = 0;
    std::size_t token_end = 0;
    bool closed = true;
};

std::optional<ScannedPathToken> ScanOnePathToken(std::string_view input, std::size_t& pos) {
    while (pos < input.size() && IsSpace(input[pos])) {
        ++pos;
    }
    if (pos >= input.size()) {
        return std::nullopt;
    }
    ScannedPathToken out;
    out.token_begin = pos;

    if (input[pos] == '"' || input[pos] == '<') {
        const char closer = input[pos] == '<' ? '>' : '"';
        ++pos;
        const std::size_t begin = pos;
        while (pos < input.size() && input[pos] != closer) {
            ++pos;
        }
        out.value = std::string(input.substr(begin, pos - begin));
        if (pos < input.size() && input[pos] == closer) {
            ++pos;
            out.closed = true;
        } else {
            out.closed = false;
        }
        out.token_end = pos;
        return out;
    }

    if (input[pos] == '\'') {
        // 支持单引号及 macOS 终端拖拽单引号文件时的 'foo'\''bar.png' 形式。
        ++pos;
        std::string buf;
        bool closed = false;
        while (pos < input.size()) {
            if (input[pos] == '\'') {
                ++pos;
                if (pos + 2 < input.size() && input[pos] == '\\' && input[pos + 1] == '\'' &&
                    input[pos + 2] == '\'') {
                    buf.push_back('\'');
                    pos += 3;
                    continue;
                }
                closed = true;
                break;
            }
            buf.push_back(input[pos++]);
        }
        out.value = std::move(buf);
        out.closed = closed;
        out.token_end = pos;
        return out;
    }

    std::string buf;
    while (pos < input.size()) {
        if (input[pos] == '\\' && pos + 1 < input.size() && IsPosixShellEscapedChar(input[pos + 1])) {
            buf.push_back(input[pos + 1]);
            pos += 2;
            continue;
        }
        if (IsSpace(input[pos])) {
            break;
        }
        buf.push_back(input[pos++]);
    }
    out.value = std::move(buf);
    out.closed = true;
    out.token_end = pos;
    return out;
}

bool IsExistingRegularImageFile(std::string_view raw_path) {
    const std::string expanded = ExpandImageUserPath(raw_path);
    if (!LooksLikeImagePath(expanded)) {
        return false;
    }
    std::error_code ec;
    const fs::path io_path = platform::FileIoPath(platform::Utf8ToPath(expanded));
    return fs::exists(io_path, ec) && !ec && fs::is_regular_file(io_path, ec) && !ec;
}

// 扫描文本里的 "[Image #N]" 占位符(N >= 1)。
struct PlaceholderMatch {
    std::size_t start = 0;
    std::size_t end = 0;
    int index = 0;
};

std::vector<PlaceholderMatch> FindImagePlaceholders(std::string_view text) {
    std::vector<PlaceholderMatch> matches;
    constexpr std::string_view kPrefix = "[Image #";
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t found = text.find(kPrefix, pos);
        if (found == std::string_view::npos) {
            break;
        }
        std::size_t cursor = found + kPrefix.size();
        int value = 0;
        std::size_t digits = 0;
        while (cursor < text.size() && text[cursor] >= '0' && text[cursor] <= '9' && digits < 6) {
            value = value * 10 + (text[cursor] - '0');
            ++cursor;
            ++digits;
        }
        if (digits > 0 && value > 0 && cursor < text.size() && text[cursor] == ']') {
            matches.push_back(PlaceholderMatch{found, cursor + 1, value});
            pos = cursor + 1;
        } else {
            pos = found + kPrefix.size();
        }
    }
    return matches;
}

}  // namespace

bool LooksLikeImagePath(std::string_view path) {
    const std::size_t dot = path.find_last_of('.');
    if (dot == std::string_view::npos) {
        return false;
    }
    const std::string_view extension = path.substr(dot);
    const auto equals = [&](std::string_view wanted) {
        if (extension.size() != wanted.size()) {
            return false;
        }
        for (std::size_t i = 0; i < extension.size(); ++i) {
            const char left =
                static_cast<char>(std::tolower(static_cast<unsigned char>(extension[i])));
            if (left != wanted[i]) {
                return false;
            }
        }
        return true;
    };
    return equals(".png") || equals(".jpg") || equals(".jpeg") || equals(".gif") ||
           equals(".webp");
}

std::string ExpandImageUserPath(std::string_view raw_path) {
    std::string normalized(raw_path);
    if (const auto uri_decoded = TryDecodeFileUri(normalized); uri_decoded.has_value()) {
        normalized = *uri_decoded;
    }
    if (normalized.size() >= 2 && normalized[0] == '~' &&
        (normalized[1] == '/' || normalized[1] == '\\')) {
        if (const auto home = platform::HomeDir(); home.has_value() && !home->empty()) {
            fs::path joined = platform::Utf8ToPath(*home) /
                              platform::Utf8ToPath(normalized.substr(2));
            return platform::PathToUtf8(joined);
        }
    }
    return normalized;
}

std::string FormatImagePlaceholder(int index) {
    return "[Image #" + std::to_string(index) + "]";
}

std::vector<InlineImageSpan> FindInlineImageSpans(std::string_view input) {
    const auto is_cjk_punct_at = [](std::string_view s, std::size_t idx) -> std::size_t {
        if (idx + 3 <= s.size()) {
            const std::string_view sub = s.substr(idx, 3);
            if (sub == "，" || sub == "。" || sub == "、" || sub == "；" || sub == "：" ||
                sub == "！" || sub == "？" || sub == "）" || sub == "】" || sub == "》" ||
                sub == "」" || sub == "（" || sub == "【" || sub == "《" || sub == "「") {
                return 3;
            }
        }
        return 0;
    };
    const auto is_ascii_sentence_punct = [](char ch) -> bool {
        return ch == ',' || ch == ';' || ch == ':' || ch == '!' || ch == '?' || ch == ')' ||
               ch == ']';
    };
    const auto has_valid_lead_before_at = [&](std::size_t at_pos) -> bool {
        if (at_pos == 0) {
            return true;
        }
        if (IsSpace(input[at_pos - 1]) || input[at_pos - 1] == '(' || input[at_pos - 1] == '[' ||
            input[at_pos - 1] == ',' || input[at_pos - 1] == ':' || input[at_pos - 1] == ';') {
            return true;
        }
        if (at_pos >= 3 && is_cjk_punct_at(input, at_pos - 3) == 3) {
            return true;
        }
        return false;
    };

    std::vector<InlineImageSpan> spans;
    for (std::size_t pos = 0; pos < input.size(); ++pos) {
        if (input[pos] != '@' || !has_valid_lead_before_at(pos)) {
            continue;
        }
        std::size_t begin = pos + 1;
        if (begin >= input.size()) {
            continue;
        }
        char quote = '\0';
        char closer = '\0';
        if (input[begin] == '"' || input[begin] == '\'') {
            quote = input[begin];
            closer = quote;
            ++begin;
        } else if (input[begin] == '<') {
            quote = '<';
            closer = '>';
            ++begin;
        }
        if (quote != '\0') {
            std::size_t end = begin;
            while (end < input.size() && input[end] != closer) {
                ++end;
            }
            if (end >= input.size()) {
                continue;  // 引号未闭合:留在正文继续编辑
            }
            const std::string candidate = ExpandImageUserPath(input.substr(begin, end - begin));
            if (!LooksLikeImagePath(candidate)) {
                continue;  // 普通带空格文件/笔记提及:原样留正文
            }
            spans.push_back(InlineImageSpan{pos, end + 1, candidate});
            pos = end;
        } else {
            std::size_t cursor = begin;
            std::string unescaped;
            while (cursor < input.size()) {
                if (input[cursor] == '\\' && cursor + 1 < input.size() &&
                    IsPosixShellEscapedChar(input[cursor + 1])) {
                    unescaped.push_back(input[cursor + 1]);
                    cursor += 2;
                    continue;
                }
                if (IsSpace(input[cursor])) {
                    break;
                }
                // 已构成合法图片扩展名后紧跟中英文句读标点(如 "@a.png，帮我看看" 或 "@a\ b.png,看看"):
                // 在标点前截停,不把后续中文提问吞进路径。
                if (!unescaped.empty() &&
                    (is_ascii_sentence_punct(input[cursor]) ||
                     is_cjk_punct_at(input, cursor) > 0) &&
                    LooksLikeImagePath(unescaped)) {
                    break;
                }
                unescaped.push_back(input[cursor++]);
            }
            if (!unescaped.empty() && LooksLikeImagePath(unescaped)) {
                spans.push_back(InlineImageSpan{pos, cursor, ExpandImageUserPath(unescaped)});
                pos = cursor == 0 ? 0 : cursor - 1;
                continue;
            }
            pos = cursor == 0 ? 0 : cursor - 1;
        }
    }
    return spans;
}

std::vector<std::string> ParseInlineImagePaths(std::string_view input) {
    const auto spans = FindInlineImageSpans(input);
    std::vector<std::string> paths;
    paths.reserve(spans.size());
    for (const auto& span : spans) {
        paths.push_back(span.path);
    }
    return paths;
}

std::vector<std::string> ParseDroppedImagePaths(std::string_view pasted_text) {
    const std::string trimmed = Trim(pasted_text);
    if (trimmed.empty()) {
        return {};
    }
    // 情况 1:整段未加引号但本身就是一条含空格/中文的真实图片路径
    // (如某些终端直接送进 `/Users/moon/Desktop/屏幕截图 2026-12-30.png`)。
    if (trimmed.front() != '\'' && trimmed.front() != '"' && trimmed.front() != '<' &&
        trimmed.front() != '@') {
        const std::string whole = ExpandImageUserPath(trimmed);
        if (IsExistingRegularImageFile(whole)) {
            return {whole};
        }
    }

    // 情况 2:1..N 条引号包裹、POSIX 反斜杠转义或 file:// URI 的拖拽图片路径。
    std::vector<std::string> results;
    std::size_t pos = 0;
    while (pos < trimmed.size()) {
        const auto token = ScanOnePathToken(trimmed, pos);
        if (!token.has_value()) {
            break;
        }
        if (!token->closed || token->value.empty()) {
            return {};
        }
        std::string candidate = token->value;
        if (!candidate.empty() && candidate.front() == '@') {
            return {};  // @路径 走内联 @ 折叠逻辑,不当裸拖拽
        }
        candidate = ExpandImageUserPath(candidate);
        if (!IsExistingRegularImageFile(candidate)) {
            return {};  // 任一词不是真实存在的图片文件 -> 普通文本粘贴,原样放行
        }
        results.push_back(std::move(candidate));
    }
    return results;
}

ParsedImageSlashCommand ParseImageSlashCommand(std::string_view input) {
    ParsedImageSlashCommand parsed;
    const std::string trimmed = Trim(input);
    const std::size_t word_end = trimmed.find_first_of(" \t\r\n");
    const std::string command = ToLower(trimmed.substr(0, word_end));
    if (command != "/image") {
        return parsed;
    }
    parsed.is_image_command = true;
    if (word_end == std::string::npos) {
        return parsed;
    }

    const std::string_view rest = std::string_view(trimmed).substr(word_end);
    std::size_t pos = 0;
    while (pos < rest.size()) {
        std::size_t probe = pos;
        const auto token = ScanOnePathToken(rest, probe);
        if (!token.has_value()) {
            break;
        }
        if (parsed.paths.empty()) {
            // 第一枚参数必按路径收下(保留 `/image notes.txt` 报 UnsupportedType 的既有诊断)。
            parsed.paths.push_back(ExpandImageUserPath(token->value));
            pos = probe;
            continue;
        }
        // 第二枚起:只有明确像图片路径才继续当多图参数;否则从当前位置起全部归为附加描述文字!
        const std::string expanded = ExpandImageUserPath(token->value);
        if (token->closed && LooksLikeImagePath(expanded)) {
            parsed.paths.push_back(expanded);
            pos = probe;
            continue;
        }
        break;
    }

    while (pos < rest.size() && IsSpace(rest[pos])) {
        ++pos;
    }
    if (pos < rest.size()) {
        parsed.trailing_text = std::string(rest.substr(pos));
    }
    return parsed;
}

std::optional<std::string> MediaTypeForPath(std::string_view path) {
    return agent::UserImageMediaTypeForPath(path);
}

std::string Base64Encode(const std::vector<std::uint8_t>& bytes) {
    return lubancode::platform::Base64Encode(
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(bytes.data()), bytes.size()));
}

std::expected<agent::CachedUserImage, ImageInputError> IngestImageAttachment(
    std::string_view input_path, agent::UserImageStore* store) {
    agent::UserImageStore& target =
        store != nullptr ? *store : agent::DefaultUserImageStore();
    const std::string expanded = ExpandImageUserPath(input_path);
    auto cached = target.IngestFile(expanded);
    if (!cached.has_value()) {
        ImageInputError err = MapStoreError(cached.error());
        if (err.path.empty()) {
            err.path = std::string(input_path);
        }
        return std::unexpected(std::move(err));
    }
    return *cached;
}

std::expected<agent::CachedUserImage, ImageInputError> IngestClipboardImageAttachment(
    std::span<const std::uint8_t> image_bytes, std::string_view preferred_filename,
    agent::UserImageStore* store) {
    agent::UserImageStore& target =
        store != nullptr ? *store : agent::DefaultUserImageStore();
    // 留空 declared_media_type,由 UserImageStore::IngestBytes 按文件头魔数自动识别
    // PNG / JPEG / WebP / GIF,确保剪贴板直读的 PNG 与 JPEG 都能零重编码入仓。
    auto cached = target.IngestBytes(image_bytes, preferred_filename, {});
    if (!cached.has_value()) {
        return std::unexpected(MapStoreError(cached.error()));
    }
    return *cached;
}

std::expected<PreparedImageInput, ImageInputError> PrepareImageInput(
    std::string_view input, bool consume_binding, agent::UserImageStore* store) {
    agent::UserImageStore& image_store =
        store != nullptr ? *store : agent::DefaultUserImageStore();

    PreparedImageInput prepared;
    prepared.message.role = api::Role::User;

    // 路径一:/image 兼容命令(管道/单发/既有单测直调;交互式 composer 已在回车前拦成草稿)。
    const ParsedImageSlashCommand slash = ParseImageSlashCommand(input);
    if (slash.is_image_command) {
        if (slash.paths.empty()) {
            return std::unexpected(ImageInputError{ImageInputErrorKind::MissingPath, {}});
        }
        std::vector<api::ImageBlock> blocks;
        blocks.reserve(slash.paths.size());
        for (std::size_t i = 0; i < slash.paths.size(); ++i) {
            if (slash.paths[i].empty()) {
                return std::unexpected(
                    ImageInputError{ImageInputErrorKind::MissingPath, slash.paths[i]});
            }
            auto cached = IngestImageAttachment(slash.paths[i], &image_store);
            if (!cached.has_value()) {
                return std::unexpected(cached.error());
            }
            const int idx = static_cast<int>(i + 1);
            prepared.attachments.push_back(ImageAttachmentInfo{
                cached->filename, cached->width, cached->height, idx, cached->sha256,
                cached->byte_size});
            blocks.push_back(agent::UserImageStore::ToImageBlock(*cached, idx));
        }
        if (!slash.trailing_text.empty()) {
            std::string label_prefix;
            for (std::size_t i = 0; i < blocks.size(); ++i) {
                label_prefix += FormatImagePlaceholder(static_cast<int>(i + 1)) + " ";
            }
            prepared.message.content.push_back(
                api::TextBlock{label_prefix + slash.trailing_text});
        }
        for (auto& block : blocks) {
            prepared.message.content.push_back(std::move(block));
        }
        return prepared;
    }

    // 路径二:普通图文混合输入(可能含 composer 已折叠绑定的 [Image #N],也可能含尚未折叠的 @图片路径,
    // 或两者混排)。按原始出现位置统一扫描,保持图文交错顺序。
    std::optional<std::vector<agent::BoundImageAttachment>> bound_list =
        consume_binding ? image_store.ConsumeSubmission(input) : image_store.PeekSubmission(input);
    std::map<int, agent::BoundImageAttachment> bound_by_index;
    if (bound_list.has_value()) {
        for (const auto& item : *bound_list) {
            bound_by_index[item.index] = item;
        }
    }

    const std::vector<PlaceholderMatch> placeholders = FindImagePlaceholders(input);
    const std::vector<InlineImageSpan> inline_spans = FindInlineImageSpans(input);

    // 收集所有有效图片锚点(按字节起点升序):已绑定缓存的 [Image #N] 与内联 @图片路径。
    struct MixedEvent {
        std::size_t start = 0;
        std::size_t end = 0;
        bool is_placeholder = false;
        int placeholder_index = 0;
        std::string inline_path;
        std::optional<agent::BoundImageAttachment> bound;
    };
    std::vector<MixedEvent> events;
    for (const auto& ph : placeholders) {
        std::optional<agent::BoundImageAttachment> target_att;
        if (const auto it = bound_by_index.find(ph.index); it != bound_by_index.end()) {
            target_att = it->second;
        } else if (bound_list.has_value()) {
            // 提交文本精确匹配但序号重排过:仅认本次绑定表。
        } else if (!inline_spans.empty()) {
            target_att = image_store.LookupRecentIndex(ph.index);
        } else if (const auto recent = image_store.LookupRecentIndex(ph.index);
                   recent.has_value() && consume_binding) {
            // PreUser 钩子改写过提交文本、但保留了 [Image #N] 占位符时的兜底恢复。
            target_att = recent;
        }
        if (target_att.has_value()) {
            events.push_back(MixedEvent{ph.start, ph.end, true, ph.index, {}, std::move(target_att)});
        }
    }
    for (const auto& sp : inline_spans) {
        events.push_back(MixedEvent{sp.start, sp.end, false, 0, sp.path, std::nullopt});
    }

    if (events.empty()) {
        prepared.message.content.push_back(api::TextBlock{std::string(input)});
        return prepared;
    }

    std::sort(events.begin(), events.end(), [](const MixedEvent& a, const MixedEvent& b) {
        return a.start < b.start;
    });

    // 为尚未编号的内联 @图片路径 分配不与现有 [Image #N] 冲突的递增序号;
    // 同条消息内相同图片(相同 SHA-256)复用同一个附件序号去重。
    int max_used_index = 0;
    for (const auto& ev : events) {
        if (ev.is_placeholder && ev.placeholder_index > max_used_index) {
            max_used_index = ev.placeholder_index;
        }
    }
    int next_auto_index = max_used_index + 1;
    std::map<std::string, int> sha_to_index;
    for (const auto& ev : events) {
        if (ev.is_placeholder && ev.bound.has_value() && !ev.bound->sha256.empty()) {
            sha_to_index[ev.bound->sha256] = ev.placeholder_index;
        }
    }

    std::string pending_text;
    std::size_t cursor = 0;
    std::map<int, bool> attachment_recorded;

    for (const auto& ev : events) {
        if (ev.start < cursor) {
            continue;  // 防御重叠区间
        }
        pending_text.append(input.substr(cursor, ev.start - cursor));

        agent::CachedUserImage cached_img;
        int assigned_index = 1;
        if (ev.is_placeholder && ev.bound.has_value()) {
            auto loaded =
                image_store.LoadBySha256(ev.bound->sha256, ev.bound->filename);
            if (!loaded.has_value()) {
                return std::unexpected(
                    ImageInputError{ImageInputErrorKind::NotFound, ev.bound->filename});
            }
            cached_img = std::move(*loaded);
            assigned_index = ev.placeholder_index;
        } else {
            if (ev.inline_path.empty()) {
                return std::unexpected(ImageInputError{ImageInputErrorKind::MissingPath, {}});
            }
            auto loaded = IngestImageAttachment(ev.inline_path, &image_store);
            if (!loaded.has_value()) {
                return std::unexpected(loaded.error());
            }
            cached_img = std::move(*loaded);
            if (const auto dup = sha_to_index.find(cached_img.sha256); dup != sha_to_index.end()) {
                assigned_index = dup->second;
            } else {
                assigned_index = next_auto_index++;
                sha_to_index[cached_img.sha256] = assigned_index;
            }
        }

        // 把冗长 @/abs/path 折叠成 [Image #N],保留锚点在正文中的精确位置,紧接着推入对应 ImageBlock。
        pending_text += FormatImagePlaceholder(assigned_index);
        if (!pending_text.empty()) {
            prepared.message.content.push_back(api::TextBlock{std::move(pending_text)});
            pending_text.clear();
        }

        if (!attachment_recorded[assigned_index]) {
            attachment_recorded[assigned_index] = true;
            prepared.attachments.push_back(ImageAttachmentInfo{
                cached_img.filename, cached_img.width, cached_img.height, assigned_index,
                cached_img.sha256, cached_img.byte_size});
            prepared.message.content.push_back(
                agent::UserImageStore::ToImageBlock(cached_img, assigned_index));
        }
        cursor = ev.end;
    }

    if (cursor < input.size()) {
        pending_text.append(input.substr(cursor));
    }
    if (!pending_text.empty()) {
        prepared.message.content.push_back(api::TextBlock{std::move(pending_text)});
    }
    return prepared;
}

}  // namespace lubancode::cli
