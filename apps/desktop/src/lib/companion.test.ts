import { describe, expect, it } from 'vitest';
import {
  bigFiveLabel,
  cardKindLabel,
  cardLinkRelLabel,
  driveLabel,
  filterDevThreads,
  filterDevWorkspaces,
  formatBackgroundModelBadge,
  formatQuietHours,
  isCompanionWorkspacePath,
  lexiconLayerLabel,
  matchKindLabel,
  moodMeta,
  padToMeterPercent,
  relationshipStageLabel,
  studyProgressPercent,
  studyStatusLabel,
  supportModeLabel,
  unitToMeterPercent,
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
      { threadId: 't-hidden-key', workspaceKey: 'ws-removed', cwd: '/some/dir' },
      { threadId: 't-hidden-path', cwd: '/home/alice/removed/sub' },
    ];
    expect(
      filterDevThreads(threads, dir, 't-comp-id', ['ws-removed'], ['/home/alice/removed']).map(
        (t) => t.threadId,
      ),
    ).toEqual(['t-dev']);
  });

  it('maps cognitive meters, card metadata, lexicon layers, and relationship labels', () => {
    expect(padToMeterPercent(-1)).toBe(0);
    expect(padToMeterPercent(0)).toBe(50);
    expect(padToMeterPercent(1)).toBe(100);
    expect(padToMeterPercent(2.5)).toBe(100);
    expect(padToMeterPercent(undefined)).toBe(50);
    expect(unitToMeterPercent(-0.2)).toBe(0);
    expect(unitToMeterPercent(0.68)).toBe(68);
    expect(unitToMeterPercent(1.4)).toBe(100);

    expect(bigFiveLabel('openness')).toBe('开放性');
    expect(bigFiveLabel('stability')).toBe('情绪稳定');
    expect(driveLabel('curiosity')).toBe('好奇心');
    expect(driveLabel('relatedness')).toBe('联结感');
    expect(cardKindLabel('insight')).toBe('洞见');
    expect(cardKindLabel('shared_symbol')).toBe('私密词');
    expect(cardLinkRelLabel('supersedes')).toBe('更新替代');
    expect(cardLinkRelLabel('inspired_by')).toBe('启发自');
    expect(lexiconLayerLabel('core')).toBe('核心');
    expect(lexiconLayerLabel('personal')).toBe('私密');
    expect(relationshipStageLabel('stable_companion')).toBe('稳定陪伴');
    expect(supportModeLabel('validation')).toBe('共情安抚');
    expect(matchKindLabel('spread')).toBe('关联扩散');
  });
});
