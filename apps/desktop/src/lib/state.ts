import type {
  ActiveThreadEntry,
  ContextPressure,
  DiffRow,
  DiffTable,
  DraftImageAttachment,
  NodeHealthKind,
  NodeSummary,
  PaneId,
  PaneSelection,
  PendingAssistantApproval,
  PendingPermissionRequest,
  PendingRemoteApproval,
  PendingUserAsk,
  RemoteSessionBinding,
  StreamItem,
  StudioState,
  ThreadRuntimeData,
  ThreadSummary,
  TurnUsage,
  UnifiedApprovalItem,
  WorkspaceInspectResult,
  WorkspaceSummary,
  TaskSummary,
  ExperimentJob,
  ConfigStatus,
  ChannelAccount,
  GatewayServiceStatus,
  DaemonStatus,
  InspectorTab,
  SplitMode,
  ThemeMode,
} from '../types';
import {
  createRemoteStreamState,
  ingestRemoteStreamBatch,
  remoteStreamKey,
} from './remoteStream';

export function normalizePath(p: string | undefined | null): string {
  if (!p) return '';
  return p.replace(/\\/g, '/').replace(/\/+$/, '');
}

export function makeClientOperationId(prefix = 'op'): string {
  const rand =
    typeof crypto !== 'undefined' && typeof crypto.randomUUID === 'function'
      ? crypto.randomUUID().replace(/-/g, '').slice(0, 12)
      : Math.random().toString(36).slice(2, 14);
  return `${prefix}-${Date.now().toString(36)}-${rand}`;
}

export function toTimestampMs(val: string | number | undefined | null): number {
  if (typeof val === 'number' && Number.isFinite(val)) {
    return val < 1e12 ? Math.floor(val * 1000) : Math.floor(val);
  }
  if (typeof val === 'string' && val.trim()) {
    const asNum = Number(val);
    if (Number.isFinite(asNum)) {
      return asNum < 1e12 ? Math.floor(asNum * 1000) : Math.floor(asNum);
    }
    const parsed = Date.parse(val);
    if (!Number.isNaN(parsed)) return parsed;
  }
  return 0;
}

export function formatRelativeTime(value: string | number | undefined | null, nowMs = Date.now()): string {
  const ts = toTimestampMs(value);
  if (!ts) return '';
  const diffSec = Math.max(0, Math.floor((nowMs - ts) / 1000));
  if (diffSec < 15) return '刚刚';
  if (diffSec < 60) return `${diffSec}秒前`;
  const diffMin = Math.floor(diffSec / 60);
  if (diffMin < 60) return `${diffMin}分钟前`;
  const diffHr = Math.floor(diffMin / 60);
  if (diffHr < 24) return `${diffHr}小时前`;
  const diffDay = Math.floor(diffHr / 24);
  if (diffDay < 30) return `${diffDay}天前`;
  const d = new Date(ts);
  return `${d.getMonth() + 1}/${d.getDate()}`;
}

export function formatDurationMs(startedAtMs?: number, endedAtMs?: number): string {
  if (!startedAtMs || !endedAtMs || endedAtMs < startedAtMs) return '';
  const ms = endedAtMs - startedAtMs;
  if (ms < 1000) return `${ms}ms`;
  const sec = ms / 1000;
  if (sec < 60) return `${sec.toFixed(sec < 10 ? 1 : 0)}s`;
  const min = Math.floor(sec / 60);
  const rem = Math.round(sec % 60);
  return `${min}m${rem}s`;
}

export function normalizeNodeHealth(node: Pick<NodeSummary, 'state' | 'alive' | 'online' | 'acceptingWork'>): {
  kind: NodeHealthKind;
  label: string;
} {
  const raw = (node.state || '').toLowerCase();
  if (raw.includes('recover')) return { kind: 'recovering', label: '恢复中' };
  if (raw.includes('degrad')) return { kind: 'degraded', label: '降级' };
  if (raw.includes('busy')) return { kind: 'busy', label: '忙碌' };
  if (raw.includes('off')) return { kind: 'offline', label: '离线' };
  if (node.alive === false || node.online === false) return { kind: 'offline', label: '离线' };
  if (raw.includes('online') || raw.includes('ready') || raw.includes('healthy')) {
    return { kind: 'healthy', label: node.acceptingWork === false ? '忙碌' : '在线' };
  }
  return { kind: 'healthy', label: '在线' };
}

export interface WorkspaceGroup {
  workspace: WorkspaceSummary;
  threads: ThreadSummary[];
  runningCount: number;
  pendingCount: number;
}

export function groupWorkspacesAndThreads(
  workspaces: WorkspaceSummary[],
  threads: ThreadSummary[],
  activeThreads: Record<string, ActiveThreadEntry>,
  localPermissions: PendingPermissionRequest[] = [],
  localQuestions: PendingUserAsk[] = [],
): { groups: WorkspaceGroup[]; ungrouped: ThreadSummary[] } {
  const enrichedThreads: ThreadSummary[] = threads.map((t) => {
    const active = activeThreads[t.threadId];
    const permCount =
      localPermissions.filter((p) => p.threadId === t.threadId).length +
      localQuestions.filter((q) => q.threadId === t.threadId).length;
    return {
      ...t,
      active: Boolean(active) || Boolean(t.active),
      turnRunning: active ? Boolean(active.turnRunning) : Boolean(t.turnRunning),
      turnId: active?.turnId ?? t.turnId,
      pendingApprovals: Math.max(active?.pendingApprovals ?? 0, t.pendingApprovals ?? 0, permCount),
    };
  });

  const sortedWorkspaces = workspaces.slice().sort((a, b) => {
    const pinDiff = (b.pinned ? 1 : 0) - (a.pinned ? 1 : 0);
    if (pinDiff !== 0) return pinDiff;
    return (b.lastOpenedAtMs ?? 0) - (a.lastOpenedAtMs ?? 0);
  });

  const wsByKey = new Map<string, WorkspaceGroup>();
  const wsByPath = new Map<string, WorkspaceGroup>();
  const groups: WorkspaceGroup[] = sortedWorkspaces.map((ws) => {
    const group: WorkspaceGroup = {
      workspace: ws,
      threads: [],
      runningCount: 0,
      pendingCount: ws.pendingApprovalCount ?? 0,
    };
    wsByKey.set(ws.workspaceKey, group);
    const norm = normalizePath(ws.rootPath);
    if (norm) wsByPath.set(norm, group);
    return group;
  });

  const ungrouped: ThreadSummary[] = [];
  for (const t of enrichedThreads) {
    let target: WorkspaceGroup | undefined;
    if (t.workspaceKey && wsByKey.has(t.workspaceKey)) {
      target = wsByKey.get(t.workspaceKey);
    } else if (t.cwd) {
      const normCwd = normalizePath(t.cwd);
      target = wsByPath.get(normCwd);
      if (!target) {
        // Match longest prefix workspace root if thread cwd is a subdirectory
        let bestLen = 0;
        for (const [rootNorm, group] of wsByPath.entries()) {
          if (normCwd.startsWith(`${rootNorm}/`) && rootNorm.length > bestLen) {
            bestLen = rootNorm.length;
            target = group;
          }
        }
      }
    }
    if (target) {
      target.threads.push(t);
    } else {
      ungrouped.push(t);
    }
  }

  const sortThreads = (list: ThreadSummary[]): ThreadSummary[] =>
    list.sort((a, b) => {
      const runDiff = (b.turnRunning ? 1 : 0) - (a.turnRunning ? 1 : 0);
      if (runDiff !== 0) return runDiff;
      const pendDiff = ((b.pendingApprovals ?? 0) > 0 ? 1 : 0) - ((a.pendingApprovals ?? 0) > 0 ? 1 : 0);
      if (pendDiff !== 0) return pendDiff;
      const timeA = a.updatedAtMs ?? toTimestampMs(a.updatedAt ?? a.createdAt);
      const timeB = b.updatedAtMs ?? toTimestampMs(b.updatedAt ?? b.createdAt);
      return timeB - timeA;
    });

  for (const g of groups) {
    sortThreads(g.threads);
    g.runningCount = g.threads.filter((t) => t.turnRunning).length;
    const threadPending = g.threads.reduce((acc, t) => acc + (t.pendingApprovals ?? 0), 0);
    g.pendingCount = Math.max(g.workspace.pendingApprovalCount ?? 0, threadPending);
  }
  sortThreads(ungrouped);

  return { groups, ungrouped };
}

export function computeUnifiedInbox(
  localPermissions: PendingPermissionRequest[],
  localQuestions: PendingUserAsk[],
  assistantApprovals: PendingAssistantApproval[],
  remoteApprovals: PendingRemoteApproval[],
): UnifiedApprovalItem[] {
  const combined: UnifiedApprovalItem[] = [
    ...localPermissions,
    ...localQuestions,
    ...assistantApprovals,
    ...remoteApprovals,
  ];
  return combined.sort((a, b) => {
    const tA = a.source === 'remote_approval' ? a.recordedAtMs : a.createdAtMs;
    const tB = b.source === 'remote_approval' ? b.recordedAtMs : b.createdAtMs;
    return tB - tA;
  });
}

export function parseInitialPaneTarget(search: string): {
  workspaceKey?: string;
  threadId?: string;
} {
  if (!search) return {};
  const params = new URLSearchParams(search.startsWith('?') ? search : `?${search}`);
  const workspaceKey = params.get('workspace')?.trim() || undefined;
  const threadId = params.get('thread')?.trim() || undefined;
  return { workspaceKey, threadId };
}

export async function ensureThreadResumedBeforeTurn(opts: {
  threadId: string;
  isActive: boolean;
  rpc: (method: string, params: Record<string, unknown>) => Promise<unknown>;
}): Promise<{ resumed: boolean }> {
  if (opts.isActive) {
    return { resumed: false };
  }
  await opts.rpc('thread/resume', {
    threadId: opts.threadId,
    startExecution: true,
  });
  return { resumed: true };
}

export function parseDiffTable(raw: unknown): DiffTable | undefined {
  if (!raw || typeof raw !== 'object' || Array.isArray(raw)) return undefined;
  const obj = raw as Record<string, unknown>;
  if (typeof obj.path !== 'string' || !Array.isArray(obj.rows)) return undefined;
  const rows: DiffRow[] = [];
  for (const r of obj.rows) {
    if (!r || typeof r !== 'object' || Array.isArray(r)) continue;
    const ro = r as Record<string, unknown>;
    const kind =
      ro.kind === 'del' || ro.kind === 'add' || ro.kind === 'context' ? ro.kind : 'context';
    rows.push({
      kind,
      text: typeof ro.text === 'string' ? ro.text : '',
      oldNo: typeof ro.oldNo === 'number' ? ro.oldNo : typeof ro.old_no === 'number' ? ro.old_no : 0,
      newNo: typeof ro.newNo === 'number' ? ro.newNo : typeof ro.new_no === 'number' ? ro.new_no : 0,
    });
  }
  return {
    path: obj.path,
    located: obj.located !== false,
    replacedCount:
      typeof obj.replacedCount === 'number'
        ? obj.replacedCount
        : typeof obj.replaced_count === 'number'
          ? obj.replaced_count
          : 0,
    oldExists: obj.oldExists !== false && obj.old_exists !== false,
    addedLines:
      typeof obj.addedLines === 'number'
        ? obj.addedLines
        : rows.filter((r) => r.kind === 'add').length,
    removedLines:
      typeof obj.removedLines === 'number'
        ? obj.removedLines
        : rows.filter((r) => r.kind === 'del').length,
    rows,
  };
}

export function mapHistoryItemsToStream(
  threadId: string,
  entries: unknown[],
): StreamItem[] {
  const items: StreamItem[] = [];
  const toolIndexByCallId = new Map<string, number>();

  for (let idx = 0; idx < entries.length; idx++) {
    const raw = entries[idx];
    if (!raw || typeof raw !== 'object' || Array.isArray(raw)) continue;
    const entry = raw as Record<string, unknown>;
    const seq = typeof entry.seq === 'number' ? entry.seq : idx + 1;
    const role = typeof entry.role === 'string' ? entry.role : '';

    if (entry.kind === 'compact_marker') {
      items.push({
        id: `compact-${seq}`,
        kind: 'notice',
        text: `已压缩历史上下文 (seq ${seq})`,
        status: 'succeeded',
      });
      continue;
    }

    const content = Array.isArray(entry.content) ? entry.content : [];
    if (content.length === 0 && typeof entry.text === 'string' && entry.text) {
      items.push({
        id: `msg-${seq}`,
        kind: role === 'user' ? 'user' : 'assistant',
        role: role === 'user' ? 'user' : 'assistant',
        text: entry.text,
        status: 'succeeded',
      });
      continue;
    }

    for (let bi = 0; bi < content.length; bi++) {
      const bRaw = content[bi];
      if (!bRaw || typeof bRaw !== 'object' || Array.isArray(bRaw)) continue;
      const block = bRaw as Record<string, unknown>;
      const bType = String(block.type ?? '');

      if (bType === 'text' && typeof block.text === 'string' && block.text) {
        items.push({
          id: `hist-${seq}-${bi}`,
          kind: role === 'user' ? 'user' : 'assistant',
          role: role === 'user' ? 'user' : 'assistant',
          text: block.text,
          status: 'succeeded',
        });
      } else if (bType === 'thinking' && typeof block.text === 'string' && block.text) {
        items.push({
          id: `think-${seq}-${bi}`,
          kind: 'thinking',
          text: block.text,
          status: 'succeeded',
        });
      } else if (bType === 'tool_use') {
        const callId = String(block.id ?? `call-${seq}-${bi}`);
        const toolName = String(block.name ?? 'tool');
        const inputObj =
          block.input && typeof block.input === 'object' && !Array.isArray(block.input)
            ? (block.input as Record<string, unknown>)
            : null;
        const diff = parseDiffTable(block.diff);
        const item: StreamItem = {
          id: callId,
          kind: toolName === 'run_command' || toolName === 'bash' ? 'command' : diff ? 'diff' : 'tool',
          toolName,
          toolCallId: callId,
          sessionId: threadId,
          text: '',
          input: inputObj,
          diff,
          status: 'succeeded',
        };
        toolIndexByCallId.set(callId, items.length);
        items.push(item);
      } else if (bType === 'tool_result') {
        const callId = String(block.tool_use_id ?? block.toolUseId ?? '');
        const resultText =
          typeof block.content === 'string'
            ? block.content
            : block.content !== undefined
              ? JSON.stringify(block.content, null, 2)
              : '';
        const isError = Boolean(block.isError ?? block.is_error);
        const resultId = String(block.resultId ?? block.result_id ?? '');
        const existingIdx = callId ? toolIndexByCallId.get(callId) : undefined;
        if (existingIdx !== undefined && items[existingIdx]) {
          items[existingIdx] = {
            ...items[existingIdx],
            resultText,
            resultId: resultId || items[existingIdx].resultId,
            isError,
            status: isError ? 'failed' : 'succeeded',
            diff: parseDiffTable(block.diff) ?? items[existingIdx].diff,
          };
        } else {
          items.push({
            id: callId || `tret-${seq}-${bi}`,
            kind: 'tool',
            toolName: String(block.name ?? '工具结果'),
            toolCallId: callId,
            resultId: resultId || undefined,
            sessionId: threadId,
            text: '',
            resultText,
            isError,
            status: isError ? 'failed' : 'succeeded',
            diff: parseDiffTable(block.diff),
          });
        }
      }
    }
  }

  return items;
}

export function emptyThreadRuntime(): ThreadRuntimeData {
  return {
    items: [],
    lastSeq: 0,
    running: false,
    loaded: false,
  };
}

export function createInitialStudioState(
  prefs?: Partial<{
    theme: ThemeMode;
    sidebarCollapsed: boolean;
    inspectorOpen: boolean;
    inspectorTab: InspectorTab;
    splitMode: SplitMode;
  }>,
  initialTarget?: { workspaceKey?: string; threadId?: string },
): StudioState {
  const primaryPane: PaneSelection = initialTarget?.threadId
    ? {
        targetType: 'local',
        workspaceKey: initialTarget.workspaceKey,
        threadId: initialTarget.threadId,
      }
    : { targetType: 'empty', workspaceKey: initialTarget?.workspaceKey };

  return {
    theme: prefs?.theme === 'light' ? 'light' : 'dark',
    sidebarCollapsed: Boolean(prefs?.sidebarCollapsed),
    inspectorOpen: prefs?.inspectorOpen ?? false,
    inspectorTab: prefs?.inspectorTab ?? 'changes',
    splitMode: prefs?.splitMode === 'split' ? 'split' : 'single',
    focusedPaneId: 'primary',
    panes: {
      primary: primaryPane,
      secondary: { targetType: 'empty' },
    },
    daemonStatus: { connected: false },
    workspaces: [],
    workspaceInspects: {},
    threads: [],
    activeThreads: {},
    threadData: {},
    nodes: [],
    remoteSessions: [],
    remoteStreams: {},
    remoteTurnRunning: {},
    remoteReadyResults: {},
    localPermissions: [],
    localQuestions: [],
    assistantApprovals: [],
    remoteApprovals: [],
    tasks: [],
    experiments: [],
    experimentsConfigured: false,
    configStatus: null,
    channels: [],
    serviceStatus: null,
    collapsedWorkspaces: {},
    drafts: {},
    draftImages: {},
    composerTargetNode: { primary: 'local', secondary: 'local' },
    composerFullResult: { primary: false, secondary: false },
    selectedWorkspaceKey: initialTarget?.workspaceKey,
    lastError: null,
  };
}

export type StudioAction =
  | { type: 'SET_THEME'; theme: ThemeMode }
  | { type: 'TOGGLE_SIDEBAR' }
  | { type: 'SET_INSPECTOR_OPEN'; open: boolean }
  | { type: 'SET_INSPECTOR_TAB'; tab: InspectorTab }
  | { type: 'SET_SPLIT_MODE'; mode: SplitMode }
  | { type: 'FOCUS_PANE'; paneId: PaneId }
  | { type: 'SELECT_THREAD_IN_PANE'; paneId?: PaneId; threadId: string; workspaceKey?: string }
  | {
      type: 'SELECT_REMOTE_IN_PANE';
      paneId?: PaneId;
      nodeId: string;
      sessionId: string;
      projectId?: string;
      resultSyncMode?: 'preview' | 'full';
    }
  | { type: 'CLEAR_PANE'; paneId: PaneId }
  | { type: 'TOGGLE_WORKSPACE_COLLAPSED'; workspaceKey: string }
  | { type: 'SELECT_WORKSPACE'; workspaceKey?: string }
  | { type: 'SET_DRAFT'; key: string; value: string }
  | { type: 'ADD_DRAFT_IMAGES'; key: string; images: DraftImageAttachment[] }
  | { type: 'REMOVE_DRAFT_IMAGE'; key: string; imageId: string }
  | { type: 'CLEAR_DRAFT_IMAGES'; key: string }
  | { type: 'SET_COMPOSER_TARGET'; paneId: PaneId; target: string }
  | { type: 'SET_COMPOSER_FULL_RESULT'; paneId: PaneId; enabled: boolean }
  | { type: 'SET_DAEMON_STATUS'; status: DaemonStatus }
  | { type: 'SET_ERROR'; error: string | null }
  | { type: 'SET_WORKSPACES'; workspaces: WorkspaceSummary[] }
  | { type: 'UPSERT_WORKSPACE'; workspace: WorkspaceSummary }
  | { type: 'REMOVE_WORKSPACE'; workspaceKey: string }
  | { type: 'SET_WORKSPACE_INSPECT'; workspaceKey: string; inspect: WorkspaceInspectResult }
  | { type: 'SET_THREADS'; threads: ThreadSummary[] }
  | { type: 'SET_ACTIVE_THREADS'; active: ActiveThreadEntry[] }
  | {
      type: 'HYDRATE_THREAD_HISTORY';
      threadId: string;
      lastSeq: number;
      sourceFormat?: string;
      items: StreamItem[];
    }
  | {
      type: 'APPEND_OPTIMISTIC_USER_ITEM';
      threadId: string;
      text: string;
      images?: DraftImageAttachment[];
      turnId?: string;
    }
  | { type: 'MARK_TOOL_FULL_RESULT'; threadId?: string; key?: string; itemId: string; fullText: string }
  | { type: 'SET_NODES'; nodes: NodeSummary[] }
  | { type: 'SET_REMOTE_SESSIONS'; sessions: RemoteSessionBinding[] }
  | { type: 'INGEST_REMOTE_STREAM'; payload: Record<string, unknown> }
  | { type: 'SET_REMOTE_APPROVALS'; approvals: PendingRemoteApproval[] }
  | { type: 'SET_ASSISTANT_APPROVALS'; approvals: PendingAssistantApproval[] }
  | { type: 'REMOVE_LOCAL_PERMISSION'; requestId: string }
  | { type: 'REMOVE_LOCAL_QUESTION'; requestId: string }
  | { type: 'REMOVE_ASSISTANT_APPROVAL'; requestId: string }
  | { type: 'REMOVE_REMOTE_APPROVAL'; nodeId: string; requestId: string }
  | { type: 'SET_TASKS'; tasks: TaskSummary[] }
  | { type: 'SET_EXPERIMENTS'; jobs: ExperimentJob[]; configured: boolean }
  | { type: 'SET_CONFIG_STATUS'; status: ConfigStatus }
  | { type: 'SET_CHANNELS'; accounts: ChannelAccount[]; hint?: string; error?: string }
  | { type: 'SET_SERVICE_STATUS'; status: GatewayServiceStatus }
  | { type: 'SET_REMOTE_TURN_RUNNING'; nodeId: string; sessionId: string; running: boolean }
  | { type: 'RPC_EVENT'; method: string; params: Record<string, unknown>; rpcId?: number };

function upsertNodes(existing: NodeSummary[], incoming: NodeSummary[]): NodeSummary[] {
  const map = new Map(existing.map((n) => [n.nodeId, n]));
  for (const n of incoming) {
    if (!n.nodeId) continue;
    map.set(n.nodeId, { ...map.get(n.nodeId), ...n });
  }
  return Array.from(map.values());
}

function mapRawNode(raw: unknown): NodeSummary | null {
  if (!raw || typeof raw !== 'object' || Array.isArray(raw)) return null;
  const o = raw as Record<string, unknown>;
  const nodeId = String(o.nodeId ?? o.node_id ?? '');
  if (!nodeId) return null;
  return {
    nodeId,
    label: String(o.label ?? o.nodeLabel ?? nodeId),
    bootId: typeof o.bootId === 'string' ? o.bootId : undefined,
    state: String(o.state ?? 'Offline'),
    alive: typeof o.alive === 'boolean' ? o.alive : undefined,
    online: typeof o.online === 'boolean' ? o.online : undefined,
    acceptingWork: typeof o.acceptingWork === 'boolean' ? o.acceptingWork : undefined,
    lastContactMs: typeof o.lastContactMs === 'number' ? o.lastContactMs : undefined,
    activeWorkers: typeof o.activeWorkers === 'number' ? o.activeWorkers : undefined,
    workerConcurrencyLimit:
      typeof o.workerConcurrencyLimit === 'number' ? o.workerConcurrencyLimit : undefined,
    activeExperiments: typeof o.activeExperiments === 'number' ? o.activeExperiments : undefined,
    reasonCode: typeof o.reasonCode === 'string' ? o.reasonCode : undefined,
  };
}

function statusFromItemPayload(payload: Record<string, unknown>): StreamItem['status'] {
  const raw = String(payload.status ?? '').toLowerCase();
  if (raw === 'pending') return 'pending';
  if (raw === 'running') return 'running';
  if (raw === 'failed' || raw === 'error' || payload.isError === true) return 'failed';
  if (raw === 'declined') return 'declined';
  if (raw === 'cancelled' || raw === 'canceled') return 'cancelled';
  return 'succeeded';
}

export function studioReducer(state: StudioState, action: StudioAction): StudioState {
  switch (action.type) {
    case 'SET_THEME':
      return { ...state, theme: action.theme };
    case 'TOGGLE_SIDEBAR':
      return { ...state, sidebarCollapsed: !state.sidebarCollapsed };
    case 'SET_INSPECTOR_OPEN':
      return { ...state, inspectorOpen: action.open };
    case 'SET_INSPECTOR_TAB':
      return { ...state, inspectorTab: action.tab, inspectorOpen: true };
    case 'SET_SPLIT_MODE':
      return {
        ...state,
        splitMode: action.mode,
        focusedPaneId: action.mode === 'single' ? 'primary' : state.focusedPaneId,
      };
    case 'FOCUS_PANE':
      return { ...state, focusedPaneId: action.paneId };
    case 'SELECT_THREAD_IN_PANE': {
      const targetPane: PaneId =
        action.paneId ?? (state.splitMode === 'split' ? state.focusedPaneId : 'primary');
      return {
        ...state,
        focusedPaneId: targetPane,
        selectedWorkspaceKey: action.workspaceKey ?? state.selectedWorkspaceKey,
        panes: {
          ...state.panes,
          [targetPane]: {
            targetType: 'local',
            threadId: action.threadId,
            workspaceKey: action.workspaceKey,
          },
        },
        composerTargetNode: {
          ...state.composerTargetNode,
          [targetPane]: 'local',
        },
      };
    }
    case 'SELECT_REMOTE_IN_PANE': {
      const targetPane: PaneId =
        action.paneId ?? (state.splitMode === 'split' ? state.focusedPaneId : 'primary');
      return {
        ...state,
        focusedPaneId: targetPane,
        panes: {
          ...state.panes,
          [targetPane]: {
            targetType: 'remote',
            nodeId: action.nodeId,
            sessionId: action.sessionId,
            projectId: action.projectId,
            resultSyncMode: action.resultSyncMode ?? 'preview',
          },
        },
        composerTargetNode: {
          ...state.composerTargetNode,
          [targetPane]: action.nodeId,
        },
      };
    }
    case 'CLEAR_PANE':
      return {
        ...state,
        panes: {
          ...state.panes,
          [action.paneId]: { targetType: 'empty' },
        },
      };
    case 'TOGGLE_WORKSPACE_COLLAPSED':
      return {
        ...state,
        collapsedWorkspaces: {
          ...state.collapsedWorkspaces,
          [action.workspaceKey]: !state.collapsedWorkspaces[action.workspaceKey],
        },
      };
    case 'SELECT_WORKSPACE':
      return { ...state, selectedWorkspaceKey: action.workspaceKey };
    case 'SET_DRAFT':
      return { ...state, drafts: { ...state.drafts, [action.key]: action.value } };
    case 'ADD_DRAFT_IMAGES': {
      const existing = state.draftImages[action.key] ?? [];
      return {
        ...state,
        draftImages: {
          ...state.draftImages,
          [action.key]: [...existing, ...action.images],
        },
      };
    }
    case 'REMOVE_DRAFT_IMAGE': {
      const existing = state.draftImages[action.key] ?? [];
      return {
        ...state,
        draftImages: {
          ...state.draftImages,
          [action.key]: existing.filter((img) => img.id !== action.imageId),
        },
      };
    }
    case 'CLEAR_DRAFT_IMAGES':
      return {
        ...state,
        draftImages: {
          ...state.draftImages,
          [action.key]: [],
        },
      };
    case 'SET_COMPOSER_TARGET':
      return {
        ...state,
        composerTargetNode: { ...state.composerTargetNode, [action.paneId]: action.target },
      };
    case 'SET_COMPOSER_FULL_RESULT':
      return {
        ...state,
        composerFullResult: { ...state.composerFullResult, [action.paneId]: action.enabled },
      };
    case 'SET_DAEMON_STATUS':
      return { ...state, daemonStatus: action.status };
    case 'SET_ERROR':
      return { ...state, lastError: action.error };
    case 'SET_WORKSPACES':
      return { ...state, workspaces: action.workspaces };
    case 'UPSERT_WORKSPACE': {
      const idx = state.workspaces.findIndex((w) => w.workspaceKey === action.workspace.workspaceKey);
      const next = state.workspaces.slice();
      if (idx >= 0) next[idx] = { ...next[idx], ...action.workspace };
      else next.unshift(action.workspace);
      return { ...state, workspaces: next };
    }
    case 'REMOVE_WORKSPACE':
      return {
        ...state,
        workspaces: state.workspaces.filter((w) => w.workspaceKey !== action.workspaceKey),
        selectedWorkspaceKey:
          state.selectedWorkspaceKey === action.workspaceKey ? undefined : state.selectedWorkspaceKey,
      };
    case 'SET_WORKSPACE_INSPECT':
      return {
        ...state,
        workspaceInspects: { ...state.workspaceInspects, [action.workspaceKey]: action.inspect },
      };
    case 'SET_THREADS':
      return { ...state, threads: action.threads };
    case 'SET_ACTIVE_THREADS': {
      const map: Record<string, ActiveThreadEntry> = {};
      for (const entry of action.active) {
        if (entry.threadId) map[entry.threadId] = entry;
      }
      return { ...state, activeThreads: map };
    }
    case 'HYDRATE_THREAD_HISTORY': {
      const prev = state.threadData[action.threadId] ?? emptyThreadRuntime();
      return {
        ...state,
        threadData: {
          ...state.threadData,
          [action.threadId]: {
            ...prev,
            items: action.items,
            lastSeq: action.lastSeq,
            sourceFormat: action.sourceFormat,
            loaded: true,
            error: undefined,
          },
        },
      };
    }
    case 'APPEND_OPTIMISTIC_USER_ITEM': {
      const prev = state.threadData[action.threadId] ?? emptyThreadRuntime();
      const item: StreamItem = {
        id: `user-${Date.now()}-${Math.random().toString(36).slice(2, 6)}`,
        kind: 'user',
        role: 'user',
        turnId: action.turnId,
        text: action.text,
        images: action.images && action.images.length > 0 ? action.images : undefined,
        status: 'succeeded',
        timestampMs: Date.now(),
      };
      return {
        ...state,
        threadData: {
          ...state.threadData,
          [action.threadId]: {
            ...prev,
            items: [...prev.items, item],
            loaded: true,
          },
        },
      };
    }
    case 'MARK_TOOL_FULL_RESULT': {
      if (!action.threadId) return state;
      const td = state.threadData[action.threadId];
      if (!td) return state;
      return {
        ...state,
        threadData: {
          ...state.threadData,
          [action.threadId]: {
            ...td,
            items: td.items.map((it) =>
              it.id === action.itemId || it.toolCallId === action.itemId
                ? { ...it, fullResultText: action.fullText, fullResultLoaded: true }
                : it,
            ),
          },
        },
      };
    }
    case 'SET_NODES':
      return { ...state, nodes: action.nodes };
    case 'SET_REMOTE_SESSIONS':
      return { ...state, remoteSessions: action.sessions };
    case 'INGEST_REMOTE_STREAM': {
      const p = action.payload;
      const nodeId = String(p.nodeId ?? p.node_id ?? '');
      const sessionId = String(p.sessionId ?? p.session_id ?? '');
      if (!nodeId || !sessionId) return state;
      const key = remoteStreamKey(nodeId, sessionId);
      const { state: nextStream } = ingestRemoteStreamBatch(
        state.remoteStreams[key] ?? createRemoteStreamState(),
        p,
      );
      return {
        ...state,
        remoteStreams: {
          ...state.remoteStreams,
          [key]: nextStream,
        },
      };
    }
    case 'SET_REMOTE_APPROVALS':
      return { ...state, remoteApprovals: action.approvals };
    case 'SET_ASSISTANT_APPROVALS':
      return { ...state, assistantApprovals: action.approvals };
    case 'REMOVE_LOCAL_PERMISSION':
      return {
        ...state,
        localPermissions: state.localPermissions.filter((p) => p.requestId !== action.requestId),
      };
    case 'REMOVE_LOCAL_QUESTION':
      return {
        ...state,
        localQuestions: state.localQuestions.filter((q) => q.requestId !== action.requestId),
      };
    case 'REMOVE_ASSISTANT_APPROVAL':
      return {
        ...state,
        assistantApprovals: state.assistantApprovals.filter((a) => a.requestId !== action.requestId),
      };
    case 'REMOVE_REMOTE_APPROVAL':
      return {
        ...state,
        remoteApprovals: state.remoteApprovals.filter(
          (a) => !(a.requestId === action.requestId && (!action.nodeId || a.nodeId === action.nodeId)),
        ),
      };
    case 'SET_TASKS':
      return { ...state, tasks: action.tasks };
    case 'SET_EXPERIMENTS':
      return { ...state, experiments: action.jobs, experimentsConfigured: action.configured };
    case 'SET_CONFIG_STATUS':
      return { ...state, configStatus: action.status };
    case 'SET_CHANNELS':
      return {
        ...state,
        channels: action.accounts,
        channelsHint: action.hint ?? state.channelsHint,
        channelsError: action.error,
      };
    case 'SET_SERVICE_STATUS':
      return { ...state, serviceStatus: action.status };
    case 'SET_REMOTE_TURN_RUNNING':
      return {
        ...state,
        remoteTurnRunning: {
          ...state.remoteTurnRunning,
          [remoteStreamKey(action.nodeId, action.sessionId)]: action.running,
        },
      };
    case 'RPC_EVENT':
      return reduceRpcEvent(state, action.method, action.params, action.rpcId);
    default:
      return state;
  }
}

function reduceRpcEvent(
  state: StudioState,
  method: string,
  params: Record<string, unknown>,
  rpcId?: number,
): StudioState {
  switch (method) {
    case 'workspace/updated': {
      const ws = params.workspace as WorkspaceSummary | undefined;
      if (ws?.workspaceKey) {
        return studioReducer(state, { type: 'UPSERT_WORKSPACE', workspace: ws });
      }
      if (Array.isArray(params.workspaces)) {
        return { ...state, workspaces: params.workspaces as WorkspaceSummary[] };
      }
      return state;
    }

    case 'thread/started': {
      const threadId = String(params.threadId ?? '');
      if (!threadId) return state;
      const cwd = typeof params.cwd === 'string' ? params.cwd : undefined;
      const exists = state.threads.some((t) => t.threadId === threadId);
      const nextThreads = exists
        ? state.threads
        : [
            {
              threadId,
              cwd,
              active: true,
              turnRunning: false,
              updatedAtMs: Date.now(),
              createdAtMs: Date.now(),
            },
            ...state.threads,
          ];
      return {
        ...state,
        threads: nextThreads,
        activeThreads: {
          ...state.activeThreads,
          [threadId]: {
            threadId,
            cwd,
            turnRunning: false,
            pendingApprovals: 0,
          },
        },
      };
    }

    case 'thread/updated': {
      const threadId = String(params.threadId ?? '');
      if (!threadId) return state;
      const updated = state.threads.map((t) =>
        t.threadId === threadId
          ? {
              ...t,
              title: typeof params.title === 'string' ? params.title : t.title,
              updatedAtMs: Date.now(),
            }
          : t,
      );
      return { ...state, threads: updated };
    }

    case 'thread/deleted': {
      const threadId = String(params.threadId ?? '');
      if (!threadId) return state;
      const nextActive = { ...state.activeThreads };
      delete nextActive[threadId];
      return {
        ...state,
        threads: state.threads.filter((t) => t.threadId !== threadId),
        activeThreads: nextActive,
      };
    }

    case 'thread/stopped': {
      const threadId = String(params.threadId ?? '');
      if (!threadId) return state;
      const nextActive = { ...state.activeThreads };
      delete nextActive[threadId];
      const td = state.threadData[threadId];
      return {
        ...state,
        activeThreads: nextActive,
        threadData: td
          ? { ...state.threadData, [threadId]: { ...td, running: false } }
          : state.threadData,
      };
    }

    case 'turn/started': {
      const threadId = String(params.threadId ?? '');
      const turnId = String(params.turnId ?? '');
      if (!threadId) return state;
      const prev = state.threadData[threadId] ?? emptyThreadRuntime();
      return {
        ...state,
        activeThreads: {
          ...state.activeThreads,
          [threadId]: {
            ...(state.activeThreads[threadId] ?? { threadId }),
            turnRunning: true,
            turnId,
          },
        },
        threadData: {
          ...state.threadData,
          [threadId]: { ...prev, running: true, turnId, error: undefined },
        },
      };
    }

    case 'turn/completed': {
      const threadId = String(params.threadId ?? '');
      if (!threadId) return state;
      const prev = state.threadData[threadId] ?? emptyThreadRuntime();
      const usage =
        params.usage && typeof params.usage === 'object'
          ? (params.usage as TurnUsage)
          : prev.usage;
      const errorMsg = typeof params.error === 'string' ? params.error : undefined;
      return {
        ...state,
        activeThreads: {
          ...state.activeThreads,
          [threadId]: {
            ...(state.activeThreads[threadId] ?? { threadId }),
            turnRunning: false,
          },
        },
        threadData: {
          ...state.threadData,
          [threadId]: { ...prev, running: false, usage, error: errorMsg },
        },
      };
    }

    case 'turn/usage': {
      const threadId = String(params.threadId ?? '');
      if (!threadId) return state;
      const prev = state.threadData[threadId] ?? emptyThreadRuntime();
      return {
        ...state,
        threadData: {
          ...state.threadData,
          [threadId]: {
            ...prev,
            usage: (params.usage as TurnUsage) ?? prev.usage,
            model: typeof params.model === 'string' ? params.model : prev.model,
          },
        },
      };
    }

    case 'turn/context': {
      const threadId = String(params.threadId ?? '');
      if (!threadId) return state;
      const prev = state.threadData[threadId] ?? emptyThreadRuntime();
      return {
        ...state,
        threadData: {
          ...state.threadData,
          [threadId]: {
            ...prev,
            context: (params.context as ContextPressure) ?? prev.context,
          },
        },
      };
    }

    case 'item/started': {
      const threadId = String(params.threadId ?? '');
      const turnId = String(params.turnId ?? '');
      const rawItem = params.item as Record<string, unknown> | undefined;
      if (!threadId || !rawItem) return state;
      const itemId = String(rawItem.id ?? `item-${Date.now()}`);
      const itemType = String(rawItem.type ?? 'tool').toLowerCase();
      const diff = parseDiffTable(rawItem.diff);
      const prev = state.threadData[threadId] ?? emptyThreadRuntime();

      let kind: StreamItem['kind'] = 'tool';
      if (itemType === 'text' || itemType === 'assistant' || itemType === 'message') kind = 'assistant';
      else if (itemType === 'user') kind = 'user';
      else if (itemType === 'thinking') kind = 'thinking';
      else if (itemType === 'command') kind = 'command';
      else if (itemType === 'diff' || diff) kind = 'diff';

      const newItem: StreamItem = {
        id: itemId,
        kind,
        role: kind === 'user' ? 'user' : kind === 'assistant' ? 'assistant' : undefined,
        turnId,
        toolName: String(rawItem.toolName ?? rawItem.tool ?? rawItem.name ?? itemType),
        toolCallId: String(rawItem.toolUseId ?? rawItem.toolCallId ?? itemId),
        sessionId: threadId,
        text: typeof rawItem.text === 'string' ? rawItem.text : '',
        input:
          rawItem.input && typeof rawItem.input === 'object'
            ? (rawItem.input as Record<string, unknown>)
            : typeof rawItem.command === 'string'
              ? { command: rawItem.command }
              : null,
        diff,
        status: 'running',
        startedAtMs:
          typeof rawItem.startedAtMs === 'number' ? rawItem.startedAtMs : Date.now(),
      };

      const existingIdx = prev.items.findIndex((i) => i.id === itemId);
      const nextItems = prev.items.slice();
      if (existingIdx >= 0) nextItems[existingIdx] = { ...nextItems[existingIdx], ...newItem };
      else nextItems.push(newItem);

      return {
        ...state,
        threadData: {
          ...state.threadData,
          [threadId]: { ...prev, items: nextItems, loaded: true },
        },
      };
    }

    case 'item/delta': {
      const threadId = String(params.threadId ?? '');
      const itemId = String(params.itemId ?? '');
      const delta = typeof params.delta === 'string' ? params.delta : '';
      if (!threadId || !itemId || !delta) return state;
      const prev = state.threadData[threadId] ?? emptyThreadRuntime();
      const idx = prev.items.findIndex((i) => i.id === itemId);
      const nextItems = prev.items.slice();
      if (idx >= 0) {
        const cur = nextItems[idx];
        if (cur.kind === 'tool' || cur.kind === 'command') {
          nextItems[idx] = { ...cur, resultText: (cur.resultText ?? '') + delta };
        } else {
          nextItems[idx] = { ...cur, text: cur.text + delta };
        }
      } else {
        nextItems.push({
          id: itemId,
          kind: 'assistant',
          role: 'assistant',
          turnId: typeof params.turnId === 'string' ? params.turnId : undefined,
          text: delta,
          status: 'running',
          startedAtMs: Date.now(),
        });
      }
      return {
        ...state,
        threadData: {
          ...state.threadData,
          [threadId]: { ...prev, items: nextItems, loaded: true },
        },
      };
    }

    case 'item/completed': {
      const threadId = String(params.threadId ?? '');
      const rawItem = params.item as Record<string, unknown> | undefined;
      if (!threadId || !rawItem) return state;
      const itemId = String(rawItem.id ?? '');
      const prev = state.threadData[threadId] ?? emptyThreadRuntime();
      const idx = prev.items.findIndex((i) => i.id === itemId);
      const diff = parseDiffTable(rawItem.diff);
      const status = statusFromItemPayload(rawItem);
      const resultText =
        typeof rawItem.resultText === 'string'
          ? rawItem.resultText
          : typeof rawItem.result === 'string'
            ? rawItem.result
            : typeof rawItem.output === 'string'
              ? rawItem.output
              : undefined;
      const nextItems = prev.items.slice();
      if (idx >= 0) {
        const cur = nextItems[idx];
        nextItems[idx] = {
          ...cur,
          text: typeof rawItem.text === 'string' && rawItem.text ? rawItem.text : cur.text,
          resultText: resultText ?? cur.resultText,
          resultId: typeof rawItem.resultId === 'string' ? rawItem.resultId : cur.resultId,
          isError: status === 'failed' || Boolean(rawItem.isError),
          errorCode: typeof rawItem.errorCode === 'string' ? rawItem.errorCode : cur.errorCode,
          exitCode: typeof rawItem.exitCode === 'number' ? rawItem.exitCode : cur.exitCode,
          diff: diff ?? cur.diff,
          status,
          endedAtMs:
            typeof rawItem.endedAtMs === 'number' ? rawItem.endedAtMs : Date.now(),
        };
      } else {
        nextItems.push({
          id: itemId || `done-${Date.now()}`,
          kind: diff ? 'diff' : 'tool',
          toolName: String(rawItem.toolName ?? rawItem.tool ?? 'tool'),
          text: typeof rawItem.text === 'string' ? rawItem.text : '',
          resultText,
          diff,
          isError: status === 'failed',
          status,
          endedAtMs: Date.now(),
        });
      }
      return {
        ...state,
        threadData: {
          ...state.threadData,
          [threadId]: { ...prev, items: nextItems, loaded: true },
        },
      };
    }

    case 'permission/request': {
      const requestId = String(params.requestId ?? '');
      const threadId = String(params.threadId ?? '');
      if (!requestId) return state;
      if (state.localPermissions.some((p) => p.requestId === requestId)) return state;
      const req: PendingPermissionRequest = {
        source: 'local_permission',
        requestId,
        rpcId,
        threadId,
        turnId: typeof params.turnId === 'string' ? params.turnId : undefined,
        tool: String(params.tool ?? params.toolName ?? 'tool'),
        toolUseId: typeof params.toolUseId === 'string' ? params.toolUseId : undefined,
        reason: typeof params.reason === 'string' ? params.reason : undefined,
        input:
          params.input && typeof params.input === 'object'
            ? (params.input as Record<string, unknown>)
            : undefined,
        createdAtMs: Date.now(),
      };
      return { ...state, localPermissions: [req, ...state.localPermissions] };
    }

    case 'permission/resolved': {
      const requestId = String(params.requestId ?? '');
      if (!requestId) return state;
      return {
        ...state,
        localPermissions: state.localPermissions.filter((p) => p.requestId !== requestId),
        localQuestions: state.localQuestions.filter((q) => q.requestId !== requestId),
      };
    }

    case 'user/ask': {
      const requestId = String(params.requestId ?? '');
      const threadId = String(params.threadId ?? '');
      if (!requestId) return state;
      if (state.localQuestions.some((q) => q.requestId === requestId)) return state;
      const rawOpts = Array.isArray(params.options) ? params.options : [];
      const options = rawOpts
        .filter((o): o is Record<string, unknown> => Boolean(o && typeof o === 'object'))
        .map((o) => ({
          label: String(o.label ?? ''),
          description: typeof o.description === 'string' ? o.description : undefined,
        }))
        .filter((o) => o.label);
      const q: PendingUserAsk = {
        source: 'local_ask',
        requestId,
        rpcId,
        threadId,
        turnId: typeof params.turnId === 'string' ? params.turnId : undefined,
        header: typeof params.header === 'string' ? params.header : undefined,
        question: String(params.question ?? ''),
        options,
        multiSelect: Boolean(params.multiSelect),
        createdAtMs: Date.now(),
      };
      return { ...state, localQuestions: [q, ...state.localQuestions] };
    }

    case 'assistant/approval/request': {
      const requestId = String(params.requestId ?? '');
      if (!requestId) return state;
      if (state.assistantApprovals.some((a) => a.requestId === requestId)) return state;
      const req: PendingAssistantApproval = {
        source: 'assistant_approval',
        requestId,
        jobId: typeof params.jobId === 'string' ? params.jobId : undefined,
        occurrenceId: typeof params.occurrenceId === 'string' ? params.occurrenceId : undefined,
        toolUseId: typeof params.toolUseId === 'string' ? params.toolUseId : undefined,
        toolName: String(params.toolName ?? params.tool ?? 'tool'),
        inputPreview: typeof params.inputPreview === 'string' ? params.inputPreview : undefined,
        timeoutMs: typeof params.timeoutMs === 'number' ? params.timeoutMs : undefined,
        createdAtMs: typeof params.createdAtMs === 'number' ? params.createdAtMs : Date.now(),
      };
      return { ...state, assistantApprovals: [req, ...state.assistantApprovals] };
    }

    case 'assistant/approval/resolved': {
      const requestId = String(params.requestId ?? '');
      if (!requestId) return state;
      return {
        ...state,
        assistantApprovals: state.assistantApprovals.filter((a) => a.requestId !== requestId),
      };
    }

    case 'node/status':
    case 'assistant/node/status': {
      const rawNodes = Array.isArray(params.nodes)
        ? params.nodes
        : params.node && typeof params.node === 'object'
          ? [params.node]
          : [];
      const mapped = rawNodes.map(mapRawNode).filter((n): n is NodeSummary => n !== null);
      if (params.replace === true) {
        return { ...state, nodes: mapped };
      }
      return mapped.length > 0 ? { ...state, nodes: upsertNodes(state.nodes, mapped) } : state;
    }

    case 'remote/ui_event': {
      return studioReducer(state, { type: 'INGEST_REMOTE_STREAM', payload: params });
    }

    case 'remote/approval_requested': {
      const nodeId = String(params.nodeId ?? '');
      const mat = params.material as Record<string, unknown> | undefined;
      if (!mat || typeof mat !== 'object') return state;
      const requestId = String(mat.requestId ?? '');
      if (!requestId) return state;
      if (
        state.remoteApprovals.some(
          (a) => a.requestId === requestId && a.nodeId === nodeId,
        )
      ) {
        return state;
      }
      const approval: PendingRemoteApproval = {
        source: 'remote_approval',
        nodeId,
        requestId,
        recordedAtMs: typeof params.recordedAtMs === 'number' ? params.recordedAtMs : Date.now(),
        material: {
          requestId,
          sessionId: String(mat.sessionId ?? ''),
          toolName: String(mat.toolName ?? 'tool'),
          toolClass: String(mat.toolClass ?? 'custom'),
          argumentsSha256: String(mat.argumentsSha256 ?? ''),
          policyVersion: String(mat.policyVersion ?? ''),
          expiresAtMs: typeof mat.expiresAtMs === 'number' ? mat.expiresAtMs : undefined,
          summaryFields:
            mat.summaryFields && typeof mat.summaryFields === 'object'
              ? (mat.summaryFields as Record<string, string>)
              : undefined,
          truncated: Boolean(mat.truncated),
          redacted: Boolean(mat.redacted),
          requiresLocalFallback: Boolean(mat.requiresLocalFallback),
          fallbackReason: typeof mat.fallbackReason === 'string' ? mat.fallbackReason : undefined,
        },
      };
      return { ...state, remoteApprovals: [approval, ...state.remoteApprovals] };
    }

    case 'remote/approval_resolved': {
      const requestId = String(params.requestId ?? '');
      const nodeId = String(params.nodeId ?? '');
      if (!requestId) return state;
      return {
        ...state,
        remoteApprovals: state.remoteApprovals.filter(
          (a) => !(a.requestId === requestId && (!nodeId || a.nodeId === nodeId)),
        ),
      };
    }

    case 'remote/result_ready': {
      const nodeId = String(params.nodeId ?? '');
      const sessionId = String(params.sessionId ?? '');
      const toolCallId = String(params.toolCallId ?? '');
      const resultId = String(params.resultId ?? '');
      const readyKey = `${nodeId}::${sessionId}::${toolCallId}::${resultId}`;
      return {
        ...state,
        remoteReadyResults: { ...state.remoteReadyResults, [readyKey]: true },
      };
    }

    default:
      return state;
  }
}

export function extractRemoteApprovals(rawList: unknown[]): PendingRemoteApproval[] {
  const out: PendingRemoteApproval[] = [];
  for (const entry of rawList) {
    if (!entry || typeof entry !== 'object') continue;
    const o = entry as Record<string, unknown>;
    if (o.resolved === true) continue;
    const mat = o.material as Record<string, unknown> | undefined;
    if (!mat || typeof mat !== 'object') continue;
    const requestId = String(mat.requestId ?? '');
    if (!requestId) continue;
    out.push({
      source: 'remote_approval',
      nodeId: String(o.nodeId ?? ''),
      requestId,
      recordedAtMs: typeof o.recordedAtMs === 'number' ? o.recordedAtMs : Date.now(),
      material: {
        requestId,
        sessionId: String(mat.sessionId ?? ''),
        toolName: String(mat.toolName ?? 'tool'),
        toolClass: String(mat.toolClass ?? 'custom'),
        argumentsSha256: String(mat.argumentsSha256 ?? ''),
        policyVersion: String(mat.policyVersion ?? ''),
        expiresAtMs: typeof mat.expiresAtMs === 'number' ? mat.expiresAtMs : undefined,
        summaryFields:
          mat.summaryFields && typeof mat.summaryFields === 'object'
            ? (mat.summaryFields as Record<string, string>)
            : undefined,
        truncated: Boolean(mat.truncated),
        redacted: Boolean(mat.redacted),
        requiresLocalFallback: Boolean(mat.requiresLocalFallback),
        fallbackReason: typeof mat.fallbackReason === 'string' ? mat.fallbackReason : undefined,
      },
    });
  }
  return out;
}

export function extractAssistantApprovals(rawList: unknown[]): PendingAssistantApproval[] {
  const out: PendingAssistantApproval[] = [];
  for (const entry of rawList) {
    if (!entry || typeof entry !== 'object') continue;
    const o = entry as Record<string, unknown>;
    const requestId = String(o.requestId ?? '');
    if (!requestId) continue;
    out.push({
      source: 'assistant_approval',
      requestId,
      jobId: typeof o.jobId === 'string' ? o.jobId : undefined,
      occurrenceId: typeof o.occurrenceId === 'string' ? o.occurrenceId : undefined,
      toolUseId: typeof o.toolUseId === 'string' ? o.toolUseId : undefined,
      toolName: String(o.toolName ?? o.tool ?? 'tool'),
      inputPreview: typeof o.inputPreview === 'string' ? o.inputPreview : undefined,
      timeoutMs: typeof o.timeoutMs === 'number' ? o.timeoutMs : undefined,
      createdAtMs: typeof o.createdAtMs === 'number' ? o.createdAtMs : Date.now(),
    });
  }
  return out;
}
