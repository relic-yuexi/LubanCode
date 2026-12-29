import React, { useEffect, useRef, useState } from 'react';
import {
  ArrowUp,
  BookOpen,
  CalendarHeart,
  Code2,
  Compass,
  Heart,
  ImagePlus,
  Loader2,
  Moon,
  PanelRightClose,
  PanelRightOpen,
  Pin,
  Plus,
  RefreshCw,
  Send,
  Sparkles,
  Square,
  Sun,
  Trash2,
  X,
} from 'lucide-react';
import type {
  CompanionDiarySummary,
  CompanionDrawerTab,
  CompanionEpisode,
  CompanionMilestone,
  CompanionSnapshot,
  CompanionStudyDetail,
  CompanionStudyDoc,
  CompanionTimelineEvent,
  ConfigStatus,
  DaemonStatus,
  DraftImageAttachment,
  ThemeMode,
  ThreadRuntimeData,
} from '../types';
import { extractClipboardImageFiles } from '../lib/images';
import {
  formatBackgroundModelBadge,
  formatQuietHours,
  memoryKindLabel,
  moodMeta,
  studyProgressPercent,
  studyStatusLabel,
  timelineKindLabel,
} from '../lib/companion';
import { formatRelativeTime } from '../lib/state';
import { MarkdownView } from './MarkdownView';

interface CompanionViewProps {
  theme: ThemeMode;
  daemonStatus: DaemonStatus;
  configStatus: ConfigStatus | null;
  snapshot: CompanionSnapshot | null;
  threadData?: ThreadRuntimeData;
  episodes: CompanionEpisode[];
  milestones: CompanionMilestone[];
  userProfileMd: string;
  diaries: CompanionDiarySummary[];
  selectedDiary: { date: string; content: string } | null;
  studyDocs: CompanionStudyDoc[];
  selectedStudy: CompanionStudyDetail | null;
  timeline: CompanionTimelineEvent[];
  drawerOpen: boolean;
  drawerTab: CompanionDrawerTab;
  draft: string;
  draftImages: DraftImageAttachment[];
  proactiveBanner: { message: string; mood: string; timestampMs: number } | null;
  busyAction: string | null;
  onSwitchToDev: () => void;
  onToggleTheme: () => void;
  onToggleDrawer: () => void;
  onDrawerTabChange: (tab: CompanionDrawerTab) => void;
  onDraftChange: (value: string) => void;
  onAddImages: (files: File[]) => void;
  onRemoveImage: (imageId: string) => void;
  onSend: () => void;
  onInterrupt: () => void;
  onDismissProactive: () => void;
  onReplyProactive: (message: string) => void;
  onOpenConnectionModal: () => void;
  onUpdatePersona: (patch: Record<string, unknown>) => Promise<void>;
  onSearchMemories: (query: string) => Promise<void>;
  onUpsertMemory: (payload: {
    id?: string;
    kind: string;
    summary: string;
    pinned?: boolean;
    importance?: number;
  }) => Promise<void>;
  onDeleteMemory: (id: string) => Promise<void>;
  onUpdateProfile: (markdown: string) => Promise<void>;
  onUpsertMilestone: (payload: { title: string; date: string; note: string }) => Promise<void>;
  onDeleteMilestone: (id: string) => Promise<void>;
  onReadDiary: (date: string) => Promise<void>;
  onGenerateDiary: () => Promise<void>;
  onAddStudy: (payload: {
    sourceKind: 'text' | 'url' | 'file' | 'directory';
    title?: string;
    text?: string;
    url?: string;
    path?: string;
  }) => Promise<void>;
  onReadStudy: (docId: string) => Promise<void>;
  onStepStudy: (docId: string) => Promise<void>;
  onRemoveStudy: (docId: string) => Promise<void>;
  onLifeTick: () => Promise<void>;
  onPickStudyFile?: () => Promise<string | null>;
  onPickStudyDir?: () => Promise<string | null>;
}

export function CompanionView(props: CompanionViewProps) {
  const {
    theme,
    daemonStatus,
    configStatus,
    snapshot,
    threadData,
    episodes,
    milestones,
    userProfileMd,
    diaries,
    selectedDiary,
    studyDocs,
    selectedStudy,
    timeline,
    drawerOpen,
    drawerTab,
    draft,
    draftImages,
    proactiveBanner,
    busyAction,
  } = props;

  const streamEndRef = useRef<HTMLDivElement | null>(null);
  const textareaRef = useRef<HTMLTextAreaElement | null>(null);
  const fileInputRef = useRef<HTMLInputElement | null>(null);
  const [dragOver, setDragOver] = useState(false);
  const [lightboxImage, setLightboxImage] = useState<DraftImageAttachment | null>(null);

  // Soul / Persona form state
  const [name, setName] = useState('');
  const [userCallName, setUserCallName] = useState('');
  const [relationshipStyle, setRelationshipStyle] = useState('');
  const [soulMd, setSoulMd] = useState('');
  const [worldviewMd, setWorldviewMd] = useState('');
  const [lifeLoopEnabled, setLifeLoopEnabled] = useState(true);
  const [lifeTickMinutes, setLifeTickMinutes] = useState(30);
  const [quietHoursStart, setQuietHoursStart] = useState(23);
  const [quietHoursEnd, setQuietHoursEnd] = useState(8);
  const [proactiveEnabled, setProactiveEnabled] = useState(true);
  const [proactiveCooldownMinutes, setProactiveCooldownMinutes] = useState(180);
  const [proactiveDailyLimit, setProactiveDailyLimit] = useState(3);
  const [dailyBgLimit, setDailyBgLimit] = useState(20);
  const [bgEnabled, setBgEnabled] = useState(false);
  const [bgProvider, setBgProvider] = useState('');
  const [bgModel, setBgModel] = useState('');

  // Memory / Profile / Milestone form state
  const [memoryQuery, setMemoryQuery] = useState('');
  const [newMemKind, setNewMemKind] = useState('episode');
  const [newMemSummary, setNewMemSummary] = useState('');
  const [profileDraft, setProfileDraft] = useState('');
  const [msTitle, setMsTitle] = useState('');
  const [msDate, setMsDate] = useState('');
  const [msNote, setMsNote] = useState('');

  // Study form state
  const [studyMode, setStudyMode] = useState<'text' | 'url' | 'file' | 'directory'>('text');
  const [studyTitle, setStudyTitle] = useState('');
  const [studyText, setStudyText] = useState('');
  const [studyUrl, setStudyUrl] = useState('');
  const [studyPath, setStudyPath] = useState('');
  const [noteTab, setNoteTab] = useState<'facts' | 'reflections' | 'summary'>('reflections');

  useEffect(() => {
    if (!snapshot) return;
    const p = snapshot.persona;
    setName(p.name);
    setUserCallName(p.userCallName);
    setRelationshipStyle(p.relationshipStyle);
    setSoulMd(snapshot.soulMd);
    setWorldviewMd(snapshot.worldviewMd);
    setLifeLoopEnabled(p.lifeLoopEnabled);
    setLifeTickMinutes(p.lifeTickMinutes);
    setQuietHoursStart(p.quietHoursStart);
    setQuietHoursEnd(p.quietHoursEnd);
    setProactiveEnabled(p.proactiveEnabled);
    setProactiveCooldownMinutes(p.proactiveCooldownMinutes);
    setProactiveDailyLimit(p.proactiveDailyLimit);
    setDailyBgLimit(p.dailyBackgroundCallLimit);
    setBgEnabled(Boolean(p.backgroundModel?.enabled));
    setBgProvider(p.backgroundModel?.provider || '');
    setBgModel(p.backgroundModel?.model || '');
  }, [snapshot?.persona.revision, snapshot?.persona.updatedAtMs, snapshot]);

  useEffect(() => {
    setProfileDraft(userProfileMd);
  }, [userProfileMd]);

  const items = threadData?.items || [];
  const isRunning = Boolean(threadData?.running);
  const canSend =
    daemonStatus.connected && (draft.trim().length > 0 || draftImages.length > 0);

  useEffect(() => {
    streamEndRef.current?.scrollIntoView({ behavior: 'smooth', block: 'end' });
  }, [items.length, isRunning]);

  useEffect(() => {
    if (!textareaRef.current) return;
    textareaRef.current.style.height = 'auto';
    const next = Math.min(180, Math.max(40, textareaRef.current.scrollHeight));
    textareaRef.current.style.height = `${next}px`;
  }, [draft]);

  useEffect(() => {
    if (!lightboxImage) return;
    const onKey = (e: KeyboardEvent) => {
      if (e.key === 'Escape') setLightboxImage(null);
    };
    window.addEventListener('keydown', onKey);
    return () => window.removeEventListener('keydown', onKey);
  }, [lightboxImage]);

  const companionName = snapshot?.persona.name || '林汐';
  const avatarChar = companionName.slice(0, 1) || '汐';
  const mood = moodMeta(snapshot?.lifeState.mood);
  const bgBadge = formatBackgroundModelBadge(snapshot?.persona.backgroundModel);
  const availableProviders = configStatus?.availableProviders || [];

  const handleKeyDown = (e: React.KeyboardEvent<HTMLTextAreaElement>) => {
    if (e.nativeEvent.isComposing || e.keyCode === 229) return;
    if (e.key === 'Enter' && !e.shiftKey) {
      e.preventDefault();
      if (canSend && !isRunning) props.onSend();
    }
  };

  const handlePaste = (e: React.ClipboardEvent<HTMLElement>) => {
    const files = extractClipboardImageFiles(e.clipboardData);
    if (files.length === 0) return;
    if (!e.clipboardData?.getData('text/plain')) {
      e.preventDefault();
    }
    props.onAddImages(files);
  };

  const handleDrop = (e: React.DragEvent<HTMLDivElement>) => {
    setDragOver(false);
    const files = Array.from(e.dataTransfer?.files || []).filter((f) =>
      f.type.startsWith('image/'),
    );
    if (files.length === 0) return;
    e.preventDefault();
    props.onAddImages(files);
  };

  const handleSaveSoul = async (e: React.FormEvent) => {
    e.preventDefault();
    await props.onUpdatePersona({
      name: name.trim() || '林汐',
      userCallName: userCallName.trim() || '你',
      relationshipStyle: relationshipStyle.trim(),
      soulMd,
      worldviewMd,
      lifeLoopEnabled,
      lifeTickMinutes: Number(lifeTickMinutes) || 30,
      quietHoursStart: Number(quietHoursStart),
      quietHoursEnd: Number(quietHoursEnd),
      proactiveEnabled,
      proactiveCooldownMinutes: Number(proactiveCooldownMinutes) || 180,
      proactiveDailyLimit: Number(proactiveDailyLimit),
      dailyBackgroundCallLimit: Number(dailyBgLimit) || 20,
      backgroundModel: {
        enabled: bgEnabled,
        provider: bgProvider.trim(),
        model: bgModel.trim(),
      },
    });
  };

  const handleSubmitStudy = async (e: React.FormEvent) => {
    e.preventDefault();
    await props.onAddStudy({
      sourceKind: studyMode,
      title: studyTitle.trim() || undefined,
      ...(studyMode === 'text' ? { text: studyText } : {}),
      ...(studyMode === 'url' ? { url: studyUrl.trim() } : {}),
      ...(studyMode === 'file' || studyMode === 'directory' ? { path: studyPath.trim() } : {}),
    });
    setStudyTitle('');
    setStudyText('');
    setStudyUrl('');
    setStudyPath('');
  };

  const handlePickFile = async () => {
    const picked = await props.onPickStudyFile?.();
    if (picked) {
      setStudyMode('file');
      setStudyPath(picked);
    }
  };

  const handlePickDir = async () => {
    const picked = await props.onPickStudyDir?.();
    if (picked) {
      setStudyMode('directory');
      setStudyPath(picked);
    }
  };

  return (
    <div className={`companion-shell ${drawerOpen ? '' : 'drawer-collapsed'}`}>
      <main className="companion-main">
        <header className="companion-header">
          <div className="companion-header-left">
            <div className="mode-switch" role="group" aria-label="工作模式切换">
              <button
                type="button"
                className="mode-switch-btn"
                onClick={props.onSwitchToDev}
              >
                <Code2 size={13} />
                <span>开发</span>
              </button>
              <button
                type="button"
                className="mode-switch-btn active"
                aria-current="page"
              >
                <Heart size={13} />
                <span>伴侣</span>
              </button>
            </div>

            <div className="companion-identity">
              <div className={`companion-avatar ${mood.toneClass}`} aria-hidden="true">
                {avatarChar}
              </div>
              <div className="companion-id-text">
                <div className="companion-name-row">
                  <span className="companion-name">{companionName}</span>
                  <span className={`companion-mood-pill ${mood.toneClass}`}>{mood.label}</span>
                </div>
                <span className="companion-activity">
                  {snapshot?.lifeState.currentActivity || '安静地陪在你身边'}
                </span>
              </div>
            </div>
          </div>

          <div className="companion-header-right">
            <button
              type="button"
              className="btn btn-xs btn-ghost"
              onClick={() => void props.onLifeTick()}
              disabled={!daemonStatus.connected || busyAction === 'life_tick'}
              title="推进一次生活节律（更新状态、研读一章或写日记）"
            >
              {busyAction === 'life_tick' ? (
                <Loader2 size={12} className="spin" />
              ) : (
                <RefreshCw size={12} />
              )}
              <span>推进生活</span>
            </button>
            <button
              type="button"
              className="icon-btn"
              onClick={props.onToggleTheme}
              title={theme === 'dark' ? '切换浅色主题' : '切换深色主题'}
              aria-label="切换主题"
            >
              {theme === 'dark' ? <Sun size={15} /> : <Moon size={15} />}
            </button>
            <button
              type="button"
              className="icon-btn"
              onClick={props.onToggleDrawer}
              title={drawerOpen ? '收起档案与成长面板' : '展开档案与成长面板'}
              aria-label="切换档案面板"
            >
              {drawerOpen ? <PanelRightClose size={16} /> : <PanelRightOpen size={16} />}
            </button>
          </div>
        </header>

        {!daemonStatus.connected && (
          <div className="companion-banner companion-banner-warn">
            <span>本地服务尚未连接，伴侣档案与对话暂时不可用。</span>
            <button
              type="button"
              className="btn btn-xs btn-primary"
              onClick={props.onOpenConnectionModal}
            >
              连接设置
            </button>
          </div>
        )}

        {proactiveBanner && (
          <div className="companion-banner companion-banner-proactive">
            <div className="companion-banner-copy">
              <Sparkles size={14} className="text-amber" />
              <span>
                <strong>{companionName}：</strong>
                {proactiveBanner.message}
              </span>
            </div>
            <div className="companion-banner-actions">
              <button
                type="button"
                className="btn btn-xs btn-primary"
                onClick={() => props.onReplyProactive(proactiveBanner.message)}
              >
                回复她
              </button>
              <button
                type="button"
                className="icon-btn"
                onClick={props.onDismissProactive}
                aria-label="关闭问候提示"
              >
                <X size={13} />
              </button>
            </div>
          </div>
        )}

        <div className="companion-stream">
          {items.length === 0 ? (
            <div className="companion-empty">
              <div className={`companion-empty-avatar ${mood.toneClass}`} aria-hidden="true">
                {avatarChar}
              </div>
              <h2 className="companion-empty-title">和 {companionName} 聊聊</h2>
              <p className="companion-empty-sub">
                {snapshot?.lifeState.innerThought ||
                  '这是一个安静的专属空间。她会记住你的偏好、读你放进书架的资料，也会拥有自己的日常节律。'}
              </p>
              <div className="companion-stat-strip">
                <span>记忆 {episodes.length}</span>
                <span>里程碑 {milestones.length}</span>
                <span>书架 {studyDocs.length}</span>
                <span>日记 {diaries.length}</span>
              </div>
            </div>
          ) : (
            <div className="companion-messages">
              {items
                .filter((it) => it.kind === 'user' || it.kind === 'assistant' || it.kind === 'notice')
                .map((it) => {
                  if (it.kind === 'notice') {
                    return (
                      <div key={it.id} className="companion-notice">
                        {it.text}
                      </div>
                    );
                  }
                  const isUser = it.kind === 'user';
                  return (
                    <div
                      key={it.id}
                      className={`companion-msg ${isUser ? 'companion-msg-user' : 'companion-msg-assistant'}`}
                    >
                      {!isUser && (
                        <div className={`companion-msg-avatar ${mood.toneClass}`} aria-hidden="true">
                          {avatarChar}
                        </div>
                      )}
                      <div className={`companion-bubble ${isUser ? 'user' : 'assistant'}`}>
                        {it.images && it.images.length > 0 && (
                          <div className="user-image-grid">
                            {it.images.map((img) => (
                              <button
                                key={img.id}
                                type="button"
                                className="user-image-btn"
                                onClick={() => setLightboxImage(img)}
                                title="点击查看大图"
                              >
                                <img
                                  src={img.previewUrl}
                                  alt={img.filename || '图片附件'}
                                  className="user-image-thumb"
                                />
                              </button>
                            ))}
                          </div>
                        )}
                        {it.text &&
                          (isUser ? (
                            <p className="companion-user-text">{it.text}</p>
                          ) : (
                            <MarkdownView content={it.text} />
                          ))}
                      </div>
                    </div>
                  );
                })}
              {isRunning && (
                <div className="companion-typing">
                  <Loader2 size={13} className="spin" />
                  <span>{companionName} 正在想怎么回复你…</span>
                </div>
              )}
              <div ref={streamEndRef} />
            </div>
          )}
        </div>

        <footer className="companion-composer-wrap">
          <div
            className={`composer-box ${dragOver ? 'composer-box-dragover' : ''}`}
            onPaste={handlePaste}
            onDragOver={(e) => {
              if (e.dataTransfer?.types?.includes('Files')) {
                e.preventDefault();
                if (!dragOver) setDragOver(true);
              }
            }}
            onDragLeave={(e) => {
              if (!e.currentTarget.contains(e.relatedTarget as Node | null)) {
                setDragOver(false);
              }
            }}
            onDrop={handleDrop}
          >
            {draftImages.length > 0 && (
              <div className="composer-attachments" aria-label="已附加图片">
                {draftImages.map((img) => (
                  <div key={img.id} className="composer-thumb">
                    <img
                      src={img.previewUrl}
                      alt={img.filename || '粘贴的图片'}
                      className="composer-thumb-img"
                    />
                    <button
                      type="button"
                      className="composer-thumb-remove"
                      onClick={() => props.onRemoveImage(img.id)}
                      title="移除图片"
                      aria-label="移除图片"
                    >
                      <X size={11} />
                    </button>
                  </div>
                ))}
              </div>
            )}
            <textarea
              ref={textareaRef}
              className="composer-input"
              rows={1}
              value={draft}
              onChange={(e) => props.onDraftChange(e.target.value)}
              onKeyDown={handleKeyDown}
              placeholder={`和 ${companionName} 说点什么…（支持粘贴或拖拽图片）`}
            />
            <div className="composer-bottom-row">
              <div className="composer-meta-left">
                <input
                  ref={fileInputRef}
                  className="composer-file-input"
                  type="file"
                  accept="image/png,image/jpeg,image/webp,image/gif"
                  multiple
                  onChange={(e) => {
                    const files = Array.from(e.target.files || []).filter((f) =>
                      f.type.startsWith('image/'),
                    );
                    if (files.length > 0) props.onAddImages(files);
                    e.target.value = '';
                  }}
                />
                <button
                  type="button"
                  className="composer-attach-btn"
                  onClick={() => fileInputRef.current?.click()}
                  title="上传图片"
                  aria-label="上传图片"
                >
                  <ImagePlus size={16} />
                </button>
                <span className="companion-meta-hint">
                  后台模型：{bgBadge}
                </span>
              </div>
              <div className="composer-meta-right">
                {isRunning ? (
                  <button
                    type="button"
                    className="composer-stop-btn"
                    onClick={props.onInterrupt}
                    title="停止回复"
                    aria-label="停止回复"
                  >
                    <Square size={12} />
                  </button>
                ) : (
                  <button
                    type="button"
                    className="composer-send-btn"
                    onClick={props.onSend}
                    disabled={!canSend}
                    title="发送"
                    aria-label="发送"
                  >
                    <ArrowUp size={15} />
                  </button>
                )}
              </div>
            </div>
          </div>
        </footer>
      </main>

      {drawerOpen && (
        <aside className="companion-drawer" aria-label="伴侣档案与成长">
          <div className="companion-drawer-tabs" role="tablist">
            <button
              type="button"
              role="tab"
              aria-selected={drawerTab === 'soul'}
              className={`companion-tab ${drawerTab === 'soul' ? 'active' : ''}`}
              onClick={() => props.onDrawerTabChange('soul')}
            >
              <Sparkles size={13} />
              <span>灵魂</span>
            </button>
            <button
              type="button"
              role="tab"
              aria-selected={drawerTab === 'memory'}
              className={`companion-tab ${drawerTab === 'memory' ? 'active' : ''}`}
              onClick={() => props.onDrawerTabChange('memory')}
            >
              <CalendarHeart size={13} />
              <span>回忆</span>
            </button>
            <button
              type="button"
              role="tab"
              aria-selected={drawerTab === 'study'}
              className={`companion-tab ${drawerTab === 'study' ? 'active' : ''}`}
              onClick={() => props.onDrawerTabChange('study')}
            >
              <BookOpen size={13} />
              <span>书架</span>
            </button>
            <button
              type="button"
              role="tab"
              aria-selected={drawerTab === 'life'}
              className={`companion-tab ${drawerTab === 'life' ? 'active' : ''}`}
              onClick={() => props.onDrawerTabChange('life')}
            >
              <Compass size={13} />
              <span>生活</span>
            </button>
          </div>

          <div className="companion-drawer-body">
            {drawerTab === 'soul' && (
              <form className="companion-form" onSubmit={(e) => void handleSaveSoul(e)}>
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
                  <span>对你的称呼</span>
                  <input
                    type="text"
                    value={userCallName}
                    onChange={(e) => setUserCallName(e.target.value)}
                    placeholder="你"
                  />
                </label>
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
                    rows={5}
                    value={soulMd}
                    onChange={(e) => setSoulMd(e.target.value)}
                  />
                </label>
                <label className="companion-field">
                  <span>三观与视角（worldview.md）</span>
                  <textarea
                    rows={5}
                    value={worldviewMd}
                    onChange={(e) => setWorldviewMd(e.target.value)}
                  />
                </label>

                <div className="companion-divider" />
                <div className="companion-section-title">生活节律与问候</div>
                <label className="companion-check">
                  <input
                    type="checkbox"
                    checked={lifeLoopEnabled}
                    onChange={(e) => setLifeLoopEnabled(e.target.checked)}
                  />
                  <span>启用后台生活节律循环</span>
                </label>
                <div className="companion-grid-2">
                  <label className="companion-field">
                    <span>节奏间隔（分钟）</span>
                    <input
                      type="number"
                      min={5}
                      max={240}
                      value={lifeTickMinutes}
                      onChange={(e) => setLifeTickMinutes(Number(e.target.value))}
                    />
                  </label>
                  <label className="companion-field">
                    <span>每日后台上限</span>
                    <input
                      type="number"
                      min={1}
                      max={200}
                      value={dailyBgLimit}
                      onChange={(e) => setDailyBgLimit(Number(e.target.value))}
                    />
                  </label>
                </div>
                <div className="companion-grid-2">
                  <label className="companion-field">
                    <span>安静开始（时）</span>
                    <input
                      type="number"
                      min={0}
                      max={23}
                      value={quietHoursStart}
                      onChange={(e) => setQuietHoursStart(Number(e.target.value))}
                    />
                  </label>
                  <label className="companion-field">
                    <span>安静结束（时）</span>
                    <input
                      type="number"
                      min={0}
                      max={23}
                      value={quietHoursEnd}
                      onChange={(e) => setQuietHoursEnd(Number(e.target.value))}
                    />
                  </label>
                </div>
                <label className="companion-check">
                  <input
                    type="checkbox"
                    checked={proactiveEnabled}
                    onChange={(e) => setProactiveEnabled(e.target.checked)}
                  />
                  <span>允许安静时段外主动问候</span>
                </label>
                <div className="companion-grid-2">
                  <label className="companion-field">
                    <span>问候冷却（分钟）</span>
                    <input
                      type="number"
                      min={15}
                      max={1440}
                      value={proactiveCooldownMinutes}
                      onChange={(e) => setProactiveCooldownMinutes(Number(e.target.value))}
                    />
                  </label>
                  <label className="companion-field">
                    <span>每日问候上限</span>
                    <input
                      type="number"
                      min={0}
                      max={20}
                      value={proactiveDailyLimit}
                      onChange={(e) => setProactiveDailyLimit(Number(e.target.value))}
                    />
                  </label>
                </div>

                <div className="companion-divider" />
                <div className="companion-section-title">独立后台轻量模型（可选）</div>
                <label className="companion-check">
                  <input
                    type="checkbox"
                    checked={bgEnabled}
                    onChange={(e) => setBgEnabled(e.target.checked)}
                  />
                  <span>记忆蒸馏 / 研读 / 日记单独指定模型</span>
                </label>
                {bgEnabled && (
                  <>
                    <label className="companion-field">
                      <span>Provider（留空跟随主 Provider）</span>
                      <select
                        value={bgProvider}
                        onChange={(e) => setBgProvider(e.target.value)}
                      >
                        <option value="">跟随主 Provider</option>
                        {availableProviders.map((prov) => (
                          <option key={prov.name} value={prov.name}>
                            {prov.name} ({prov.wire})
                          </option>
                        ))}
                      </select>
                    </label>
                    <label className="companion-field">
                      <span>模型名（留空使用该 Provider 默认）</span>
                      <input
                        type="text"
                        value={bgModel}
                        onChange={(e) => setBgModel(e.target.value)}
                        placeholder="例如：gpt-4o-mini / qwen-plus"
                      />
                    </label>
                  </>
                )}

                <button
                  type="submit"
                  className="btn btn-sm btn-primary"
                  disabled={!daemonStatus.connected || busyAction === 'save_soul'}
                >
                  {busyAction === 'save_soul' ? '保存中…' : '保存灵魂与设置'}
                </button>

                <div className="companion-phase3-note">
                  形象与语音（2D / Live2D、桌宠悬浮窗、TTS）字段已预留，将在后续阶段接入。
                </div>
              </form>
            )}

            {drawerTab === 'memory' && (
              <div className="companion-stack">
                <section className="companion-card">
                  <div className="companion-card-head">
                    <span>关于你（user_profile.md）</span>
                    <button
                      type="button"
                      className="btn btn-xs btn-ghost"
                      onClick={() => void props.onUpdateProfile(profileDraft)}
                      disabled={busyAction === 'save_profile'}
                    >
                      保存
                    </button>
                  </div>
                  <textarea
                    className="companion-textarea-sm"
                    rows={4}
                    value={profileDraft}
                    onChange={(e) => setProfileDraft(e.target.value)}
                  />
                </section>

                <section className="companion-card">
                  <div className="companion-card-head">
                    <span>情景记忆（{episodes.length}）</span>
                  </div>
                  <div className="companion-inline-row">
                    <input
                      type="text"
                      className="companion-input-sm"
                      placeholder="搜索记忆…"
                      value={memoryQuery}
                      onChange={(e) => setMemoryQuery(e.target.value)}
                      onKeyDown={(e) => {
                        if (e.key === 'Enter') void props.onSearchMemories(memoryQuery);
                      }}
                    />
                    <button
                      type="button"
                      className="btn btn-xs btn-ghost"
                      onClick={() => void props.onSearchMemories(memoryQuery)}
                    >
                      查
                    </button>
                  </div>
                  <div className="companion-inline-row">
                    <select
                      className="companion-select-sm"
                      value={newMemKind}
                      onChange={(e) => setNewMemKind(e.target.value)}
                    >
                      <option value="episode">回忆</option>
                      <option value="preference">偏好</option>
                      <option value="promise">约定</option>
                      <option value="reflection">感悟</option>
                    </select>
                    <input
                      type="text"
                      className="companion-input-sm"
                      placeholder="添加一条值得记住的事…"
                      value={newMemSummary}
                      onChange={(e) => setNewMemSummary(e.target.value)}
                    />
                    <button
                      type="button"
                      className="btn btn-xs btn-primary"
                      onClick={() => {
                        if (!newMemSummary.trim()) return;
                        void props
                          .onUpsertMemory({ kind: newMemKind, summary: newMemSummary.trim() })
                          .then(() => setNewMemSummary(''));
                      }}
                    >
                      <Plus size={12} />
                    </button>
                  </div>
                  <div className="companion-list">
                    {episodes.length === 0 ? (
                      <div className="companion-muted-empty">还没有沉淀记忆，多聊聊就会慢慢记下来。</div>
                    ) : (
                      episodes.map((ep) => (
                        <div key={ep.id} className="companion-list-item">
                          <div className="companion-list-main">
                            <span className="companion-tag">{memoryKindLabel(ep.kind)}</span>
                            <span className="companion-list-text">{ep.summary}</span>
                          </div>
                          <div className="companion-list-actions">
                            <button
                              type="button"
                              className={`icon-btn ${ep.pinned ? 'text-amber' : ''}`}
                              onClick={() =>
                                void props.onUpsertMemory({
                                  id: ep.id,
                                  kind: ep.kind,
                                  summary: ep.summary,
                                  importance: ep.importance,
                                  pinned: !ep.pinned,
                                })
                              }
                              title={ep.pinned ? '取消置顶' : '置顶记忆'}
                              aria-label={ep.pinned ? '取消置顶' : '置顶记忆'}
                            >
                              <Pin size={12} />
                            </button>
                            <button
                              type="button"
                              className="icon-btn"
                              onClick={() => void props.onDeleteMemory(ep.id)}
                              title="删除记忆"
                              aria-label="删除记忆"
                            >
                              <Trash2 size={12} />
                            </button>
                          </div>
                        </div>
                      ))
                    )}
                  </div>
                </section>

                <section className="companion-card">
                  <div className="companion-card-head">
                    <span>里程碑（{milestones.length}）</span>
                  </div>
                  <div className="companion-inline-row">
                    <input
                      type="text"
                      className="companion-input-sm"
                      placeholder="标题"
                      value={msTitle}
                      onChange={(e) => setMsTitle(e.target.value)}
                    />
                    <input
                      type="date"
                      className="companion-input-sm companion-date-input"
                      value={msDate}
                      onChange={(e) => setMsDate(e.target.value)}
                    />
                  </div>
                  <div className="companion-inline-row">
                    <input
                      type="text"
                      className="companion-input-sm"
                      placeholder="简短备注（可选）"
                      value={msNote}
                      onChange={(e) => setMsNote(e.target.value)}
                    />
                    <button
                      type="button"
                      className="btn btn-xs btn-primary"
                      onClick={() => {
                        if (!msTitle.trim()) return;
                        void props
                          .onUpsertMilestone({
                            title: msTitle.trim(),
                            date: msDate,
                            note: msNote.trim(),
                          })
                          .then(() => {
                            setMsTitle('');
                            setMsNote('');
                          });
                      }}
                    >
                      记录
                    </button>
                  </div>
                  <div className="companion-list">
                    {milestones.map((m) => (
                      <div key={m.id} className="companion-list-item">
                        <div className="companion-list-main">
                          <span className="companion-tag mono">{m.date}</span>
                          <span className="companion-list-text">{m.title}</span>
                          {m.note && <span className="companion-list-sub">{m.note}</span>}
                        </div>
                        <button
                          type="button"
                          className="icon-btn"
                          onClick={() => void props.onDeleteMilestone(m.id)}
                          aria-label="删除里程碑"
                        >
                          <Trash2 size={12} />
                        </button>
                      </div>
                    ))}
                  </div>
                </section>

                <section className="companion-card">
                  <div className="companion-card-head">
                    <span>每日日记（{diaries.length}）</span>
                    <button
                      type="button"
                      className="btn btn-xs btn-primary"
                      onClick={() => void props.onGenerateDiary()}
                      disabled={busyAction === 'gen_diary'}
                    >
                      {busyAction === 'gen_diary' ? '书写中…' : '写今日日记'}
                    </button>
                  </div>
                  {diaries.length === 0 ? (
                    <div className="companion-muted-empty">还没有日记，点右上角让 {companionName} 写一篇吧。</div>
                  ) : (
                    <div className="companion-diary-pills">
                      {diaries.map((d) => (
                        <button
                          key={d.date}
                          type="button"
                          className={`companion-diary-pill mono ${selectedDiary?.date === d.date ? 'active' : ''}`}
                          onClick={() => void props.onReadDiary(d.date)}
                        >
                          {d.date}
                        </button>
                      ))}
                    </div>
                  )}
                  {selectedDiary && (
                    <div className="companion-md-box">
                      <MarkdownView content={selectedDiary.content} />
                    </div>
                  )}
                </section>
              </div>
            )}

            {drawerTab === 'study' && (
              <div className="companion-stack">
                <form className="companion-card companion-form" onSubmit={(e) => void handleSubmitStudy(e)}>
                  <div className="companion-card-head">
                    <span>给 {companionName} 添加学习资料</span>
                  </div>
                  <div className="companion-mode-pills">
                    {(['text', 'url', 'file', 'directory'] as const).map((m) => (
                      <button
                        key={m}
                        type="button"
                        className={`companion-diary-pill ${studyMode === m ? 'active' : ''}`}
                        onClick={() => setStudyMode(m)}
                      >
                        {m === 'text' ? '粘贴文本' : m === 'url' ? '网页 URL' : m === 'file' ? '本地文件' : '文件夹'}
                      </button>
                    ))}
                  </div>
                  <input
                    type="text"
                    className="companion-input-sm"
                    placeholder="标题（可选，自动提取）"
                    value={studyTitle}
                    onChange={(e) => setStudyTitle(e.target.value)}
                  />
                  {studyMode === 'text' && (
                    <textarea
                      className="companion-textarea-sm"
                      rows={4}
                      placeholder="粘贴文章、笔记或章节内容…"
                      value={studyText}
                      onChange={(e) => setStudyText(e.target.value)}
                    />
                  )}
                  {studyMode === 'url' && (
                    <input
                      type="url"
                      className="companion-input-sm"
                      placeholder="https://..."
                      value={studyUrl}
                      onChange={(e) => setStudyUrl(e.target.value)}
                    />
                  )}
                  {(studyMode === 'file' || studyMode === 'directory') && (
                    <div className="companion-inline-row">
                      <input
                        type="text"
                        className="companion-input-sm"
                        placeholder={studyMode === 'file' ? '本地文本文件路径…' : '本地目录路径…'}
                        value={studyPath}
                        onChange={(e) => setStudyPath(e.target.value)}
                      />
                      {studyMode === 'file' && props.onPickStudyFile && (
                        <button
                          type="button"
                          className="btn btn-xs btn-ghost"
                          onClick={() => void handlePickFile()}
                        >
                          选择
                        </button>
                      )}
                      {studyMode === 'directory' && props.onPickStudyDir && (
                        <button
                          type="button"
                          className="btn btn-xs btn-ghost"
                          onClick={() => void handlePickDir()}
                        >
                          选择
                        </button>
                      )}
                    </div>
                  )}
                  <button
                    type="submit"
                    className="btn btn-xs btn-primary"
                    disabled={busyAction === 'add_study'}
                  >
                    {busyAction === 'add_study' ? '入架中…' : '放入书架'}
                  </button>
                </form>

                <div className="companion-list">
                  {studyDocs.length === 0 ? (
                    <div className="companion-muted-empty">书架还是空的，丢一篇文章或本地笔记给她读吧。</div>
                  ) : (
                    studyDocs.map((doc) => {
                      const pct = studyProgressPercent(doc);
                      const isStepping = busyAction === `step_study:${doc.docId}`;
                      return (
                        <div key={doc.docId} className="companion-card companion-study-card">
                          <div className="companion-card-head">
                            <span className="companion-study-title">{doc.title}</span>
                            <span className="companion-tag">{studyStatusLabel(doc.status)}</span>
                          </div>
                          <progress
                            className="companion-progress"
                            value={doc.completedChapters}
                            max={Math.max(1, doc.totalChapters)}
                          />
                          <div className="companion-study-meta mono">
                            <span>
                              {doc.completedChapters}/{doc.totalChapters} 节 ({pct}%)
                            </span>
                            <span>{doc.sourceKind}</span>
                          </div>
                          {doc.lastError && (
                            <div className="companion-study-err">{doc.lastError}</div>
                          )}
                          <div className="companion-study-actions">
                            {doc.completedChapters < doc.totalChapters && (
                              <button
                                type="button"
                                className="btn btn-xs btn-primary"
                                onClick={() => void props.onStepStudy(doc.docId)}
                                disabled={isStepping}
                              >
                                {isStepping ? '研读中…' : '学下一章'}
                              </button>
                            )}
                            <button
                              type="button"
                              className="btn btn-xs btn-ghost"
                              onClick={() => void props.onReadStudy(doc.docId)}
                            >
                              看笔记
                            </button>
                            <button
                              type="button"
                              className="btn btn-xs btn-ghost"
                              onClick={() => {
                                props.onDraftChange(`你最近在读《${doc.title}》，有什么自己的想法吗？`);
                                textareaRef.current?.focus();
                              }}
                            >
                              <Send size={11} />
                              <span>聊聊</span>
                            </button>
                            <button
                              type="button"
                              className="icon-btn"
                              onClick={() => void props.onRemoveStudy(doc.docId)}
                              aria-label="移除资料"
                            >
                              <Trash2 size={12} />
                            </button>
                          </div>
                        </div>
                      );
                    })
                  )}
                </div>

                {selectedStudy && (
                  <section className="companion-card">
                    <div className="companion-card-head">
                      <span>《{selectedStudy.doc.title}》</span>
                    </div>
                    <div className="companion-mode-pills">
                      <button
                        type="button"
                        className={`companion-diary-pill ${noteTab === 'reflections' ? 'active' : ''}`}
                        onClick={() => setNoteTab('reflections')}
                      >
                        她的感悟
                      </button>
                      <button
                        type="button"
                        className={`companion-diary-pill ${noteTab === 'facts' ? 'active' : ''}`}
                        onClick={() => setNoteTab('facts')}
                      >
                        客观笔记
                      </button>
                      <button
                        type="button"
                        className={`companion-diary-pill ${noteTab === 'summary' ? 'active' : ''}`}
                        onClick={() => setNoteTab('summary')}
                      >
                        全篇总结
                      </button>
                    </div>
                    <div className="companion-md-box">
                      <MarkdownView
                        content={
                          noteTab === 'facts'
                            ? selectedStudy.factsMd || '_尚未沉淀客观笔记_'
                            : noteTab === 'summary'
                              ? selectedStudy.summaryMd || '_全部章节读完后自动生成总结_'
                              : selectedStudy.reflectionsMd || '_尚未写下主观感悟_'
                        }
                      />
                    </div>
                  </section>
                )}
              </div>
            )}

            {drawerTab === 'life' && (
              <div className="companion-stack">
                <section className="companion-card">
                  <div className="companion-card-head">
                    <span>此刻状态</span>
                    <button
                      type="button"
                      className="btn btn-xs btn-primary"
                      onClick={() => void props.onLifeTick()}
                      disabled={busyAction === 'life_tick'}
                    >
                      {busyAction === 'life_tick' ? '推进中…' : '推进一拍'}
                    </button>
                  </div>
                  <div className="companion-life-kv">
                    <div>
                      <span className="text-muted">情绪 / 表情</span>
                      <span>
                        {mood.label} · {snapshot?.lifeState.expressionTag || 'gentle'}
                      </span>
                    </div>
                    <div>
                      <span className="text-muted">安静时段</span>
                      <span className="mono">
                        {formatQuietHours(
                          snapshot?.persona.quietHoursStart ?? 23,
                          snapshot?.persona.quietHoursEnd ?? 8,
                        )}
                      </span>
                    </div>
                    <div>
                      <span className="text-muted">今日后台调用</span>
                      <span className="mono">
                        {snapshot?.lifeState.dailyBackgroundCalls ?? 0} /{' '}
                        {snapshot?.persona.dailyBackgroundCallLimit ?? 20}
                      </span>
                    </div>
                    <div>
                      <span className="text-muted">今日主动问候</span>
                      <span className="mono">
                        {snapshot?.lifeState.dailyProactiveCount ?? 0} /{' '}
                        {snapshot?.persona.proactiveDailyLimit ?? 3}
                      </span>
                    </div>
                  </div>
                  {snapshot?.lifeState.innerThought && (
                    <blockquote className="companion-thought">
                      {snapshot.lifeState.innerThought}
                    </blockquote>
                  )}
                </section>

                <section className="companion-card">
                  <div className="companion-card-head">
                    <span>生活轨迹</span>
                  </div>
                  {timeline.length === 0 ? (
                    <div className="companion-muted-empty">点“推进一拍”开始记录她的生活轨迹。</div>
                  ) : (
                    <div className="companion-timeline">
                      {timeline.map((ev) => (
                        <div key={ev.id} className="companion-tl-item">
                          <div className="companion-tl-head">
                            <span className="companion-tag">{timelineKindLabel(ev.kind)}</span>
                            <span className="companion-tl-title">{ev.title}</span>
                            <span className="companion-tl-time mono">
                              {formatRelativeTime(ev.timestampMs)}
                            </span>
                          </div>
                          {ev.detail && <p className="companion-tl-detail">{ev.detail}</p>}
                        </div>
                      ))}
                    </div>
                  )}
                </section>
              </div>
            )}
          </div>
        </aside>
      )}

      {lightboxImage && (
        <div
          className="image-lightbox-backdrop"
          role="dialog"
          aria-modal="true"
          aria-label="图片预览"
          onClick={() => setLightboxImage(null)}
        >
          <button
            type="button"
            className="image-lightbox-close"
            onClick={() => setLightboxImage(null)}
            aria-label="关闭预览"
          >
            <X size={20} />
          </button>
          <img
            src={lightboxImage.previewUrl}
            alt={lightboxImage.filename || '图片预览'}
            className="image-lightbox-img"
            onClick={(e) => e.stopPropagation()}
          />
        </div>
      )}
    </div>
  );
}
