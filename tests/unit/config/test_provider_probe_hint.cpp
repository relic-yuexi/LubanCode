// /provider test 失败原因 -> 修复建议键的分类单测。

#include <doctest/doctest.h>

#include "cli/provider_wizard.hpp"

using namespace lubancode;

namespace {
api::Error Http(int status) {
    api::Error error;
    error.kind = api::ErrorKind::HttpStatus;
    error.http_status = status;
    return error;
}
}  // namespace

TEST_CASE("ProviderProbeHintKey: 按状态码分类") {
    CHECK(cli::ProviderProbeHintKey(Http(401)) == "cmd.provider.test.hint_401");
    CHECK(cli::ProviderProbeHintKey(Http(403)) == "cmd.provider.test.hint_401");
    CHECK(cli::ProviderProbeHintKey(Http(404)) == "cmd.provider.test.hint_404");
    CHECK(cli::ProviderProbeHintKey(Http(429)) == "cmd.provider.test.hint_429");
    CHECK(cli::ProviderProbeHintKey(Http(503)) == "cmd.provider.test.hint_5xx");
    CHECK(cli::ProviderProbeHintKey(Http(418)) == "cmd.provider.test.hint_other");
}

TEST_CASE("ProviderProbeHintKey: 非 HTTP 错误按网络类处理") {
    api::Error error;
    error.kind = api::ErrorKind::Network;
    CHECK(cli::ProviderProbeHintKey(error) == "cmd.provider.test.hint_network");
}
