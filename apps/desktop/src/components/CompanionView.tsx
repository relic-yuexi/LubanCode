import React, { useEffect, useMemo, useRef, useState } from 'react';
import {
  ArrowDownToLine,
  ArrowUp,
  BookOpen,
  CalendarHeart,
  Check,
  Code2,
  Compass,
  Heart,
  ImagePlus,
  Link2,
  ListTree,
  Loader2,
  Mic,
  MicOff,
  Moon,
  PanelRightClose,
  PanelRightOpen,
  PictureInPicture2,
  Pin,
  Plus,
  RefreshCw,
  RotateCcw,
  Search,
  Send,
  Smile,
  Sparkles,
  Square,
  Sun,
  Trash2,
  Volume2,
  VolumeX,
  X,
} from 'lucide-react';
import type {
  CompanionBigFiveTraits,
  CompanionCardSearchHit,
  CompanionDiarySummary,
  CompanionDrawerTab,
  CompanionEpisode,
  CompanionExpandedQuery,
  CompanionGrepMiss,
  CompanionLexiconEntry,
  CompanionLexiconStore,
  CompanionLoadedAvatarAsset,
  CompanionMemoryCard,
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
import { petReactionLine } from '../lib/avatar';
import {
  buildTurnOutline,
  searchPlainItems,
  type ChatRoleFilter,
  type ChatTurnOutlineItem,
} from '../lib/chatNav';
import {
  bigFiveLabel,
  cardKindLabel,
  cardLinkRelLabel,
  driveLabel,
  formatBackgroundModelBadge,
  formatQuietHours,
  lexiconLayerLabel,
  matchKindLabel,
  memoryKindLabel,
  moodMeta,
  padToMeterPercent,
  relationshipStageLabel,
  studyProgressPercent,
  studyStatusLabel,
  supportModeLabel,
  timelineKindLabel,
  unitToMeterPercent,
} from '../lib/companion';
import { shouldShowCompanionOnboarding } from '../lib/companionOnboarding';
import { formatRelativeTime } from '../lib/state';
import { CompanionAvatarStage } from './CompanionAvatarStage';
import { CompanionOnboarding } from './CompanionOnboarding';
import { ChatJumpRail, ChatOutlinePopover, ChatSearchBar } from './ChatNavigator';
import { MarkdownView } from './MarkdownView';

const DEFAULT_TRAITS: CompanionBigFiveTraits = {
  openness: 0.68,
  conscientiousness: 0.62,
  extraversion: 0.52,
  agreeableness: 0.72,
  stability: 0.66,
};

const BIG_FIVE_KEYS: Array<keyof CompanionBigFiveTraits> = [
  'openness',
  'conscientiousness',
  'extraversion',
  'agreeableness',
  'stability',
];

const DRIVE_KEYS = ['energy', 'curiosity', 'relatedness', 'autonomy', 'competence'] as const;

type MemorySubTab = 'cards' | 'lexicon' | 'profile' | 'diary';

function splitCsvTerms(raw: string): string[] {
  return raw
    .split(/[,，;；\n]/)
    .map((s) => s.trim())
    .filter(Boolean);
}

interface CompanionViewProps {
  theme: ThemeMode;
  daemonStatus: DaemonStatus;
  configStatus: ConfigStatus | null;
  snapshot: CompanionSnapshot | null;
  threadData?: ThreadRuntimeData;
  episodes: CompanionEpisode[];
  cards: CompanionMemoryCard[];
  cardSearchHits: CompanionCardSearchHit[] | null;
  expandedQuery: CompanionExpandedQuery | null;
  selectedCard: CompanionMemoryCard | null;
  lexicon: CompanionLexiconStore | null;
  grepMisses: CompanionGrepMiss[];
  lexiconMaintenanceDue: boolean;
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
  onSearchCards: (query: string) => Promise<void>;
  onReadCard: (id: string) => Promise<void>;
  onUpsertCard: (card: Partial<CompanionMemoryCard> & { title: string; rawMaterial: string }) => Promise<void>;
  onDeleteCard: (id: string) => Promise<void>;
  onUpsertLexicon: (entry: Partial<CompanionLexiconEntry> & { canonical: string; layer: string }) => Promise<void>;
  onDeleteLexicon: (id: string) => Promise<void>;
  onMaintainLexicon: () => Promise<void>;
  onRollbackLexicon: () => Promise<void>;
  onUpdateRelationship: (patch: Record<string, unknown>) => Promise<void>;
  onPickStudyFile?: () => Promise<string | null>;
  onPickStudyDir?: () => Promise<string | null>;
  stageOpen?: boolean;
  onToggleStage?: () => void;
  loadedAvatarAsset?: CompanionLoadedAvatarAsset | null;
  speakingMessageId?: string | null;
  mouthLevel?: number;
  voiceListening?: boolean;
  webPetOpen?: boolean;
  onToggleWebPet?: () => void;
  onSpeakMessage?: (
    messageId: string,
    text: string,
    overrideAvatar?: {
      voiceProvider?: string;
      voiceId?: string;
      ttsModel?: string;
      ttsSpeed?: number;
    },
  ) => void;
  onStopSpeaking?: () => void;
  onToggleVoiceInput?: () => void;
  onOpenPetWindow?: () => void;
  onPickAvatarAsset?: (kind: 'image' | 'custom_2d_dir' | 'live2d') => Promise<string | null>;
  onPreviewAvatarPath?: (kind: string, path: string) => void;
  onCompleteOnboarding?: (payload: {
    personaPatch: Record<string, unknown>;
    userProfileMd: string;
    boundariesNote: string;
    starterPrompt?: string;
  }) => Promise<void>;
  onSkipOnboarding?: () => Promise<void> | void;
  onShowToast?: (message: string) => void;
  hasUpdateAvailable?: boolean;
  onOpenUpdateModal?: () => void;
  jumpRequest?: { itemId: string; nonce: number } | null;
  onJumpHandled?: () => void;
}

export function CompanionView(props: CompanionViewProps) {
  const {
    theme,
    daemonStatus,
    configStatus,
    snapshot,
    threadData,
    episodes,
    cards,
    cardSearchHits,
    expandedQuery,
    selectedCard,
    lexicon,
    grepMisses,
    lexiconMaintenanceDue,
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
    stageOpen = true,
    loadedAvatarAsset = null,
    speakingMessageId = null,
    mouthLevel = 0,
    voiceListening = false,
    webPetOpen = false,
    jumpRequest = null,
    onJumpHandled,
  } = props;

  const companionStreamRef = useRef<HTMLDivElement | null>(null);
  const streamEndRef = useRef<HTMLDivElement | null>(null);
  const stickToBottomRef = useRef<boolean>(true);
  const searchInputRef = useRef<HTMLInputElement | null>(null);
  const highlightTimerRef = useRef<number | null>(null);
  const textareaRef = useRef<HTMLTextAreaElement | null>(null);
  const fileInputRef = useRef<HTMLInputElement | null>(null);
  const snapshotRef = useRef<CompanionSnapshot | null>(snapshot);
  snapshotRef.current = snapshot;
  const [dragOver, setDragOver] = useState(false);
  const [lightboxImage, setLightboxImage] = useState<DraftImageAttachment | null>(null);
  const [searchOpen, setSearchOpen] = useState(false);
  const [searchQuery, setSearchQuery] = useState('');
  const [searchRoleFilter, setSearchRoleFilter] = useState<ChatRoleFilter>('all');
  const [activeMatchIdx, setActiveMatchIdx] = useState(0);
  const [outlineOpen, setOutlineOpen] = useState(false);
  const [highlightedNavId, setHighlightedNavId] = useState<string | null>(null);
  const [awayFromBottom, setAwayFromBottom] = useState(false);
  const [activeTurnIndex, setActiveTurnIndex] = useState(1);
  const [forceOnboarding, setForceOnboarding] = useState(false);
  const [localOnboardingSkipped, setLocalOnboardingSkipped] = useState(false);
  const [pickingAvatar, setPickingAvatar] = useState(false);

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
  const [traits, setTraits] = useState<CompanionBigFiveTraits>(DEFAULT_TRAITS);
  const [memoryToolsEnabled, setMemoryToolsEnabled] = useState(false);
  const [maxStageCap, setMaxStageCap] = useState('stable_companion');
  const [boundariesDraft, setBoundariesDraft] = useState('');

  // Phase 3: Avatar / Desktop Pet / Voice form state
  const [avatarKind, setAvatarKind] = useState('2d');
  const [avatarModelPath, setAvatarModelPath] = useState('');
  const [voiceProvider, setVoiceProvider] = useState('browser');
  const [voiceId, setVoiceId] = useState('');
  const [ttsModel, setTtsModel] = useState('tts-1');
  const [ttsBaseUrl, setTtsBaseUrl] = useState('');
  const [ttsSpeed, setTtsSpeed] = useState(1.0);
  const [autoSpeak, setAutoSpeak] = useState(false);
  const [asrProvider, setAsrProvider] = useState('browser');
  const [asrModel, setAsrModel] = useState('whisper-1');
  const [asrBaseUrl, setAsrBaseUrl] = useState('');
  const [petAlwaysOnTop, setPetAlwaysOnTop] = useState(true);
  const [petStatusHint, setPetStatusHint] = useState('');

  // Memory / Card-Box / Lexicon / Profile / Milestone form state
  const [memorySubTab, setMemorySubTab] = useState<MemorySubTab>('cards');
  const [cardQuery, setCardQuery] = useState('');
  const [newCardTitle, setNewCardTitle] = useState('');
  const [newCardKind, setNewCardKind] = useState('episode');
  const [newCardRaw, setNewCardRaw] = useState('');
  const [newCardThought, setNewCardThought] = useState('');
  const [newCardKwZh, setNewCardKwZh] = useState('');
  const [newCardKwEn, setNewCardKwEn] = useState('');
  const [showNewCardForm, setShowNewCardForm] = useState(false);

  const [lexLayerFilter, setLexLayerFilter] = useState<'all' | 'core' | 'topic' | 'personal'>('all');
  const [lexCanonical, setLexCanonical] = useState('');
  const [lexLayer, setLexLayer] = useState<'topic' | 'personal'>('topic');
  const [lexZh, setLexZh] = useState('');
  const [lexEn, setLexEn] = useState('');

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

  const personaId = snapshot?.persona.id;
  const personaRevision = snapshot?.persona.revision;
  const personaUpdatedAtMs = snapshot?.persona.updatedAtMs;

  useEffect(() => {
    const cur = snapshotRef.current;
    if (!cur) return;
    const p = cur.persona;
    setName(p.name);
    setUserCallName(p.userCallName);
    setRelationshipStyle(p.relationshipStyle);
    setSoulMd(cur.soulMd);
    setWorldviewMd(cur.worldviewMd);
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
    setTraits(p.traits ?? DEFAULT_TRAITS);
    setMemoryToolsEnabled(Boolean(p.memoryToolsEnabled));
    const av = p.avatar;
    setAvatarKind(av?.kind || '2d');
    setAvatarModelPath(av?.modelPath || '');
    setVoiceProvider(av?.voiceProvider || 'browser');
    setVoiceId(av?.voiceId || '');
    setTtsModel(av?.ttsModel || 'tts-1');
    setTtsBaseUrl(av?.ttsBaseUrl || '');
    setTtsSpeed(typeof av?.ttsSpeed === 'number' ? av.ttsSpeed : 1.0);
    setAutoSpeak(Boolean(av?.autoSpeak));
    setAsrProvider(av?.asrProvider || 'browser');
    setAsrModel(av?.asrModel || 'whisper-1');
    setAsrBaseUrl(av?.asrBaseUrl || '');
    setPetAlwaysOnTop(av?.petAlwaysOnTop ?? true);
  }, [personaId, personaRevision, personaUpdatedAtMs]);

  useEffect(() => {
    if (!snapshot?.relationship) return;
    setMaxStageCap(snapshot.relationship.maxStageCap || 'stable_companion');
    setBoundariesDraft(snapshot.relationship.boundariesNote || '');
  }, [snapshot?.relationship?.maxStageCap, snapshot?.relationship?.boundariesNote]);

  useEffect(() => {
    setProfileDraft(userProfileMd);
  }, [userProfileMd]);

  const items = threadData?.items || [];
  const visibleItems = useMemo(
    () =>
      items.filter(
        (it) => it.kind === 'user' || it.kind === 'assistant' || it.kind === 'notice',
      ),
    [items],
  );
  const turnOutline = useMemo(() => buildTurnOutline(visibleItems), [visibleItems]);
  const turnIndexByItemId = useMemo(() => {
    const m = new Map<string, number>();
    for (const t of turnOutline) m.set(t.itemId, t.index);
    return m;
  }, [turnOutline]);
  const searchMatches = useMemo(
    () => searchPlainItems(visibleItems, searchQuery, searchRoleFilter),
    [searchQuery, searchRoleFilter, visibleItems],
  );
  const searchHitNavIds = useMemo(() => {
    const s = new Set<string>();
    if (searchOpen && searchQuery.trim()) {
      for (const m of searchMatches) s.add(m.navId);
    }
    return s;
  }, [searchMatches, searchOpen, searchQuery]);
  const isRunning = Boolean(threadData?.running);
  const canSend =
    daemonStatus.connected && (draft.trim().length > 0 || draftImages.length > 0);

  const scrollToNavId = (navId: string) => {
    const container = companionStreamRef.current;
    if (!container) return;
    stickToBottomRef.current = false;
    const nodes = container.querySelectorAll<HTMLElement>('[data-nav-id]');
    for (const el of nodes) {
      if (el.dataset.navId === navId) {
        el.scrollIntoView({ behavior: 'smooth', block: 'center' });
        setHighlightedNavId(navId);
        if (highlightTimerRef.current) window.clearTimeout(highlightTimerRef.current);
        highlightTimerRef.current = window.setTimeout(() => setHighlightedNavId(null), 2400);
        return;
      }
    }
  };

  const handleCompanionScroll = () => {
    const el = companionStreamRef.current;
    if (!el) return;
    const dist = el.scrollHeight - el.scrollTop - el.clientHeight;
    stickToBottomRef.current = dist < 140;
    setAwayFromBottom(dist > 140);
    const containerTop = el.getBoundingClientRect().top + 96;
    const turnEls = el.querySelectorAll<HTMLElement>('[data-turn-index]');
    let current = 1;
    for (const tEl of turnEls) {
      if (tEl.getBoundingClientRect().top <= containerTop) {
        const parsed = Number(tEl.dataset.turnIndex);
        if (Number.isFinite(parsed) && parsed >= 1) current = parsed;
      } else {
        break;
      }
    }
    setActiveTurnIndex(current);
  };

  const scrollToTop = () => {
    stickToBottomRef.current = false;
    companionStreamRef.current?.scrollTo({ top: 0, behavior: 'smooth' });
  };

  const scrollToBottom = () => {
    stickToBottomRef.current = true;
    setAwayFromBottom(false);
    streamEndRef.current?.scrollIntoView({ behavior: 'smooth', block: 'end' });
  };

  const stepTurn = (delta: -1 | 1) => {
    if (turnOutline.length === 0) return;
    const nextIdx = Math.min(
      turnOutline.length,
      Math.max(1, (activeTurnIndex || 1) + delta),
    );
    const target = turnOutline[nextIdx - 1];
    if (target) {
      setActiveTurnIndex(nextIdx);
      scrollToNavId(target.navId);
    }
  };

  const selectSearchMatch = (idx: number) => {
    if (searchMatches.length === 0) return;
    const wrapped = ((idx % searchMatches.length) + searchMatches.length) % searchMatches.length;
    setActiveMatchIdx(wrapped);
    const target = searchMatches[wrapped];
    if (target) scrollToNavId(target.navId);
  };

  useEffect(() => {
    setActiveMatchIdx(0);
    if (searchOpen && searchQuery.trim() && searchMatches.length > 0) {
      scrollToNavId(searchMatches[0].navId);
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [searchQuery, searchRoleFilter]);

  useEffect(() => {
    if (!jumpRequest || visibleItems.length === 0) return;
    const raf = window.requestAnimationFrame(() => {
      scrollToNavId(jumpRequest.itemId);
      onJumpHandled?.();
    });
    return () => window.cancelAnimationFrame(raf);
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [jumpRequest, visibleItems.length]);

  useEffect(() => {
    const onKey = (e: KeyboardEvent) => {
      if ((e.metaKey || e.ctrlKey) && e.key.toLowerCase() === 'f') {
        if (visibleItems.length > 0) {
          e.preventDefault();
          setSearchOpen(true);
          window.setTimeout(() => searchInputRef.current?.focus(), 0);
        }
      } else if ((e.metaKey || e.ctrlKey) && e.key.toLowerCase() === 'g') {
        if (turnOutline.length > 0) {
          e.preventDefault();
          setOutlineOpen((v) => !v);
        }
      }
    };
    window.addEventListener('keydown', onKey);
    return () => window.removeEventListener('keydown', onKey);
  }, [turnOutline.length, visibleItems.length]);

  useEffect(() => {
    return () => {
      if (highlightTimerRef.current) window.clearTimeout(highlightTimerRef.current);
    };
  }, []);

  useEffect(() => {
    const last = items[items.length - 1];
    if (stickToBottomRef.current || last?.kind === 'user') {
      streamEndRef.current?.scrollIntoView({ behavior: 'smooth', block: 'end' });
    }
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

  const buildAvatarPayload = (overrides?: Partial<{
    kind: string;
    modelPath: string;
    autoSpeak: boolean;
  }>) => ({
    kind: overrides?.kind ?? avatarKind,
    modelPath: (overrides?.modelPath ?? avatarModelPath).trim(),
    voiceProvider,
    voiceId: voiceId.trim(),
    ttsModel: ttsModel.trim() || 'tts-1',
    ttsBaseUrl: ttsBaseUrl.trim(),
    ttsSpeed: Math.max(0.5, Math.min(2.0, Number(ttsSpeed) || 1.0)),
    autoSpeak: overrides?.autoSpeak ?? autoSpeak,
    asrProvider,
    asrModel: asrModel.trim() || 'whisper-1',
    asrBaseUrl: asrBaseUrl.trim(),
    petAlwaysOnTop,
  });

  const handlePickAvatarAsset = async (pickKind: 'image' | 'custom_2d_dir' | 'live2d') => {
    if (!props.onPickAvatarAsset || pickingAvatar) return;
    setPickingAvatar(true);
    try {
      const picked = await props.onPickAvatarAsset(pickKind);
      if (!picked) return;
      const nextKind = pickKind === 'live2d' ? 'live2d' : 'custom_2d';
      setAvatarKind(nextKind);
      setAvatarModelPath(picked);
      props.onPreviewAvatarPath?.(nextKind, picked);
      if (daemonStatus.connected) {
        await props.onUpdatePersona({
          avatar: buildAvatarPayload({ kind: nextKind, modelPath: picked }),
        });
        props.onPreviewAvatarPath?.('', '');
      } else {
        props.onShowToast?.('已选择本地形象路径，连接本地服务后可保存生效');
      }
    } finally {
      setPickingAvatar(false);
    }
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
      traits,
      memoryToolsEnabled,
      backgroundModel: {
        enabled: bgEnabled,
        provider: bgProvider.trim(),
        model: bgModel.trim(),
      },
      avatar: buildAvatarPayload(),
    });
    props.onPreviewAvatarPath?.('', '');
  };

  const handleSubmitCard = async (e: React.FormEvent) => {
    e.preventDefault();
    if (!newCardTitle.trim() && !newCardRaw.trim()) {
      props.onShowToast?.('请先填写卡片标题或原始材料');
      return;
    }
    await props.onUpsertCard({
      kind: newCardKind,
      title: newCardTitle.trim() || newCardRaw.trim().slice(0, 24),
      summary: newCardTitle.trim() || newCardRaw.trim().slice(0, 60),
      rawMaterial: newCardRaw.trim() || newCardTitle.trim(),
      thoughtAtTime: newCardThought.trim(),
      keywordsZh: splitCsvTerms(newCardKwZh),
      keywordsEn: splitCsvTerms(newCardKwEn),
    });
    setNewCardTitle('');
    setNewCardRaw('');
    setNewCardThought('');
    setNewCardKwZh('');
    setNewCardKwEn('');
    setShowNewCardForm(false);
  };

  const handleSubmitLexicon = async (e: React.FormEvent) => {
    e.preventDefault();
    if (!lexCanonical.trim()) {
      props.onShowToast?.('请先填写规范概念名');
      return;
    }
    await props.onUpsertLexicon({
      canonical: lexCanonical.trim(),
      layer: lexLayer,
      zh: splitCsvTerms(lexZh),
      en: splitCsvTerms(lexEn),
      origin: 'user',
      pinned: true,
    });
    setLexCanonical('');
    setLexZh('');
    setLexEn('');
  };

  const handleOpenTarget = async (target: string) => {
    if (target.startsWith('diary:')) {
      const date = target.slice('diary:'.length);
      setMemorySubTab('diary');
      props.onDrawerTabChange('memory');
      await props.onReadDiary(date);
      return;
    }
    if (target.startsWith('study:')) {
      const docId = target.slice('study:'.length).split('#')[0];
      props.onDrawerTabChange('study');
      await props.onReadStudy(docId);
      return;
    }
    setMemorySubTab('cards');
    props.onDrawerTabChange('memory');
    await props.onReadCard(target);
  };

  const handleSubmitStudy = async (e: React.FormEvent) => {
    e.preventDefault();
    if (studyMode === 'text' && !studyText.trim()) {
      props.onShowToast?.('请先粘贴要学习的正文内容');
      return;
    }
    if (studyMode === 'url' && !studyUrl.trim()) {
      props.onShowToast?.('请先填写网页链接');
      return;
    }
    if ((studyMode === 'file' || studyMode === 'directory') && !studyPath.trim()) {
      props.onShowToast?.(studyMode === 'file' ? '请先选择本地文件' : '请先选择本地文件夹');
      return;
    }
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

  const showOnboarding =
    Boolean(props.onCompleteOnboarding) &&
    daemonStatus.connected &&
    snapshot !== null &&
    (forceOnboarding ||
      shouldShowCompanionOnboarding(snapshot, visibleItems.length, localOnboardingSkipped));

  if (showOnboarding && snapshot) {
    return (
      <CompanionOnboarding
        snapshot={snapshot}
        userProfileMd={userProfileMd}
        loadedAvatarAsset={loadedAvatarAsset}
        busy={busyAction === 'onboarding'}
        onSwitchToDev={props.onSwitchToDev}
        onSkip={() => {
          const wasForced = forceOnboarding;
          setLocalOnboardingSkipped(true);
          setForceOnboarding(false);
          props.onPreviewAvatarPath?.('', '');
          if (!wasForced) {
            void props.onSkipOnboarding?.();
          }
        }}
        onPickAvatarAsset={props.onPickAvatarAsset}
        onPreviewAvatarPath={props.onPreviewAvatarPath}
        onComplete={async (payload) => {
          await props.onCompleteOnboarding?.(payload);
          setForceOnboarding(false);
          setLocalOnboardingSkipped(true);
        }}
      />
    );
  }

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
              className={`btn btn-xs ${stageOpen ? 'btn-secondary' : 'btn-ghost'}`}
              onClick={() => props.onToggleStage?.()}
              title={stageOpen ? '收起伴侣形象舞台' : '展开伴侣形象舞台'}
            >
              <Smile size={12} />
              <span>形象</span>
            </button>
            <button
              type="button"
              className="btn btn-xs btn-ghost"
              onClick={() => props.onOpenPetWindow?.()}
              title="打开独立桌宠悬浮窗"
            >
              <PictureInPicture2 size={12} />
              <span>桌宠</span>
            </button>
            {visibleItems.length > 0 && (
              <>
                <button
                  type="button"
                  className={`icon-btn ${searchOpen ? 'icon-btn-active' : ''}`}
                  onClick={() => {
                    setSearchOpen((v) => {
                      const next = !v;
                      if (next) window.setTimeout(() => searchInputRef.current?.focus(), 0);
                      return next;
                    });
                  }}
                  title="搜索当前对话 (⌘F / Ctrl+F)"
                  aria-label="搜索当前对话"
                  aria-pressed={searchOpen}
                >
                  <Search size={15} />
                </button>
                <button
                  type="button"
                  className={`icon-btn ${outlineOpen ? 'icon-btn-active' : ''}`}
                  onClick={() => setOutlineOpen((v) => !v)}
                  title="对话目录与跳转 (⌘G / Ctrl+G)"
                  aria-label="对话目录"
                  aria-expanded={outlineOpen}
                >
                  <ListTree size={15} />
                </button>
              </>
            )}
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
            {props.onOpenUpdateModal && (
              <button
                type="button"
                className="icon-btn update-trigger-btn"
                onClick={props.onOpenUpdateModal}
                title={props.hasUpdateAvailable ? '发现新版本，点击查看' : '检查 Studio 与 CLI 更新'}
                aria-label="检查更新"
              >
                <ArrowDownToLine size={15} />
                {props.hasUpdateAvailable && <span className="update-dot" aria-hidden="true" />}
              </button>
            )}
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

        <ChatSearchBar
          open={searchOpen}
          mode="companion"
          assistantLabel={companionName}
          query={searchQuery}
          roleFilter={searchRoleFilter}
          matches={searchMatches}
          activeMatchIndex={activeMatchIdx}
          inputRef={searchInputRef}
          onQueryChange={setSearchQuery}
          onRoleFilterChange={setSearchRoleFilter}
          onStep={(delta) => selectSearchMatch(activeMatchIdx + delta)}
          onSelectMatch={selectSearchMatch}
          onClose={() => setSearchOpen(false)}
        />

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

        {stageOpen && (
          <div className="companion-stage-card">
            <CompanionAvatarStage
              name={companionName}
              kind={snapshot?.persona.avatar?.kind || '2d'}
              size="stage"
              mood={snapshot?.lifeState.mood}
              expressionTag={snapshot?.lifeState.expressionTag}
              pad={snapshot?.lifeState.pad}
              speaking={Boolean(speakingMessageId)}
              mouthLevel={mouthLevel}
              loadedAsset={loadedAvatarAsset}
              onPet={() =>
                setPetStatusHint(petReactionLine(companionName, snapshot?.lifeState.mood))
              }
            />
            <div className="companion-stage-meta">
              <div className="companion-name-row">
                <span className="companion-name">{companionName}</span>
                <span className={`companion-mood-pill ${mood.toneClass}`}>{mood.label}</span>
                {speakingMessageId && <span className="companion-tag">正在说话</span>}
              </div>
              <p className="companion-stage-thought">
                {petStatusHint ||
                  snapshot?.lifeState.innerThought ||
                  snapshot?.lifeState.currentActivity ||
                  '轻点形象可以摸摸头，或在下方开启语音与桌宠。'}
              </p>
              <div className="companion-picker-row">
                <button
                  type="button"
                  className="btn btn-xs btn-ghost"
                  onClick={() => props.onOpenPetWindow?.()}
                >
                  <PictureInPicture2 size={12} />
                  <span>打开桌宠悬浮窗</span>
                </button>
                {speakingMessageId && (
                  <button
                    type="button"
                    className="btn btn-xs btn-ghost"
                    onClick={() => props.onStopSpeaking?.()}
                  >
                    <VolumeX size={12} />
                    <span>停止朗读</span>
                  </button>
                )}
              </div>
            </div>
          </div>
        )}

        <div className="companion-stream-wrap">
          <ChatOutlinePopover
            open={outlineOpen}
            turns={turnOutline}
            activeTurnIndex={activeTurnIndex}
            onSelectTurn={(t: ChatTurnOutlineItem) => {
              setActiveTurnIndex(t.index);
              scrollToNavId(t.navId);
            }}
            onClose={() => setOutlineOpen(false)}
          />
          <ChatJumpRail
            turnsCount={turnOutline.length}
            activeTurnIndex={activeTurnIndex}
            awayFromBottom={awayFromBottom}
            isRunning={isRunning}
            outlineOpen={outlineOpen}
            onScrollTop={scrollToTop}
            onPrevTurn={() => stepTurn(-1)}
            onToggleOutline={() => setOutlineOpen((v) => !v)}
            onNextTurn={() => stepTurn(1)}
            onScrollBottom={scrollToBottom}
          />
          <div
            ref={companionStreamRef}
            onScroll={handleCompanionScroll}
            className="companion-stream"
          >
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
                  <span>卡片盒 {cards.length}</span>
                  <span>记忆 {episodes.length}</span>
                  <span>里程碑 {milestones.length}</span>
                  <span>书架 {studyDocs.length}</span>
                  <span>日记 {diaries.length}</span>
                </div>
              </div>
            ) : (
              <div className="companion-messages">
                {visibleItems.map((it) => {
                  const navHit = searchHitNavIds.has(it.id) ? 'chat-search-hit' : '';
                  const navHl = highlightedNavId === it.id ? 'chat-jump-highlight' : '';
                  if (it.kind === 'notice') {
                    return (
                      <div
                        key={it.id}
                        data-nav-id={it.id}
                        className={`companion-notice ${navHit} ${navHl}`}
                      >
                        {it.text}
                      </div>
                    );
                  }
                  const isUser = it.kind === 'user';
                  const turnIdx = isUser ? turnIndexByItemId.get(it.id) : undefined;
                  return (
                    <div
                      key={it.id}
                      data-nav-id={it.id}
                      data-turn-index={turnIdx}
                      className={`companion-msg ${isUser ? 'companion-msg-user' : 'companion-msg-assistant'} ${navHit} ${navHl}`}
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
                            <>
                              <MarkdownView content={it.text} />
                              {props.onSpeakMessage && voiceProvider !== 'off' && (
                                <div className="companion-bubble-actions">
                                  <button
                                    type="button"
                                    className="btn btn-xs btn-ghost"
                                    onClick={() =>
                                      speakingMessageId === it.id
                                        ? props.onStopSpeaking?.()
                                        : props.onSpeakMessage?.(it.id, it.text || '')
                                    }
                                    title={speakingMessageId === it.id ? '停止朗读' : '朗读这条消息'}
                                    aria-label={speakingMessageId === it.id ? '停止朗读' : '朗读这条消息'}
                                  >
                                    {speakingMessageId === it.id ? (
                                      <VolumeX size={12} />
                                    ) : (
                                      <Volume2 size={12} />
                                    )}
                                    <span>{speakingMessageId === it.id ? '停止' : '朗读'}</span>
                                  </button>
                                </div>
                              )}
                            </>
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
                {props.onToggleVoiceInput && asrProvider !== 'off' && (
                  <button
                    type="button"
                    className={`composer-attach-btn ${voiceListening ? 'companion-voice-active' : ''}`}
                    onClick={props.onToggleVoiceInput}
                    title={voiceListening ? '停止语音输入' : '语音输入'}
                    aria-label={voiceListening ? '停止语音输入' : '语音输入'}
                  >
                    {voiceListening ? <MicOff size={15} /> : <Mic size={15} />}
                  </button>
                )}
                {voiceProvider !== 'off' && (
                  <button
                    type="button"
                    className={`composer-attach-btn ${autoSpeak ? 'text-amber' : ''}`}
                    onClick={() => {
                      const next = !autoSpeak;
                      setAutoSpeak(next);
                      void props.onUpdatePersona({
                        avatar: {
                          ...(snapshot?.persona.avatar || {}),
                          kind: avatarKind,
                          modelPath: avatarModelPath.trim(),
                          voiceProvider,
                          voiceId: voiceId.trim(),
                          ttsModel: ttsModel.trim() || 'tts-1',
                          ttsBaseUrl: ttsBaseUrl.trim(),
                          ttsSpeed: Math.max(0.5, Math.min(2.0, Number(ttsSpeed) || 1.0)),
                          autoSpeak: next,
                          asrProvider,
                          asrModel: asrModel.trim() || 'whisper-1',
                          asrBaseUrl: asrBaseUrl.trim(),
                          petAlwaysOnTop,
                        },
                      });
                    }}
                    title={autoSpeak ? '已开启自动朗读回复（点击关闭）' : '点击开启自动朗读回复'}
                    aria-label={autoSpeak ? '关闭自动朗读' : '开启自动朗读'}
                  >
                    {autoSpeak ? <Volume2 size={15} /> : <VolumeX size={15} />}
                  </button>
                )}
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
              <div className="companion-stack">
                <div className="companion-card-head">
                  <span>人设与设置</span>
                  <button
                    type="button"
                    className="btn btn-xs btn-ghost"
                    disabled={!daemonStatus.connected || !snapshot}
                    onClick={() => setForceOnboarding(true)}
                  >
                    <Sparkles size={12} />
                    <span>设定向导</span>
                  </button>
                </div>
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

                <div className="companion-divider" />
                <div className="companion-section-title">五维性格基线（Big Five）</div>
                <div className="companion-range-list">
                  {BIG_FIVE_KEYS.map((key) => {
                    const pct = unitToMeterPercent(traits[key]);
                    return (
                      <label key={key} className="companion-range-row">
                        <span className="companion-range-label">{bigFiveLabel(key)}</span>
                        <input
                          type="range"
                          className="companion-range"
                          min={0}
                          max={100}
                          value={pct}
                          onChange={(e) =>
                            setTraits((cur) => ({
                              ...cur,
                              [key]: Math.max(0, Math.min(1, Number(e.target.value) / 100)),
                            }))
                          }
                        />
                        <span className="companion-range-val mono">{pct}%</span>
                      </label>
                    );
                  })}
                </div>

                <label className="companion-check">
                  <input
                    type="checkbox"
                    checked={memoryToolsEnabled}
                    onChange={(e) => setMemoryToolsEnabled(e.target.checked)}
                  />
                  <span>允许伴侣自主只读检索自己的记忆盒（memory_grep / memory_open）</span>
                </label>

                <button
                  type="submit"
                  className="btn btn-sm btn-primary"
                  disabled={!daemonStatus.connected || busyAction === 'save_soul'}
                >
                  {busyAction === 'save_soul' ? '保存中…' : '保存灵魂与设置'}
                </button>

                <div className="companion-avatar-settings">
                  <div className="companion-card-head">
                    <span>形象、桌宠与语音</span>
                    <span className="companion-tag">Phase 3</span>
                  </div>

                  <label className="companion-field">
                    <span>形象模式</span>
                    <select value={avatarKind} onChange={(e) => setAvatarKind(e.target.value)}>
                      <option value="2d">内置 2D 动态立绘</option>
                      <option value="custom_2d">自定义 2D 图片或差分目录</option>
                      <option value="live2d">Live2D 模型（.model3.json）</option>
                      <option value="none">仅文字头像</option>
                    </select>
                  </label>

                  {(avatarKind === 'custom_2d' || avatarKind === 'live2d') && (
                    <div className="companion-field">
                      <span>
                        {avatarKind === 'live2d'
                          ? 'Live2D 模型描述文件（.model3.json）'
                          : '立绘图片或差分目录路径'}
                      </span>
                      <input
                        type="text"
                        value={avatarModelPath}
                        onChange={(e) => setAvatarModelPath(e.target.value)}
                        placeholder={
                          avatarKind === 'live2d'
                            ? '/path/to/model.model3.json'
                            : '/path/to/avatar.png 或差分目录'
                        }
                      />
                      {props.onPickAvatarAsset && (
                        <div className="companion-picker-row">
                          {avatarKind === 'custom_2d' ? (
                            <>
                              <button
                                type="button"
                                className="btn btn-xs btn-ghost"
                                disabled={pickingAvatar}
                                onClick={() => void handlePickAvatarAsset('image')}
                              >
                                {pickingAvatar ? '选择中…' : '选择单张图片'}
                              </button>
                              <button
                                type="button"
                                className="btn btn-xs btn-ghost"
                                disabled={pickingAvatar}
                                onClick={() => void handlePickAvatarAsset('custom_2d_dir')}
                              >
                                {pickingAvatar ? '选择中…' : '选择差分目录'}
                              </button>
                            </>
                          ) : (
                            <button
                              type="button"
                              className="btn btn-xs btn-ghost"
                              disabled={pickingAvatar}
                              onClick={() => void handlePickAvatarAsset('live2d')}
                            >
                              {pickingAvatar ? '选择中…' : '选择 .model3.json'}
                            </button>
                          )}
                        </div>
                      )}
                    </div>
                  )}

                  <div className="companion-field-grid">
                    <label className="companion-field">
                      <span>朗读（TTS）</span>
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
                      <span>音色（voiceId）</span>
                      <input
                        type="text"
                        value={voiceId}
                        onChange={(e) => setVoiceId(e.target.value)}
                        placeholder={voiceProvider === 'openai' ? 'alloy / nova' : '默认中文女声'}
                      />
                    </label>
                  </div>

                  {voiceProvider === 'openai' && (
                    <div className="companion-field-grid">
                      <label className="companion-field">
                        <span>TTS 模型</span>
                        <input
                          type="text"
                          value={ttsModel}
                          onChange={(e) => setTtsModel(e.target.value)}
                          placeholder="tts-1"
                        />
                      </label>
                      <label className="companion-field">
                        <span>TTS 接口覆盖（可选）</span>
                        <input
                          type="text"
                          value={ttsBaseUrl}
                          onChange={(e) => setTtsBaseUrl(e.target.value)}
                          placeholder="留空复用当前模型地址"
                        />
                      </label>
                    </div>
                  )}

                  {voiceProvider !== 'off' && (
                    <>
                      <label className="companion-range-row">
                        <span className="companion-range-label">语速</span>
                        <input
                          type="range"
                          min={50}
                          max={200}
                          step={5}
                          value={Math.round(ttsSpeed * 100)}
                          onChange={(e) => setTtsSpeed(Number(e.target.value) / 100)}
                        />
                        <span className="companion-range-val mono">{ttsSpeed.toFixed(2)}x</span>
                      </label>
                      <div className="companion-picker-row">
                        <label className="companion-check">
                          <input
                            type="checkbox"
                            checked={autoSpeak}
                            onChange={(e) => setAutoSpeak(e.target.checked)}
                          />
                          <span>回复后自动朗读</span>
                        </label>
                        {props.onSpeakMessage && (
                          <button
                            type="button"
                            className="btn btn-xs btn-ghost"
                            onClick={() =>
                              props.onSpeakMessage?.(
                                'preview',
                                `你好，我是${name || companionName}，很高兴陪在你身边。`,
                                {
                                  voiceProvider,
                                  voiceId: voiceId.trim(),
                                  ttsModel: ttsModel.trim() || 'tts-1',
                                  ttsSpeed: Math.max(0.5, Math.min(2.0, Number(ttsSpeed) || 1.0)),
                                },
                              )
                            }
                          >
                            <Volume2 size={12} />
                            <span>试听语音</span>
                          </button>
                        )}
                      </div>
                    </>
                  )}

                  <div className="companion-field-grid">
                    <label className="companion-field">
                      <span>语音输入（ASR）</span>
                      <select
                        value={asrProvider}
                        onChange={(e) => setAsrProvider(e.target.value)}
                      >
                        <option value="browser">浏览器识别</option>
                        <option value="openai">Whisper 兼容接口</option>
                        <option value="off">关闭</option>
                      </select>
                    </label>
                    {asrProvider === 'openai' && (
                      <label className="companion-field">
                        <span>ASR 模型</span>
                        <input
                          type="text"
                          value={asrModel}
                          onChange={(e) => setAsrModel(e.target.value)}
                          placeholder="whisper-1"
                        />
                      </label>
                    )}
                  </div>

                  {asrProvider === 'openai' && (
                    <label className="companion-field">
                      <span>ASR 接口覆盖（可选）</span>
                      <input
                        type="text"
                        value={asrBaseUrl}
                        onChange={(e) => setAsrBaseUrl(e.target.value)}
                        placeholder="留空复用当前模型地址"
                      />
                    </label>
                  )}

                  <div className="companion-picker-row">
                    <label className="companion-check">
                      <input
                        type="checkbox"
                        checked={petAlwaysOnTop}
                        onChange={(e) => setPetAlwaysOnTop(e.target.checked)}
                      />
                      <span>桌宠默认置顶</span>
                    </label>
                    <button
                      type="button"
                      className="btn btn-xs btn-ghost"
                      onClick={() => props.onOpenPetWindow?.()}
                    >
                      <PictureInPicture2 size={12} />
                      <span>打开桌宠悬浮窗</span>
                    </button>
                  </div>

                  <button
                    type="submit"
                    className="btn btn-sm btn-primary"
                    disabled={!daemonStatus.connected || busyAction === 'save_soul'}
                  >
                    {busyAction === 'save_soul' ? '保存中…' : '保存形象与语音'}
                  </button>
                </div>
              </form>
              {snapshot?.relationship && (
                <section className="companion-card companion-rel-card">
                  <div className="companion-card-head">
                    <span>关系阶段与共同约定</span>
                    <span className="companion-tag">
                      {relationshipStageLabel(snapshot.relationship.stage)}
                    </span>
                  </div>
                  <div className="companion-meter-row">
                    <span className="companion-meter-label">信任度</span>
                    <progress
                      className="companion-meter"
                      max={100}
                      value={unitToMeterPercent(snapshot.relationship.trustScore)}
                    />
                    <span className="companion-meter-val mono">
                      {unitToMeterPercent(snapshot.relationship.trustScore)}%
                    </span>
                  </div>
                  <div className="companion-rel-stats mono">
                    <span>互动 {snapshot.relationship.turnCount} 轮</span>
                    <span>活跃 {snapshot.relationship.activeDays} 天</span>
                    <span>模式：{supportModeLabel(snapshot.relationship.supportMode)}</span>
                  </div>
                  <label className="companion-field">
                    <span>关系阶段上限（防止越界升温）</span>
                    <select
                      value={maxStageCap}
                      onChange={(e) => setMaxStageCap(e.target.value)}
                    >
                      <option value="orientation">初识</option>
                      <option value="exploratory">探索</option>
                      <option value="affective">亲近</option>
                      <option value="stable_companion">稳定陪伴</option>
                    </select>
                  </label>
                  <label className="companion-field">
                    <span>边界备注</span>
                    <input
                      type="text"
                      value={boundariesDraft}
                      onChange={(e) => setBoundariesDraft(e.target.value)}
                      placeholder="例如：不要替我做决定、深夜少说教"
                    />
                  </label>
                  <button
                    type="button"
                    className="btn btn-xs btn-ghost"
                    disabled={!daemonStatus.connected || busyAction === 'save_rel'}
                    onClick={() =>
                      void props.onUpdateRelationship({
                        maxStageCap,
                        boundariesNote: boundariesDraft.trim(),
                      })
                    }
                  >
                    {busyAction === 'save_rel' ? '更新中…' : '保存关系边界'}
                  </button>
                  {snapshot.relationship.sharedSymbols.length > 0 && (
                    <div className="companion-symbols-wrap">
                      <div className="companion-section-title">私密词源 / 共同梗</div>
                      <div className="companion-list">
                        {snapshot.relationship.sharedSymbols.map((sym) => (
                          <div key={sym.id} className="companion-list-item">
                            <div className="companion-list-main">
                              <span className="companion-tag">
                                {sym.status === 'confirmed'
                                  ? '已确认'
                                  : sym.status === 'deprecated'
                                    ? '已停用'
                                    : '待确认'}
                              </span>
                              <span className="companion-list-text">{sym.phrase}</span>
                              {sym.meaning && (
                                <span className="companion-list-sub">{sym.meaning}</span>
                              )}
                            </div>
                            <div className="companion-list-actions">
                              {sym.status !== 'confirmed' && (
                                <button
                                  type="button"
                                  className="icon-btn"
                                  title="确认这个共同词"
                                  aria-label="确认共同词"
                                  onClick={() =>
                                    void props.onUpdateRelationship({
                                      symbolAction: { id: sym.id, status: 'confirmed' },
                                    })
                                  }
                                >
                                  <Check size={12} />
                                </button>
                              )}
                              {sym.status !== 'deprecated' && (
                                <button
                                  type="button"
                                  className="icon-btn"
                                  title="停用这个共同词"
                                  aria-label="停用共同词"
                                  onClick={() =>
                                    void props.onUpdateRelationship({
                                      symbolAction: { id: sym.id, status: 'deprecated' },
                                    })
                                  }
                                >
                                  <X size={12} />
                                </button>
                              )}
                            </div>
                          </div>
                        ))}
                      </div>
                    </div>
                  )}
                </section>
              )}
              </div>
            )}

            {drawerTab === 'memory' && (
              <div className="companion-stack">
                <div className="companion-subtabs" role="tablist" aria-label="回忆视图">
                  {(
                    [
                      ['cards', `卡片盒 (${cards.length})`],
                      ['lexicon', `双语词表 (${lexicon?.entries.length ?? 0})`],
                      ['profile', '画像与里程碑'],
                      ['diary', `日记 (${diaries.length})`],
                    ] as const
                  ).map(([key, label]) => (
                    <button
                      key={key}
                      type="button"
                      role="tab"
                      aria-selected={memorySubTab === key}
                      className={`companion-diary-pill ${memorySubTab === key ? 'active' : ''}`}
                      onClick={() => setMemorySubTab(key)}
                    >
                      {label}
                    </button>
                  ))}
                </div>

                {memorySubTab === 'cards' && (
                  <div className="companion-stack">
                    <section className="companion-card">
                      <div className="companion-card-head">
                        <span>卡片盒检索（原文 + 当时思考 + 关联）</span>
                        <button
                          type="button"
                          className="btn btn-xs btn-ghost"
                          onClick={() => setShowNewCardForm((v) => !v)}
                        >
                          {showNewCardForm ? '收起' : '新建卡片'}
                        </button>
                      </div>
                      <div className="companion-inline-row">
                        <input
                          type="text"
                          className="companion-input-sm"
                          placeholder="输入中文/英文关键词（支持双语扩展与 1 跳扩散）…"
                          value={cardQuery}
                          onChange={(e) => setCardQuery(e.target.value)}
                          onKeyDown={(e) => {
                            if (e.key === 'Enter') void props.onSearchCards(cardQuery);
                          }}
                        />
                        <button
                          type="button"
                          className="btn btn-xs btn-primary"
                          onClick={() => void props.onSearchCards(cardQuery)}
                          disabled={busyAction === 'search_cards'}
                          aria-label="检索卡片"
                        >
                          <Search size={12} />
                        </button>
                        {cardSearchHits !== null && (
                          <button
                            type="button"
                            className="btn btn-xs btn-ghost"
                            onClick={() => {
                              setCardQuery('');
                              void props.onSearchCards('');
                            }}
                          >
                            清空
                          </button>
                        )}
                      </div>
                      {expandedQuery && expandedQuery.expandedTerms.length > 0 && (
                        <div className="companion-chip-row" aria-label="扩展检索词">
                          <span className="companion-chip-label">扩展词：</span>
                          {expandedQuery.expandedTerms.map((term) => (
                            <span key={term} className="companion-chip">
                              {term}
                            </span>
                          ))}
                        </div>
                      )}
                      {showNewCardForm && (
                        <form
                          className="companion-card-form"
                          onSubmit={(e) => void handleSubmitCard(e)}
                        >
                          <div className="companion-inline-row">
                            <select
                              className="companion-select-sm"
                              value={newCardKind}
                              onChange={(e) => setNewCardKind(e.target.value)}
                            >
                              <option value="episode">经历</option>
                              <option value="promise">约定</option>
                              <option value="preference">偏好</option>
                              <option value="insight">洞见</option>
                              <option value="shared_symbol">私密词</option>
                              <option value="repair">修复</option>
                            </select>
                            <input
                              type="text"
                              className="companion-input-sm"
                              placeholder="卡片标题…"
                              value={newCardTitle}
                              onChange={(e) => setNewCardTitle(e.target.value)}
                            />
                          </div>
                          <textarea
                            className="companion-textarea-sm"
                            rows={2}
                            placeholder="原始材料 / 原话摘录…"
                            value={newCardRaw}
                            onChange={(e) => setNewCardRaw(e.target.value)}
                          />
                          <textarea
                            className="companion-textarea-sm"
                            rows={2}
                            placeholder="当时的思考与感受（可选）…"
                            value={newCardThought}
                            onChange={(e) => setNewCardThought(e.target.value)}
                          />
                          <div className="companion-grid-2">
                            <input
                              type="text"
                              className="companion-input-sm"
                              placeholder="中文检索词（逗号分隔）"
                              value={newCardKwZh}
                              onChange={(e) => setNewCardKwZh(e.target.value)}
                            />
                            <input
                              type="text"
                              className="companion-input-sm"
                              placeholder="EN keywords (comma sep)"
                              value={newCardKwEn}
                              onChange={(e) => setNewCardKwEn(e.target.value)}
                            />
                          </div>
                          <button
                            type="submit"
                            className="btn btn-xs btn-primary"
                            disabled={busyAction === 'save_card'}
                          >
                            {busyAction === 'save_card' ? '保存中…' : '沉淀卡片'}
                          </button>
                        </form>
                      )}
                      <div className="companion-list">
                        {(() => {
                          const displayRows: Array<{
                            card: CompanionMemoryCard;
                            matchKind?: string;
                            viaReason?: string;
                          }> =
                            cardSearchHits !== null
                              ? cardSearchHits.map((h) => ({
                                  card: h.card,
                                  matchKind: h.matchKind,
                                  viaReason: h.viaReason,
                                }))
                              : cards.map((card) => ({ card }));
                          if (displayRows.length === 0) {
                            return (
                              <div className="companion-muted-empty">
                                {cardSearchHits !== null
                                  ? '未找到匹配卡片，试试换个表达或去双语词表补充同义词。'
                                  : '卡片盒还是空的，聊天后会慢慢沉淀原文与当时的思考。'}
                              </div>
                            );
                          }
                          return displayRows.map(({ card, matchKind, viaReason }) => (
                            <div
                              key={card.id}
                              className={`companion-list-item companion-card-row ${selectedCard?.id === card.id ? 'active' : ''}`}
                            >
                              <button
                                type="button"
                                className="companion-list-main companion-card-pick"
                                onClick={() => void props.onReadCard(card.id)}
                              >
                                <div className="companion-chip-row">
                                  <span className="companion-tag">{cardKindLabel(card.kind)}</span>
                                  {matchKind && (
                                    <span className="companion-match-badge">
                                      {matchKindLabel(matchKind)}
                                    </span>
                                  )}
                                  <span className="companion-list-title">
                                    {card.title || card.summary}
                                  </span>
                                </div>
                                {viaReason && (
                                  <span className="companion-list-sub">
                                    关联路径：{viaReason}
                                  </span>
                                )}
                              </button>
                              <div className="companion-list-actions">
                                <button
                                  type="button"
                                  className={`icon-btn ${card.pinned ? 'text-amber' : ''}`}
                                  onClick={() =>
                                    void props.onUpsertCard({
                                      ...card,
                                      pinned: !card.pinned,
                                    })
                                  }
                                  title={card.pinned ? '取消置顶' : '置顶卡片'}
                                  aria-label={card.pinned ? '取消置顶' : '置顶卡片'}
                                >
                                  <Pin size={12} />
                                </button>
                                <button
                                  type="button"
                                  className="icon-btn"
                                  disabled={!daemonStatus.connected || Boolean(busyAction)}
                                  onClick={() => void props.onDeleteCard(card.id)}
                                  title="删除卡片"
                                  aria-label="删除卡片"
                                >
                                  <Trash2 size={12} />
                                </button>
                              </div>
                            </div>
                          ));
                        })()}
                      </div>
                    </section>

                    {selectedCard && (
                      <section className="companion-card companion-card-detail">
                        <div className="companion-card-head">
                          <span>{selectedCard.title || selectedCard.id}</span>
                          <span className="companion-tag">{cardKindLabel(selectedCard.kind)}</span>
                        </div>
                        <div className="companion-detail-meta mono">
                          <span>id: {selectedCard.id}</span>
                          <span>情绪: {moodMeta(selectedCard.moodAtTime).label}</span>
                          <span>重要度: {selectedCard.importance}/5</span>
                        </div>
                        <div className="companion-detail-block">
                          <div className="companion-section-title">原始材料</div>
                          <div className="companion-md-box">
                            <MarkdownView content={selectedCard.rawMaterial || '_（无）_'} />
                          </div>
                        </div>
                        <div className="companion-detail-block">
                          <div className="companion-section-title">当时的思考</div>
                          <blockquote className="companion-thought">
                            {selectedCard.thoughtAtTime || '（未记录当时的思考）'}
                          </blockquote>
                        </div>
                        {(selectedCard.keywordsZh.length > 0 ||
                          selectedCard.keywordsEn.length > 0) && (
                          <div className="companion-chip-row">
                            {selectedCard.keywordsZh.map((kw) => (
                              <span key={`zh-${kw}`} className="companion-chip">
                                {kw}
                              </span>
                            ))}
                            {selectedCard.keywordsEn.map((kw) => (
                              <span key={`en-${kw}`} className="companion-chip mono">
                                {kw}
                              </span>
                            ))}
                          </div>
                        )}
                        {(selectedCard.links.length > 0 ||
                          (selectedCard.backlinks && selectedCard.backlinks.length > 0)) && (
                          <div className="companion-links-box">
                            <div className="companion-section-title">
                              <Link2 size={12} /> 显式关联与反向引用
                            </div>
                            <div className="companion-chip-row">
                              {selectedCard.links.map((lk, idx) => (
                                <button
                                  key={`out-${lk.to}-${idx}`}
                                  type="button"
                                  className="companion-link-chip"
                                  onClick={() => void handleOpenTarget(lk.to)}
                                  title={lk.reason || lk.to}
                                >
                                  → {cardLinkRelLabel(lk.rel)}：{lk.to}
                                </button>
                              ))}
                              {selectedCard.backlinks?.map((bl, idx) => (
                                <button
                                  key={`in-${bl.fromId}-${idx}`}
                                  type="button"
                                  className="companion-link-chip backlink"
                                  onClick={() => void handleOpenTarget(bl.fromId)}
                                  title={bl.reason || bl.fromId}
                                >
                                  ← {cardLinkRelLabel(bl.rel)}：{bl.fromId}
                                </button>
                              ))}
                            </div>
                          </div>
                        )}
                      </section>
                    )}
                  </div>
                )}

                {memorySubTab === 'lexicon' && (
                  <div className="companion-stack">
                    <section className="companion-card">
                      <div className="companion-card-head">
                        <span>受控中英双语词表</span>
                        <div className="companion-inline-actions">
                          <button
                            type="button"
                            className={`btn btn-xs ${lexiconMaintenanceDue ? 'btn-primary' : 'btn-ghost'}`}
                            onClick={() => void props.onMaintainLexicon()}
                            disabled={busyAction === 'maintain_lexicon'}
                          >
                            <RefreshCw size={11} />
                            <span>{lexiconMaintenanceDue ? '建议维护' : '立即维护'}</span>
                          </button>
                          <button
                            type="button"
                            className="btn btn-xs btn-ghost"
                            onClick={() => void props.onRollbackLexicon()}
                            disabled={busyAction === 'rollback_lexicon'}
                            title="回滚至上一次维护前的备份"
                          >
                            <RotateCcw size={11} />
                            <span>回滚</span>
                          </button>
                        </div>
                      </div>
                      <div className="companion-mode-pills">
                        {(['all', 'core', 'topic', 'personal'] as const).map((layer) => (
                          <button
                            key={layer}
                            type="button"
                            className={`companion-diary-pill ${lexLayerFilter === layer ? 'active' : ''}`}
                            onClick={() => setLexLayerFilter(layer)}
                          >
                            {layer === 'all' ? '全部' : lexiconLayerLabel(layer)}
                          </button>
                        ))}
                      </div>
                      <form
                        className="companion-card-form"
                        onSubmit={(e) => void handleSubmitLexicon(e)}
                      >
                        <div className="companion-inline-row">
                          <select
                            className="companion-select-sm"
                            value={lexLayer}
                            onChange={(e) =>
                              setLexLayer(e.target.value === 'personal' ? 'personal' : 'topic')
                            }
                          >
                            <option value="topic">主题层</option>
                            <option value="personal">私密层</option>
                          </select>
                          <input
                            type="text"
                            className="companion-input-sm"
                            placeholder="规范概念名，如 burnout"
                            value={lexCanonical}
                            onChange={(e) => setLexCanonical(e.target.value)}
                          />
                        </div>
                        <div className="companion-grid-2">
                          <input
                            type="text"
                            className="companion-input-sm"
                            placeholder="中文词（逗号分隔）"
                            value={lexZh}
                            onChange={(e) => setLexZh(e.target.value)}
                          />
                          <input
                            type="text"
                            className="companion-input-sm"
                            placeholder="EN terms (comma sep)"
                            value={lexEn}
                            onChange={(e) => setLexEn(e.target.value)}
                          />
                        </div>
                        <button
                          type="submit"
                          className="btn btn-xs btn-primary"
                          disabled={busyAction === 'save_lexicon'}
                        >
                          新增/合并词条
                        </button>
                      </form>
                      <div className="companion-list companion-lex-list">
                        {(lexicon?.entries ?? [])
                          .filter((e) => lexLayerFilter === 'all' || e.layer === lexLayerFilter)
                          .slice(0, 80)
                          .map((entry) => (
                            <div key={entry.id} className="companion-list-item companion-lex-item">
                              <div className="companion-list-main">
                                <div className="companion-chip-row">
                                  <span className="companion-tag">
                                    {lexiconLayerLabel(entry.layer)}
                                  </span>
                                  <span className="companion-list-title mono">
                                    {entry.canonical}
                                  </span>
                                  <span className="companion-tl-time mono">
                                    命中 {entry.hitCount}
                                  </span>
                                </div>
                                <span className="companion-list-sub">
                                  {[...entry.zh, ...entry.en].join(' · ')}
                                </span>
                              </div>
                              {entry.layer !== 'core' && (
                                <button
                                  type="button"
                                  className="icon-btn"
                                  disabled={!daemonStatus.connected || Boolean(busyAction)}
                                  onClick={() => void props.onDeleteLexicon(entry.id)}
                                  aria-label="删除词条"
                                >
                                  <Trash2 size={12} />
                                </button>
                              )}
                            </div>
                          ))}
                      </div>
                    </section>

                    <section className="companion-card">
                      <div className="companion-card-head">
                        <span>近期检索零命中（{grepMisses.length}）</span>
                      </div>
                      {grepMisses.length === 0 ? (
                        <div className="companion-muted-empty">暂无零命中查询。</div>
                      ) : (
                        <div className="companion-list">
                          {grepMisses.slice(0, 20).map((m, idx) => (
                            <div key={`${m.timestampMs}-${idx}`} className="companion-list-item">
                              <div className="companion-list-main">
                                <span className="companion-list-text">{m.query}</span>
                                <span className="companion-list-sub mono">
                                  {m.tokens.join(', ')} · {m.scope}
                                </span>
                              </div>
                            </div>
                          ))}
                        </div>
                      )}
                    </section>
                  </div>
                )}

                {memorySubTab === 'profile' && (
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
                        <span>情景记忆（兼容列表 · {episodes.length}）</span>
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
                            if (!newMemSummary.trim()) {
                              props.onShowToast?.('请先输入记忆内容');
                              return;
                            }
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
                          <div className="companion-muted-empty">
                            还没有沉淀记忆，多聊聊就会慢慢记下来。
                          </div>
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
                                  disabled={!daemonStatus.connected || Boolean(busyAction)}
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
                            if (!msTitle.trim()) {
                              props.onShowToast?.('请先填写里程碑标题');
                              return;
                            }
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
                              disabled={!daemonStatus.connected || Boolean(busyAction)}
                              onClick={() => void props.onDeleteMilestone(m.id)}
                              aria-label="删除里程碑"
                            >
                              <Trash2 size={12} />
                            </button>
                          </div>
                        ))}
                      </div>
                    </section>
                  </div>
                )}

                {memorySubTab === 'diary' && (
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
                      <div className="companion-muted-empty">
                        还没有日记，点右上角让 {companionName} 写一篇吧。
                      </div>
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
                )}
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
                              disabled={!daemonStatus.connected || Boolean(busyAction)}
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

                {snapshot?.lifeState.pad && (
                  <section className="companion-card">
                    <div className="companion-card-head">
                      <span>连续心境（PAD）</span>
                      <span className="companion-tag mono">
                        {snapshot.lifeState.consecutiveIgnoredProactives
                          ? `退让 ${snapshot.lifeState.consecutiveIgnoredProactives}`
                          : '正常'}
                      </span>
                    </div>
                    <div className="companion-meter-list">
                      {(
                        [
                          ['P 愉悦度', snapshot.lifeState.pad.p],
                          ['A 唤醒度', snapshot.lifeState.pad.a],
                          ['D 掌控感', snapshot.lifeState.pad.d],
                        ] as const
                      ).map(([label, val]) => (
                        <div key={label} className="companion-meter-row">
                          <span className="companion-meter-label">{label}</span>
                          <progress
                            className="companion-meter"
                            max={100}
                            value={padToMeterPercent(val)}
                          />
                          <span className="companion-meter-val mono">{val.toFixed(2)}</span>
                        </div>
                      ))}
                    </div>
                  </section>
                )}

                {snapshot?.lifeState.drives && (
                  <section className="companion-card">
                    <div className="companion-card-head">
                      <span>五维内驱力稳态</span>
                    </div>
                    <div className="companion-meter-list">
                      {DRIVE_KEYS.map((key) => {
                        const val = snapshot.lifeState.drives![key];
                        const pct = unitToMeterPercent(val);
                        return (
                          <div key={key} className="companion-meter-row">
                            <span className="companion-meter-label">{driveLabel(key)}</span>
                            <progress className="companion-meter" max={100} value={pct} />
                            <span className="companion-meter-val mono">{pct}%</span>
                          </div>
                        );
                      })}
                    </div>
                  </section>
                )}

                {snapshot?.relationship && (
                  <section className="companion-card">
                    <div className="companion-card-head">
                      <span>当前陪伴策略与双轨理解</span>
                      <span className="companion-tag">
                        {supportModeLabel(snapshot.relationship.supportMode)}
                      </span>
                    </div>
                    <div className="companion-dual-grid">
                      <div className="companion-dual-row">
                        <span className="text-muted">近况事实</span>
                        <span>
                          {snapshot.relationship.userState.factualState || '暂未提取具体近况'}
                        </span>
                      </div>
                      <div className="companion-dual-row">
                        <span className="text-muted">深层心绪</span>
                        <span>
                          {snapshot.relationship.userState.personalAffectState ||
                            '暂未观察到明显情绪牵挂'}
                        </span>
                      </div>
                      {snapshot.relationship.userState.latestEcpe.emotion && (
                        <div className="companion-dual-row">
                          <span className="text-muted">情绪归因</span>
                          <span>
                            {snapshot.relationship.userState.latestEcpe.emotion}
                            {snapshot.relationship.userState.latestEcpe.cause
                              ? ` ← ${snapshot.relationship.userState.latestEcpe.cause}`
                              : ''}
                          </span>
                        </div>
                      )}
                    </div>
                  </section>
                )}

                {snapshot?.lifeState.innerThoughts &&
                  snapshot.lifeState.innerThoughts.length > 0 && (
                    <section className="companion-card">
                      <div className="companion-card-head">
                        <span>内心独白池（{snapshot.lifeState.innerThoughts.length}）</span>
                      </div>
                      <div className="companion-list">
                        {snapshot.lifeState.innerThoughts.slice(0, 6).map((t, idx) => (
                          <div key={t.id || idx} className="companion-list-item">
                            <div className="companion-list-main">
                              <div className="companion-chip-row">
                                <span className="companion-tag">{t.source}</span>
                                <span className="companion-tl-time mono">
                                  紧急 {unitToMeterPercent(t.urgency)}%
                                </span>
                              </div>
                              <span className="companion-list-text">{t.content}</span>
                            </div>
                          </div>
                        ))}
                      </div>
                    </section>
                  )}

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

      {webPetOpen && (
        <aside className="companion-web-pet" aria-label="伴侣迷你桌宠">
          <div className="pet-header">
            <div className="pet-header-left">
              <span className="pet-name">{companionName}</span>
              <span className={`companion-mood-pill ${mood.toneClass}`}>{mood.label}</span>
            </div>
            <button
              type="button"
              className="icon-btn"
              onClick={() => props.onToggleWebPet?.()}
              title="关闭迷你桌宠"
              aria-label="关闭迷你桌宠"
            >
              <X size={12} />
            </button>
          </div>
          <div className="pet-stage-wrap">
            <CompanionAvatarStage
              name={companionName}
              kind={snapshot?.persona.avatar?.kind || '2d'}
              size="compact"
              mood={snapshot?.lifeState.mood}
              expressionTag={snapshot?.lifeState.expressionTag}
              pad={snapshot?.lifeState.pad}
              speaking={Boolean(speakingMessageId)}
              mouthLevel={mouthLevel}
              loadedAsset={loadedAvatarAsset}
              onPet={() =>
                setPetStatusHint(petReactionLine(companionName, snapshot?.lifeState.mood))
              }
            />
          </div>
          <div className="pet-bubble">
            <span className="pet-bubble-text">
              {petStatusHint ||
                snapshot?.lifeState.innerThought ||
                snapshot?.lifeState.currentActivity ||
                '陪在你身边。'}
            </span>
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
