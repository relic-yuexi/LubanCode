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
