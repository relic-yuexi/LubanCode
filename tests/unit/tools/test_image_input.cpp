#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <variant>
#include <vector>

#include <doctest/doctest.h>

#include "cli/image_input.hpp"
#include "cli/line_editor.hpp"
#include "platform/clipboard_image_select.hpp"
#include "platform/csi_keys.hpp"

using namespace lubancode;

namespace {

std::vector<std::uint8_t> Png(std::uint32_t width, std::uint32_t height) {
    return {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a,
        0x00, 0x00, 0x00, 0x0d, 'I',  'H',  'D',  'R',
        static_cast<std::uint8_t>(width >> 24U), static_cast<std::uint8_t>(width >> 16U),
        static_cast<std::uint8_t>(width >> 8U), static_cast<std::uint8_t>(width),
        static_cast<std::uint8_t>(height >> 24U), static_cast<std::uint8_t>(height >> 16U),
        static_cast<std::uint8_t>(height >> 8U), static_cast<std::uint8_t>(height),
    };
}

// 构造合法 JPEG 头(含 APP0 + 多字节 0xFF 填充 + SOF0 + EOI),用于验证剪贴板 JPEG 直读与尺寸解析。
std::vector<std::uint8_t> JpegWithFillBytes(std::uint16_t width, std::uint16_t height) {
    return {
        0xFF, 0xD8,                                      // SOI
        0xFF, 0xE0, 0x00, 0x04, 0x00, 0x00,              // APP0 (length 4)
        0xFF, 0xFF, 0xFF, 0xC0,                          // 0xFF fill bytes + SOF0
        0x00, 0x0B,                                      // length = 11
        0x08,                                            // precision = 8
        static_cast<std::uint8_t>(height >> 8U),
        static_cast<std::uint8_t>(height & 0xFFU),
        static_cast<std::uint8_t>(width >> 8U),
        static_cast<std::uint8_t>(width & 0xFFU),
        0x01, 0x01, 0x11, 0x00,                          // 1 component
        0xFF, 0xD9,                                      // EOI
    };
}

std::filesystem::path FixtureDir() {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "lubancode-image-input-tests";
    std::filesystem::create_directories(dir);
    return dir;
}

void WriteBytes(const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    REQUIRE(file.good());
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(file.good());
}

}  // namespace

TEST_CASE("图片路径识别: @路径和带空格的引号路径") {
    const auto paths = cli::ParseInlineImagePaths("看看 @screens/err.png 再看 @\"shots/last one.JPEG\"");
    REQUIRE(paths.size() == 2);
    CHECK(paths[0] == "screens/err.png");
    CHECK(paths[1] == "shots/last one.JPEG");
}

TEST_CASE("图片路径识别:角括号引式(@<带 空格 的路径>,Alt+V 贴图插的就是这种)") {
    const auto paths = cli::ParseInlineImagePaths("贴 @<C:/Users/谁 的 图/paste 1.png> 完");
    REQUIRE(paths.size() == 1);
    CHECK(paths[0] == "C:/Users/谁 的 图/paste 1.png");
    // 角括号里不是图片:留正文。
    CHECK(cli::ParseInlineImagePaths("@<docs/带 空格>").empty());
}

TEST_CASE("普通 @词不是图片:留在正文,不进图片入口") {
    // 内联候选只认图片模样的扩展名;@cache/@todo/邮箱/代码注解原样留正文。
    CHECK(cli::ParseInlineImagePaths("@cache").empty());
    CHECK(cli::ParseInlineImagePaths("提到 @todo 再往下说").empty());
    CHECK(cli::ParseInlineImagePaths("邮箱 foo@bar.com").empty());
    CHECK(cli::ParseInlineImagePaths("代码 @decorator").empty());
    CHECK(cli::ParseInlineImagePaths("@\"我的笔记\"").empty());
    // 混合:普通提及留下,真图片只认那一枚。
    const auto mixed = cli::ParseInlineImagePaths("先提 @cache,再看 @a.png");
    REQUIRE(mixed.size() == 1);
    CHECK(mixed[0] == "a.png");
    // 大写后缀仍算图片候选(交给加载层判存在与格式)。
    const auto upper = cli::ParseInlineImagePaths("看图 @shot.PNG");
    REQUIRE(upper.size() == 1);
    CHECK(upper[0] == "shot.PNG");

    // 整条消息层面:正文逐字保留,零附件,不报错。
    const auto plain = cli::PrepareImageInput("看到没有,@cache 里那句漂亮话,没交代答案怎么长出来的。");
    REQUIRE(plain.has_value());
    REQUIRE(plain->attachments.empty());
    REQUIRE(plain->message.content.size() == 1);
    CHECK(std::get<api::TextBlock>(plain->message.content[0]).text ==
          "看到没有,@cache 里那句漂亮话,没交代答案怎么长出来的。");

    // 明确图片模样但不存在:仍报文件不存在,不悄悄降成正文。
    const auto absent = cli::PrepareImageInput("看图 @missing.png");
    REQUIRE_FALSE(absent.has_value());
    CHECK(absent.error().kind == cli::ImageInputErrorKind::NotFound);
}

TEST_CASE("图片 MIME 和 base64") {
    CHECK(cli::MediaTypeForPath("a.PNG") == "image/png");
    CHECK(cli::MediaTypeForPath("a.jpeg") == "image/jpeg");
    CHECK(cli::MediaTypeForPath("a.gif") == "image/gif");
    CHECK(cli::MediaTypeForPath("a.webp") == "image/webp");
    CHECK_FALSE(cli::MediaTypeForPath("a.bmp").has_value());
    CHECK(cli::Base64Encode(std::vector<std::uint8_t>{'M'}) == "TQ==");
    CHECK(cli::Base64Encode(std::vector<std::uint8_t>{'M', 'a'}) == "TWE=");
    CHECK(cli::Base64Encode(std::vector<std::uint8_t>{'M', 'a', 'n'}) == "TWFu");
}

TEST_CASE("普通输入的图片读入 base64 并保留文本") {
    const std::filesystem::path path = FixtureDir() / "error.png";
    const auto bytes = Png(640, 480);
    WriteBytes(path, bytes);

    const auto prepared = cli::PrepareImageInput("看看这个报错 @" + path.string());
    REQUIRE(prepared.has_value());
    REQUIRE(prepared->attachments.size() == 1);
    CHECK(prepared->attachments[0].filename == "error.png");
    CHECK(prepared->attachments[0].width == 640);
    CHECK(prepared->attachments[0].height == 480);
    REQUIRE(prepared->message.content.size() == 2);
    CHECK(std::get<api::TextBlock>(prepared->message.content[0]).text.find("看看") != std::string::npos);
    const auto* image = std::get_if<api::ImageBlock>(&prepared->message.content[1]);
    REQUIRE(image != nullptr);
    CHECK(image->media_type == "image/png");
    CHECK(image->data == cli::Base64Encode(bytes));
}

TEST_CASE("gif、jpeg、webp 从文件头读出尺寸") {
    const std::filesystem::path gif = FixtureDir() / "size.gif";
    WriteBytes(gif, {'G', 'I', 'F', '8', '9', 'a', 7, 0, 9, 0});
    const auto gif_input = cli::PrepareImageInput("@" + gif.string());
    REQUIRE(gif_input.has_value());
    CHECK(gif_input->attachments[0].width == 7);
    CHECK(gif_input->attachments[0].height == 9);

    const std::filesystem::path jpeg = FixtureDir() / "size.jpg";
    WriteBytes(jpeg, {0xff, 0xd8, 0xff, 0xc0, 0x00, 0x11, 0x08, 0x00, 0x0a, 0x00, 0x14,
                      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
    const auto jpeg_input = cli::PrepareImageInput("@" + jpeg.string());
    REQUIRE(jpeg_input.has_value());
    CHECK(jpeg_input->attachments[0].width == 20);
    CHECK(jpeg_input->attachments[0].height == 10);

    const std::filesystem::path webp = FixtureDir() / "size.webp";
    WriteBytes(webp, {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P', 'V', 'P', '8', 'X',
                      10, 0, 0, 0, 0, 0, 0, 0, 9, 0, 0, 19, 0, 0});
    const auto webp_input = cli::PrepareImageInput("@" + webp.string());
    REQUIRE(webp_input.has_value());
    CHECK(webp_input->attachments[0].width == 10);
    CHECK(webp_input->attachments[0].height == 20);
}
TEST_CASE("/image 一轮可带多张图片") {
    const std::filesystem::path first = FixtureDir() / "first.png";
    const std::filesystem::path second = FixtureDir() / "second.png";
    WriteBytes(first, Png(12, 34));
    WriteBytes(second, Png(56, 78));

    const auto prepared = cli::PrepareImageInput("/image \"" + first.string() + "\" \"" + second.string() + "\"");
    REQUIRE(prepared.has_value());
    REQUIRE(prepared->message.content.size() == 2);
    CHECK(std::get<api::ImageBlock>(prepared->message.content[0]).width == 12);
    CHECK(std::get<api::ImageBlock>(prepared->message.content[1]).height == 78);
}

TEST_CASE("图片入口报清楚的路径、类型、大小错误") {
    const auto empty = cli::PrepareImageInput("/image");
    REQUIRE_FALSE(empty.has_value());
    CHECK(empty.error().kind == cli::ImageInputErrorKind::MissingPath);

    const auto absent = cli::PrepareImageInput("@does-not-exist.png");
    REQUIRE_FALSE(absent.has_value());
    CHECK(absent.error().kind == cli::ImageInputErrorKind::NotFound);

    const auto unsupported = cli::PrepareImageInput("/image notes.txt");
    REQUIRE_FALSE(unsupported.has_value());
    CHECK(unsupported.error().kind == cli::ImageInputErrorKind::UnsupportedType);

    const std::filesystem::path too_large = FixtureDir() / "too-large.png";
    std::ofstream file(too_large, std::ios::binary | std::ios::trunc);
    REQUIRE(file.good());
    file.seekp(static_cast<std::streamoff>(cli::kMaxImageBytes));
    file.put('\0');
    file.close();
    const auto oversized = cli::PrepareImageInput("@" + too_large.string());
    REQUIRE_FALSE(oversized.has_value());
    CHECK(oversized.error().kind == cli::ImageInputErrorKind::TooLarge);
}

#include "platform/csi_keys.hpp"

TEST_CASE("复杂图片路径识别:中文、空格、单双引号、POSIX反斜杠转义、file:// URI 与句末中文标点") {
    const std::filesystem::path dir = FixtureDir() / "中文 截图 目录";
    std::filesystem::create_directories(dir);
    const std::filesystem::path img1 = dir / "PixPin 报错 截图 1.png";
    const std::filesystem::path img2 = dir / "单引号 截图 2.png";
    WriteBytes(img1, Png(320, 200));
    WriteBytes(img2, Png(400, 300));

    // POSIX 反斜杠转义空格 + 句末中文逗号不吞进路径
    std::string escaped;
    for (char ch : img1.string()) {
        if (ch == ' ') escaped += "\\ ";
        else escaped.push_back(ch);
    }
    const auto spans = cli::FindInlineImageSpans("@" + escaped + "，帮我看看，还有 @'" + img2.string() + "'。");
    REQUIRE(spans.size() == 2);
    CHECK(spans[0].path == img1.string());
    CHECK(spans[1].path == img2.string());

    // file:// URI 百分号解码(含空格 %20)
    std::string uri_path;
    for (unsigned char ch : img1.string()) {
        if (ch == ' ') uri_path += "%20";
        else uri_path.push_back(static_cast<char>(ch));
    }
    const auto uri_prepared = cli::PrepareImageInput("@file://" + uri_path + " 看看");
    REQUIRE(uri_prepared.has_value());
    REQUIRE(uri_prepared->attachments.size() == 1);
    CHECK(uri_prepared->attachments[0].width == 320);
    CHECK(uri_prepared->attachments[0].height == 200);
}

TEST_CASE("拖拽图片识别:支持含空格中文裸路径、多图引号/转义/file://,且绝不误伤普通文本粘贴") {
    const std::filesystem::path dir = FixtureDir() / "drag 拖入 测试";
    std::filesystem::create_directories(dir);
    const std::filesystem::path shot_a = dir / "修改前 效果.png";
    const std::filesystem::path shot_b = dir / "修改后 效果.png";
    WriteBytes(shot_a, Png(100, 80));
    WriteBytes(shot_b, Png(120, 90));

    // 单张裸路径(含空格与中文,如部分终端直接拖入)
    const auto single_drop = cli::ParseDroppedImagePaths(shot_a.string());
    REQUIRE(single_drop.size() == 1);
    CHECK(single_drop[0] == shot_a.string());

    // 多张引号包裹路径(一次拖入多张图片)
    const auto multi_drop = cli::ParseDroppedImagePaths("'" + shot_a.string() + "' \"" + shot_b.string() + "\" ");
    REQUIRE(multi_drop.size() == 2);
    CHECK(multi_drop[0] == shot_a.string());
    CHECK(multi_drop[1] == shot_b.string());

    // 普通散文、代码片段、不存在的图片路径都不算拖拽图片
    CHECK(cli::ParseDroppedImagePaths("这是一段普通粘贴文字，包含 a.png 字样").empty());
    CHECK(cli::ParseDroppedImagePaths("int main() { return 0; }").empty());
    CHECK(cli::ParseDroppedImagePaths((dir / "not_exist.png").string()).empty());
    const std::filesystem::path code_file = dir / "main.cpp";
    WriteBytes(code_file, {'/', '/', ' ', 'c', 'o', 'd', 'e'});
    CHECK(cli::ParseDroppedImagePaths(code_file.string()).empty());
}

TEST_CASE("/image 兼容入口:路径后追加提问文字不再被误解析为图片路径") {
    const std::filesystem::path shot = FixtureDir() / "slash 报错.png";
    WriteBytes(shot, Png(800, 600));

    const auto parsed = cli::ParseImageSlashCommand("/image \"" + shot.string() + "\" 帮我看看这个报错怎么修");
    REQUIRE(parsed.is_image_command);
    REQUIRE(parsed.paths.size() == 1);
    CHECK(parsed.paths[0] == shot.string());
    CHECK(parsed.trailing_text == "帮我看看这个报错怎么修");

    const auto prepared = cli::PrepareImageInput("/image \"" + shot.string() + "\" 帮我看看这个报错怎么修");
    REQUIRE(prepared.has_value());
    REQUIRE(prepared->attachments.size() == 1);
    REQUIRE(prepared->message.content.size() == 2);
    CHECK(std::get<api::TextBlock>(prepared->message.content[0]).text == "[Image #1] 帮我看看这个报错怎么修");
    CHECK(std::holds_alternative<api::ImageBlock>(prepared->message.content[1]));
}

TEST_CASE("多图片与文字任意位置混排:完整保留原始引用顺序与编号") {
    agent::UserImageStore store(FixtureDir() / "cache-interleaved");
    store.ClearForTest();

    const std::filesystem::path before = FixtureDir() / "before.png";
    const std::filesystem::path after = FixtureDir() / "after.png";
    WriteBytes(before, Png(111, 222));
    WriteBytes(after, Png(333, 444));

    const auto img1 = cli::IngestImageAttachment(before.string(), &store);
    const auto img2 = cli::IngestImageAttachment(after.string(), &store);
    REQUIRE(img1.has_value());
    REQUIRE(img2.has_value());

    const std::string text =
        "[Image #1] 这是修改前的效果，\n[Image #2] 这是修改后的效果，\n帮我对比一下有什么问题。";
    store.BindSubmission(text, {
                                   agent::BoundImageAttachment{1, img1->sha256, img1->filename, img1->media_type,
                                                               img1->width, img1->height, img1->byte_size},
                                   agent::BoundImageAttachment{2, img2->sha256, img2->filename, img2->media_type,
                                                               img2->width, img2->height, img2->byte_size},
                               });

    const auto prepared = cli::PrepareImageInput(text, /*consume_binding=*/true, &store);
    REQUIRE(prepared.has_value());
    REQUIRE(prepared->attachments.size() == 2);
    CHECK(prepared->attachments[0].index == 1);
    CHECK(prepared->attachments[1].index == 2);
    REQUIRE(prepared->message.content.size() == 5);
    CHECK(std::get<api::TextBlock>(prepared->message.content[0]).text == "[Image #1]");
    CHECK(std::get<api::ImageBlock>(prepared->message.content[1]).width == 111);
    CHECK(std::get<api::TextBlock>(prepared->message.content[2]).text.find("这是修改前的效果") != std::string::npos);
    CHECK(std::get<api::TextBlock>(prepared->message.content[2]).text.find("[Image #2]") != std::string::npos);
    CHECK(std::get<api::ImageBlock>(prepared->message.content[3]).width == 333);
    CHECK(std::get<api::TextBlock>(prepared->message.content[4]).text.find("帮我对比一下有什么问题") != std::string::npos);
}

TEST_CASE("UserImageStore:内容哈希去重避免重复 Base64 编码,并支持从磁盘缓存重水化") {
    const std::filesystem::path cache_dir = FixtureDir() / "store-dedup-cache";
    std::filesystem::remove_all(cache_dir);
    agent::UserImageStore store(cache_dir);

    const std::filesystem::path copy_a = FixtureDir() / "dup_a.png";
    const std::filesystem::path copy_b = FixtureDir() / "dup_b.png";
    const auto raw = Png(256, 128);
    WriteBytes(copy_a, raw);
    WriteBytes(copy_b, raw);

    const auto first = store.IngestFile(copy_a.string());
    REQUIRE(first.has_value());
    CHECK(store.base64_encode_count() == 1);
    CHECK(store.cached_count() == 1);

    // 同路径重读 + 不同路径相同内容 + 剪贴板相同字节:均复用缓存,不再重跑 Base64 编码
    const auto second = store.IngestFile(copy_a.string());
    const auto third = store.IngestFile(copy_b.string());
    const auto fourth = store.IngestBytes(raw, "clipboard.png", "image/png");
    REQUIRE(second.has_value());
    REQUIRE(third.has_value());
    REQUIRE(fourth.has_value());
    CHECK(second->sha256 == first->sha256);
    CHECK(third->sha256 == first->sha256);
    CHECK(fourth->sha256 == first->sha256);
    CHECK(store.base64_encode_count() == 1);
    CHECK(store.cache_hit_count() >= 3);

    // 新建一只空内存实例指向同一磁盘缓存目录:LoadBySha256 可直接从磁盘恢复图片
    agent::UserImageStore cold_store(cache_dir);
    const auto rehydrated = cold_store.LoadBySha256(first->sha256, "dup_a.png");
    REQUIRE(rehydrated.has_value());
    CHECK(rehydrated->width == 256);
    CHECK(rehydrated->height == 128);
    CHECK(rehydrated->base64_data == first->base64_data);
}

TEST_CASE("CSI-u 与 modifyOtherKeys: ⌘+V / Ctrl+V / Alt+V 粘贴键正确映射") {
    const auto cmd_v_csiu = platform::MapCsiToKey("118;9", 'u');
    CHECK(cmd_v_csiu.kind == platform::KeyInput::Kind::Char);
    CHECK(cmd_v_csiu.ch == U'v');
    CHECK(cmd_v_csiu.ctrl);

    const auto cmd_v_mok = platform::MapCsiToKey("27;9;118", '~');
    CHECK(cmd_v_mok.kind == platform::KeyInput::Kind::Char);
    CHECK(cmd_v_mok.ch == U'v');
    CHECK(cmd_v_mok.ctrl);

    const auto ctrl_v_csiu = platform::MapCsiToKey("118;5", 'u');
    CHECK(ctrl_v_csiu.kind == platform::KeyInput::Kind::Char);
    CHECK(ctrl_v_csiu.ch == U'v');
    CHECK(ctrl_v_csiu.ctrl);

    // CapsLock(64) 开启时 Ctrl(4)+CapsLock(64)+1 = 69:仍应识别为纯净 Ctrl+V。
    const auto ctrl_v_capslock = platform::MapCsiToKey("118;69", 'u');
    CHECK(ctrl_v_capslock.kind == platform::KeyInput::Kind::Char);
    CHECK(ctrl_v_capslock.ch == U'v');
    CHECK(ctrl_v_capslock.ctrl);

    // Kitty alternate-key 子参数(118:86:118;5:1u)与按键抬起(:3)过滤(避免一次粘贴触发两遍)。
    const auto ctrl_v_subparams = platform::MapCsiToKey("118:86:118;5:1", 'u');
    CHECK(ctrl_v_subparams.kind == platform::KeyInput::Kind::Char);
    CHECK(ctrl_v_subparams.ch == U'v');
    CHECK(ctrl_v_subparams.ctrl);

    const auto ctrl_v_release = platform::MapCsiToKey("118;5:3", 'u');
    CHECK(ctrl_v_release.kind == platform::KeyInput::Kind::None);

    const auto alt_v_csiu = platform::MapCsiToKey("118;3", 'u');
    CHECK(alt_v_csiu.kind == platform::KeyInput::Kind::Char);
    CHECK(alt_v_csiu.ch == U'v');
    CHECK(alt_v_csiu.alt);
}

TEST_CASE("macOS NSPasteboard 格式优选:主动按 PNG > JPEG > TIFF->PNG 挑选,绝不盲取排第一的巨型 TIFF") {
    using platform::MacPasteboardFileUrlKind;
    using platform::MacPasteboardImageStrategy;
    using platform::SelectMacPasteboardImagePlan;

    // 1. PixPin / macOS 截图典型布局:6.55 MB 的 public.tiff 排第一,888 KB 的 public.png 排后面 -> 必须主动选 PNG!
    const auto pixpin_plan =
        SelectMacPasteboardImagePlan({"public.tiff", "NeXT TIFF v4.0 pasteboard type", "public.png"});
    CHECK(pixpin_plan.has_image());
    CHECK(pixpin_plan.strategy == MacPasteboardImageStrategy::DirectPng);
    CHECK(pixpin_plan.selected_type == "public.png");

    // PixPin 同时附带未落盘临时 file-url(磁盘上非已存在文件 -> None)时,仍优先直读 PNG。
    const auto pixpin_with_temp_url = SelectMacPasteboardImagePlan(
        {"public.file-url", "public.tiff", "public.png"}, MacPasteboardFileUrlKind::None);
    CHECK(pixpin_with_temp_url.strategy == MacPasteboardImageStrategy::DirectPng);
    CHECK(pixpin_with_temp_url.selected_type == "public.png");

    // 2. 复制 JPEG 图片时系统往往把合成的未压缩 public.tiff 排在 public.jpeg 前面 -> 必须选 JPEG 直读!
    const auto jpeg_plan = SelectMacPasteboardImagePlan({"public.tiff", "public.jpeg"});
    CHECK(jpeg_plan.has_image());
    CHECK(jpeg_plan.strategy == MacPasteboardImageStrategy::DirectJpeg);
    CHECK(jpeg_plan.selected_type == "public.jpeg");

    // 3. 仅有 TIFF 位图时才回退走 ImageIO TIFF -> PNG 转换。
    const auto tiff_only = SelectMacPasteboardImagePlan({"public.tiff"});
    CHECK(tiff_only.has_image());
    CHECK(tiff_only.strategy == MacPasteboardImageStrategy::TranscodeToPng);
    CHECK(tiff_only.selected_type == "public.tiff");

    // 4. 剪贴板只有纯文本时返回 None,交由原有文本粘贴逻辑处理。
    const auto text_only =
        SelectMacPasteboardImagePlan({"public.utf8-plain-text", "NSStringPboardType"});
    CHECK_FALSE(text_only.has_image());
    CHECK(text_only.strategy == MacPasteboardImageStrategy::None);

    // 5. Finder 复制普通代码文件/目录(附带 64x64 文件图标 public.tiff):必须忽略图标 TIFF,按文本路径粘贴。
    const auto finder_code_file = SelectMacPasteboardImagePlan(
        {"public.file-url", "public.tiff", "public.utf8-plain-text"},
        MacPasteboardFileUrlKind::ExistingNonImageItem);
    CHECK_FALSE(finder_code_file.has_image());
    CHECK(finder_code_file.strategy == MacPasteboardImageStrategy::None);

    // Finder 复制本地真实图片文件:走本地图片文件读取。
    const auto finder_img_file = SelectMacPasteboardImagePlan(
        {"public.file-url", "public.tiff"}, MacPasteboardFileUrlKind::ExistingImageFile);
    CHECK(finder_img_file.has_image());
    CHECK(finder_img_file.strategy == MacPasteboardImageStrategy::ReadImageFileUrl);
}

TEST_CASE("剪贴板图片粘贴闭环:PNG 与含 0xFF 填充字节的 JPEG 均直读入库,生成 [Image #1] 且继续输入文字后统一提交") {
    agent::UserImageStore store(FixtureDir() / "clipboard-paste-flow");
    store.ClearForTest();

    const auto jpeg_bytes = JpegWithFillBytes(1448, 840);
    const auto cached_jpeg = cli::IngestClipboardImageAttachment(
        std::span<const std::uint8_t>(jpeg_bytes.data(), jpeg_bytes.size()),
        "clipboard-1.jpg", &store);
    REQUIRE(cached_jpeg.has_value());
    CHECK(cached_jpeg->media_type == "image/jpeg");
    CHECK(cached_jpeg->width == 1448);
    CHECK(cached_jpeg->height == 840);
    CHECK(cached_jpeg->byte_size == jpeg_bytes.size());

    cli::LineEditorCore editor;
    editor.set_image_store(&store);
    editor.BeginLine(/*composer=*/true);

    // 模拟 Ctrl+V 贴入图片:只进当前草稿附件列表显示 [Image #1],绝不自动发送。
    const auto attached = editor.InsertImageAttachment(*cached_jpeg, /*append_trailing_space=*/false);
    CHECK(attached.display_index == 1);
    CHECK_FALSE(attached.deduplicated);
    CHECK_FALSE(editor.CurrentRenderState().submitted);
    CHECK(cli::Utf32ToUtf8(editor.CurrentRenderState().line) == "[Image #1]");

    // 继续输入文字并统一按回车提交。
    editor.InsertPlainText(" 帮我看看这个报错");
    CHECK_FALSE(editor.CurrentRenderState().submitted);
    CHECK(cli::Utf32ToUtf8(editor.CurrentRenderState().line) == "[Image #1] 帮我看看这个报错");

    const auto submitted = editor.HandleKey(cli::KeyEvent{cli::KeyKind::Enter});
    CHECK(submitted.submitted);
    const std::string submitted_line = cli::Utf32ToUtf8(submitted.line);
    CHECK(submitted_line == "[Image #1] 帮我看看这个报错");

    store.BindSubmission(submitted_line, editor.ActiveBoundAttachments());
    const auto prepared = cli::PrepareImageInput(submitted_line, /*consume_binding=*/true, &store);
    REQUIRE(prepared.has_value());
    REQUIRE(prepared->attachments.size() == 1);
    CHECK(prepared->attachments[0].width == 1448);
    CHECK(prepared->attachments[0].height == 840);
    REQUIRE(prepared->message.content.size() >= 2);
    CHECK(std::get<api::ImageBlock>(prepared->message.content[1]).media_type == "image/jpeg");
}


