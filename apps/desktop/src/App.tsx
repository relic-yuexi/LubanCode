import { useCallback, useEffect, useMemo, useReducer, useRef, useState } from 'react';
import {
  computeUnifiedInbox,
  createInitialStudioState,
  ensureThreadResumedBeforeTurn,
  extractAssistantApprovals,
  extractContextFromSummary,
  extractRemoteApprovals,
  formatPromptWithFileAttachments,
  groupWorkspacesAndThreads,
  makeClientOperationId,
  mapHistoryItemsToStream,
  parseInitialPaneTarget,
  studioReducer,
} from './lib/state';
import { buildRemoteTurnStartRequest, remoteStreamKey } from './lib/remoteStream';
import {
  buildTurnImagePayload,
  processImageFile,
  resolveTurnTextWithImages,
  validateAddingImages,
} from './lib/images';
import { listen } from '@tauri-apps/api/event';
import { filterDevThreads, filterDevWorkspaces } from './lib/companion';
import {
  speakCompanionText,
  startSpeechRecognition,
  type RecognizerHandle,
  type SpeakHandle,
} from './lib/voice';
import { detectBrowserPlatform, hasAnyUpdate } from './lib/updates';
import { isTauriRuntime } from './transport/tauriTransport';
import type { SwitcherItem } from './lib/switcher';
import { createStudioTransport, type StudioTransport } from './transport';
import type {
  ActiveThreadEntry,
  AppMode,
  ApprovalModeValue,
  ChannelAccount,
  CliUpdateApplyResult,
  CompanionCardSearchHit,
  CompanionDiarySummary,
  CompanionDrawerTab,
  CompanionEpisode,
  CompanionExpandedQuery,
  CompanionGrepMiss,
  CompanionLexiconEntry,
  CompanionLexiconReport,
  CompanionLexiconStore,
  CompanionLoadedAvatarAsset,
  CompanionMemoryCard,
  CompanionMilestone,
  CompanionRelationshipState,
  CompanionSnapshot,
  CompanionStudyDetail,
  CompanionStudyDoc,
  CompanionTimelineEvent,
  ConfigStatus,
  DiffTable,
  DraftFileAttachment,
  ExperimentJob,
  ExternalTarget,
  GatewayServiceStatus,
  IdeaCardRecord,
  IdeaCounts,
  InspectorTab,
  NodeSummary,
  PaneId,
  PendingAssistantApproval,
  PendingPermissionRequest,
  PendingRemoteApproval,
  PendingUserAsk,
  RemoteSessionBinding,
  SplitMode,
  StreamItem,
  StudioAppInfo,
  TaskSummary,
  ThemeMode,
  ThreadSummary,
  UpdateCheckReport,
  WorkspaceInspectResult,
  WorkspaceListedFile,
  WorkspaceSummary,
} from './types';
import { Sidebar } from './components/Sidebar';
import { StudioPane } from './components/StudioPane';
import { InspectorPanel } from './components/InspectorPanel';
import { QuickSwitcher } from './components/QuickSwitcher';
import { AddProjectModal, ConnectionModal } from './components/Modals';
import { CompanionView } from './components/CompanionView';
import { UpdateModal } from './components/UpdateModal';

const PREFS_KEY = 'lubancode.studio.prefs.v2';
const LEGACY_PREFS_KEY = 'lubancode.studio.prefs.v1';

interface StoredPrefs {
  theme?: ThemeMode;
  appMode?: AppMode;
  showContextRing?: boolean;
  sidebarCollapsed?: boolean;
  inspectorOpen?: boolean;
  inspectorTab?: InspectorTab;
  splitMode?: SplitMode;
  approvalMode?: ApprovalModeValue;
  reasoningEffort?: string;
  binaryPath?: string;
}

function loadPrefs(): StoredPrefs {
  try {
    const raw = localStorage.getItem(PREFS_KEY);
    if (raw) {
      const parsed = JSON.parse(raw);
      return parsed && typeof parsed === 'object' ? (parsed as StoredPrefs) : {};
    }
    const legacyRaw = localStorage.getItem(LEGACY_PREFS_KEY);
    if (legacyRaw) {
      const legacy = JSON.parse(legacyRaw);
      if (legacy && typeof legacy === 'object' && (legacy as StoredPrefs).theme) {
        // Migrate theme preference only so upgraded users land on the clean 2-column layout.
        return { theme: (legacy as StoredPrefs).theme };
      }
    }
    return {};
  } catch {
    return {};
  }
}

function savePrefs(prefs: StoredPrefs): void {
  try {
    localStorage.setItem(PREFS_KEY, JSON.stringify(prefs));
  } catch {
    // ignore storage quota errors
  }
}

export function App() {
  const initialPrefs = useMemo(() => loadPrefs(), []);
  const initialTarget = useMemo(
    () =>
      typeof window !== 'undefined' ? parseInitialPaneTarget(window.location.search) : {},
    [],
  );

  const [state, dispatch] = useReducer(studioReducer, undefined, () =>
    createInitialStudioState(initialPrefs, initialTarget),
  );

  const transportRef = useRef<StudioTransport | null>(null);
  if (!transportRef.current) {
    transportRef.current = createStudioTransport();
  }
  const transport = transportRef.current;
  const isTauri = transport.kind === 'tauri';

  const [switcherOpen, setSwitcherOpen] = useState(false);
  const [addProjectOpen, setAddProjectOpen] = useState(false);
  const [connModalOpen, setConnModalOpen] = useState(false);
  const [binaryPath, setBinaryPath] = useState<string>(initialPrefs.binaryPath || '');
  const [connecting, setConnecting] = useState<boolean>(true);
  const [remoteFullResults, setRemoteFullResults] = useState<Record<string, string>>({});
  const [toast, setToast] = useState<string | null>(null);
  const [ideas, setIdeas] = useState<IdeaCardRecord[]>([]);
  const [ideaCounts, setIdeaCounts] = useState<IdeaCounts>({
    pending: 0,
    snoozed: 0,
    accepted: 0,
    dismissed: 0,
    expired: 0,
  });

  // Companion Mode state (dedicated single companion)
  const [appMode, setAppMode] = useState<AppMode>(
    initialPrefs.appMode === 'companion' ? 'companion' : 'dev',
  );
  const [companionSnapshot, setCompanionSnapshot] = useState<CompanionSnapshot | null>(null);
  const [companionThreadId, setCompanionThreadId] = useState<string>('');
  const [companionEpisodes, setCompanionEpisodes] = useState<CompanionEpisode[]>([]);
  const [companionCards, setCompanionCards] = useState<CompanionMemoryCard[]>([]);
  const [companionCardSearchHits, setCompanionCardSearchHits] = useState<
    CompanionCardSearchHit[] | null
  >(null);
  const [companionExpandedQuery, setCompanionExpandedQuery] =
    useState<CompanionExpandedQuery | null>(null);
  const [selectedCompanionCard, setSelectedCompanionCard] = useState<CompanionMemoryCard | null>(
    null,
  );
  const [companionLexicon, setCompanionLexicon] = useState<CompanionLexiconStore | null>(null);
  const [companionGrepMisses, setCompanionGrepMisses] = useState<CompanionGrepMiss[]>([]);
  const [companionLexiconDue, setCompanionLexiconDue] = useState<boolean>(false);
  const [companionMilestones, setCompanionMilestones] = useState<CompanionMilestone[]>([]);
  const [companionProfileMd, setCompanionProfileMd] = useState<string>('');
  const [companionDiaries, setCompanionDiaries] = useState<CompanionDiarySummary[]>([]);
  const [selectedDiary, setSelectedDiary] = useState<{ date: string; content: string } | null>(
    null,
  );
  const [companionStudyDocs, setCompanionStudyDocs] = useState<CompanionStudyDoc[]>([]);
  const [selectedStudy, setSelectedStudy] = useState<CompanionStudyDetail | null>(null);
  const [companionTimeline, setCompanionTimeline] = useState<CompanionTimelineEvent[]>([]);
  const [companionDrawerOpen, setCompanionDrawerOpen] = useState<boolean>(false);
  const [companionDrawerTab, setCompanionDrawerTab] = useState<CompanionDrawerTab>('soul');
  const [companionDraft, setCompanionDraft] = useState<string>('');
  const [companionProactiveBanner, setCompanionProactiveBanner] = useState<{
    message: string;
    mood: string;
    timestampMs: number;
  } | null>(null);
  const [companionUnread, setCompanionUnread] = useState<boolean>(false);
  const [companionBusy, setCompanionBusy] = useState<string | null>(null);
  const [companionStageOpen, setCompanionStageOpen] = useState<boolean>(true);
  const [webPetOpen, setWebPetOpen] = useState<boolean>(false);
  const [loadedAvatarAsset, setLoadedAvatarAsset] = useState<CompanionLoadedAvatarAsset | null>(
    null,
  );
  const [avatarPreviewOverride, setAvatarPreviewOverride] = useState<{
    kind: string;
    modelPath: string;
  } | null>(null);
  const petOpeningRef = useRef<boolean>(false);
  const [speakingMessageId, setSpeakingMessageId] = useState<string | null>(null);
  const [mouthLevel, setMouthLevel] = useState<number>(0);
  const [voiceListening, setVoiceListening] = useState<boolean>(false);
  const [appInfo, setAppInfo] = useState<StudioAppInfo | null>(null);
  const [updateModalOpen, setUpdateModalOpen] = useState<boolean>(false);
  const [updateReport, setUpdateReport] = useState<UpdateCheckReport | null>(null);
  const [updateChecking, setUpdateChecking] = useState<boolean>(false);
  const [updateError, setUpdateError] = useState<string | null>(null);
  const [includePrerelease, setIncludePrerelease] = useState<boolean>(true);
  const [cliUpdating, setCliUpdating] = useState<boolean>(false);
  const [cliUpdateResult, setCliUpdateResult] = useState<CliUpdateApplyResult | null>(null);
  const [devJumpRequest, setDevJumpRequest] = useState<{
    threadId: string;
    itemId: string;
    nonce: number;
  } | null>(null);
  const [companionJumpRequest, setCompanionJumpRequest] = useState<{
    itemId: string;
    nonce: number;
  } | null>(null);
  const [deepSearchingThreads, setDeepSearchingThreads] = useState<boolean>(false);
  const autoCheckedUpdatesRef = useRef<boolean>(false);
  const studioVersion =
    appInfo?.version || (typeof __STUDIO_VERSION__ === 'string' ? __STUDIO_VERSION__ : '0.1.4');
  const studioPlatform = appInfo?.platform || detectBrowserPlatform();

  const appModeRef = useRef(appMode);
  appModeRef.current = appMode;
  const companionNameRef = useRef('林汐');
  companionNameRef.current = companionSnapshot?.persona.name || '林汐';
  const companionSnapshotRef = useRef(companionSnapshot);
  companionSnapshotRef.current = companionSnapshot;
  const companionThreadIdRef = useRef(companionThreadId);
  companionThreadIdRef.current = companionThreadId;
  const selectedStudyDocIdRef = useRef<string>('');
  selectedStudyDocIdRef.current = selectedStudy?.doc.docId || '';
  const speakHandleRef = useRef<SpeakHandle | null>(null);
  const recHandleRef = useRef<RecognizerHandle | null>(null);
  const lastAutoSpokenIdRef = useRef<string>('');
  const wasCompanionRunningRef = useRef<boolean>(false);

  const binaryPathRef = useRef(binaryPath);
  binaryPathRef.current = binaryPath;

  const showToast = useCallback((msg: string) => {
    setToast(msg);
    setTimeout(() => {
      setToast((cur) => (cur === msg ? null : cur));
    }, 3500);
  }, []);

  const stopCompanionSpeaking = useCallback(() => {
    speakHandleRef.current?.stop();
    speakHandleRef.current = null;
    setSpeakingMessageId(null);
    setMouthLevel(0);
  }, []);

  const speakCompanionMessage = useCallback(
    (
      messageId: string,
      text: string,
      overrideAvatar?: {
        voiceProvider?: string;
        voiceId?: string;
        ttsModel?: string;
        ttsSpeed?: number;
      },
    ) => {
      const av = {
        ...(companionSnapshotRef.current?.persona.avatar ?? {}),
        ...(overrideAvatar ?? {}),
      };
      if (!text.trim() || av.voiceProvider === 'off') return;
      stopCompanionSpeaking();
      setSpeakingMessageId(messageId);
      speakHandleRef.current = speakCompanionText({
        text,
        provider: av.voiceProvider || 'browser',
        voiceId: av.voiceId,
        model: av.ttsModel,
        speed: av.ttsSpeed,
        transport,
        onMouthLevel: (lvl) => setMouthLevel(lvl),
        onDone: () => {
          setSpeakingMessageId(null);
          setMouthLevel(0);
          speakHandleRef.current = null;
        },
        onError: (msg) => showToast(msg),
      });
    },
    [showToast, stopCompanionSpeaking, transport],
  );

  const toggleCompanionVoiceInput = useCallback(() => {
    if (voiceListening) {
      recHandleRef.current?.stop();
      recHandleRef.current = null;
      setVoiceListening(false);
      return;
    }
    const av = companionSnapshotRef.current?.persona.avatar;
    setVoiceListening(true);
    recHandleRef.current = startSpeechRecognition({
      provider: av?.asrProvider || 'browser',
      language: 'zh-CN',
      model: av?.asrModel,
      transport,
      onInterim: (t) => setCompanionDraft(t),
      onFinal: (t) => setCompanionDraft((cur) => (cur ? `${cur} ${t}` : t)),
      onError: (msg) => showToast(msg),
      onEnd: () => {
        setVoiceListening(false);
        recHandleRef.current = null;
      },
    });
  }, [showToast, transport, voiceListening]);

  const activeAvatarKind =
    avatarPreviewOverride?.kind ?? companionSnapshot?.persona.avatar?.kind ?? '';
  const activeAvatarPath =
    avatarPreviewOverride?.modelPath ?? companionSnapshot?.persona.avatar?.modelPath ?? '';

  useEffect(() => {
    if (
      (activeAvatarKind !== 'custom_2d' && activeAvatarKind !== 'live2d') ||
      !activeAvatarPath.trim() ||
      !transport.readLocalAvatarAsset
    ) {
      setLoadedAvatarAsset(null);
      return;
    }
    let cancelled = false;
    void transport
      .readLocalAvatarAsset(activeAvatarPath.trim())
      .then((asset) => {
        if (!cancelled) setLoadedAvatarAsset(asset);
      })
      .catch(() => {
        if (!cancelled) setLoadedAvatarAsset(null);
      });
    return () => {
      cancelled = true;
    };
  }, [activeAvatarKind, activeAvatarPath, transport]);

  useEffect(() => {
    if (!isTauriRuntime()) return;
    let active = true;
    let unlistenFn: (() => void) | null = null;
    void listen('luban://companion-focus', () => {
      if (active) setAppMode('companion');
    })
      .then((fn) => {
        unlistenFn = fn;
      })
      .catch(() => undefined);
    return () => {
      active = false;
      unlistenFn?.();
    };
  }, []);

  useEffect(() => {
    const runtime = companionThreadId ? state.threadData[companionThreadId] : undefined;
    const isRunning = Boolean(runtime?.running);
    const wasRunning = wasCompanionRunningRef.current;
    wasCompanionRunningRef.current = isRunning;
    if (
      wasRunning &&
      !isRunning &&
      appMode === 'companion' &&
      companionSnapshot?.persona.avatar?.autoSpeak &&
      runtime?.items?.length
    ) {
      for (let i = runtime.items.length - 1; i >= 0; i--) {
        const it = runtime.items[i];
        if (it.kind === 'assistant' && it.text && it.id !== lastAutoSpokenIdRef.current) {
          lastAutoSpokenIdRef.current = it.id;
          speakCompanionMessage(it.id, it.text);
          break;
        }
      }
    }
  }, [
    appMode,
    companionSnapshot?.persona.avatar?.autoSpeak,
    companionThreadId,
    speakCompanionMessage,
    state.threadData,
  ]);

  const syncIdeas = useCallback(async () => {
    try {
      const res = await transport.rpc<{ items?: IdeaCardRecord[]; counts?: IdeaCounts }>(
        'idea/list',
        { status: 'visible', limit: 50 },
      );
      setIdeas(res.items ?? []);
      if (res.counts) setIdeaCounts(res.counts);
    } catch {
      // ignore if daemon doesn't expose idea/* yet
    }
  }, [transport]);

  // Keep DOM data-theme & localStorage in sync
  useEffect(() => {
    document.documentElement.setAttribute('data-theme', state.theme);
    savePrefs({
      theme: state.theme,
      appMode,
      showContextRing: state.showContextRing,
      sidebarCollapsed: state.sidebarCollapsed,
      inspectorOpen: state.inspectorOpen,
      inspectorTab: state.inspectorTab,
      splitMode: state.splitMode,
      approvalMode: state.composerApprovalMode.primary,
      reasoningEffort: state.composerReasoningEffort.primary || undefined,
      binaryPath: binaryPath || undefined,
    });
  }, [
    appMode,
    binaryPath,
    state.theme,
    state.showContextRing,
    state.sidebarCollapsed,
    state.inspectorOpen,
    state.inspectorTab,
    state.splitMode,
    state.composerApprovalMode.primary,
    state.composerReasoningEffort.primary,
  ]);

  // Global Cmd/Ctrl+K shortcut
  useEffect(() => {
    const onKey = (e: KeyboardEvent) => {
      if ((e.metaKey || e.ctrlKey) && e.key.toLowerCase() === 'k') {
        e.preventDefault();
        setSwitcherOpen((v) => !v);
      }
    };
    window.addEventListener('keydown', onKey);
    return () => window.removeEventListener('keydown', onKey);
  }, []);

  const syncWorkspaceInspect = useCallback(
    async (workspaceKey?: string, path?: string) => {
      if (!workspaceKey && !path) return;
      try {
        const res = await transport.rpc<WorkspaceInspectResult>('workspace/inspect', {
          ...(workspaceKey ? { workspaceKey } : {}),
          ...(path ? { path } : {}),
        });
        const key = workspaceKey || res.workspaceKey || path || '';
        if (key && res) {
          dispatch({ type: 'SET_WORKSPACE_INSPECT', workspaceKey: key, inspect: res });
        }
      } catch {
        // non-fatal
      }
    },
    [transport],
  );

  const stateRef = useRef(state);
  stateRef.current = state;

  const hydrateThread = useCallback(
    async (threadId: string, opts?: { background?: boolean; externalActiveOverride?: boolean }) => {
      if (!threadId) return;
      if (opts?.background) {
        const cur = stateRef.current;
        if (cur.threadData[threadId]?.running || cur.activeThreads[threadId]?.turnRunning) {
          return;
        }
      }
      try {
        const res = await transport.rpc<{
          threadId?: string;
          sourceFormat?: string;
          lastSeq?: number;
          items?: unknown[];
          contextSummary?: unknown;
        }>('thread/read', { threadId, lastSeq: 0 });
        const cur = stateRef.current;
        const threadMeta = cur.threads.find((t) => t.threadId === threadId);
        const externalActive =
          opts?.externalActiveOverride ??
          Boolean((threadMeta?.externalActive || threadMeta?.locked) && !cur.activeThreads[threadId]);
        const items = Array.isArray(res.items)
          ? mapHistoryItemsToStream(threadId, res.items, { externalActive })
          : [];
        const context = extractContextFromSummary(res.contextSummary);
        dispatch({
          type: 'HYDRATE_THREAD_HISTORY',
          threadId,
          lastSeq: typeof res.lastSeq === 'number' ? res.lastSeq : 0,
          sourceFormat: res.sourceFormat,
          items,
          context,
          background: opts?.background,
        });
      } catch {
        // ignore if thread is brand new or unavailable
      }
    },
    [transport],
  );

  const hydrateRemoteStream = useCallback(
    async (nodeId: string, sessionId: string) => {
      if (!nodeId || !sessionId) return;
      try {
        const res = await transport.rpc<Record<string, unknown>>('remote/stream/read', {
          nodeId,
          sessionId,
          afterUiSeq: 0,
        });
        dispatch({ type: 'INGEST_REMOTE_STREAM', payload: res });
      } catch {
        // non-fatal
      }
    },
    [transport],
  );

  const liveSyncInFlightRef = useRef(false);
  const syncLiveThreadsAndPanes = useCallback(async () => {
    if (liveSyncInFlightRef.current) return;
    if (!stateRef.current.daemonStatus.connected) return;
    if (typeof document !== 'undefined' && document.visibilityState === 'hidden') return;

    liveSyncInFlightRef.current = true;
    try {
      const settled = await Promise.allSettled([
        transport.rpc<{ threads?: ThreadSummary[] }>('thread/list', { scope: 'all', limit: 200 }),
        transport.rpc<{ threads?: ActiveThreadEntry[] }>('thread/active', {}),
        transport.rpc<{
          workspaces?: WorkspaceSummary[];
          hiddenWorkspaceKeys?: string[];
          hiddenWorkspacePaths?: string[];
        }>('workspace/list', {}),
      ]);

      const threadListSnap =
        settled[0].status === 'fulfilled' ? settled[0].value : null;
      const activeSnap =
        settled[1].status === 'fulfilled' ? settled[1].value : null;
      const wsSnap =
        settled[2].status === 'fulfilled' ? settled[2].value : null;

      if (wsSnap?.workspaces) {
        const prevWs = stateRef.current.workspaces;
        const nextWs = wsSnap.workspaces;
        const nextHiddenKeys = wsSnap.hiddenWorkspaceKeys;
        const nextHiddenPaths = wsSnap.hiddenWorkspacePaths;
        const prevHiddenKeys = stateRef.current.hiddenWorkspaceKeys;
        const prevHiddenPaths = stateRef.current.hiddenWorkspacePaths;
        const hiddenChanged =
          (Array.isArray(nextHiddenKeys) &&
            (nextHiddenKeys.length !== prevHiddenKeys.length ||
              nextHiddenKeys.some((k, i) => k !== prevHiddenKeys[i]))) ||
          (Array.isArray(nextHiddenPaths) &&
            (nextHiddenPaths.length !== prevHiddenPaths.length ||
              nextHiddenPaths.some((p, i) => p !== prevHiddenPaths[i])));
        const wsChanged =
          hiddenChanged ||
          prevWs.length !== nextWs.length ||
          prevWs.some(
            (w, idx) =>
              w.workspaceKey !== nextWs[idx]?.workspaceKey ||
              w.displayName !== nextWs[idx]?.displayName ||
              w.branch !== nextWs[idx]?.branch ||
              w.dirtyCount !== nextWs[idx]?.dirtyCount,
          );
        if (wsChanged) {
          dispatch({
            type: 'SET_WORKSPACES',
            workspaces: nextWs,
            hiddenWorkspaceKeys: nextHiddenKeys,
            hiddenWorkspacePaths: nextHiddenPaths,
          });
        }
      }
      if (activeSnap?.threads) {
        dispatch({ type: 'SET_ACTIVE_THREADS', active: activeSnap.threads });
      }
      if (threadListSnap?.threads) {
        dispatch({ type: 'SET_THREADS', threads: threadListSnap.threads });
      }

      const latestThreads = threadListSnap?.threads ?? stateRef.current.threads;
      const activeMap = new Set(
        (activeSnap?.threads ?? Object.values(stateRef.current.activeThreads)).map(
          (a) => a.threadId,
        ),
      );
      const cur = stateRef.current;
      const openThreadIds = new Set<string>();
      if (cur.panes.primary.targetType === 'local' && cur.panes.primary.threadId) {
        openThreadIds.add(cur.panes.primary.threadId);
      }
      if (
        cur.splitMode === 'split' &&
        cur.panes.secondary.targetType === 'local' &&
        cur.panes.secondary.threadId
      ) {
        openThreadIds.add(cur.panes.secondary.threadId);
      }

      await Promise.all(
        Array.from(openThreadIds).map((tid) => {
          const tMeta = latestThreads.find((t) => t.threadId === tid);
          const extActive = Boolean((tMeta?.externalActive || tMeta?.locked) && !activeMap.has(tid));
          return hydrateThread(tid, {
            background: true,
            externalActiveOverride: extActive,
          });
        }),
      );
    } finally {
      liveSyncInFlightRef.current = false;
    }
  }, [hydrateThread, transport]);

  const syncAllSnapshots = useCallback(async () => {
    const settled = await Promise.allSettled([
      transport.rpc<Record<string, unknown>>('assistant/status', {}),
      transport.rpc<{
        workspaces?: WorkspaceSummary[];
        hiddenWorkspaceKeys?: string[];
        hiddenWorkspacePaths?: string[];
      }>('workspace/list', {}),
      transport.rpc<{ threads?: ThreadSummary[] }>('thread/list', { scope: 'all', limit: 200 }),
      transport.rpc<{ threads?: ActiveThreadEntry[] }>('thread/active', {}),
      transport.rpc<{ pending?: unknown[] }>('approval/list', {}),
      transport.rpc<{ approvals?: unknown[] }>('remote/approval/list', {}),
      transport.rpc<{ nodes?: NodeSummary[] }>('node/list', {}),
      transport.rpc<{ jobs?: ExperimentJob[]; configured?: boolean }>('experiment/list', {}),
      transport.rpc<{ sessions?: RemoteSessionBinding[] }>('remote/session/list', {}),
      transport.rpc<{ tasks?: TaskSummary[] }>('task/list', {}),
      transport.rpc<ConfigStatus>('config/status', {}),
      transport.rpc<{ accounts?: ChannelAccount[]; credentialHint?: string; channelsError?: string }>(
        'channel/list',
        {},
      ),
      transport.rpc<GatewayServiceStatus>('gateway/service/status', {}),
    ]);

    const val = <T,>(idx: number): T | null => {
      const r = settled[idx];
      return r && r.status === 'fulfilled' ? (r.value as T) : null;
    };

    const statusSnap = val<Record<string, unknown>>(0);
    const wsSnap = val<{
      workspaces?: WorkspaceSummary[];
      hiddenWorkspaceKeys?: string[];
      hiddenWorkspacePaths?: string[];
    }>(1);
    const threadListSnap = val<{ threads?: ThreadSummary[] }>(2);
    const activeSnap = val<{ threads?: ActiveThreadEntry[] }>(3);
    const apprSnap = val<{ pending?: unknown[] }>(4);
    const remoteApprSnap = val<{ approvals?: unknown[] }>(5);
    const nodeSnap = val<{ nodes?: NodeSummary[] }>(6);
    const expSnap = val<{ jobs?: ExperimentJob[]; configured?: boolean }>(7);
    const remoteSessSnap = val<{ sessions?: RemoteSessionBinding[] }>(8);
    const taskSnap = val<{ tasks?: TaskSummary[] }>(9);
    const cfgSnap = val<ConfigStatus>(10);
    const chSnap = val<{ accounts?: ChannelAccount[]; credentialHint?: string; channelsError?: string }>(11);
    const svcSnap = val<GatewayServiceStatus>(12);

    if (wsSnap?.workspaces) {
      dispatch({
        type: 'SET_WORKSPACES',
        workspaces: wsSnap.workspaces,
        hiddenWorkspaceKeys: wsSnap.hiddenWorkspaceKeys,
        hiddenWorkspacePaths: wsSnap.hiddenWorkspacePaths,
      });
    }
    if (threadListSnap?.threads) {
      dispatch({ type: 'SET_THREADS', threads: threadListSnap.threads });
    }
    if (activeSnap?.threads) {
      dispatch({ type: 'SET_ACTIVE_THREADS', active: activeSnap.threads });
    }
    if (apprSnap?.pending) {
      dispatch({
        type: 'SET_ASSISTANT_APPROVALS',
        approvals: extractAssistantApprovals(apprSnap.pending),
      });
    }
    if (remoteApprSnap?.approvals) {
      dispatch({
        type: 'SET_REMOTE_APPROVALS',
        approvals: extractRemoteApprovals(remoteApprSnap.approvals),
      });
    }
    if (nodeSnap?.nodes) {
      dispatch({ type: 'SET_NODES', nodes: nodeSnap.nodes });
    } else if (statusSnap && Array.isArray(statusSnap.nodes)) {
      dispatch({ type: 'SET_NODES', nodes: statusSnap.nodes as NodeSummary[] });
    }
    if (expSnap) {
      dispatch({
        type: 'SET_EXPERIMENTS',
        jobs: expSnap.jobs ?? [],
        configured: Boolean(expSnap.configured),
      });
    }
    if (remoteSessSnap?.sessions) {
      dispatch({ type: 'SET_REMOTE_SESSIONS', sessions: remoteSessSnap.sessions });
    }
    if (taskSnap?.tasks) {
      dispatch({ type: 'SET_TASKS', tasks: taskSnap.tasks });
    }
    if (cfgSnap) {
      dispatch({ type: 'SET_CONFIG_STATUS', status: cfgSnap });
    }
    if (chSnap) {
      dispatch({
        type: 'SET_CHANNELS',
        accounts: chSnap.accounts ?? [],
        hint: chSnap.credentialHint,
        error: chSnap.channelsError,
      });
    }
    if (svcSnap) {
      dispatch({ type: 'SET_SERVICE_STATUS', status: svcSnap });
    }

    // Hydrate initial URL query target or first workspace inspect
    if (initialTarget.threadId) {
      void hydrateThread(initialTarget.threadId);
    }
    const wsKey = initialTarget.workspaceKey || wsSnap?.workspaces?.[0]?.workspaceKey;
    if (wsKey) {
      dispatch({ type: 'SELECT_WORKSPACE', workspaceKey: wsKey });
      void syncWorkspaceInspect(wsKey);
    }
  }, [hydrateThread, initialTarget.threadId, initialTarget.workspaceKey, syncWorkspaceInspect, transport]);

  const syncCompanionMemories = useCallback(
    async (query = '') => {
      try {
        const res = await transport.rpc<{
          episodes?: CompanionEpisode[];
          milestones?: CompanionMilestone[];
          userProfileMd?: string;
        }>('companion/memory/list', { query, limit: 150 });
        setCompanionEpisodes(res.episodes ?? []);
        setCompanionMilestones(res.milestones ?? []);
        if (typeof res.userProfileMd === 'string') setCompanionProfileMd(res.userProfileMd);
      } catch {
        // daemon may not expose companion/* yet
      }
    },
    [transport],
  );

  const syncCompanionCards = useCallback(async () => {
    try {
      const res = await transport.rpc<{ cards?: CompanionMemoryCard[] }>('companion/card/list', {
        limit: 150,
      });
      setCompanionCards(res.cards ?? []);
    } catch {
      // daemon may predate companion/card/*
    }
  }, [transport]);

  const syncCompanionLexicon = useCallback(async () => {
    try {
      const res = await transport.rpc<{
        lexicon?: CompanionLexiconStore;
        misses?: CompanionGrepMiss[];
        maintenanceDue?: boolean;
      }>('companion/lexicon/list', { missLimit: 60 });
      if (res.lexicon) setCompanionLexicon(res.lexicon);
      setCompanionGrepMisses(res.misses ?? []);
      setCompanionLexiconDue(Boolean(res.maintenanceDue));
    } catch {
      // daemon may predate companion/lexicon/*
    }
  }, [transport]);

  const syncCompanionDiaries = useCallback(async () => {
    try {
      const res = await transport.rpc<{ diaries?: CompanionDiarySummary[] }>(
        'companion/diary/list',
        {},
      );
      setCompanionDiaries(res.diaries ?? []);
    } catch {
      // ignore
    }
  }, [transport]);

  const syncCompanionStudies = useCallback(async () => {
    try {
      const res = await transport.rpc<{ docs?: CompanionStudyDoc[] }>('companion/study/list', {});
      setCompanionStudyDocs(res.docs ?? []);
      if (selectedStudyDocIdRef.current) {
        const detail = await transport
          .rpc<CompanionStudyDetail>('companion/study/read', {
            docId: selectedStudyDocIdRef.current,
          })
          .catch(() => null);
        if (detail) setSelectedStudy(detail);
      }
    } catch {
      // ignore
    }
  }, [transport]);

  const syncCompanionTimeline = useCallback(async () => {
    try {
      const res = await transport.rpc<{ events?: CompanionTimelineEvent[] }>(
        'companion/life/timeline',
        { limit: 60 },
      );
      setCompanionTimeline(res.events ?? []);
    } catch {
      // ignore
    }
  }, [transport]);

  const syncCompanionAll = useCallback(async () => {
    try {
      const snap = await transport.rpc<CompanionSnapshot>('companion/get', {});
      setCompanionSnapshot(snap);
      const ensure = await transport
        .rpc<{ threadId?: string; needsCreate?: boolean }>('companion/ensure_thread', {})
        .catch(() => null);
      const tid = ensure?.threadId || '';
      setCompanionThreadId(tid);
      if (tid) {
        void hydrateThread(tid);
      }
      await Promise.allSettled([
        syncCompanionMemories(''),
        syncCompanionCards(),
        syncCompanionLexicon(),
        syncCompanionDiaries(),
        syncCompanionStudies(),
        syncCompanionTimeline(),
      ]);
    } catch {
      // ignore if connected daemon predates companion/*
    }
  }, [
    hydrateThread,
    syncCompanionCards,
    syncCompanionDiaries,
    syncCompanionLexicon,
    syncCompanionMemories,
    syncCompanionStudies,
    syncCompanionTimeline,
    transport,
  ]);

  const runConnect = useCallback(
    async (opts?: { profile?: string; binaryPathOverride?: string }) => {
      const targetBinary =
        opts && 'binaryPathOverride' in opts
          ? opts.binaryPathOverride
          : binaryPathRef.current || undefined;
      setConnecting(true);
      try {
        const status =
          isTauri && transport.connectProfile && (opts?.profile || targetBinary)
            ? await transport.connectProfile(opts?.profile, targetBinary)
            : await transport.connect();
        dispatch({ type: 'SET_DAEMON_STATUS', status });
        if (status.connected) {
          void syncAllSnapshots();
          void syncIdeas();
          void syncCompanionAll();
        }
        return status;
      } catch (err) {
        const msg = err instanceof Error ? err.message : String(err);
        dispatch({
          type: 'SET_DAEMON_STATUS',
          status: { connected: false, lastError: msg },
        });
        throw err;
      } finally {
        setConnecting(false);
      }
    },
    [isTauri, syncAllSnapshots, syncCompanionAll, syncIdeas, transport],
  );

  const runConnectRef = useRef(runConnect);
  runConnectRef.current = runConnect;
  const syncAllSnapshotsRef = useRef(syncAllSnapshots);
  syncAllSnapshotsRef.current = syncAllSnapshots;
  const syncLiveThreadsRef = useRef(syncLiveThreadsAndPanes);
  syncLiveThreadsRef.current = syncLiveThreadsAndPanes;
  const syncIdeasRef = useRef(syncIdeas);
  syncIdeasRef.current = syncIdeas;
  const syncCompanionAllRef = useRef(syncCompanionAll);
  syncCompanionAllRef.current = syncCompanionAll;
  const syncCompanionMemoriesRef = useRef(syncCompanionMemories);
  syncCompanionMemoriesRef.current = syncCompanionMemories;
  const syncCompanionCardsRef = useRef(syncCompanionCards);
  syncCompanionCardsRef.current = syncCompanionCards;
  const syncCompanionLexiconRef = useRef(syncCompanionLexicon);
  syncCompanionLexiconRef.current = syncCompanionLexicon;
  const syncCompanionDiariesRef = useRef(syncCompanionDiaries);
  syncCompanionDiariesRef.current = syncCompanionDiaries;
  const syncCompanionStudiesRef = useRef(syncCompanionStudies);
  syncCompanionStudiesRef.current = syncCompanionStudies;
  const syncCompanionTimelineRef = useRef(syncCompanionTimeline);
  syncCompanionTimelineRef.current = syncCompanionTimeline;

  // Connect transport & subscribe events once on mount
  useEffect(() => {
    const unsub = transport.onEvent((ev) => {
      if (ev.kind === 'daemon_status' && ev.status) {
        dispatch({ type: 'SET_DAEMON_STATUS', status: ev.status });
        return;
      }
      if (ev.kind === 'reconnected') {
        if (ev.status) {
          dispatch({ type: 'SET_DAEMON_STATUS', status: ev.status });
        }
        void syncAllSnapshotsRef.current();
        void syncIdeasRef.current();
        void syncCompanionAllRef.current();
        return;
      }
      if ((ev.kind === 'rpc_event' || ev.kind === 'rpc_request') && ev.method) {
        if (ev.method === 'idea/updated') {
          void syncIdeasRef.current();
        } else if (ev.method === 'companion/state') {
          void transport
            .rpc<CompanionSnapshot>('companion/get', {})
            .then((s) => setCompanionSnapshot(s))
            .catch(() => undefined);
          void syncCompanionTimelineRef.current();
        } else if (ev.method === 'companion/memory/updated') {
          void syncCompanionMemoriesRef.current('');
          void syncCompanionCardsRef.current();
          void syncCompanionLexiconRef.current();
          void syncCompanionTimelineRef.current();
        } else if (ev.method === 'companion/diary/updated') {
          void syncCompanionDiariesRef.current();
          void syncCompanionTimelineRef.current();
        } else if (ev.method === 'companion/study/progress') {
          void syncCompanionStudiesRef.current();
          void syncCompanionTimelineRef.current();
        } else if (ev.method === 'companion/proactive') {
          const p = (ev.params ?? {}) as Record<string, unknown>;
          const message = typeof p.message === 'string' ? p.message : '';
          const mood = typeof p.mood === 'string' ? p.mood : 'warm';
          const timestampMs = typeof p.timestampMs === 'number' ? p.timestampMs : Date.now();
          if (message) {
            setCompanionProactiveBanner({ message, mood, timestampMs });
            if (appModeRef.current !== 'companion') {
              setCompanionUnread(true);
            }
            void transport.notifyCompanion?.(companionNameRef.current, message).catch(() => undefined);
          }
          void syncCompanionTimelineRef.current();
        }
        dispatch({
          type: 'RPC_EVENT',
          method: ev.method,
          params: ev.params ?? {},
          rpcId: ev.kind === 'rpc_request' ? ev.id : undefined,
        });
        if (ev.method === 'turn/completed' || ev.method === 'thread/updated') {
          void syncLiveThreadsRef.current();
        }
      }
    });

    void runConnectRef.current().catch(() => {
      // Error is already captured in daemonStatus.lastError for onboarding UI
    });

    return () => {
      unsub();
    };
  }, [transport]);

  // Auto-refresh thread list and open panes so CLI sessions update live in Studio
  const viewingExternalCliThread = useMemo(() => {
    const checkPane = (tid?: string) => {
      if (!tid || state.activeThreads[tid]) return false;
      const t = state.threads.find((item) => item.threadId === tid);
      return Boolean(t?.externalActive || t?.locked);
    };
    const p1 = state.panes.primary.targetType === 'local' ? state.panes.primary.threadId : undefined;
    const p2 =
      state.splitMode === 'split' && state.panes.secondary.targetType === 'local'
        ? state.panes.secondary.threadId
        : undefined;
    return checkPane(p1) || checkPane(p2);
  }, [
    state.activeThreads,
    state.panes.primary.targetType,
    state.panes.primary.threadId,
    state.panes.secondary.targetType,
    state.panes.secondary.threadId,
    state.splitMode,
    state.threads,
  ]);

  useEffect(() => {
    if (!state.daemonStatus.connected) return;
    const intervalMs = viewingExternalCliThread ? 1500 : 2500;
    const timer = window.setInterval(() => {
      void syncLiveThreadsRef.current();
    }, intervalMs);

    const onFocusOrVisible = () => {
      if (typeof document === 'undefined' || document.visibilityState === 'visible') {
        void syncLiveThreadsRef.current();
      }
    };
    window.addEventListener('focus', onFocusOrVisible);
    document.addEventListener('visibilitychange', onFocusOrVisible);
    return () => {
      window.clearInterval(timer);
      window.removeEventListener('focus', onFocusOrVisible);
      document.removeEventListener('visibilitychange', onFocusOrVisible);
    };
  }, [state.daemonStatus.connected, viewingExternalCliThread]);

  const handleReconnect = useCallback(
    (overrideBinary?: string) => {
      void runConnect(
        overrideBinary !== undefined ? { binaryPathOverride: overrideBinary } : undefined,
      ).catch(() => {
        // Error is shown in daemonStatus.lastError
      });
    },
    [runConnect],
  );

  const handlePickBinary = useCallback(async (): Promise<string | null> => {
    if (!transport.pickLubancodeBinary) return null;
    try {
      const picked = await transport.pickLubancodeBinary();
      if (picked) {
        const trimmed = picked.trim();
        setBinaryPath(trimmed);
        binaryPathRef.current = trimmed;
        await runConnect({ binaryPathOverride: trimmed }).catch(() => undefined);
        return trimmed;
      }
      return null;
    } catch (err) {
      showToast(`选择程序失败: ${err instanceof Error ? err.message : String(err)}`);
      return null;
    }
  }, [runConnect, showToast, transport]);

  const handleClearBinary = useCallback(() => {
    setBinaryPath('');
    binaryPathRef.current = '';
  }, []);

  const handleNewChat = useCallback(() => {
    dispatch({ type: 'CLEAR_PANE', paneId: state.focusedPaneId });
  }, [state.focusedPaneId]);

  // Filter companion workspace & thread out of Dev Mode navigation
  const devWorkspaces = useMemo(
    () => filterDevWorkspaces(state.workspaces, companionSnapshot?.workspaceDir),
    [state.workspaces, companionSnapshot?.workspaceDir],
  );
  const devThreads = useMemo(
    () =>
      filterDevThreads(
        state.threads,
        companionSnapshot?.workspaceDir,
        companionThreadId || companionSnapshot?.persona.threadId,
        state.hiddenWorkspaceKeys,
        state.hiddenWorkspacePaths,
      ),
    [
      state.threads,
      state.hiddenWorkspaceKeys,
      state.hiddenWorkspacePaths,
      companionSnapshot?.workspaceDir,
      companionSnapshot?.persona.threadId,
      companionThreadId,
    ],
  );

  // Computed sidebar groups and global inbox
  const { groups, ungrouped } = useMemo(
    () =>
      groupWorkspacesAndThreads(
        devWorkspaces,
        devThreads,
        state.activeThreads,
        state.localPermissions,
        state.localQuestions,
      ),
    [devWorkspaces, devThreads, state.activeThreads, state.localPermissions, state.localQuestions],
  );

  const inbox = useMemo(
    () =>
      computeUnifiedInbox(
        state.localPermissions,
        state.localQuestions,
        state.assistantApprovals,
        state.remoteApprovals,
      ),
    [state.localPermissions, state.localQuestions, state.assistantApprovals, state.remoteApprovals],
  );

  const focusedSelection = state.panes[state.focusedPaneId];
  const activeWorkspace = useMemo(() => {
    const key = focusedSelection.workspaceKey || state.selectedWorkspaceKey;
    return state.workspaces.find((w) => w.workspaceKey === key) || state.workspaces[0];
  }, [focusedSelection.workspaceKey, state.selectedWorkspaceKey, state.workspaces]);

  const activeInspect = activeWorkspace
    ? state.workspaceInspects[activeWorkspace.workspaceKey]
    : undefined;

  const sessionDiffs = useMemo<DiffTable[]>(() => {
    if (focusedSelection.targetType !== 'local' || !focusedSelection.threadId) return [];
    const td = state.threadData[focusedSelection.threadId];
    if (!td) return [];
    return td.items.map((it) => it.diff).filter((d): d is DiffTable => Boolean(d));
  }, [focusedSelection, state.threadData]);

  // Handlers
  const handleSelectThread = useCallback(
    (threadId: string, workspaceKey?: string) => {
      dispatch({ type: 'SELECT_THREAD_IN_PANE', threadId, workspaceKey });
      if (workspaceKey) {
        void syncWorkspaceInspect(workspaceKey);
      }
      void hydrateThread(threadId);
    },
    [hydrateThread, syncWorkspaceInspect],
  );

  const handleNewThreadInWorkspace = useCallback(
    async (ws?: WorkspaceSummary) => {
      const targetWs = ws ?? activeWorkspace;
      const cwd = targetWs?.rootPath || '';
      try {
        const res = await transport.rpc<{ threadId: string; cwd?: string }>('thread/start', {
          cwd,
          clientOperationId: makeClientOperationId('thread'),
        });
        if (res.threadId) {
          dispatch({
            type: 'SELECT_THREAD_IN_PANE',
            threadId: res.threadId,
            workspaceKey: targetWs?.workspaceKey,
          });
          dispatch({
            type: 'RPC_EVENT',
            method: 'thread/started',
            params: { threadId: res.threadId, cwd: res.cwd || cwd },
          });
        }
      } catch (err) {
        showToast(`新建会话失败: ${err instanceof Error ? err.message : String(err)}`);
      }
    },
    [activeWorkspace, showToast, transport],
  );

  const handleAddProjectTrigger = useCallback(async () => {
    if (transport.pickProjectFolder) {
      try {
        const picked = await transport.pickProjectFolder();
        if (picked) {
          const res = await transport.rpc<{ workspace?: WorkspaceSummary }>('workspace/add', {
            path: picked,
          });
          if (res.workspace) {
            dispatch({ type: 'UPSERT_WORKSPACE', workspace: res.workspace });
            dispatch({ type: 'SELECT_WORKSPACE', workspaceKey: res.workspace.workspaceKey });
            void syncWorkspaceInspect(res.workspace.workspaceKey);
          }
        }
        return;
      } catch (err) {
        showToast(`选择目录失败: ${err instanceof Error ? err.message : String(err)}`);
      }
    }
    setAddProjectOpen(true);
  }, [showToast, syncWorkspaceInspect, transport]);

  const handleAddProjectSubmit = useCallback(
    async (path: string, displayName?: string) => {
      const res = await transport.rpc<{ workspace?: WorkspaceSummary }>('workspace/add', {
        path,
        ...(displayName ? { displayName } : {}),
      });
      if (res.workspace) {
        dispatch({ type: 'UPSERT_WORKSPACE', workspace: res.workspace });
        dispatch({ type: 'SELECT_WORKSPACE', workspaceKey: res.workspace.workspaceKey });
        void syncWorkspaceInspect(res.workspace.workspaceKey);
      }
    },
    [syncWorkspaceInspect, transport],
  );

  const handleRemoveWorkspace = useCallback(
    async (ws: WorkspaceSummary) => {
      try {
        await transport.rpc('workspace/remove', { workspaceKey: ws.workspaceKey });
        dispatch({
          type: 'REMOVE_WORKSPACE',
          workspaceKey: ws.workspaceKey,
          rootPath: ws.rootPath,
        });
        showToast(`已从列表移除「${ws.displayName || ws.rootPath}」（不会删除本地文件）`);
      } catch (err) {
        showToast(`移除失败: ${err instanceof Error ? err.message : String(err)}`);
      }
    },
    [showToast, transport],
  );

  const handleDeleteThread = useCallback(
    async (thread: ThreadSummary) => {
      if (!stateRef.current.daemonStatus.connected) {
        showToast('本地服务未连接，无法删除对话');
        throw new Error('daemon disconnected');
      }
      try {
        if (stateRef.current.activeThreads[thread.threadId]) {
          await transport
            .rpc('thread/stop', { threadId: thread.threadId })
            .catch(() => undefined);
        }
        await transport.rpc('thread/delete', { threadId: thread.threadId, confirm: true });
        dispatch({ type: 'REMOVE_THREAD', threadId: thread.threadId });
        showToast('已删除对话');
      } catch (err) {
        showToast(`删除对话失败: ${err instanceof Error ? err.message : String(err)}`);
        throw err;
      }
    },
    [showToast, transport],
  );

  const handleRenameWorkspace = useCallback(
    async (ws: WorkspaceSummary, displayName: string) => {
      try {
        const res = await transport.rpc<{ workspace?: WorkspaceSummary }>('workspace/rename', {
          workspaceKey: ws.workspaceKey,
          rootPath: ws.rootPath,
          displayName,
        });
        if (res.workspace) {
          dispatch({ type: 'UPSERT_WORKSPACE', workspace: res.workspace });
        }
        const trimmed = displayName.trim();
        showToast(trimmed ? `已重命名为「${trimmed}」（仅改显示名）` : '已恢复目录默认名称');
      } catch (err) {
        const msg = err instanceof Error ? err.message : String(err);
        showToast(`重命名失败: ${msg}`);
        throw err;
      }
    },
    [showToast, transport],
  );

  const handleOpenExternalUrl = useCallback(
    (url: string) => {
      if (transport.openExternalUrl) {
        void transport.openExternalUrl(url).catch((err) => {
          showToast(`打开链接失败: ${err instanceof Error ? err.message : String(err)}`);
        });
        return;
      }
      if (url.startsWith('https://github.com/relic-yuexi/LubanCode/')) {
        window.open(url, '_blank', 'noopener,noreferrer');
      } else {
        showToast('已拦截非官方发布链接');
      }
    },
    [showToast, transport],
  );

  const handleCheckUpdates = useCallback(
    async (silent = false, overridePrerelease?: boolean) => {
      if (!state.daemonStatus.connected) return;
      const pre = overridePrerelease ?? includePrerelease;
      setUpdateChecking(true);
      setUpdateError(null);
      try {
        const report = await transport.rpc<UpdateCheckReport>('update/check', {
          studioVersion,
          platform: studioPlatform,
          includePrerelease: pre,
        });
        setUpdateReport(report);
      } catch (err) {
        const msg = err instanceof Error ? err.message : String(err);
        setUpdateError(msg);
        if (!silent) {
          showToast(`检查更新失败: ${msg}`);
        }
      } finally {
        setUpdateChecking(false);
      }
    },
    [
      includePrerelease,
      showToast,
      state.daemonStatus.connected,
      studioPlatform,
      studioVersion,
      transport,
    ],
  );

  const handleApplyCliUpdate = useCallback(
    async (dryRun: boolean) => {
      setCliUpdating(true);
      setCliUpdateResult(null);
      try {
        let res = await transport.rpc<CliUpdateApplyResult>('update/cli/apply', {
          prerelease: includePrerelease,
          dryRun,
        });
        if (res.canSelfUpdate === false && transport.runSystemCliUpdate) {
          res = await transport.runSystemCliUpdate({
            binaryPath: binaryPathRef.current || undefined,
            prerelease: includePrerelease,
            dryRun,
          });
        }
        setCliUpdateResult(res);
        showToast(res.message);
        if (res.ok && !dryRun) {
          void handleCheckUpdates(true);
        }
      } catch (err) {
        const msg = err instanceof Error ? err.message : String(err);
        setCliUpdateResult({
          ok: false,
          exitCode: -1,
          output: '',
          message: `CLI 更新请求失败: ${msg}`,
        });
        showToast(`CLI 更新失败: ${msg}`);
      } finally {
        setCliUpdating(false);
      }
    },
    [handleCheckUpdates, includePrerelease, showToast, transport],
  );

  const handleRestartLocalDaemon = useCallback(async () => {
    await runConnect({
      profile: state.daemonStatus.profile,
      binaryPathOverride: binaryPathRef.current || undefined,
    });
    showToast('已尝试重连本地服务');
    void handleCheckUpdates(true);
  }, [handleCheckUpdates, runConnect, showToast, state.daemonStatus.profile]);

  const openUpdateModal = useCallback(() => {
    setUpdateModalOpen(true);
    if (!updateReport && state.daemonStatus.connected && !updateChecking) {
      void handleCheckUpdates(false);
    }
  }, [handleCheckUpdates, state.daemonStatus.connected, updateChecking, updateReport]);

  useEffect(() => {
    let active = true;
    transport
      .getAppInfo?.()
      .then((info) => {
        if (active) setAppInfo(info);
      })
      .catch(() => {
        // ignore in web runtime
      });
    return () => {
      active = false;
    };
  }, [transport]);

  useEffect(() => {
    if (state.daemonStatus.connected && !autoCheckedUpdatesRef.current) {
      autoCheckedUpdatesRef.current = true;
      void handleCheckUpdates(true);
    }
  }, [handleCheckUpdates, state.daemonStatus.connected]);

  const handleSelectNode = useCallback(
    (node: NodeSummary) => {
      const existing = state.remoteSessions.find((s) => s.nodeId === node.nodeId);
      if (existing) {
        dispatch({
          type: 'SELECT_REMOTE_IN_PANE',
          nodeId: existing.nodeId,
          sessionId: existing.sessionId,
          projectId: existing.projectId,
          resultSyncMode: existing.resultSyncMode,
        });
        void hydrateRemoteStream(existing.nodeId, existing.sessionId);
      } else {
        dispatch({
          type: 'SELECT_REMOTE_IN_PANE',
          nodeId: node.nodeId,
          sessionId: `rsess-${node.nodeId}-new`,
          projectId: 'default',
          resultSyncMode: 'preview',
        });
      }
    },
    [hydrateRemoteStream, state.remoteSessions],
  );

  const handleSelectRemoteSession = useCallback(
    (rs: RemoteSessionBinding) => {
      dispatch({
        type: 'SELECT_REMOTE_IN_PANE',
        nodeId: rs.nodeId,
        sessionId: rs.sessionId,
        projectId: rs.projectId,
        resultSyncMode: rs.resultSyncMode,
      });
      void hydrateRemoteStream(rs.nodeId, rs.sessionId);
    },
    [hydrateRemoteStream],
  );

  const handleAddImages = useCallback(
    async (draftKey: string, files: File[]) => {
      if (files.length === 0) return;
      const existing = state.draftImages[draftKey] || [];
      const processed: Awaited<ReturnType<typeof processImageFile>>[] = [];
      let firstError: string | undefined;

      for (const file of files) {
        if (!file.type.startsWith('image/')) {
          firstError = firstError || '仅支持添加图片文件';
          continue;
        }
        try {
          processed.push(await processImageFile(file));
        } catch (err) {
          firstError = firstError || `读取图片失败: ${err instanceof Error ? err.message : String(err)}`;
        }
      }

      if (processed.length > 0) {
        const { accepted, error } = validateAddingImages(existing, processed);
        if (accepted.length > 0) {
          dispatch({ type: 'ADD_DRAFT_IMAGES', key: draftKey, images: accepted });
        }
        if (error) {
          showToast(error);
          return;
        }
      }
      if (firstError) {
        showToast(firstError);
      }
    },
    [showToast, state.draftImages],
  );

  const resolvePaneWorkspaceContext = useCallback(
    (paneId: PaneId): { workspaceKey?: string; rootPath?: string } => {
      const cur = stateRef.current;
      const sel = cur.panes[paneId];
      const thread =
        sel.targetType === 'local' && sel.threadId
          ? cur.threads.find((t) => t.threadId === sel.threadId)
          : undefined;
      const ws =
        cur.workspaces.find(
          (w) =>
            w.workspaceKey === sel.workspaceKey ||
            (thread?.cwd && w.rootPath === thread.cwd),
        ) ||
        cur.workspaces.find((w) => w.workspaceKey === cur.selectedWorkspaceKey) ||
        cur.workspaces[0];
      return {
        workspaceKey: ws?.workspaceKey,
        rootPath: thread?.cwd || ws?.rootPath,
      };
    },
    [],
  );

  const handleAddLocalFiles = useCallback(
    async (draftKey: string, files: File[]) => {
      if (files.length === 0) return;
      const existing = stateRef.current.draftFiles[draftKey] || [];
      if (existing.length + files.length > 12) {
        showToast('单条消息最多附加 12 个文件');
        return;
      }
      const MAX_BYTES = 64 * 1024;
      const added: DraftFileAttachment[] = [];
      for (const file of files) {
        try {
          const slice = file.size > MAX_BYTES ? file.slice(0, MAX_BYTES) : file;
          const buf = await slice.arrayBuffer();
          const bytes = new Uint8Array(buf);
          let hasNull = false;
          const checkLen = Math.min(bytes.length, 4096);
          for (let i = 0; i < checkLen; i++) {
            if (bytes[i] === 0) {
              hasNull = true;
              break;
            }
          }
          if (hasNull) {
            showToast(`跳过二进制文件: ${file.name}`);
            continue;
          }
          const content = new TextDecoder('utf-8', { fatal: false }).decode(bytes);
          added.push({
            id: `lfile-${Date.now()}-${Math.random().toString(36).slice(2, 7)}`,
            path: file.name,
            source: 'local',
            sizeBytes: file.size,
            content,
            truncated: file.size > MAX_BYTES,
          });
        } catch (err) {
          showToast(`读取文件失败 (${file.name}): ${err instanceof Error ? err.message : String(err)}`);
        }
      }
      if (added.length > 0) {
        dispatch({ type: 'ADD_DRAFT_FILES', key: draftKey, files: added });
      }
    },
    [showToast],
  );

  const handleSearchWorkspaceFiles = useCallback(
    async (paneId: PaneId, query: string): Promise<WorkspaceListedFile[]> => {
      const { workspaceKey, rootPath } = resolvePaneWorkspaceContext(paneId);
      if (!workspaceKey && !rootPath) return [];
      try {
        const res = await transport.rpc<{ files?: WorkspaceListedFile[] }>('workspace/files', {
          ...(workspaceKey ? { workspaceKey } : {}),
          ...(rootPath ? { path: rootPath } : {}),
          query,
          limit: 40,
        });
        return Array.isArray(res.files) ? res.files : [];
      } catch {
        return [];
      }
    },
    [resolvePaneWorkspaceContext, transport],
  );

  const handleAttachWorkspaceFile = useCallback(
    async (paneId: PaneId, draftKey: string, filePath: string): Promise<void> => {
      const { workspaceKey, rootPath } = resolvePaneWorkspaceContext(paneId);
      try {
        const res = await transport.rpc<{
          path?: string;
          content?: string;
          sizeBytes?: number;
          truncated?: boolean;
        }>('workspace/file/read', {
          ...(workspaceKey ? { workspaceKey } : {}),
          ...(rootPath ? { rootPath } : {}),
          filePath,
          maxBytes: 65536,
        });
        const attachment: DraftFileAttachment = {
          id: `wfile-${Date.now()}-${Math.random().toString(36).slice(2, 7)}`,
          path: res.path || filePath,
          source: 'workspace',
          sizeBytes: typeof res.sizeBytes === 'number' ? res.sizeBytes : (res.content?.length ?? 0),
          content: res.content,
          truncated: Boolean(res.truncated),
        };
        dispatch({ type: 'ADD_DRAFT_FILES', key: draftKey, files: [attachment] });
      } catch (err) {
        showToast(`读取工作区文件失败: ${err instanceof Error ? err.message : String(err)}`);
      }
    },
    [resolvePaneWorkspaceContext, showToast, transport],
  );

  const handleSwitchModel = useCallback(
    async (paneId: PaneId, payload: { provider?: string; model: string }) => {
      try {
        const nextStatus = await transport.rpc<ConfigStatus>('config/provider/switch', {
          ...(payload.provider ? { provider: payload.provider } : {}),
          model: payload.model,
        });
        if (nextStatus && typeof nextStatus === 'object') {
          dispatch({ type: 'SET_CONFIG_STATUS', status: nextStatus });
        }
        const sel = stateRef.current.panes[paneId];
        if (sel.targetType === 'local' && sel.threadId && stateRef.current.activeThreads[sel.threadId]) {
          await transport
            .rpc('thread/policy/set', {
              threadId: sel.threadId,
              model: payload.model,
            })
            .catch(() => undefined);
        }
        showToast(`已切换模型: ${payload.model}`);
      } catch (err) {
        showToast(`切换模型失败: ${err instanceof Error ? err.message : String(err)}`);
      }
    },
    [showToast, transport],
  );

  const handleReasoningEffortChange = useCallback(
    (paneId: PaneId, effort: string) => {
      const applyBoth = stateRef.current.splitMode === 'single';
      dispatch({
        type: 'SET_COMPOSER_REASONING_EFFORT',
        paneId: applyBoth ? undefined : paneId,
        effort,
      });
      const wireEffort = effort || 'default';
      void transport
        .rpc<ConfigStatus>('config/provider/switch', { reasoningEffort: wireEffort })
        .then((st) => {
          if (st && typeof st === 'object') {
            dispatch({ type: 'SET_CONFIG_STATUS', status: st });
          }
        })
        .catch(() => undefined);

      const sel = stateRef.current.panes[paneId];
      if (sel.targetType === 'local' && sel.threadId && stateRef.current.activeThreads[sel.threadId]) {
        void transport
          .rpc('thread/policy/set', {
            threadId: sel.threadId,
            reasoningEffort: wireEffort,
          })
          .catch(() => undefined);
      }
    },
    [transport],
  );

  const handleApprovalModeChange = useCallback(
    (paneId: PaneId, mode: ApprovalModeValue) => {
      const applyBoth = stateRef.current.splitMode === 'single';
      dispatch({
        type: 'SET_COMPOSER_APPROVAL_MODE',
        paneId: applyBoth ? undefined : paneId,
        mode,
      });
      void transport
        .rpc<ConfigStatus>('config/provider/switch', { approvalMode: mode })
        .then((st) => {
          if (st && typeof st === 'object') {
            dispatch({ type: 'SET_CONFIG_STATUS', status: st });
          }
        })
        .catch(() => undefined);

      const sel = stateRef.current.panes[paneId];
      if (sel.targetType === 'local' && sel.threadId) {
        const tid = sel.threadId;
        if (stateRef.current.activeThreads[tid]) {
          void transport
            .rpc('thread/policy/set', {
              threadId: tid,
              approvalMode: mode,
            })
            .catch(() => undefined);
        }
        if (mode === 'yolo') {
          const pendingForThread = stateRef.current.localPermissions.filter(
            (p) => p.threadId === tid,
          );
          for (const perm of pendingForThread) {
            dispatch({ type: 'REMOVE_LOCAL_PERMISSION', requestId: perm.requestId });
            const resp = { requestId: perm.requestId, decision: 'accept' as const };
            if (typeof perm.rpcId === 'number') {
              void transport.respondReverse(perm.rpcId, resp).catch(() => undefined);
            }
            void transport.rpc('permission/respond', resp).catch(() => undefined);
          }
        }
      }
    },
    [transport],
  );

  const handleSendInPane = useCallback(
    async (paneId: PaneId) => {
      const sel = state.panes[paneId];
      const draftKey =
        sel.targetType === 'remote'
          ? `remote:${sel.nodeId}:${sel.sessionId}`
          : sel.targetType === 'local'
            ? `local:${sel.threadId}`
            : `empty:${paneId}`;
      const text = (state.drafts[draftKey] || '').trim();
      const images = state.draftImages[draftKey] || [];
      const files = state.draftFiles[draftKey] || [];
      if (!text && images.length === 0 && files.length === 0) return;

      const targetNode = state.composerTargetNode[paneId] || 'local';
      if (targetNode !== 'local' && images.length > 0) {
        showToast('远端节点暂不支持图片附件，请切换到本机发送');
        return;
      }

      const promptWithFiles = formatPromptWithFileAttachments(text, files);
      const activeApproval = state.composerApprovalMode[paneId] || 'default';
      const activeEffort = state.composerReasoningEffort[paneId] || '';
      const activeModel = state.configStatus?.model;

      dispatch({ type: 'SET_DRAFT', key: draftKey, value: '' });
      if (images.length > 0) {
        dispatch({ type: 'CLEAR_DRAFT_IMAGES', key: draftKey });
      }
      if (files.length > 0) {
        dispatch({ type: 'CLEAR_DRAFT_FILES', key: draftKey });
      }

      try {
        if (targetNode !== 'local') {
          const isExistingRemote =
            sel.targetType === 'remote' &&
            sel.nodeId === targetNode &&
            sel.sessionId &&
            !sel.sessionId.endsWith('-new');
          const req = buildRemoteTurnStartRequest({
            nodeId: targetNode,
            prompt: promptWithFiles,
            sessionId: isExistingRemote ? sel.sessionId : undefined,
            projectId: sel.projectId || 'default',
            autoOpen: true,
            resultSyncMode: state.composerFullResult[paneId] ? 'full' : 'preview',
            clientOperationId: makeClientOperationId('rturn'),
          });
          const res = await transport.rpc<{
            sessionId?: string;
            nodeId?: string;
            projectId?: string;
            resultSyncMode?: 'preview' | 'full';
          }>('remote/turn/start', req as unknown as Record<string, unknown>);
          const finalSessionId = res.sessionId || req.sessionId || '';
          const finalNodeId = res.nodeId || targetNode;
          if (finalSessionId) {
            dispatch({
              type: 'SELECT_REMOTE_IN_PANE',
              paneId,
              nodeId: finalNodeId,
              sessionId: finalSessionId,
              projectId: res.projectId || req.projectId,
              resultSyncMode: res.resultSyncMode || req.resultSyncMode,
            });
            dispatch({
              type: 'SET_REMOTE_TURN_RUNNING',
              nodeId: finalNodeId,
              sessionId: finalSessionId,
              running: true,
            });
            void hydrateRemoteStream(finalNodeId, finalSessionId);
          }
          return;
        }

        // Local turn start (create thread if empty, auto-resume if cold)
        let threadId = sel.targetType === 'local' ? sel.threadId : undefined;
        let wsKey = sel.workspaceKey || activeWorkspace?.workspaceKey;
        if (!threadId) {
          const started = await transport.rpc<{ threadId: string; cwd?: string }>('thread/start', {
            cwd: activeWorkspace?.rootPath || '',
            clientOperationId: makeClientOperationId('thread'),
          });
          threadId = started.threadId;
          dispatch({ type: 'SELECT_THREAD_IN_PANE', paneId, threadId, workspaceKey: wsKey });
          dispatch({
            type: 'RPC_EVENT',
            method: 'thread/started',
            params: { threadId, cwd: started.cwd || activeWorkspace?.rootPath || '' },
          });
        } else {
          const prevThreadId = threadId;
          const isActive = Boolean(state.activeThreads[threadId]);
          const resumeOut = await ensureThreadResumedBeforeTurn({
            threadId,
            isActive,
            rpc: (method, params) => transport.rpc(method, params),
          });
          threadId = resumeOut.threadId;
          if (threadId !== prevThreadId) {
            if (resumeOut.items) {
              dispatch({
                type: 'HYDRATE_THREAD_HISTORY',
                threadId,
                lastSeq: resumeOut.lastSeq ?? 0,
                sourceFormat: resumeOut.sourceFormat,
                items: resumeOut.items,
                context: resumeOut.context,
              });
            }
            dispatch({
              type: 'SELECT_THREAD_IN_PANE',
              paneId,
              threadId,
              workspaceKey: wsKey,
            });
            void syncLiveThreadsRef.current();
            if (resumeOut.forkedFromLocked) {
              showToast('原会话正在 CLI 终端中占用，已基于当前上下文自动分叉续聊');
            }
          }
        }

        dispatch({
          type: 'APPEND_OPTIMISTIC_USER_ITEM',
          threadId,
          text,
          ...(images.length > 0 ? { images } : {}),
          ...(files.length > 0 ? { files } : {}),
        });
        await transport.rpc('turn/start', {
          threadId,
          text: resolveTurnTextWithImages(promptWithFiles, images.length),
          ...(images.length > 0 ? { images: images.map(buildTurnImagePayload) } : {}),
          ...(activeModel ? { model: activeModel } : {}),
          ...(activeEffort ? { reasoningEffort: activeEffort } : {}),
          approvalMode: activeApproval,
          clientOperationId: makeClientOperationId('turn'),
        });
      } catch (err) {
        dispatch({ type: 'SET_DRAFT', key: draftKey, value: text });
        if (images.length > 0) {
          dispatch({ type: 'ADD_DRAFT_IMAGES', key: draftKey, images });
        }
        if (files.length > 0) {
          dispatch({ type: 'ADD_DRAFT_FILES', key: draftKey, files });
        }
        showToast(`发送失败: ${err instanceof Error ? err.message : String(err)}`);
      }
    },
    [
      activeWorkspace,
      hydrateRemoteStream,
      showToast,
      state.activeThreads,
      state.composerApprovalMode,
      state.composerFullResult,
      state.composerReasoningEffort,
      state.composerTargetNode,
      state.configStatus?.model,
      state.draftFiles,
      state.draftImages,
      state.drafts,
      state.panes,
      transport,
    ],
  );

  const handleInterruptPane = useCallback(
    async (paneId: PaneId) => {
      const sel = state.panes[paneId];
      try {
        if (sel.targetType === 'remote' && sel.nodeId && sel.sessionId) {
          await transport.rpc('remote/turn/interrupt', {
            nodeId: sel.nodeId,
            sessionId: sel.sessionId,
          });
          dispatch({
            type: 'SET_REMOTE_TURN_RUNNING',
            nodeId: sel.nodeId,
            sessionId: sel.sessionId,
            running: false,
          });
        } else if (sel.targetType === 'local' && sel.threadId) {
          await transport.rpc('turn/interrupt', {
            threadId: sel.threadId,
            turnId: state.threadData[sel.threadId]?.turnId,
          });
        }
      } catch (err) {
        showToast(`停止失败: ${err instanceof Error ? err.message : String(err)}`);
      }
    },
    [showToast, state.panes, state.threadData, transport],
  );

  const handleRespondPermission = useCallback(
    async (
      item: PendingPermissionRequest,
      decision: 'accept' | 'acceptForSession' | 'decline' | 'cancel',
    ) => {
      dispatch({ type: 'REMOVE_LOCAL_PERMISSION', requestId: item.requestId });
      const payload = { requestId: item.requestId, decision };
      try {
        if (typeof item.rpcId === 'number') {
          await transport.respondReverse(item.rpcId, payload).catch(() => undefined);
        }
        await transport.rpc('permission/respond', payload).catch(() => undefined);
      } catch (err) {
        showToast(`审批提交失败: ${err instanceof Error ? err.message : String(err)}`);
      }
    },
    [showToast, transport],
  );

  const handleRespondQuestion = useCallback(
    async (item: PendingUserAsk, answers: string[], cancelled = false) => {
      dispatch({ type: 'REMOVE_LOCAL_QUESTION', requestId: item.requestId });
      const payload = cancelled
        ? { requestId: item.requestId, decision: 'cancel', answers: [] }
        : { requestId: item.requestId, decision: 'accept', answers };
      try {
        if (typeof item.rpcId === 'number') {
          await transport.respondReverse(item.rpcId, payload).catch(() => undefined);
        }
        await transport.rpc('permission/respond', payload).catch(() => undefined);
      } catch (err) {
        showToast(`答复提交失败: ${err instanceof Error ? err.message : String(err)}`);
      }
    },
    [showToast, transport],
  );

  const handleRespondAssistantApproval = useCallback(
    async (item: PendingAssistantApproval, decision: 'accept' | 'decline') => {
      dispatch({ type: 'REMOVE_ASSISTANT_APPROVAL', requestId: item.requestId });
      try {
        await transport.rpc('approval/respond', {
          requestId: item.requestId,
          decision,
        });
      } catch (err) {
        showToast(`任务审批提交失败: ${err instanceof Error ? err.message : String(err)}`);
      }
    },
    [showToast, transport],
  );

  const handleRespondRemoteApproval = useCallback(
    async (item: PendingRemoteApproval, decision: 'approve' | 'deny') => {
      if (decision === 'approve' && item.material.requiresLocalFallback) {
        showToast('此操作要求本地兜底审批，禁止远程放行');
        return;
      }
      dispatch({
        type: 'REMOVE_REMOTE_APPROVAL',
        nodeId: item.nodeId,
        requestId: item.requestId,
      });
      try {
        await transport.rpc('remote/approval/respond', {
          nodeId: item.nodeId,
          requestId: item.requestId,
          sessionId: item.material.sessionId,
          argumentsSha256: item.material.argumentsSha256,
          decision,
        });
      } catch (err) {
        showToast(`远端审批提交失败: ${err instanceof Error ? err.message : String(err)}`);
      }
    },
    [showToast, transport],
  );

  const handleLoadFullResult = useCallback(
    async (item: StreamItem) => {
      if (!item.nodeId || !item.sessionId || !item.toolCallId || !item.resultId) return;
      try {
        const res = await transport.rpc<{ content?: string; text?: string; error?: string }>(
          'result/read_full',
          {
            nodeId: item.nodeId,
            sessionId: item.sessionId,
            toolCallId: item.toolCallId,
            resultId: item.resultId,
            requestIfMissing: true,
            waitMs: 3000,
          },
        );
        const fullText =
          typeof res.content === 'string'
            ? res.content
            : typeof res.text === 'string'
              ? res.text
              : JSON.stringify(res, null, 2);
        const key = `${item.nodeId}::${item.sessionId}::${item.toolCallId}::${item.resultId}`;
        setRemoteFullResults((prev) => ({ ...prev, [key]: fullText }));
        showToast('已加载全文输出');
      } catch (err) {
        showToast(`拉取全文失败: ${err instanceof Error ? err.message : String(err)}`);
      }
    },
    [showToast, transport],
  );

  const handleSwitchMode = useCallback(
    (nextMode: AppMode) => {
      setAppMode(nextMode);
      if (nextMode === 'companion') {
        setCompanionUnread(false);
        if (state.daemonStatus.connected) {
          void syncCompanionAll();
        }
      }
    },
    [state.daemonStatus.connected, syncCompanionAll],
  );

  const companionDraftKey = 'companion:default';

  const handleCompanionSend = useCallback(async () => {
    const text = companionDraft.trim();
    const images = state.draftImages[companionDraftKey] || [];
    if (!text && images.length === 0) return;

    setCompanionDraft('');
    if (images.length > 0) {
      dispatch({ type: 'CLEAR_DRAFT_IMAGES', key: companionDraftKey });
    }
    try {
      let tid = companionThreadId;
      if (!tid) {
        const ensure = await transport.rpc<{
          workspaceDir?: string;
          threadId?: string;
          needsCreate?: boolean;
        }>('companion/ensure_thread', {});
        if (ensure.threadId && !ensure.needsCreate) {
          tid = ensure.threadId;
        } else {
          const cwd = ensure.workspaceDir || companionSnapshot?.workspaceDir || '';
          const started = await transport.rpc<{ threadId: string; cwd?: string }>('thread/start', {
            cwd,
            clientOperationId: makeClientOperationId('compthread'),
          });
          tid = started.threadId;
          await transport.rpc('companion/update', { threadId: tid }).catch(() => undefined);
          dispatch({
            type: 'RPC_EVENT',
            method: 'thread/started',
            params: { threadId: tid, cwd: started.cwd || cwd },
          });
        }
        setCompanionThreadId(tid);
      } else {
        const isActive = Boolean(state.activeThreads[tid]);
        await ensureThreadResumedBeforeTurn({
          threadId: tid,
          isActive,
          rpc: (method, params) => transport.rpc(method, params),
        });
      }

      dispatch({
        type: 'APPEND_OPTIMISTIC_USER_ITEM',
        threadId: tid,
        text,
        ...(images.length > 0 ? { images } : {}),
      });
      await transport.rpc('turn/start', {
        threadId: tid,
        text: resolveTurnTextWithImages(text, images.length),
        ...(images.length > 0 ? { images: images.map(buildTurnImagePayload) } : {}),
        clientOperationId: makeClientOperationId('compturn'),
      });
    } catch (err) {
      setCompanionDraft(text);
      if (images.length > 0) {
        dispatch({ type: 'ADD_DRAFT_IMAGES', key: companionDraftKey, images });
      }
      showToast(`发送失败: ${err instanceof Error ? err.message : String(err)}`);
    }
  }, [
    companionDraft,
    companionSnapshot?.workspaceDir,
    companionThreadId,
    showToast,
    state.activeThreads,
    state.draftImages,
    transport,
  ]);

  const handleCompanionInterrupt = useCallback(async () => {
    if (!companionThreadId) return;
    try {
      await transport.rpc('turn/interrupt', {
        threadId: companionThreadId,
        turnId: state.threadData[companionThreadId]?.turnId,
      });
    } catch (err) {
      showToast(`停止失败: ${err instanceof Error ? err.message : String(err)}`);
    }
  }, [companionThreadId, showToast, state.threadData, transport]);

  const unloadedThreadCount = useMemo(() => {
    let count = 0;
    for (const t of state.threads) {
      if (!state.threadData[t.threadId]?.loaded) count++;
    }
    if (companionThreadId && !state.threadData[companionThreadId]?.loaded) {
      count++;
    }
    return count;
  }, [companionThreadId, state.threadData, state.threads]);

  const handleDeepSearchThreads = useCallback(async (): Promise<number> => {
    if (deepSearchingThreads) return 0;
    const missing: string[] = [];
    if (companionThreadId && !stateRef.current.threadData[companionThreadId]?.loaded) {
      missing.push(companionThreadId);
    }
    for (const t of stateRef.current.threads) {
      if (!stateRef.current.threadData[t.threadId]?.loaded && !missing.includes(t.threadId)) {
        missing.push(t.threadId);
      }
      if (missing.length >= 30) break;
    }
    if (missing.length === 0) return 0;
    setDeepSearchingThreads(true);
    let loaded = 0;
    try {
      for (let i = 0; i < missing.length; i += 6) {
        const batch = missing.slice(i, i + 6);
        await Promise.allSettled(batch.map((tid) => hydrateThread(tid, { background: true })));
        loaded += batch.length;
      }
      showToast(`已扫描 ${loaded} 条近期对话正文`);
    } finally {
      setDeepSearchingThreads(false);
    }
    return loaded;
  }, [companionThreadId, deepSearchingThreads, hydrateThread, showToast]);

  const handleSwitcherSelect = useCallback(
    (item: SwitcherItem) => {
      if (item.kind === 'workspace' && item.workspaceKey) {
        handleSwitchMode('dev');
        dispatch({ type: 'SELECT_WORKSPACE', workspaceKey: item.workspaceKey });
        dispatch({ type: 'SET_INSPECTOR_TAB', tab: 'changes' });
        void syncWorkspaceInspect(item.workspaceKey);
      } else if (item.kind === 'thread' && item.threadId) {
        handleSwitchMode('dev');
        handleSelectThread(item.threadId, item.workspaceKey);
      } else if (item.kind === 'message' && item.threadId && item.messageItemId) {
        if (item.isCompanion) {
          handleSwitchMode('companion');
          setCompanionJumpRequest({ itemId: item.messageItemId, nonce: Date.now() });
        } else {
          handleSwitchMode('dev');
          handleSelectThread(item.threadId, item.workspaceKey);
          setDevJumpRequest({
            threadId: item.threadId,
            itemId: item.messageItemId,
            nonce: Date.now(),
          });
        }
      } else if (item.kind === 'node' && item.nodeId) {
        handleSwitchMode('dev');
        const node = state.nodes.find((n) => n.nodeId === item.nodeId);
        if (node) handleSelectNode(node);
      } else if (item.kind === 'action') {
        if (item.actionId === 'toggle_mode') {
          handleSwitchMode(appMode === 'companion' ? 'dev' : 'companion');
        } else if (item.actionId === 'new_session') void handleNewThreadInWorkspace();
        else if (item.actionId === 'add_project') void handleAddProjectTrigger();
        else if (item.actionId === 'toggle_split') {
          dispatch({
            type: 'SET_SPLIT_MODE',
            mode: state.splitMode === 'split' ? 'single' : 'split',
          });
        } else if (item.actionId === 'toggle_theme') {
          dispatch({
            type: 'SET_THEME',
            theme: state.theme === 'dark' ? 'light' : 'dark',
          });
        } else if (item.actionId === 'toggle_inspector') {
          dispatch({ type: 'SET_INSPECTOR_OPEN', open: !state.inspectorOpen });
        }
      }
    },
    [
      appMode,
      handleAddProjectTrigger,
      handleNewThreadInWorkspace,
      handleSelectNode,
      handleSelectThread,
      handleSwitchMode,
      state.inspectorOpen,
      state.nodes,
      state.splitMode,
      state.theme,
      syncWorkspaceInspect,
    ],
  );

  const renderPane = (paneId: PaneId) => {
    const sel = state.panes[paneId];
    const draftKey =
      sel.targetType === 'remote'
        ? `remote:${sel.nodeId}:${sel.sessionId}`
        : sel.targetType === 'local'
          ? `local:${sel.threadId}`
          : `empty:${paneId}`;

    const rKey =
      sel.targetType === 'remote' && sel.nodeId && sel.sessionId
        ? remoteStreamKey(sel.nodeId, sel.sessionId)
        : '';

    return (
      <StudioPane
        key={paneId}
        paneId={paneId}
        selection={sel}
        isFocused={state.focusedPaneId === paneId}
        splitMode={state.splitMode}
        sidebarCollapsed={state.sidebarCollapsed}
        inspectorOpen={state.inspectorOpen}
        showContextRing={state.showContextRing}
        pendingIdeaCount={ideaCounts.pending}
        isTauri={isTauri}
        daemonStatus={state.daemonStatus}
        configStatus={state.configStatus}
        connecting={connecting}
        workspaces={devWorkspaces}
        threads={devThreads}
        nodes={state.nodes}
        threadData={sel.targetType === 'local' && sel.threadId ? state.threadData[sel.threadId] : undefined}
        remoteStream={rKey ? state.remoteStreams[rKey] : undefined}
        remoteRunning={rKey ? Boolean(state.remoteTurnRunning[rKey]) : false}
        remoteReadyResults={state.remoteReadyResults}
        remoteFullResults={remoteFullResults}
        panePermissions={
          sel.targetType === 'local' && sel.threadId
            ? state.localPermissions.filter((p) => p.threadId === sel.threadId)
            : []
        }
        paneQuestions={
          sel.targetType === 'local' && sel.threadId
            ? state.localQuestions.filter((q) => q.threadId === sel.threadId)
            : []
        }
        paneRemoteApprovals={
          sel.targetType === 'remote' && sel.nodeId && sel.sessionId
            ? state.remoteApprovals.filter(
                (a) => a.nodeId === sel.nodeId && a.material.sessionId === sel.sessionId,
              )
            : []
        }
        draft={state.drafts[draftKey] || ''}
        draftImages={state.draftImages[draftKey] || []}
        draftFiles={state.draftFiles[draftKey] || []}
        composerTarget={state.composerTargetNode[paneId] || 'local'}
        composerFullResult={Boolean(state.composerFullResult[paneId])}
        approvalMode={state.composerApprovalMode[paneId] || 'default'}
        reasoningEffort={state.composerReasoningEffort[paneId] || ''}
        onFocus={() => dispatch({ type: 'FOCUS_PANE', paneId })}
        onToggleSidebar={() => dispatch({ type: 'TOGGLE_SIDEBAR' })}
        onSetSplitMode={(mode) => dispatch({ type: 'SET_SPLIT_MODE', mode })}
        onToggleInspector={() => dispatch({ type: 'SET_INSPECTOR_OPEN', open: !state.inspectorOpen })}
        onDraftChange={(value) => dispatch({ type: 'SET_DRAFT', key: draftKey, value })}
        onAddImages={(files) => void handleAddImages(draftKey, files)}
        onRemoveImage={(imageId) =>
          dispatch({ type: 'REMOVE_DRAFT_IMAGE', key: draftKey, imageId })
        }
        onAddLocalFiles={(files) => void handleAddLocalFiles(draftKey, files)}
        onRemoveDraftFile={(fileId) =>
          dispatch({ type: 'REMOVE_DRAFT_FILE', key: draftKey, fileId })
        }
        onSearchWorkspaceFiles={(query) => handleSearchWorkspaceFiles(paneId, query)}
        onAttachWorkspaceFile={(path) => handleAttachWorkspaceFile(paneId, draftKey, path)}
        onComposerTargetChange={(target) =>
          dispatch({ type: 'SET_COMPOSER_TARGET', paneId, target })
        }
        onComposerFullResultChange={(enabled) =>
          dispatch({ type: 'SET_COMPOSER_FULL_RESULT', paneId, enabled })
        }
        onSwitchModel={(payload) => handleSwitchModel(paneId, payload)}
        onReasoningEffortChange={(effort) => handleReasoningEffortChange(paneId, effort)}
        onApprovalModeChange={(mode) => handleApprovalModeChange(paneId, mode)}
        onShowToast={(msg) => showToast(msg)}
        onSend={() => void handleSendInPane(paneId)}
        onInterrupt={() => void handleInterruptPane(paneId)}
        onQuickNewSession={handleNewChat}
        onSwitchToCompanion={() => handleSwitchMode('companion')}
        companionUnread={companionUnread}
        onAddProject={() => void handleAddProjectTrigger()}
        onReconnect={() => handleReconnect()}
        onPickBinary={transport.pickLubancodeBinary ? () => void handlePickBinary() : undefined}
        onOpenConnectionModal={() => setConnModalOpen(true)}
        onOpenSettings={() => dispatch({ type: 'SET_INSPECTOR_TAB', tab: 'settings' })}
        onLoadFullResult={handleLoadFullResult}
        onOpenExternal={(target: ExternalTarget, path: string) => {
          void transport.openInExternal?.(target, path).catch((err) => {
            showToast(`打开外部应用失败: ${err instanceof Error ? err.message : String(err)}`);
          });
        }}
        onOpenSecondaryWindow={(opts) => {
          void transport.openSecondaryWindow?.(opts).catch((err) => {
            showToast(`打开新窗口失败: ${err instanceof Error ? err.message : String(err)}`);
          });
        }}
        onClosePane={
          paneId === 'secondary'
            ? () => {
                dispatch({ type: 'CLEAR_PANE', paneId: 'secondary' });
                dispatch({ type: 'SET_SPLIT_MODE', mode: 'single' });
              }
            : undefined
        }
        onRespondPermission={(item, decision) => void handleRespondPermission(item, decision)}
        onRespondQuestion={(item, answers, cancelled) =>
          void handleRespondQuestion(item, answers, cancelled)
        }
        onRespondRemoteApproval={(item, decision) => void handleRespondRemoteApproval(item, decision)}
        jumpRequest={
          sel.targetType === 'local' && devJumpRequest && sel.threadId === devJumpRequest.threadId
            ? devJumpRequest
            : null
        }
        onJumpHandled={() => setDevJumpRequest(null)}
      />
    );
  };

  const focusedRemoteKey =
    focusedSelection.targetType === 'remote' &&
    focusedSelection.nodeId &&
    focusedSelection.sessionId
      ? `${focusedSelection.nodeId}::${focusedSelection.sessionId}`
      : undefined;

  if (appMode === 'companion') {
    return (
      <>
        <CompanionView
          theme={state.theme}
          daemonStatus={state.daemonStatus}
          configStatus={state.configStatus}
          snapshot={companionSnapshot}
          threadData={companionThreadId ? state.threadData[companionThreadId] : undefined}
          episodes={companionEpisodes}
          cards={companionCards}
          cardSearchHits={companionCardSearchHits}
          expandedQuery={companionExpandedQuery}
          selectedCard={selectedCompanionCard}
          lexicon={companionLexicon}
          grepMisses={companionGrepMisses}
          lexiconMaintenanceDue={companionLexiconDue}
          milestones={companionMilestones}
          userProfileMd={companionProfileMd}
          diaries={companionDiaries}
          selectedDiary={selectedDiary}
          studyDocs={companionStudyDocs}
          selectedStudy={selectedStudy}
          timeline={companionTimeline}
          drawerOpen={companionDrawerOpen}
          drawerTab={companionDrawerTab}
          draft={companionDraft}
          draftImages={state.draftImages[companionDraftKey] || []}
          proactiveBanner={companionProactiveBanner}
          busyAction={companionBusy}
          onSwitchToDev={() => handleSwitchMode('dev')}
          onToggleTheme={() =>
            dispatch({ type: 'SET_THEME', theme: state.theme === 'dark' ? 'light' : 'dark' })
          }
          onToggleDrawer={() => setCompanionDrawerOpen((v) => !v)}
          onDrawerTabChange={setCompanionDrawerTab}
          onDraftChange={setCompanionDraft}
          onAddImages={(files) => void handleAddImages(companionDraftKey, files)}
          onRemoveImage={(imageId) =>
            dispatch({ type: 'REMOVE_DRAFT_IMAGE', key: companionDraftKey, imageId })
          }
          onSend={() => void handleCompanionSend()}
          onInterrupt={() => void handleCompanionInterrupt()}
          onDismissProactive={() => setCompanionProactiveBanner(null)}
          onReplyProactive={(msg) => {
            setCompanionProactiveBanner(null);
            setCompanionDraft(`关于你刚才说的“${msg.slice(0, 40)}”，`);
          }}
          onOpenConnectionModal={() => setConnModalOpen(true)}
          onUpdatePersona={async (patch) => {
            setCompanionBusy('save_soul');
            try {
              const snap = await transport.rpc<CompanionSnapshot>('companion/update', patch);
              setCompanionSnapshot(snap);
              showToast('已保存灵魂与伴侣设置');
            } catch (err) {
              showToast(`保存失败: ${err instanceof Error ? err.message : String(err)}`);
            } finally {
              setCompanionBusy(null);
            }
          }}
          onSearchMemories={async (q) => {
            await syncCompanionMemories(q);
          }}
          onUpsertMemory={async (payload) => {
            try {
              await transport.rpc('companion/memory/upsert', payload as unknown as Record<string, unknown>);
              await syncCompanionMemories('');
              showToast('已保存记忆');
            } catch (err) {
              showToast(`保存记忆失败: ${err instanceof Error ? err.message : String(err)}`);
            }
          }}
          onDeleteMemory={async (id) => {
            if (!state.daemonStatus.connected) {
              showToast('本地服务未连接，无法删除记忆');
              return;
            }
            setCompanionBusy(`del_mem:${id}`);
            try {
              const res = await transport.rpc<{ deleted?: boolean }>('companion/memory/delete', {
                id,
              });
              await syncCompanionMemories('');
              showToast(res.deleted === false ? '未找到该条记忆' : '已删除记忆');
            } catch (err) {
              showToast(`删除记忆失败: ${err instanceof Error ? err.message : String(err)}`);
            } finally {
              setCompanionBusy(null);
            }
          }}
          onUpdateProfile={async (md) => {
            setCompanionBusy('save_profile');
            try {
              await transport.rpc('companion/profile/update', { userProfileMd: md });
              setCompanionProfileMd(md);
              showToast('已保存关于你的档案');
            } catch (err) {
              showToast(`保存失败: ${err instanceof Error ? err.message : String(err)}`);
            } finally {
              setCompanionBusy(null);
            }
          }}
          onUpsertMilestone={async (payload) => {
            try {
              await transport.rpc(
                'companion/milestone/upsert',
                payload as unknown as Record<string, unknown>,
              );
              await syncCompanionMemories('');
              showToast('已记录里程碑');
            } catch (err) {
              showToast(`记录失败: ${err instanceof Error ? err.message : String(err)}`);
            }
          }}
          onDeleteMilestone={async (id) => {
            if (!state.daemonStatus.connected) {
              showToast('本地服务未连接，无法删除里程碑');
              return;
            }
            setCompanionBusy(`del_ms:${id}`);
            try {
              const res = await transport.rpc<{ deleted?: boolean }>(
                'companion/milestone/delete',
                { id },
              );
              await syncCompanionMemories('');
              showToast(res.deleted === false ? '未找到该里程碑' : '已删除里程碑');
            } catch (err) {
              showToast(`删除失败: ${err instanceof Error ? err.message : String(err)}`);
            } finally {
              setCompanionBusy(null);
            }
          }}
          onReadDiary={async (date) => {
            try {
              const res = await transport.rpc<{ date: string; content: string }>(
                'companion/diary/read',
                { date },
              );
              setSelectedDiary(res);
            } catch (err) {
              showToast(`读取日记失败: ${err instanceof Error ? err.message : String(err)}`);
            }
          }}
          onGenerateDiary={async () => {
            setCompanionBusy('gen_diary');
            try {
              const res = await transport.rpc<{ date: string; content: string }>(
                'companion/diary/generate',
                {},
              );
              setSelectedDiary(res);
              await syncCompanionDiaries();
              await syncCompanionTimeline();
              showToast(`已写下 ${res.date} 日记`);
            } catch (err) {
              showToast(`写日记失败: ${err instanceof Error ? err.message : String(err)}`);
            } finally {
              setCompanionBusy(null);
            }
          }}
          onAddStudy={async (payload) => {
            setCompanionBusy('add_study');
            try {
              const res = await transport.rpc<{ doc: CompanionStudyDoc; deduplicated?: boolean }>(
                'companion/study/add',
                payload as unknown as Record<string, unknown>,
              );
              await syncCompanionStudies();
              await syncCompanionTimeline();
              showToast(res.deduplicated ? `已在书架：《${res.doc.title}》` : `已入架：《${res.doc.title}》`);
            } catch (err) {
              showToast(`添加资料失败: ${err instanceof Error ? err.message : String(err)}`);
            } finally {
              setCompanionBusy(null);
            }
          }}
          onReadStudy={async (docId) => {
            try {
              const detail = await transport.rpc<CompanionStudyDetail>('companion/study/read', {
                docId,
              });
              setSelectedStudy(detail);
            } catch (err) {
              showToast(`读取笔记失败: ${err instanceof Error ? err.message : String(err)}`);
            }
          }}
          onStepStudy={async (docId) => {
            setCompanionBusy(`step_study:${docId}`);
            try {
              await transport.rpc('companion/study/step', { docId });
              const detail = await transport.rpc<CompanionStudyDetail>('companion/study/read', {
                docId,
              });
              setSelectedStudy(detail);
              await syncCompanionStudies();
              await syncCompanionTimeline();
              showToast(`研读完成：《${detail.doc.title}》`);
            } catch (err) {
              showToast(`研读失败: ${err instanceof Error ? err.message : String(err)}`);
            } finally {
              setCompanionBusy(null);
            }
          }}
          onRemoveStudy={async (docId) => {
            if (!state.daemonStatus.connected) {
              showToast('本地服务未连接，无法移除资料');
              return;
            }
            setCompanionBusy(`del_study:${docId}`);
            try {
              const res = await transport.rpc<{ removed?: boolean; deleted?: boolean }>(
                'companion/study/remove',
                { docId },
              );
              if (selectedStudy?.doc.docId === docId) setSelectedStudy(null);
              await syncCompanionStudies();
              const missing = res.removed === false || res.deleted === false;
              showToast(missing ? '未找到该份资料' : '已移除资料');
            } catch (err) {
              showToast(`移除失败: ${err instanceof Error ? err.message : String(err)}`);
            } finally {
              setCompanionBusy(null);
            }
          }}
          onLifeTick={async () => {
            setCompanionBusy('life_tick');
            try {
              const res = await transport.rpc<{
                lifeState?: CompanionSnapshot['lifeState'];
                proactiveMessage?: string;
                wroteDiary?: boolean;
              }>('companion/life/tick', {});
              if (res.lifeState) {
                setCompanionSnapshot((cur) =>
                  cur ? { ...cur, lifeState: res.lifeState! } : cur,
                );
              }
              await Promise.allSettled([
                syncCompanionStudies(),
                syncCompanionDiaries(),
                syncCompanionTimeline(),
              ]);
              await Promise.allSettled([syncCompanionCards(), syncCompanionLexicon()]);
              showToast(
                res.wroteDiary
                  ? '已推进生活并写下今日日记'
                  : res.proactiveMessage
                    ? '已推进生活并收到一条问候'
                    : '已推进一次生活节律',
              );
            } catch (err) {
              showToast(`推进失败: ${err instanceof Error ? err.message : String(err)}`);
            } finally {
              setCompanionBusy(null);
            }
          }}
          onSearchCards={async (query) => {
            const q = query.trim();
            if (!q) {
              setCompanionCardSearchHits(null);
              setCompanionExpandedQuery(null);
              await syncCompanionCards();
              return;
            }
            setCompanionBusy('search_cards');
            try {
              const res = await transport.rpc<{
                hits?: CompanionCardSearchHit[];
                expanded?: CompanionExpandedQuery;
              }>('companion/card/search', { query: q, scope: 'all', limit: 20 });
              setCompanionCardSearchHits(res.hits ?? []);
              setCompanionExpandedQuery(res.expanded ?? null);
            } catch (err) {
              showToast(`检索卡片失败: ${err instanceof Error ? err.message : String(err)}`);
            } finally {
              setCompanionBusy(null);
            }
          }}
          onReadCard={async (id) => {
            try {
              const res = await transport.rpc<{ card: CompanionMemoryCard }>(
                'companion/card/read',
                { id },
              );
              setSelectedCompanionCard(res.card);
            } catch (err) {
              showToast(`读取卡片失败: ${err instanceof Error ? err.message : String(err)}`);
            }
          }}
          onUpsertCard={async (card) => {
            setCompanionBusy('save_card');
            try {
              const res = await transport.rpc<{ card: CompanionMemoryCard }>(
                'companion/card/upsert',
                card as unknown as Record<string, unknown>,
              );
              setSelectedCompanionCard(res.card);
              await syncCompanionCards();
              showToast('已保存记忆卡片');
            } catch (err) {
              showToast(`保存卡片失败: ${err instanceof Error ? err.message : String(err)}`);
            } finally {
              setCompanionBusy(null);
            }
          }}
          onDeleteCard={async (id) => {
            if (!state.daemonStatus.connected) {
              showToast('本地服务未连接，无法删除卡片');
              return;
            }
            setCompanionBusy(`del_card:${id}`);
            try {
              const res = await transport.rpc<{ deleted?: boolean }>('companion/card/delete', {
                id,
              });
              if (selectedCompanionCard?.id === id) setSelectedCompanionCard(null);
              setCompanionCardSearchHits((cur) =>
                cur ? cur.filter((h) => h.card.id !== id) : cur,
              );
              await syncCompanionCards();
              showToast(res.deleted === false ? '未找到该记忆卡片' : '已删除卡片');
            } catch (err) {
              showToast(`删除卡片失败: ${err instanceof Error ? err.message : String(err)}`);
            } finally {
              setCompanionBusy(null);
            }
          }}
          onUpsertLexicon={async (entry) => {
            setCompanionBusy('save_lexicon');
            try {
              await transport.rpc<CompanionLexiconEntry>(
                'companion/lexicon/upsert',
                entry as unknown as Record<string, unknown>,
              );
              await syncCompanionLexicon();
              showToast('已保存词条');
            } catch (err) {
              showToast(`保存词条失败: ${err instanceof Error ? err.message : String(err)}`);
            } finally {
              setCompanionBusy(null);
            }
          }}
          onDeleteLexicon={async (id) => {
            if (!state.daemonStatus.connected) {
              showToast('本地服务未连接，无法删除词条');
              return;
            }
            setCompanionBusy(`del_lex:${id}`);
            try {
              const res = await transport.rpc<{ deleted?: boolean }>('companion/lexicon/delete', {
                id,
              });
              await syncCompanionLexicon();
              showToast(res.deleted === false ? '未找到该词条' : '已删除词条');
            } catch (err) {
              showToast(`删除词条失败: ${err instanceof Error ? err.message : String(err)}`);
            } finally {
              setCompanionBusy(null);
            }
          }}
          onMaintainLexicon={async () => {
            setCompanionBusy('maintain_lexicon');
            try {
              const res = await transport.rpc<{
                report: CompanionLexiconReport;
                lexicon?: CompanionLexiconStore;
              }>('companion/lexicon/maintain', {});
              if (res.lexicon) setCompanionLexicon(res.lexicon);
              await syncCompanionLexicon();
              showToast(
                `词表已维护：合并 ${res.report.mergedClusters} / 新增 ${res.report.addedFromMisses + res.report.addedFromSuggestions} / 修剪 ${res.report.prunedEntries}`,
              );
            } catch (err) {
              showToast(`词表维护失败: ${err instanceof Error ? err.message : String(err)}`);
            } finally {
              setCompanionBusy(null);
            }
          }}
          onRollbackLexicon={async () => {
            setCompanionBusy('rollback_lexicon');
            try {
              const res = await transport.rpc<{ lexicon: CompanionLexiconStore }>(
                'companion/lexicon/rollback',
                {},
              );
              setCompanionLexicon(res.lexicon);
              await syncCompanionLexicon();
              showToast('已回滚至上一版词表');
            } catch (err) {
              showToast(`回滚失败: ${err instanceof Error ? err.message : String(err)}`);
            } finally {
              setCompanionBusy(null);
            }
          }}
          onUpdateRelationship={async (patch) => {
            setCompanionBusy('save_rel');
            try {
              const res = await transport.rpc<{ relationship: CompanionRelationshipState }>(
                'companion/relationship/update',
                patch,
              );
              setCompanionSnapshot((cur) =>
                cur ? { ...cur, relationship: res.relationship } : cur,
              );
              showToast('已更新关系与约定');
            } catch (err) {
              showToast(`更新失败: ${err instanceof Error ? err.message : String(err)}`);
            } finally {
              setCompanionBusy(null);
            }
          }}
          onPickStudyFile={transport.pickStudyFile ? () => transport.pickStudyFile!() : undefined}
          onPickStudyDir={
            transport.pickProjectFolder ? () => transport.pickProjectFolder!() : undefined
          }
          stageOpen={companionStageOpen}
          onToggleStage={() => setCompanionStageOpen((v) => !v)}
          loadedAvatarAsset={loadedAvatarAsset}
          speakingMessageId={speakingMessageId}
          mouthLevel={mouthLevel}
          voiceListening={voiceListening}
          webPetOpen={webPetOpen}
          onToggleWebPet={() => setWebPetOpen((v) => !v)}
          onSpeakMessage={speakCompanionMessage}
          onStopSpeaking={stopCompanionSpeaking}
          onToggleVoiceInput={toggleCompanionVoiceInput}
          onOpenPetWindow={() => {
            if (transport.openCompanionPetWindow) {
              if (petOpeningRef.current) return;
              petOpeningRef.current = true;
              const onTop = companionSnapshot?.persona.avatar?.petAlwaysOnTop ?? true;
              void transport
                .openCompanionPetWindow(onTop)
                .then((opened) => {
                  if (opened) {
                    showToast('已打开桌宠悬浮窗');
                  } else {
                    setWebPetOpen((v) => !v);
                  }
                })
                .catch((err) => {
                  showToast(`打开桌宠失败: ${err instanceof Error ? err.message : String(err)}`);
                  setWebPetOpen((v) => !v);
                })
                .finally(() => {
                  petOpeningRef.current = false;
                });
            } else {
              setWebPetOpen((v) => !v);
            }
          }}
          onPickAvatarAsset={
            transport.pickAvatarAsset
              ? (kind) => transport.pickAvatarAsset!(kind)
              : undefined
          }
          onPreviewAvatarPath={(kind, modelPath) =>
            setAvatarPreviewOverride(kind ? { kind, modelPath } : null)
          }
          onSkipOnboarding={async () => {
            if (!state.daemonStatus.connected) return;
            try {
              const snap = await transport.rpc<CompanionSnapshot>('companion/update', {
                onboardingCompleted: true,
              });
              setCompanionSnapshot(snap);
            } catch {
              // Keep local dismissal even if background persist fails.
            }
          }}
          onCompleteOnboarding={async (payload) => {
            setCompanionBusy('onboarding');
            try {
              const snap = await transport.rpc<CompanionSnapshot>(
                'companion/update',
                payload.personaPatch,
              );
              setCompanionSnapshot(snap);
              setAvatarPreviewOverride(null);
              if (payload.userProfileMd) {
                await transport.rpc('companion/profile/update', {
                  userProfileMd: payload.userProfileMd,
                });
                setCompanionProfileMd(payload.userProfileMd);
              }
              if (payload.boundariesNote) {
                const relRes = await transport.rpc<{ relationship: CompanionRelationshipState }>(
                  'companion/relationship/update',
                  { boundariesNote: payload.boundariesNote },
                );
                setCompanionSnapshot((cur) =>
                  cur ? { ...cur, relationship: relRes.relationship } : cur,
                );
              }
              showToast('伴侣设定已保存');
              if (payload.starterPrompt) {
                try {
                  let tid = companionThreadIdRef.current || snap.persona.threadId || '';
                  if (!tid) {
                    const ensure = await transport.rpc<{
                      workspaceDir?: string;
                      threadId?: string;
                      needsCreate?: boolean;
                    }>('companion/ensure_thread', {});
                    if (ensure.threadId && !ensure.needsCreate) {
                      tid = ensure.threadId;
                    } else {
                      const cwd = ensure.workspaceDir || snap.workspaceDir || '';
                      const started = await transport.rpc<{ threadId: string; cwd?: string }>(
                        'thread/start',
                        {
                          cwd,
                          clientOperationId: makeClientOperationId('compthread'),
                        },
                      );
                      tid = started.threadId;
                      await transport
                        .rpc('companion/update', { threadId: tid })
                        .catch(() => undefined);
                      dispatch({
                        type: 'RPC_EVENT',
                        method: 'thread/started',
                        params: { threadId: tid, cwd: started.cwd || cwd },
                      });
                    }
                    setCompanionThreadId(tid);
                  } else {
                    await ensureThreadResumedBeforeTurn({
                      threadId: tid,
                      isActive: Boolean(stateRef.current.activeThreads[tid]),
                      rpc: (method, params) => transport.rpc(method, params),
                    });
                  }
                  dispatch({
                    type: 'APPEND_OPTIMISTIC_USER_ITEM',
                    threadId: tid,
                    text: payload.starterPrompt,
                  });
                  await transport.rpc('turn/start', {
                    threadId: tid,
                    text: payload.starterPrompt,
                    clientOperationId: makeClientOperationId('compturn'),
                  });
                } catch (sendErr) {
                  showToast(
                    `设定已保存，但发送开场白失败: ${sendErr instanceof Error ? sendErr.message : String(sendErr)}`,
                  );
                }
              }
            } catch (err) {
              showToast(`保存伴侣设定失败: ${err instanceof Error ? err.message : String(err)}`);
              throw err;
            } finally {
              setCompanionBusy(null);
            }
          }}
          onShowToast={showToast}
          hasUpdateAvailable={hasAnyUpdate(updateReport)}
          onOpenUpdateModal={openUpdateModal}
          jumpRequest={companionJumpRequest}
          onJumpHandled={() => setCompanionJumpRequest(null)}
        />

        <QuickSwitcher
          open={switcherOpen}
          workspaces={devWorkspaces}
          threads={devThreads}
          nodes={state.nodes}
          splitMode={state.splitMode}
          theme={state.theme}
          appMode={appMode}
          threadData={state.threadData}
          companionThreadId={companionThreadId}
          companionName={companionSnapshot?.persona.name || '林汐'}
          onDeepSearchThreads={state.daemonStatus.connected ? handleDeepSearchThreads : undefined}
          deepSearching={deepSearchingThreads}
          unloadedThreadCount={unloadedThreadCount}
          onClose={() => setSwitcherOpen(false)}
          onSelect={handleSwitcherSelect}
        />

        <ConnectionModal
          open={connModalOpen}
          isTauri={isTauri}
          status={state.daemonStatus}
          binaryPath={binaryPath}
          onClose={() => setConnModalOpen(false)}
          onConnectLocal={async (profile, nextBinary) => {
            const normalized = nextBinary?.trim() || '';
            setBinaryPath(normalized);
            binaryPathRef.current = normalized;
            await runConnect({ profile, binaryPathOverride: normalized || undefined });
          }}
          onConnectRemote={async (opts) => {
            if (!transport.connectRemote) return;
            const st = await transport.connectRemote(opts);
            dispatch({ type: 'SET_DAEMON_STATUS', status: st });
            if (st.connected) {
              void syncAllSnapshots();
              void syncIdeas();
              void syncCompanionAll();
            }
          }}
          onPickBinary={transport.pickLubancodeBinary ? handlePickBinary : undefined}
          onClearBinary={handleClearBinary}
          onDisconnect={async () => {
            await transport.disconnect();
          }}
        />

        <UpdateModal
          open={updateModalOpen}
          studioVersion={studioVersion}
          platform={studioPlatform}
          report={updateReport}
          checking={updateChecking}
          error={updateError}
          includePrerelease={includePrerelease}
          cliUpdating={cliUpdating}
          cliResult={cliUpdateResult}
          connected={state.daemonStatus.connected}
          isTauri={isTauri}
          onClose={() => setUpdateModalOpen(false)}
          onTogglePrerelease={(next) => {
            setIncludePrerelease(next);
            void handleCheckUpdates(false, next);
          }}
          onCheck={() => handleCheckUpdates(false)}
          onApplyCliUpdate={handleApplyCliUpdate}
          onRestartDaemon={handleRestartLocalDaemon}
          onOpenUrl={handleOpenExternalUrl}
        />

        {toast && <div className="toast" role="status">{toast}</div>}
      </>
    );
  }

  return (
    <div
      className={`studio-shell ${state.sidebarCollapsed ? 'sb-collapsed' : ''} ${state.inspectorOpen ? '' : 'insp-collapsed'}`}
    >
      {!state.sidebarCollapsed && (
        <Sidebar
          theme={state.theme}
          daemonStatus={state.daemonStatus}
          connecting={connecting}
          transportKind={transport.kind}
          companionUnread={companionUnread}
          hasUpdateAvailable={hasAnyUpdate(updateReport)}
          inbox={inbox}
          groups={groups}
          ungroupedThreads={ungrouped}
          nodes={state.nodes}
          remoteSessions={state.remoteSessions}
          collapsedWorkspaces={state.collapsedWorkspaces}
          focusedThreadId={
            focusedSelection.targetType === 'local' ? focusedSelection.threadId : undefined
          }
          focusedRemoteKey={focusedRemoteKey}
          selectedWorkspaceKey={activeWorkspace?.workspaceKey}
          onSwitchToCompanion={() => handleSwitchMode('companion')}
          onToggleCollapse={() => dispatch({ type: 'TOGGLE_SIDEBAR' })}
          onToggleTheme={() =>
            dispatch({ type: 'SET_THEME', theme: state.theme === 'dark' ? 'light' : 'dark' })
          }
          onOpenSwitcher={() => setSwitcherOpen(true)}
          onOpenConnectionModal={() => setConnModalOpen(true)}
          onOpenSettings={() => dispatch({ type: 'SET_INSPECTOR_TAB', tab: 'settings' })}
          onOpenUpdateModal={openUpdateModal}
          onNewChat={handleNewChat}
          onAddProject={() => void handleAddProjectTrigger()}
          onToggleWorkspaceGroup={(workspaceKey) =>
            dispatch({ type: 'TOGGLE_WORKSPACE_COLLAPSED', workspaceKey })
          }
          onNewThreadInWorkspace={(ws) => void handleNewThreadInWorkspace(ws)}
          onInspectWorkspace={(ws) => {
            dispatch({ type: 'SELECT_WORKSPACE', workspaceKey: ws.workspaceKey });
            dispatch({ type: 'SET_INSPECTOR_TAB', tab: 'changes' });
            void syncWorkspaceInspect(ws.workspaceKey);
          }}
          onRenameWorkspace={(ws, name) => handleRenameWorkspace(ws, name)}
          onRemoveWorkspace={(ws) => void handleRemoveWorkspace(ws)}
          onDeleteThread={handleDeleteThread}
          onSelectThread={handleSelectThread}
          onSelectNode={handleSelectNode}
          onSelectRemoteSession={handleSelectRemoteSession}
          onRespondPermission={(item, decision) => void handleRespondPermission(item, decision)}
          onRespondQuestion={(item, answers, cancelled) =>
            void handleRespondQuestion(item, answers, cancelled)
          }
          onRespondAssistantApproval={(item, decision) =>
            void handleRespondAssistantApproval(item, decision)
          }
          onRespondRemoteApproval={(item, decision) =>
            void handleRespondRemoteApproval(item, decision)
          }
        />
      )}

      <main className={`studio-canvas ${state.splitMode === 'split' ? 'canvas-split' : 'canvas-single'}`}>
        {renderPane('primary')}
        {state.splitMode === 'split' && (
          <>
            <div className="split-divider" aria-hidden="true" />
            {renderPane('secondary')}
          </>
        )}
      </main>

      {state.inspectorOpen && (
        <InspectorPanel
          tab={state.inspectorTab}
          workspace={activeWorkspace}
          inspect={activeInspect}
          sessionDiffs={sessionDiffs}
          tasks={state.tasks}
          ideas={ideas}
          ideaCounts={ideaCounts}
          experiments={state.experiments}
          experimentsConfigured={state.experimentsConfigured}
          configStatus={state.configStatus}
          channels={state.channels}
          channelsHint={state.channelsHint}
          channelsError={state.channelsError}
          serviceStatus={state.serviceStatus}
          isTauri={isTauri}
          showContextRing={state.showContextRing}
          onToggleShowContextRing={(show) =>
            dispatch({ type: 'SET_SHOW_CONTEXT_RING', show })
          }
          onSwitchProvider={async (providerName, model) => {
            await handleSwitchModel(state.focusedPaneId, {
              provider: providerName,
              model: model || state.configStatus?.model || '',
            });
          }}
          onTabChange={(tab) => dispatch({ type: 'SET_INSPECTOR_TAB', tab })}
          onClose={() => dispatch({ type: 'SET_INSPECTOR_OPEN', open: false })}
          onRefreshInspect={() => {
            if (activeWorkspace) void syncWorkspaceInspect(activeWorkspace.workspaceKey);
          }}
          onRefreshTasks={async () => {
            try {
              const tRes = await transport.rpc<{ tasks?: TaskSummary[] }>('task/list', {});
              if (tRes.tasks) dispatch({ type: 'SET_TASKS', tasks: tRes.tasks });
              const eRes = await transport.rpc<{ jobs?: ExperimentJob[]; configured?: boolean }>(
                'experiment/list',
                {},
              );
              dispatch({
                type: 'SET_EXPERIMENTS',
                jobs: eRes.jobs ?? [],
                configured: Boolean(eRes.configured),
              });
            } catch (err) {
              showToast(`刷新任务失败: ${err instanceof Error ? err.message : String(err)}`);
            }
          }}
          onRefreshIdeas={() => {
            void syncIdeas();
          }}
          onIdeaAction={async (action, idea) => {
            try {
              if (action === 'accept') {
                await transport.rpc('idea/accept', {
                  ideaId: idea.ideaId,
                  expectedRevision: idea.revision,
                });
                if (idea.proposedPrompt) {
                  const paneId = state.focusedPaneId;
                  const sel = state.panes[paneId];
                  const draftKey =
                    sel.targetType === 'remote'
                      ? `remote:${sel.nodeId}:${sel.sessionId}`
                      : sel.targetType === 'local'
                        ? `local:${sel.threadId}`
                        : `empty:${paneId}`;
                  dispatch({ type: 'SET_DRAFT', key: draftKey, value: idea.proposedPrompt });
                  showToast('已接受并填入当前输入框');
                } else {
                  showToast('已接受建议');
                }
              } else if (action === 'snooze') {
                await transport.rpc('idea/snooze', {
                  ideaId: idea.ideaId,
                  expectedRevision: idea.revision,
                  snoozeUntilMs: Date.now() + 3600 * 1000,
                });
                showToast('已暂缓 1 小时');
              } else {
                await transport.rpc('idea/dismiss', {
                  ideaId: idea.ideaId,
                  expectedRevision: idea.revision,
                });
                showToast('已忽略该建议');
              }
              await syncIdeas();
            } catch (err) {
              showToast(err instanceof Error ? err.message : String(err));
            }
          }}
          onCreateTask={async (payload) => {
            try {
              await transport.rpc('task/create', {
                prompt: payload.prompt,
                clientOperationId: makeClientOperationId('task'),
                ...(payload.scheduleKind === 'interval'
                  ? { intervalSeconds: payload.intervalSeconds }
                  : { cronExpr: payload.cronExpr }),
              });
              const tRes = await transport.rpc<{ tasks?: TaskSummary[] }>('task/list', {});
              if (tRes.tasks) dispatch({ type: 'SET_TASKS', tasks: tRes.tasks });
              showToast('已创建定时任务');
            } catch (err) {
              showToast(`创建任务失败: ${err instanceof Error ? err.message : String(err)}`);
            }
          }}
          onTaskAction={async (action, jobId) => {
            try {
              const params =
                action === 'run-now'
                  ? { jobId, clientOperationId: makeClientOperationId('runnow') }
                  : { jobId };
              await transport.rpc(`task/${action}`, params);
              const tRes = await transport.rpc<{ tasks?: TaskSummary[] }>('task/list', {});
              if (tRes.tasks) dispatch({ type: 'SET_TASKS', tasks: tRes.tasks });
              const label =
                action === 'run-now'
                  ? '已触发立即执行'
                  : action === 'pause'
                    ? '已暂停任务'
                    : action === 'resume'
                      ? '已恢复任务'
                      : '已取消任务';
              showToast(label);
            } catch (err) {
              showToast(`操作任务失败: ${err instanceof Error ? err.message : String(err)}`);
            }
          }}
          onCancelExperiment={async (jobId) => {
            try {
              await transport.rpc('experiment/cancel', { jobId });
              const eRes = await transport.rpc<{ jobs?: ExperimentJob[]; configured?: boolean }>(
                'experiment/list',
                {},
              );
              dispatch({
                type: 'SET_EXPERIMENTS',
                jobs: eRes.jobs ?? [],
                configured: Boolean(eRes.configured),
              });
              showToast('已请求取消实验');
            } catch (err) {
              showToast(`取消实验失败: ${err instanceof Error ? err.message : String(err)}`);
            }
          }}
          onSaveConfig={async (payload) => {
            try {
              await transport.rpc('config/model/set', {
                ...(payload.name ? { name: payload.name } : {}),
                baseUrl: payload.baseUrl,
                model: payload.model,
                wire: payload.wire,
                ...(payload.apiKey ? { apiKey: payload.apiKey } : {}),
                ...(payload.keyEnv ? { keyEnv: payload.keyEnv } : {}),
              });
              const cfg = await transport.rpc<ConfigStatus>('config/status', {});
              dispatch({ type: 'SET_CONFIG_STATUS', status: cfg });
              return { ok: true, detail: '模型配置已保存（连通性需单独测试）' };
            } catch (err) {
              return {
                ok: false,
                detail: err instanceof Error ? err.message : String(err),
              };
            }
          }}
          onTestConfig={async () => {
            try {
              const res = await transport.rpc<{ reachable?: boolean; detail?: string }>(
                'config/test',
                {},
              );
              return {
                reachable: Boolean(res.reachable),
                detail: res.detail || (res.reachable ? 'TCP 端点可达' : '不可达'),
              };
            } catch (err) {
              return {
                reachable: false,
                detail: err instanceof Error ? err.message : String(err),
              };
            }
          }}
          onGenerateEnrollToken={async () => {
            try {
              const res = await transport.rpc<{
                token?: string;
                fingerprint?: string;
                expiresAtMs?: number;
              }>('node/enroll_token', {});
              return res;
            } catch (err) {
              return { error: err instanceof Error ? err.message : String(err) };
            }
          }}
          onOpenConnectionModal={() => setConnModalOpen(true)}
          studioVersion={studioVersion}
          cliVersion={updateReport?.cli.currentVersion}
          hasUpdateAvailable={hasAnyUpdate(updateReport)}
          onOpenUpdateModal={openUpdateModal}
        />
      )}

      <QuickSwitcher
        open={switcherOpen}
        workspaces={devWorkspaces}
        threads={devThreads}
        nodes={state.nodes}
        splitMode={state.splitMode}
        theme={state.theme}
        appMode={appMode}
        threadData={state.threadData}
        companionThreadId={companionThreadId}
        companionName={companionSnapshot?.persona.name || '林汐'}
        onDeepSearchThreads={state.daemonStatus.connected ? handleDeepSearchThreads : undefined}
        deepSearching={deepSearchingThreads}
        unloadedThreadCount={unloadedThreadCount}
        onClose={() => setSwitcherOpen(false)}
        onSelect={handleSwitcherSelect}
      />

      <AddProjectModal
        open={addProjectOpen}
        onClose={() => setAddProjectOpen(false)}
        onSubmit={handleAddProjectSubmit}
      />

      <ConnectionModal
        open={connModalOpen}
        isTauri={isTauri}
        status={state.daemonStatus}
        binaryPath={binaryPath}
        onClose={() => setConnModalOpen(false)}
        onConnectLocal={async (profile, nextBinary) => {
          const normalized = nextBinary?.trim() || '';
          setBinaryPath(normalized);
          binaryPathRef.current = normalized;
          await runConnect({ profile, binaryPathOverride: normalized || undefined });
        }}
        onConnectRemote={async (opts) => {
          if (!transport.connectRemote) return;
          const st = await transport.connectRemote(opts);
          dispatch({ type: 'SET_DAEMON_STATUS', status: st });
          if (st.connected) {
            void syncAllSnapshots();
            void syncIdeas();
            void syncCompanionAll();
          }
        }}
        onPickBinary={transport.pickLubancodeBinary ? handlePickBinary : undefined}
        onClearBinary={handleClearBinary}
        onDisconnect={async () => {
          await transport.disconnect();
        }}
      />

      <UpdateModal
        open={updateModalOpen}
        studioVersion={studioVersion}
        platform={studioPlatform}
        report={updateReport}
        checking={updateChecking}
        error={updateError}
        includePrerelease={includePrerelease}
        cliUpdating={cliUpdating}
        cliResult={cliUpdateResult}
        connected={state.daemonStatus.connected}
        isTauri={isTauri}
        onClose={() => setUpdateModalOpen(false)}
        onTogglePrerelease={(next) => {
          setIncludePrerelease(next);
          void handleCheckUpdates(false, next);
        }}
        onCheck={() => handleCheckUpdates(false)}
        onApplyCliUpdate={handleApplyCliUpdate}
        onRestartDaemon={handleRestartLocalDaemon}
        onOpenUrl={handleOpenExternalUrl}
      />

      {toast && <div className="toast" role="status">{toast}</div>}
    </div>
  );
}
export default App;
