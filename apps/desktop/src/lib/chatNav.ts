import type {
  StreamItem,
  ThreadRuntimeData,
  ThreadSummary,
} from '../types';
import { isToolStreamItem, type DisplayStreamSegment } from './state';

export type ChatRoleFilter = 'all' | 'user' | 'assistant' | 'tool';
export type ChatSearchRole = 'user' | 'assistant' | 'tool' | 'thinking' | 'notice';

export interface ChatTurnOutlineItem {
  index: number; // 1-based user turn number
  itemId: string;
  navId: string;
  preview: string;
  hasReply: boolean;
  replyItemId?: string;
  toolCount: number;
  timestampMs?: number;
}

export interface ChatSnippet {
  before: string;
  match: string;
  after: string;
  count: number;
}

export interface ChatSearchMatch {
  id: string;
  itemId: string;
  navId: string;
  role: ChatSearchRole;
  turnIndex: number; // 0 if before first user turn
  before: string;
  match: string;
  after: string;
  matchCount: number;
}

export interface ThreadMessageSearchHit {
  id: string;
  threadId: string;
  workspaceKey?: string;
  threadTitle: string;
  isCompanion: boolean;
  itemId: string;
  role: ChatSearchRole;
  before: string;
  match: string;
  after: string;
}

const ATTACHED_BLOCK_RE =
  /^<(attached_file|attached_local_file)\s+(?:path|name)="([^"]+)"[^>]*>[\s\S]*?<\/\1>\s*/;

export function stripAttachedFileWrappers(raw: string): {
  cleanText: string;
  attachedNames: string[];
} {
  let rest = raw;
  const attachedNames: string[] = [];
  const seen = new Set<string>();
  while (true) {
    const m = rest.match(ATTACHED_BLOCK_RE);
    if (!m) break;
    const path = m[2] || '';
    if (path && !seen.has(path)) {
      seen.add(path);
      attachedNames.push(path);
    }
    rest = rest.slice(m[0].length);
  }
  return { cleanText: rest.trim(), attachedNames };
}

function collapseWhitespace(text: string): string {
  return text.replace(/\s+/g, ' ').trim();
}

function truncateChars(text: string, maxChars: number): string {
  if (text.length <= maxChars) return text;
  return `${text.slice(0, Math.max(0, maxChars - 1))}…`;
}

function stringifyInputBrief(input: StreamItem['input']): string {
  if (!input) return '';
  if (typeof input === 'string') return input;
  try {
    return JSON.stringify(input);
  } catch {
    return '';
  }
}

export function extractSearchableText(item: StreamItem): string {
  if (item.kind === 'user') {
    const { cleanText, attachedNames } = stripAttachedFileWrappers(item.text || '');
    const fileParts: string[] = [];
    for (const name of attachedNames) {
      fileParts.push(name);
    }
    if (item.files) {
      for (const f of item.files) {
        if (!attachedNames.includes(f.path)) fileParts.push(f.path);
      }
    }
    if (item.images && item.images.length > 0 && !cleanText && fileParts.length === 0) {
      return item.images.map((img) => img.filename || '[图片]').join(' ');
    }
    return [cleanText, ...fileParts].filter(Boolean).join('\n');
  }
  if (item.kind === 'assistant' || item.kind === 'thinking' || item.kind === 'notice') {
    return item.text || '';
  }
  return [
    item.toolName || '',
    item.text || '',
    item.diff?.path || '',
    item.resultText || '',
    stringifyInputBrief(item.input),
  ]
    .filter(Boolean)
    .join('\n');
}

export function classifySearchRole(item: StreamItem): ChatSearchRole {
  if (item.kind === 'user') return 'user';
  if (item.kind === 'assistant') return 'assistant';
  if (item.kind === 'thinking') return 'thinking';
  if (item.kind === 'notice') return 'notice';
  return 'tool';
}

function matchesRoleFilter(role: ChatSearchRole, filter: ChatRoleFilter): boolean {
  if (filter === 'all') return true;
  if (filter === 'tool') return role === 'tool' || role === 'thinking';
  return role === filter;
}

export function extractSnippet(text: string, query: string, radius = 36): ChatSnippet | null {
  const q = query.trim();
  if (!q || !text) return null;
  const hay = text.toLowerCase();
  const needle = q.toLowerCase();
  const firstIdx = hay.indexOf(needle);
  if (firstIdx === -1) return null;

  let count = 0;
  let pos = 0;
  while (pos <= hay.length - needle.length) {
    const found = hay.indexOf(needle, pos);
    if (found === -1) break;
    count++;
    pos = found + Math.max(1, needle.length);
  }

  const start = Math.max(0, firstIdx - radius);
  const end = Math.min(text.length, firstIdx + q.length + radius);
  const rawBefore = collapseWhitespace(text.slice(start, firstIdx));
  const rawMatch = text.slice(firstIdx, firstIdx + q.length);
  const rawAfter = collapseWhitespace(text.slice(firstIdx + q.length, end));
  return {
    before: start > 0 ? `…${rawBefore}` : rawBefore,
    match: rawMatch.replace(/\s+/g, ' '),
    after: end < text.length ? `${rawAfter}…` : rawAfter,
    count,
  };
}

export function buildTurnOutline(items: StreamItem[]): ChatTurnOutlineItem[] {
  const turns: ChatTurnOutlineItem[] = [];
  for (const item of items) {
    if (item.kind === 'user') {
      const { cleanText, attachedNames } = stripAttachedFileWrappers(item.text || '');
      let preview = collapseWhitespace(cleanText);
      if (!preview && attachedNames.length > 0) {
        const base = attachedNames[0].split('/').pop() || attachedNames[0];
        preview = `[文件] ${base}`;
      } else if (!preview && item.files && item.files.length > 0) {
        const base = item.files[0].path.split('/').pop() || item.files[0].path;
        preview = `[文件] ${base}`;
      } else if (!preview && item.images && item.images.length > 0) {
        preview = `[图片 ${item.images.length} 张]`;
      } else if (!preview) {
        preview = '（空消息）';
      }
      turns.push({
        index: turns.length + 1,
        itemId: item.id,
        navId: item.id,
        preview: truncateChars(preview, 72),
        hasReply: false,
        toolCount: 0,
        timestampMs: item.timestampMs,
      });
    } else if (turns.length > 0) {
      const current = turns[turns.length - 1];
      if (item.kind === 'assistant' && !current.hasReply) {
        current.hasReply = true;
        current.replyItemId = item.id;
      } else if (isToolStreamItem(item)) {
        current.toolCount += 1;
      }
    }
  }
  return turns;
}

export function resolveJumpNavId(
  segments: DisplayStreamSegment[],
  itemId: string,
): string | null {
  if (!itemId) return null;
  for (const seg of segments) {
    if (seg.kind === 'item') {
      if (seg.item.id === itemId) return seg.id;
    } else if (seg.items.some((it) => it.id === itemId)) {
      return seg.id;
    }
  }
  return null;
}

export function searchDisplaySegments(
  segments: DisplayStreamSegment[],
  query: string,
  roleFilter: ChatRoleFilter = 'all',
): ChatSearchMatch[] {
  const q = query.trim();
  if (!q) return [];
  const matches: ChatSearchMatch[] = [];
  let turnIndex = 0;

  for (const seg of segments) {
    if (seg.kind === 'item') {
      const item = seg.item;
      if (item.kind === 'user') turnIndex++;
      const role = classifySearchRole(item);
      if (!matchesRoleFilter(role, roleFilter)) continue;
      const snippet = extractSnippet(extractSearchableText(item), q);
      if (!snippet) continue;
      matches.push({
        id: `m:${seg.id}:${item.id}`,
        itemId: item.id,
        navId: seg.id,
        role,
        turnIndex,
        before: snippet.before,
        match: snippet.match,
        after: snippet.after,
        matchCount: snippet.count,
      });
    } else {
      for (const item of seg.items) {
        const role = classifySearchRole(item);
        if (!matchesRoleFilter(role, roleFilter)) continue;
        const snippet = extractSnippet(extractSearchableText(item), q);
        if (!snippet) continue;
        matches.push({
          id: `m:${seg.id}:${item.id}`,
          itemId: item.id,
          navId: seg.id,
          role,
          turnIndex,
          before: snippet.before,
          match: snippet.match,
          after: snippet.after,
          matchCount: snippet.count,
        });
      }
    }
  }
  return matches;
}

export function searchPlainItems(
  items: StreamItem[],
  query: string,
  roleFilter: ChatRoleFilter = 'all',
): ChatSearchMatch[] {
  const q = query.trim();
  if (!q) return [];
  const matches: ChatSearchMatch[] = [];
  let turnIndex = 0;
  for (const item of items) {
    if (item.kind !== 'user' && item.kind !== 'assistant' && item.kind !== 'notice') {
      continue;
    }
    if (item.kind === 'user') turnIndex++;
    const role = classifySearchRole(item);
    if (!matchesRoleFilter(role, roleFilter)) continue;
    const snippet = extractSnippet(extractSearchableText(item), q);
    if (!snippet) continue;
    matches.push({
      id: `m:${item.id}`,
      itemId: item.id,
      navId: item.id,
      role,
      turnIndex,
      before: snippet.before,
      match: snippet.match,
      after: snippet.after,
      matchCount: snippet.count,
    });
  }
  return matches;
}

export function searchLoadedThreadMessages(opts: {
  threads: ThreadSummary[];
  threadData: Record<string, ThreadRuntimeData>;
  companionThreadId?: string;
  companionName?: string;
  query: string;
  limit?: number;
}): ThreadMessageSearchHit[] {
  const q = opts.query.trim();
  if (q.length < 2) return [];
  const limit = opts.limit ?? 24;
  const threadMap = new Map<string, ThreadSummary>();
  for (const t of opts.threads) {
    threadMap.set(t.threadId, t);
  }

  const hits: ThreadMessageSearchHit[] = [];
  for (const [threadId, runtime] of Object.entries(opts.threadData)) {
    if (!runtime?.items?.length) continue;
    const isCompanion = Boolean(opts.companionThreadId && threadId === opts.companionThreadId);
    const meta = threadMap.get(threadId);
    const threadTitle = isCompanion
      ? `伴侣对话 · ${opts.companionName || '林汐'}`
      : meta?.title || meta?.firstUserText || threadId.slice(0, 14);
    for (const item of runtime.items) {
      if (item.kind === 'thinking') continue;
      const role = classifySearchRole(item);
      const snippet = extractSnippet(extractSearchableText(item), q, 28);
      if (!snippet) continue;
      hits.push({
        id: `tm:${threadId}:${item.id}`,
        threadId,
        workspaceKey: meta?.workspaceKey,
        threadTitle: truncateChars(threadTitle, 44),
        isCompanion,
        itemId: item.id,
        role,
        before: snippet.before,
        match: snippet.match,
        after: snippet.after,
      });
      if (hits.length >= limit) return hits;
    }
  }
  return hits;
}
