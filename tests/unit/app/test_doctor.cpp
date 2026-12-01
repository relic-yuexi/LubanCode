// /doctor 诊断单的纯函数测试(本地兼容端 Effort 与前缀缓存诊断,2026-08):
//   - BuildEffortProbeRequest / DescribeRequestEffort:四种档位(含"不填")
//     都能在请求侧看见实际发送值;不填时字段确实缺席;
//   - ParsePrefixCacheMetrics:Prometheus 文本四项指标 + enable label,
//     没出现的名字留 nullopt,不拿 0 冒充;
//   - ClassifyCacheObservation:四态(not_reported/disabled/enabled_no_hit/
//     hit)同一个 0 不糊;
//   - BuildFixedPrefixProbePair / CommonPrefixBytes:两轮固定前缀只换最后
//     一句,序列化后公共前缀字节对得上设计值;
//   - IsLoopbackUrl / SanitizeProbeError:探针安全闸与错误清洗。

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>

#include "api/chat/request.hpp"
#include "app/commands/doctor_commands.hpp"
#include "app/commands/settings_commands.hpp"
#include "cli/i18n.hpp"
#include "config/config.hpp"
#include "tools/path_utils.hpp"  // Utf8ToPath:FormatRipgrepDoctorSection 册的路径字面量

using namespace lubancode;

// 断言按中文文案钉死(DescribeRequestEffort/SanitizeProbeError 都走 tr),
// 不跟系统语言走。
TEST_CASE("doctor 测试语言基线") {
    cli::SetLanguage("zh-CN");
    CHECK(cli::tr("doctor.level.unset") == "未发送参数");
}

TEST_CASE("BuildEffortProbeRequest: 档位进请求,空串留空,max_tokens 极小") {
    const api::Request probe = app::BuildEffortProbeRequest("qwen-test", "xhigh");
    CHECK(probe.model == "qwen-test");
    CHECK(probe.reasoning_effort == "xhigh");
    CHECK(*probe.max_tokens <= 128);  // 极小探针,不烧预算
    REQUIRE(probe.messages.size() == 1);

    const api::Request unset = app::BuildEffortProbeRequest("qwen-test", "");
    CHECK(unset.reasoning_effort.empty());  // "不填"是正式状态:字段缺席

    // 巡检单 P1:effort 诊断可覆写预算——推理优先模型的思考会先吃满小预算,
    // 正文压根儿没机会产出,得留足。
    const api::Request budgeted = app::BuildEffortProbeRequest("qwen-test", "none", app::kEffortProbeBudgetTokens);
    CHECK(*budgeted.max_tokens == app::kEffortProbeBudgetTokens);
    CHECK(app::kEffortProbeRepeats >= 3);
}

TEST_CASE("SummarizeEffortProbeRounds: 四账分开,预算耗尽只判 inconclusive") {
    SUBCASE("空表:明说未发出") {
        const auto lines = app::SummarizeEffortProbeRounds({});
        REQUIRE(lines.size() == 1);
        CHECK(lines[0].find("未发出") != std::string::npos);
    }
    SUBCASE("none 档三回仍产出思考:判词点破关闭未被证实") {
        std::vector<app::EffortProbeRoundResult> rounds(3);
        for (auto& r : rounds) {
            r.http_ok = true;
            r.thinking_chars = 150;
            r.text_chars = 40;
            r.stop_reason = "end_turn";
        }
        const auto lines = app::SummarizeEffortProbeRounds(rounds);
        REQUIRE(lines.size() >= 5);
        CHECK(lines[0].find("HTTP 接受:3/3") != std::string::npos);
        CHECK(lines[1].find("thinking 产出:3/3") != std::string::npos);
        CHECK(lines[2].find("正文产出:3/3") != std::string::npos);
        CHECK(lines[3].find("end_turn ×3") != std::string::npos);
        CHECK(lines[4].find("关闭未被端点证实") != std::string::npos);
    }
    SUBCASE("预算耗尽(stop=max_tokens 且正文 0)的回不判支持或不支持") {
        std::vector<app::EffortProbeRoundResult> rounds(3);
        for (auto& r : rounds) {
            r.http_ok = true;
            r.thinking_chars = 64;
            r.text_chars = 0;
            r.stop_reason = "max_tokens";
        }
        const auto lines = app::SummarizeEffortProbeRounds(rounds);
        bool saw_exhausted_note = false;
        bool saw_inconclusive = false;
        for (const auto& line : lines) {
            saw_exhausted_note = saw_exhausted_note || line.find("预算耗尽") != std::string::npos;
            saw_inconclusive = saw_inconclusive || line.find("inconclusive") != std::string::npos;
        }
        CHECK(saw_exhausted_note);
        CHECK(saw_inconclusive);
    }
    SUBCASE("部分耗尽:有效回照判,分布把两因都列出来") {
        std::vector<app::EffortProbeRoundResult> rounds(3);
        rounds[0] = {true, 200, 0, "max_tokens"};
        rounds[1] = {true, 0, 60, "end_turn"};
        rounds[2] = {true, 0, 55, "end_turn"};
        const auto lines = app::SummarizeEffortProbeRounds(rounds);
        std::string joined;
        for (const auto& line : lines) {
            joined += line + "\n";
        }
        CHECK(joined.find("max_tokens ×1") != std::string::npos);
        CHECK(joined.find("end_turn ×2") != std::string::npos);
        CHECK(joined.find("有效 2 回") != std::string::npos);
        CHECK(joined.find("inconclusive") == std::string::npos);  // 有有效回,不整单判挂起
    }
    SUBCASE("非 2xx 的回不算 HTTP 接受,终止原因未回单独记账") {
        std::vector<app::EffortProbeRoundResult> rounds(2);
        rounds[0] = {true, 0, 30, "end_turn"};
        rounds[1] = {false, 0, 0, ""};
        const auto lines = app::SummarizeEffortProbeRounds(rounds);
        CHECK(lines[0].find("HTTP 接受:1/2") != std::string::npos);
        CHECK(lines[3].find("(未回) ×1") != std::string::npos);
    }
    SUBCASE("关闭档明报(off_requested):2xx 收下仍吐思考,判词单独点名") {
        std::vector<app::EffortProbeRoundResult> rounds(3);
        for (auto& r : rounds) {
            r.http_ok = true;
            r.thinking_chars = 150;
            r.text_chars = 40;
            r.stop_reason = "end_turn";
        }
        const auto lines = app::SummarizeEffortProbeRounds(rounds, /*off_requested=*/true);
        // 明报那行(vLLM 勘察单 P1 补账):点明本档是关闭档、给出 3/3 的账
        // 与出路,不藏在"/think none 若仍见思考"的条件句里。
        bool saw_explicit = false;
        for (const auto& line : lines) {
            if (line.find("本档是关闭档") != std::string::npos && line.find("3/3") != std::string::npos) {
                saw_explicit = true;
            }
        }
        CHECK(saw_explicit);
        // 不带 off_requested 的同一份回账没有这行——报文不因入参多话。
        bool plain_has = false;
        for (const auto& line : app::SummarizeEffortProbeRounds(rounds)) {
            plain_has = plain_has || line.find("本档是关闭档") != std::string::npos;
        }
        CHECK_FALSE(plain_has);
    }
    SUBCASE("关闭档探针但思考真关掉了:不误报") {
        std::vector<app::EffortProbeRoundResult> rounds(3);
        for (auto& r : rounds) {
            r.http_ok = true;
            r.thinking_chars = 0;
            r.text_chars = 40;
            r.stop_reason = "end_turn";
        }
        for (const auto& line : app::SummarizeEffortProbeRounds(rounds, /*off_requested=*/true)) {
            CHECK(line.find("本档是关闭档") == std::string::npos);
        }
    }
}

TEST_CASE("DescribeRequestEffort: chat wire 四种档位与不填,实际发送值如实报") {
    SUBCASE("不填:字段确实缺席") {
        const api::Request probe = app::BuildEffortProbeRequest("m", "");
        const std::string text =
            app::DescribeRequestEffort(config::Wire::ChatCompletions, probe, nlohmann::json::object(), "");
        CHECK(text.find("reasoning_effort") != std::string::npos);
        CHECK(text.find("未发送参数") != std::string::npos);
    }
    SUBCASE("填 low:报告参数名与值") {
        const api::Request probe = app::BuildEffortProbeRequest("m", "low");
        const std::string text =
            app::DescribeRequestEffort(config::Wire::ChatCompletions, probe, nlohmann::json::object(), "");
        CHECK(text.find("reasoning_effort = \"low\"") != std::string::npos);
    }
    SUBCASE("provider 声明的参数名生效") {
        const api::Request probe = app::BuildEffortProbeRequest("m", "medium");
        const std::string text =
            app::DescribeRequestEffort(config::Wire::ChatCompletions, probe, nlohmann::json::object(),
                                       "reasoning.effort");
        CHECK(text.find("reasoning.effort = \"medium\"") != std::string::npos);
    }
    SUBCASE("extra_body 压过内置字段,报压后的值") {
        const api::Request probe = app::BuildEffortProbeRequest("m", "low");
        const std::string text = app::DescribeRequestEffort(
            config::Wire::ChatCompletions, probe, nlohmann::json{{"reasoning_effort", "override"}},
            "");
        CHECK(text.find("override") != std::string::npos);
    }
}

TEST_CASE("DescribeRequestEffort: responses/anthropic wire 各报各的参数位置") {
    SUBCASE("responses: reasoning.effort") {
        const api::Request probe = app::BuildEffortProbeRequest("m", "high");
        const std::string text =
            app::DescribeRequestEffort(config::Wire::Responses, probe, nlohmann::json::object(), "whatever");
        CHECK(text.find("reasoning.effort = \"high\"") != std::string::npos);  // responses 不吃 think_param
    }
    SUBCASE("anthropic: 映射后的 budget_tokens") {
        api::Request probe = app::BuildEffortProbeRequest("m", "medium");
        probe.max_tokens = 65536;  // 别让 budget 被 max_tokens 夹小
        const std::string text =
            app::DescribeRequestEffort(config::Wire::Anthropic, probe, nlohmann::json::object(), "");
        CHECK(text.find("thinking.budget_tokens = 4096") != std::string::npos);
        CHECK(text.find("medium") != std::string::npos);
    }
    SUBCASE("anthropic: none 档报 disabled") {
        api::Request probe = app::BuildEffortProbeRequest("m", "none");
        const std::string text =
            app::DescribeRequestEffort(config::Wire::Anthropic, probe, nlohmann::json::object(), "");
        CHECK(text.find("disabled") != std::string::npos);
    }
    SUBCASE("anthropic: adaptive effort 方言报 output_config.effort,不退回 budget_tokens") {
        api::Request probe = app::BuildEffortProbeRequest("claude-sonnet-5.5", "medium");
        probe.reasoning.supports_effort = true;
        probe.reasoning.wire_dialect = "effort";
        probe.reasoning.dialect.toggle = "thinking_type";
        probe.reasoning.dialect.toggle_on = "adaptive";
        probe.reasoning.dialect.toggle_off = "disabled";
        probe.reasoning.dialect.effort_path = "output_config.effort";
        const std::string text =
            app::DescribeRequestEffort(config::Wire::Anthropic, probe, nlohmann::json::object(), "");
        CHECK(text.find("\"type\":\"adaptive\"") != std::string::npos);
        CHECK(text.find("\"effort\":\"medium\"") != std::string::npos);
        CHECK(text.find("budget_tokens") == std::string::npos);
    }
}

TEST_CASE("ParsePrefixCacheMetrics: vLLM 现场(计数器带 label、多行同名)解析正确") {
    const std::string text =
        "# HELP vllm:prefix_cache_queries_total Number of queries to the prefix cache\n"
        "# TYPE vllm:prefix_cache_queries_total counter\n"
        "vllm:prefix_cache_queries_total{reason=\"new_block\"} 3.0\n"
        "vllm:prefix_cache_queries_total{reason=\"check_hit\"} 0.0\n"
        "# TYPE vllm:prefix_cache_hits_total counter\n"
        "vllm:prefix_cache_hits_total 0.0\n"
        "# TYPE vllm:gpu_prefix_cache_hits_total counter\n"
        "vllm:gpu_prefix_cache_hits_total 0.0\n"
        "# TYPE vllm:prompt_tokens_cached_total counter\n"
        "vllm:prompt_tokens_cached_total 0.0\n";
    const auto metrics = app::ParsePrefixCacheMetrics(text);
    // enable 是 label 形式才判(见下一条);这条现场没有 label,留 nullopt。
    CHECK_FALSE(metrics.enabled.has_value());
    CHECK(metrics.queries_total.has_value());
    CHECK(*metrics.queries_total == 0);  // 同名多行取最后一份(与 vLLM 输出一致:末行是总计)
    CHECK(metrics.hits_total.has_value());
    CHECK(*metrics.hits_total == 0);
    CHECK(metrics.prompt_tokens_cached_total.has_value());
    CHECK(*metrics.prompt_tokens_cached_total == 0);
}

TEST_CASE("ParsePrefixCacheMetrics: label 形式的 enable_prefix_caching 判得出真假") {
    const std::string disabled =
        "vllm:cache_config_info{enable_prefix_caching=\"False\",block_size=\"16\"} 1.0\n"
        "vllm:prefix_cache_queries_total 0\n"
        "vllm:prefix_cache_hits_total 0\n"
        "vllm:prompt_tokens_cached_total 0\n";
    const auto off = app::ParsePrefixCacheMetrics(disabled);
    REQUIRE(off.enabled.has_value());
    CHECK(*off.enabled == false);

    const std::string enabled =
        "vllm:cache_config_info{enable_prefix_caching=\"True\"} 1.0\n";
    const auto on = app::ParsePrefixCacheMetrics(enabled);
    REQUIRE(on.enabled.has_value());
    CHECK(*on.enabled == true);
    // 没出现的计数器留 nullopt,不拿 0 冒充。
    CHECK_FALSE(on.queries_total.has_value());
    CHECK_FALSE(on.hits_total.has_value());
}

TEST_CASE("ParsePrefixCacheMetrics: v1 引擎 gpu_/cpu_ 分层计数合并,旧名在场时不叠加") {
    SUBCASE("只有 gpu_:直接当总数") {
        const auto metrics = app::ParsePrefixCacheMetrics(
            "vllm:gpu_prefix_cache_queries_total{model_name=\"m\"} 12.0\n"
            "vllm:gpu_prefix_cache_hits_total{model_name=\"m\"} 5.0\n");
        REQUIRE(metrics.queries_total.has_value());
        CHECK(*metrics.queries_total == 12);
        REQUIRE(metrics.hits_total.has_value());
        CHECK(*metrics.hits_total == 5);
    }
    SUBCASE("gpu_+cpu_ 两层:相加(两层各记各的查询)") {
        const auto metrics = app::ParsePrefixCacheMetrics(
            "vllm:gpu_prefix_cache_queries_total 12.0\n"
            "vllm:cpu_prefix_cache_queries_total 3.0\n"
            "vllm:gpu_prefix_cache_hits_total 5.0\n"
            "vllm:cpu_prefix_cache_hits_total 3.0\n");
        REQUIRE(metrics.queries_total.has_value());
        CHECK(*metrics.queries_total == 15);
        REQUIRE(metrics.hits_total.has_value());
        CHECK(*metrics.hits_total == 8);
    }
    SUBCASE("旧名(v0 总数)在场:以旧名为准,不与分层数叠加") {
        const auto metrics = app::ParsePrefixCacheMetrics(
            "vllm:prefix_cache_queries_total 20.0\n"
            "vllm:gpu_prefix_cache_queries_total 12.0\n"
            "vllm:cpu_prefix_cache_queries_total 3.0\n");
        REQUIRE(metrics.queries_total.has_value());
        CHECK(*metrics.queries_total == 20);
    }
    SUBCASE("一族都没有:留 nullopt,不拿 0 冒充") {
        const auto metrics = app::ParsePrefixCacheMetrics(
            "vllm:num_requests_running{model_name=\"m\"} 1.0\n");
        CHECK_FALSE(metrics.queries_total.has_value());
        CHECK_FALSE(metrics.hits_total.has_value());
        REQUIRE(metrics.num_requests_running.has_value());
        CHECK(*metrics.num_requests_running == 1);
        CHECK_FALSE(metrics.num_requests_waiting.has_value());
    }
}

TEST_CASE("ParsePrefixCacheMetrics: vLLM 0.27 /metrics 实录样张(gpu_ 计数、负载 gauge、时间戳行)") {
    // 样张:tests/fixtures/metrics/live_vllm_qwen38_prometheus.txt——Prometheus
    // 文本全形状:HELP/TYPE 注释、标签块 gauge、直方图 bucket/sum/count、
    // 带时间戳尾巴的行。缓存读数与负载 gauge 各认各的名,别的一律跳过
    //(vLLM 本地模型勘察单 P2)。
    std::ifstream file(std::filesystem::path(LUBANCODE_TEST_FIXTURES_DIR) / "metrics" /
                           "live_vllm_qwen38_prometheus.txt",
                       std::ios::binary);
    REQUIRE(file.is_open());
    std::ostringstream buffer;
    buffer << file.rdbuf();
    const auto metrics = app::ParsePrefixCacheMetrics(buffer.str());

    REQUIRE(metrics.enabled.has_value());
    CHECK(*metrics.enabled == true);  // cache_config_info 的 label
    CHECK(metrics.queries_total.has_value());
    CHECK(*metrics.queries_total == 12);  // gpu_prefix_cache_queries_total
    CHECK(metrics.hits_total.has_value());
    CHECK(*metrics.hits_total == 5);  // gpu_prefix_cache_hits_total
    CHECK(metrics.prompt_tokens_cached_total.has_value());
    CHECK(*metrics.prompt_tokens_cached_total == 8192);
    // 负载 gauge:waiting 那行带时间戳尾巴("0.0 1756631402341"),取值
    // 认第一枚数值记号,不被时间戳劫走。
    REQUIRE(metrics.num_requests_running.has_value());
    CHECK(*metrics.num_requests_running == 1);
    REQUIRE(metrics.num_requests_waiting.has_value());
    CHECK(*metrics.num_requests_waiting == 0);
}

TEST_CASE("ClassifyCacheObservation: 四态同一个 0 不糊") {
    using app::CacheObservation;
    // usage 没回:无论服务端什么状态,先记 not_reported。
    CHECK(app::ClassifyCacheObservation(false, 0, std::nullopt) == CacheObservation::NotReported);
    CHECK(app::ClassifyCacheObservation(false, 0, false) == CacheObservation::NotReported);
    // 命中大于 0:hit(哪怕 metrics 说禁用,以实测为准)。
    CHECK(app::ClassifyCacheObservation(true, 512, std::nullopt) == CacheObservation::Hit);
    CHECK(app::ClassifyCacheObservation(true, 512, false) == CacheObservation::Hit);
    // 0 命中 + metrics 说禁用:disabled(8000 现场不再显示含糊的 0%)。
    CHECK(app::ClassifyCacheObservation(true, 0, false) == CacheObservation::Disabled);
    // 0 命中,metrics 说开:enabled_no_hit。
    CHECK(app::ClassifyCacheObservation(true, 0, true) == CacheObservation::EnabledNoHit);
    // 0 命中,没读过 metrics:也归 enabled_no_hit——措辞由显示层带
    // "未验证",这里只钉分类不糊成 disabled。
    CHECK(app::ClassifyCacheObservation(true, 0, std::nullopt) == CacheObservation::EnabledNoHit);
}

TEST_CASE("BuildFixedPrefixProbePair: 同 system 同前缀,只换最后一句") {
    const auto pair = app::BuildFixedPrefixProbePair("m", 512);
    REQUIRE(pair.round1.messages.size() == 2);
    REQUIRE(pair.round2.messages.size() == 2);
    // 第一条消息(固定前缀)逐字节一致。
    const auto& p1 = std::get<api::TextBlock>(pair.round1.messages[0].content[0]);
    const auto& p2 = std::get<api::TextBlock>(pair.round2.messages[0].content[0]);
    CHECK(p1.text == p2.text);
    CHECK(p1.text.size() >= 512);
    // 最后一句确实不同。
    const auto& t1 = std::get<api::TextBlock>(pair.round1.messages[1].content[0]);
    const auto& t2 = std::get<api::TextBlock>(pair.round2.messages[1].content[0]);
    CHECK(t1.text != t2.text);
    // 设计前缀 = system + 固定消息正文字节。
    CHECK(pair.designed_prefix_bytes == pair.round1.system.size() + p1.text.size());
}

TEST_CASE("CommonPrefixBytes: 两轮 chat 请求序列化后的公共前缀对上设计值") {
    const auto pair = app::BuildFixedPrefixProbePair("m", 1024);
    const std::string dump1 = api::chat::BuildRequestJson(pair.round1).dump();
    const std::string dump2 = api::chat::BuildRequestJson(pair.round2).dump();
    const std::size_t common = app::CommonPrefixBytes(dump1, dump2);
    // JSON 键序稳定(nlohmann 默认按字典序),前缀段一致 → 公共前缀至少
    // 覆到设计前缀(quote/转义会再多一些,只钉下界)。
    CHECK(common >= pair.designed_prefix_bytes);
    CHECK(app::CommonPrefixBytes("", "") == 0);
    CHECK(app::CommonPrefixBytes("abcX", "abcY") == 3);
}

TEST_CASE("IsLoopbackUrl: 本机地址的判定") {
    CHECK(app::IsLoopbackUrl("http://127.0.0.1:8000/v1"));
    CHECK(app::IsLoopbackUrl("http://localhost:8000"));
    CHECK(app::IsLoopbackUrl("http://[::1]:9000/v1"));
    CHECK(app::IsLoopbackUrl("https://127.0.0.4/metrics"));
    CHECK_FALSE(app::IsLoopbackUrl("https://api.deepseek.com/v1"));
    CHECK_FALSE(app::IsLoopbackUrl("https://api.example.com"));
    CHECK_FALSE(app::IsLoopbackUrl("not a url"));
    CHECK_FALSE(app::IsLoopbackUrl(""));
    CHECK_FALSE(app::IsLoopbackUrl("http://128.0.0.1"));  // 128 不是 127
}

TEST_CASE("SanitizeProbeError: 换行压平、控制字符剥掉、超长截断") {
    CHECK(app::SanitizeProbeError("line1\nline2\r\nline3") == "line1 line2 line3");
    const std::string with_ctrl = std::string("ab") + char(1) + "cd";
    CHECK(app::SanitizeProbeError(with_ctrl) == "abcd");
    const std::string truncated = app::SanitizeProbeError(std::string(5000, 'x'));
    CHECK(truncated.size() < 5000);
    CHECK(truncated.find("截断") != std::string::npos);
}

namespace {
// 捕获 std::cout 的最小脚手架(写法同 test_status_refresh)。
struct CoutCapture {
    std::ostringstream buffer;
    std::streambuf* old_buf = nullptr;
    CoutCapture() : old_buf(std::cout.rdbuf(buffer.rdbuf())) {}
    ~CoutCapture() { std::cout.rdbuf(old_buf); }
    std::string text() const { return buffer.str(); }
};
}  // namespace

TEST_CASE("/think 裸敲: 不填是正式状态,声明三层找,没声明明说未经能力验证") {
    cli::SetLanguage("zh-CN");
    auto current_think = std::make_shared<std::string>();

    SUBCASE("不填:显示'未发送参数',不是空着也不是默认档") {
        CoutCapture capture;
        app::HandleThinkCommand("", current_think, nullptr, {}, "");
        const std::string text = capture.text();
        CHECK(text.find("未发送参数") != std::string::npos);
        CHECK(text.find("未经能力验证") != std::string::npos);
    }
    SUBCASE("provider 声明:列出档位与参数名") {
        CoutCapture capture;
        app::HandleThinkCommand("", current_think, nullptr, {"low", "medium", "xhigh"}, "reasoning_effort");
        const std::string text = capture.text();
        CHECK(text.find("provider 声明的档位") != std::string::npos);
        CHECK(text.find("reasoning_effort") != std::string::npos);
        CHECK(text.find("xhigh") != std::string::npos);
        CHECK(text.find("未经能力验证") == std::string::npos);
    }
    SUBCASE("切档:声明表内的档标注在表内,表外的标注仍会发送") {
        *current_think = "low";
        CoutCapture in_table;
        app::HandleThinkCommand("low", current_think, nullptr, {"low", "xhigh"}, "");
        CHECK(in_table.text().find("在 provider 声明表内") != std::string::npos);
        CoutCapture out_table;
        app::HandleThinkCommand("turbo", current_think, nullptr, {"low", "xhigh"}, "");
        CHECK(out_table.text().find("不在 provider 声明表内") != std::string::npos);
        CHECK(*current_think == "turbo");
    }
    SUBCASE("切档且没任何声明:明说未经能力验证仍发送") {
        CoutCapture capture;
        app::HandleThinkCommand("xhigh", current_think, nullptr, {}, "");
        CHECK(capture.text().find("未经能力验证") != std::string::npos);
        CHECK(*current_think == "xhigh");
    }
}

TEST_CASE("/think 模型目录声明优先于 provider 声明") {
    cli::SetLanguage("zh-CN");
    config::ModelCatalogEntry entry;
    entry.slug = "qwen-cat";
    entry.supported_think_levels = {{"high", "认真想"}};
    auto current_think = std::make_shared<std::string>("high");
    CoutCapture capture;
    app::HandleThinkCommand("", current_think, &entry, {"low"}, "");
    const std::string text = capture.text();
    CHECK(text.find("模型目录声明的档位") != std::string::npos);
    CHECK(text.find("认真想") != std::string::npos);
    CHECK(text.find("provider 声明的档位") == std::string::npos);
}

TEST_CASE("/think none: 目录声明关不掉时,切换前后都明说未证实可关") {
    // MiniCPM5 真机巡检单 P1:vLLM 现场三组 disabled 全回非空 thinking——
    // none 看似可选实则关不掉。目录声明 always_think/off_unsupported 的
    // 模型,切档与裸敲都要亮"此端点未证实可关",别让状态栏白挂一枚 none。
    cli::SetLanguage("zh-CN");
    config::ModelCatalogEntry entry;
    entry.slug = "MiniCPM5-1B";
    entry.capabilities["off_unsupported"] = true;
    auto current_think = std::make_shared<std::string>("high");

    SUBCASE("切换到 none:切上去这一下就说清") {
        CoutCapture capture;
        app::HandleThinkCommand("none", current_think, &entry, {}, "");
        CHECK(capture.text().find("此端点未证实可关") != std::string::npos);
        CHECK(*current_think == "none");  // 档照切、请求照发,只加明说
    }
    SUBCASE("裸敲时已挂在 none:也明说") {
        *current_think = "none";
        CoutCapture capture;
        app::HandleThinkCommand("", current_think, &entry, {}, "");
        CHECK(capture.text().find("此端点未证实可关") != std::string::npos);
    }
    SUBCASE("没声明的模型不啰嗦") {
        config::ModelCatalogEntry plain;
        plain.slug = "plain";
        CoutCapture capture;
        app::HandleThinkCommand("none", current_think, &plain, {}, "");
        CHECK(capture.text().find("此端点未证实可关") == std::string::npos);
    }
    SUBCASE("非 none 档不提这句") {
        CoutCapture capture;
        app::HandleThinkCommand("high", current_think, &entry, {}, "");
        CHECK(capture.text().find("此端点未证实可关") == std::string::npos);
    }
}


// ---- 问题 9:公网探针确认门与多轮分型 --------------------------------------

TEST_CASE("AllowCacheProbeRun: 公网端未确认不发,确认/自有端/回环才放行") {
    // 回环端:照旧直发,不需要确认。
    CHECK(app::AllowCacheProbeRun(true, false, std::nullopt));
    // 明配 metrics_url(用户声明自有端):照旧直发。
    CHECK(app::AllowCacheProbeRun(false, true, std::nullopt));
    // 公网端:没问过(nullopt)、答了拒(false)都不发——单测钉死
    // "未确认不发"。
    CHECK_FALSE(app::AllowCacheProbeRun(false, false, std::nullopt));
    CHECK_FALSE(app::AllowCacheProbeRun(false, false, false));
    // 明确答应才发。
    CHECK(app::AllowCacheProbeRun(false, false, true));
}

TEST_CASE("ParseProbeConsentAnswer: 答句判定,空句与认不得的不算同意") {
    CHECK(app::ParseProbeConsentAnswer("y") == true);
    CHECK(app::ParseProbeConsentAnswer(" Y ") == true);
    CHECK(app::ParseProbeConsentAnswer("yes") == true);
    CHECK(app::ParseProbeConsentAnswer("是") == true);
    CHECK(app::ParseProbeConsentAnswer("n") == false);
    CHECK(app::ParseProbeConsentAnswer("No") == false);
    CHECK(app::ParseProbeConsentAnswer("否") == false);
    // 空句/认不得:不是同意,也不是明确拒绝,一律不放行。
    CHECK_FALSE(app::ParseProbeConsentAnswer("").has_value());
    CHECK_FALSE(app::ParseProbeConsentAnswer("随便").has_value());
}

TEST_CASE("DescribeEndpointForDisclosure: 端点明写但剥查询参数,不亮 key") {
    CHECK(app::DescribeEndpointForDisclosure("https://api.example.com/v1") == "https://api.example.com/v1");
    CHECK(app::DescribeEndpointForDisclosure("https://api.example.com/v1?key=SECRET&x=1") ==
          "https://api.example.com/v1");
    CHECK(app::DescribeEndpointForDisclosure("https://api.example.com/v1#frag") == "https://api.example.com/v1");
}

TEST_CASE("BuildFixedPrefixProbes: N 轮同前缀各换尾句,轮数钳在 2..8,token 上限保守") {
    const auto set = app::BuildFixedPrefixProbes("m", 5, 512);
    REQUIRE(set.requests.size() == 5);
    // 各轮公共段一致,尾巴各一句。
    const auto& fixed_1 = std::get<api::TextBlock>(set.requests[0].messages[0].content[0]).text;
    const auto& fixed_3 = std::get<api::TextBlock>(set.requests[2].messages[0].content[0]).text;
    CHECK(fixed_1 == fixed_3);
    const auto& tail_1 = std::get<api::TextBlock>(set.requests[0].messages[1].content[0]).text;
    const auto& tail_3 = std::get<api::TextBlock>(set.requests[2].messages[1].content[0]).text;
    CHECK(tail_1 != tail_3);
    // 每轮输出上限就是那只写死的保守值。
    for (const auto& request : set.requests) {
        CHECK(*request.max_tokens == app::kCacheProbeOutputTokenCapPerRound);
    }
    CHECK(app::kCacheProbeInputTokenCapPerRound >= set.designed_prefix_tokens);  // 上限盖住设计前缀
    CHECK(set.designed_prefix_tokens > 0);
    // 轮数钳制:1 -> 2,99 -> 8。
    CHECK(app::BuildFixedPrefixProbes("m", 1).requests.size() == 2);
    CHECK(app::BuildFixedPrefixProbes("m", 99).requests.size() ==
          static_cast<std::size_t>(app::kCacheProbeMaxRounds));
}

TEST_CASE("ClassifyCacheProbeRounds: 五种分型各归各") {
    using R = app::CacheProbeRoundResult;
    const std::int64_t prefix_tokens = 2000;
    // 稳定命中:各轮都报、命中吃满设计前缀(>= 90%)。
    {
        std::vector<R> rounds(4);
        for (auto& r : rounds) {
            r.http_ok = true;
            r.usage_reported = true;
            r.cache_read = 1900;
            r.total_input = 2100;
        }
        CHECK(app::ClassifyCacheProbeRounds(rounds, prefix_tokens) == app::CacheProbeVerdict::StableHit);
    }
    // 固定阈值命中:各轮都命中但恒定低位(如恒 1024 边界)。
    {
        std::vector<R> rounds(4);
        rounds[0].http_ok = rounds[0].usage_reported = true;
        rounds[0].cache_read = 1024;
        for (std::size_t i = 1; i < rounds.size(); ++i) {
            rounds[i].http_ok = rounds[i].usage_reported = true;
            rounds[i].cache_read = 1024;  // 非首轮彼此相等
            rounds[i].total_input = 2100;
        }
        CHECK(app::ClassifyCacheProbeRounds(rounds, prefix_tokens) ==
              app::CacheProbeVerdict::FixedQuantumHit);
    }
    // 间歇 miss:有的轮命中、有的轮零——同 epoch 命中率抖动的上游侧形状。
    {
        std::vector<R> rounds(4);
        for (std::size_t i = 0; i < rounds.size(); ++i) {
            rounds[i].http_ok = rounds[i].usage_reported = true;
            rounds[i].cache_read = (i % 2 == 0) ? 1900 : 0;
            rounds[i].total_input = 2100;
        }
        CHECK(app::ClassifyCacheProbeRounds(rounds, prefix_tokens) ==
              app::CacheProbeVerdict::IntermittentMiss);
    }
    // 完全未见命中:报了的轮全零(HTTP 失败的轮不进分型)。
    {
        std::vector<R> rounds(3);
        for (auto& r : rounds) {
            r.http_ok = true;
            r.usage_reported = true;
            r.cache_read = 0;
            r.total_input = 2100;
        }
        rounds[2].http_ok = false;  // HTTP 失败:不算"零命中"的证据
        CHECK(app::ClassifyCacheProbeRounds(rounds, prefix_tokens) == app::CacheProbeVerdict::NoHit);
    }
    // 无法判定:没有一轮回报 usage(缺测不冒充证据)。
    {
        std::vector<R> rounds(3);
        for (auto& r : rounds) {
            r.http_ok = true;
        }
        CHECK(app::ClassifyCacheProbeRounds(rounds, prefix_tokens) == app::CacheProbeVerdict::NotReported);
    }
    // 全命中但命中量在抖(没吃满、也不恒定):归间歇,比硬塞"稳定"诚实。
    {
        std::vector<R> rounds(4);
        const std::int64_t hits[] = {1000, 1200, 1100, 1300};
        for (std::size_t i = 0; i < rounds.size(); ++i) {
            rounds[i].http_ok = rounds[i].usage_reported = true;
            rounds[i].cache_read = hits[i];
            rounds[i].total_input = 2100;
        }
        CHECK(app::ClassifyCacheProbeRounds(rounds, prefix_tokens) ==
              app::CacheProbeVerdict::IntermittentMiss);
    }
    // 首轮写缓存 miss、后续轮全额命中:这是冷启动的正常形状,算稳定命中,
    // 不冤枉成间歇。
    {
        std::vector<R> rounds(4);
        for (std::size_t i = 0; i < rounds.size(); ++i) {
            rounds[i].http_ok = rounds[i].usage_reported = true;
            rounds[i].cache_read = i == 0 ? 0 : 1900;
            rounds[i].total_input = 2100;
        }
        CHECK(app::ClassifyCacheProbeRounds(rounds, prefix_tokens) == app::CacheProbeVerdict::StableHit);
    }
    // 两轮默认探针、首轮 miss:第二轮命中吃满即判稳定(后续轮只有它)。
    {
        std::vector<R> rounds(2);
        rounds[0] = R{true, true, 0, 2100};
        rounds[1] = R{true, true, 1950, 2100};
        CHECK(app::ClassifyCacheProbeRounds(rounds, prefix_tokens) == app::CacheProbeVerdict::StableHit);
    }
}

TEST_CASE("CacheProbeVerdictLabel: 判词与分型对得上") {
    cli::SetLanguage("zh-CN");
    CHECK(app::CacheProbeVerdictLabel(app::CacheProbeVerdict::StableHit).find("稳定命中") !=
          std::string::npos);
    CHECK(app::CacheProbeVerdictLabel(app::CacheProbeVerdict::FixedQuantumHit).find("固定阈值") !=
          std::string::npos);
    CHECK(app::CacheProbeVerdictLabel(app::CacheProbeVerdict::IntermittentMiss).find("间歇") !=
          std::string::npos);
    CHECK(app::CacheProbeVerdictLabel(app::CacheProbeVerdict::NoHit).find("完全未见命中") !=
          std::string::npos);
    CHECK(app::CacheProbeVerdictLabel(app::CacheProbeVerdict::NotReported).find("无法判定") !=
          std::string::npos);
}

TEST_CASE("FormatRipgrepDoctorSection: 三层账/命中层与版本/全缺指引") {
    cli::SetLanguage("zh-CN");
    using lubancode::tools::RipgrepCandidate;
    using lubancode::tools::RipgrepDiscovery;
    using lubancode::tools::RipgrepFileStatus;
    using lubancode::tools::RipgrepSmokeResult;
    using lubancode::tools::RipgrepSmokeStatus;
    using lubancode::tools::RipgrepSource;
    using lubancode::tools::RipgrepTierStatus;
    using lubancode::tools::Utf8ToPath;

    // 命中 rg-stage:三层逐层一行,第 2 层带实测版本,"当前用"指名层号。
    {
        RipgrepDiscovery discovery;
        discovery.tiers.push_back(
            {{Utf8ToPath("D:/pkg/libexec/rg.exe"), RipgrepSource::Bundled}, RipgrepFileStatus::Missing});
        discovery.tiers.push_back({{Utf8ToPath("C:/home/.lubancode/rg-stage/libexec/rg.exe"),
                                    RipgrepSource::UserStage},
                                   RipgrepFileStatus::Ok});
        discovery.tiers.push_back(
            {{Utf8ToPath("C:/tools/rg.exe"), RipgrepSource::Path}, RipgrepFileStatus::Ok});
        discovery.hit =
            RipgrepCandidate{Utf8ToPath("C:/home/.lubancode/rg-stage/libexec/rg.exe"), RipgrepSource::UserStage};
        RipgrepSmokeResult smoke;
        smoke.status = RipgrepSmokeStatus::Ready;
        smoke.found_version = "15.2.0";
        smoke.source = RipgrepSource::UserStage;
        const std::vector<std::string> lines = app::FormatRipgrepDoctorSection(discovery, smoke);
        REQUIRE(lines.size() == 6);
        CHECK(lines[0].find("15.2.0") != std::string::npos);  // 钉死版本
        CHECK(lines[1].find("随包") != std::string::npos);
        CHECK(lines[1].find("缺") != std::string::npos);      // exe 旁缺件如实报
        CHECK(lines[2].find("命中") != std::string::npos);    // rg-stage 命中
        CHECK(lines[2].find("15.2.0") != std::string::npos);  // 实测版本
        CHECK(lines[2].find("ready") != std::string::npos);
        CHECK(lines[3].find("可用") != std::string::npos);    // PATH 有货但命中在前层
        CHECK(lines[4].find("第 2 层") != std::string::npos);
        CHECK(lines[4].find("rg-stage") != std::string::npos);
        CHECK(lines[5].find("fetch_ripgrep.sh") == std::string::npos);  // 命中时不塞修复指引
    }
    // 三层全缺:当前用明说稳定错,修复指引带 stage 命令。
    {
        RipgrepDiscovery discovery;
        discovery.tiers.push_back(
            {{Utf8ToPath("D:/pkg/libexec/rg.exe"), RipgrepSource::Bundled}, RipgrepFileStatus::Missing});
        discovery.tiers.push_back({{Utf8ToPath("C:/home/.lubancode/rg-stage/libexec/rg.exe"),
                                    RipgrepSource::UserStage},
                                   RipgrepFileStatus::Missing});
        discovery.tiers.push_back(
            {{Utf8ToPath("C:/tools/rg.exe"), RipgrepSource::Path}, RipgrepFileStatus::NotExecutable});
        const std::vector<std::string> lines = app::FormatRipgrepDoctorSection(discovery, RipgrepSmokeResult{});
        REQUIRE(lines.size() == 7);
        CHECK(lines[2].find("缺") != std::string::npos);
        CHECK(lines[3].find("不可执行") != std::string::npos);  // PATH 坏件如实标注
        CHECK(lines[4].find("search_backend_missing") != std::string::npos);
        CHECK(lines[5].find("fetch_ripgrep.sh") != std::string::npos);  // 修复指引
    }
}

// ---------------------------------------------------------------------------
// TUI 排版批 2(/doctor cache probe):分型判词 -> 语义色映射,形状测试钉
// (探针本体要真网络,不进单测;渲染段的框/表格形状由 test_hook_check/
// test_hooks_commands 的同族册承载)。
// ---------------------------------------------------------------------------
TEST_CASE("CacheProbeVerdictAccent: 分型判词上语义色,好坏不糊") {
    CHECK(app::CacheProbeVerdictAccent(app::CacheProbeVerdict::StableHit) ==
          cli::frame::FieldAccent::Pass);
    CHECK(app::CacheProbeVerdictAccent(app::CacheProbeVerdict::FixedQuantumHit) ==
          cli::frame::FieldAccent::Stats);  // 部分可用:黄,不冒充绿
    CHECK(app::CacheProbeVerdictAccent(app::CacheProbeVerdict::IntermittentMiss) ==
          cli::frame::FieldAccent::Error);
    CHECK(app::CacheProbeVerdictAccent(app::CacheProbeVerdict::NoHit) ==
          cli::frame::FieldAccent::Error);
    CHECK(app::CacheProbeVerdictAccent(app::CacheProbeVerdict::NotReported) ==
          cli::frame::FieldAccent::Muted);  // 无法判定:淡色,不冒充结论
}
