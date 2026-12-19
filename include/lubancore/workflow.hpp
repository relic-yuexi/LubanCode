#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <lubancore/api.hpp>

// Experimental C++23 public workflow facade mirroring LubanCode's workflow
// catalog, validation, state-machine, and run-snapshot contracts without
// exposing internal workflow headers.
namespace lubancore::workflow::v1 {

inline constexpr std::size_t kDefaultMaxRuns = 256;
inline constexpr std::size_t kDefaultMaxRunSnapshotBytes = 4u * 1024u * 1024u;
inline constexpr std::size_t kMaxWorkflowCatalogJsonBytes = 8u * 1024u * 1024u;

enum class WorkflowScope {
    Project,
    User,
    Package
};

enum class NodeKind {
    Llm,
    Agent,
    Skill,
    Tool,
    Transform,
    Subflow,
    Branch,
    Join,
    Loop,
    Human,
    Unknown
};

enum class NodeStatus {
    Pending,
    Ready,
    Running,
    RetryWait,
    WaitingInput,
    WaitingApproval,
    WaitingIo,
    Succeeded,
    Skipped,
    Failed,
    Cancelled,
    Interrupted
};

enum class RunState {
    Created,
    Validating,
    Ready,
    Running,
    WaitingInput,
    WaitingApproval,
    WaitingIo,
    Paused,
    Succeeded,
    Failed,
    Cancelled,
    BudgetExhausted
};

struct ValidationIssue {
    std::string code;
    std::string path;
    std::string message;
};

struct ValidationReport {
    std::vector<ValidationIssue> issues;

    bool ok() const noexcept { return issues.empty(); }
    std::string first_code() const { return issues.empty() ? std::string{} : issues.front().code; }
};

struct NodeDescriptor {
    std::string id;
    NodeKind kind = NodeKind::Unknown;
    std::string description;
    std::string target; // Tool/skill/agent/transform/subflow identifier when applicable.
    std::vector<std::string> depends_on;
    int max_retries = 0;
    int max_iterations = 0; // Required > 0 for Loop nodes.
    int timeout_seconds = 0;
};

struct WorkflowDescriptor {
    std::string id;
    std::string version;
    std::string name;
    std::string description;
    WorkflowScope scope = WorkflowScope::Project;
    std::string package_id;
    std::string content_sha256;
    std::vector<NodeDescriptor> nodes;
    std::vector<std::string> aliases;
    bool broken = false;
    std::vector<ValidationIssue> issues;
};

struct CapabilitySet {
    std::vector<std::string> tools;
    std::vector<std::string> skills;
    std::vector<std::string> transforms;
    std::vector<std::string> workflows;
    std::vector<std::string> agent_roles;
    std::vector<std::string> agent_names;
};

struct NodeRunSnapshot {
    std::string node_id;
    NodeStatus status = NodeStatus::Pending;
    int attempt = 0;
    std::int64_t started_at_ms = 0;
    std::int64_t finished_at_ms = 0;
    std::string error_message;
    std::string output_preview;
};

struct RunSnapshot {
    std::string run_id;
    std::string workflow_id;
    std::string workflow_version;
    std::string workflow_sha256;
    RunState state = RunState::Created;
    std::string cwd;
    std::int64_t started_at_ms = 0;
    std::int64_t updated_at_ms = 0;
    std::int64_t finished_at_ms = 0;
    std::vector<NodeRunSnapshot> nodes;
    std::uint64_t last_event_seq = 0;
    std::string error_message;
};

struct WorkflowCatalog {
    std::vector<WorkflowDescriptor> entries;
    std::map<std::string, std::string> disabled_aliases;

    LUBANCORE_API const WorkflowDescriptor* Find(const std::string& id) const;
    LUBANCORE_API const WorkflowDescriptor* FindByAlias(const std::string& alias) const;
};

class LUBANCORE_API WorkflowFacade {
public:
    explicit WorkflowFacade(WorkflowCatalog catalog = {}, std::string runs_root = {});

    const WorkflowCatalog& catalog() const noexcept { return catalog_; }

    ValidationReport Validate(
        const WorkflowDescriptor& descriptor,
        const std::optional<CapabilitySet>& capabilities = std::nullopt) const;

    Result<WorkflowDescriptor> Describe(const std::string& workflow_id) const;

    Result<std::vector<RunSnapshot>> ListRuns(
        const std::optional<std::string>& workflow_id = std::nullopt,
        std::size_t max_runs = kDefaultMaxRuns) const;

    Result<RunSnapshot> ReadRunSnapshot(
        const std::string& run_id,
        std::size_t max_bytes = kDefaultMaxRunSnapshotBytes) const;

private:
    WorkflowCatalog catalog_;
    std::string runs_root_;
};

LUBANCORE_API bool IsValidWorkflowId(const std::string& id);
LUBANCORE_API bool IsCanonicalPackagedWorkflowId(const std::string& id);
LUBANCORE_API bool IsValidRunTransition(RunState from, RunState to) noexcept;
LUBANCORE_API bool IsValidNodeTransition(NodeStatus from, NodeStatus to) noexcept;
LUBANCORE_API bool IsTerminalRunState(RunState state) noexcept;
LUBANCORE_API bool IsTerminalNodeStatus(NodeStatus status) noexcept;
LUBANCORE_API std::string ToString(WorkflowScope scope);
LUBANCORE_API std::string ToString(NodeKind kind);
LUBANCORE_API std::string ToString(NodeStatus status);
LUBANCORE_API std::string ToString(RunState state);
LUBANCORE_API std::optional<WorkflowScope> ParseWorkflowScope(const std::string& text);
LUBANCORE_API std::optional<NodeKind> ParseNodeKind(const std::string& text);
LUBANCORE_API std::optional<NodeStatus> ParseNodeStatus(const std::string& text);
LUBANCORE_API std::optional<RunState> ParseRunState(const std::string& text);
LUBANCORE_API Result<WorkflowCatalog> LoadCatalogFromJson(const std::string& json_text);
LUBANCORE_API Result<RunSnapshot> ParseRunSnapshotJson(const std::string& json_text);

} // namespace lubancore::workflow::v1
