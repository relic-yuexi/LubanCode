import { describe, expect, it } from 'vitest';
import type { CompanionSnapshot } from '../types';
import {
  buildOnboardingUpdatePatch,
  COMPANION_ARCHETYPES,
  shouldShowCompanionOnboarding,
} from './companionOnboarding';

function makeSnapshot(overrides: Partial<CompanionSnapshot['persona']> = {}): CompanionSnapshot {
  return {
    workspaceDir: '/tmp/companion',
    persona: {
      id: 'default',
      name: '林汐',
      userCallName: '你',
      language: 'zh-CN',
      relationshipStyle: '温暖',
      revision: 1,
      threadId: '',
      lifeLoopEnabled: true,
      lifeTickMinutes: 30,
      quietHoursStart: 23,
      quietHoursEnd: 8,
      proactiveEnabled: true,
      proactiveCooldownMinutes: 180,
      proactiveDailyLimit: 3,
      dailyBackgroundCallLimit: 20,
      backgroundModel: { enabled: false, provider: '', model: '' },
      avatar: { kind: '2d', modelPath: '', voiceProvider: 'browser', voiceId: '' },
      createdAtMs: 0,
      updatedAtMs: 0,
      ...overrides,
    },
    lifeState: {
      mood: 'calm',
      expressionTag: 'gentle',
      currentActivity: '休息',
      innerThought: '',
      currentStudyDocId: '',
      currentStudyTitle: '',
      lastTickMs: 0,
      lastUserInteractionMs: 0,
      lastProactiveMs: 0,
      counterDate: '2026-12-30',
      dailyProactiveCount: 0,
      dailyBackgroundCalls: 0,
      lastDiaryDate: '',
      latestProactiveMessage: '',
      latestProactiveAtMs: 0,
    },
    soulMd: '',
    worldviewMd: '',
    userProfileMd: '',
    counts: { episodes: 0, milestones: 0, studyDocs: 0, diaries: 0 },
  };
}

describe('companion onboarding helpers', () => {
  it('defines four complete personality archetypes', () => {
    expect(COMPANION_ARCHETYPES).toHaveLength(4);
    for (const arch of COMPANION_ARCHETYPES) {
      expect(arch.title.length).toBeGreaterThan(0);
      expect(arch.soulMd.length).toBeGreaterThan(0);
      expect(arch.worldviewMd.length).toBeGreaterThan(0);
      expect(arch.starterPrompts.length).toBeGreaterThanOrEqual(2);
    }
  });

  it('gates onboarding using explicit flag, local skip, and legacy fallback', () => {
    expect(shouldShowCompanionOnboarding(null, 0, false)).toBe(false);
    expect(shouldShowCompanionOnboarding(makeSnapshot({ onboardingCompleted: false }), 5, false)).toBe(
      true,
    );
    expect(shouldShowCompanionOnboarding(makeSnapshot({ onboardingCompleted: false }), 0, true)).toBe(
      false,
    );
    expect(shouldShowCompanionOnboarding(makeSnapshot({ onboardingCompleted: true }), 0, false)).toBe(
      false,
    );

    // Older daemon fallback without onboardingCompleted field
    expect(shouldShowCompanionOnboarding(makeSnapshot({ revision: 1 }), 0, false)).toBe(true);
    expect(shouldShowCompanionOnboarding(makeSnapshot({ revision: 1 }), 2, false)).toBe(false);
    expect(shouldShowCompanionOnboarding(makeSnapshot({ revision: 2 }), 0, false)).toBe(false);
  });

  it('builds a normalized companion/update patch with onboardingCompleted=true', () => {
    const arch = COMPANION_ARCHETYPES[1];
    const patch = buildOnboardingUpdatePatch({
      name: '  ',
      userCallName: '  阿宇 ',
      relationshipStyle: arch.relationshipStyle,
      soulMd: arch.soulMd,
      worldviewMd: arch.worldviewMd,
      traits: arch.traits,
      avatarKind: '2d',
      avatarModelPath: '  /tmp/model.png ',
      voiceProvider: 'off',
      lifeLoopEnabled: true,
      proactiveEnabled: false,
      quietHoursStart: 25,
      quietHoursEnd: -2,
      baseAvatar: { ttsSpeed: 1.2, petAlwaysOnTop: false },
    });
    expect(patch.name).toBe('林汐');
    expect(patch.userCallName).toBe('阿宇');
    expect(patch.onboardingCompleted).toBe(true);
    expect(patch.quietHoursStart).toBe(23);
    expect(patch.quietHoursEnd).toBe(0);
    expect(patch.avatar).toMatchObject({
      kind: '2d',
      modelPath: '/tmp/model.png',
      voiceProvider: 'off',
      ttsSpeed: 1.2,
      petAlwaysOnTop: false,
    });
  });
});
