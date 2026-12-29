import { describe, expect, it } from 'vitest';
import {
  filterDevThreads,
  filterDevWorkspaces,
  formatBackgroundModelBadge,
  formatQuietHours,
  isCompanionWorkspacePath,
  moodMeta,
  studyProgressPercent,
  studyStatusLabel,
} from './companion';

describe('companion helpers', () => {
  it('maps moods and study progress cleanly', () => {
    expect(moodMeta('warm').label).toBe('温暖');
    expect(moodMeta('unknown').toneClass).toBe('mood-calm');
    expect(studyStatusLabel('reading')).toBe('研读中');
    expect(studyStatusLabel('completed')).toBe('已读完');
    expect(studyProgressPercent({ completedChapters: 3, totalChapters: 4 })).toBe(75);
    expect(studyProgressPercent({ completedChapters: 0, totalChapters: 0 })).toBe(0);
  });

  it('formats optional background model badge and quiet hours', () => {
    expect(formatBackgroundModelBadge(undefined)).toBe('跟随主模型');
    expect(formatBackgroundModelBadge({ enabled: false, provider: 'fast', model: 'm1' })).toBe(
      '跟随主模型',
    );
    expect(formatBackgroundModelBadge({ enabled: true, provider: 'fast', model: 'mini' })).toBe(
      'fast / mini',
    );
    expect(formatBackgroundModelBadge({ enabled: true, provider: '', model: 'mini' })).toBe('mini');
    expect(formatQuietHours(23, 8)).toBe('23:00 – 08:00');
    expect(formatQuietHours(10, 10)).toBe('未启用');
  });

  it('filters companion workspace and thread out of dev mode lists', () => {
    const dir = '/home/alice/.lubancode/companions/default/workspace';
    expect(isCompanionWorkspacePath(dir)).toBe(true);
    expect(isCompanionWorkspacePath('C:\\Users\\a\\.lubancode\\companions\\default\\workspace')).toBe(
      true,
    );
    expect(isCompanionWorkspacePath('/home/alice/repo/lubancode')).toBe(false);

    const workspaces = [
      { workspaceKey: 'dev', displayName: 'LubanCode', rootPath: '/home/alice/repo' },
      { workspaceKey: 'comp', displayName: 'workspace', rootPath: dir },
    ];
    expect(filterDevWorkspaces(workspaces, dir).map((w) => w.workspaceKey)).toEqual(['dev']);

    const threads = [
      { threadId: 't-dev', cwd: '/home/alice/repo' },
      { threadId: 't-comp', cwd: dir },
      { threadId: 't-comp-id', cwd: '/other' },
    ];
    expect(filterDevThreads(threads, dir, 't-comp-id').map((t) => t.threadId)).toEqual(['t-dev']);
  });
});
