#include <doctest/doctest.h>

#include <string>

#include "cli/turn_renderer.hpp"
#include "runtime/turn_collector.hpp"

TEST_CASE("turn repaint: keep text on its own side of a tool call") {
    using namespace lubancode::runtime;
    IdAuthority ids;
    TurnCollector collector(ids, "turn");
    collector.StartTurn("分析", 0);
    collector.OnModelStepStarted(0);
    collector.OnTextDelta("思考一", true);
    collector.OnTextDelta("先查源码", false);
    const auto& items = collector.view().items;
    REQUIRE(items.size() == 3);
    CHECK(items[1].status == TurnItemViewState::Succeeded);
    CHECK(items[1].ended_at_ms >= items[1].started_at_ms);
    const auto end = items[1].ended_at_ms;
    collector.OnToolBatchStarted(0, 0, {"read"});
    CHECK(items[2].status == TurnItemViewState::Succeeded);
    collector.OnToolStarted("read", "read_file", {{"path", "main.cpp"}});
    collector.OnToolFinished("read", "ok", false);
    collector.OnToolBatchFinished(0, false);
    collector.OnModelStepStarted(1);
    collector.OnTextDelta("思考二", true);
    collector.OnTextDelta("### 结论\n**依赖** $\\rightarrow$ core", false);
    collector.FinishTurn(TurnItemViewState::Succeeded, 150000, 0);
    REQUIRE(items.size() == 6);
    CHECK(items[1].ended_at_ms == end);
    CHECK(items[2].result_text == "先查源码");
    CHECK(items[4].step_id == "step-1");
    CHECK(items[5].step_id == "step-1");

    lubancode::cli::TurnRenderOptions options;
    options.include_text = true;
    options.plain = true;
    std::string screen;
    for (const auto& line : lubancode::cli::RenderTurnView(
             collector.view(), lubancode::cli::BuiltinTheme("plain"), options)) {
        screen += line + "\n";
    }
    REQUIRE(screen.find("结论") != std::string::npos);
    CHECK(screen.find("先查源码") < screen.find("read_file"));
    CHECK(screen.find("read_file") < screen.find("结论"));
    CHECK(screen.find("###") == std::string::npos);
    CHECK(screen.find("**") == std::string::npos);
    CHECK(screen.find("→") != std::string::npos);
}

TEST_CASE("turn repaint: separate adjacent model steps and unbatched tools") {
    using namespace lubancode::runtime;
    IdAuthority ids;
    TurnCollector collector(ids, "turn");
    collector.StartTurn("问", 0);
    collector.OnModelStepStarted(0);
    collector.OnTextDelta("A", false);
    collector.OnModelStepStarted(1);
    collector.OnTextDelta("B", false);
    collector.OnToolStarted("id", "search", {});
    collector.OnTextDelta("C", false);
    const auto& items = collector.view().items;
    REQUIRE(items.size() == 5);
    CHECK(items[1].result_text == "A");
    CHECK(items[2].result_text == "B");
    CHECK(items[4].result_text == "C");
}
