import { describe, expect, it } from 'vitest';
import { computeAvatarPose, petReactionLine, resolveSpriteForMood } from './avatar';

describe('avatar helpers', () => {
  it('maps mood, PAD, blink, and headpat energy to bounded pose parameters', () => {
    const calm = computeAvatarPose({ mood: 'calm', blinkAmount: 0 });
    expect(calm.eyeOpen).toBeGreaterThan(0.7);
    expect(calm.smile).toBeGreaterThan(0);

    const happy = computeAvatarPose({ mood: 'happy', pad: { p: 0.8, a: 0.5, d: 0.2 } });
    expect(happy.smile).toBeGreaterThanOrEqual(0.8);
    expect(happy.aura).toBe('sparkle');

    const sleepy = computeAvatarPose({ mood: 'sleepy' });
    expect(sleepy.eyeOpen).toBeLessThan(0.5);
    expect(sleepy.aura).toBe('sleepy');

    const blinked = computeAvatarPose({ mood: 'curious', blinkAmount: 1 });
    expect(blinked.eyeOpen).toBeLessThan(0.15);

    const petted = computeAvatarPose({ mood: 'calm', petEnergy: 0.9 });
    expect(petted.aura).toBe('heart');
    expect(petted.blush).toBeGreaterThan(0.6);
  });

  it('selects mood/speaking sprites with deterministic fallbacks', () => {
    const sprites = {
      speaking: 'data:image/png;base64,SPK',
      warm: 'data:image/png;base64,WRM',
      idle: 'data:image/png;base64,IDL',
    };
    expect(resolveSpriteForMood(sprites, null, 'warm', 'gentle', true)).toBe(sprites.speaking);
    expect(resolveSpriteForMood(sprites, null, 'warm', 'gentle', false)).toBe(sprites.warm);
    expect(resolveSpriteForMood(sprites, null, 'unknown', 'gentle', false)).toBe(sprites.idle);
    expect(resolveSpriteForMood({}, 'data:image/png;base64,FB', 'calm')).toBe(
      'data:image/png;base64,FB',
    );
    expect(petReactionLine('林汐', 'sleepy')).toContain('林汐');
  });
});
