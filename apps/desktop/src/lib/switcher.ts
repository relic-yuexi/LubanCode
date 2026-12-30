import type { NodeSummary, ThreadSummary, WorkspaceSummary } from '../types';

export type SwitcherItemKind = 'workspace' | 'thread' | 'node' | 'action' | 'message';

export interface SwitcherItem {
  id: string;
  kind: SwitcherItemKind;
  title: string;
  subtitle: string;
  keywords: string;
  workspaceKey?: string;
  threadId?: string;
  nodeId?: string;
  messageItemId?: string;
  isCompanion?: boolean;
  snippetBefore?: string;
  snippetMatch?: string;
  snippetAfter?: string;
  actionId?:
    | 'new_session'
    | 'add_project'
    | 'toggle_split'
    | 'toggle_theme'
    | 'toggle_inspector'
    | 'toggle_mode';
}

export function buildSwitcherItems(opts: {
  workspaces: WorkspaceSummary[];
  threads: ThreadSummary[];
  nodes: NodeSummary[];
  splitMode: 'single' | 'split';
  theme: 'dark' | 'light';
  appMode?: 'dev' | 'companion';
}): SwitcherItem[] {
  const items: SwitcherItem[] = [
    {
      id: 'act:toggle_mode',
      kind: 'action',
      title: opts.appMode === 'companion' ? '切换到开发模式' : '切换到伴侣模式',
      subtitle: '开发工作台与专一数字伴侣空间切换',
      keywords: 'companion dev mode 伴侣 模式 开发 切换',
      actionId: 'toggle_mode',
    },
    {
      id: 'act:new_session',
      kind: 'action',
      title: '新建会话',
      subtitle: '在当前项目创建新会话',
      keywords: 'new session chat 新建 会话 thread',
      actionId: 'new_session',
    },
    {
      id: 'act:add_project',
      kind: 'action',
      title: '添加项目',
      subtitle: '打开并固定本地目录',
      keywords: 'add project workspace folder 添加 项目 目录',
      actionId: 'add_project',
    },
    {
      id: 'act:toggle_split',
      kind: 'action',
      title: opts.splitMode === 'split' ? '切换为单栏视图' : '切换为左右分屏',
      subtitle: '并排查看两个项目或节点会话',
      keywords: 'split single dual 分屏 单栏',
      actionId: 'toggle_split',
    },
    {
      id: 'act:toggle_theme',
      kind: 'action',
      title: opts.theme === 'dark' ? '切换浅色主题' : '切换深色主题',
      subtitle: '外观设置',
      keywords: 'theme dark light 主题 深色 浅色',
      actionId: 'toggle_theme',
    },
    {
      id: 'act:toggle_inspector',
      kind: 'action',
      title: '切换右侧检查器',
      subtitle: '变更、任务与设置',
      keywords: 'inspector diff git tasks settings 检查器 变更 任务 设置',
      actionId: 'toggle_inspector',
    },
  ];

  for (const ws of opts.workspaces) {
    items.push({
      id: `ws:${ws.workspaceKey}`,
      kind: 'workspace',
      title: ws.displayName || ws.rootPath,
      subtitle: `${ws.branch ? `[${ws.branch}] ` : ''}${ws.rootPath}`,
      keywords: `${ws.displayName} ${ws.rootPath} ${ws.branch ?? ''} ${ws.workspaceKey}`,
      workspaceKey: ws.workspaceKey,
    });
  }

  for (const t of opts.threads) {
    const label = t.title || t.firstUserText || t.threadId.slice(0, 14);
    items.push({
      id: `th:${t.threadId}`,
      kind: 'thread',
      title: label,
      subtitle: t.cwd || t.threadId,
      keywords: `${label} ${t.threadId} ${t.cwd ?? ''}`,
      threadId: t.threadId,
      workspaceKey: t.workspaceKey,
    });
  }

  for (const n of opts.nodes) {
    items.push({
      id: `node:${n.nodeId}`,
      kind: 'node',
      title: n.label || n.nodeId,
      subtitle: `${n.nodeId} · ${n.state}`,
      keywords: `${n.label} ${n.nodeId} ${n.state} node remote 节点`,
      nodeId: n.nodeId,
    });
  }

  return items;
}

function fuzzyScore(query: string, target: string): number {
  const q = query.trim().toLowerCase();
  if (!q) return 1;
  const hay = target.toLowerCase();
  if (hay === q) return 1000;
  if (hay.startsWith(q)) return 600 - (hay.length - q.length);
  const idx = hay.indexOf(q);
  if (idx !== -1) return 400 - idx;

  // Subsequence fuzzy match
  let qi = 0;
  let score = 0;
  let streak = 0;
  for (let hi = 0; hi < hay.length && qi < q.length; hi++) {
    if (hay[hi] === q[qi]) {
      qi++;
      streak++;
      score += 10 + streak * 5;
    } else {
      streak = 0;
    }
  }
  return qi === q.length ? score : 0;
}

export function fuzzyFilterSwitcherItems(items: SwitcherItem[], query: string): SwitcherItem[] {
  const q = query.trim();
  if (!q) return items;

  const scored: Array<{ item: SwitcherItem; score: number }> = [];
  for (const item of items) {
    const titleScore = fuzzyScore(q, item.title) * 2;
    const kwScore = fuzzyScore(q, item.keywords);
    const total = Math.max(titleScore, kwScore);
    if (total > 0) {
      scored.push({ item, score: total });
    }
  }

  return scored.sort((a, b) => b.score - a.score).map((entry) => entry.item);
}
