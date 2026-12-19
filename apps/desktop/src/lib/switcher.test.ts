import { describe, expect, it } from 'vitest';
import { buildSwitcherItems, fuzzyFilterSwitcherItems } from './switcher';

describe('Cmd+K quick switcher', () => {
  it('builds and fuzzy-filters projects, threads, nodes, and actions', () => {
    const items = buildSwitcherItems({
      workspaces: [
        { workspaceKey: 'ws-1', displayName: 'LubanCode', rootPath: '/repo/LubanCode', branch: 'main' },
      ],
      threads: [
        { threadId: 'th-1', title: 'Fix diff parser', cwd: '/repo/LubanCode' },
      ],
      nodes: [
        { nodeId: 'gpu-01', label: 'H100 Lab', state: 'Online/Ready' },
      ],
      splitMode: 'single',
      theme: 'dark',
    });

    expect(fuzzyFilterSwitcherItems(items, 'lbc')[0]?.workspaceKey).toBe('ws-1');
    expect(fuzzyFilterSwitcherItems(items, 'diff')[0]?.threadId).toBe('th-1');
    expect(fuzzyFilterSwitcherItems(items, 'h100')[0]?.nodeId).toBe('gpu-01');
    expect(fuzzyFilterSwitcherItems(items, '分屏')[0]?.actionId).toBe('toggle_split');
  });
});
