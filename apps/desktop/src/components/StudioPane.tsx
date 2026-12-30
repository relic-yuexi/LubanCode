import React, { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import {
  AlertTriangle,
  ArrowUp,
  Brain,
  Check,
  ChevronDown,
  ChevronRight,
  Code2,
  Columns2,
  Copy,
  Cpu,
  ExternalLink,
  FileCode2,
  Flame,
  FolderOpen,
  FolderPlus,
  Heart,
  ImagePlus,
  KeyRound,
  ListTree,
  Loader2,
  Mic,
  MicOff,
  MoreHorizontal,
  PanelLeftOpen,
  PanelRightClose,
  PanelRightOpen,
  Paperclip,
  RefreshCw,
  Search,
  Settings2,
  Shield,
  ShieldCheck,
  Sparkles,
  Square,
  SquarePen,
  Terminal,
  Upload,
  X,
} from 'lucide-react';
import type {
  ApprovalModeValue,
  ConfigStatus,
  DaemonStatus,
  DraftFileAttachment,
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
  WorkspaceListedFile,
  WorkspaceSummary,
} from '../types';
import { extractClipboardImageFiles } from '../lib/images';
import { mapRemoteRecordsToItems } from '../lib/remoteStream';
import {
  buildTurnOutline,
  resolveJumpNavId,
  searchDisplaySegments,
  type ChatRoleFilter,
  type ChatTurnOutlineItem,
} from '../lib/chatNav';
import {
  computeContextMetrics,
  formatCompactTokenCount,
  groupStreamItemsForDisplay,
  normalizeNodeHealth,
} from '../lib/state';
import { MarkdownView } from './MarkdownView';
import { ToolCard, ToolGroupCard } from './ToolCard';
import { DiffView } from './DiffView';
import { ChatJumpRail, ChatOutlinePopover, ChatSearchBar } from './ChatNavigator';
import {
  AskUserCard,
  PermissionCard,
  RemoteApprovalCard,
} from './ApprovalCards';

interface SpeechRecognitionAlternativeLike {
  transcript: string;
}

interface SpeechRecognitionResultLike {
  isFinal: boolean;
  length: number;
  [index: number]: SpeechRecognitionAlternativeLike;
}

interface SpeechRecognitionEventLike {
  resultIndex: number;
  results: {
    length: number;
    [index: number]: SpeechRecognitionResultLike;
  };
}

interface SpeechRecognitionLike {
  lang: string;
  continuous: boolean;
  interimResults: boolean;
  onresult: ((event: SpeechRecognitionEventLike) => void) | null;
  onerror: ((event: { error?: string }) => void) | null;
  onend: (() => void) | null;
  start: () => void;
  stop: () => void;
  abort: () => void;
}

type SpeechRecognitionCtor = new () => SpeechRecognitionLike;

function getSpeechRecognitionCtor(): SpeechRecognitionCtor | null {
  if (typeof window === 'undefined') return null;
  const w = window as unknown as {
    SpeechRecognition?: SpeechRecognitionCtor;
    webkitSpeechRecognition?: SpeechRecognitionCtor;
  };
  return w.SpeechRecognition ?? w.webkitSpeechRecognition ?? null;
}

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

const APPROVAL_OPTIONS: Array<{
  value: ApprovalModeValue;
  label: string;
  shortLabel: string;
  desc: string;
}> = [
  {
    value: 'default',
    label: '默认审批',
    shortLabel: '默认审批',
    desc: '写文件与执行命令前请求确认',
  },
  {
    value: 'accept_edits',
    label: '自动编辑',
    shortLabel: '自动编辑',
    desc: '自动允许文件读写修改，命令仍需确认',
  },
  {
    value: 'auto',
    label: '智能自动',
    shortLabel: '智能自动',
    desc: '常规安全操作自动放行，高危操作询问',
  },
  {
    value: 'yolo',
    label: 'YOLO 全自动',
    shortLabel: 'YOLO',
    desc: '自动放行全部工具与终端命令，无需人工审批',
  },
];

const DEFAULT_THINK_OPTIONS: Array<{ effort: string; label: string; desc: string }> = [
  { effort: '', label: '默认', desc: '跟随当前模型默认推理档位' },
  { effort: 'none', label: '关闭', desc: '不启用扩展思考，响应最快' },
  { effort: 'low', label: '低 (Low)', desc: '轻量思考，适合常规问答与小改' },
  { effort: 'medium', label: '中 (Medium)', desc: '均衡推理深度与响应速度' },
  { effort: 'high', label: '高 (High)', desc: '深度推理，适合复杂架构与排障' },
  { effort: 'xhigh', label: '最高 (Max)', desc: '最大推理预算，适合高难问题' },
];

function thinkShortLabel(effort: string): string {
  switch (effort.trim().toLowerCase()) {
    case 'none':
      return '思考: 关';
    case 'low':
      return '思考: 低';
    case 'medium':
      return '思考: 中';
    case 'high':
      return '思考: 高';
    case 'xhigh':
      return '思考: 最高';
    default:
      return 'Think';
  }
}

function parseUserMessageDisplay(
  rawText: string,
  attachedFiles?: DraftFileAttachment[],
): { cleanText: string; fileBadges: Array<{ path: string; source: 'workspace' | 'local' }> } {
  const badges: Array<{ path: string; source: 'workspace' | 'local' }> = [];
  const seen = new Set<string>();
  if (attachedFiles) {
    for (const f of attachedFiles) {
      const key = `${f.source}:${f.path}`;
      if (!seen.has(key)) {
        seen.add(key);
        badges.push({ path: f.path, source: f.source });
      }
    }
  }

  let rest = rawText;
  const blockRegex =
    /^<(attached_file|attached_local_file)\s+(?:path|name)="([^"]+)"[^>]*>[\s\S]*?<\/\1>\s*/;
  while (true) {
    const m = rest.match(blockRegex);
    if (!m) break;
    const source = m[1] === 'attached_file' ? 'workspace' : 'local';
    const p = m[2];
    const key = `${source}:${p}`;
    if (!seen.has(key)) {
      seen.add(key);
      badges.push({ path: p, source });
    }
    rest = rest.slice(m[0].length);
  }
  return { cleanText: rest.trim(), fileBadges: badges };
}

function detectAtMention(
  text: string,
  cursorPos: number,
): { start: number; end: number; query: string } | null {
  const upto = text.slice(0, cursorPos);
  const match = upto.match(/(?:^|\s)@([^\s@]*)$/);
  if (!match) return null;
  const query = match[1] ?? '';
  const start = cursorPos - query.length - 1;
  if (start < 0) return null;
  return { start, end: cursorPos, query };
}

function ContextRing({
  threadData,
  configStatus,
}: {
  threadData?: ThreadRuntimeData;
  configStatus?: ConfigStatus | null;
}) {
  const metrics = useMemo(
    () => computeContextMetrics(threadData, configStatus),
    [threadData, configStatus],
  );
  const radius = 7;
  const circumference = 2 * Math.PI * radius;
  const visualRatio =
    metrics.usedTokens > 0 ? Math.max(0.04, metrics.ratio) : 0;
  const dashOffset = circumference * (1 - visualRatio);
  const usedLabel = formatCompactTokenCount(metrics.usedTokens);
  const limitLabel = formatCompactTokenCount(metrics.limitTokens);
  const summary = `上下文长度: ${usedLabel} / ${limitLabel} tokens (${metrics.percent}%)`;

  return (
    <div
      className={`context-ring-wrap context-ring-${metrics.level}`}
      title={summary}
      aria-label={summary}
    >
      <svg
        className="context-ring-svg"
        width="18"
        height="18"
        viewBox="0 0 18 18"
        aria-hidden="true"
      >
        <circle
          className="context-ring-track"
          cx="9"
          cy="9"
          r={radius}
          fill="none"
          strokeWidth="2.1"
        />
        <circle
          className="context-ring-progress"
          cx="9"
          cy="9"
          r={radius}
          fill="none"
          strokeWidth="2.1"
          strokeLinecap="round"
          strokeDasharray={circumference}
          strokeDashoffset={dashOffset}
          transform="rotate(-90 9 9)"
        />
      </svg>
      <span className="context-ring-tooltip mono">
        {usedLabel} / {limitLabel} ({metrics.percent}%)
      </span>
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
  showContextRing: boolean;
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
  draftFiles: DraftFileAttachment[];
  composerTarget: string;
  composerFullResult: boolean;
  approvalMode: ApprovalModeValue;
  reasoningEffort: string;
  onFocus: () => void;
  onToggleSidebar: () => void;
  onSetSplitMode: (mode: SplitMode) => void;
  onToggleInspector: () => void;
  onDraftChange: (value: string) => void;
  onAddImages: (files: File[]) => void;
  onRemoveImage: (imageId: string) => void;
  onAddLocalFiles: (files: File[]) => void;
  onRemoveDraftFile: (fileId: string) => void;
  onSearchWorkspaceFiles: (query: string) => Promise<WorkspaceListedFile[]>;
  onAttachWorkspaceFile: (path: string) => Promise<void>;
  onComposerTargetChange: (target: string) => void;
  onComposerFullResultChange: (enabled: boolean) => void;
  onSwitchModel: (payload: { provider?: string; model: string }) => Promise<void>;
  onReasoningEffortChange: (effort: string) => void;
  onApprovalModeChange: (mode: ApprovalModeValue) => void;
  onShowToast?: (message: string, kind?: 'info' | 'warn' | 'err') => void;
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
  jumpRequest?: { threadId: string; itemId: string; nonce: number } | null;
  onJumpHandled?: () => void;
}

type ComposerPopoverKind = 'model' | 'think' | 'approval' | 'files' | null;

export function StudioPane(props: StudioPaneProps) {
  const {
    paneId,
    selection,
    isFocused,
    splitMode,
    showContextRing,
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
    draftFiles,
    composerTarget,
    composerFullResult,
    approvalMode,
    reasoningEffort,
    jumpRequest,
    onJumpHandled,
  } = props;

  const paneStreamRef = useRef<HTMLDivElement | null>(null);
  const streamEndRef = useRef<HTMLDivElement | null>(null);
  const stickToBottomRef = useRef(true);
  const prevThreadKeyRef = useRef<string>('');
  const searchInputRef = useRef<HTMLInputElement | null>(null);
  const highlightTimerRef = useRef<number | null>(null);
  const textareaRef = useRef<HTMLTextAreaElement | null>(null);
  const imageInputRef = useRef<HTMLInputElement | null>(null);
  const localFileInputRef = useRef<HTMLInputElement | null>(null);
  const menuRef = useRef<HTMLDivElement | null>(null);
  const composerPopoverRef = useRef<HTMLDivElement | null>(null);

  const [menuOpen, setMenuOpen] = useState(false);
  const [activePopover, setActivePopover] = useState<ComposerPopoverKind>(null);
  const [customModelInput, setCustomModelInput] = useState('');
  const [switchingModel, setSwitchingModel] = useState(false);
  const [searchOpen, setSearchOpen] = useState(false);
  const [searchQuery, setSearchQuery] = useState('');
  const [searchRoleFilter, setSearchRoleFilter] = useState<ChatRoleFilter>('all');
  const [activeMatchIdx, setActiveMatchIdx] = useState(0);
  const [outlineOpen, setOutlineOpen] = useState(false);
  const [highlightedNavId, setHighlightedNavId] = useState<string | null>(null);
  const [awayFromBottom, setAwayFromBottom] = useState(false);
  const [activeTurnIndex, setActiveTurnIndex] = useState(1);

  // Workspace file search & @mention state
  const [fileQuery, setFileQuery] = useState('');
  const [workspaceFiles, setWorkspaceFiles] = useState<WorkspaceListedFile[]>([]);
  const [loadingFiles, setLoadingFiles] = useState(false);
  const [fileCursor, setFileCursor] = useState(0);
  const [mentionRange, setMentionRange] = useState<{
    start: number;
    end: number;
    query: string;
  } | null>(null);

  // Voice dictation state
  const recognitionRef = useRef<SpeechRecognitionLike | null>(null);
  const voiceBaseDraftRef = useRef<string>('');
  const draftLatestRef = useRef<string>(draft);
  draftLatestRef.current = draft;
  const [voiceListening, setVoiceListening] = useState(false);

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

  const displaySegments = useMemo(() => groupStreamItemsForDisplay(items), [items]);
  const turnOutline = useMemo(() => buildTurnOutline(items), [items]);
  const turnIndexByItemId = useMemo(() => {
    const map = new Map<string, number>();
    for (const t of turnOutline) map.set(t.itemId, t.index);
    return map;
  }, [turnOutline]);
  const searchMatches = useMemo(
    () => searchDisplaySegments(displaySegments, searchQuery, searchRoleFilter),
    [displaySegments, searchQuery, searchRoleFilter],
  );
  const searchHitNavIds = useMemo(() => {
    const set = new Set<string>();
    if (searchOpen && searchQuery.trim()) {
      for (const m of searchMatches) set.add(m.navId);
    }
    return set;
  }, [searchMatches, searchOpen, searchQuery]);

  const isRunning = isRemote ? remoteRunning : Boolean(threadData?.running);
  const isCliExternalActive = Boolean(isLocal && currentThread?.externalActive);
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
  const canSend =
    Boolean(draft.trim()) || draftImages.length > 0 || draftFiles.length > 0;

  const stopVoiceListening = useCallback(() => {
    const rec = recognitionRef.current;
    recognitionRef.current = null;
    if (rec) {
      try {
        rec.onresult = null;
        rec.onerror = null;
        rec.onend = null;
        rec.stop();
      } catch {
        // ignore stop errors
      }
    }
    setVoiceListening(false);
  }, []);

  useEffect(() => {
    return () => {
      stopVoiceListening();
    };
  }, [stopVoiceListening]);

  const toggleVoiceListening = () => {
    if (voiceListening) {
      stopVoiceListening();
      return;
    }
    const Ctor = getSpeechRecognitionCtor();
    if (!Ctor) {
      props.onShowToast?.(
        '当前系统 WebView 暂不支持 Web Speech 语音输入，可在支持语音识别的浏览器或系统中使用',
        'warn',
      );
      return;
    }
    try {
      const rec = new Ctor();
      rec.continuous = true;
      rec.interimResults = true;
      rec.lang =
        (typeof navigator !== 'undefined' && navigator.language) || 'zh-CN';
      const base = draftLatestRef.current;
      voiceBaseDraftRef.current =
        base && !/\s$/.test(base) ? `${base} ` : base;
      let finalAccum = '';

      rec.onresult = (event) => {
        let interim = '';
        for (let i = event.resultIndex; i < event.results.length; i++) {
          const res = event.results[i];
          const piece = res?.[0]?.transcript ?? '';
          if (res.isFinal) {
            finalAccum += piece;
          } else {
            interim += piece;
          }
        }
        props.onDraftChange(`${voiceBaseDraftRef.current}${finalAccum}${interim}`);
      };
      rec.onerror = (ev) => {
        setVoiceListening(false);
        recognitionRef.current = null;
        if (ev?.error && ev.error !== 'aborted' && ev.error !== 'no-speech') {
          props.onShowToast?.(`语音输入中断: ${ev.error}`, 'warn');
        }
      };
      rec.onend = () => {
        setVoiceListening(false);
        recognitionRef.current = null;
      };

      recognitionRef.current = rec;
      rec.start();
      setVoiceListening(true);
      textareaRef.current?.focus();
    } catch (err) {
      setVoiceListening(false);
      recognitionRef.current = null;
      props.onShowToast?.(
        `无法启动语音输入: ${err instanceof Error ? err.message : String(err)}`,
        'warn',
      );
    }
  };

  const triggerSend = () => {
    if (voiceListening) {
      stopVoiceListening();
    }
    setMentionRange(null);
    setActivePopover(null);
    props.onSend();
  };

  const scrollToNavId = useCallback((navId: string) => {
    const container = paneStreamRef.current;
    if (!container) return;
    stickToBottomRef.current = false;
    const targets = container.querySelectorAll<HTMLElement>('[data-nav-id]');
    for (const el of targets) {
      if (el.dataset.navId === navId) {
        el.scrollIntoView({ behavior: 'smooth', block: 'center' });
        setHighlightedNavId(navId);
        if (highlightTimerRef.current) window.clearTimeout(highlightTimerRef.current);
        highlightTimerRef.current = window.setTimeout(() => setHighlightedNavId(null), 2400);
        return;
      }
    }
  }, []);

  const handleStreamScroll = () => {
    const el = paneStreamRef.current;
    if (!el) return;
    const dist = el.scrollHeight - el.scrollTop - el.clientHeight;
    stickToBottomRef.current = dist < 140;
    setAwayFromBottom(dist > 140);
    const containerTop = el.getBoundingClientRect().top + 96;
    const turnEls = el.querySelectorAll<HTMLElement>('[data-turn-index]');
    let current = 1;
    for (const tEl of turnEls) {
      if (tEl.getBoundingClientRect().top <= containerTop) {
        const parsed = Number(tEl.dataset.turnIndex);
        if (Number.isFinite(parsed) && parsed >= 1) current = parsed;
      } else {
        break;
      }
    }
    setActiveTurnIndex(current);
  };

  const scrollToTop = () => {
    stickToBottomRef.current = false;
    paneStreamRef.current?.scrollTo({ top: 0, behavior: 'smooth' });
  };

  const scrollToBottom = () => {
    stickToBottomRef.current = true;
    setAwayFromBottom(false);
    streamEndRef.current?.scrollIntoView({ behavior: 'smooth', block: 'end' });
  };

  const stepTurn = (delta: -1 | 1) => {
    if (turnOutline.length === 0) return;
    const nextIdx = Math.min(
      turnOutline.length,
      Math.max(1, (activeTurnIndex || 1) + delta),
    );
    const target = turnOutline[nextIdx - 1];
    if (target) {
      setActiveTurnIndex(nextIdx);
      scrollToNavId(target.navId);
    }
  };

  const selectSearchMatch = (idx: number) => {
    if (searchMatches.length === 0) return;
    const wrapped = ((idx % searchMatches.length) + searchMatches.length) % searchMatches.length;
    setActiveMatchIdx(wrapped);
    const target = searchMatches[wrapped];
    if (target) scrollToNavId(target.navId);
  };

  useEffect(() => {
    setActiveMatchIdx(0);
    if (searchOpen && searchQuery.trim() && searchMatches.length > 0) {
      scrollToNavId(searchMatches[0].navId);
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [searchQuery, searchRoleFilter]);

  useEffect(() => {
    if (!jumpRequest || !isLocal || selection.threadId !== jumpRequest.threadId) return;
    if (items.length === 0) return;
    const navId = resolveJumpNavId(displaySegments, jumpRequest.itemId);
    if (!navId) return;
    const raf = window.requestAnimationFrame(() => {
      scrollToNavId(navId);
      onJumpHandled?.();
    });
    return () => window.cancelAnimationFrame(raf);
  }, [displaySegments, isLocal, items.length, jumpRequest, onJumpHandled, scrollToNavId, selection.threadId]);

  useEffect(() => {
    if (!isFocused) return;
    const onKey = (e: KeyboardEvent) => {
      if ((e.metaKey || e.ctrlKey) && e.key.toLowerCase() === 'f') {
        if (items.length > 0) {
          e.preventDefault();
          setSearchOpen(true);
          window.setTimeout(() => searchInputRef.current?.focus(), 0);
        }
      } else if ((e.metaKey || e.ctrlKey) && e.key.toLowerCase() === 'g') {
        if (turnOutline.length > 0) {
          e.preventDefault();
          setOutlineOpen((v) => !v);
        }
      }
    };
    window.addEventListener('keydown', onKey);
    return () => window.removeEventListener('keydown', onKey);
  }, [isFocused, items.length, turnOutline.length]);

  useEffect(() => {
    return () => {
      if (highlightTimerRef.current) window.clearTimeout(highlightTimerRef.current);
    };
  }, []);

  const activeSelectionKey = isRemote
    ? `remote:${selection.nodeId ?? ''}:${selection.sessionId ?? ''}`
    : isLocal
      ? `local:${selection.threadId ?? ''}`
      : 'empty';

  useEffect(() => {
    const switched = prevThreadKeyRef.current !== activeSelectionKey;
    const hasPendingJump = Boolean(
      jumpRequest && isLocal && selection.threadId === jumpRequest.threadId,
    );
    if (switched) {
      prevThreadKeyRef.current = activeSelectionKey;
      stickToBottomRef.current = !hasPendingJump;
      setSearchOpen(false);
      setSearchQuery('');
      setOutlineOpen(false);
      setAwayFromBottom(false);
      setActiveTurnIndex(1);
      setHighlightedNavId(null);
    }
    if (hasPendingJump) {
      stickToBottomRef.current = false;
      return;
    }
    const lastItem = items[items.length - 1];
    if (switched || stickToBottomRef.current || lastItem?.kind === 'user') {
      streamEndRef.current?.scrollIntoView({
        behavior: switched ? 'auto' : 'smooth',
        block: 'end',
      });
    }
  }, [
    activeSelectionKey,
    isLocal,
    items,
    jumpRequest,
    panePermissions.length,
    paneQuestions.length,
    paneRemoteApprovals.length,
    selection.threadId,
  ]);

  useEffect(() => {
    const el = textareaRef.current;
    if (!el) return;
    el.style.height = 'auto';
    const next = Math.min(200, Math.max(24, el.scrollHeight));
    el.style.height = `${next}px`;
  }, [draft, isConnectedEmpty]);

  useEffect(() => {
    if (!menuOpen && !activePopover) return;
    const onPointerDown = (e: MouseEvent) => {
      const target = e.target as Node;
      if (menuOpen && menuRef.current && !menuRef.current.contains(target)) {
        setMenuOpen(false);
      }
      if (
        activePopover &&
        composerPopoverRef.current &&
        !composerPopoverRef.current.contains(target)
      ) {
        setActivePopover(null);
      }
    };
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.key === 'Escape') {
        setMenuOpen(false);
        setActivePopover(null);
        setMentionRange(null);
      }
    };
    window.addEventListener('mousedown', onPointerDown);
    window.addEventListener('keydown', onKeyDown);
    return () => {
      window.removeEventListener('mousedown', onPointerDown);
      window.removeEventListener('keydown', onKeyDown);
    };
  }, [menuOpen, activePopover]);

  useEffect(() => {
    if (!lightboxImage) return;
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.key === 'Escape') setLightboxImage(null);
    };
    window.addEventListener('keydown', onKeyDown);
    return () => window.removeEventListener('keydown', onKeyDown);
  }, [lightboxImage]);

  // Workspace file search effect for either @mention or files popover
  const effectiveFileSearch =
    mentionRange !== null
      ? mentionRange.query
      : activePopover === 'files'
        ? fileQuery
        : null;

  useEffect(() => {
    if (effectiveFileSearch === null || !daemonStatus.connected) return;
    let cancelled = false;
    setLoadingFiles(true);
    const timer = window.setTimeout(() => {
      void props
        .onSearchWorkspaceFiles(effectiveFileSearch)
        .then((files) => {
          if (cancelled) return;
          setWorkspaceFiles(files);
          setFileCursor(0);
        })
        .catch(() => {
          if (!cancelled) setWorkspaceFiles([]);
        })
        .finally(() => {
          if (!cancelled) setLoadingFiles(false);
        });
    }, 90);
    return () => {
      cancelled = true;
      window.clearTimeout(timer);
    };
  }, [effectiveFileSearch, daemonStatus.connected, currentWorkspace?.workspaceKey]);

  const handleSelectWorkspaceFile = async (filePath: string) => {
    if (mentionRange) {
      const before = draft.slice(0, mentionRange.start);
      const after = draft.slice(mentionRange.end);
      const cleaned = `${before}${after}`.replace(/^\s+/, '');
      props.onDraftChange(cleaned);
      setMentionRange(null);
    }
    setActivePopover(null);
    await props.onAttachWorkspaceFile(filePath);
    textareaRef.current?.focus();
  };

  const handleTextareaChange = (e: React.ChangeEvent<HTMLTextAreaElement>) => {
    const val = e.target.value;
    props.onDraftChange(val);
    const pos = e.target.selectionStart ?? val.length;
    const mention = detectAtMention(val, pos);
    setMentionRange(mention);
    if (mention) {
      setActivePopover(null);
    }
  };

  const handleKeyDown = (e: React.KeyboardEvent<HTMLTextAreaElement>) => {
    // Ignore Enter while confirming Chinese/Japanese/Korean IME candidates
    if (e.nativeEvent.isComposing || e.keyCode === 229) {
      return;
    }
    if (mentionRange && workspaceFiles.length > 0) {
      if (e.key === 'ArrowDown') {
        e.preventDefault();
        setFileCursor((c) => (c + 1) % workspaceFiles.length);
        return;
      }
      if (e.key === 'ArrowUp') {
        e.preventDefault();
        setFileCursor((c) => (c - 1 + workspaceFiles.length) % workspaceFiles.length);
        return;
      }
      if (e.key === 'Enter' || e.key === 'Tab') {
        e.preventDefault();
        const picked = workspaceFiles[fileCursor] ?? workspaceFiles[0];
        if (picked) {
          void handleSelectWorkspaceFile(picked.path);
        }
        return;
      }
      if (e.key === 'Escape') {
        e.preventDefault();
        setMentionRange(null);
        return;
      }
    }
    if (e.key === 'Enter' && !e.shiftKey) {
      e.preventDefault();
      if (canSend && !isRunning) {
        triggerSend();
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
    const allFiles = Array.from(e.dataTransfer?.files || []);
    if (allFiles.length === 0) return;
    e.preventDefault();
    const imgFiles = allFiles.filter((f) => f.type.startsWith('image/'));
    const docFiles = allFiles.filter((f) => !f.type.startsWith('image/'));
    if (imgFiles.length > 0) props.onAddImages(imgFiles);
    if (docFiles.length > 0) props.onAddLocalFiles(docFiles);
  };

  const handleImageInputChange = (e: React.ChangeEvent<HTMLInputElement>) => {
    const files = Array.from(e.target.files || []).filter((f) =>
      f.type.startsWith('image/'),
    );
    if (files.length > 0) {
      props.onAddImages(files);
    }
    e.target.value = '';
  };

  const handleLocalFileInputChange = (e: React.ChangeEvent<HTMLInputElement>) => {
    const allFiles = Array.from(e.target.files || []);
    const imgFiles = allFiles.filter((f) => f.type.startsWith('image/'));
    const docFiles = allFiles.filter((f) => !f.type.startsWith('image/'));
    if (imgFiles.length > 0) props.onAddImages(imgFiles);
    if (docFiles.length > 0) props.onAddLocalFiles(docFiles);
    e.target.value = '';
    setActivePopover(null);
  };

  const handlePickModel = async (provider: string | undefined, model: string) => {
    const trimmed = model.trim();
    if (!trimmed || switchingModel) return;
    setSwitchingModel(true);
    try {
      await props.onSwitchModel({ provider, model: trimmed });
      setCustomModelInput('');
      setActivePopover(null);
    } finally {
      setSwitchingModel(false);
    }
  };

  const title = isRemote
    ? currentNode?.label || selection.sessionId || '远端对话'
    : isLocal
      ? currentThread?.title ||
        currentThread?.firstUserText ||
        '新对话'
      : 'LubanCode';

  const activeModelName = threadData?.model || configStatus?.model || '';
  const shortModelLabel = activeModelName
    ? activeModelName.split('/').pop() || activeModelName
    : '选择模型';

  const thinkOptions = useMemo(() => {
    const declared = configStatus?.supportedThinkLevels;
    if (!declared || declared.length === 0) {
      return DEFAULT_THINK_OPTIONS;
    }
    const items: Array<{ effort: string; label: string; desc: string }> = [
      { effort: '', label: '默认', desc: '跟随当前模型默认推理设置' },
      { effort: 'none', label: '关闭', desc: '不启用扩展思考' },
    ];
    for (const lv of declared) {
      const eff = lv.effort.trim().toLowerCase();
      if (!eff || eff === 'none') continue;
      const preset = DEFAULT_THINK_OPTIONS.find((d) => d.effort === eff);
      items.push({
        effort: eff,
        label: preset?.label || lv.effort,
        desc: lv.description || preset?.desc || '',
      });
    }
    return items;
  }, [configStatus?.supportedThinkLevels]);

  const currentApprovalOption =
    APPROVAL_OPTIONS.find((o) => o.value === approvalMode) ?? APPROVAL_OPTIONS[0];
  const isThinkActive = Boolean(
    reasoningEffort && reasoningEffort.trim() && reasoningEffort !== 'none',
  );
  const thinkingUnsupported = Boolean(
    configStatus?.thinkingDeclined &&
      (!configStatus?.supportedThinkLevels ||
        configStatus.supportedThinkLevels.length === 0),
  );

  const extPath = currentWorkspace?.rootPath || currentThread?.cwd || '';
  const installCmd = getInstallCommand();

  const copyInstallCmd = () => {
    if (typeof navigator === 'undefined' || !navigator.clipboard) return;
    void navigator.clipboard.writeText(installCmd).then(() => {
      setCopiedCmd(true);
      setTimeout(() => setCopiedCmd(false), 1800);
    });
  };

  const renderApprovalIcon = (mode: ApprovalModeValue) => {
    switch (mode) {
      case 'yolo':
        return <Flame size={13} />;
      case 'auto':
        return <Sparkles size={13} />;
      case 'accept_edits':
        return <ShieldCheck size={13} />;
      default:
        return <Shield size={13} />;
    }
  };

  const renderComposer = (centered = false) => (
    <div className={`composer-shell ${centered ? 'composer-shell-centered' : ''}`}>
      <div
        ref={composerPopoverRef}
        className={`composer-box ${dragOver ? 'composer-box-dragover' : ''} ${
          approvalMode === 'yolo' ? 'composer-box-yolo' : ''
        }`}
        onPaste={handlePaste}
        onDragOver={handleDragOver}
        onDragLeave={handleDragLeave}
        onDrop={handleDrop}
      >
        {/* Inline @ workspace file autocomplete popover */}
        {mentionRange && (
          <div className="composer-popover file-mention-popover" role="listbox" aria-label="选择工作区文件">
            <div className="composer-popover-head">
              <span>引用工作区文件 {mentionRange.query ? `“${mentionRange.query}”` : ''}</span>
              {loadingFiles && <Loader2 size={12} className="spin text-muted" />}
            </div>
            {workspaceFiles.length === 0 ? (
              <div className="composer-popover-empty">
                {loadingFiles ? '正在检索文件…' : '未找到匹配的工作区文件'}
              </div>
            ) : (
              <div className="composer-popover-list">
                {workspaceFiles.map((f, idx) => (
                  <button
                    key={f.path}
                    type="button"
                    className={`composer-popover-option ${
                      idx === fileCursor ? 'composer-popover-option-active' : ''
                    }`}
                    onMouseEnter={() => setFileCursor(idx)}
                    onClick={() => void handleSelectWorkspaceFile(f.path)}
                  >
                    <FileCode2 size={13} className="text-accent shrink-0" />
                    <span className="file-option-path mono">{f.path}</span>
                  </button>
                ))}
              </div>
            )}
          </div>
        )}

        {/* Explicit button-triggered popovers */}
        {activePopover === 'files' && (
          <div className="composer-popover file-mention-popover" role="dialog" aria-label="添加文件到对话">
            <div className="composer-popover-head">
              <span>添加文件上下文</span>
              <button
                type="button"
                className="btn btn-xs btn-secondary"
                onClick={() => localFileInputRef.current?.click()}
              >
                <Upload size={11} />
                <span>选择本地文件…</span>
              </button>
            </div>
            <div className="composer-popover-search">
              <input
                type="text"
                className="input input-xs mono"
                placeholder="搜索当前工作区文件（也可在输入框输入 @）…"
                value={fileQuery}
                autoFocus
                onChange={(e) => setFileQuery(e.target.value)}
              />
            </div>
            {workspaceFiles.length === 0 ? (
              <div className="composer-popover-empty">
                {loadingFiles
                  ? '正在加载工作区文件…'
                  : currentWorkspace || currentThread?.cwd
                    ? '未找到匹配文件，可直接点击右上角选择本地文件'
                    : '尚未打开项目目录，可点击右上角选择本地文件'}
              </div>
            ) : (
              <div className="composer-popover-list">
                {workspaceFiles.map((f) => (
                  <button
                    key={f.path}
                    type="button"
                    className="composer-popover-option"
                    onClick={() => void handleSelectWorkspaceFile(f.path)}
                  >
                    <FileCode2 size={13} className="text-accent shrink-0" />
                    <span className="file-option-path mono">{f.path}</span>
                  </button>
                ))}
              </div>
            )}
          </div>
        )}

        {activePopover === 'model' && (
          <div className="composer-popover model-switcher-popover" role="dialog" aria-label="切换模型">
            <div className="composer-popover-head">
              <span>切换模型</span>
              <button
                type="button"
                className="btn btn-xs btn-ghost"
                onClick={() => {
                  setActivePopover(null);
                  props.onOpenSettings();
                }}
              >
                <Settings2 size={11} />
                <span>API 设置</span>
              </button>
            </div>

            <div className="composer-popover-list">
              {(configStatus?.providers ?? []).map((prov) => {
                const provModels =
                  prov.models && prov.models.length > 0
                    ? prov.models
                    : prov.model
                      ? [{ id: prov.model, name: prov.model }]
                      : [];
                if (provModels.length === 0) return null;
                return (
                  <div key={prov.name} className="popover-group">
                    <div className="popover-group-label mono">
                      <span>{prov.name}</span>
                      {prov.wire && <span className="text-subtle">{prov.wire}</span>}
                    </div>
                    {provModels.map((m) => {
                      const isCurrent =
                        activeModelName === m.id &&
                        (!configStatus?.provider || configStatus.provider === prov.name);
                      return (
                        <button
                          key={`${prov.name}:${m.id}`}
                          type="button"
                          className={`composer-popover-option ${
                            isCurrent ? 'composer-popover-option-active' : ''
                          }`}
                          disabled={switchingModel}
                          onClick={() => void handlePickModel(prov.name, m.id)}
                        >
                          <div className="popover-option-main">
                            <span className="popover-option-title mono">{m.name || m.id}</span>
                            {m.description && (
                              <span className="popover-option-desc">{m.description}</span>
                            )}
                          </div>
                          {isCurrent && <Check size={13} className="text-emerald shrink-0" />}
                        </button>
                      );
                    })}
                  </div>
                );
              })}

              {(configStatus?.catalogModels ?? []).length > 0 && (
                <div className="popover-group">
                  <div className="popover-group-label">常用模型目录</div>
                  {(configStatus?.catalogModels ?? []).slice(0, 10).map((m) => {
                    const isCurrent = activeModelName === m.id;
                    return (
                      <button
                        key={`cat:${m.id}`}
                        type="button"
                        className={`composer-popover-option ${
                          isCurrent ? 'composer-popover-option-active' : ''
                        }`}
                        disabled={switchingModel}
                        onClick={() => void handlePickModel(undefined, m.id)}
                      >
                        <div className="popover-option-main">
                          <span className="popover-option-title mono">{m.id}</span>
                          {m.name && m.name !== m.id && (
                            <span className="popover-option-desc">{m.name}</span>
                          )}
                        </div>
                        {isCurrent && <Check size={13} className="text-emerald shrink-0" />}
                      </button>
                    );
                  })}
                </div>
              )}
            </div>

            <form
              className="composer-popover-custom-row"
              onSubmit={(e) => {
                e.preventDefault();
                void handlePickModel(undefined, customModelInput);
              }}
            >
              <input
                type="text"
                className="input input-xs mono"
                placeholder="输入自定义模型 ID…"
                value={customModelInput}
                onChange={(e) => setCustomModelInput(e.target.value)}
              />
              <button
                type="submit"
                className="btn btn-xs btn-primary"
                disabled={!customModelInput.trim() || switchingModel}
              >
                切换
              </button>
            </form>
          </div>
        )}

        {activePopover === 'think' && (
          <div className="composer-popover think-switcher-popover" role="dialog" aria-label="思考模式">
            <div className="composer-popover-head">
              <span>Think 推理深度</span>
              {thinkingUnsupported && (
                <span className="badge badge-amber">当前模型未声明支持</span>
              )}
            </div>
            <div className="composer-popover-list">
              {thinkOptions.map((opt) => {
                const selected = (reasoningEffort || '') === opt.effort;
                return (
                  <button
                    key={`think-${opt.effort || 'default'}`}
                    type="button"
                    className={`composer-popover-option ${
                      selected ? 'composer-popover-option-active' : ''
                    }`}
                    onClick={() => {
                      props.onReasoningEffortChange(opt.effort);
                      setActivePopover(null);
                    }}
                  >
                    <div className="popover-option-main">
                      <span className="popover-option-title">{opt.label}</span>
                      {opt.desc && <span className="popover-option-desc">{opt.desc}</span>}
                    </div>
                    {selected && <Check size={13} className="text-emerald shrink-0" />}
                  </button>
                );
              })}
            </div>
          </div>
        )}

        {activePopover === 'approval' && (
          <div className="composer-popover approval-switcher-popover" role="dialog" aria-label="审批与 YOLO 模式">
            <div className="composer-popover-head">
              <span>执行权限与 YOLO 模式</span>
            </div>
            <div className="composer-popover-list">
              {APPROVAL_OPTIONS.map((opt) => {
                const selected = approvalMode === opt.value;
                return (
                  <button
                    key={opt.value}
                    type="button"
                    className={`composer-popover-option ${
                      selected ? 'composer-popover-option-active' : ''
                    } ${opt.value === 'yolo' ? 'composer-popover-option-yolo' : ''}`}
                    onClick={() => {
                      props.onApprovalModeChange(opt.value);
                      setActivePopover(null);
                    }}
                  >
                    <span className="popover-option-icon">{renderApprovalIcon(opt.value)}</span>
                    <div className="popover-option-main">
                      <span className="popover-option-title">{opt.label}</span>
                      <span className="popover-option-desc">{opt.desc}</span>
                    </div>
                    {selected && <Check size={13} className="text-emerald shrink-0" />}
                  </button>
                );
              })}
            </div>
          </div>
        )}

        {(draftImages.length > 0 || draftFiles.length > 0) && (
          <div className="composer-attachments" aria-label="已附加内容">
            {draftFiles.map((file) => {
              const baseName = file.path.split('/').pop() || file.path;
              return (
                <div
                  key={file.id}
                  className="composer-file-chip mono"
                  title={`${file.path}${file.truncated ? ' (内容已截断至 64KB)' : ''}`}
                >
                  <FileCode2 size={13} className="text-accent shrink-0" />
                  <span className="composer-file-chip-name">{baseName}</span>
                  {file.truncated && <span className="composer-file-chip-tag">截断</span>}
                  <button
                    type="button"
                    className="composer-file-chip-remove"
                    onClick={() => props.onRemoveDraftFile(file.id)}
                    title="移除文件"
                    aria-label={`移除文件 ${baseName}`}
                  >
                    <X size={11} />
                  </button>
                </div>
              );
            })}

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
          onChange={handleTextareaChange}
          onKeyDown={handleKeyDown}
          placeholder={
            composerTarget !== 'local'
              ? `向节点 ${composerTarget} 发送消息…`
              : currentWorkspace
                ? `在 ${currentWorkspace.displayName} 中提问…（输入 @ 引用文件，支持粘贴图片或语音输入）`
                : '发消息给 LubanCode…（输入 @ 引用文件，支持拖拽文件/图片或语音输入）'
          }
        />

        <div className="composer-bottom-row">
          <div className="composer-meta-left">
            <input
              ref={imageInputRef}
              className="composer-file-input"
              type="file"
              accept="image/png,image/jpeg,image/webp,image/gif"
              multiple
              onChange={handleImageInputChange}
            />
            <input
              ref={localFileInputRef}
              className="composer-file-input"
              type="file"
              multiple
              onChange={handleLocalFileInputChange}
            />

            <button
              type="button"
              className={`composer-attach-btn ${activePopover === 'files' ? 'composer-btn-active' : ''}`}
              onClick={() =>
                setActivePopover((cur) => (cur === 'files' ? null : 'files'))
              }
              title="选择工作区文件 (@) 或本地代码/文本文件"
              aria-label="添加文件"
            >
              <Paperclip size={15} />
            </button>

            <button
              type="button"
              className="composer-attach-btn"
              onClick={() => imageInputRef.current?.click()}
              title="上传图片（也可直接粘贴 Ctrl/Cmd+V 或拖拽）"
              aria-label="上传图片"
            >
              <ImagePlus size={15} />
            </button>

            {composerTarget === 'local' && !isRemote && (
              <>
                <button
                  type="button"
                  className={`composer-pill ${activePopover === 'model' ? 'composer-pill-open' : ''}`}
                  onClick={() =>
                    setActivePopover((cur) => (cur === 'model' ? null : 'model'))
                  }
                  title={`当前模型: ${activeModelName || '未配置'}（点击切换）`}
                >
                  <Cpu size={12} />
                  <span className="composer-pill-text mono">{shortModelLabel}</span>
                  <ChevronDown size={11} />
                </button>

                <button
                  type="button"
                  className={`composer-pill ${
                    isThinkActive ? 'composer-pill-think-active' : ''
                  } ${activePopover === 'think' ? 'composer-pill-open' : ''}`}
                  onClick={() =>
                    setActivePopover((cur) => (cur === 'think' ? null : 'think'))
                  }
                  title="切换 Think 思考推理深度"
                >
                  <Brain size={12} />
                  <span className="composer-pill-text">{thinkShortLabel(reasoningEffort)}</span>
                </button>

                <button
                  type="button"
                  className={`composer-pill ${
                    approvalMode === 'yolo'
                      ? 'composer-pill-yolo'
                      : approvalMode !== 'default'
                        ? 'composer-pill-auto'
                        : ''
                  } ${activePopover === 'approval' ? 'composer-pill-open' : ''}`}
                  onClick={() =>
                    setActivePopover((cur) => (cur === 'approval' ? null : 'approval'))
                  }
                  title={currentApprovalOption.desc}
                >
                  {renderApprovalIcon(approvalMode)}
                  <span className="composer-pill-text">{currentApprovalOption.shortLabel}</span>
                </button>
              </>
            )}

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
          </div>

          <div className="composer-actions">
            {showContextRing && !isRemote && (
              <ContextRing threadData={threadData} configStatus={configStatus} />
            )}

            <button
              type="button"
              className={`composer-circle-btn composer-mic-btn ${
                voiceListening ? 'composer-mic-btn-listening' : ''
              }`}
              onClick={toggleVoiceListening}
              title={voiceListening ? '正在语音听写（点击停止）' : '语音输入'}
              aria-label={voiceListening ? '停止语音输入' : '语音输入'}
              aria-pressed={voiceListening}
            >
              {voiceListening ? <MicOff size={14} /> : <Mic size={15} />}
            </button>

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
                onClick={triggerSend}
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
          {isCliExternalActive && (
            <span
              className="pane-cli-pill mono"
              title="该会话正在 CLI 终端中打开，Studio 自动同步最新输出；在此发送消息将自动基于当前上下文分叉续聊"
            >
              CLI 实时同步
            </span>
          )}
          {isRunning && <Loader2 size={13} className="spin text-muted" aria-label="运行中" />}
        </div>

        <div className="pane-toolbar-right">
          {items.length > 0 && (
            <>
              <button
                type="button"
                className={`icon-btn ${searchOpen ? 'icon-btn-active' : ''}`}
                onClick={() => {
                  setSearchOpen((v) => {
                    const next = !v;
                    if (next) window.setTimeout(() => searchInputRef.current?.focus(), 0);
                    return next;
                  });
                }}
                title="搜索当前对话 (⌘F / Ctrl+F)"
                aria-label="搜索当前对话"
                aria-pressed={searchOpen}
              >
                <Search size={15} />
              </button>
              <button
                type="button"
                className={`icon-btn ${outlineOpen ? 'icon-btn-active' : ''}`}
                onClick={() => setOutlineOpen((v) => !v)}
                title="对话目录与跳转 (⌘G / Ctrl+G)"
                aria-label="对话目录"
                aria-expanded={outlineOpen}
              >
                <ListTree size={15} />
              </button>
            </>
          )}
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

      <ChatSearchBar
        open={searchOpen}
        mode="dev"
        query={searchQuery}
        roleFilter={searchRoleFilter}
        matches={searchMatches}
        activeMatchIndex={activeMatchIdx}
        inputRef={searchInputRef}
        onQueryChange={setSearchQuery}
        onRoleFilterChange={setSearchRoleFilter}
        onStep={(delta) => selectSearchMatch(activeMatchIdx + delta)}
        onSelectMatch={selectSearchMatch}
        onClose={() => setSearchOpen(false)}
      />

      <div className="pane-stream-wrap">
        <ChatOutlinePopover
          open={outlineOpen}
          turns={turnOutline}
          activeTurnIndex={activeTurnIndex}
          showToolCount
          onSelectTurn={(t: ChatTurnOutlineItem) => {
            setActiveTurnIndex(t.index);
            scrollToNavId(t.navId);
          }}
          onClose={() => setOutlineOpen(false)}
        />
        <ChatJumpRail
          turnsCount={turnOutline.length}
          activeTurnIndex={activeTurnIndex}
          awayFromBottom={awayFromBottom}
          isRunning={isRunning}
          outlineOpen={outlineOpen}
          onScrollTop={scrollToTop}
          onPrevTurn={() => stepTurn(-1)}
          onToggleOutline={() => setOutlineOpen((v) => !v)}
          onNextTurn={() => stepTurn(1)}
          onScrollBottom={scrollToBottom}
        />
        <div
          ref={paneStreamRef}
          onScroll={handleStreamScroll}
          className={`pane-stream ${isDisconnectedEmpty || isConnectedEmpty ? 'pane-stream-centered' : ''}`}
        >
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
              {displaySegments.map((segment) => {
                const segHit = searchHitNavIds.has(segment.id) ? 'chat-search-hit' : '';
                const segHl = highlightedNavId === segment.id ? 'chat-jump-highlight' : '';
                if (segment.kind === 'tool_group') {
                  return (
                    <div
                      key={segment.id}
                      data-nav-id={segment.id}
                      className={`stream-nav-anchor ${segHit} ${segHl}`}
                    >
                      <ToolGroupCard
                        items={segment.items}
                        toolCount={segment.toolCount}
                        thinkingCount={segment.thinkingCount}
                        onLoadFullResult={isRemote ? props.onLoadFullResult : undefined}
                      />
                    </div>
                  );
                }

                const item = segment.item;
                if (item.kind === 'user') {
                  const hasImages = Boolean(item.images && item.images.length > 0);
                  const { cleanText, fileBadges } = parseUserMessageDisplay(
                    item.text,
                    item.files,
                  );
                  const hasFiles = fileBadges.length > 0;
                  const turnIdx = turnIndexByItemId.get(item.id);
                  return (
                    <div
                      key={item.id}
                      data-nav-id={segment.id}
                      data-turn-index={turnIdx}
                      className={`msg-row msg-user ${segHit} ${segHl}`}
                    >
                      {hasImages || hasFiles ? (
                        <div className="msg-user-col">
                          {hasFiles && (
                            <div className="msg-user-files">
                              {fileBadges.map((fb) => (
                                <span
                                  key={`${fb.source}:${fb.path}`}
                                  className="composer-file-chip mono"
                                  title={fb.path}
                                >
                                  <FileCode2 size={12} className="text-accent shrink-0" />
                                  <span className="composer-file-chip-name">
                                    {fb.path.split('/').pop() || fb.path}
                                  </span>
                                </span>
                              ))}
                            </div>
                          )}
                          {hasImages && (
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
                          )}
                          {cleanText && (
                            <div className="msg-bubble msg-bubble-user">
                              <MarkdownView content={cleanText} />
                            </div>
                          )}
                        </div>
                      ) : (
                        <div className="msg-bubble msg-bubble-user">
                          <MarkdownView content={cleanText || item.text} />
                        </div>
                      )}
                    </div>
                  );
                }
                if (item.kind === 'assistant') {
                  return (
                    <div
                      key={item.id}
                      data-nav-id={segment.id}
                      className={`msg-row msg-assistant ${segHit} ${segHl}`}
                    >
                      <div className="msg-bubble msg-bubble-assistant">
                        <MarkdownView content={item.text} />
                      </div>
                    </div>
                  );
                }
                if (item.kind === 'thinking') {
                  return (
                    <div
                      key={item.id}
                      data-nav-id={segment.id}
                      className={`stream-nav-anchor ${segHit} ${segHl}`}
                    >
                      <ThinkingBlock text={item.text} />
                    </div>
                  );
                }
                if (item.kind === 'diff' && item.diff && !item.resultText && !item.input) {
                  return (
                    <div
                      key={item.id}
                      data-nav-id={segment.id}
                      className={`stream-nav-anchor ${segHit} ${segHl}`}
                    >
                      <DiffView diff={item.diff} defaultExpanded={false} />
                    </div>
                  );
                }
                if (item.kind === 'notice') {
                  return (
                    <div
                      key={item.id}
                      data-nav-id={segment.id}
                      className={`notice-pill mono ${segHit} ${segHl}`}
                    >
                      {item.text}
                    </div>
                  );
                }
                return (
                  <div
                    key={item.id}
                    data-nav-id={segment.id}
                    className={`stream-nav-anchor ${segHit} ${segHl}`}
                  >
                    <ToolCard
                      item={item}
                      onLoadFullResult={isRemote ? props.onLoadFullResult : undefined}
                    />
                  </div>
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
