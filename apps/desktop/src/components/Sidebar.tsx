import { useState } from 'react';
import {
  ArrowDownToLine,
  Check,
  ChevronDown,
  ChevronRight,
  Code2,
  Cpu,
  Eye,
  FolderPlus,
  Heart,
  Inbox,
  Loader2,
  Moon,
  PanelLeftClose,
  Pencil,
  Pin,
  Plus,
  Search,
  Server,
  Settings2,
  SquarePen,
  Sun,
  Trash2,
  X,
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
  ThreadSummary,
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
  connecting?: boolean;
  transportKind: 'tauri' | 'web';
  companionUnread?: boolean;
  hasUpdateAvailable?: boolean;
  inbox: UnifiedApprovalItem[];
  groups: WorkspaceGroup[];
  ungroupedThreads: WorkspaceGroup['threads'];
  nodes: NodeSummary[];
  remoteSessions: RemoteSessionBinding[];
  collapsedWorkspaces: Record<string, boolean>;
  focusedThreadId?: string;
  focusedRemoteKey?: string;
  selectedWorkspaceKey?: string;
  onSwitchToCompanion?: () => void;
  onToggleCollapse: () => void;
  onToggleTheme: () => void;
  onOpenSwitcher: () => void;
  onOpenConnectionModal: () => void;
  onOpenSettings: () => void;
  onOpenUpdateModal: () => void;
  onNewChat: () => void;
  onAddProject: () => void;
  onToggleWorkspaceGroup: (workspaceKey: string) => void;
  onNewThreadInWorkspace: (ws: WorkspaceSummary) => void;
  onInspectWorkspace: (ws: WorkspaceSummary) => void;
  onRenameWorkspace: (ws: WorkspaceSummary, displayName: string) => Promise<void>;
  onRemoveWorkspace: (ws: WorkspaceSummary) => void;
  onDeleteThread: (thread: ThreadSummary) => Promise<void>;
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
    connecting,
    transportKind,
    hasUpdateAvailable,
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

  const [renamingKey, setRenamingKey] = useState<string | null>(null);
  const [renameDraft, setRenameDraft] = useState('');
  const [renameBusy, setRenameBusy] = useState(false);
  const [confirmDeleteThreadId, setConfirmDeleteThreadId] = useState<string | null>(null);
  const [deletingThreadId, setDeletingThreadId] = useState<string | null>(null);
  const [sidebarFilter, setSidebarFilter] = useState('');

  const normalizedFilter = sidebarFilter.trim().toLowerCase();
  const visibleGroups = normalizedFilter
    ? groups
        .map((g) => {
          const wsMatch =
            (g.workspace.displayName || '').toLowerCase().includes(normalizedFilter) ||
            (g.workspace.rootPath || '').toLowerCase().includes(normalizedFilter);
          if (wsMatch) return g;
          const matchedThreads = g.threads.filter((t) => {
            const label = (t.title || t.firstUserText || t.threadId || '').toLowerCase();
            return label.includes(normalizedFilter);
          });
          if (matchedThreads.length === 0) return null;
          return { ...g, threads: matchedThreads };
        })
        .filter((g): g is WorkspaceGroup => g !== null)
    : groups;
  const visibleUngrouped = normalizedFilter
    ? ungroupedThreads.filter((t) => {
        const label = (t.title || t.firstUserText || t.threadId || '').toLowerCase();
        return label.includes(normalizedFilter);
      })
    : ungroupedThreads;

  const beginRename = (ws: WorkspaceSummary) => {
    setRenamingKey(ws.workspaceKey);
    setRenameDraft(ws.displayName || '');
  };

  const cancelRename = () => {
    setRenamingKey(null);
    setRenameDraft('');
  };

  const commitRename = async (ws: WorkspaceSummary) => {
    if (renameBusy) return;
    setRenameBusy(true);
    try {
      await props.onRenameWorkspace(ws, renameDraft.trim());
      setRenamingKey(null);
      setRenameDraft('');
    } finally {
      setRenameBusy(false);
    }
  };

  const confirmDeleteThread = async (thread: ThreadSummary) => {
    if (deletingThreadId) return;
    setDeletingThreadId(thread.threadId);
    try {
      await props.onDeleteThread(thread);
      setConfirmDeleteThreadId(null);
    } finally {
      setDeletingThreadId(null);
    }
  };

  const connLabel = connecting
    ? '正在连接…'
    : daemonStatus.connected
      ? daemonStatus.mode === 'remote'
        ? '远程已连接'
        : transportKind === 'tauri'
          ? '本地已连接'
          : '已连接'
      : '未连接';

  return (
    <aside className="sidebar" aria-label="对话与项目导航">
      <div className="sidebar-top-bar">
        <button
          type="button"
          className="icon-btn"
          onClick={props.onToggleCollapse}
          title="收起侧栏"
          aria-label="收起侧栏"
        >
          <PanelLeftClose size={17} />
        </button>

        <div className="sidebar-top-actions">
          <button
            type="button"
            className="icon-btn"
            onClick={props.onOpenSwitcher}
            title="搜索与快速切换 (⌘K / Ctrl+K)"
            aria-label="快速切换"
          >
            <Search size={16} />
          </button>
          <button
            type="button"
            className="icon-btn"
            onClick={props.onNewChat}
            title="新建对话"
            aria-label="新建对话"
          >
            <SquarePen size={16} />
          </button>
        </div>
      </div>

      <div className="sidebar-scroll">
        <div className="sidebar-primary-nav">
          {props.onSwitchToCompanion && (
            <div className="mode-switch mode-switch-full" role="group" aria-label="工作模式切换">
              <button
                type="button"
                className="mode-switch-btn active"
                aria-current="page"
              >
                <Code2 size={13} />
                <span>开发</span>
              </button>
              <button
                type="button"
                className="mode-switch-btn"
                onClick={props.onSwitchToCompanion}
              >
                <Heart size={13} />
                <span>伴侣</span>
                {props.companionUnread && <span className="mode-unread-dot" aria-label="有新问候" />}
              </button>
            </div>
          )}
          <button
            type="button"
            className="sidebar-new-chat-btn"
            onClick={props.onNewChat}
          >
            <SquarePen size={15} />
            <span>新建对话</span>
          </button>
        </div>

        {/* Show approval inbox only when items need attention */}
        {inbox.length > 0 && (
          <section className="sb-section">
            <div className="sb-section-head">
              <span className="sb-section-title">
                <Inbox size={12} />
                <span>待处理</span>
              </span>
              <span className="badge badge-amber mono">{inbox.length}</span>
            </div>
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
          </section>
        )}

        {/* Projects & Conversations */}
        <section className="sb-section">
          <div className="sb-section-head">
            <span className="sb-section-title">项目</span>
            <button
              type="button"
              className="sb-head-btn"
              onClick={props.onAddProject}
              title="添加项目目录"
            >
              <Plus size={13} />
            </button>
          </div>

          {(groups.length > 0 || ungroupedThreads.length > 0) && (
            <div className="sidebar-filter-box">
              <Search size={12} className="text-muted shrink-0" />
              <input
                type="text"
                className="sidebar-filter-input"
                value={sidebarFilter}
                onChange={(e) => setSidebarFilter(e.target.value)}
                onKeyDown={(e) => {
                  if (e.key === 'Escape' && sidebarFilter) {
                    e.preventDefault();
                    setSidebarFilter('');
                  }
                }}
                placeholder="筛选项目或对话…"
                aria-label="筛选项目或对话"
              />
              {sidebarFilter && (
                <button
                  type="button"
                  className="icon-btn-xs"
                  onClick={() => setSidebarFilter('')}
                  title="清空筛选"
                  aria-label="清空筛选"
                >
                  <X size={11} />
                </button>
              )}
            </div>
          )}

          {groups.length === 0 && ungroupedThreads.length === 0 ? (
            <button
              type="button"
              className="sidebar-ghost-row"
              onClick={props.onAddProject}
            >
              <FolderPlus size={14} />
              <span>添加项目</span>
            </button>
          ) : visibleGroups.length === 0 && visibleUngrouped.length === 0 ? (
            <div className="sidebar-filter-empty text-muted">没有匹配的项目或对话</div>
          ) : (
            <div className="workspace-tree">
              {visibleGroups.map(({ workspace: ws, threads, runningCount, pendingCount }) => {
                const collapsed = normalizedFilter
                  ? false
                  : Boolean(collapsedWorkspaces[ws.workspaceKey]);
                const isSelected = selectedWorkspaceKey === ws.workspaceKey;
                return (
                  <div
                    key={ws.workspaceKey}
                    className={`ws-group ${isSelected ? 'ws-selected' : ''}`}
                  >
                    <div className="ws-row">
                      {renamingKey === ws.workspaceKey ? (
                        <form
                          className="ws-rename-form"
                          onSubmit={(e) => {
                            e.preventDefault();
                            void commitRename(ws);
                          }}
                        >
                          <input
                            type="text"
                            className="ws-rename-input"
                            value={renameDraft}
                            onChange={(e) => setRenameDraft(e.target.value)}
                            onKeyDown={(e) => {
                              if (e.key === 'Escape') {
                                e.preventDefault();
                                cancelRename();
                              }
                            }}
                            placeholder="留空恢复目录名"
                            aria-label="项目显示名称"
                            autoFocus
                            disabled={renameBusy}
                          />
                          <button
                            type="submit"
                            className="icon-btn-xs"
                            title="保存显示名称"
                            aria-label="保存显示名称"
                            disabled={renameBusy}
                          >
                            <Check size={12} />
                          </button>
                          <button
                            type="button"
                            className="icon-btn-xs"
                            title="取消"
                            aria-label="取消"
                            onClick={cancelRename}
                            disabled={renameBusy}
                          >
                            <X size={12} />
                          </button>
                        </form>
                      ) : (
                        <>
                          <button
                            type="button"
                            className="ws-toggle"
                            onClick={() => props.onToggleWorkspaceGroup(ws.workspaceKey)}
                            onDoubleClick={(e) => {
                              e.stopPropagation();
                              beginRename(ws);
                            }}
                            title={`${ws.rootPath}\n（双击可重命名显示名）`}
                          >
                            {collapsed ? <ChevronRight size={13} /> : <ChevronDown size={13} />}
                            <span className="ws-name">{ws.displayName || ws.rootPath}</span>
                            {ws.pinned && <Pin size={10} className="ws-pin text-muted" />}
                          </button>

                          <div className="ws-indicators">
                            {pendingCount > 0 && (
                              <span className="dot-amber" title={`${pendingCount} 项待审批`} />
                            )}
                            {runningCount > 0 && <Loader2 size={11} className="spin text-muted" />}
                          </div>

                          <div className="ws-hover-actions">
                            <button
                              type="button"
                              className="icon-btn-xs"
                              title="重命名项目（仅改显示名，不动磁盘目录）"
                              aria-label="重命名项目"
                              onClick={(e) => {
                                e.stopPropagation();
                                beginRename(ws);
                              }}
                            >
                              <Pencil size={11} />
                            </button>
                            <button
                              type="button"
                              className="icon-btn-xs"
                              title="在此项目新建对话"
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
                              title="查看变更"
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
                        </>
                      )}
                    </div>

                    {!collapsed && (
                      <div className="ws-threads">
                        {threads.map((t) => {
                          const active = focusedThreadId === t.threadId;
                          const label =
                            t.title || t.firstUserText || t.threadId.slice(0, 14);
                          const relTime = formatRelativeTime(
                            t.updatedAtMs ?? t.updatedAt ?? t.createdAtMs ?? t.createdAt,
                          );
                          const isConfirming = confirmDeleteThreadId === t.threadId;
                          const isDeleting = deletingThreadId === t.threadId;
                          return (
                            <div
                              key={t.threadId}
                              className={`thread-item ${active ? 'thread-active' : ''} ${isConfirming ? 'thread-confirming' : ''}`}
                            >
                              {isConfirming ? (
                                <div className="thread-delete-confirm">
                                  <span className="thread-delete-label">删除此对话？</span>
                                  <button
                                    type="button"
                                    className="btn btn-xs btn-danger"
                                    disabled={isDeleting}
                                    onClick={(e) => {
                                      e.stopPropagation();
                                      void confirmDeleteThread(t);
                                    }}
                                    aria-label="确认删除对话"
                                  >
                                    {isDeleting ? (
                                      <Loader2 size={11} className="spin" />
                                    ) : (
                                      <Check size={11} />
                                    )}
                                    <span>删除</span>
                                  </button>
                                  <button
                                    type="button"
                                    className="icon-btn-xs"
                                    disabled={isDeleting}
                                    onClick={(e) => {
                                      e.stopPropagation();
                                      setConfirmDeleteThreadId(null);
                                    }}
                                    title="取消删除"
                                    aria-label="取消删除"
                                  >
                                    <X size={11} />
                                  </button>
                                </div>
                              ) : (
                                <>
                                  <button
                                    type="button"
                                    className="thread-row"
                                    onClick={() =>
                                      props.onSelectThread(t.threadId, ws.workspaceKey)
                                    }
                                    title={relTime ? `${label} · ${relTime}` : label}
                                  >
                                    {(t.turnRunning || (t.pendingApprovals ?? 0) > 0) && (
                                      <span className="thread-status-icon">
                                        {t.turnRunning ? (
                                          <Loader2 size={11} className="spin text-muted" />
                                        ) : (
                                          <span className="dot-amber" />
                                        )}
                                      </span>
                                    )}
                                    <span className="thread-title">{label}</span>
                                    {t.externalActive && (
                                      <span className="thread-cli-badge mono" title="正在 CLI 终端中打开">
                                        CLI
                                      </span>
                                    )}
                                  </button>
                                  <div className="thread-hover-actions">
                                    <button
                                      type="button"
                                      className="icon-btn-xs"
                                      title="删除对话"
                                      aria-label={`删除对话 ${label}`}
                                      onClick={(e) => {
                                        e.stopPropagation();
                                        setConfirmDeleteThreadId(t.threadId);
                                      }}
                                    >
                                      <Trash2 size={11} />
                                    </button>
                                  </div>
                                </>
                              )}
                            </div>
                          );
                        })}
                      </div>
                    )}
                  </div>
                );
              })}

              {visibleUngrouped.length > 0 && (
                <div className="ws-group">
                  {visibleGroups.length > 0 && (
                    <div className="ws-row ws-row-static">
                      <span className="sb-section-title">对话</span>
                    </div>
                  )}
                  <div className="ws-threads ws-threads-flat">
                    {visibleUngrouped.map((t) => {
                      const active = focusedThreadId === t.threadId;
                      const label = t.title || t.firstUserText || t.threadId.slice(0, 14);
                      const relTime = formatRelativeTime(
                        t.updatedAtMs ?? t.updatedAt ?? t.createdAtMs ?? t.createdAt,
                      );
                      const isConfirming = confirmDeleteThreadId === t.threadId;
                      const isDeleting = deletingThreadId === t.threadId;
                      return (
                        <div
                          key={t.threadId}
                          className={`thread-item ${active ? 'thread-active' : ''} ${isConfirming ? 'thread-confirming' : ''}`}
                        >
                          {isConfirming ? (
                            <div className="thread-delete-confirm">
                              <span className="thread-delete-label">删除此对话？</span>
                              <button
                                type="button"
                                className="btn btn-xs btn-danger"
                                disabled={isDeleting}
                                onClick={(e) => {
                                  e.stopPropagation();
                                  void confirmDeleteThread(t);
                                }}
                                aria-label="确认删除对话"
                              >
                                {isDeleting ? (
                                  <Loader2 size={11} className="spin" />
                                ) : (
                                  <Check size={11} />
                                )}
                                <span>删除</span>
                              </button>
                              <button
                                type="button"
                                className="icon-btn-xs"
                                disabled={isDeleting}
                                onClick={(e) => {
                                  e.stopPropagation();
                                  setConfirmDeleteThreadId(null);
                                }}
                                title="取消删除"
                                aria-label="取消删除"
                              >
                                <X size={11} />
                              </button>
                            </div>
                          ) : (
                            <>
                              <button
                                type="button"
                                className="thread-row"
                                onClick={() => props.onSelectThread(t.threadId)}
                                title={relTime ? `${label} · ${relTime}` : label}
                              >
                                {t.turnRunning && (
                                  <span className="thread-status-icon">
                                    <Loader2 size={11} className="spin text-muted" />
                                  </span>
                                )}
                                <span className="thread-title">{label}</span>
                                {t.externalActive && (
                                  <span className="thread-cli-badge mono" title="正在 CLI 终端中打开">
                                    CLI
                                  </span>
                                )}
                              </button>
                              <div className="thread-hover-actions">
                                <button
                                  type="button"
                                  className="icon-btn-xs"
                                  title="删除对话"
                                  aria-label={`删除对话 ${label}`}
                                  onClick={(e) => {
                                    e.stopPropagation();
                                    setConfirmDeleteThreadId(t.threadId);
                                  }}
                                >
                                  <Trash2 size={11} />
                                </button>
                              </div>
                            </>
                          )}
                        </div>
                      );
                    })}
                  </div>
                </div>
              )}
            </div>
          )}
        </section>

        {/* Hide remote nodes section unless remote nodes exist */}
        {nodes.length > 0 && (
          <section className="sb-section">
            <div className="sb-section-head">
              <span className="sb-section-title">
                <Server size={12} />
                <span>远端节点</span>
              </span>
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
                          <span className="dot-muted" />
                          <span className="thread-title mono">{rs.sessionId}</span>
                          {rs.resultSyncMode === 'full' && (
                            <span className="badge badge-muted">Full</span>
                          )}
                        </button>
                      );
                    })}
                  </div>
                );
              })}
            </div>
          </section>
        )}
      </div>

      <footer className="sidebar-footer">
        <button
          type="button"
          className="sidebar-conn-btn"
          onClick={props.onOpenConnectionModal}
          title={daemonStatus.lastError || daemonStatus.binaryPath || daemonStatus.url || '连接设置'}
        >
          <span
            className={`status-dot ${
              connecting
                ? 'status-dot-busy'
                : daemonStatus.connected
                  ? 'status-dot-online'
                  : 'status-dot-offline'
            }`}
          />
          <span className="conn-label">{connLabel}</span>
        </button>

        <div className="sidebar-footer-actions">
          <button
            type="button"
            className="icon-btn update-trigger-btn"
            onClick={props.onOpenUpdateModal}
            title={hasUpdateAvailable ? '发现 Studio 或 CLI 新版本，点击查看' : '检查 Studio 与 CLI 更新'}
            aria-label="检查更新"
          >
            <ArrowDownToLine size={15} />
            {hasUpdateAvailable && <span className="update-dot" aria-hidden="true" />}
          </button>
          <button
            type="button"
            className="icon-btn"
            onClick={props.onOpenSettings}
            title="设置"
            aria-label="设置"
          >
            <Settings2 size={15} />
          </button>
          <button
            type="button"
            className="icon-btn"
            onClick={props.onToggleTheme}
            title={theme === 'dark' ? '切换浅色外观' : '切换深色外观'}
            aria-label="切换主题"
          >
            {theme === 'dark' ? <Sun size={15} /> : <Moon size={15} />}
          </button>
        </div>
      </footer>
    </aside>
  );
}
