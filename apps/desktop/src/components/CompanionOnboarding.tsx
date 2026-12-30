import { useState } from 'react';
import {
  ArrowLeft,
  ArrowRight,
  Check,
  ChevronDown,
  ChevronUp,
  Code2,
  FolderOpen,
  Heart,
  Loader2,
  Sparkles,
} from 'lucide-react';
import type {
  CompanionBigFiveTraits,
  CompanionLoadedAvatarAsset,
  CompanionSnapshot,
} from '../types';
import {
  buildOnboardingUpdatePatch,
  COMPANION_ARCHETYPES,
  type CompanionArchetype,
} from '../lib/companionOnboarding';
import { CompanionAvatarStage } from './CompanionAvatarStage';

interface CompanionOnboardingProps {
  snapshot: CompanionSnapshot;
  userProfileMd: string;
  loadedAvatarAsset: CompanionLoadedAvatarAsset | null;
  busy?: boolean;
  onSwitchToDev: () => void;
  onSkip: () => void;
  onPickAvatarAsset?: (kind: 'image' | 'custom_2d_dir' | 'live2d') => Promise<string | null>;
  onPreviewAvatarPath?: (kind: string, path: string) => void;
  onComplete: (payload: {
    personaPatch: Record<string, unknown>;
    userProfileMd: string;
    boundariesNote: string;
    starterPrompt?: string;
  }) => Promise<void>;
}

const STEPS = [
  { id: 1, label: '初见与形象' },
  { id: 2, label: '性格与三观' },
  { id: 3, label: '节律与边界' },
  { id: 4, label: '认识你' },
] as const;

export function CompanionOnboarding({
  snapshot,
  userProfileMd,
  loadedAvatarAsset,
  busy = false,
  onSwitchToDev,
  onSkip,
  onPickAvatarAsset,
  onPreviewAvatarPath,
  onComplete,
}: CompanionOnboardingProps) {
  const defaultArch = COMPANION_ARCHETYPES[0];
  const [step, setStep] = useState<number>(1);
  const [name, setName] = useState(snapshot.persona.name || '林汐');
  const [userCallName, setUserCallName] = useState(snapshot.persona.userCallName || '你');
  const [avatarKind, setAvatarKind] = useState(snapshot.persona.avatar?.kind || '2d');
  const [avatarModelPath, setAvatarModelPath] = useState(snapshot.persona.avatar?.modelPath || '');
  const [pickingAvatar, setPickingAvatar] = useState(false);

  const [selectedArchId, setSelectedArchId] = useState<CompanionArchetype['id']>(defaultArch.id);
  const [relationshipStyle, setRelationshipStyle] = useState(
    snapshot.persona.relationshipStyle || defaultArch.relationshipStyle,
  );
  const [traits, setTraits] = useState<CompanionBigFiveTraits>(
    snapshot.persona.traits ?? defaultArch.traits,
  );
  const [soulMd, setSoulMd] = useState(snapshot.soulMd || defaultArch.soulMd);
  const [worldviewMd, setWorldviewMd] = useState(snapshot.worldviewMd || defaultArch.worldviewMd);
  const [showAdvancedSoul, setShowAdvancedSoul] = useState(false);

  const [lifeLoopEnabled, setLifeLoopEnabled] = useState(snapshot.persona.lifeLoopEnabled ?? true);
  const [proactiveEnabled, setProactiveEnabled] = useState(
    snapshot.persona.proactiveEnabled ?? true,
  );
  const [quietHoursStart, setQuietHoursStart] = useState(snapshot.persona.quietHoursStart ?? 23);
  const [quietHoursEnd, setQuietHoursEnd] = useState(snapshot.persona.quietHoursEnd ?? 8);
  const [voiceProvider, setVoiceProvider] = useState(
    snapshot.persona.avatar?.voiceProvider || 'browser',
  );
  const [boundariesNote, setBoundariesNote] = useState(
    snapshot.relationship?.boundariesNote || '',
  );

  const [profileDraft, setProfileDraft] = useState(userProfileMd || '');
  const [starterPrompt, setStarterPrompt] = useState(defaultArch.starterPrompts[0] || '');
  const [petHint, setPetHint] = useState('');

  const activeArchetype =
    COMPANION_ARCHETYPES.find((a) => a.id === selectedArchId) ?? defaultArch;

  const selectArchetype = (arch: CompanionArchetype) => {
    setSelectedArchId(arch.id);
    setRelationshipStyle(arch.relationshipStyle);
    setTraits(arch.traits);
    setSoulMd(arch.soulMd);
    setWorldviewMd(arch.worldviewMd);
    if (arch.starterPrompts.length > 0) {
      setStarterPrompt(arch.starterPrompts[0]);
    }
  };

  const handlePickAvatar = async (kind: 'image' | 'custom_2d_dir' | 'live2d') => {
    if (!onPickAvatarAsset || pickingAvatar) return;
    setPickingAvatar(true);
    try {
      const picked = await onPickAvatarAsset(kind);
      if (picked) {
        setAvatarModelPath(picked);
        const nextKind = kind === 'live2d' ? 'live2d' : 'custom_2d';
        setAvatarKind(nextKind);
        onPreviewAvatarPath?.(nextKind, picked);
      }
    } finally {
      setPickingAvatar(false);
    }
  };

  const handleFinish = async (sendGreeting: boolean) => {
    const personaPatch = buildOnboardingUpdatePatch({
      name,
      userCallName,
      relationshipStyle,
      soulMd,
      worldviewMd,
      traits,
      avatarKind,
      avatarModelPath,
      voiceProvider,
      lifeLoopEnabled,
      proactiveEnabled,
      quietHoursStart,
      quietHoursEnd,
      baseAvatar: snapshot.persona.avatar,
    });
    await onComplete({
      personaPatch,
      userProfileMd: profileDraft.trim(),
      boundariesNote: boundariesNote.trim(),
      starterPrompt: sendGreeting ? starterPrompt.trim() || undefined : undefined,
    });
  };

  return (
    <div className="companion-onboarding-shell">
      <header className="companion-onboarding-topbar">
        <button type="button" className="btn btn-xs btn-ghost" onClick={onSwitchToDev}>
          <Code2 size={13} />
          <span>返回开发</span>
        </button>
        <div className="companion-onboarding-steps" role="list" aria-label="引导步骤">
          {STEPS.map((s) => {
            const done = step > s.id;
            const current = step === s.id;
            return (
              <button
                key={s.id}
                type="button"
                className={`onboarding-step-pill ${current ? 'active' : ''} ${done ? 'done' : ''}`}
                onClick={() => setStep(s.id)}
              >
                <span className="onboarding-step-num">
                  {done ? <Check size={11} /> : s.id}
                </span>
                <span>{s.label}</span>
              </button>
            );
          })}
        </div>
        <button type="button" className="btn btn-xs btn-ghost" onClick={onSkip} disabled={busy}>
          跳过，直接开始
        </button>
      </header>

      <main className="companion-onboarding-body">
        <div className="companion-onboarding-card">
          <div className="onboarding-card-intro">
            <span className="companion-tag">
              <Heart size={11} /> 伴侣初始化向导
            </span>
            <h1 className="onboarding-title">
              {step === 1 && '第一次见面，先认识你的专属伴侣'}
              {step === 2 && '为她选择性格底色与三观'}
              {step === 3 && '约定日常节律、语音与相处边界'}
              {step === 4 && `让 ${name.trim() || '林汐'} 先认识你`}
            </h1>
            <p className="onboarding-sub">
              {step === 1 && '所有设定随时都能在右侧「灵魂」面板修改，你也可以先用内置 2D 动态形象体验。'}
              {step === 2 && '选一个最舒服的相处气质，也可以展开微调她的灵魂与三观文档。'}
              {step === 3 && '她有自己的生活节律与安静时段，尊重你的独处时间，不会无休止打扰。'}
              {step === 4 && '写一句关于你的简短介绍，或直接选一句开场白开始你们的第一段对话。'}
            </p>
          </div>

          {step === 1 && (
            <div className="onboarding-stage-grid">
              <div className="onboarding-avatar-preview">
                <CompanionAvatarStage
                  name={name.trim() || '林汐'}
                  kind={avatarKind}
                  size="stage"
                  mood="warm"
                  expressionTag="smiling"
                  loadedAsset={loadedAvatarAsset}
                  onPet={() => setPetHint(`已轻点互动：${name.trim() || '林汐'} 向你挥了挥手。`)}
                />
                <span className="onboarding-preview-hint">
                  {petHint || '轻点形象可以试试互动效果'}
                </span>
              </div>
              <div className="onboarding-fields">
                <label className="companion-field">
                  <span>她的名字</span>
                  <input
                    type="text"
                    value={name}
                    onChange={(e) => setName(e.target.value)}
                    placeholder="林汐"
                  />
                </label>
                <label className="companion-field">
                  <span>希望她怎么称呼你</span>
                  <input
                    type="text"
                    value={userCallName}
                    onChange={(e) => setUserCallName(e.target.value)}
                    placeholder="你"
                  />
                </label>
                <label className="companion-field">
                  <span>虚拟形象模式</span>
                  <select
                    value={avatarKind}
                    onChange={(e) => {
                      const next = e.target.value;
                      setAvatarKind(next);
                      onPreviewAvatarPath?.(next, avatarModelPath);
                    }}
                  >
                    <option value="2d">内置 2D 动态立绘（推荐，开箱即用）</option>
                    <option value="custom_2d">自定义 2D 图片或差分目录</option>
                    <option value="live2d">Live2D 模型（.model3.json）</option>
                    <option value="none">仅文字头像</option>
                  </select>
                </label>
                {(avatarKind === 'custom_2d' || avatarKind === 'live2d') && (
                  <div className="companion-field">
                    <span>
                      {avatarKind === 'live2d'
                        ? 'Live2D 模型路径（.model3.json）'
                        : '图片或表情差分目录路径'}
                    </span>
                    <input
                      type="text"
                      value={avatarModelPath}
                      onChange={(e) => {
                        setAvatarModelPath(e.target.value);
                        onPreviewAvatarPath?.(avatarKind, e.target.value);
                      }}
                      placeholder={
                        avatarKind === 'live2d'
                          ? '/path/to/model.model3.json'
                          : '/path/to/avatar.png 或差分目录'
                      }
                    />
                    {onPickAvatarAsset && (
                      <div className="companion-picker-row">
                        {avatarKind === 'custom_2d' ? (
                          <>
                            <button
                              type="button"
                              className="btn btn-xs btn-secondary"
                              disabled={pickingAvatar}
                              onClick={() => void handlePickAvatar('image')}
                            >
                              <FolderOpen size={12} />
                              <span>{pickingAvatar ? '选择中…' : '选择单张图片'}</span>
                            </button>
                            <button
                              type="button"
                              className="btn btn-xs btn-ghost"
                              disabled={pickingAvatar}
                              onClick={() => void handlePickAvatar('custom_2d_dir')}
                            >
                              <span>选择差分目录</span>
                            </button>
                          </>
                        ) : (
                          <button
                            type="button"
                            className="btn btn-xs btn-secondary"
                            disabled={pickingAvatar}
                            onClick={() => void handlePickAvatar('live2d')}
                          >
                            <FolderOpen size={12} />
                            <span>{pickingAvatar ? '选择中…' : '选择 .model3.json'}</span>
                          </button>
                        )}
                      </div>
                    )}
                  </div>
                )}
              </div>
            </div>
          )}

          {step === 2 && (
            <div className="onboarding-section-stack">
              <div className="onboarding-archetype-grid">
                {COMPANION_ARCHETYPES.map((arch) => {
                  const selected = selectedArchId === arch.id;
                  return (
                    <button
                      key={arch.id}
                      type="button"
                      className={`onboarding-archetype-card ${selected ? 'selected' : ''}`}
                      onClick={() => selectArchetype(arch)}
                    >
                      <div className="onboarding-archetype-head">
                        <span className="onboarding-archetype-title">{arch.title}</span>
                        {selected && <Check size={14} className="text-amber" />}
                      </div>
                      <span className="onboarding-archetype-sub">{arch.subtitle}</span>
                    </button>
                  );
                })}
              </div>

              <button
                type="button"
                className="btn btn-xs btn-ghost onboarding-expand-btn"
                onClick={() => setShowAdvancedSoul((v) => !v)}
              >
                {showAdvancedSoul ? <ChevronUp size={13} /> : <ChevronDown size={13} />}
                <span>{showAdvancedSoul ? '收起细节设定' : '展开微调灵魂与三观（可选）'}</span>
              </button>

              {showAdvancedSoul && (
                <div className="onboarding-advanced-soul">
                  <label className="companion-field">
                    <span>相处基调</span>
                    <input
                      type="text"
                      value={relationshipStyle}
                      onChange={(e) => setRelationshipStyle(e.target.value)}
                    />
                  </label>
                  <label className="companion-field">
                    <span>灵魂与口吻（soul.md）</span>
                    <textarea
                      rows={4}
                      value={soulMd}
                      onChange={(e) => setSoulMd(e.target.value)}
                    />
                  </label>
                  <label className="companion-field">
                    <span>三观与视角（worldview.md）</span>
                    <textarea
                      rows={4}
                      value={worldviewMd}
                      onChange={(e) => setWorldviewMd(e.target.value)}
                    />
                  </label>
                </div>
              )}
            </div>
          )}

          {step === 3 && (
            <div className="onboarding-section-stack">
              <label className="companion-check">
                <input
                  type="checkbox"
                  checked={lifeLoopEnabled}
                  onChange={(e) => setLifeLoopEnabled(e.target.checked)}
                />
                <span>启用后台生活节律循环（自主沉淀状态、研读资料与写日记）</span>
              </label>
              <label className="companion-check">
                <input
                  type="checkbox"
                  checked={proactiveEnabled}
                  onChange={(e) => setProactiveEnabled(e.target.checked)}
                />
                <span>允许在安静时段外偶尔主动问候</span>
              </label>
              <div className="companion-grid-2">
                <label className="companion-field">
                  <span>安静时段开始（时）</span>
                  <input
                    type="number"
                    min={0}
                    max={23}
                    value={quietHoursStart}
                    onChange={(e) => setQuietHoursStart(Number(e.target.value))}
                  />
                </label>
                <label className="companion-field">
                  <span>安静时段结束（时）</span>
                  <input
                    type="number"
                    min={0}
                    max={23}
                    value={quietHoursEnd}
                    onChange={(e) => setQuietHoursEnd(Number(e.target.value))}
                  />
                </label>
              </div>
              <label className="companion-field">
                <span>语音朗读（TTS）</span>
                <select
                  value={voiceProvider}
                  onChange={(e) => setVoiceProvider(e.target.value)}
                >
                  <option value="browser">浏览器 / 系统语音</option>
                  <option value="openai">OpenAI 兼容接口</option>
                  <option value="off">关闭</option>
                </select>
              </label>
              <label className="companion-field">
                <span>一句话关系边界（可选）</span>
                <input
                  type="text"
                  value={boundariesNote}
                  onChange={(e) => setBoundariesNote(e.target.value)}
                  placeholder="例如：不要替我做决定，深夜少说教"
                />
              </label>
            </div>
          )}

          {step === 4 && (
            <div className="onboarding-section-stack">
              <label className="companion-field">
                <span>简单介绍一下你自己（可选，存入 user_profile.md）</span>
                <textarea
                  rows={3}
                  value={profileDraft}
                  onChange={(e) => setProfileDraft(e.target.value)}
                  placeholder="例如：作息偏晚、喜欢喝乌龙茶、最近在学摄影和写作…"
                />
              </label>
              <div className="companion-field">
                <span>选择一句开场白，开始第一次对话</span>
                <div className="onboarding-starter-chips">
                  {activeArchetype.starterPrompts.map((p) => (
                    <button
                      key={p}
                      type="button"
                      className={`onboarding-starter-chip ${starterPrompt === p ? 'active' : ''}`}
                      onClick={() => setStarterPrompt(p)}
                    >
                      {p}
                    </button>
                  ))}
                </div>
                <input
                  type="text"
                  value={starterPrompt}
                  onChange={(e) => setStarterPrompt(e.target.value)}
                  placeholder="也可以自己写一句想说的话…"
                />
              </div>
            </div>
          )}

          <footer className="companion-onboarding-footer">
            <button
              type="button"
              className="btn btn-sm btn-ghost"
              disabled={step === 1 || busy}
              onClick={() => setStep((s) => Math.max(1, s - 1))}
            >
              <ArrowLeft size={14} />
              <span>上一步</span>
            </button>

            <div className="onboarding-footer-right">
              {step < 4 ? (
                <button
                  type="button"
                  className="btn btn-sm btn-primary"
                  onClick={() => setStep((s) => Math.min(4, s + 1))}
                >
                  <span>下一步</span>
                  <ArrowRight size={14} />
                </button>
              ) : (
                <>
                  <button
                    type="button"
                    className="btn btn-sm btn-secondary"
                    disabled={busy}
                    onClick={() => void handleFinish(false)}
                  >
                    仅保存设定
                  </button>
                  <button
                    type="button"
                    className="btn btn-sm btn-primary"
                    disabled={busy}
                    onClick={() => void handleFinish(true)}
                  >
                    {busy ? <Loader2 size={14} className="spin" /> : <Sparkles size={14} />}
                    <span>开始陪伴</span>
                  </button>
                </>
              )}
            </div>
          </footer>
        </div>
      </main>
    </div>
  );
}
