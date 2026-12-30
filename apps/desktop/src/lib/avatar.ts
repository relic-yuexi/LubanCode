import type { CompanionPadMood } from '../types';

export type AvatarAuraKind = 'none' | 'sparkle' | 'curious' | 'sleepy' | 'focus' | 'heart';

export interface AvatarPoseInput {
  mood?: string;
  expressionTag?: string;
  pad?: CompanionPadMood;
  mouthOpen?: number;
  petEnergy?: number;
  gazeX?: number;
  gazeY?: number;
  blinkAmount?: number;
}

export interface AvatarPose {
  browTilt: number;       // -1 (worried/soft) .. +1 (focused/determined)
  eyeOpen: number;        // 0 (closed) .. 1 (wide)
  smile: number;          // -0.4 .. +1.0
  mouthOpen: number;      // 0 .. 1
  blush: number;          // 0 .. 1
  gazeX: number;          // -1 .. 1
  gazeY: number;          // -1 .. 1
  accentColor: string;
  glowColor: string;
  aura: AvatarAuraKind;
}

function clamp(v: number, lo: number, hi: number): number {
  if (!Number.isFinite(v)) return lo;
  return Math.max(lo, Math.min(hi, v));
}

export function computeAvatarPose(input: AvatarPoseInput): AvatarPose {
  const mood = (input.mood || 'calm').toLowerCase();
  const expr = (input.expressionTag || 'gentle').toLowerCase();
  const p = clamp(input.pad?.p ?? 0.15, -1, 1);
  const a = clamp(input.pad?.a ?? -0.1, -1, 1);
  const pet = clamp(input.petEnergy ?? 0, 0, 1);
  const blink = clamp(input.blinkAmount ?? 0, 0, 1);

  let browTilt = 0;
  let baseEyeOpen = 0.88 + a * 0.1;
  let smile = 0.25 + p * 0.45;
  let blush = Math.max(0.14, 0.22 + p * 0.18 + pet * 0.55);
  let accentColor = '#6366f1';
  let glowColor = 'rgba(99, 102, 241, 0.22)';
  let aura: AvatarAuraKind = 'none';

  switch (mood) {
    case 'happy':
      smile = Math.max(smile, 0.82);
      baseEyeOpen = 0.82;
      blush = Math.max(blush, 0.55);
      accentColor = '#f59e0b';
      glowColor = 'rgba(245, 158, 11, 0.28)';
      aura = 'sparkle';
      break;
    case 'warm':
      smile = Math.max(smile, 0.62);
      blush = Math.max(blush, 0.42);
      accentColor = '#ec4899';
      glowColor = 'rgba(236, 72, 153, 0.24)';
      aura = 'sparkle';
      break;
    case 'curious':
      browTilt = 0.28;
      baseEyeOpen = 0.96;
      smile = Math.max(smile, 0.36);
      accentColor = '#0ea5e9';
      glowColor = 'rgba(14, 165, 233, 0.26)';
      aura = 'curious';
      break;
    case 'focused':
      browTilt = 0.45;
      baseEyeOpen = 0.78;
      smile = 0.12;
      accentColor = '#14b8a6';
      glowColor = 'rgba(20, 184, 166, 0.22)';
      aura = 'focus';
      break;
    case 'thoughtful':
    case 'reflective':
      browTilt = -0.2;
      baseEyeOpen = 0.74;
      smile = 0.1;
      accentColor = '#8b5cf6';
      glowColor = 'rgba(139, 92, 246, 0.22)';
      break;
    case 'sleepy':
      browTilt = -0.15;
      baseEyeOpen = 0.36;
      smile = 0.18;
      accentColor = '#64748b';
      glowColor = 'rgba(100, 116, 139, 0.2)';
      aura = 'sleepy';
      break;
    default:
      break;
  }

  if (expr === 'smiling') smile = Math.max(smile, 0.72);
  if (expr === 'focused') browTilt = Math.max(browTilt, 0.35);
  if (pet > 0.2) {
    smile = Math.max(smile, 0.85);
    baseEyeOpen = Math.min(baseEyeOpen, 0.48);
    aura = 'heart';
  }

  return {
    browTilt: clamp(browTilt, -1, 1),
    eyeOpen: clamp(baseEyeOpen * (1 - blink * 0.92), 0.04, 1),
    smile: clamp(smile, -0.4, 1),
    mouthOpen: clamp(input.mouthOpen ?? 0, 0, 1),
    blush: clamp(blush, 0, 1),
    gazeX: clamp(input.gazeX ?? 0, -1, 1),
    gazeY: clamp(input.gazeY ?? 0, -1, 1),
    accentColor,
    glowColor,
    aura,
  };
}

export function resolveSpriteForMood(
  sprites: Record<string, string>,
  fallbackUrl: string | null | undefined,
  mood?: string,
  expressionTag?: string,
  speaking = false,
): string | null {
  const keys: string[] = [];
  if (speaking) keys.push('speaking', 'talk', 'talking');
  if (expressionTag) keys.push(expressionTag.toLowerCase());
  if (mood) keys.push(mood.toLowerCase());
  keys.push('idle', 'calm', 'default');
  for (const key of keys) {
    const found = sprites[key];
    if (found) return found;
  }
  if (fallbackUrl) return fallbackUrl;
  const first = Object.values(sprites)[0];
  return first || null;
}

export function petReactionLine(companionName: string, mood?: string): string {
  const name = companionName.trim() || '林汐';
  if ((mood || '').toLowerCase() === 'sleepy') {
    return `${name} 轻轻蹭了蹭：“嗯……有点困了，但还是很高兴你在。”`;
  }
  const pool = [
    `${name} 弯起眼睛笑了：“怎么啦，突然摸摸头？”`,
    `“我在呢，随时都可以聊聊天。”`,
    `${name} 晃了晃脑袋：“今天过得怎么样呀？”`,
    `“谢谢你的小互动，心情暖暖的。”`,
  ];
  return pool[Math.floor(Date.now() / 1000) % pool.length];
}
