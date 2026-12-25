// 档位适配(切模型时把用户档位映射到新模型声明的档位)的纯函数单测。

#include <doctest/doctest.h>

#include "api/reasoning.hpp"

using namespace lubancode::api;

namespace {
ReasoningConfig WithEfforts(std::vector<std::string> efforts) {
    ReasoningConfig config;
    config.supported_efforts = std::move(efforts);
    config.supports_effort = true;
    return config;
}
}  // namespace

TEST_CASE("ResolveReasoningEffort: 已支持的档位原样放行") {
    const auto r = ResolveReasoningEffort("high", WithEfforts({"low", "medium", "high"}));
    CHECK(r.effective == "high");
    CHECK_FALSE(r.adjusted);
}

TEST_CASE("ResolveReasoningEffort: 空请求与未声明档位表不猜") {
    CHECK_FALSE(ResolveReasoningEffort("", WithEfforts({"low"})).adjusted);
    const auto r = ResolveReasoningEffort("xhigh", ReasoningConfig{});
    CHECK(r.effective == "xhigh");
    CHECK_FALSE(r.adjusted);
}

TEST_CASE("ResolveReasoningEffort: 不支持时取最接近的声明档") {
    const auto r = ResolveReasoningEffort("xhigh", WithEfforts({"low", "medium", "high"}));
    CHECK(r.adjusted);
    CHECK(r.effective == "high");
    CHECK_FALSE(r.reason.empty());
}

TEST_CASE("ResolveReasoningEffort: 同距取较浅一档") {
    // medium 与 xhigh 到 high 之外...: 请求 medium,声明 low/high,距离相等取 low。
    const auto r = ResolveReasoningEffort("medium", WithEfforts({"low", "high"}));
    CHECK(r.effective == "low");
}

TEST_CASE("ResolveReasoningEffort: 序表外的自定义档位回落到声明表中间档") {
    const auto r = ResolveReasoningEffort("turbo", WithEfforts({"low", "medium", "high"}));
    CHECK(r.adjusted);
    CHECK(r.effective == "medium");
}

TEST_CASE("ResolveReasoningEffort: auto 按字面原样保留,不映射") {
    const auto r = ResolveReasoningEffort("auto", WithEfforts({"low", "medium", "high"}));
    CHECK_FALSE(r.adjusted);
    CHECK(r.effective == "auto");
}

TEST_CASE("ResolveReasoningEffort: declined 模型清空有效档位") {
    ReasoningConfig config;
    config.declined = true;
    const auto r = ResolveReasoningEffort("high", config);
    CHECK(r.adjusted);
    CHECK(r.effective.empty());
}
