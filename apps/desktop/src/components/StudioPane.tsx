import React, { useEffect, useRef, useState } from 'react';
import {
  AlertTriangle,
  ArrowUp,
  Check,
  ChevronDown,
  ChevronRight,
  Code2,
  Columns2,
  Copy,
  ExternalLink,
  FolderOpen,
  FolderPlus,
  Heart,
  ImagePlus,
  KeyRound,
  Loader2,
  MoreHorizontal,
  PanelLeftOpen,
  PanelRightClose,
  PanelRightOpen,
  RefreshCw,
  Settings2,
  Square,
  SquarePen,
  Terminal,
  X,
} from 'lucide-react';
import type {
  ConfigStatus,
  DaemonStatus,
  DraftImageAttachment,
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
import { extractClipboardImageFiles } from '../lib/images';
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
        <span>思考过程</span>
      </button>
      {open && <pre className="thinking-body mono">{text}</pre>}
    </div>
  );
}

function getInstallCommand(): string {
  const isWindows =
    typeof navigator !== 'undefined' && /win/i.test(navigator.platform || navigator.userAgent || '');
  return isWindows
    ? 'irm https://raw.githubusercontent.com/relic-yuexi/LubanCode/main/scripts/install.ps1 | iex'
    : 'curl -fsSL https://raw.githubusercontent.com/relic-yuexi/LubanCode/main/scripts/install.sh | sh';
}

interface StudioPaneProps {
  paneId: PaneId;
  selection: PaneSelection;
  isFocused: boolean;
  splitMode: SplitMode;
  sidebarCollapsed: boolean;
  inspectorOpen: boolean;
  pendingIdeaCount?: number;
  isTauri: boolean;
  daemonStatus: DaemonStatus;
  configStatus?: ConfigStatus | null;
  connecting?: boolean;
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
  draftImages: DraftImageAttachment[];
  composerTarget: string;
  composerFullResult: boolean;
  onFocus: () => void;
  onToggleSidebar: () => void;
  onSetSplitMode: (mode: SplitMode) => void;
  onToggleInspector: () => void;
  onDraftChange: (value: string) => void;
  onAddImages: (files: File[]) => void;
  onRemoveImage: (imageId: string) => void;
  onComposerTargetChange: (target: string) => void;
  onComposerFullResultChange: (enabled: boolean) => void;
  onSend: () => void;
  onInterrupt: () => void;
  onQuickNewSession: () => void;
  onSwitchToCompanion?: () => void;
  companionUnread?: boolean;
  onAddProject: () => void;
  onReconnect: () => void;
  onPickBinary?: () => void;
  onOpenConnectionModal: () => void;
  onOpenSettings: () => void;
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
    daemonStatus,
    configStatus,
    connecting,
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
    draftImages,
    composerTarget,
    composerFullResult,
  } = props;

  const streamEndRef = useRef<HTMLDivElement | null>(null);
  const textareaRef = useRef<HTMLTextAreaElement | null>(null);
  const fileInputRef = useRef<HTMLInputElement | null>(null);
  const menuRef = useRef<HTMLDivElement | null>(null);
  const [menuOpen, setMenuOpen] = useState(false);
  const [copiedCmd, setCopiedCmd] = useState(false);
  const [dragOver, setDragOver] = useState(false);
  const [lightboxImage, setLightboxImage] = useState<DraftImageAttachment | null>(null);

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

  const hasApprovals =
    panePermissions.length > 0 ||
    paneQuestions.length > 0 ||
    paneRemoteApprovals.length > 0;
  const isDisconnectedEmpty = !daemonStatus.connected && items.length === 0 && !hasApprovals;
  const isConnectedEmpty = daemonStatus.connected && items.length === 0 && !hasApprovals;
  const canSend = Boolean(draft.trim()) || draftImages.length > 0;

  useEffect(() => {
    streamEndRef.current?.scrollIntoView({ behavior: 'smooth', block: 'end' });
  }, [items.length, panePermissions.length, paneQuestions.length, paneRemoteApprovals.length]);

  useEffect(() => {
    const el = textareaRef.current;
    if (!el) return;
    el.style.height = 'auto';
    const next = Math.min(200, Math.max(24, el.scrollHeight));
    el.style.height = `${next}px`;
  }, [draft, isConnectedEmpty]);

  useEffect(() => {
    if (!menuOpen) return;
    const onPointerDown = (e: MouseEvent) => {
      if (menuRef.current && !menuRef.current.contains(e.target as Node)) {
        setMenuOpen(false);
      }
    };
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.key === 'Escape') setMenuOpen(false);
    };
    window.addEventListener('mousedown', onPointerDown);
    window.addEventListener('keydown', onKeyDown);
    return () => {
      window.removeEventListener('mousedown', onPointerDown);
      window.removeEventListener('keydown', onKeyDown);
    };
  }, [menuOpen]);

  useEffect(() => {
    if (!lightboxImage) return;
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.key === 'Escape') setLightboxImage(null);
    };
    window.addEventListener('keydown', onKeyDown);
    return () => window.removeEventListener('keydown', onKeyDown);
  }, [lightboxImage]);

  const handleKeyDown = (e: React.KeyboardEvent<HTMLTextAreaElement>) => {
    // Ignore Enter while confirming Chinese/Japanese/Korean IME candidates
    if (e.nativeEvent.isComposing || e.keyCode === 229) {
      return;
    }
    if (e.key === 'Enter' && !e.shiftKey) {
      e.preventDefault();
      if (canSend && !isRunning) {
        props.onSend();
      }
    }
  };

  const handlePaste = (e: React.ClipboardEvent<HTMLElement>) => {
    const imageFiles = extractClipboardImageFiles(e.clipboardData);
    if (imageFiles.length === 0) return;
    const plainText = e.clipboardData?.getData('text/plain') || '';
    if (!plainText) {
      e.preventDefault();
    }
    props.onAddImages(imageFiles);
  };

  const handleDragOver = (e: React.DragEvent<HTMLDivElement>) => {
    if (e.dataTransfer?.types?.includes('Files')) {
      e.preventDefault();
      if (!dragOver) setDragOver(true);
    }
  };

  const handleDragLeave = (e: React.DragEvent<HTMLDivElement>) => {
    if (!e.currentTarget.contains(e.relatedTarget as Node | null)) {
      setDragOver(false);
    }
  };

  const handleDrop = (e: React.DragEvent<HTMLDivElement>) => {
    setDragOver(false);
    const files = Array.from(e.dataTransfer?.files || []).filter((f) =>
      f.type.startsWith('image/'),
    );
    if (files.length === 0) return;
    e.preventDefault();
    props.onAddImages(files);
  };

  const handleFileInputChange = (e: React.ChangeEvent<HTMLInputElement>) => {
    const files = Array.from(e.target.files || []).filter((f) =>
      f.type.startsWith('image/'),
    );
    if (files.length > 0) {
      props.onAddImages(files);
    }
    e.target.value = '';
  };

  const title = isRemote
    ? currentNode?.label || selection.sessionId || '远端对话'
    : isLocal
      ? currentThread?.title ||
        currentThread?.firstUserText ||
        '新对话'
      : 'LubanCode';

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
  const installCmd = getInstallCommand();

  const copyInstallCmd = () => {
    if (typeof navigator === 'undefined' || !navigator.clipboard) return;
    void navigator.clipboard.writeText(installCmd).then(() => {
      setCopiedCmd(true);
      setTimeout(() => setCopiedCmd(false), 1800);
    });
  };

  const hasComposerMeta =
    nodes.length > 0 || (isLocal && (Boolean(threadData?.model) || Boolean(threadData?.usage) || contextRatio !== null));

  const renderComposer = (centered = false) => (
    <div className={`composer-shell ${centered ? 'composer-shell-centered' : ''}`}>
      <div
        className={`composer-box ${dragOver ? 'composer-box-dragover' : ''}`}
        onPaste={handlePaste}
        onDragOver={handleDragOver}
        onDragLeave={handleDragLeave}
        onDrop={handleDrop}
      >
        {draftImages.length > 0 && (
          <div className="composer-attachments" aria-label="已附加图片">
            {draftImages.map((img) => (
              <div key={img.id} className="composer-thumb">
                <img
                  src={img.previewUrl}
                  alt={img.filename || '粘贴的图片'}
                  className="composer-thumb-img"
                />
                <button
                  type="button"
                  className="composer-thumb-remove"
                  onClick={() => props.onRemoveImage(img.id)}
                  title="移除图片"
                  aria-label="移除图片"
                >
                  <X size={11} />
                </button>
              </div>
            ))}
          </div>
        )}

        <textarea
          ref={textareaRef}
          className="composer-input"
          rows={1}
          value={draft}
          onChange={(e) => props.onDraftChange(e.target.value)}
          onKeyDown={handleKeyDown}
          placeholder={
            composerTarget !== 'local'
              ? `向节点 ${composerTarget} 发送消息…`
              : currentWorkspace
                ? `在 ${currentWorkspace.displayName} 中提问…（支持粘贴或拖拽图片）`
                : '发消息给 LubanCode…（支持粘贴或拖拽图片）'
          }
        />
        <div className="composer-bottom-row">
          <div className="composer-meta-left">
            <input
              ref={fileInputRef}
              className="composer-file-input"
              type="file"
              accept="image/png,image/jpeg,image/webp,image/gif"
              multiple
              onChange={handleFileInputChange}
            />
            <button
              type="button"
              className="composer-attach-btn"
              onClick={() => fileInputRef.current?.click()}
              title="上传图片（也可直接粘贴 Ctrl/Cmd+V 或拖拽）"
              aria-label="上传图片"
            >
              <ImagePlus size={16} />
            </button>

            {nodes.length > 0 && (
              <select
                className="composer-select"
                aria-label="执行节点"
                value={composerTarget}
                onChange={(e) => props.onComposerTargetChange(e.target.value)}
              >
                <option value="local">本机</option>
                {nodes.map((node) => {
                  const h = normalizeNodeHealth(node);
                  return (
                    <option key={node.nodeId} value={node.nodeId}>
                      {node.label || node.nodeId} ({h.label})
                    </option>
                  );
                })}
              </select>
            )}
            {composerTarget !== 'local' && nodes.length > 0 && (
              <label
                className="composer-full-toggle"
                title="仅当目标节点策略允许时生效；默认 preview 预览"
              >
                <input
                  type="checkbox"
                  checked={composerFullResult}
                  onChange={(e) => props.onComposerFullResultChange(e.target.checked)}
                />
                <span>Full</span>
              </label>
            )}
            {isLocal && hasComposerMeta && (
              <span className="composer-usage mono">
                {threadData?.model ? `${threadData.model}` : ''}
                {contextRatio !== null ? `${threadData?.model ? ' · ' : ''}ctx ${contextRatio}%` : ''}
                {threadData?.usage
                  ? `${threadData?.model || contextRatio !== null ? ' · ' : ''}${threadData.usage.inputTokens ?? 0}/${threadData.usage.outputTokens ?? 0}`
                  : ''}
              </span>
            )}
          </div>

          <div className="composer-actions">
            {isRunning ? (
              <button
                type="button"
                className="composer-circle-btn composer-stop-btn"
                onClick={props.onInterrupt}
                title="停止生成"
                aria-label="停止生成"
              >
                <Square size={12} fill="currentColor" />
              </button>
            ) : (
              <button
                type="button"
                className="composer-circle-btn composer-send-btn"
                disabled={!canSend}
                onClick={props.onSend}
                title="发送 (Enter)"
                aria-label="发送"
              >
                <ArrowUp size={16} strokeWidth={2.2} />
              </button>
            )}
          </div>
        </div>
      </div>
    </div>
  );

  const needsModelSetup = Boolean(daemonStatus.connected && configStatus && !configStatus.configured);

  return (
    <section
      className={`studio-pane ${isFocused && splitMode === 'split' ? 'pane-focused' : ''}`}
      onMouseDown={props.onFocus}
      aria-label={paneId === 'primary' ? '主对话窗格' : '副对话窗格'}
    >
      <header className="pane-toolbar">
        <div className="pane-toolbar-left">
          {showTopGlobalLeft && props.sidebarCollapsed && (
            <>
              <button
                type="button"
                className="icon-btn"
                onClick={props.onToggleSidebar}
                title="展开侧栏"
                aria-label="展开侧栏"
              >
                <PanelLeftOpen size={17} />
              </button>
              <button
                type="button"
                className="icon-btn"
                onClick={props.onQuickNewSession}
                title="新建对话"
                aria-label="新建对话"
              >
                <SquarePen size={16} />
              </button>
              {props.onSwitchToCompanion && (
                <button
                  type="button"
                  className="btn btn-xs btn-ghost pane-companion-btn"
                  onClick={props.onSwitchToCompanion}
                  title="切换到伴侣模式"
                >
                  <Heart size={12} />
                  <span>伴侣</span>
                  {props.companionUnread && <span className="mode-unread-dot" aria-label="有新问候" />}
                </button>
              )}
            </>
          )}

          <span className="pane-title" title={title}>
            {title}
          </span>
          {currentWorkspace && (isLocal || isConnectedEmpty) && (
            <span className="pane-subtitle" title={currentWorkspace.rootPath}>
              {currentWorkspace.displayName}
            </span>
          )}
          {isRunning && <Loader2 size={13} className="spin text-muted" aria-label="运行中" />}
        </div>

        <div className="pane-toolbar-right">
          {isRunning && (
            <button
              type="button"
              className="btn btn-xs btn-ghost"
              onClick={props.onInterrupt}
              title="停止当前回合"
            >
              <Square size={11} />
              <span>停止</span>
            </button>
          )}

          <div className="menu-anchor" ref={menuRef}>
            <button
              type="button"
              className="icon-btn"
              onClick={() => setMenuOpen((v) => !v)}
              title="更多操作"
              aria-label="更多操作"
              aria-expanded={menuOpen}
            >
              <MoreHorizontal size={17} />
            </button>

            {menuOpen && (
              <div className="popover-menu" role="menu">
                <button
                  type="button"
                  className="popover-item"
                  role="menuitem"
                  onClick={() => {
                    props.onSetSplitMode(splitMode === 'split' ? 'single' : 'split');
                    setMenuOpen(false);
                  }}
                >
                  <Columns2 size={14} />
                  <span>{splitMode === 'split' ? '退出分屏' : '左右分屏'}</span>
                </button>

                {isTauri && (
                  <button
                    type="button"
                    className="popover-item"
                    role="menuitem"
                    onClick={() => {
                      props.onOpenSecondaryWindow({
                        workspaceKey: currentWorkspace?.workspaceKey,
                        threadId: selection.threadId,
                        title,
                      });
                      setMenuOpen(false);
                    }}
                  >
                    <ExternalLink size={14} />
                    <span>在新窗口打开</span>
                  </button>
                )}

                {isTauri && extPath && (
                  <>
                    <div className="popover-sep" />
                    <button
                      type="button"
                      className="popover-item"
                      role="menuitem"
                      onClick={() => {
                        props.onOpenExternal('vscode', extPath);
                        setMenuOpen(false);
                      }}
                    >
                      <Code2 size={14} />
                      <span>在 VS Code 中打开</span>
                    </button>
                    <button
                      type="button"
                      className="popover-item"
                      role="menuitem"
                      onClick={() => {
                        props.onOpenExternal('terminal', extPath);
                        setMenuOpen(false);
                      }}
                    >
                      <Terminal size={14} />
                      <span>在终端中打开</span>
                    </button>
                    <button
                      type="button"
                      className="popover-item"
                      role="menuitem"
                      onClick={() => {
                        props.onOpenExternal('file_manager', extPath);
                        setMenuOpen(false);
                      }}
                    >
                      <FolderOpen size={14} />
                      <span>打开文件夹</span>
                    </button>
                  </>
                )}
              </div>
            )}
          </div>

          {showTopGlobalRight && (
            <button
              type="button"
              className={`icon-btn icon-btn-dot-wrap ${props.inspectorOpen ? 'icon-btn-active' : ''}`}
              onClick={props.onToggleInspector}
              title={props.inspectorOpen ? '收起工作区面板' : '展开工作区面板'}
              aria-label="切换工作区面板"
            >
              {props.inspectorOpen ? (
                <PanelRightClose size={17} />
              ) : (
                <PanelRightOpen size={17} />
              )}
              {!props.inspectorOpen && (props.pendingIdeaCount ?? 0) > 0 && (
                <span className="toolbar-dot" aria-hidden="true" />
              )}
            </button>
          )}

          {splitMode === 'split' && props.onClosePane && (
            <button
              type="button"
              className="icon-btn"
              onClick={props.onClosePane}
              title="关闭此窗格"
              aria-label="关闭此窗格"
            >
              <X size={16} />
            </button>
          )}
        </div>
      </header>

      <div className={`pane-stream ${isDisconnectedEmpty || isConnectedEmpty ? 'pane-stream-centered' : ''}`}>
        {historyGap && (
          <div className="gap-banner">
            <AlertTriangle size={14} />
            <span>较早的远端流事件已被裁剪，当前仅展示保留窗口内的记录。</span>
          </div>
        )}

        {threadData?.error && (
          <div className="error-banner">{threadData.error}</div>
        )}

        {isDisconnectedEmpty ? (
          <div className="connect-card">
            {connecting ? (
              <>
                <Loader2 size={22} className="spin text-muted" />
                <h1 className="hero-title">正在连接本地 LubanCode…</h1>
                <p className="connect-desc">正在探测已运行的服务与内置/本地内核。</p>
              </>
            ) : (
              <>
                <h1 className="hero-title">未连接到本地 LubanCode</h1>
                <p className="connect-desc">
                  {daemonStatus.lastError ||
                    '启动或选择本地 lubancode 可执行文件后即可开始对话。'}
                </p>
                <div className="connect-actions">
                  <button
                    type="button"
                    className="btn btn-sm btn-primary"
                    onClick={props.onReconnect}
                  >
                    <RefreshCw size={13} />
                    <span>重新连接</span>
                  </button>
                  {isTauri && props.onPickBinary && (
                    <button
                      type="button"
                      className="btn btn-sm btn-secondary"
                      onClick={props.onPickBinary}
                    >
                      <FolderOpen size={13} />
                      <span>选择 lubancode 程序</span>
                    </button>
                  )}
                  <button
                    type="button"
                    className="btn btn-sm btn-ghost"
                    onClick={props.onOpenConnectionModal}
                  >
                    <Settings2 size={13} />
                    <span>连接设置</span>
                  </button>
                </div>
                <div className="install-hint">
                  <span className="install-hint-label">未安装 CLI？复制以下命令安装：</span>
                  <div className="install-cmd-row">
                    <code className="install-cmd mono">{installCmd}</code>
                    <button
                      type="button"
                      className="icon-btn-xs"
                      onClick={copyInstallCmd}
                      title="复制安装命令"
                      aria-label="复制安装命令"
                    >
                      {copiedCmd ? <Check size={13} className="text-emerald" /> : <Copy size={13} />}
                    </button>
                  </div>
                </div>
              </>
            )}
          </div>
        ) : isConnectedEmpty ? (
          <div className="hero-container">
            <h1 className="hero-title">有什么我可以帮你的？</h1>
            {renderComposer(true)}
            {(workspaces.length === 0 || needsModelSetup) && (
              <div className="hero-hints">
                {needsModelSetup && (
                  <button
                    type="button"
                    className="hero-chip hero-chip-warn"
                    onClick={props.onOpenSettings}
                  >
                    <KeyRound size={14} />
                    <span>尚未配置模型 · 去配置 API Key</span>
                  </button>
                )}
                {workspaces.length === 0 && (
                  <button
                    type="button"
                    className="hero-chip"
                    onClick={props.onAddProject}
                  >
                    <FolderPlus size={14} />
                    <span>添加项目目录</span>
                  </button>
                )}
              </div>
            )}
          </div>
        ) : (
          <div className="stream-list">
            {items.map((item) => {
              if (item.kind === 'user') {
                const hasImages = Boolean(item.images && item.images.length > 0);
                return (
                  <div key={item.id} className="msg-row msg-user">
                    {hasImages ? (
                      <div className="msg-user-col">
                        <div className="msg-user-images">
                          {item.images!.map((img) => (
                            <button
                              key={img.id}
                              type="button"
                              className="msg-user-img-btn"
                              onClick={() => setLightboxImage(img)}
                              title="点击放大查看"
                            >
                              <img
                                src={img.previewUrl}
                                alt={img.filename || '附带图片'}
                                className="msg-user-img"
                              />
                            </button>
                          ))}
                        </div>
                        {item.text && (
                          <div className="msg-bubble msg-bubble-user">
                            <MarkdownView content={item.text} />
                          </div>
                        )}
                      </div>
                    ) : (
                      <div className="msg-bubble msg-bubble-user">
                        <MarkdownView content={item.text} />
                      </div>
                    )}
                  </div>
                );
              }
              if (item.kind === 'assistant') {
                return (
                  <div key={item.id} className="msg-row msg-assistant">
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

      {!isDisconnectedEmpty && !isConnectedEmpty && (
        <footer className="pane-composer">{renderComposer(false)}</footer>
      )}

      {lightboxImage && (
        <div
          className="image-lightbox"
          role="dialog"
          aria-label="图片预览"
          onClick={() => setLightboxImage(null)}
        >
          <button
            type="button"
            className="image-lightbox-close"
            onClick={() => setLightboxImage(null)}
            aria-label="关闭预览"
          >
            <X size={18} />
          </button>
          <img
            src={lightboxImage.previewUrl}
            alt={lightboxImage.filename || '图片预览'}
            className="image-lightbox-img"
            onClick={(e) => e.stopPropagation()}
          />
        </div>
      )}
    </section>
  );
}
