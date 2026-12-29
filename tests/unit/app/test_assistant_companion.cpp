#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "agent/agent.hpp"
#include "api/backend.hpp"
#include "app/assistant_companion.hpp"
#include "app/assistant_workspaces.hpp"
#include "app_server/dispatcher.hpp"
#include "app_server/protocol.hpp"
#include "tools/registry.hpp"
#include "workspace/manifest.hpp"

namespace fs = std::filesystem;
using lubancode::app::AssistantCompanionFace;
using lubancode::app::AssistantWorkspaceFace;
using lubancode::app::RegisterAssistantCompanionMethods;

namespace {

struct TempDir {
    fs::path path;
    explicit TempDir(const std::string& label) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("lubancode_companion_app_" + label + "_" + std::to_string(stamp));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

class FakeTextBackend final : public lubancode::api::Backend {
public:
    explicit FakeTextBackend(std::vector<std::string> responses,
                             std::vector<std::string>* seen_models = nullptr,
                             std::vector<std::string>* seen_systems = nullptr,
                             std::vector<std::string>* seen_user_texts = nullptr)
        : responses_(std::move(responses)),
          seen_models_(seen_models),
          seen_systems_(seen_systems),
          seen_user_texts_(seen_user_texts) {}

    std::expected<void, lubancode::api::Error> send_stream(
        const lubancode::api::Request& request,
        const std::function<void(const lubancode::api::StreamEvent&)>& on_event,
        const std::atomic<bool>*) override {
        if (seen_models_ != nullptr) {
            seen_models_->push_back(request.model);
        }
        if (seen_systems_ != nullptr) {
            seen_systems_->push_back(request.system);
        }
        if (seen_user_texts_ != nullptr) {
            std::string user_text;
            for (auto it = request.messages.rbegin(); it != request.messages.rend(); ++it) {
                if (it->role != lubancode::api::Role::User) continue;
                for (const auto& block : it->content) {
                    if (const auto* tb = std::get_if<lubancode::api::TextBlock>(&block)) {
                        if (!user_text.empty()) user_text.push_back('\n');
                        user_text += tb->text;
                    }
                }
                break;
            }
            seen_user_texts_->push_back(std::move(user_text));
        }
        std::string reply = "{}";
        if (idx_ < responses_.size()) {
            reply = responses_[idx_++];
        } else if (!responses_.empty()) {
            reply = responses_.back();
        }
        on_event(lubancode::api::MessageStart{});
        on_event(lubancode::api::TextDelta{reply});
        on_event(lubancode::api::ContentBlockDone{});
        on_event(lubancode::api::MessageDone{"end_turn", {}});
        return {};
    }

private:
    std::vector<std::string> responses_;
    std::size_t idx_ = 0;
    std::vector<std::string>* seen_models_ = nullptr;
    std::vector<std::string>* seen_systems_ = nullptr;
    std::vector<std::string>* seen_user_texts_ = nullptr;
};

nlohmann::json CallRpc(lubancode::app_server::Dispatcher& dispatcher, int id,
                       const std::string& method, nlohmann::json params) {
    lubancode::app_server::DispatchContext ctx;
    (void)dispatcher.HandleRequest({0, "initialize", nlohmann::json::object()}, ctx);
    (void)dispatcher.HandleNotification({"initialized", nlohmann::json::object()}, ctx);
    const auto out = dispatcher.HandleRequest({id, method, std::move(params)}, ctx);
    REQUIRE(out.outbound.size() == 1);
    return nlohmann::json::parse(out.outbound[0]);
}

lubancode::config::ConfigResult MakePrimaryConfig() {
    lubancode::config::ConfigResult res;
    res.config.base_url = "https://primary.example/v1";
    res.config.model = "primary-big";
    res.config.wire = lubancode::config::Wire::ChatCompletions;
    lubancode::config::ProviderConfig fast;
    fast.name = "fast";
    fast.base_url = "https://fast.example/v1";
    fast.model = "fast-mini";
    fast.wire = lubancode::config::Wire::Anthropic;
    fast.auth = lubancode::config::ProviderAuthMode::Inline;
    fast.api_key = "sk-test";
    res.config.providers.push_back(fast);
    return res;
}

}  // namespace

TEST_CASE("assistant_companion: optional background model resolution") {
    const auto primary = MakePrimaryConfig().config;
    lubancode::companion::BackgroundModelConfig bg;

    // Disabled -> primary
    bg.enabled = false;
    bg.provider = "fast";
    CHECK(AssistantCompanionFace::ResolveBackgroundConfig(primary, bg).model == "primary-big");

    // Enabled + custom provider -> applies provider fields
    bg.enabled = true;
    bg.provider = "fast";
    bg.model = "";
    const auto r1 = AssistantCompanionFace::ResolveBackgroundConfig(primary, bg);
    CHECK(r1.base_url == "https://fast.example/v1");
    CHECK(r1.model == "fast-mini");
    CHECK(r1.wire == lubancode::config::Wire::Anthropic);

    // Enabled + model override on primary provider
    bg.provider = "";
    bg.model = "primary-light";
    const auto r2 = AssistantCompanionFace::ResolveBackgroundConfig(primary, bg);
    CHECK(r2.base_url == "https://primary.example/v1");
    CHECK(r2.model == "primary-light");

    // Unknown provider -> safe fallback to primary
    bg.provider = "missing";
    bg.model = "x";
    CHECK(AssistantCompanionFace::ResolveBackgroundConfig(primary, bg).model == "primary-big");
}

TEST_CASE("assistant_companion: RPC study digestion, life tick guardrails, and turn hooks") {
    TempDir tmp("rpc");
    std::vector<std::string> seen_models;
    std::vector<std::pair<std::string, nlohmann::json>> events;
    // Choose a fixed daytime local hour (use 2026-12-29 12:00 UTC -> pick local hour dynamically).
    std::int64_t now = 1798545600000LL;
    while (lubancode::companion::LocalHour(now) != 14) {
        now += 3600LL * 1000LL;
    }

    auto responses = std::make_shared<std::vector<std::string>>(std::vector<std::string>{
        R"({"facts":"- 关键观点 A","reflection":"我觉得这很像时间里的回声","summary":"全篇总结 A"})",
        R"({"mood":"warm","expressionTag":"smiling","currentActivity":"整理读书笔记","innerThought":"今天阳光正好"})",
        "下午好呀，刚刚整理完笔记。",
        R"({"mood":"calm","expressionTag":"gentle","currentActivity":"继续看窗外","innerThought":"静静待一会儿"})",
        R"({"episodes":[{"kind":"preference","summary":"用户喜欢在午后聊哲学","tags":["哲学"],"importance":4}],"profileBullets":["午后喜欢安静聊天"],"mood":"thoughtful","expressionTag":"gentle","innerThought":"很高兴有这样的午后"})",
    });
    auto call_idx = std::make_shared<std::size_t>(0);

    AssistantCompanionFace::Options opts;
    opts.state_root = tmp.path;
    opts.workspaces_dir = tmp.path / "workspaces";
    opts.start_background_worker = false;
    opts.now_ms = [&]() { return now; };
    opts.config_provider = []() { return MakePrimaryConfig(); };
    opts.backend_factory = [&](const lubancode::config::Config& cfg) {
        seen_models.push_back(cfg.model);
        std::string next = "{}";
        if (*call_idx < responses->size()) {
            next = (*responses)[(*call_idx)++];
        }
        return std::make_unique<FakeTextBackend>(std::vector<std::string>{next});
    };
    opts.event_sink = [&](const std::string& method, const nlohmann::json& params) {
        events.emplace_back(method, params);
    };

    auto face = std::make_shared<AssistantCompanionFace>(std::move(opts));
    lubancode::app_server::Dispatcher dispatcher;
    RegisterAssistantCompanionMethods(dispatcher, face);

    // Configure lightweight background model.
    const auto upd = CallRpc(dispatcher, 1, "companion/update", {
        {"name", "星见"},
        {"backgroundModel", {{"enabled", true}, {"provider", "fast"}, {"model", "fast-mini"}}},
    });
    REQUIRE(upd.contains("result"));
    CHECK(upd["result"]["persona"]["name"] == "星见");
    CHECK(upd["result"]["persona"]["revision"] == 2);

    // Study add + step (uses fast-mini).
    const auto added = CallRpc(dispatcher, 2, "companion/study/add", {
        {"sourceKind", "text"},
        {"title", "哲学短文"},
        {"text", "# 第一章\n\n关于时间与记忆的思考。"},
    });
    REQUIRE(added.contains("result"));
    const std::string doc_id = added["result"]["doc"]["docId"];

    const auto stepped = CallRpc(dispatcher, 3, "companion/study/step", {{"docId", doc_id}});
    REQUIRE(stepped.contains("result"));
    CHECK(stepped["result"]["doc"]["status"] == "completed");
    REQUIRE_FALSE(seen_models.empty());
    CHECK(seen_models.back() == "fast-mini");

    // Life tick emits proactive message; second tick inside cooldown suppresses proactive.
    const auto tick1 = CallRpc(dispatcher, 4, "companion/life/tick", {
        {"digestStudy", false},
        {"allowProactive", true},
    });
    REQUIRE(tick1.contains("result"));
    CHECK(tick1["result"]["proactiveMessage"] == "下午好呀，刚刚整理完笔记。");

    const auto tick2 = CallRpc(dispatcher, 5, "companion/life/tick", {
        {"digestStudy", false},
        {"allowProactive", true},
    });
    REQUIRE(tick2.contains("result"));
    CHECK(tick2["result"]["proactiveMessage"] == "");

    // Verify turn hooks isolate coding cwd vs companion cwd and refresh system prompt only on revision bump.
    std::vector<std::string> dev_systems;
    std::vector<std::string> dev_users;
    FakeTextBackend dev_backend({"ok"}, nullptr, &dev_systems, &dev_users);
    lubancode::tools::ToolRegistry empty_reg;
    lubancode::agent::AgentProfile dev_profile;
    dev_profile.request.model = "primary-big";
    dev_profile.system_prompt = "DEV_SYS";
    lubancode::agent::Agent dev_agent(dev_backend, empty_reg, dev_profile);
    lubancode::agent::TurnWiring wiring;
    face->OnBeforeTurn("t-dev", (tmp.path / "some_repo").string(), "fix bug", dev_agent);
    REQUIRE(dev_agent.Run("fix bug", wiring).has_value());
    REQUIRE(dev_systems.size() == 1);
    CHECK(dev_systems[0].find("DEV_SYS") != std::string::npos);
    CHECK(dev_users[0].find("[此刻背景") == std::string::npos);

    std::vector<std::string> comp_systems;
    std::vector<std::string> comp_users;
    FakeTextBackend comp_backend({"你好呀"}, nullptr, &comp_systems, &comp_users);
    lubancode::agent::AgentProfile comp_profile;
    comp_profile.request.model = "primary-big";
    comp_profile.system_prompt = "OLD_SYS";
    lubancode::agent::Agent comp_agent(comp_backend, empty_reg, comp_profile);
    face->OnBeforeTurn("t-comp", face->WorkspaceDirUtf8(), "你好", comp_agent);
    REQUIRE(comp_agent.Run("你好", wiring).has_value());
    REQUIRE(comp_systems.size() == 1);
    CHECK(comp_systems[0].find("星见") != std::string::npos);
    CHECK(comp_users[0].find("[此刻背景") != std::string::npos);

    // Unchanged revision keeps the exact same system prompt.
    face->OnBeforeTurn("t-comp", face->WorkspaceDirUtf8(), "再聊聊", comp_agent);
    REQUIRE(comp_agent.Run("再聊聊", wiring).has_value());
    REQUIRE(comp_systems.size() == 2);
    CHECK(comp_systems[1] == comp_systems[0]);

    // Bumping revision refreshes the system prompt.
    const auto upd2 = CallRpc(dispatcher, 7, "companion/update", {{"name", "澄月"}});
    REQUIRE(upd2.contains("result"));
    face->OnBeforeTurn("t-comp", face->WorkspaceDirUtf8(), "你改名字啦", comp_agent);
    REQUIRE(comp_agent.Run("你改名字啦", wiring).has_value());
    REQUIRE(comp_systems.size() == 3);
    CHECK(comp_systems[2].find("澄月") != std::string::npos);

    face->OnAfterTurn("t-comp", face->WorkspaceDirUtf8(), "turn-1", "我午后喜欢聊哲学", "好呀，我也喜欢", true);
    const auto mems = CallRpc(dispatcher, 6, "companion/memory/list", {{"query", "哲学"}});
    REQUIRE(mems.contains("result"));
    REQUIRE_FALSE(mems["result"]["episodes"].empty());
    CHECK(mems["result"]["userProfileMd"].get<std::string>().find("午后喜欢安静聊天") != std::string::npos);
}

TEST_CASE("assistant_workspaces: hides unpinned companion workspace rooms from Dev Mode") {
    TempDir tmp("wsfilter");
    const fs::path ws_root = tmp.path / "workspaces";
    const fs::path comp_cwd = tmp.path / "companions" / "default" / "workspace";
    const fs::path dev_cwd = tmp.path / "projects" / "myapp";
    fs::create_directories(comp_cwd);
    fs::create_directories(dev_cwd);

    auto make_room = [&](const std::string& name, const std::string& key, const fs::path& root) {
        const fs::path room = ws_root / name;
        fs::create_directories(room);
        lubancode::workspace::WorkspaceManifest m;
        m.workspace_key = key;
        m.display_name = name;
        m.identity_kind = "cwd";
        m.identity_root = root.string();
        lubancode::workspace::WorkspaceCheckout ch;
        ch.root = root.string();
        m.checkouts.push_back(ch);
        REQUIRE(lubancode::workspace::WriteWorkspaceManifestAtomic(room, m).has_value());
    };
    make_room("companion-room", "wk-comp", comp_cwd);
    make_room("dev-room", "wk-dev", dev_cwd);

    AssistantWorkspaceFace::Options opts;
    opts.state_root = tmp.path;
    opts.workspaces_root = ws_root;
    opts.profile_dir = tmp.path / "assistant" / "default";
    AssistantWorkspaceFace face(std::move(opts));
    int ec = 0;
    std::string em;
    const auto listed = face.HandleWorkspaceList(nlohmann::json::object(), ec, em);
    REQUIRE(ec == 0);
    REQUIRE(listed.contains("workspaces"));
    bool saw_dev = false;
    bool saw_comp = false;
    for (const auto& ws : listed["workspaces"]) {
        if (ws["workspaceKey"] == "wk-dev") saw_dev = true;
        if (ws["workspaceKey"] == "wk-comp") saw_comp = true;
    }
    CHECK(saw_dev);
    CHECK_FALSE(saw_comp);
}
