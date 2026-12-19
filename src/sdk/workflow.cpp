#include "sdk/workflow.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <queue>
#include <set>
#include <utility>

#include <nlohmann/json.hpp>

#include "platform/bounded_read.hpp"
#include "platform/paths.hpp"
#include "platform/text_encoding.hpp"

namespace lubancore::detail {
namespace {

bool IsLowerAsciiAlpha(char ch) noexcept {
    return ch >= 'a' && ch <= 'z';
}

bool IsAsciiDigit(char ch) noexcept {
    return ch >= '0' && ch <= '9';
}

bool ContainsString(const std::vector<std::string>& items, const std::string& target) {
    return std::find(items.begin(), items.end(), target) != items.end();
}

std::string ReadStringField(
    const nlohmann::json& obj,
    const char* primary,
    const char* fallback = nullptr) {
    if (obj.contains(primary) && obj.at(primary).is_string()) {
        return obj.at(primary).get<std::string>();
    }
    if (fallback && obj.contains(fallback) && obj.at(fallback).is_string()) {
        return obj.at(fallback).get<std::string>();
    }
    return {};
}

std::int64_t ReadInt64Field(
    const nlohmann::json& obj,
    const char* primary,
    const char* fallback = nullptr) {
    if (obj.contains(primary) && obj.at(primary).is_number_integer()) {
        return obj.at(primary).get<std::int64_t>();
    }
    if (fallback && obj.contains(fallback) && obj.at(fallback).is_number_integer()) {
        return obj.at(fallback).get<std::int64_t>();
    }
    return 0;
}

bool SafeUtf8Text(const std::string& text) {
    return text.find('\0') == std::string::npos && lubancode::platform::IsValidUtf8(text);
}

bool IsValidBareId(const std::string& id) noexcept {
    if (id.empty() || id.size() > 128 || !IsLowerAsciiAlpha(id.front())) {
        return false;
    }
    for (const char ch : id) {
        if (!IsLowerAsciiAlpha(ch) && !IsAsciiDigit(ch) && ch != '-') {
            return false;
        }
    }
    return true;
}

bool IsValidPackageIdPrefix(const std::string& pkg) noexcept {
    if (pkg.empty() || pkg.size() > 128 || !IsLowerAsciiAlpha(pkg.front())) {
        return false;
    }
    bool has_dot = false;
    for (const char ch : pkg) {
        if (ch == '.') {
            has_dot = true;
            continue;
        }
        if (!IsLowerAsciiAlpha(ch) && !IsAsciiDigit(ch) && ch != '-') {
            return false;
        }
    }
    return has_dot;
}

bool IsValidNodeId(const std::string& id) noexcept {
    if (id.empty() || id.size() > 128) {
        return false;
    }
    for (const char ch : id) {
        const bool ok = IsLowerAsciiAlpha(ch) ||
                        (ch >= 'A' && ch <= 'Z') ||
                        IsAsciiDigit(ch) ||
                        ch == '-' || ch == '_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

Result<workflow::v1::WorkflowDescriptor> ParseWorkflowDescriptorJson(const nlohmann::json& j) {
    if (!j.is_object()) {
        return std::unexpected(Error{
            "sdk.workflow.invalid_json",
            "workflow descriptor must be a JSON object"
        });
    }
    workflow::v1::WorkflowDescriptor desc;
    desc.id = ReadStringField(j, "id");
    desc.version = ReadStringField(j, "version");
    desc.name = ReadStringField(j, "name");
    desc.description = ReadStringField(j, "description");
    desc.package_id = ReadStringField(j, "package_id", "packageId");
    desc.content_sha256 = ReadStringField(j, "content_sha256", "contentSha256");
    if (j.contains("broken") && j.at("broken").is_boolean()) {
        desc.broken = j.at("broken").get<bool>();
    }
    const auto scope_text = ReadStringField(j, "scope");
    if (!scope_text.empty()) {
        auto parsed_scope = workflow::v1::ParseWorkflowScope(scope_text);
        if (!parsed_scope) {
            return std::unexpected(Error{
                "sdk.workflow.invalid_scope",
                "unknown workflow scope: " + scope_text
            });
        }
        desc.scope = *parsed_scope;
    }
    if (j.contains("aliases") && j.at("aliases").is_array()) {
        for (const auto& alias : j.at("aliases")) {
            if (alias.is_string()) {
                desc.aliases.push_back(alias.get<std::string>());
            }
        }
    }
    if (j.contains("nodes") && j.at("nodes").is_array()) {
        for (const auto& n : j.at("nodes")) {
            if (!n.is_object()) {
                continue;
            }
            workflow::v1::NodeDescriptor node;
            node.id = ReadStringField(n, "id");
            node.description = ReadStringField(n, "description");
            node.target = ReadStringField(n, "target");
            const auto kind_text = ReadStringField(n, "kind");
            if (!kind_text.empty()) {
                if (auto k = workflow::v1::ParseNodeKind(kind_text)) {
                    node.kind = *k;
                }
            }
            if (n.contains("depends_on") && n.at("depends_on").is_array()) {
                for (const auto& dep : n.at("depends_on")) {
                    if (dep.is_string()) {
                        node.depends_on.push_back(dep.get<std::string>());
                    }
                }
            } else if (n.contains("dependsOn") && n.at("dependsOn").is_array()) {
                for (const auto& dep : n.at("dependsOn")) {
                    if (dep.is_string()) {
                        node.depends_on.push_back(dep.get<std::string>());
                    }
                }
            }
            node.max_retries = static_cast<int>(ReadInt64Field(n, "max_retries", "maxRetries"));
            node.max_iterations = static_cast<int>(ReadInt64Field(n, "max_iterations", "maxIterations"));
            node.timeout_seconds = static_cast<int>(ReadInt64Field(n, "timeout_seconds", "timeoutSeconds"));
            desc.nodes.push_back(std::move(node));
        }
    }
    if (j.contains("issues") && j.at("issues").is_array()) {
        for (const auto& issue : j.at("issues")) {
            if (!issue.is_object()) {
                continue;
            }
            desc.issues.push_back({
                ReadStringField(issue, "code"),
                ReadStringField(issue, "path"),
                ReadStringField(issue, "message")
            });
        }
    }
    return desc;
}

} // namespace

bool IsSafeWorkflowRunId(const std::string& run_id) noexcept {
    if (run_id.empty() || run_id.size() > 160) {
        return false;
    }
    if (run_id == "." || run_id == "..") {
        return false;
    }
    for (const char ch : run_id) {
        const bool ok = IsLowerAsciiAlpha(ch) ||
                        (ch >= 'A' && ch <= 'Z') ||
                        IsAsciiDigit(ch) ||
                        ch == '-' || ch == '_' || ch == '.';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool IsValidWorkflowAlias(const std::string& alias) {
    if (alias.empty() || alias.size() > 128 || !SafeUtf8Text(alias)) {
        return false;
    }
    for (const unsigned char ch : alias) {
        if (ch < 0x80) {
            const bool is_alpha = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
            const bool is_digit = (ch >= '0' && ch <= '9');
            if (!is_alpha && !is_digit && ch != '-' && ch != '_') {
                return false;
            }
        }
    }
    return true;
}

} // namespace lubancore::detail

namespace lubancore::workflow::v1 {

const WorkflowDescriptor* WorkflowCatalog::Find(const std::string& id) const {
    for (const auto& entry : entries) {
        if (entry.id == id) {
            return &entry;
        }
    }
    return nullptr;
}

const WorkflowDescriptor* WorkflowCatalog::FindByAlias(const std::string& alias) const {
    if (alias.empty() || disabled_aliases.contains(alias)) {
        return nullptr;
    }
    for (const auto& entry : entries) {
        if (entry.broken || entry.scope == WorkflowScope::Package) {
            continue;
        }
        if (detail::ContainsString(entry.aliases, alias)) {
            return &entry;
        }
    }
    return nullptr;
}

WorkflowFacade::WorkflowFacade(WorkflowCatalog catalog, std::string runs_root)
    : catalog_(std::move(catalog)), runs_root_(std::move(runs_root)) {}

ValidationReport WorkflowFacade::Validate(
    const WorkflowDescriptor& descriptor,
    const std::optional<CapabilitySet>& capabilities) const {
    ValidationReport report;
    const auto add_issue = [&report](std::string code, std::string path, std::string message) {
        report.issues.push_back({std::move(code), std::move(path), std::move(message)});
    };

    if (!IsValidWorkflowId(descriptor.id) && !IsCanonicalPackagedWorkflowId(descriptor.id)) {
        add_issue("invalid_workflow_id", "id", "workflow id must be a valid bare or canonical packaged id");
    }

    if (descriptor.nodes.empty()) {
        add_issue("empty_workflow", "nodes", "workflow must define at least one node");
        return report;
    }

    std::set<std::string> seen_aliases;
    for (std::size_t i = 0; i < descriptor.aliases.size(); ++i) {
        const auto& alias = descriptor.aliases[i];
        const std::string path = "aliases[" + std::to_string(i) + "]";
        if (!detail::IsValidWorkflowAlias(alias)) {
            add_issue("invalid_alias", path, "workflow alias contains disallowed characters");
        } else if (!seen_aliases.insert(alias).second) {
            add_issue("duplicate_alias", path, "duplicate workflow alias: " + alias);
        }
    }

    std::map<std::string, std::size_t> index_by_id;
    for (std::size_t i = 0; i < descriptor.nodes.size(); ++i) {
        const auto& node = descriptor.nodes[i];
        const std::string base = "nodes." + (node.id.empty() ? std::to_string(i) : node.id);
        if (!detail::IsValidNodeId(node.id)) {
            add_issue("invalid_node_id", base + ".id", "node id must be 1..128 ASCII identifier characters");
            continue;
        }
        if (!index_by_id.emplace(node.id, i).second) {
            add_issue("duplicate_node_id", base + ".id", "duplicate node id: " + node.id);
        }
        if (node.max_retries < 0) {
            add_issue("invalid_retry_count", base + ".max_retries", "max_retries must be non-negative");
        }
        if (node.timeout_seconds < 0) {
            add_issue("invalid_timeout", base + ".timeout_seconds", "timeout_seconds must be non-negative");
        }
        if (node.kind == NodeKind::Loop && node.max_iterations <= 0) {
            add_issue("unbounded_loop", base + ".max_iterations", "loop nodes must declare max_iterations > 0");
        }
    }

    std::map<std::string, int> indegree;
    std::map<std::string, std::vector<std::string>> dependents;
    for (const auto& [id, _] : index_by_id) {
        indegree[id] = 0;
    }

    for (const auto& node : descriptor.nodes) {
        if (!index_by_id.contains(node.id)) {
            continue;
        }
        const std::string base = "nodes." + node.id;
        std::set<std::string> seen_deps;
        for (const auto& dep : node.depends_on) {
            if (dep == node.id) {
                add_issue("self_dependency", base + ".depends_on", "node cannot depend on itself");
                continue;
            }
            if (!index_by_id.contains(dep)) {
                add_issue("dangling_edge", base + ".depends_on", "unknown dependency node: " + dep);
                continue;
            }
            if (seen_deps.insert(dep).second) {
                dependents[dep].push_back(node.id);
                ++indegree[node.id];
            }
        }

        if (capabilities) {
            switch (node.kind) {
                case NodeKind::Tool:
                    if (!node.target.empty() && !detail::ContainsString(capabilities->tools, node.target)) {
                        add_issue("unknown_tool", base + ".target", "unknown tool capability: " + node.target);
                    }
                    break;
                case NodeKind::Skill:
                    if (!node.target.empty() && !detail::ContainsString(capabilities->skills, node.target)) {
                        add_issue("unknown_skill", base + ".target", "unknown skill capability: " + node.target);
                    }
                    break;
                case NodeKind::Transform:
                    if (!node.target.empty() && !detail::ContainsString(capabilities->transforms, node.target)) {
                        add_issue("unknown_transform", base + ".target", "unknown transform capability: " + node.target);
                    }
                    break;
                case NodeKind::Subflow:
                    if (!node.target.empty()) {
                        if (node.target == descriptor.id) {
                            add_issue("recursive_subflow", base + ".target", "workflow cannot invoke itself as a subflow");
                        } else if (!detail::ContainsString(capabilities->workflows, node.target)) {
                            add_issue("unknown_subflow", base + ".target", "unknown subflow workflow: " + node.target);
                        }
                    }
                    break;
                case NodeKind::Agent:
                    if (!node.target.empty() &&
                        !capabilities->agent_names.empty() &&
                        !detail::ContainsString(capabilities->agent_names, node.target) &&
                        !detail::ContainsString(capabilities->agent_roles, node.target)) {
                        add_issue("unknown_agent", base + ".target", "unknown agent capability: " + node.target);
                    }
                    break;
                default:
                    break;
            }
        }
    }

    // Cycle detection across non-loop dependency graph via Kahn's algorithm.
    std::queue<std::string> ready;
    for (const auto& [id, deg] : indegree) {
        if (deg == 0) {
            ready.push(id);
        }
    }
    std::size_t visited = 0;
    while (!ready.empty()) {
        const std::string current = std::move(ready.front());
        ready.pop();
        ++visited;
        for (const auto& next : dependents[current]) {
            if (--indegree[next] == 0) {
                ready.push(next);
            }
        }
    }
    if (visited != index_by_id.size()) {
        add_issue("dependency_cycle", "nodes", "workflow dependency graph contains a cycle");
    }

    return report;
}

Result<WorkflowDescriptor> WorkflowFacade::Describe(const std::string& workflow_id) const {
    if (workflow_id.empty()) {
        return std::unexpected(Error{
            "sdk.workflow.invalid_id",
            "workflow_id must not be empty"
        });
    }
    const auto* entry = catalog_.Find(workflow_id);
    if (!entry) {
        return std::unexpected(Error{
            "sdk.workflow.not_found",
            "workflow not found in catalog: " + workflow_id
        });
    }
    return *entry;
}

Result<std::vector<RunSnapshot>> WorkflowFacade::ListRuns(
    const std::optional<std::string>& workflow_id,
    std::size_t max_runs) const {
    if (max_runs == 0) {
        return std::unexpected(Error{
            "sdk.workflow.invalid_limits",
            "max_runs must be strictly positive"
        });
    }
    if (runs_root_.empty()) {
        return std::vector<RunSnapshot>{};
    }
    const auto root = lubancode::platform::Utf8ToPath(runs_root_);
    std::error_code ec;
    if (!std::filesystem::exists(root, ec) || ec) {
        if (ec) {
            return std::unexpected(Error{
                "sdk.workflow.runs_unavailable",
                "cannot inspect workflow runs directory"
            });
        }
        return std::vector<RunSnapshot>{};
    }
    if (!std::filesystem::is_directory(root, ec) || ec) {
        return std::unexpected(Error{
            "sdk.workflow.runs_unavailable",
            "runs_root is not a directory"
        });
    }

    std::vector<RunSnapshot> runs;
    std::filesystem::directory_iterator it(root, ec), end;
    if (ec) {
        return std::unexpected(Error{
            "sdk.workflow.runs_unavailable",
            "cannot enumerate workflow runs directory"
        });
    }
    for (; it != end; it.increment(ec)) {
        if (ec) {
            return std::unexpected(Error{
                "sdk.workflow.runs_unavailable",
                "error while enumerating workflow runs directory"
            });
        }
        if (!it->is_directory(ec) || ec) {
            ec.clear();
            continue;
        }
        const auto run_id = lubancode::platform::PathToUtf8(it->path().filename());
        if (!detail::IsSafeWorkflowRunId(run_id)) {
            continue;
        }
        const auto manifest_path = it->path() / "manifest.json";
        if (!std::filesystem::exists(manifest_path, ec) || ec) {
            ec.clear();
            continue;
        }
        auto bytes = lubancode::platform::ReadBoundedRegularFile(
            manifest_path, kDefaultMaxRunSnapshotBytes);
        if (!bytes) {
            continue;
        }
        auto parsed = ParseRunSnapshotJson(*bytes);
        if (!parsed) {
            continue;
        }
        if (parsed->run_id.empty()) {
            parsed->run_id = run_id;
        }
        if (workflow_id && parsed->workflow_id != *workflow_id) {
            continue;
        }
        runs.push_back(std::move(*parsed));
    }

    std::sort(runs.begin(), runs.end(), [](const RunSnapshot& a, const RunSnapshot& b) {
        if (a.started_at_ms != b.started_at_ms) {
            return a.started_at_ms > b.started_at_ms;
        }
        return a.run_id < b.run_id;
    });
    if (runs.size() > max_runs) {
        runs.resize(max_runs);
    }
    return runs;
}

Result<RunSnapshot> WorkflowFacade::ReadRunSnapshot(
    const std::string& run_id,
    std::size_t max_bytes) const {
    if (!detail::IsSafeWorkflowRunId(run_id)) {
        return std::unexpected(Error{
            "sdk.workflow.invalid_run_id",
            "run_id contains invalid characters"
        });
    }
    if (max_bytes == 0 || max_bytes > kDefaultMaxRunSnapshotBytes * 4) {
        return std::unexpected(Error{
            "sdk.workflow.invalid_limits",
            "max_bytes is outside allowed snapshot bounds"
        });
    }
    if (runs_root_.empty()) {
        return std::unexpected(Error{
            "sdk.workflow.runs_unavailable",
            "runs_root is not configured"
        });
    }
    const auto manifest_path =
        lubancode::platform::Utf8ToPath(runs_root_) /
        lubancode::platform::Utf8ToPath(run_id) /
        "manifest.json";
    auto bytes = lubancode::platform::ReadBoundedRegularFile(manifest_path, max_bytes);
    if (!bytes) {
        return std::unexpected(Error{
            "sdk.workflow.run_not_found",
            "cannot read run snapshot manifest: " + run_id
        });
    }
    auto parsed = ParseRunSnapshotJson(*bytes);
    if (!parsed) {
        return parsed;
    }
    if (parsed->run_id.empty()) {
        parsed->run_id = run_id;
    }
    return parsed;
}

bool IsValidWorkflowId(const std::string& id) {
    return detail::IsValidBareId(id);
}

bool IsCanonicalPackagedWorkflowId(const std::string& id) {
    const auto colon = id.find(':');
    if (colon == std::string::npos || id.find(':', colon + 1) != std::string::npos) {
        return false;
    }
    return detail::IsValidPackageIdPrefix(id.substr(0, colon)) &&
           detail::IsValidBareId(id.substr(colon + 1));
}

bool IsTerminalRunState(RunState state) noexcept {
    switch (state) {
        case RunState::Succeeded:
        case RunState::Failed:
        case RunState::Cancelled:
        case RunState::BudgetExhausted:
            return true;
        default:
            return false;
    }
}

bool IsTerminalNodeStatus(NodeStatus status) noexcept {
    switch (status) {
        case NodeStatus::Succeeded:
        case NodeStatus::Skipped:
        case NodeStatus::Failed:
        case NodeStatus::Cancelled:
        case NodeStatus::Interrupted:
            return true;
        default:
            return false;
    }
}

bool IsValidRunTransition(RunState from, RunState to) noexcept {
    if (from == to) {
        return false;
    }
    switch (from) {
        case RunState::Created:
            return to == RunState::Validating || to == RunState::Cancelled || to == RunState::Failed;
        case RunState::Validating:
            return to == RunState::Ready || to == RunState::Failed || to == RunState::Cancelled;
        case RunState::Ready:
            return to == RunState::Running || to == RunState::Cancelled || to == RunState::Failed;
        case RunState::Running:
            return to == RunState::WaitingInput || to == RunState::WaitingApproval ||
                   to == RunState::WaitingIo || to == RunState::Paused ||
                   to == RunState::Succeeded || to == RunState::Failed ||
                   to == RunState::Cancelled || to == RunState::BudgetExhausted;
        case RunState::WaitingInput:
        case RunState::WaitingApproval:
        case RunState::WaitingIo:
        case RunState::Paused:
            return to == RunState::Running || to == RunState::Cancelled ||
                   to == RunState::Failed || to == RunState::BudgetExhausted;
        case RunState::Succeeded:
        case RunState::Failed:
        case RunState::Cancelled:
        case RunState::BudgetExhausted:
            return false;
    }
    return false;
}

bool IsValidNodeTransition(NodeStatus from, NodeStatus to) noexcept {
    if (from == to) {
        return false;
    }
    switch (from) {
        case NodeStatus::Pending:
            return to == NodeStatus::Ready || to == NodeStatus::Skipped || to == NodeStatus::Cancelled;
        case NodeStatus::Ready:
            return to == NodeStatus::Running || to == NodeStatus::Skipped || to == NodeStatus::Cancelled;
        case NodeStatus::Running:
            return to == NodeStatus::RetryWait || to == NodeStatus::WaitingInput ||
                   to == NodeStatus::WaitingApproval || to == NodeStatus::WaitingIo ||
                   to == NodeStatus::Succeeded || to == NodeStatus::Skipped ||
                   to == NodeStatus::Failed || to == NodeStatus::Cancelled ||
                   to == NodeStatus::Interrupted;
        case NodeStatus::RetryWait:
            return to == NodeStatus::Ready || to == NodeStatus::Failed ||
                   to == NodeStatus::Cancelled || to == NodeStatus::Interrupted;
        case NodeStatus::WaitingInput:
        case NodeStatus::WaitingApproval:
        case NodeStatus::WaitingIo:
            return to == NodeStatus::Running || to == NodeStatus::Failed ||
                   to == NodeStatus::Cancelled || to == NodeStatus::Interrupted;
        case NodeStatus::Succeeded:
        case NodeStatus::Skipped:
        case NodeStatus::Failed:
        case NodeStatus::Cancelled:
        case NodeStatus::Interrupted:
            return false;
    }
    return false;
}

std::string ToString(WorkflowScope scope) {
    switch (scope) {
        case WorkflowScope::Project: return "project";
        case WorkflowScope::User: return "user";
        case WorkflowScope::Package: return "package";
    }
    return "unknown";
}

std::string ToString(NodeKind kind) {
    switch (kind) {
        case NodeKind::Llm: return "llm";
        case NodeKind::Agent: return "agent";
        case NodeKind::Skill: return "skill";
        case NodeKind::Tool: return "tool";
        case NodeKind::Transform: return "transform";
        case NodeKind::Subflow: return "subflow";
        case NodeKind::Branch: return "branch";
        case NodeKind::Join: return "join";
        case NodeKind::Loop: return "loop";
        case NodeKind::Human: return "human";
        case NodeKind::Unknown: return "unknown";
    }
    return "unknown";
}

std::string ToString(NodeStatus status) {
    switch (status) {
        case NodeStatus::Pending: return "pending";
        case NodeStatus::Ready: return "ready";
        case NodeStatus::Running: return "running";
        case NodeStatus::RetryWait: return "retry_wait";
        case NodeStatus::WaitingInput: return "waiting_input";
        case NodeStatus::WaitingApproval: return "waiting_approval";
        case NodeStatus::WaitingIo: return "waiting_io";
        case NodeStatus::Succeeded: return "succeeded";
        case NodeStatus::Skipped: return "skipped";
        case NodeStatus::Failed: return "failed";
        case NodeStatus::Cancelled: return "cancelled";
        case NodeStatus::Interrupted: return "interrupted";
    }
    return "unknown";
}

std::string ToString(RunState state) {
    switch (state) {
        case RunState::Created: return "created";
        case RunState::Validating: return "validating";
        case RunState::Ready: return "ready";
        case RunState::Running: return "running";
        case RunState::WaitingInput: return "waiting_input";
        case RunState::WaitingApproval: return "waiting_approval";
        case RunState::WaitingIo: return "waiting_io";
        case RunState::Paused: return "paused";
        case RunState::Succeeded: return "succeeded";
        case RunState::Failed: return "failed";
        case RunState::Cancelled: return "cancelled";
        case RunState::BudgetExhausted: return "budget_exhausted";
    }
    return "unknown";
}

std::optional<WorkflowScope> ParseWorkflowScope(const std::string& text) {
    if (text == "project") return WorkflowScope::Project;
    if (text == "user") return WorkflowScope::User;
    if (text == "package") return WorkflowScope::Package;
    return std::nullopt;
}

std::optional<NodeKind> ParseNodeKind(const std::string& text) {
    if (text == "llm") return NodeKind::Llm;
    if (text == "agent") return NodeKind::Agent;
    if (text == "skill") return NodeKind::Skill;
    if (text == "tool") return NodeKind::Tool;
    if (text == "transform") return NodeKind::Transform;
    if (text == "subflow") return NodeKind::Subflow;
    if (text == "branch") return NodeKind::Branch;
    if (text == "join") return NodeKind::Join;
    if (text == "loop") return NodeKind::Loop;
    if (text == "human") return NodeKind::Human;
    if (text == "unknown") return NodeKind::Unknown;
    return std::nullopt;
}

std::optional<NodeStatus> ParseNodeStatus(const std::string& text) {
    if (text == "pending") return NodeStatus::Pending;
    if (text == "ready") return NodeStatus::Ready;
    if (text == "running") return NodeStatus::Running;
    if (text == "retry_wait") return NodeStatus::RetryWait;
    if (text == "waiting_input") return NodeStatus::WaitingInput;
    if (text == "waiting_approval") return NodeStatus::WaitingApproval;
    if (text == "waiting_io") return NodeStatus::WaitingIo;
    if (text == "succeeded") return NodeStatus::Succeeded;
    if (text == "skipped") return NodeStatus::Skipped;
    if (text == "failed") return NodeStatus::Failed;
    if (text == "cancelled") return NodeStatus::Cancelled;
    if (text == "interrupted") return NodeStatus::Interrupted;
    return std::nullopt;
}

std::optional<RunState> ParseRunState(const std::string& text) {
    if (text == "created") return RunState::Created;
    if (text == "validating") return RunState::Validating;
    if (text == "ready") return RunState::Ready;
    if (text == "running") return RunState::Running;
    if (text == "waiting_input") return RunState::WaitingInput;
    if (text == "waiting_approval") return RunState::WaitingApproval;
    if (text == "waiting_io") return RunState::WaitingIo;
    if (text == "paused") return RunState::Paused;
    if (text == "succeeded") return RunState::Succeeded;
    if (text == "failed") return RunState::Failed;
    if (text == "cancelled") return RunState::Cancelled;
    if (text == "budget_exhausted") return RunState::BudgetExhausted;
    return std::nullopt;
}

Result<WorkflowCatalog> LoadCatalogFromJson(const std::string& json_text) {
    if (json_text.size() > kMaxWorkflowCatalogJsonBytes || !detail::SafeUtf8Text(json_text)) {
        return std::unexpected(Error{
            "sdk.workflow.invalid_json",
            "catalog JSON must be valid UTF-8 within size limit"
        });
    }
    const auto parsed = nlohmann::json::parse(json_text, nullptr, false);
    if (parsed.is_discarded()) {
        return std::unexpected(Error{
            "sdk.workflow.invalid_json",
            "failed to parse workflow catalog JSON"
        });
    }

    WorkflowCatalog catalog;
    const nlohmann::json* entries_node = nullptr;
    if (parsed.is_array()) {
        entries_node = &parsed;
    } else if (parsed.is_object()) {
        if (parsed.contains("entries") && parsed.at("entries").is_array()) {
            entries_node = &parsed.at("entries");
        }
        const char* disabled_key = parsed.contains("disabled_aliases")
            ? "disabled_aliases"
            : (parsed.contains("disabledAliases") ? "disabledAliases" : nullptr);
        if (disabled_key && parsed.at(disabled_key).is_object()) {
            for (const auto& [alias, reason] : parsed.at(disabled_key).items()) {
                if (reason.is_string()) {
                    catalog.disabled_aliases.emplace(alias, reason.get<std::string>());
                }
            }
        }
    } else {
        return std::unexpected(Error{
            "sdk.workflow.invalid_json",
            "catalog JSON must be an array or an object with an entries array"
        });
    }

    if (entries_node) {
        for (const auto& entry_json : *entries_node) {
            auto entry = detail::ParseWorkflowDescriptorJson(entry_json);
            if (!entry) {
                return std::unexpected(std::move(entry.error()));
            }
            catalog.entries.push_back(std::move(*entry));
        }
    }
    return catalog;
}

Result<RunSnapshot> ParseRunSnapshotJson(const std::string& json_text) {
    if (json_text.size() > kDefaultMaxRunSnapshotBytes * 4 || !detail::SafeUtf8Text(json_text)) {
        return std::unexpected(Error{
            "sdk.workflow.invalid_snapshot",
            "run snapshot JSON must be valid UTF-8 within size limit"
        });
    }
    const auto parsed = nlohmann::json::parse(json_text, nullptr, false);
    if (!parsed.is_object()) {
        return std::unexpected(Error{
            "sdk.workflow.invalid_snapshot",
            "run snapshot JSON must be an object"
        });
    }

    RunSnapshot snapshot;
    snapshot.run_id = detail::ReadStringField(parsed, "run_id", "runId");
    snapshot.workflow_id = detail::ReadStringField(parsed, "workflow_id", "workflowId");
    snapshot.workflow_version = detail::ReadStringField(parsed, "workflow_version", "workflowVersion");
    snapshot.workflow_sha256 = detail::ReadStringField(parsed, "workflow_sha256", "workflowSha256");
    snapshot.cwd = detail::ReadStringField(parsed, "cwd");
    snapshot.error_message = detail::ReadStringField(parsed, "error_message", "errorMessage");
    snapshot.started_at_ms = detail::ReadInt64Field(parsed, "started_at_ms", "startedAtMs");
    snapshot.updated_at_ms = detail::ReadInt64Field(parsed, "updated_at_ms", "updatedAtMs");
    snapshot.finished_at_ms = detail::ReadInt64Field(parsed, "finished_at_ms", "finishedAtMs");
    if (parsed.contains("last_event_seq") && parsed.at("last_event_seq").is_number_unsigned()) {
        snapshot.last_event_seq = parsed.at("last_event_seq").get<std::uint64_t>();
    } else if (parsed.contains("lastEventSeq") && parsed.at("lastEventSeq").is_number_unsigned()) {
        snapshot.last_event_seq = parsed.at("lastEventSeq").get<std::uint64_t>();
    }

    const auto state_text = detail::ReadStringField(parsed, "state");
    if (!state_text.empty()) {
        auto state = ParseRunState(state_text);
        if (!state) {
            return std::unexpected(Error{
                "sdk.workflow.invalid_state",
                "unknown workflow run state: " + state_text
            });
        }
        snapshot.state = *state;
    }

    if (parsed.contains("nodes") && parsed.at("nodes").is_array()) {
        for (const auto& n : parsed.at("nodes")) {
            if (!n.is_object()) {
                continue;
            }
            NodeRunSnapshot node;
            node.node_id = detail::ReadStringField(n, "node_id", "nodeId");
            node.attempt = static_cast<int>(detail::ReadInt64Field(n, "attempt"));
            node.started_at_ms = detail::ReadInt64Field(n, "started_at_ms", "startedAtMs");
            node.finished_at_ms = detail::ReadInt64Field(n, "finished_at_ms", "finishedAtMs");
            node.error_message = detail::ReadStringField(n, "error_message", "errorMessage");
            node.output_preview = detail::ReadStringField(n, "output_preview", "outputPreview");
            const auto node_state_text = detail::ReadStringField(n, "status", "state");
            if (!node_state_text.empty()) {
                auto status = ParseNodeStatus(node_state_text);
                if (!status) {
                    return std::unexpected(Error{
                        "sdk.workflow.invalid_node_status",
                        "unknown workflow node status: " + node_state_text
                    });
                }
                node.status = *status;
            }
            snapshot.nodes.push_back(std::move(node));
        }
    }

    if (snapshot.workflow_id.empty()) {
        return std::unexpected(Error{
            "sdk.workflow.invalid_snapshot",
            "run snapshot must include workflow_id"
        });
    }
    return snapshot;
}

} // namespace lubancore::workflow::v1
