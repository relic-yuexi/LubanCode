#pragma once

#include <cstddef>
#include <expected>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace lubancode::api {

// Input measurement is narrower than transport preparation. A Generate-only
// SDK backend can describe its actual C++ arguments without claiming to know
// the custom backend's later provider wire, hidden context or tokenizer.
// These tags are audit metadata; they are never counted as model input bytes.
struct ModelInputSnapshot {
    nlohmann::json input;
    std::string scope;
    std::string output_limit_scope;
};

inline constexpr const char* kProviderWireInputScope = "provider_wire_input_v1";
inline constexpr const char* kSdkModelRequestInputScope = "sdk_model_request_v1";
inline constexpr const char* kProviderWireOutputLimitScope = "provider_wire";
inline constexpr const char* kSdkGenerateOutputLimitScope = "sdk_generate_request";

// Select input fields after adapter serialization/extra_body. Output limits,
// transport flags and sampling options are not input tokens. Keep JSON string
// arguments as strings; never reparse or reformat a tool's arguments.
inline std::expected<nlohmann::json, std::string> ModelInputSnapshotFromWire(const std::string& wire) {
    if (wire.empty()) return std::unexpected("tool_batch.adapter_snapshot_unavailable");
    const auto body = nlohmann::json::parse(wire, nullptr, false);
    if (!body.is_object()) return std::unexpected("tool_batch.adapter_snapshot_invalid");
    for (const char* hidden : {"previous_response_id", "conversation", "cachedContent", "cached_content"}) {
        if (body.contains(hidden) && !body.at(hidden).is_null()) {
            return std::unexpected("tool_batch.server_context_unestimated");
        }
    }
    nlohmann::json input = nlohmann::json::object();
    for (const char* field : {"system", "messages", "tools", "input", "instructions",
                              "contents", "systemInstruction", "system_instruction", "toolConfig"}) {
        if (body.contains(field)) input[field] = body[field];
    }
    if (input.empty()) return std::unexpected("tool_batch.adapter_input_fields_missing");
    return input;
}

// ---------------------------------------------------------------------------
// 四类内容的预算口径(QQBot 配对后第二轮静默失败单 P0 刀一)。
//
// 现场病:anthropic wire 第一轮带 thinking 的响应进历史后,第二轮把历史
// 回传——thinking 块防重放的 signature 字段被旧判例当成"不可估算",纯文本
// 聊天被误拦(context.unestimated_media_or_reasoning),用户端零提示。
//
// 分类与口径(各协议核对后定案):
//   1. 可计量文本:text/tool_use/tool_result/聊天 wire 的 reasoning_content
//      回传——估算器按 wire 字节计(bytes/4),无豁免。
//   2. 签名元数据与加密推理载荷:thinking.signature(anthropic)/
//      thoughtSignature(gemini) ——防重放必需,不透明但体积有界,在
//      kSignatureMetadataBudgetBytes 界内豁免拒收;encrypted_content /
//      encryptedContent(OpenAI Responses reasoning.encrypted_content,
//      store:false 无状态续聊必需)——ComputeUtf8BytesDiv4Estimate 已将
//      其全部 wire 字节按 bytes/4 计入估算(base64 密文口径偏保守,从不填 0),
//      在 kEncryptedContentBudgetBytes(2 MiB) 界内豁免拒收;超界或非字符串
//      异常载荷照旧拒收,也不删保护。
//   3. 不可见推理(Anthropic redacted_thinking):不透明加密思考块,
//      尚未建立按协议预算策略,保留拒收;也不未经核对丢块。
//   4. 真媒体:image/image_url/input_image/input_audio/audio/video/file/
//      input_file/document 块与 inlineData/fileData 容器——bytes/4 定不了
//      价。原始快照层保留拒收(用户输入 ImageBlock 在 loop 适配层按像素
//      口径另账计入,工具结果媒体与其余未定价媒体照旧拒收)。
// ---------------------------------------------------------------------------

// 签名元数据的界:Anthropic / Kiro / Bedrock 等兼容端的 thinking.signature
// 承载防重放加密状态,随思考长度增长可达数十 KiB(真机单轮实测 16.6 KiB+,
// 深度思考更长);ComputeUtf8BytesDiv4Estimate 已将其全部字节计入输入估算,
// 提高单字段上限至 256 KiB 避免合法长思考签名误触硬阻断,且无需裁剪历史
// thinking 块破坏前缀缓存(append_only)。超 256 KiB 的异常载荷仍照旧拒收。
inline constexpr std::size_t kSignatureMetadataBudgetBytes = 256 * 1024;

// OpenAI Responses reasoning.encrypted_content(以及 Anthropic
// web_search_result.encrypted_content)为 store:false 无状态续聊必需的
// 加密回传载荷。ComputeUtf8BytesDiv4Estimate 已将其全部 wire UTF-8 字节
// 按 bytes/4 保守计入输入估算(不填 0);单字段上限设为 2 MiB,避免多轮
// 深度思考历史误触硬阻断,同时对超界/畸形载荷保持拒收。
inline constexpr std::size_t kEncryptedContentBudgetBytes = 2 * 1024 * 1024;

// 一次拒收的安全诊断(不记字段值/原始 wire/正文,只记结构与计数)。
struct UnestimatedFinding {
    std::string path;        // 触发位置:索引与键名(如 $.messages[2].content[1])
    std::string kind;        // media_block | media_container | encrypted_reasoning |
                             // encrypted_reasoning_over_limit | encrypted_reasoning_invalid_shape |
                             // signature_over_limit | signature_invalid_shape
    std::string block_type;  // 命中块的 type 值(协议词表;可空)
    std::string key;         // 触发键名(或 "type")
};

struct UnestimatedDiagnosis {
    std::vector<UnestimatedFinding> findings;
    std::size_t signature_metadata_fields = 0;  // 按第 2 类口径豁免的签名字段数
    std::size_t signature_metadata_bytes = 0;   // 这些字段的 wire 字节(已进估算器)
    std::size_t encrypted_content_fields = 0;   // 按第 2 类口径豁免的 encrypted_content 字段数
    std::size_t encrypted_content_bytes = 0;    // 这些字段的 wire 字节(已进估算器)

    bool refused() const { return !findings.empty(); }
    // 稳定摘要:计数 + 首枚触发的路径/类别/键/块类型。量值一个不带。
    std::string Summary() const {
        std::string out = "findings=" + std::to_string(findings.size());
        if (signature_metadata_fields > 0) {
            out += " signature_metadata_fields=" + std::to_string(signature_metadata_fields) +
                   " signature_metadata_bytes=" + std::to_string(signature_metadata_bytes);
        }
        if (encrypted_content_fields > 0) {
            out += " encrypted_content_fields=" + std::to_string(encrypted_content_fields) +
                   " encrypted_content_bytes=" + std::to_string(encrypted_content_bytes);
        }
        if (!findings.empty()) {
            const UnestimatedFinding& first = findings.front();
            out += " first=" + first.path + " kind=" + first.kind + " key=" + first.key;
            if (!first.block_type.empty()) {
                out += " block_type=" + first.block_type;
            }
        }
        return out;
    }
};

namespace unestimated_detail {

inline bool IsMediaBlockType(const std::string& name) {
    for (const char* kind : {"image", "image_url", "input_image", "input_audio",
                             "audio", "video", "file", "input_file", "document"}) {
        if (name == kind) return true;
    }
    return false;
}

inline bool IsSignatureMetadataKey(const std::string& key) {
    return key == "signature" || key == "thoughtSignature" || key == "thought_signature";
}

}  // namespace unestimated_detail

// 递归诊断:返回全部触发点 + 豁免计数。结构巡检,从不看字段值;工具
// schema/arguments 里的任意键名与 type 名是普通输入文本,不递归(旧判例
// 保留)。
inline void WalkUnestimatedInput(const nlohmann::json& value, const std::string& path,
                                 UnestimatedDiagnosis* out) {
    if (value.is_array()) {
        for (std::size_t i = 0; i < value.size(); ++i) {
            WalkUnestimatedInput(value[i], path + "[" + std::to_string(i) + "]", out);
        }
        return;
    }
    if (!value.is_object()) {
        return;
    }
    const auto type_it = value.find("type");
    const std::string type_name =
        type_it != value.end() && type_it->is_string() ? type_it->get<std::string>() : std::string();
    if (unestimated_detail::IsMediaBlockType(type_name)) {
        UnestimatedFinding finding;
        finding.path = path;
        finding.kind = "media_block";
        finding.block_type = type_name;
        finding.key = "type";
        out->findings.push_back(std::move(finding));
        return;  // 媒体块的 source/data 等字段不再巡检
    }
    if (type_name == "redacted_thinking") {
        UnestimatedFinding finding;
        finding.path = path;
        finding.kind = "encrypted_reasoning";
        finding.block_type = type_name;
        finding.key = "type";
        out->findings.push_back(std::move(finding));
        return;
    }
    for (auto it = value.begin(); it != value.end(); ++it) {
        const std::string& key = it.key();
        // 工具 schema/arguments 可含任意键名与 type 名——普通输入文本,
        // 不是协议媒体块(旧判例保留,一字不动)。
        const bool skip = key == "tools" || key == "parameters" || key == "input_schema" ||
                          key == "arguments" || key == "args" ||
                          (key == "response" && value.contains("name")) ||
                          (key == "input" && type_name == "tool_use");
        if (skip) {
            continue;
        }
        const nlohmann::json& item = it.value();
        if (unestimated_detail::IsSignatureMetadataKey(key)) {
            if (item.is_null() || (item.is_string() && item.get_ref<const std::string&>().empty())) {
                continue;  // 空签名:兼容端回空的照实回传,旧判例本就放行
            }
            if (item.is_string()) {
                const std::size_t bytes = item.get_ref<const std::string&>().size();
                if (bytes <= kSignatureMetadataBudgetBytes) {
                    out->signature_metadata_fields += 1;
                    out->signature_metadata_bytes += bytes;
                    continue;  // 第 2 类:字节已进估算器的账
                }
                UnestimatedFinding finding;
                finding.path = path + "." + key;
                finding.kind = "signature_over_limit";
                finding.block_type = type_name;
                finding.key = key;
                out->findings.push_back(std::move(finding));
                continue;
            }
            UnestimatedFinding finding;
            finding.path = path + "." + key;
            finding.kind = "signature_invalid_shape";
            finding.block_type = type_name;
            finding.key = key;
            out->findings.push_back(std::move(finding));
            continue;
        }
        if (key == "encrypted_content" || key == "encryptedContent") {
            if (item.is_null() || (item.is_string() && item.get_ref<const std::string&>().empty())) {
                continue;  // 空加密载荷:无内容可计,照旧放行
            }
            if (item.is_string()) {
                const std::size_t bytes = item.get_ref<const std::string&>().size();
                if (bytes <= kEncryptedContentBudgetBytes) {
                    out->encrypted_content_fields += 1;
                    out->encrypted_content_bytes += bytes;
                    continue;  // 第 2 类:wire 字节已进估算器的账(bytes/4,不填 0)
                }
                UnestimatedFinding finding;
                finding.path = path + "." + key;
                finding.kind = "encrypted_reasoning_over_limit";
                finding.block_type = type_name;
                finding.key = key;
                out->findings.push_back(std::move(finding));
                continue;
            }
            UnestimatedFinding finding;
            finding.path = path + "." + key;
            finding.kind = "encrypted_reasoning_invalid_shape";
            finding.block_type = type_name;
            finding.key = key;
            out->findings.push_back(std::move(finding));
            continue;
        }
        if (key == "inlineData" || key == "inline_data" || key == "fileData" || key == "file_data") {
            if (!item.is_null() && !(item.is_string() && item.get_ref<const std::string&>().empty())) {
                UnestimatedFinding finding;
                finding.path = path + "." + key;
                finding.kind = "media_container";
                finding.block_type = type_name;
                finding.key = key;
                out->findings.push_back(std::move(finding));
            }
            continue;
        }
        WalkUnestimatedInput(item, path + "." + key, out);
    }
}

inline UnestimatedDiagnosis DiagnoseUnestimatedInput(const nlohmann::json& snapshot) {
    UnestimatedDiagnosis diagnosis;
    WalkUnestimatedInput(snapshot, "$", &diagnosis);
    return diagnosis;
}

// 便捷判定(语义 = DiagnoseUnestimatedInput(value).refused())。要触发的
// 结构细节时用 DiagnoseUnestimatedInput。
inline bool HasUnestimatedInput(const nlohmann::json& value) {
    return DiagnoseUnestimatedInput(value).refused();
}

}  // namespace lubancode::api
