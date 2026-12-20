import {
  ChevronDown,
  ChevronRight,
  FolderGit2,
  FolderPlus,
  Inbox,
  Loader2,
  Moon,
  PanelLeftClose,
  Pin,
  Plus,
  Search,
  Server,
  Sun,
  Trash2,
  Eye,
  GitBranch,
  Cpu,
} from 'lucide-react';
import type {
  DaemonStatus,
  NodeSummary,
  PendingAssistantApproval,
  PendingPermissionRequest,
  PendingRemoteApproval,
  PendingUserAsk,
  RemoteSessionBinding,
  ThemeMode,
  UnifiedApprovalItem,
  WorkspaceSummary,
} from '../types';
import {
  formatRelativeTime,
  normalizeNodeHealth,
  type WorkspaceGroup,
} from '../lib/state';
import {
  AskUserCard,
  AssistantApprovalCard,
  PermissionCard,
  RemoteApprovalCard,
} from './ApprovalCards';

interface SidebarProps {
  theme: ThemeMode;
  daemonStatus: DaemonStatus;
  transportKind: 'tauri' | 'web';
  inbox: UnifiedApprovalItem[];
  groups: WorkspaceGroup[];
  ungroupedThreads: WorkspaceGroup['threads'];
  nodes: NodeSummary[];
  remoteSessions: RemoteSessionBinding[];
  collapsedWorkspaces: Record<string, boolean>;
  focusedThreadId?: string;
  focusedRemoteKey?: string;
  selectedWorkspaceKey?: string;
  onToggleCollapse: () => void;
  onToggleTheme: () => void;
  onOpenSwitcher: () => void;
  onOpenConnectionModal: () => void;
  onAddProject: () => void;
  onToggleWorkspaceGroup: (workspaceKey: string) => void;
  onNewThreadInWorkspace: (ws: WorkspaceSummary) => void;
  onInspectWorkspace: (ws: WorkspaceSummary) => void;
  onRemoveWorkspace: (ws: WorkspaceSummary) => void;
  onSelectThread: (threadId: string, workspaceKey?: string) => void;
  onSelectNode: (node: NodeSummary) => void;
  onSelectRemoteSession: (rs: RemoteSessionBinding) => void;
  onRespondPermission: (
    item: PendingPermissionRequest,
    decision: 'accept' | 'acceptForSession' | 'decline' | 'cancel',
  ) => void;
  onRespondQuestion: (item: PendingUserAsk, answers: string[], cancelled?: boolean) => void;
  onRespondAssistantApproval: (
    item: PendingAssistantApproval,
    decision: 'accept' | 'decline',
  ) => void;
  onRespondRemoteApproval: (item: PendingRemoteApproval, decision: 'approve' | 'deny') => void;
}

export function Sidebar(props: SidebarProps) {
  const {
    theme,
    daemonStatus,
    transportKind,
    inbox,
    groups,
    ungroupedThreads,
    nodes,
    remoteSessions,
    collapsedWorkspaces,
    focusedThreadId,
    focusedRemoteKey,
    selectedWorkspaceKey,
  } = props;

  const connLabel = daemonStatus.connected
    ? daemonStatus.mode === 'remote'
      ? '远程已连'
      : transportKind === 'tauri'
        ? '本地守护'
        : 'Web 已连'
    : '未连接';

  return (
    <aside className="sidebar" aria-label="项目与会话导航">
      <div className="sidebar-brand">
        <div className="brand-left">
          <div className="brand-mark" aria-hidden="true">L</div>
          <div className="brand-text">
            <span className="brand-name">LubanCode</span>
            <span className="brand-sub">Studio</span>
          </div>
        </div>
        <div className="brand-actions">
          <button
            type="button"
            className="icon-btn"
            onClick={props.onToggleTheme}
            title={theme === 'dark' ? '切换浅色主题' : '切换深色主题'}
            aria-label="切换主题"
          >
            {theme === 'dark' ? <Sun size={15} /> : <Moon size={15} />}
          </button>
          <button
            type="button"
            className="icon-btn"
            onClick={props.onToggleCollapse}
            title="收起侧栏"
            aria-label="收起侧栏"
          >
            <PanelLeftClose size={15} />
          </button>
        </div>
      </div>

      <div className="sidebar-top-controls">
        <button
          type="button"
          className={`conn-pill ${daemonStatus.connected ? 'conn-online' : 'conn-offline'}`}
          onClick={props.onOpenConnectionModal}
          title={daemonStatus.lastError || daemonStatus.url || '管理连接'}
        >
          <span className="status-dot" />
          <span className="conn-label">{connLabel}</span>
          {daemonStatus.port ? (
            <span className="conn-port mono">:{daemonStatus.port}</span>
          ) : null}
        </button>

        <button
          type="button"
          className="switcher-trigger"
          onClick={props.onOpenSwitcher}
          title="快速切换 (⌘K / Ctrl+K)"
        >
          <Search size={13} />
          <span>快速切换…</span>
          <kbd className="kbd">⌘K</kbd>
        </button>
      </div>

      <div className="sidebar-scroll">
        {/* Global Attention Inbox */}
        <section className="sb-section">
          <div className="sb-section-head">
            <span className="sb-section-title">
              <Inbox size={13} />
              <span>收件箱</span>
            </span>
            {inbox.length > 0 && (
              <span className="badge badge-amber mono">{inbox.length}</span>
            )}
          </div>
          {inbox.length === 0 ? (
            <div className="sb-empty">暂无待处理审批或提问</div>
          ) : (
            <div className="inbox-list">
              {inbox.map((item) => {
                if (item.source === 'local_permission') {
                  return (
                    <PermissionCard
                      key={`lp-${item.requestId}`}
                      item={item}
                      compact
                      onRespond={props.onRespondPermission}
                      onJump={
                        item.threadId
                          ? () => props.onSelectThread(item.threadId)
                          : undefined
                      }
                    />
                  );
                }
                if (item.source === 'local_ask') {
                  return (
                    <AskUserCard
                      key={`la-${item.requestId}`}
                      item={item}
                      compact
                      onRespond={props.onRespondQuestion}
                      onJump={
                        item.threadId
                          ? () => props.onSelectThread(item.threadId)
                          : undefined
                      }
                    />
                  );
                }
                if (item.source === 'assistant_approval') {
                  return (
                    <AssistantApprovalCard
                      key={`aa-${item.requestId}`}
                      item={item}
                      compact
                      onRespond={props.onRespondAssistantApproval}
                    />
                  );
                }
                return (
                  <RemoteApprovalCard
                    key={`ra-${item.nodeId}-${item.requestId}`}
                    item={item}
                    compact
                    onRespond={props.onRespondRemoteApproval}
                    onJump={() => {
                      const match = remoteSessions.find(
                        (s) =>
                          s.nodeId === item.nodeId &&
                          s.sessionId === item.material.sessionId,
                      );
                      props.onSelectRemoteSession(
                        match ?? {
                          nodeId: item.nodeId,
                          sessionId: item.material.sessionId,
                          projectId: 'default',
                          resultSyncMode: 'preview',
                        },
                      );
                    }}
                  />
                );
              })}
            </div>
          )}
        </section>

        {/* Projects / Workspaces Tree */}
        <section className="sb-section">
          <div className="sb-section-head">
            <span className="sb-section-title">
              <FolderGit2 size={13} />
              <span>项目</span>
            </span>
            <button
              type="button"
              className="sb-head-btn"
              onClick={props.onAddProject}
              title="添加项目目录"
            >
              <FolderPlus size={13} />
              <span>添加</span>
            </button>
          </div>

          {groups.length === 0 && ungroupedThreads.length === 0 ? (
            <div className="sb-empty-card">
              <p>还没有项目，点击上方“添加项目”打开本地仓库。</p>
              <button
                type="button"
                className="btn btn-sm btn-secondary"
                onClick={props.onAddProject}
              >
                <FolderPlus size={13} />
                <span>添加项目</span>
              </button>
            </div>
          ) : (
            <div className="workspace-tree">
              {groups.map(({ workspace: ws, threads, runningCount, pendingCount }) => {
                const collapsed = Boolean(collapsedWorkspaces[ws.workspaceKey]);
                const isSelected = selectedWorkspaceKey === ws.workspaceKey;
                return (
                  <div
                    key={ws.workspaceKey}
                    className={`ws-group ${isSelected ? 'ws-selected' : ''}`}
                  >
                    <div className="ws-row">
                      <button
                        type="button"
                        className="ws-toggle"
                        onClick={() => props.onToggleWorkspaceGroup(ws.workspaceKey)}
                        title={ws.rootPath}
                      >
                        {collapsed ? <ChevronRight size={13} /> : <ChevronDown size={13} />}
                        <span className="ws-name">{ws.displayName || ws.rootPath}</span>
                        {ws.pinned && <Pin size={10} className="ws-pin text-muted" />}
                      </button>

                      <div className="ws-indicators">
                        {pendingCount > 0 && (
                          <span className="dot-amber" title={`${pendingCount} 项待审批`} />
                        )}
                        {runningCount > 0 && <Loader2 size={11} className="spin text-accent" />}
                        {ws.branch && (
                          <span className="branch-pill mono">
                            <GitBranch size={10} />
                            {ws.branch}
                          </span>
                        )}
                        {(ws.dirtyCount ?? 0) > 0 && (
                          <span className="dirty-count mono" title="未提交变更">
                            {ws.dirtyCount}
                          </span>
                        )}
                      </div>

                      <div className="ws-hover-actions">
                        <button
                          type="button"
                          className="icon-btn-xs"
                          title="在此项目新建会话"
                          onClick={(e) => {
                            e.stopPropagation();
                            props.onNewThreadInWorkspace(ws);
                          }}
                        >
                          <Plus size={12} />
                        </button>
                        <button
                          type="button"
                          className="icon-btn-xs"
                          title="查看项目变更"
                          onClick={(e) => {
                            e.stopPropagation();
                            props.onInspectWorkspace(ws);
                          }}
                        >
                          <Eye size={12} />
                        </button>
                        <button
                          type="button"
                          className="icon-btn-xs"
                          title="移除项目"
                          onClick={(e) => {
                            e.stopPropagation();
                            props.onRemoveWorkspace(ws);
                          }}
                        >
                          <Trash2 size={12} />
                        </button>
                      </div>
                    </div>

                    {!collapsed && (
                      <div className="ws-threads">
                        {threads.length === 0 ? (
                          <button
                            type="button"
                            className="thread-empty-new"
                            onClick={() => props.onNewThreadInWorkspace(ws)}
                          >
                            <Plus size={11} />
                            <span>新建会话</span>
                          </button>
                        ) : (
                          threads.map((t) => {
                            const active = focusedThreadId === t.threadId;
                            const label =
                              t.title || t.firstUserText || t.threadId.slice(0, 14);
                            return (
                              <button
                                key={t.threadId}
                                type="button"
                                className={`thread-row ${active ? 'thread-active' : ''}`}
                                onClick={() =>
                                  props.onSelectThread(t.threadId, ws.workspaceKey)
                                }
                                title={`${label}\n${t.threadId}`}
                              >
                                <span className="thread-status-icon">
                                  {t.turnRunning ? (
                                    <Loader2 size={12} className="spin text-accent" />
                                  ) : (t.pendingApprovals ?? 0) > 0 ? (
                                    <span className="dot-amber" />
                                  ) : t.active ? (
                                    <span className="dot-emerald" />
                                  ) : (
                                    <span className="dot-muted" />
                                  )}
                                </span>
                                <span className="thread-title">{label}</span>
                                <span className="thread-time">
                                  {formatRelativeTime(
                                    t.updatedAtMs ?? t.updatedAt ?? t.createdAtMs ?? t.createdAt,
                                  )}
                                </span>
                              </button>
                            );
                          })
                        )}
                      </div>
                    )}
                  </div>
                );
              })}

              {ungroupedThreads.length > 0 && (
                <div className="ws-group">
                  <div className="ws-row ws-row-static">
                    <span className="ws-name text-muted">其他会话</span>
                    <span className="badge badge-muted mono">{ungroupedThreads.length}</span>
                  </div>
                  <div className="ws-threads">
                    {ungroupedThreads.map((t) => {
                      const active = focusedThreadId === t.threadId;
                      const label = t.title || t.firstUserText || t.threadId.slice(0, 14);
                      return (
                        <button
                          key={t.threadId}
                          type="button"
                          className={`thread-row ${active ? 'thread-active' : ''}`}
                          onClick={() => props.onSelectThread(t.threadId)}
                        >
                          <span className="thread-status-icon">
                            {t.turnRunning ? (
                              <Loader2 size={12} className="spin text-accent" />
                            ) : t.active ? (
                              <span className="dot-emerald" />
                            ) : (
                              <span className="dot-muted" />
                            )}
                          </span>
                          <span className="thread-title">{label}</span>
                          <span className="thread-time">
                            {formatRelativeTime(
                              t.updatedAtMs ?? t.updatedAt ?? t.createdAtMs ?? t.createdAt,
                            )}
                          </span>
                        </button>
                      );
                    })}
                  </div>
                </div>
              )}
            </div>
          )}
        </section>

        {/* Execution Nodes */}
        <section className="sb-section">
          <div className="sb-section-head">
            <span className="sb-section-title">
              <Server size={13} />
              <span>节点</span>
            </span>
            <span className="badge badge-muted mono">{nodes.length + 1}</span>
          </div>

          <div className="node-list">
            <div className="node-row node-local">
              <span
                className={`health-dot ${daemonStatus.connected ? 'health-healthy' : 'health-offline'}`}
              />
              <Cpu size={12} className="text-muted" />
              <span className="node-name">Local 本机</span>
              <span className="node-state-label">
                {daemonStatus.connected ? '在线' : '离线'}
              </span>
            </div>

            {nodes.map((node) => {
              const health = normalizeNodeHealth(node);
              const sessions = remoteSessions.filter((s) => s.nodeId === node.nodeId);
              return (
                <div key={node.nodeId} className="node-group">
                  <button
                    type="button"
                    className="node-row"
                    onClick={() => props.onSelectNode(node)}
                    title={`${node.nodeId} · ${node.state}`}
                  >
                    <span className={`health-dot health-${health.kind}`} />
                    <span className="node-name">{node.label || node.nodeId}</span>
                    {node.activeWorkers ? (
                      <span className="badge badge-muted mono">
                        {node.activeWorkers}/{node.workerConcurrencyLimit ?? '?'}
                      </span>
                    ) : null}
                    <span className="node-state-label">{health.label}</span>
                  </button>
                  {sessions.map((rs) => {
                    const key = `${rs.nodeId}::${rs.sessionId}`;
                    return (
                      <button
                        key={key}
                        type="button"
                        className={`thread-row thread-remote ${focusedRemoteKey === key ? 'thread-active' : ''}`}
                        onClick={() => props.onSelectRemoteSession(rs)}
                      >
                        <span className="dot-purple" />
                        <span className="thread-title mono">{rs.sessionId}</span>
                        {rs.resultSyncMode === 'full' && (
                          <span className="badge badge-info">Full</span>
                        )}
                      </button>
                    );
                  })}
                </div>
              );
            })}
          </div>
        </section>
      </div>
    </aside>
  );
}
