import { describe, expect, it, vi } from 'vitest';
import {
  computeUnifiedInbox,
  createInitialStudioState,
  ensureThreadResumedBeforeTurn,
  groupWorkspacesAndThreads,
  parseInitialPaneTarget,
  studioReducer,
} from './state';
import type { ThreadSummary, WorkspaceSummary } from '../types';

describe('workspace grouping and thread sorting', () => {
  it('groups threads by workspaceKey/cwd and sorts pinned workspaces and running threads first', () => {
    const workspaces: WorkspaceSummary[] = [
      {
        workspaceKey: 'ws-old',
        displayName: 'Alpha',
        rootPath: '/repo/alpha',
        pinned: false,
        lastOpenedAtMs: 1000,
      },
      {
        workspaceKey: 'ws-pin',
        displayName: 'Luban',
        rootPath: '/repo/luban',
        pinned: true,
        lastOpenedAtMs: 500,
      },
    ];
    const threads: ThreadSummary[] = [
      { threadId: 't-old', cwd: '/repo/luban', updatedAtMs: 100 },
      { threadId: 't-run', cwd: '/repo/luban/sub', updatedAtMs: 50 },
      { threadId: 't-alpha', workspaceKey: 'ws-old', updatedAtMs: 200 },
      { threadId: 't-free', cwd: '/other/place', updatedAtMs: 300 },
    ];
    const active = {
      't-run': { threadId: 't-run', cwd: '/repo/luban/sub', turnRunning: true },
    };

    const { groups, ungrouped } = groupWorkspacesAndThreads(workspaces, threads, active);
    expect(groups.map((g) => g.workspace.workspaceKey)).toEqual(['ws-pin', 'ws-old']);
    expect(groups[0].threads.map((t) => t.threadId)).toEqual(['t-run', 't-old']);
    expect(groups[0].runningCount).toBe(1);
    expect(groups[1].threads.map((t) => t.threadId)).toEqual(['t-alpha']);
    expect(ungrouped.map((t) => t.threadId)).toEqual(['t-free']);
  });
});

describe('split-pane routing and URL target init', () => {
  it('parses ?workspace= and ?thread= query params into primary pane', () => {
    const target = parseInitialPaneTarget('?workspace=ws-1&thread=th-99');
    expect(target).toEqual({ workspaceKey: 'ws-1', threadId: 'th-99' });

    const state = createInitialStudioState(undefined, target);
    expect(state.panes.primary).toEqual({
      targetType: 'local',
      workspaceKey: 'ws-1',
      threadId: 'th-99',
    });
    expect(state.selectedWorkspaceKey).toBe('ws-1');
    expect(createInitialStudioState().inspectorOpen).toBe(false);
  });

  it('routes selected threads into the focused pane in split mode', () => {
    let state = createInitialStudioState();
    state = studioReducer(state, {
      type: 'SELECT_THREAD_IN_PANE',
      threadId: 't1',
      workspaceKey: 'w1',
    });
    state = studioReducer(state, { type: 'SET_SPLIT_MODE', mode: 'split' });
    state = studioReducer(state, { type: 'FOCUS_PANE', paneId: 'secondary' });
    state = studioReducer(state, {
      type: 'SELECT_THREAD_IN_PANE',
      threadId: 't2',
      workspaceKey: 'w2',
    });

    expect(state.panes.primary.threadId).toBe('t1');
    expect(state.panes.secondary.threadId).toBe('t2');

    // Switching back to single keeps primary focus
    state = studioReducer(state, { type: 'SET_SPLIT_MODE', mode: 'single' });
    expect(state.focusedPaneId).toBe('primary');
  });
});

describe('unified global attention inbox', () => {
  it('unifies all 3 approval sources plus user/ask and clears them on resolved events', () => {
    let state = createInitialStudioState();

    state = studioReducer(state, {
      type: 'RPC_EVENT',
      method: 'permission/request',
      params: { requestId: 'req-1', threadId: 't1', tool: 'run_command' },
      rpcId: 0,
    });
    state = studioReducer(state, {
      type: 'RPC_EVENT',
      method: 'user/ask',
      params: {
        requestId: 'req-2',
        threadId: 't1',
        question: 'Continue?',
        options: [{ label: 'Yes' }],
      },
      rpcId: 0,
    });
    state = studioReducer(state, {
      type: 'RPC_EVENT',
      method: 'assistant/approval/request',
      params: { requestId: 'appro-1', toolName: 'write_file', createdAtMs: 10 },
    });
    state = studioReducer(state, {
      type: 'RPC_EVENT',
      method: 'remote/approval_requested',
      params: {
        nodeId: 'gpu-1',
        recordedAtMs: 20,
        material: {
          requestId: 'rreq-1',
          sessionId: 'rsess-1',
          toolName: 'run_command',
          toolClass: 'command',
          argumentsSha256: 'abc123',
          policyVersion: 'v1',
          requiresLocalFallback: true,
        },
      },
    });

    expect(
      computeUnifiedInbox(
        state.localPermissions,
        state.localQuestions,
        state.assistantApprovals,
        state.remoteApprovals,
      ),
    ).toHaveLength(4);

    state = studioReducer(state, {
      type: 'RPC_EVENT',
      method: 'permission/resolved',
      params: { requestId: 'req-1' },
    });
    state = studioReducer(state, {
      type: 'RPC_EVENT',
      method: 'assistant/approval/resolved',
      params: { requestId: 'appro-1' },
    });
    state = studioReducer(state, {
      type: 'RPC_EVENT',
      method: 'remote/approval_resolved',
      params: { nodeId: 'gpu-1', requestId: 'rreq-1' },
    });

    const remaining = computeUnifiedInbox(
      state.localPermissions,
      state.localQuestions,
      state.assistantApprovals,
      state.remoteApprovals,
    );
    expect(remaining).toHaveLength(1);
    expect(remaining[0].requestId).toBe('req-2');
  });
});

describe('cold session auto-resume helper', () => {
  it('calls thread/resume with startExecution: true only when inactive', async () => {
    const rpc = vi.fn().mockResolvedValue({ ok: true });

    const r1 = await ensureThreadResumedBeforeTurn({
      threadId: 't-hot',
      isActive: true,
      rpc,
    });
    expect(r1.resumed).toBe(false);
    expect(rpc).not.toHaveBeenCalled();

    const r2 = await ensureThreadResumedBeforeTurn({
      threadId: 't-cold',
      isActive: false,
      rpc,
    });
    expect(r2.resumed).toBe(true);
    expect(rpc).toHaveBeenCalledTimes(1);
    expect(rpc).toHaveBeenCalledWith('thread/resume', {
      threadId: 't-cold',
      startExecution: true,
    });
  });
});

describe('draft image attachments', () => {
  it('adds, removes, clears draft images and attaches them to optimistic user items', () => {
    let state = createInitialStudioState();
    const img1 = {
      id: 'img-1',
      mediaType: 'image/png',
      data: 'QUJD',
      previewUrl: 'data:image/png;base64,QUJD',
      sizeBytes: 3,
    };
    const img2 = {
      id: 'img-2',
      mediaType: 'image/jpeg',
      data: 'REVG',
      previewUrl: 'data:image/jpeg;base64,REVG',
      sizeBytes: 3,
    };

    state = studioReducer(state, {
      type: 'ADD_DRAFT_IMAGES',
      key: 'empty:primary',
      images: [img1, img2],
    });
    expect(state.draftImages['empty:primary']).toHaveLength(2);

    state = studioReducer(state, {
      type: 'REMOVE_DRAFT_IMAGE',
      key: 'empty:primary',
      imageId: 'img-1',
    });
    expect(state.draftImages['empty:primary'].map((i) => i.id)).toEqual(['img-2']);

    state = studioReducer(state, {
      type: 'APPEND_OPTIMISTIC_USER_ITEM',
      threadId: 't-img',
      text: '',
      images: state.draftImages['empty:primary'],
    });
    expect(state.threadData['t-img'].items[0].images).toEqual([img2]);

    state = studioReducer(state, {
      type: 'CLEAR_DRAFT_IMAGES',
      key: 'empty:primary',
    });
    expect(state.draftImages['empty:primary']).toEqual([]);
  });
});

describe('CLI external session auto-refresh & fork-on-lock resume', () => {
  it('returns forked resumedThreadId + mapped history items when source is locked in CLI, and tolerates active_thread', async () => {
    const rpc = vi.fn().mockResolvedValueOnce({
      threadId: 'cli-source-1',
      resumed: true,
      resumedThreadId: 'forked-2',
      forkedFromLocked: true,
      lastSeq: 6,
      sourceFormat: 'v3',
      items: [
        {
          kind: 'message',
          seq: 2,
          messageId: 'm-1',
          role: 'user',
          content: [{ type: 'text', text: 'hello from cli' }],
        },
      ],
    });

    const res = await ensureThreadResumedBeforeTurn({
      threadId: 'cli-source-1',
      isActive: false,
      rpc,
    });
    expect(res.resumed).toBe(true);
    expect(res.threadId).toBe('forked-2');
    expect(res.forkedFromLocked).toBe(true);
    expect(res.items).toHaveLength(1);
    expect(res.items?.[0].text).toBe('hello from cli');

    const activeRpc = vi.fn().mockRejectedValueOnce(new Error('thread/resume: active_thread'));
    const alreadyActive = await ensureThreadResumedBeforeTurn({
      threadId: 't-already',
      isActive: false,
      rpc: activeRpc,
    });
    expect(alreadyActive.resumed).toBe(false);
    expect(alreadyActive.threadId).toBe('t-already');
  });

  it('skips redundant background HYDRATE_THREAD_HISTORY updates and protects in-flight local turns', () => {
    let state = createInitialStudioState();
    const initialItems = [
      { id: 'hist-m1-0', kind: 'user' as const, role: 'user' as const, text: 'hi', status: 'succeeded' as const },
    ];
    state = studioReducer(state, {
      type: 'HYDRATE_THREAD_HISTORY',
      threadId: 't-cli',
      lastSeq: 3,
      sourceFormat: 'v3',
      items: initialItems,
    });

    // Identical background poll returns exact same state reference (no re-render)
    const unchanged = studioReducer(state, {
      type: 'HYDRATE_THREAD_HISTORY',
      threadId: 't-cli',
      lastSeq: 3,
      sourceFormat: 'v3',
      items: [...initialItems],
      background: true,
    });
    expect(unchanged).toBe(state);

    // New CLI message updates threadData immediately
    const updatedItems = [
      ...initialItems,
      { id: 'hist-m2-0', kind: 'assistant' as const, role: 'assistant' as const, text: 'reply from cli', status: 'succeeded' as const },
    ];
    const refreshed = studioReducer(state, {
      type: 'HYDRATE_THREAD_HISTORY',
      threadId: 't-cli',
      lastSeq: 5,
      sourceFormat: 'v3',
      items: updatedItems,
      background: true,
    });
    expect(refreshed).not.toBe(state);
    expect(refreshed.threadData['t-cli'].items).toHaveLength(2);

    // While a local Studio turn is running, background poll must not overwrite stream
    const runningState = studioReducer(refreshed, {
      type: 'RPC_EVENT',
      method: 'turn/started',
      params: { threadId: 't-cli', turnId: 'turn-1' },
    });
    const ignoredDuringTurn = studioReducer(runningState, {
      type: 'HYDRATE_THREAD_HISTORY',
      threadId: 't-cli',
      lastSeq: 99,
      sourceFormat: 'v3',
      items: [],
      background: true,
    });
    expect(ignoredDuringTurn).toBe(runningState);
  });
});

describe('consecutive tool call folding (groupStreamItemsForDisplay)', () => {
  it('collapses consecutive tool calls and interleaved thinking blocks into a single tool_group segment', async () => {
    const { groupStreamItemsForDisplay, mapHistoryItemsToStream } = await import('./state');

    const mapped = mapHistoryItemsToStream(
      't-cli-live',
      [
        {
          kind: 'message',
          seq: 1,
          messageId: 'u1',
          role: 'user',
          content: [{ type: 'text', text: 'check repo' }],
        },
        {
          kind: 'message',
          seq: 2,
          messageId: 'a1',
          role: 'assistant',
          content: [
            { type: 'thinking', text: 'checking files' },
            { type: 'tool_use', id: 'call-1', name: 'read_file', input: { path: 'README.md' } },
          ],
        },
        {
          kind: 'message',
          seq: 3,
          messageId: 'tr1',
          role: 'user',
          content: [{ type: 'tool_result', toolUseId: 'call-1', content: '# LubanCode' }],
        },
        {
          kind: 'message',
          seq: 4,
          messageId: 'a2',
          role: 'assistant',
          content: [
            { type: 'thinking', text: 'running tests' },
            { type: 'tool_use', id: 'call-2', name: 'run_command', input: { command: 'npm test' } },
          ],
        },
      ],
      { externalActive: true },
    );

    // Trailing unresolved tool_use in live CLI session is marked running
    const lastTool = mapped.find((it) => it.id === 'call-2');
    expect(lastTool?.status).toBe('running');

    const segments = groupStreamItemsForDisplay(mapped);
    expect(segments).toHaveLength(2);
    expect(segments[0].kind).toBe('item');
    expect(segments[1].kind).toBe('tool_group');
    if (segments[1].kind === 'tool_group') {
      expect(segments[1].toolCount).toBe(2);
      expect(segments[1].thinkingCount).toBe(2);
      expect(segments[1].items).toHaveLength(4);
    }
  });

  it('keeps standalone thinking blocks without tools as regular items', async () => {
    const { groupStreamItemsForDisplay } = await import('./state');
    const segments = groupStreamItemsForDisplay([
      { id: 'u1', kind: 'user', text: 'hi', status: 'succeeded' },
      { id: 'th1', kind: 'thinking', text: 'just thinking', status: 'succeeded' },
      { id: 'a1', kind: 'assistant', text: 'hello!', status: 'succeeded' },
    ]);
    expect(segments.map((s) => s.kind)).toEqual(['item', 'item', 'item']);
  });
});

describe('context ring metrics, file attachments, Think/YOLO policies, and subagent aggregation', () => {
  it('computes context metrics from projectedTokens/windowTokens, usage fallback, and contextSummary', async () => {
    const {
      computeContextMetrics,
      extractContextFromSummary,
      formatCompactTokenCount,
    } = await import('./state');

    let state = createInitialStudioState({ showContextRing: true });
    expect(state.showContextRing).toBe(true);
    state = studioReducer(state, { type: 'SET_SHOW_CONTEXT_RING', show: false });
    expect(state.showContextRing).toBe(false);

    // Normalize projectedTokens / windowTokens from C++ turn/context event
    state = studioReducer(state, {
      type: 'RPC_EVENT',
      method: 'turn/context',
      params: {
        threadId: 't-ctx',
        turnId: 'turn-1',
        context: { projectedTokens: 192_000, windowTokens: 256_000 },
      },
    });
    const m1 = computeContextMetrics(state.threadData['t-ctx'], null);
    expect(m1.usedTokens).toBe(192_000);
    expect(m1.limitTokens).toBe(256_000);
    expect(m1.percent).toBe(75);
    expect(m1.level).toBe('warn');
    expect(formatCompactTokenCount(m1.usedTokens)).toBe('192k');

    // Usage fallback when turn/context had projectedTokens = 0
    let state2 = createInitialStudioState();
    state2 = studioReducer(state2, {
      type: 'RPC_EVENT',
      method: 'turn/usage',
      params: {
        threadId: 't-u',
        usage: { inputTokens: 92_000, outputTokens: 3_000, cacheReadTokens: 0, cacheCreationTokens: 0 },
      },
    });
    const m2 = computeContextMetrics(state2.threadData['t-u'], {
      configured: true,
      contextWindowTokens: 100_000,
    });
    expect(m2.usedTokens).toBe(95_000);
    expect(m2.percent).toBe(95);
    expect(m2.level).toBe('critical');

    const summaryCtx = extractContextFromSummary({
      estimatedContextTokens: 12_800,
      windowTokens: 128_000,
    });
    expect(summaryCtx?.usedTokens).toBe(12_800);
    expect(summaryCtx?.limitTokens).toBe(128_000);
    expect(summaryCtx?.ratio).toBeCloseTo(0.1);
  });

  it('manages draft file attachments with deduplication and formats structured prompt blocks', async () => {
    const { formatPromptWithFileAttachments } = await import('./state');
    let state = createInitialStudioState();
    const f1 = {
      id: 'wf-1',
      path: 'src/main.cpp',
      source: 'workspace' as const,
      sizeBytes: 42,
      content: 'int main() { return 0; }',
    };
    const f1Updated = {
      id: 'wf-2',
      path: 'src/main.cpp',
      source: 'workspace' as const,
      sizeBytes: 48,
      content: 'int main() { return 1; }',
    };
    const f2 = {
      id: 'lf-1',
      path: 'notes.md',
      source: 'local' as const,
      sizeBytes: 10,
      content: '# Todo',
      truncated: true,
    };

    state = studioReducer(state, {
      type: 'ADD_DRAFT_FILES',
      key: 'local:t1',
      files: [f1, f2],
    });
    expect(state.draftFiles['local:t1']).toHaveLength(2);

    // Same source + path updates in place rather than duplicating
    state = studioReducer(state, {
      type: 'ADD_DRAFT_FILES',
      key: 'local:t1',
      files: [f1Updated],
    });
    expect(state.draftFiles['local:t1']).toHaveLength(2);
    expect(state.draftFiles['local:t1'][0].content).toContain('return 1');

    const formatted = formatPromptWithFileAttachments(
      'Explain these files',
      state.draftFiles['local:t1'],
    );
    expect(formatted).toContain('<attached_file path="src/main.cpp">');
    expect(formatted).toContain('<attached_local_file name="notes.md" truncated="true">');
    expect(formatted).toContain('Explain these files');

    state = studioReducer(state, {
      type: 'REMOVE_DRAFT_FILE',
      key: 'local:t1',
      fileId: 'wf-2',
    });
    expect(state.draftFiles['local:t1']).toHaveLength(1);

    state = studioReducer(state, { type: 'CLEAR_DRAFT_FILES', key: 'local:t1' });
    expect(state.draftFiles['local:t1']).toEqual([]);
  });

  it('tracks Think reasoningEffort and YOLO approvalMode per pane', () => {
    let state = createInitialStudioState({
      approvalMode: 'yolo',
      reasoningEffort: 'high',
    });
    expect(state.composerApprovalMode.primary).toBe('yolo');
    expect(state.composerReasoningEffort.primary).toBe('high');

    state = studioReducer(state, {
      type: 'SET_COMPOSER_APPROVAL_MODE',
      paneId: 'secondary',
      mode: 'accept_edits',
    });
    expect(state.composerApprovalMode.primary).toBe('yolo');
    expect(state.composerApprovalMode.secondary).toBe('accept_edits');

    state = studioReducer(state, {
      type: 'SET_COMPOSER_REASONING_EFFORT',
      effort: 'xhigh',
    });
    expect(state.composerReasoningEffort).toEqual({ primary: 'xhigh', secondary: 'xhigh' });
  });

  it('aggregates subordinate subagent child tools and deltas onto the parent subagent item without top-level stream pollution', () => {
    let state = createInitialStudioState();

    // Outer subagent tool call starts
    state = studioReducer(state, {
      type: 'RPC_EVENT',
      method: 'item/started',
      params: {
        threadId: 't-sub',
        turnId: 'turn-1',
        item: {
          id: 'sub-item-1',
          type: 'tool',
          tool: 'agent',
          input: {
            agent_type: 'Explore',
            description: '检索协议注册表',
            prompt: 'Search protocol registrations in src/app_server',
          },
        },
      },
    });

    // Subordinate child tool starts
    state = studioReducer(state, {
      type: 'RPC_EVENT',
      method: 'item/started',
      params: {
        threadId: 't-sub',
        turnId: 'turn-1',
        item: {
          id: 'child-tool-1',
          type: 'tool',
          tool: 'grep',
          subordinate: true,
          parentItemId: 'sub-item-1',
          subagentSteps: 1,
          subagentTools: 1,
          input: { pattern: 'RegisterMethod' },
        },
      },
    });

    // Subordinate child text delta streams
    state = studioReducer(state, {
      type: 'RPC_EVENT',
      method: 'item/delta',
      params: {
        threadId: 't-sub',
        turnId: 'turn-1',
        itemId: 'child-text-1',
        delta: 'Found 14 registered methods...',
        subordinate: true,
        parentItemId: 'sub-item-1',
      },
    });

    // Subordinate child tool completes
    state = studioReducer(state, {
      type: 'RPC_EVENT',
      method: 'item/completed',
      params: {
        threadId: 't-sub',
        turnId: 'turn-1',
        item: {
          id: 'child-tool-1',
          subordinate: true,
          parentItemId: 'sub-item-1',
          result: 'src/app_server/server.cpp:620',
          isError: false,
        },
      },
    });

    // Outer subagent completes
    state = studioReducer(state, {
      type: 'RPC_EVENT',
      method: 'item/completed',
      params: {
        threadId: 't-sub',
        turnId: 'turn-1',
        item: {
          id: 'sub-item-1',
          result: '已检索完所有协议注册点。',
          isError: false,
          subagentSteps: 2,
          subagentTools: 1,
        },
      },
    });

    const items = state.threadData['t-sub'].items;
    expect(items).toHaveLength(1);
    expect(items[0].id).toBe('sub-item-1');
    expect(items[0].status).toBe('succeeded');
    expect(items[0].subagentSteps).toBe(2);
    expect(items[0].subagentTools).toBe(1);
    expect(items[0].subagentLiveText).toContain('Found 14 registered methods');
    expect(items[0].subagentChildTools).toHaveLength(1);
    expect(items[0].subagentChildTools?.[0]).toMatchObject({
      id: 'child-tool-1',
      toolName: 'grep',
      inputSummary: 'RegisterMethod',
      status: 'succeeded',
    });
  });
});

describe('workspace hide tracking and thread deletion', () => {
  it('tracks hidden workspaces on remove, clears them on upsert, and cleans panes on REMOVE_THREAD / thread/deleted', () => {
    let state = createInitialStudioState();
    const ws: WorkspaceSummary = {
      workspaceKey: 'ws-a',
      displayName: 'Project A',
      rootPath: '/repos/project-a',
      pinned: true,
    };
    state = studioReducer(state, {
      type: 'SET_WORKSPACES',
      workspaces: [ws],
      hiddenWorkspaceKeys: ['ws-old'],
      hiddenWorkspacePaths: ['/repos/old'],
    });
    expect(state.hiddenWorkspaceKeys).toEqual(['ws-old']);
    expect(state.hiddenWorkspacePaths).toEqual(['/repos/old']);

    state = studioReducer(state, {
      type: 'REMOVE_WORKSPACE',
      workspaceKey: 'ws-a',
      rootPath: '/repos/project-a',
    });
    expect(state.workspaces).toHaveLength(0);
    expect(state.hiddenWorkspaceKeys).toContain('ws-a');
    expect(state.hiddenWorkspacePaths).toContain('/repos/project-a');

    state = studioReducer(state, { type: 'UPSERT_WORKSPACE', workspace: ws });
    expect(state.hiddenWorkspaceKeys).not.toContain('ws-a');
    expect(state.hiddenWorkspacePaths).not.toContain('/repos/project-a');

    state = studioReducer(state, {
      type: 'SET_THREADS',
      threads: [
        { threadId: 't-del', cwd: '/repos/project-a' },
        { threadId: 't-keep', cwd: '/repos/project-b' },
      ],
    });
    state = studioReducer(state, {
      type: 'SELECT_THREAD_IN_PANE',
      paneId: 'primary',
      threadId: 't-del',
      workspaceKey: 'ws-a',
    });
    state = studioReducer(state, {
      type: 'APPEND_OPTIMISTIC_USER_ITEM',
      threadId: 't-del',
      text: 'hello',
    });

    state = studioReducer(state, { type: 'REMOVE_THREAD', threadId: 't-del' });
    expect(state.threads.map((t) => t.threadId)).toEqual(['t-keep']);
    expect(state.threadData['t-del']).toBeUndefined();
    expect(state.panes.primary.targetType).toBe('empty');

    state = studioReducer(state, {
      type: 'SELECT_THREAD_IN_PANE',
      paneId: 'secondary',
      threadId: 't-keep',
    });
    state = studioReducer(state, {
      type: 'RPC_EVENT',
      method: 'thread/deleted',
      params: { threadId: 't-keep' },
    });
    expect(state.threads).toHaveLength(0);
    expect(state.panes.secondary.targetType).toBe('empty');
  });
});
