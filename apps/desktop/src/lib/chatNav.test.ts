import { describe, expect, it } from 'vitest';
import type { StreamItem, ThreadRuntimeData } from '../types';
import { groupStreamItemsForDisplay } from './state';
import {
  buildTurnOutline,
  extractSnippet,
  resolveJumpNavId,
  searchDisplaySegments,
  searchLoadedThreadMessages,
  searchPlainItems,
  stripAttachedFileWrappers,
} from './chatNav';

function msg(
  id: string,
  kind: StreamItem['kind'],
  text: string,
  extra?: Partial<StreamItem>,
): StreamItem {
  return {
    id,
    kind,
    text,
    status: 'succeeded',
    ...extra,
  };
}

describe('chatNav helpers', () => {
  it('strips attached file wrappers and extracts filenames', () => {
    const raw =
      '<attached_file path="src/app/main.cpp">int main() {}</attached_file>\n<attached_local_file name="notes.md">hello</attached_local_file>\n请帮我检查编译错误';
    const parsed = stripAttachedFileWrappers(raw);
    expect(parsed.cleanText).toBe('请帮我检查编译错误');
    expect(parsed.attachedNames).toEqual(['src/app/main.cpp', 'notes.md']);
  });

  it('builds 1-based turn outline with tool counts and reply tracking', () => {
    const items: StreamItem[] = [
      msg('u1', 'user', '<attached_file path="a/b.ts">x</attached_file>\n排查一下状态同步问题'),
      msg('t1', 'tool', 'read_file', { toolName: 'read_file', resultText: 'ok' }),
      msg('c1', 'command', 'pnpm test', { toolName: 'run_command', resultText: 'pass' }),
      msg('a1', 'assistant', '我已经定位到状态同步的竞态问题。'),
      msg('u2', 'user', '', {
        images: [
          {
            id: 'img1',
            mediaType: 'image/png',
            data: 'AA==',
            previewUrl: 'data:image/png;base64,AA==',
            sizeBytes: 12,
          },
        ],
      }),
    ];

    const outline = buildTurnOutline(items);
    expect(outline).toHaveLength(2);
    expect(outline[0]).toMatchObject({
      index: 1,
      itemId: 'u1',
      navId: 'u1',
      preview: '排查一下状态同步问题',
      hasReply: true,
      replyItemId: 'a1',
      toolCount: 2,
    });
    expect(outline[1]).toMatchObject({
      index: 2,
      itemId: 'u2',
      preview: '[图片 1 张]',
      hasReply: false,
      toolCount: 0,
    });
  });

  it('searches display segments including tool_group navId mapping and role filtering', () => {
    const items: StreamItem[] = [
      msg('u1', 'user', 'Check UpdateChecker fallback for studio-v0.1.3'),
      msg('t1', 'tool', 'rg studio-v', {
        toolName: 'search',
        resultText: 'Found UpdateChecker match in src/config/update_checker.cpp',
      }),
      msg('t2', 'command', 'ctest', {
        toolName: 'run_command',
        resultText: 'All tests passed',
      }),
      msg('a1', 'assistant', 'Updated UpdateChecker and verified updatechecker behavior.'),
    ];
    const segments = groupStreamItemsForDisplay(items);
    const groupSeg = segments.find((s) => s.kind === 'tool_group');
    expect(groupSeg).toBeTruthy();

    const allMatches = searchDisplaySegments(segments, 'updatechecker', 'all');
    expect(allMatches).toHaveLength(3);
    expect(allMatches[0].navId).toBe('u1');
    expect(allMatches[1].navId).toBe(groupSeg!.id);
    expect(allMatches[1].itemId).toBe('t1');
    expect(allMatches[2].navId).toBe('a1');
    expect(allMatches[2].matchCount).toBe(2);
    expect(allMatches[2].turnIndex).toBe(1);

    const toolOnly = searchDisplaySegments(segments, 'updatechecker', 'tool');
    expect(toolOnly).toHaveLength(1);
    expect(toolOnly[0].role).toBe('tool');

    expect(resolveJumpNavId(segments, 't2')).toBe(groupSeg!.id);
    expect(resolveJumpNavId(segments, 'a1')).toBe('a1');
    expect(resolveJumpNavId(segments, 'missing')).toBeNull();
  });

  it('supports Chinese snippet extraction and companion flat message search', () => {
    const snip = extractSnippet('今天和林汐聊了关于记忆卡片盒和双语词表的设计细节。', '卡片盒', 6);
    expect(snip).not.toBeNull();
    expect(snip!.match).toBe('卡片盒');
    expect(snip!.count).toBe(1);
    expect(snip!.before).toContain('关于记忆');
    expect(snip!.after).toContain('和双语');

    const items: StreamItem[] = [
      msg('cu1', 'user', '我有点累'),
      msg('ca1', 'assistant', '先歇一会儿吧，我在这陪着你。'),
      msg('cn1', 'notice', '已生成日记'),
    ];
    expect(searchPlainItems(items, '陪着你', 'assistant')).toHaveLength(1);
    expect(searchPlainItems(items, '陪着你', 'user')).toHaveLength(0);
  });

  it('searches loaded message contents across dev and companion threads', () => {
    const threadData: Record<string, ThreadRuntimeData> = {
      'th-dev': {
        items: [msg('d1', 'assistant', '这里把 registry_mutex_ 拆成了两段锁避免死锁')],
        lastSeq: 1,
        running: false,
        loaded: true,
      },
      'th-comp': {
        items: [msg('c1', 'assistant', '晚安呀，明天再看那个 registry_mutex_ 问题吧')],
        lastSeq: 1,
        running: false,
        loaded: true,
      },
    };
    const hits = searchLoadedThreadMessages({
      threads: [{ threadId: 'th-dev', workspaceKey: 'ws-1', title: '修复重命名死锁' }],
      threadData,
      companionThreadId: 'th-comp',
      companionName: '林汐',
      query: 'registry_mutex_',
    });
    expect(hits).toHaveLength(2);
    expect(hits[0]).toMatchObject({ threadId: 'th-dev', isCompanion: false, itemId: 'd1' });
    expect(hits[1]).toMatchObject({
      threadId: 'th-comp',
      isCompanion: true,
      threadTitle: '伴侣对话 · 林汐',
      itemId: 'c1',
    });
  });
});
