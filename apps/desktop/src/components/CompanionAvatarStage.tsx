import { useEffect, useRef, useState } from 'react';
import type { CompanionLoadedAvatarAsset, CompanionPadMood } from '../types';
import { computeAvatarPose, resolveSpriteForMood } from '../lib/avatar';
import { moodMeta } from '../lib/companion';

export interface CompanionAvatarStageProps {
  name: string;
  kind?: '2d' | 'custom_2d' | 'live2d' | 'none' | string;
  size?: 'stage' | 'compact' | 'pet';
  mood?: string;
  expressionTag?: string;
  pad?: CompanionPadMood;
  speaking?: boolean;
  mouthLevel?: number;
  loadedAsset?: CompanionLoadedAvatarAsset | null;
  onPet?: () => void;
}

export function CompanionAvatarStage({
  name,
  kind = '2d',
  size = 'stage',
  mood = 'calm',
  expressionTag = 'gentle',
  pad,
  speaking = false,
  mouthLevel = 0,
  loadedAsset = null,
  onPet,
}: CompanionAvatarStageProps) {
  const canvasRef = useRef<HTMLCanvasElement | null>(null);
  const gazeRef = useRef<{ x: number; y: number }>({ x: 0, y: 0 });
  const petEnergyRef = useRef<number>(0);
  const mouthRef = useRef<number>(0);
  const moodRef = useRef<string>(mood);
  const exprRef = useRef<string>(expressionTag);
  const padRef = useRef<CompanionPadMood | undefined>(pad);
  const speakingRef = useRef<boolean>(speaking);

  const [petBounce, setPetBounce] = useState(false);
  const [selectedExp, setSelectedExp] = useState<string>('');
  const [activeMotion, setActiveMotion] = useState<string>('');
  const petBounceTimerRef = useRef<number | null>(null);
  const activeMotionTimerRef = useRef<number | null>(null);

  mouthRef.current = speaking ? Math.max(mouthLevel, 0.14) : 0;
  moodRef.current = mood;
  exprRef.current = expressionTag;
  padRef.current = pad;
  speakingRef.current = speaking;

  useEffect(() => {
    return () => {
      if (petBounceTimerRef.current !== null) {
        window.clearTimeout(petBounceTimerRef.current);
        petBounceTimerRef.current = null;
      }
      if (activeMotionTimerRef.current !== null) {
        window.clearTimeout(activeMotionTimerRef.current);
        activeMotionTimerRef.current = null;
      }
    };
  }, []);

  const triggerPet = () => {
    petEnergyRef.current = 1.0;
    setPetBounce(true);
    if (petBounceTimerRef.current !== null) {
      window.clearTimeout(petBounceTimerRef.current);
    }
    petBounceTimerRef.current = window.setTimeout(() => {
      setPetBounce(false);
      petBounceTimerRef.current = null;
    }, 620);
    onPet?.();
  };

  const handlePointerMove = (e: React.PointerEvent<HTMLElement>) => {
    const rect = e.currentTarget.getBoundingClientRect();
    if (rect.width <= 0 || rect.height <= 0) return;
    const nx = ((e.clientX - rect.left) / rect.width) * 2 - 1;
    const ny = ((e.clientY - rect.top) / rect.height) * 2 - 1;
    gazeRef.current = {
      x: Math.max(-1, Math.min(1, nx)),
      y: Math.max(-1, Math.min(1, ny)),
    };
  };

  const handlePointerLeave = () => {
    gazeRef.current = { x: 0, y: 0 };
  };

  const shouldRenderCanvas =
    kind === '2d' ||
    (kind === 'custom_2d' && !loadedAsset) ||
    (kind === 'live2d' && (!loadedAsset || loadedAsset.kind !== 'live2d' || !loadedAsset.previewUrl));

  useEffect(() => {
    if (!shouldRenderCanvas) return;
    const canvas = canvasRef.current;
    if (!canvas) return;
    const ctx = canvas.getContext('2d');
    if (!ctx) return;

    let rafId = 0;
    let disposed = false;
    let blinkTimer = 1.8;
    let blinkPhase = 0;
    let lastTs = performance.now();
    let lastDrawTs = 0;
    let elapsed = 0;
    let smoothMouth = 0;

    const width = size === 'pet' ? 196 : size === 'compact' ? 92 : 220;
    const height = size === 'pet' ? 196 : size === 'compact' ? 92 : 196;
    const dpr = Math.min(2, window.devicePixelRatio || 1);
    canvas.width = Math.round(width * dpr);
    canvas.height = Math.round(height * dpr);

    const drawHeart = (x: number, y: number, r: number) => {
      ctx.beginPath();
      ctx.moveTo(x, y + r * 0.45);
      ctx.bezierCurveTo(x - r, y - r * 0.15, x - r * 0.95, y - r * 0.95, x, y - r * 0.35);
      ctx.bezierCurveTo(x + r * 0.95, y - r * 0.95, x + r, y - r * 0.15, x, y + r * 0.45);
      ctx.closePath();
      ctx.fill();
    };

    const drawSparkle = (x: number, y: number, r: number) => {
      const inner = r * 0.28;
      ctx.beginPath();
      ctx.moveTo(x, y - r);
      ctx.lineTo(x + inner, y - inner);
      ctx.lineTo(x + r, y);
      ctx.lineTo(x + inner, y + inner);
      ctx.lineTo(x, y + r);
      ctx.lineTo(x - inner, y + inner);
      ctx.lineTo(x - r, y);
      ctx.lineTo(x - inner, y - inner);
      ctx.closePath();
      ctx.fill();
    };

    const drawQuestionMark = (x: number, y: number, s: number) => {
      ctx.lineWidth = 2.4;
      ctx.lineCap = 'round';
      ctx.beginPath();
      ctx.arc(x, y - s * 0.45, s * 0.45, Math.PI * 1.05, Math.PI * 2.18);
      ctx.quadraticCurveTo(x + s * 0.05, y + s * 0.05, x, y + s * 0.28);
      ctx.stroke();
      ctx.beginPath();
      ctx.arc(x, y + s * 0.62, s * 0.14, 0, Math.PI * 2);
      ctx.fill();
    };

    const drawSleepZ = (x: number, y: number, s: number) => {
      ctx.lineWidth = 2;
      ctx.lineCap = 'round';
      ctx.lineJoin = 'round';
      ctx.beginPath();
      ctx.moveTo(x - s * 0.45, y - s * 0.45);
      ctx.lineTo(x + s * 0.45, y - s * 0.45);
      ctx.lineTo(x - s * 0.45, y + s * 0.45);
      ctx.lineTo(x + s * 0.45, y + s * 0.45);
      ctx.stroke();
    };

    const draw = (now: number) => {
      if (disposed) return;
      if (typeof document !== 'undefined' && document.hidden) {
        lastTs = now;
        rafId = requestAnimationFrame(draw);
        return;
      }
      if (lastDrawTs > 0 && now - lastDrawTs < 32) {
        rafId = requestAnimationFrame(draw);
        return;
      }
      lastDrawTs = now;
      try {
        const dt = Math.min(0.08, Math.max(0.001, (now - lastTs) / 1000));
        lastTs = now;
        elapsed += dt;

        // Natural blinking cycle
        blinkTimer -= dt;
      if (blinkTimer <= 0 && blinkPhase <= 0) {
        blinkPhase = 0.22;
        blinkTimer = 2.6 + Math.sin(elapsed * 1.7) * 1.2 + 1.1;
      }
      let blinkAmount = 0;
      if (blinkPhase > 0) {
        blinkPhase -= dt;
        const p = Math.max(0, blinkPhase / 0.22);
        blinkAmount = Math.sin(p * Math.PI);
      }

      // Decay headpat blush & smooth mouth level
      petEnergyRef.current = Math.max(0, petEnergyRef.current - dt * 0.85);
      const targetMouth = mouthRef.current;
      smoothMouth += (targetMouth - smoothMouth) * Math.min(1, dt * 16);

      const pose = computeAvatarPose({
        mood: moodRef.current,
        expressionTag: exprRef.current,
        pad: padRef.current,
        mouthOpen: smoothMouth,
        petEnergy: petEnergyRef.current,
        gazeX: gazeRef.current.x,
        gazeY: gazeRef.current.y,
        blinkAmount,
      });

      ctx.save();
      ctx.scale(dpr, dpr);
      ctx.clearRect(0, 0, width, height);

      const cx = width / 2;
      const cy = height * 0.52;
      const scale = Math.min(width, height) / 210;
      const breathe = Math.sin(elapsed * 2.1) * 2.4 * scale;
      const sway = Math.sin(elapsed * 1.15) * 1.6 * scale;
      const bounce = petEnergyRef.current > 0 ? Math.sin(petEnergyRef.current * Math.PI * 3) * 4 * scale : 0;

      // Soft mood aura halo
      const halo = ctx.createRadialGradient(cx, cy + breathe, 14 * scale, cx, cy + breathe, 92 * scale);
      halo.addColorStop(0, pose.glowColor);
      halo.addColorStop(1, 'rgba(0, 0, 0, 0)');
      ctx.fillStyle = halo;
      ctx.beginPath();
      ctx.arc(cx, cy + breathe, 92 * scale, 0, Math.PI * 2);
      ctx.fill();

      ctx.translate(cx + sway, cy + breathe - bounce);
      ctx.scale(scale, scale);

      // Speaking pulse ring
      if (speakingRef.current) {
        const ringR = 78 + Math.sin(elapsed * 10) * 3.5;
        ctx.strokeStyle = pose.accentColor;
        ctx.globalAlpha = 0.35 + smoothMouth * 0.35;
        ctx.lineWidth = 2.4;
        ctx.beginPath();
        ctx.arc(0, 0, ringR, 0, Math.PI * 2);
        ctx.stroke();
        ctx.globalAlpha = 1;
      }

      // Back hair silhouette
      const hairGrad = ctx.createLinearGradient(0, -76, 0, 88);
      hairGrad.addColorStop(0, '#2c2f48');
      hairGrad.addColorStop(1, '#1d2033');
      ctx.fillStyle = hairGrad;
      ctx.beginPath();
      ctx.ellipse(0, 4, 58, 70, 0, 0, Math.PI * 2);
      ctx.fill();

      // Side hair drapes
      ctx.beginPath();
      ctx.moveTo(-54, -4);
      ctx.quadraticCurveTo(-68, 52, -48, 86);
      ctx.quadraticCurveTo(-30, 74, -30, 34);
      ctx.closePath();
      ctx.fill();
      ctx.beginPath();
      ctx.moveTo(54, -4);
      ctx.quadraticCurveTo(68, 52, 48, 86);
      ctx.quadraticCurveTo(30, 74, 30, 34);
      ctx.closePath();
      ctx.fill();

      // Shoulders / cozy sweater
      const sweaterGrad = ctx.createLinearGradient(-44, 54, 44, 96);
      sweaterGrad.addColorStop(0, pose.accentColor);
      sweaterGrad.addColorStop(1, '#312e59');
      ctx.fillStyle = sweaterGrad;
      ctx.beginPath();
      ctx.ellipse(0, 84, 50, 30, 0, Math.PI, Math.PI * 2, false);
      ctx.lineTo(50, 102);
      ctx.lineTo(-50, 102);
      ctx.closePath();
      ctx.fill();

      // Collar
      ctx.fillStyle = '#f8fafc';
      ctx.beginPath();
      ctx.ellipse(0, 59, 18, 8, 0, 0, Math.PI * 2);
      ctx.fill();

      // Neck
      ctx.fillStyle = '#fde6d6';
      ctx.fillRect(-10, 42, 20, 20);

      // Face oval
      ctx.fillStyle = '#fff0e4';
      ctx.beginPath();
      ctx.ellipse(0, 4, 44, 48, 0, 0, Math.PI * 2);
      ctx.fill();

      // Soft cheek blush
      ctx.fillStyle = `rgba(244, 114, 148, ${(pose.blush * 0.48).toFixed(2)})`;
      ctx.beginPath();
      ctx.ellipse(-24, 16, 10, 5.5, 0, 0, Math.PI * 2);
      ctx.ellipse(24, 16, 10, 5.5, 0, 0, Math.PI * 2);
      ctx.fill();

      // Eyes
      const gx = pose.gazeX * 3.2;
      const gy = pose.gazeY * 2.2;
      const drawEye = (ex: number) => {
        ctx.save();
        ctx.translate(ex, 2);
        if (pose.eyeOpen < 0.22) {
          // Closed / happy crescent
          ctx.strokeStyle = '#2b2840';
          ctx.lineWidth = 2.6;
          ctx.lineCap = 'round';
          ctx.beginPath();
          if (pose.smile > 0.55) {
            ctx.arc(0, 2, 8.5, Math.PI * 1.15, Math.PI * 1.85);
          } else {
            ctx.moveTo(-8, 1);
            ctx.quadraticCurveTo(0, 5, 8, 1);
          }
          ctx.stroke();
        } else {
          const ry = 10.5 * pose.eyeOpen;
          ctx.fillStyle = '#ffffff';
          ctx.beginPath();
          ctx.ellipse(0, 0, 9.5, ry, 0, 0, Math.PI * 2);
          ctx.fill();

          // Iris
          const irisGrad = ctx.createRadialGradient(gx, gy - 1, 1, gx, gy + 1, 8.5);
          irisGrad.addColorStop(0, pose.accentColor);
          irisGrad.addColorStop(1, '#1f2340');
          ctx.fillStyle = irisGrad;
          ctx.beginPath();
          ctx.ellipse(gx, gy, 6.2, Math.min(ry * 0.92, 7.6), 0, 0, Math.PI * 2);
          ctx.fill();

          // Specular highlights
          ctx.fillStyle = '#ffffff';
          ctx.beginPath();
          ctx.arc(gx - 2.3, gy - 2.6, 2.2, 0, Math.PI * 2);
          ctx.arc(gx + 2.4, gy + 1.8, 1.05, 0, Math.PI * 2);
          ctx.fill();

          // Upper lash line
          ctx.strokeStyle = '#231f36';
          ctx.lineWidth = 2.8;
          ctx.lineCap = 'round';
          ctx.beginPath();
          ctx.ellipse(0, -1, 10, ry, 0, Math.PI * 1.12, Math.PI * 1.88);
          ctx.stroke();
        }
        ctx.restore();
      };
      drawEye(-18);
      drawEye(18);

      // Eyebrows
      ctx.strokeStyle = '#363252';
      ctx.lineWidth = 2.1;
      ctx.lineCap = 'round';
      const bt = pose.browTilt * 3.5;
      ctx.beginPath();
      ctx.moveTo(-26, -15 - bt * 0.4);
      ctx.quadraticCurveTo(-18, -19, -10, -15 + bt * 0.6);
      ctx.moveTo(10, -15 + bt * 0.6);
      ctx.quadraticCurveTo(18, -19, 26, -15 - bt * 0.4);
      ctx.stroke();

      // Mouth (lip-sync driven by smoothMouth)
      ctx.save();
      ctx.translate(0, 27);
      if (pose.mouthOpen > 0.1) {
        const mh = 2.5 + pose.mouthOpen * 9.5;
        const mw = 6.5 + pose.mouthOpen * 2.5;
        ctx.fillStyle = '#c85a73';
        ctx.beginPath();
        ctx.ellipse(0, 0, mw, mh, 0, 0, Math.PI * 2);
        ctx.fill();
        ctx.fillStyle = '#f9a8b8';
        ctx.beginPath();
        ctx.ellipse(0, mh * 0.28, mw * 0.55, mh * 0.42, 0, 0, Math.PI * 2);
        ctx.fill();
      } else {
        ctx.strokeStyle = '#9f4f63';
        ctx.lineWidth = 2.1;
        ctx.lineCap = 'round';
        ctx.beginPath();
        ctx.moveTo(-7.5, -pose.smile * 1.2);
        ctx.quadraticCurveTo(0, pose.smile * 6.5, 7.5, -pose.smile * 1.2);
        ctx.stroke();
      }
      ctx.restore();

      // Front bangs + side hair highlight
      ctx.fillStyle = '#2c2f48';
      ctx.beginPath();
      ctx.moveTo(-48, -18);
      ctx.quadraticCurveTo(-44, -66, 0, -64);
      ctx.quadraticCurveTo(44, -66, 48, -18);
      ctx.quadraticCurveTo(28, -32, 16, -18);
      ctx.quadraticCurveTo(6, -34, -4, -18);
      ctx.quadraticCurveTo(-18, -34, -28, -20);
      ctx.quadraticCurveTo(-38, -30, -48, -18);
      ctx.closePath();
      ctx.fill();

      // Hairpin accent
      ctx.strokeStyle = pose.accentColor;
      ctx.lineWidth = 3.2;
      ctx.lineCap = 'round';
      ctx.beginPath();
      ctx.moveTo(-34, -34);
      ctx.lineTo(-22, -28);
      ctx.stroke();

      // Mood aura particles (pure vector paths avoid OS symbol/emoji font stalls)
      if (pose.aura === 'heart') {
        const lift = (1 - petEnergyRef.current) * 18;
        ctx.fillStyle = '#f43f5e';
        ctx.globalAlpha = Math.min(1, petEnergyRef.current * 1.4);
        drawHeart(-38, -54 - lift, 8.5);
        drawHeart(38, -48 - lift * 0.8, 7.5);
        ctx.globalAlpha = 1;
      } else if (pose.aura === 'sparkle') {
        const pulse = 0.55 + Math.sin(elapsed * 4) * 0.4;
        ctx.fillStyle = pose.accentColor;
        ctx.globalAlpha = pulse;
        drawSparkle(48, -46 + Math.sin(elapsed * 3) * 3, 7);
        drawSparkle(-52, -32 - Math.sin(elapsed * 2.5) * 3, 5.5);
        ctx.globalAlpha = 1;
      } else if (pose.aura === 'curious') {
        ctx.fillStyle = pose.accentColor;
        ctx.strokeStyle = pose.accentColor;
        drawQuestionMark(48, -44 + Math.sin(elapsed * 3.2) * 3, 9);
      } else if (pose.aura === 'sleepy') {
        const drift = (elapsed * 12) % 24;
        ctx.strokeStyle = pose.accentColor;
        ctx.globalAlpha = Math.max(0, 1 - drift / 28);
        drawSleepZ(44, -34 - drift, 7);
        drawSleepZ(54, -44 - drift * 1.1, 4.5);
        ctx.globalAlpha = 1;
      }

      ctx.restore();
      } catch {
        cancelAnimationFrame(rafId);
        return;
      }
      if (!disposed) {
        rafId = requestAnimationFrame(draw);
      }
    };

    rafId = requestAnimationFrame(draw);
    return () => {
      disposed = true;
      cancelAnimationFrame(rafId);
    };
  }, [shouldRenderCanvas, size]);

  const moodInfo = moodMeta(mood);
  const avatarInitial = (name || '林').slice(0, 1);

  if (kind === 'none') {
    return (
      <div className={`companion-stage companion-stage-${size}`}>
        <button
          type="button"
          className={`companion-stage-initial ${moodInfo.toneClass} ${speaking ? 'companion-speaking' : ''} ${petBounce ? 'companion-pet-bounce' : ''}`}
          onClick={triggerPet}
          title={`点一点和 ${name} 互动`}
        >
          {avatarInitial}
        </button>
      </div>
    );
  }

  const spriteSrc =
    kind === 'custom_2d' && loadedAsset
      ? loadedAsset.kind === 'image'
        ? loadedAsset.dataUrl
        : loadedAsset.kind === 'sprites'
          ? resolveSpriteForMood(
              loadedAsset.sprites,
              loadedAsset.fallbackUrl,
              mood,
              expressionTag,
              speaking,
            )
          : null
      : null;

  const live2dAsset = kind === 'live2d' && loadedAsset?.kind === 'live2d' ? loadedAsset : null;

  return (
    <div
      className={`companion-stage companion-stage-${size} ${speaking ? 'companion-speaking' : ''}`}
      onPointerMove={handlePointerMove}
      onPointerLeave={handlePointerLeave}
    >
      <button
        type="button"
        className={`companion-stage-hit ${petBounce ? 'companion-pet-bounce' : ''} ${activeMotion ? 'companion-motion-pulse' : ''}`}
        onClick={triggerPet}
        title={`点击摸摸头，和 ${name} 互动`}
        aria-label={`和 ${name} 的形象互动`}
      >
        {spriteSrc ? (
          <img src={spriteSrc} alt={name} className="companion-stage-img" />
        ) : live2dAsset?.previewUrl ? (
          <img
            src={live2dAsset.previewUrl}
            alt={live2dAsset.name || name}
            className="companion-stage-img companion-live2d-preview"
          />
        ) : (
          <canvas ref={canvasRef} className="companion-avatar-canvas" />
        )}
      </button>

      {live2dAsset && (size === 'stage') && (
        <div className="companion-live2d-meta">
          <div className="companion-chip-row">
            <span className="companion-tag">Live2D · {live2dAsset.name}</span>
            {selectedExp && <span className="companion-match-badge">表情：{selectedExp}</span>}
          </div>
          {live2dAsset.expressions.length > 0 && (
            <div className="companion-chip-row">
              {live2dAsset.expressions.slice(0, 6).map((exp) => (
                <button
                  key={exp}
                  type="button"
                  className={`companion-diary-pill ${selectedExp === exp ? 'active' : ''}`}
                  onClick={() => setSelectedExp(exp)}
                >
                  {exp}
                </button>
              ))}
            </div>
          )}
          {live2dAsset.motionGroups.length > 0 && (
            <div className="companion-chip-row">
              {live2dAsset.motionGroups.slice(0, 5).map((mg) => (
                <button
                  key={mg}
                  type="button"
                  className="companion-chip"
                  onClick={() => {
                    setActiveMotion(mg);
                    if (activeMotionTimerRef.current !== null) {
                      window.clearTimeout(activeMotionTimerRef.current);
                    }
                    activeMotionTimerRef.current = window.setTimeout(() => {
                      setActiveMotion('');
                      activeMotionTimerRef.current = null;
                    }, 550);
                  }}
                >
                  动作：{mg}
                </button>
              ))}
            </div>
          )}
        </div>
      )}
    </div>
  );
}
