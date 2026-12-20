import React, { useEffect, useRef, useState } from 'react';
import {
  AlertTriangle,
  ChevronDown,
  ChevronRight,
  Code2,
  Columns2,
  ExternalLink,
  FolderOpen,
  FolderGit2,
  Loader2,
  PanelLeftOpen,
  PanelRightClose,
  PanelRightOpen,
  Plus,
  Send,
  Server,
  Sparkles,
  Square,
  SquareSplitHorizontal,
  Terminal,
  X,
} from 'lucide-react';
import type {
  ExternalTarget,
  NodeSummary,
  PaneId,
  PaneSelection,
  PendingPermissionRequest,
  PendingRemoteApproval,
  PendingUserAsk,
  RemoteStreamState,
  SplitMode,
  StreamItem,
  ThreadRuntimeData,
  ThreadSummary,
  WorkspaceSummary,
} from '../types';
import { mapRemoteRecordsToItems } from '../lib/remoteStream';
import { normalizeNodeHealth } from '../lib/state';
import { MarkdownView } from './MarkdownView';
import { ToolCard } from './ToolCard';
import { DiffView } from './DiffView';
import {
  AskUserCard,
  PermissionCard,
  RemoteApprovalCard,
} from './ApprovalCards';

function ThinkingBlock({ text }: { text: string }) {
  const [open, setOpen] = useState(false);
  return (
    <div className="thinking-card">
      <button
        type="button"
        className="thinking-toggle"
        onClick={() => setOpen((v) => !v)}
      >
        {open ? <ChevronDown size={13} /> : <ChevronRight size={13} />}
        <Sparkles size={12} className="text-accent" />
        <span>思考过程</span>
      </button>
      {open && <pre className="thinking-body mono">{text}</pre>}
    </div>
  );
}

interface StudioPaneProps {
  paneId: PaneId;
  selection: PaneSelection;
  isFocused: boolean;
  splitMode: SplitMode;
  sidebarCollapsed: boolean;
  inspectorOpen: boolean;
  isTauri: boolean;
  workspaces: WorkspaceSummary[];
  threads: ThreadSummary[];
  nodes: NodeSummary[];
  threadData?: ThreadRuntimeData;
  remoteStream?: RemoteStreamState;
  remoteRunning: boolean;
  remoteReadyResults: Record<string, boolean>;
  remoteFullResults: Record<string, string>;
  panePermissions: PendingPermissionRequest[];
  paneQuestions: PendingUserAsk[];
  paneRemoteApprovals: PendingRemoteApproval[];
  draft: string;
  composerTarget: string;
  composerFullResult: boolean;
  onFocus: () => void;
  onToggleSidebar: () => void;
  onSetSplitMode: (mode: SplitMode) => void;
  onToggleInspector: () => void;
  onDraftChange: (value: string) => void;
  onComposerTargetChange: (target: string) => void;
  onComposerFullResultChange: (enabled: boolean) => void;
  onSend: () => void;
  onInterrupt: () => void;
  onQuickNewSession: () => void;
  onAddProject: () => void;
  onLoadFullResult: (item: StreamItem) => Promise<void>;
  onOpenExternal: (target: ExternalTarget, path: string) => void;
  onOpenSecondaryWindow: (opts: { workspaceKey?: string; threadId?: string; title?: string }) => void;
  onClosePane?: () => void;
  onRespondPermission: (
    item: PendingPermissionRequest,
    decision: 'accept' | 'acceptForSession' | 'decline' | 'cancel',
  ) => void;
  onRespondQuestion: (item: PendingUserAsk, answers: string[], cancelled?: boolean) => void;
  onRespondRemoteApproval: (item: PendingRemoteApproval, decision: 'approve' | 'deny') => void;
}

export function StudioPane(props: StudioPaneProps) {
  const {
    paneId,
    selection,
    isFocused,
    splitMode,
    isTauri,
    workspaces,
    threads,
    nodes,
    threadData,
    remoteStream,
    remoteRunning,
    remoteReadyResults,
    remoteFullResults,
    panePermissions,
    paneQuestions,
    paneRemoteApprovals,
    draft,
    composerTarget,
    composerFullResult,
  } = props;

  const streamEndRef = useRef<HTMLDivElement | null>(null);

  const isRemote = selection.targetType === 'remote';
  const isLocal = selection.targetType === 'local' && Boolean(selection.threadId);
  const currentThread = isLocal
    ? threads.find((t) => t.threadId === selection.threadId)
    : undefined;
  const currentWorkspace = workspaces.find(
    (w) =>
      w.workspaceKey === selection.workspaceKey ||
      (currentThread?.cwd && w.rootPath === currentThread.cwd),
  );
  const currentNode = isRemote
    ? nodes.find((n) => n.nodeId === selection.nodeId)
    : undefined;

  const items: StreamItem[] = isRemote
    ? mapRemoteRecordsToItems(remoteStream?.records ?? [], remoteReadyResults, remoteFullResults)
    : threadData?.items ?? [];

  const isRunning = isRemote ? remoteRunning : Boolean(threadData?.running);
  const historyGap = isRemote && Boolean(remoteStream?.historyGap);
  const showTopGlobalLeft = paneId === 'primary';
  const showTopGlobalRight =
    (splitMode === 'single' && paneId === 'primary') ||
    (splitMode === 'split' && paneId === 'secondary');

  useEffect(() => {
    streamEndRef.current?.scrollIntoView({ behavior: 'smooth', block: 'end' });
  }, [items.length, panePermissions.length, paneQuestions.length, paneRemoteApprovals.length]);

  const handleKeyDown = (e: React.KeyboardEvent<HTMLTextAreaElement>) => {
    if (e.key === 'Enter' && !e.shiftKey) {
      e.preventDefault();
      if (draft.trim()) {
        props.onSend();
      }
    }
  };

  const title = isRemote
    ? selection.sessionId || '远端会话'
    : isLocal
      ? currentThread?.title ||
        currentThread?.firstUserText ||
        selection.threadId?.slice(0, 14) ||
        '会话'
      : currentWorkspace?.displayName || '新会话';

  const contextRatio =
    typeof threadData?.context?.ratio === 'number'
      ? Math.max(0, Math.min(100, Math.round(threadData.context.ratio * 100)))
      : typeof threadData?.context?.usedTokens === 'number' &&
          typeof threadData?.context?.limitTokens === 'number' &&
          threadData.context.limitTokens > 0
        ? Math.max(
            0,
            Math.min(
              100,
              Math.round((threadData.context.usedTokens / threadData.context.limitTokens) * 100),
            ),
          )
        : null;

  const extPath = currentWorkspace?.rootPath || currentThread?.cwd || '';

  return (
    <section
      className={`studio-pane ${isFocused && splitMode === 'split' ? 'pane-focused' : ''}`}
      onMouseDown={props.onFocus}
      aria-label={paneId === 'primary' ? '主会话窗格' : '副会话窗格'}
    >
      <header className="pane-toolbar">
        <div className="pane-toolbar-left">
          {showTopGlobalLeft && props.sidebarCollapsed && (
            <button
              type="button"
              className="icon-btn"
              onClick={props.onToggleSidebar}
              title="展开侧栏"
            >
              <PanelLeftOpen size={15} />
            </button>
          )}

          {isRemote ? (
            <span className="pane-scope-badge badge badge-purple">
              <Server size={11} />
              <span>{currentNode?.label || selection.nodeId}</span>
            </span>
          ) : currentWorkspace ? (
            <span className="pane-scope-badge badge badge-muted">
              <FolderGit2 size={11} />
              <span>{currentWorkspace.displayName}</span>
            </span>
          ) : null}

          <span className="pane-title" title={title}>
            {title}
          </span>

          {isLocal && !currentThread?.active && (
            <span className="badge badge-info" title="发送消息时将自动调用 thread/resume 恢复执行">
              冷会话
            </span>
          )}
          {isRunning && (
            <span className="pane-running-pill">
              <Loader2 size={12} className="spin" />
              <span>运行中</span>
            </span>
          )}
        </div>

        <div className="pane-toolbar-right">
          {isTauri && extPath && (
            <div className="toolbar-group">
              <button
                type="button"
                className="toolbar-btn"
                onClick={() => props.onOpenExternal('vscode', extPath)}
                title="在 VS Code 中打开"
              >
                <Code2 size={13} />
                <span>VS Code</span>
              </button>
              <button
                type="button"
                className="toolbar-btn"
                onClick={() => props.onOpenExternal('terminal', extPath)}
                title="在终端中打开"
              >
                <Terminal size={13} />
                <span>终端</span>
              </button>
              <button
                type="button"
                className="toolbar-btn"
                onClick={() => props.onOpenExternal('file_manager', extPath)}
                title="打开文件夹"
              >
                <FolderOpen size={13} />
              </button>
              <button
                type="button"
                className="toolbar-btn"
                onClick={() =>
                  props.onOpenSecondaryWindow({
                    workspaceKey: currentWorkspace?.workspaceKey,
                    threadId: selection.threadId,
                    title,
                  })
                }
                title="在新窗口打开此会话"
              >
                <ExternalLink size={13} />
                <span>新窗口</span>
              </button>
            </div>
          )}

          {isRunning && (
            <button
              type="button"
              className="btn btn-sm btn-danger"
              onClick={props.onInterrupt}
              title="停止当前回合"
            >
              <Square size={11} />
              <span>停止</span>
            </button>
          )}

          {showTopGlobalRight && (
            <div className="toolbar-group">
              <button
                type="button"
                className={`icon-btn ${splitMode === 'single' ? 'icon-btn-active' : ''}`}
                onClick={() => props.onSetSplitMode('single')}
                title="单栏"
              >
                <SquareSplitHorizontal size={14} />
              </button>
              <button
                type="button"
                className={`icon-btn ${splitMode === 'split' ? 'icon-btn-active' : ''}`}
                onClick={() => props.onSetSplitMode('split')}
                title="左右分屏"
              >
                <Columns2 size={14} />
              </button>
              <button
                type="button"
                className={`icon-btn ${props.inspectorOpen ? 'icon-btn-active' : ''}`}
                onClick={props.onToggleInspector}
                title={props.inspectorOpen ? '收起检查器' : '展开检查器'}
              >
                {props.inspectorOpen ? (
                  <PanelRightClose size={15} />
                ) : (
                  <PanelRightOpen size={15} />
                )}
              </button>
            </div>
          )}

          {splitMode === 'split' && props.onClosePane && (
            <button
              type="button"
              className="icon-btn"
              onClick={props.onClosePane}
              title="清空此窗格"
            >
              <X size={14} />
            </button>
          )}
        </div>
      </header>

      <div className="pane-stream">
        {historyGap && (
          <div className="gap-banner">
            <AlertTriangle size={14} />
            <span>较早的远端流事件已被裁剪 (historyGap)，当前仅展示保留窗口内的记录。</span>
          </div>
        )}

        {threadData?.error && (
          <div className="error-banner">{threadData.error}</div>
        )}

        {items.length === 0 &&
        panePermissions.length === 0 &&
        paneQuestions.length === 0 &&
        paneRemoteApprovals.length === 0 ? (
          <div className="pane-empty">
            <div className="pane-empty-mark">L</div>
            <h2>{selection.targetType === 'empty' ? '开始协作' : '会话已就绪'}</h2>
            <p>
              {selection.targetType === 'empty'
                ? '从左侧选择项目或节点会话，或在下方直接输入指令开始新回合。'
                : isRemote
                  ? `已绑定节点 ${selection.nodeId}，发送消息以启动远端执行。`
                  : '发送消息即可在此会话中继续工作。'}
            </p>
            <div className="pane-empty-actions">
              <button
                type="button"
                className="btn btn-sm btn-primary"
                onClick={props.onQuickNewSession}
              >
                <Plus size={13} />
                <span>新建会话</span>
              </button>
              <button
                type="button"
                className="btn btn-sm btn-secondary"
                onClick={props.onAddProject}
              >
                <FolderGit2 size={13} />
                <span>添加项目</span>
              </button>
            </div>
          </div>
        ) : (
          <div className="stream-list">
            {items.map((item) => {
              if (item.kind === 'user') {
                return (
                  <div key={item.id} className="msg-row msg-user">
                    <div className="msg-bubble msg-bubble-user">
                      <MarkdownView content={item.text} />
                    </div>
                  </div>
                );
              }
              if (item.kind === 'assistant') {
                return (
                  <div key={item.id} className="msg-row msg-assistant">
                    <div className="msg-avatar" aria-hidden="true">L</div>
                    <div className="msg-bubble msg-bubble-assistant">
                      <MarkdownView content={item.text} />
                    </div>
                  </div>
                );
              }
              if (item.kind === 'thinking') {
                return <ThinkingBlock key={item.id} text={item.text} />;
              }
              if (item.kind === 'diff' && item.diff && !item.resultText && !item.input) {
                return <DiffView key={item.id} diff={item.diff} defaultExpanded />;
              }
              if (item.kind === 'notice') {
                return (
                  <div key={item.id} className="notice-pill mono">
                    {item.text}
                  </div>
                );
              }
              return (
                <ToolCard
                  key={item.id}
                  item={item}
                  onLoadFullResult={isRemote ? props.onLoadFullResult : undefined}
                />
              );
            })}

            {panePermissions.map((perm) => (
              <PermissionCard
                key={`p-${perm.requestId}`}
                item={perm}
                onRespond={props.onRespondPermission}
              />
            ))}
            {paneQuestions.map((ask) => (
              <AskUserCard
                key={`q-${ask.requestId}`}
                item={ask}
                onRespond={props.onRespondQuestion}
              />
            ))}
            {paneRemoteApprovals.map((ra) => (
              <RemoteApprovalCard
                key={`ra-${ra.nodeId}-${ra.requestId}`}
                item={ra}
                onRespond={props.onRespondRemoteApproval}
              />
            ))}
            <div ref={streamEndRef} />
          </div>
        )}
      </div>

      {/* Turn Usage & Context Bar */}
      {isLocal && (threadData?.usage || contextRatio !== null) && (
        <div className="pane-metrics mono">
          {threadData?.model && <span>{threadData.model}</span>}
          {threadData?.usage && (
            <span>
              in {threadData.usage.inputTokens ?? 0} · out {threadData.usage.outputTokens ?? 0}
              {(threadData.usage.cacheReadTokens ?? 0) > 0
                ? ` · cache ${threadData.usage.cacheReadTokens}`
                : ''}
            </span>
          )}
          {contextRatio !== null && (
            <span className="context-meter">
              <span>ctx {contextRatio}%</span>
              <progress className="context-progress" max={100} value={contextRatio} />
            </span>
          )}
        </div>
      )}

      {/* Composer */}
      <footer className="pane-composer">
        <div className="composer-meta-row">
          <label className="composer-node-select">
            <span className="text-muted">执行节点</span>
            <select
              className="select select-xs"
              value={composerTarget}
              onChange={(e) => props.onComposerTargetChange(e.target.value)}
            >
              <option value="local">Local (本机)</option>
              {nodes.map((node) => {
                const h = normalizeNodeHealth(node);
                return (
                  <option key={node.nodeId} value={node.nodeId}>
                    {node.label || node.nodeId} ({h.label})
                  </option>
                );
              })}
            </select>
          </label>

          {composerTarget !== 'local' && (
            <label className="composer-full-toggle" title="仅当目标节点策略允许时生效；默认 preview 预览">
              <input
                type="checkbox"
                checked={composerFullResult}
                onChange={(e) => props.onComposerFullResultChange(e.target.checked)}
              />
              <span>Full 全文</span>
            </label>
          )}
        </div>

        <div className="composer-box">
          <textarea
            className="composer-input"
            rows={2}
            value={draft}
            onChange={(e) => props.onDraftChange(e.target.value)}
            onKeyDown={handleKeyDown}
            placeholder={
              composerTarget !== 'local'
                ? `向远端节点 ${composerTarget} 发送任务… (Enter 发送, Shift+Enter 换行)`
                : '输入任务或问题… (Enter 发送, Shift+Enter 换行)'
            }
          />
          <div className="composer-actions">
            {isRunning ? (
              <button
                type="button"
                className="btn btn-sm btn-danger"
                onClick={props.onInterrupt}
              >
                <Square size={12} />
                <span>停止</span>
              </button>
            ) : (
              <button
                type="button"
                className="btn btn-sm btn-primary"
                disabled={!draft.trim()}
                onClick={props.onSend}
              >
                <Send size={12} />
                <span>发送</span>
              </button>
            )}
          </div>
        </div>
      </footer>
    </section>
  );
}
