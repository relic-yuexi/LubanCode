import type {
  ActiveThreadEntry,
  ApprovalModeValue,
  ContextPressure,
  DiffRow,
  DiffTable,
  DraftFileAttachment,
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
  SubagentChildTool,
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

export function normalizeApprovalMode(raw?: string | null): ApprovalModeValue {
  const v = (raw || '').trim().toLowerCase();
  if (v === 'yolo') return 'yolo';
  if (v === 'accept_edits' || v === 'auto_edit') return 'accept_edits';
  if (v === 'auto') return 'auto';
  return 'default';
}

export function isSubagentToolName(toolName?: string | null): boolean {
  const n = (toolName || '').trim().toLowerCase();
  return n === 'agent' || n === 'subagent' || n === 'task' || n === 'spawn_subagent';
}

export function extractSubagentMeta(input: StreamItem['input']): {
  title: string;
  agentType: string;
  prompt: string;
  background: boolean;
} {
  if (!input || typeof input !== 'object') {
    return {
      title: typeof input === 'string' ? input.slice(0, 80) : '',
      agentType: 'general-purpose',
      prompt: typeof input === 'string' ? input : '',
      background: false,
    };
  }
  const obj = input as Record<string, unknown>;
  const rawType =
    (typeof obj.agent_type === 'string' && obj.agent_type) ||
    (typeof obj.subagent_type === 'string' && obj.subagent_type) ||
    (typeof obj.role === 'string' && obj.role) ||
    (typeof obj.type === 'string' && obj.type) ||
    'general-purpose';
  const prompt =
    (typeof obj.prompt === 'string' && obj.prompt) ||
    (typeof obj.task === 'string' && obj.task) ||
    (typeof obj.instruction === 'string' && obj.instruction) ||
    '';
  const firstPromptLine = prompt.trim().split('\n')[0]?.slice(0, 72) || '';
  const title =
    (typeof obj.title === 'string' && obj.title.trim()) ||
    (typeof obj.description === 'string' && obj.description.trim()) ||
    firstPromptLine ||
    '子代理任务';
  const background = obj.background === true || obj.run_in_background === true;
  return { title, agentType: rawType, prompt, background };
}

export function parseSubagentCountsFromResult(resultText?: string): {
  steps?: number;
  tools?: number;
} {
  if (!resultText) return {};
  const stepMatch = resultText.match(/(\d+)\s*(?:steps?|步)/i);
  const toolMatch = resultText.match(/(\d+)\s*(?:tool(?:\s*calls?|s)?|次工具|个工具|工具)/i);
  return {
    steps: stepMatch ? Number(stepMatch[1]) : undefined,
    tools: toolMatch ? Number(toolMatch[1]) : undefined,
  };
}

export function formatCompactTokenCount(tokens: number): string {
  if (!Number.isFinite(tokens) || tokens <= 0) return '0';
  if (tokens >= 1_000_000) {
    const m = tokens / 1_000_000;
    return `${m >= 10 ? Math.round(m) : Number(m.toFixed(1))}M`;
  }
  if (tokens >= 1_000) {
    const k = tokens / 1_000;
    return `${k >= 100 ? Math.round(k) : Number(k.toFixed(1))}k`;
  }
  return String(Math.round(tokens));
}

export interface ContextRingMetrics {
  usedTokens: number;
  limitTokens: number;
  ratio: number; // 0..1
  percent: number; // 0..100
  level: 'normal' | 'warn' | 'critical';
}

export function computeContextMetrics(
  threadData?: ThreadRuntimeData,
  configStatus?: ConfigStatus | null,
): ContextRingMetrics {
  const ctx = threadData?.context;
  const fallbackLimit =
    (typeof configStatus?.contextWindowTokens === 'number' &&
      configStatus.contextWindowTokens > 0 &&
      configStatus.contextWindowTokens) ||
    256_000;

  const limitTokens =
    (typeof ctx?.limitTokens === 'number' && ctx.limitTokens > 0 && ctx.limitTokens) ||
    (typeof ctx?.windowTokens === 'number' && ctx.windowTokens > 0 && ctx.windowTokens) ||
    fallbackLimit;

  let usedTokens = 0;
  if (typeof ctx?.usedTokens === 'number' && ctx.usedTokens > 0) {
    usedTokens = ctx.usedTokens;
  } else if (typeof ctx?.projectedTokens === 'number' && ctx.projectedTokens > 0) {
    usedTokens = ctx.projectedTokens;
  } else if (threadData?.usage) {
    const u = threadData.usage;
    const total =
      Math.max(0, u.inputTokens ?? 0) +
      Math.max(0, u.cacheReadTokens ?? 0) +
      Math.max(0, u.cacheCreationTokens ?? 0) +
      Math.max(0, u.outputTokens ?? 0);
    if (total > 0) {
      usedTokens = total;
    }
  }

  const rawRatio =
    typeof ctx?.ratio === 'number' && ctx.ratio > 0 && usedTokens > 0
      ? ctx.ratio
      : limitTokens > 0
        ? usedTokens / limitTokens
        : 0;
  const ratio = Math.max(0, Math.min(1, rawRatio));
  const percent = Math.max(0, Math.min(100, Math.round(ratio * 100)));
  const level: ContextRingMetrics['level'] =
    percent >= 90 ? 'critical' : percent >= 72 ? 'warn' : 'normal';

  return {
    usedTokens,
    limitTokens,
    ratio,
    percent,
    level,
  };
}

export function formatPromptWithFileAttachments(
  userText: string,
  files: DraftFileAttachment[],
): string {
  if (!files || files.length === 0) return userText;
  const blocks: string[] = [];
  for (const file of files) {
    const header =
      file.source === 'workspace'
        ? `<attached_file path="${file.path}"${file.truncated ? ' truncated="true"' : ''}>`
        : `<attached_local_file name="${file.path}"${file.truncated ? ' truncated="true"' : ''}>`;
    const footer =
      file.source === 'workspace' ? '</attached_file>' : '</attached_local_file>';
    if (typeof file.content === 'string' && file.content.length > 0) {
      blocks.push(`${header}\n${file.content}\n${footer}`);
    } else {
      blocks.push(`[附加工作区文件: @${file.path}]`);
    }
  }
  const trimmed = userText.trim();
  return trimmed ? `${blocks.join('\n\n')}\n\n${trimmed}` : blocks.join('\n\n');
}

export function extractContextFromSummary(raw: unknown): ContextPressure | undefined {
  if (!raw || typeof raw !== 'object' || Array.isArray(raw)) return undefined;
  const summary = raw as Record<string, unknown>;
  const used =
    typeof summary.estimatedContextTokens === 'number'
      ? summary.estimatedContextTokens
      : typeof summary.contextTokensAfter === 'number'
        ? summary.contextTokensAfter
        : undefined;
  const limit =
    typeof summary.windowTokens === 'number' && summary.windowTokens > 0
      ? summary.windowTokens
      : undefined;
  if (used === undefined && limit === undefined) return undefined;
  const u = used ?? 0;
  const l = limit ?? 256_000;
  return {
    usedTokens: u,
    limitTokens: l,
    ratio: l > 0 ? u / l : 0,
    phase: 'history_summary',
  };
}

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
      externalActive: !active && Boolean(t.externalActive || t.locked),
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

export interface EnsureThreadResumedResult {
  resumed: boolean;
  threadId: string;
  forkedFromLocked: boolean;
  lastSeq?: number;
  sourceFormat?: string;
  items?: StreamItem[];
  context?: ContextPressure;
}

export async function ensureThreadResumedBeforeTurn(opts: {
  threadId: string;
  isActive: boolean;
  rpc: (method: string, params: Record<string, unknown>) => Promise<unknown>;
}): Promise<EnsureThreadResumedResult> {
  if (opts.isActive) {
    return { resumed: false, threadId: opts.threadId, forkedFromLocked: false };
  }
  try {
    const raw = await opts.rpc('thread/resume', {
      threadId: opts.threadId,
      startExecution: true,
    });
    const res = raw && typeof raw === 'object' ? (raw as Record<string, unknown>) : {};
    const effectiveThreadId =
      typeof res.resumedThreadId === 'string' && res.resumedThreadId
        ? res.resumedThreadId
        : opts.threadId;
    const forkedFromLocked = res.forkedFromLocked === true;
    const items = Array.isArray(res.items)
      ? mapHistoryItemsToStream(effectiveThreadId, res.items)
      : undefined;
    const context = extractContextFromSummary(res.contextSummary);
    return {
      resumed: true,
      threadId: effectiveThreadId,
      forkedFromLocked,
      lastSeq: typeof res.lastSeq === 'number' ? res.lastSeq : undefined,
      sourceFormat: typeof res.sourceFormat === 'string' ? res.sourceFormat : undefined,
      items,
      context,
    };
  } catch (err) {
    const msg = err instanceof Error ? err.message : String(err);
    if (msg.includes('active_thread')) {
      return { resumed: false, threadId: opts.threadId, forkedFromLocked: false };
    }
    throw err;
  }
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
  opts?: { externalActive?: boolean },
): StreamItem[] {
  const items: StreamItem[] = [];
  const toolIndexByCallId = new Map<string, number>();
  const resolvedCallIds = new Set<string>();

  for (let idx = 0; idx < entries.length; idx++) {
    const raw = entries[idx];
    if (!raw || typeof raw !== 'object' || Array.isArray(raw)) continue;
    const entry = raw as Record<string, unknown>;
    const seq = typeof entry.seq === 'number' ? entry.seq : idx + 1;
    const msgKey =
      typeof entry.messageId === 'string' && entry.messageId ? entry.messageId : `seq-${seq}`;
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
        id: `msg-${msgKey}`,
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
          id: `hist-${msgKey}-${bi}`,
          kind: role === 'user' ? 'user' : 'assistant',
          role: role === 'user' ? 'user' : 'assistant',
          text: block.text,
          status: 'succeeded',
        });
      } else if (bType === 'thinking' && typeof block.text === 'string' && block.text) {
        items.push({
          id: `think-${msgKey}-${bi}`,
          kind: 'thinking',
          text: block.text,
          status: 'succeeded',
        });
      } else if (bType === 'tool_use') {
        const callId = String(block.id ?? `call-${msgKey}-${bi}`);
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
        if (callId) {
          resolvedCallIds.add(callId);
        }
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
          const prevTool = items[existingIdx];
          const parsedCounts = isSubagentToolName(prevTool.toolName)
            ? parseSubagentCountsFromResult(resultText)
            : {};
          items[existingIdx] = {
            ...prevTool,
            resultText,
            resultId: resultId || prevTool.resultId,
            isError,
            status: isError ? 'failed' : 'succeeded',
            diff: parseDiffTable(block.diff) ?? prevTool.diff,
            subagentSteps: prevTool.subagentSteps ?? parsedCounts.steps,
            subagentTools: prevTool.subagentTools ?? parsedCounts.tools,
          };
        } else {
          items.push({
            id: callId || `tret-${msgKey}-${bi}`,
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

  // If the session is currently active in an external CLI process, any trailing
  // unresolved tool_use items after the last user/assistant message are still running.
  if (opts?.externalActive) {
    for (let i = items.length - 1; i >= 0; i--) {
      const it = items[i];
      if (it.kind === 'user' || it.kind === 'assistant' || it.kind === 'notice') {
        break;
      }
      if (
        (it.kind === 'tool' || it.kind === 'command' || it.kind === 'diff') &&
        it.toolCallId &&
        !resolvedCallIds.has(it.toolCallId)
      ) {
        items[i] = { ...it, status: 'running' };
      }
    }
  }

  return items;
}

export type DisplayStreamSegment =
  | { kind: 'item'; id: string; item: StreamItem }
  | {
      kind: 'tool_group';
      id: string;
      items: StreamItem[];
      toolCount: number;
      thinkingCount: number;
    };

export function isToolStreamItem(item: StreamItem): boolean {
  if (item.kind === 'tool' || item.kind === 'command') return true;
  if (item.kind === 'diff') {
    return true;
  }
  return false;
}

export function groupStreamItemsForDisplay(items: StreamItem[]): DisplayStreamSegment[] {
  const segments: DisplayStreamSegment[] = [];
  let buffer: StreamItem[] = [];

  const flushBuffer = () => {
    if (buffer.length === 0) return;
    let toolCount = 0;
    let thinkingCount = 0;
    let firstToolId = '';
    for (const it of buffer) {
      if (isToolStreamItem(it)) {
        toolCount++;
        if (!firstToolId) firstToolId = it.id;
      } else if (it.kind === 'thinking') {
        thinkingCount++;
      }
    }
    if (toolCount === 0) {
      for (const it of buffer) {
        segments.push({ kind: 'item', id: it.id, item: it });
      }
    } else {
      segments.push({
        kind: 'tool_group',
        id: `tgroup-${firstToolId || buffer[0].id}`,
        items: buffer,
        toolCount,
        thinkingCount,
      });
    }
    buffer = [];
  };

  for (const item of items) {
    if (isToolStreamItem(item) || item.kind === 'thinking') {
      buffer.push(item);
    } else {
      flushBuffer();
      segments.push({ kind: 'item', id: item.id, item });
    }
  }
  flushBuffer();

  return segments;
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
    showContextRing: boolean;
    sidebarCollapsed: boolean;
    inspectorOpen: boolean;
    inspectorTab: InspectorTab;
    splitMode: SplitMode;
    approvalMode: ApprovalModeValue | string;
    reasoningEffort: string;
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

  const initialApproval = normalizeApprovalMode(prefs?.approvalMode);
  const initialEffort = typeof prefs?.reasoningEffort === 'string' ? prefs.reasoningEffort : '';

  return {
    theme: prefs?.theme === 'light' ? 'light' : 'dark',
    showContextRing: prefs?.showContextRing ?? true,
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
    hiddenWorkspaceKeys: [],
    hiddenWorkspacePaths: [],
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
    draftFiles: {},
    composerTargetNode: { primary: 'local', secondary: 'local' },
    composerFullResult: { primary: false, secondary: false },
    composerApprovalMode: { primary: initialApproval, secondary: initialApproval },
    composerReasoningEffort: { primary: initialEffort, secondary: initialEffort },
    selectedWorkspaceKey: initialTarget?.workspaceKey,
    lastError: null,
  };
}

export type StudioAction =
  | { type: 'SET_THEME'; theme: ThemeMode }
  | { type: 'SET_SHOW_CONTEXT_RING'; show: boolean }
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
  | { type: 'ADD_DRAFT_FILES'; key: string; files: DraftFileAttachment[] }
  | { type: 'REMOVE_DRAFT_FILE'; key: string; fileId: string }
  | { type: 'CLEAR_DRAFT_FILES'; key: string }
  | { type: 'SET_COMPOSER_TARGET'; paneId: PaneId; target: string }
  | { type: 'SET_COMPOSER_FULL_RESULT'; paneId: PaneId; enabled: boolean }
  | { type: 'SET_COMPOSER_APPROVAL_MODE'; paneId?: PaneId; mode: ApprovalModeValue }
  | { type: 'SET_COMPOSER_REASONING_EFFORT'; paneId?: PaneId; effort: string }
  | { type: 'SET_DAEMON_STATUS'; status: DaemonStatus }
  | { type: 'SET_ERROR'; error: string | null }
  | {
      type: 'SET_WORKSPACES';
      workspaces: WorkspaceSummary[];
      hiddenWorkspaceKeys?: string[];
      hiddenWorkspacePaths?: string[];
    }
  | { type: 'UPSERT_WORKSPACE'; workspace: WorkspaceSummary }
  | { type: 'REMOVE_WORKSPACE'; workspaceKey: string; rootPath?: string }
  | { type: 'SET_WORKSPACE_INSPECT'; workspaceKey: string; inspect: WorkspaceInspectResult }
  | { type: 'SET_THREADS'; threads: ThreadSummary[] }
  | { type: 'REMOVE_THREAD'; threadId: string }
  | { type: 'SET_ACTIVE_THREADS'; active: ActiveThreadEntry[] }
  | {
      type: 'HYDRATE_THREAD_HISTORY';
      threadId: string;
      lastSeq: number;
      sourceFormat?: string;
      items: StreamItem[];
      context?: ContextPressure;
      background?: boolean;
    }
  | {
      type: 'APPEND_OPTIMISTIC_USER_ITEM';
      threadId: string;
      text: string;
      images?: DraftImageAttachment[];
      files?: DraftFileAttachment[];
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
  if (payload.cancelled === true) return 'cancelled';
  const raw = String(payload.status ?? '').toLowerCase();
  if (raw === 'pending') return 'pending';
  if (raw === 'running') return 'running';
  if (raw === 'failed' || raw === 'error' || payload.isError === true) return 'failed';
  if (raw === 'declined') return 'declined';
  if (raw === 'cancelled' || raw === 'canceled') return 'cancelled';
  return 'succeeded';
}

function summarizeSubagentChildInput(rawInput: unknown): string | undefined {
  if (!rawInput) return undefined;
  if (typeof rawInput === 'string') return rawInput.slice(0, 80);
  if (typeof rawInput !== 'object' || Array.isArray(rawInput)) return undefined;
  const obj = rawInput as Record<string, unknown>;
  for (const key of [
    'path',
    'file_path',
    'filePath',
    'command',
    'pattern',
    'query',
    'url',
    'title',
    'description',
  ]) {
    const val = obj[key];
    if (typeof val === 'string' && val.trim()) {
      return val.trim().split('\n')[0].slice(0, 80);
    }
  }
  return undefined;
}

function findParentSubagentIndex(items: StreamItem[], parentItemId?: string): number {
  if (parentItemId) {
    const direct = items.findIndex((i) => i.id === parentItemId);
    if (direct >= 0) return direct;
  }
  for (let i = items.length - 1; i >= 0; i--) {
    if (isSubagentToolName(items[i].toolName) && items[i].status === 'running') {
      return i;
    }
  }
  for (let i = items.length - 1; i >= 0; i--) {
    if (isSubagentToolName(items[i].toolName)) {
      return i;
    }
  }
  return -1;
}

function normalizeContextPayload(raw: unknown, fallback?: ContextPressure): ContextPressure | undefined {
  if (!raw || typeof raw !== 'object' || Array.isArray(raw)) return fallback;
  const obj = raw as Record<string, unknown>;
  const used =
    typeof obj.usedTokens === 'number'
      ? obj.usedTokens
      : typeof obj.projectedTokens === 'number'
        ? obj.projectedTokens
        : fallback?.usedTokens;
  const limit =
    typeof obj.limitTokens === 'number' && obj.limitTokens > 0
      ? obj.limitTokens
      : typeof obj.windowTokens === 'number' && obj.windowTokens > 0
        ? obj.windowTokens
        : fallback?.limitTokens;
  const ratio =
    typeof obj.ratio === 'number'
      ? obj.ratio
      : typeof used === 'number' && typeof limit === 'number' && limit > 0
        ? used / limit
        : fallback?.ratio;
  return {
    ...(fallback ?? {}),
    ...(obj as ContextPressure),
    usedTokens: used,
    limitTokens: limit,
    ratio,
  };
}

export function studioReducer(state: StudioState, action: StudioAction): StudioState {
  switch (action.type) {
    case 'SET_THEME':
      return { ...state, theme: action.theme };
    case 'SET_SHOW_CONTEXT_RING':
      return { ...state, showContextRing: action.show };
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
    case 'ADD_DRAFT_FILES': {
      const existing = state.draftFiles[action.key] ?? [];
      const merged = existing.slice();
      for (const incoming of action.files) {
        const dupIdx = merged.findIndex(
          (f) => f.source === incoming.source && f.path === incoming.path,
        );
        if (dupIdx >= 0) {
          merged[dupIdx] = incoming;
        } else {
          merged.push(incoming);
        }
      }
      return {
        ...state,
        draftFiles: {
          ...state.draftFiles,
          [action.key]: merged,
        },
      };
    }
    case 'REMOVE_DRAFT_FILE': {
      const existing = state.draftFiles[action.key] ?? [];
      return {
        ...state,
        draftFiles: {
          ...state.draftFiles,
          [action.key]: existing.filter((f) => f.id !== action.fileId),
        },
      };
    }
    case 'CLEAR_DRAFT_FILES':
      return {
        ...state,
        draftFiles: {
          ...state.draftFiles,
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
    case 'SET_COMPOSER_APPROVAL_MODE': {
      const next = action.paneId
        ? { ...state.composerApprovalMode, [action.paneId]: action.mode }
        : { primary: action.mode, secondary: action.mode };
      return { ...state, composerApprovalMode: next };
    }
    case 'SET_COMPOSER_REASONING_EFFORT': {
      const next = action.paneId
        ? { ...state.composerReasoningEffort, [action.paneId]: action.effort }
        : { primary: action.effort, secondary: action.effort };
      return { ...state, composerReasoningEffort: next };
    }
    case 'SET_DAEMON_STATUS':
      return { ...state, daemonStatus: action.status };
    case 'SET_ERROR':
      return { ...state, lastError: action.error };
    case 'SET_WORKSPACES':
      return {
        ...state,
        workspaces: action.workspaces,
        hiddenWorkspaceKeys: action.hiddenWorkspaceKeys ?? state.hiddenWorkspaceKeys,
        hiddenWorkspacePaths: action.hiddenWorkspacePaths ?? state.hiddenWorkspacePaths,
      };
    case 'UPSERT_WORKSPACE': {
      const idx = state.workspaces.findIndex((w) => w.workspaceKey === action.workspace.workspaceKey);
      const next = state.workspaces.slice();
      if (idx >= 0) next[idx] = { ...next[idx], ...action.workspace };
      else next.unshift(action.workspace);
      const normRoot = normalizePath(action.workspace.rootPath).toLowerCase();
      return {
        ...state,
        workspaces: next,
        hiddenWorkspaceKeys: state.hiddenWorkspaceKeys.filter(
          (k) => k !== action.workspace.workspaceKey,
        ),
        hiddenWorkspacePaths: normRoot
          ? state.hiddenWorkspacePaths.filter((p) => normalizePath(p).toLowerCase() !== normRoot)
          : state.hiddenWorkspacePaths,
      };
    }
    case 'REMOVE_WORKSPACE': {
      const existing = state.workspaces.find((w) => w.workspaceKey === action.workspaceKey);
      const rootPath = action.rootPath || existing?.rootPath;
      const nextHiddenKeys = state.hiddenWorkspaceKeys.includes(action.workspaceKey)
        ? state.hiddenWorkspaceKeys
        : [...state.hiddenWorkspaceKeys, action.workspaceKey];
      const normRoot = normalizePath(rootPath).toLowerCase();
      const nextHiddenPaths =
        rootPath &&
        !state.hiddenWorkspacePaths.some((p) => normalizePath(p).toLowerCase() === normRoot)
          ? [...state.hiddenWorkspacePaths, rootPath]
          : state.hiddenWorkspacePaths;
      return {
        ...state,
        workspaces: state.workspaces.filter((w) => w.workspaceKey !== action.workspaceKey),
        hiddenWorkspaceKeys: nextHiddenKeys,
        hiddenWorkspacePaths: nextHiddenPaths,
        selectedWorkspaceKey:
          state.selectedWorkspaceKey === action.workspaceKey ? undefined : state.selectedWorkspaceKey,
      };
    }
    case 'SET_WORKSPACE_INSPECT':
      return {
        ...state,
        workspaceInspects: { ...state.workspaceInspects, [action.workspaceKey]: action.inspect },
      };
    case 'REMOVE_THREAD':
      return removeThreadFromState(state, action.threadId);
    case 'SET_THREADS': {
      if (state.threads.length === action.threads.length) {
        let same = true;
        for (let i = 0; i < state.threads.length; i++) {
          const a = state.threads[i];
          const b = action.threads[i];
          if (
            a.threadId !== b.threadId ||
            a.title !== b.title ||
            a.firstUserText !== b.firstUserText ||
            a.updatedAtMs !== b.updatedAtMs ||
            a.updatedAt !== b.updatedAt ||
            a.messageCount !== b.messageCount ||
            Boolean(a.externalActive) !== Boolean(b.externalActive) ||
            Boolean(a.locked) !== Boolean(b.locked) ||
            Boolean(a.active) !== Boolean(b.active) ||
            a.workspaceKey !== b.workspaceKey
          ) {
            same = false;
            break;
          }
        }
        if (same) return state;
      }
      return { ...state, threads: action.threads };
    }
    case 'SET_ACTIVE_THREADS': {
      const map: Record<string, ActiveThreadEntry> = {};
      for (const entry of action.active) {
        if (entry.threadId) map[entry.threadId] = entry;
      }
      const prevKeys = Object.keys(state.activeThreads);
      const nextKeys = Object.keys(map);
      if (prevKeys.length === nextKeys.length) {
        let same = true;
        for (const k of nextKeys) {
          const a = state.activeThreads[k];
          const b = map[k];
          if (
            !a ||
            a.turnRunning !== b.turnRunning ||
            a.turnId !== b.turnId ||
            a.pendingApprovals !== b.pendingApprovals ||
            a.cwd !== b.cwd
          ) {
            same = false;
            break;
          }
        }
        if (same) return state;
      }
      return { ...state, activeThreads: map };
    }
    case 'HYDRATE_THREAD_HISTORY': {
      const prev = state.threadData[action.threadId] ?? emptyThreadRuntime();
      if (action.background) {
        if (prev.running || state.activeThreads[action.threadId]?.turnRunning) {
          return state;
        }
        const now = Date.now();
        const hasPendingOptimistic = prev.items.some(
          (i) => i.id.startsWith('user-') && now - (i.timestampMs ?? 0) < 5000,
        );
        if (hasPendingOptimistic) {
          return state;
        }
        if (
          prev.loaded &&
          prev.lastSeq === action.lastSeq &&
          prev.items.length === action.items.length
        ) {
          const prevLast = prev.items[prev.items.length - 1];
          const nextLast = action.items[action.items.length - 1];
          if (
            prevLast?.id === nextLast?.id &&
            prevLast?.status === nextLast?.status &&
            prevLast?.text === nextLast?.text &&
            prevLast?.resultText === nextLast?.resultText
          ) {
            return state;
          }
        }
      }
      return {
        ...state,
        threadData: {
          ...state.threadData,
          [action.threadId]: {
            ...prev,
            items: action.items,
            lastSeq: action.lastSeq,
            sourceFormat: action.sourceFormat,
            context: action.context ?? prev.context,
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
        files: action.files && action.files.length > 0 ? action.files : undefined,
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
    case 'SET_CONFIG_STATUS': {
      const statusEffort =
        typeof action.status.reasoningEffort === 'string' ? action.status.reasoningEffort : '';
      const nextEffort =
        statusEffort &&
        !state.composerReasoningEffort.primary &&
        !state.composerReasoningEffort.secondary
          ? { primary: statusEffort, secondary: statusEffort }
          : state.composerReasoningEffort;
      return {
        ...state,
        configStatus: action.status,
        composerReasoningEffort: nextEffort,
      };
    }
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

function removeThreadFromState(state: StudioState, threadId: string): StudioState {
  if (!threadId) return state;
  const nextActive = { ...state.activeThreads };
  delete nextActive[threadId];
  const nextThreadData = { ...state.threadData };
  delete nextThreadData[threadId];
  const nextPrimary =
    state.panes.primary.targetType === 'local' && state.panes.primary.threadId === threadId
      ? { targetType: 'empty' as const }
      : state.panes.primary;
  const nextSecondary =
    state.panes.secondary.targetType === 'local' && state.panes.secondary.threadId === threadId
      ? { targetType: 'empty' as const }
      : state.panes.secondary;
  return {
    ...state,
    threads: state.threads.filter((t) => t.threadId !== threadId),
    activeThreads: nextActive,
    threadData: nextThreadData,
    panes: {
      primary: nextPrimary,
      secondary: nextSecondary,
    },
  };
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
      return removeThreadFromState(state, threadId);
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
      const nextContext = normalizeContextPayload(params.context, prev.context);
      return {
        ...state,
        threadData: {
          ...state.threadData,
          [threadId]: {
            ...prev,
            context: nextContext,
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
      const subordinate = rawItem.subordinate === true || params.subordinate === true;
      const parentItemId =
        typeof rawItem.parentItemId === 'string'
          ? rawItem.parentItemId
          : typeof params.parentItemId === 'string'
            ? params.parentItemId
            : undefined;
      const prev = state.threadData[threadId] ?? emptyThreadRuntime();

      if (subordinate) {
        const parentIdx = findParentSubagentIndex(prev.items, parentItemId);
        if (parentIdx < 0) return state;
        const nextItems = prev.items.slice();
        const parent = nextItems[parentIdx];
        const isTextOrThinking =
          itemType === 'text' ||
          itemType === 'assistant' ||
          itemType === 'message' ||
          itemType === 'thinking';
        if (isTextOrThinking) {
          const initialText = typeof rawItem.text === 'string' ? rawItem.text : '';
          nextItems[parentIdx] = {
            ...parent,
            subagentLiveText: initialText || parent.subagentLiveText,
          };
        } else {
          const childToolName = String(
            rawItem.toolName ?? rawItem.tool ?? rawItem.name ?? itemType,
          );
          const childEntry: SubagentChildTool = {
            id: itemId,
            toolName: childToolName,
            inputSummary: summarizeSubagentChildInput(rawItem.input ?? rawItem.command),
            status: 'running',
            startedAtMs:
              typeof rawItem.startedAtMs === 'number' ? rawItem.startedAtMs : Date.now(),
          };
          const existingChildren = parent.subagentChildTools
            ? parent.subagentChildTools.slice()
            : [];
          const childIdx = existingChildren.findIndex((c) => c.id === itemId);
          if (childIdx >= 0) existingChildren[childIdx] = { ...existingChildren[childIdx], ...childEntry };
          else existingChildren.push(childEntry);

          nextItems[parentIdx] = {
            ...parent,
            subagentChildTools: existingChildren,
            subagentSteps:
              typeof rawItem.subagentSteps === 'number'
                ? rawItem.subagentSteps
                : Math.max(1, parent.subagentSteps ?? 1),
            subagentTools:
              typeof rawItem.subagentTools === 'number'
                ? rawItem.subagentTools
                : existingChildren.length,
          };
        }
        return {
          ...state,
          threadData: {
            ...state.threadData,
            [threadId]: { ...prev, items: nextItems, loaded: true },
          },
        };
      }

      const diff = parseDiffTable(rawItem.diff);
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
      const subordinate = params.subordinate === true;
      const parentItemId =
        typeof params.parentItemId === 'string' ? params.parentItemId : undefined;
      const prev = state.threadData[threadId] ?? emptyThreadRuntime();

      if (subordinate) {
        const parentIdx = findParentSubagentIndex(prev.items, parentItemId);
        if (parentIdx < 0) return state;
        const nextItems = prev.items.slice();
        const parent = nextItems[parentIdx];
        const isChildTool = parent.subagentChildTools?.some((c) => c.id === itemId);
        if (!isChildTool) {
          const combined = `${parent.subagentLiveText ?? ''}${delta}`;
          nextItems[parentIdx] = {
            ...parent,
            subagentLiveText: combined.length > 600 ? combined.slice(-600) : combined,
          };
        }
        return {
          ...state,
          threadData: {
            ...state.threadData,
            [threadId]: { ...prev, items: nextItems, loaded: true },
          },
        };
      }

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
      const subordinate = rawItem.subordinate === true || params.subordinate === true;
      const parentItemId =
        typeof rawItem.parentItemId === 'string'
          ? rawItem.parentItemId
          : typeof params.parentItemId === 'string'
            ? params.parentItemId
            : undefined;
      const prev = state.threadData[threadId] ?? emptyThreadRuntime();
      const status = statusFromItemPayload(rawItem);

      if (subordinate) {
        const parentIdx = findParentSubagentIndex(prev.items, parentItemId);
        if (parentIdx < 0) return state;
        const parent = prev.items[parentIdx];
        if (!parent.subagentChildTools || parent.subagentChildTools.length === 0) {
          return state;
        }
        const childIdx = parent.subagentChildTools.findIndex((c) => c.id === itemId);
        if (childIdx < 0) return state;
        const nextChildren = parent.subagentChildTools.slice();
        nextChildren[childIdx] = {
          ...nextChildren[childIdx],
          status,
          isError: status === 'failed' || Boolean(rawItem.isError),
          endedAtMs: typeof rawItem.endedAtMs === 'number' ? rawItem.endedAtMs : Date.now(),
        };
        const nextItems = prev.items.slice();
        nextItems[parentIdx] = {
          ...parent,
          subagentChildTools: nextChildren,
        };
        return {
          ...state,
          threadData: {
            ...state.threadData,
            [threadId]: { ...prev, items: nextItems, loaded: true },
          },
        };
      }

      const idx = prev.items.findIndex((i) => i.id === itemId);
      const diff = parseDiffTable(rawItem.diff);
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
        const isSubagent = isSubagentToolName(cur.toolName);
        const parsedCounts = isSubagent ? parseSubagentCountsFromResult(resultText) : {};
        const subagentSteps =
          typeof rawItem.subagentSteps === 'number'
            ? rawItem.subagentSteps
            : cur.subagentSteps ?? parsedCounts.steps;
        const subagentTools =
          typeof rawItem.subagentTools === 'number'
            ? rawItem.subagentTools
            : cur.subagentTools ?? parsedCounts.tools ?? cur.subagentChildTools?.length;
        const settledChildren = cur.subagentChildTools?.map((c) =>
          c.status === 'running'
            ? {
                ...c,
                status: status === 'cancelled' ? ('cancelled' as const) : ('succeeded' as const),
                endedAtMs: Date.now(),
              }
            : c,
        );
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
          subagentSteps,
          subagentTools,
          subagentChildTools: settledChildren,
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
