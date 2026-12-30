export type ThemeMode = 'dark' | 'light';
export type SplitMode = 'single' | 'split';
export type PaneId = 'primary' | 'secondary';
export type InspectorTab = 'changes' | 'tasks' | 'ideas' | 'settings';
export type AppMode = 'dev' | 'companion';
export type CompanionDrawerTab = 'soul' | 'memory' | 'study' | 'life';
export type ExternalTarget = 'vscode' | 'cursor' | 'zed' | 'terminal' | 'file_manager';

export interface ProviderSummary {
  name: string;
  model: string;
  wire: string;
}

export interface DaemonStatus {
  connected: boolean;
  mode?: string;
  url?: string;
  port?: number;
  profile?: string;
  pid?: number | null;
  binaryPath?: string | null;
  lastError?: string | null;
}

export interface WorkspaceSummary {
  workspaceKey: string;
  displayName: string;
  rootPath: string;
  identityKind?: string;
  pinned?: boolean;
  lastOpenedAtMs?: number;
  branch?: string;
  dirtyCount?: number;
  aheadCount?: number;
  behindCount?: number;
  gitOk?: boolean;
  activeSessionCount?: number;
  totalSessionCount?: number;
  pendingApprovalCount?: number;
}

export interface WorkspaceFileEntry {
  status: string;
  path: string;
  staged?: boolean;
  unstaged?: boolean;
}

export interface WorkspaceInspectResult {
  workspaceKey?: string;
  rootPath: string;
  gitOk: boolean;
  branch?: string;
  aheadCount?: number;
  behindCount?: number;
  dirtyCount?: number;
  files: WorkspaceFileEntry[];
}

export interface ActiveThreadEntry {
  threadId: string;
  cwd?: string;
  turnRunning?: boolean;
  turnId?: string;
  pendingApprovals?: number;
}

export interface ThreadSummary {
  threadId: string;
  cwd?: string;
  workspaceKey?: string;
  title?: string;
  firstUserText?: string;
  createdAt?: string | number;
  updatedAt?: string | number;
  createdAtMs?: number;
  updatedAtMs?: number;
  messageCount?: number;
  runKind?: string;
  archived?: boolean;
  active?: boolean;
  externalActive?: boolean;
  locked?: boolean;
  turnRunning?: boolean;
  turnId?: string;
  pendingApprovals?: number;
  sourceFormat?: string;
}

export interface DiffRow {
  kind: 'context' | 'del' | 'add';
  text: string;
  oldNo: number;
  newNo: number;
}

export interface DiffTable {
  path: string;
  located: boolean;
  replacedCount: number;
  oldExists: boolean;
  addedLines: number;
  removedLines: number;
  rows: DiffRow[];
}

export type StreamItemKind =
  | 'user'
  | 'assistant'
  | 'thinking'
  | 'tool'
  | 'command'
  | 'diff'
  | 'notice';

export type StreamItemStatus =
  | 'pending'
  | 'running'
  | 'succeeded'
  | 'failed'
  | 'declined'
  | 'cancelled';

export type ApprovalModeValue = 'default' | 'accept_edits' | 'auto' | 'yolo';

export interface DraftImageAttachment {
  id: string;
  mediaType: string;
  data: string; // pure base64 without data: prefix
  previewUrl: string;
  filename?: string;
  width?: number;
  height?: number;
  sizeBytes: number;
}

export interface DraftFileAttachment {
  id: string;
  path: string;
  source: 'workspace' | 'local';
  sizeBytes: number;
  content?: string;
  truncated?: boolean;
}

export interface WorkspaceListedFile {
  path: string;
  sizeBytes?: number;
}

export interface SubagentChildTool {
  id: string;
  toolName: string;
  inputSummary?: string;
  status: StreamItemStatus;
  isError?: boolean;
  startedAtMs?: number;
  endedAtMs?: number;
}

export interface StreamItem {
  id: string;
  kind: StreamItemKind;
  role?: 'user' | 'assistant' | 'system';
  turnId?: string;
  toolName?: string;
  toolCallId?: string;
  resultId?: string;
  sessionId?: string;
  nodeId?: string;
  text: string;
  images?: DraftImageAttachment[];
  files?: DraftFileAttachment[];
  input?: Record<string, unknown> | string | null;
  resultText?: string;
  fullResultText?: string;
  fullResultLoaded?: boolean;
  resultAvailable?: boolean;
  isError?: boolean;
  errorCode?: string;
  exitCode?: number | null;
  status: StreamItemStatus;
  startedAtMs?: number;
  endedAtMs?: number;
  diff?: DiffTable;
  subagentSteps?: number;
  subagentTools?: number;
  subagentLiveText?: string;
  subagentChildTools?: SubagentChildTool[];
  timestampMs?: number;
}

export interface TurnUsage {
  inputTokens?: number;
  outputTokens?: number;
  cacheReadTokens?: number;
  cacheCreationTokens?: number;
  outputReasoningTokens?: number;
}

export interface ContextPressure {
  usedTokens?: number;
  limitTokens?: number;
  projectedTokens?: number;
  windowTokens?: number;
  ratio?: number;
  level?: string;
  phase?: string;
  [key: string]: unknown;
}

export interface PendingPermissionRequest {
  source: 'local_permission';
  requestId: string;
  rpcId?: number;
  threadId: string;
  turnId?: string;
  tool: string;
  toolUseId?: string;
  reason?: string;
  input?: Record<string, unknown>;
  createdAtMs: number;
}

export interface QuestionOption {
  label: string;
  description?: string;
}

export interface PendingUserAsk {
  source: 'local_ask';
  requestId: string;
  rpcId?: number;
  threadId: string;
  turnId?: string;
  header?: string;
  question: string;
  options: QuestionOption[];
  multiSelect?: boolean;
  createdAtMs: number;
}

export interface PendingAssistantApproval {
  source: 'assistant_approval';
  requestId: string;
  jobId?: string;
  occurrenceId?: string;
  toolUseId?: string;
  toolName: string;
  inputPreview?: string;
  timeoutMs?: number;
  createdAtMs: number;
}

export interface RemoteApprovalMaterial {
  requestId: string;
  sessionId: string;
  toolName: string;
  toolClass: string;
  argumentsSha256: string;
  policyVersion: string;
  expiresAtMs?: number;
  summaryFields?: Record<string, string>;
  truncated?: boolean;
  redacted?: boolean;
  requiresLocalFallback: boolean;
  fallbackReason?: string;
}

export interface PendingRemoteApproval {
  source: 'remote_approval';
  nodeId: string;
  requestId: string;
  material: RemoteApprovalMaterial;
  recordedAtMs: number;
}

export type UnifiedApprovalItem =
  | PendingPermissionRequest
  | PendingUserAsk
  | PendingAssistantApproval
  | PendingRemoteApproval;

export type NodeHealthKind = 'healthy' | 'busy' | 'degraded' | 'recovering' | 'offline';

export interface NodeSummary {
  nodeId: string;
  label: string;
  bootId?: string;
  state: string;
  alive?: boolean;
  online?: boolean;
  acceptingWork?: boolean;
  lastContactMs?: number;
  activeWorkers?: number;
  workerConcurrencyLimit?: number;
  activeExperiments?: number;
  reasonCode?: string;
  isLocal?: boolean;
}

export interface RemoteSessionBinding {
  nodeId: string;
  projectId: string;
  projectPath?: string;
  sessionId: string;
  resultSyncMode: 'preview' | 'full';
  policyVersion?: string;
  sessionPolicyVersion?: string;
  status?: string;
  createdAtMs?: number;
  updatedAtMs?: number;
}

export interface RemoteStreamRecord {
  nodeId: string;
  sessionId: string;
  uiStreamId: string;
  uiSeq: number;
  sourceId: string;
  kind: string;
  payload: Record<string, unknown>;
  policyVersion: string;
  recordSha256: string;
}

export interface RemoteStreamState {
  seenKeys: Record<string, boolean>;
  records: RemoteStreamRecord[];
  lastUiSeq: number;
  uiStreamId: string;
  historyGap: boolean;
}

export interface ExperimentJob {
  jobId: string;
  sessionId: string;
  projectId: string;
  clientJobId: string;
  runnerId?: string;
  state: string;
  dispatchState?: string;
  errorCode?: string;
  cancelRequested?: boolean;
  cancelDelivered?: boolean;
  createdAtMs?: number;
  updatedAtMs?: number;
  exitCode?: number | null;
  fullLogDisabled?: boolean;
}

export interface TaskLatestOccurrence {
  occurrenceId?: string;
  state?: string;
  outcome?: string;
  detail?: string;
  settledAtMs?: number;
  result?: Record<string, unknown>;
}

export interface TaskSummary {
  jobId: string;
  prompt: string;
  state: string;
  scheduleKind: 'once' | 'interval' | 'cron' | string;
  dueAtMs?: number;
  revision?: number;
  createdAtMs?: number;
  schedule?: Record<string, unknown>;
  latest?: TaskLatestOccurrence;
}

export interface ThinkLevelOption {
  effort: string;
  description?: string;
}

export interface ProviderModelOption {
  id: string;
  name: string;
  description?: string;
  providerPreset?: string;
  contextWindowTokens?: number;
  defaultThink?: string;
  supportedThinkLevels?: ThinkLevelOption[];
}

export interface ConfiguredProviderSummary {
  name: string;
  model?: string;
  wire?: string;
  baseUrl?: string;
  authMode?: string;
  keyEnv?: string;
  apiKeyConfigured?: boolean;
  reasoningEffort?: string;
  contextWindowTokens?: number;
  active?: boolean;
  models?: ProviderModelOption[];
}

export interface ProviderPresetOption {
  id: string;
  name: string;
  description?: string;
  wire: string;
  baseUrl: string;
  keyEnv?: string;
  defaultModel?: string;
}

export interface ConfigStatus {
  configured: boolean;
  provider?: string;
  model?: string;
  wire?: string;
  baseUrl?: string;
  apiKeyConfigured?: boolean;
  apiKeySource?: string;
  keySource?: string;
  userAgent?: string;
  userAgentPresets?: Array<{ id: string; name: string; value: string }>;
  availableProviders?: ProviderSummary[];
  reasoningEffort?: string;
  approvalMode?: ApprovalModeValue | string;
  contextWindowTokens?: number;
  thinkingDeclined?: boolean;
  supportedThinkLevels?: ThinkLevelOption[];
  providers?: ConfiguredProviderSummary[];
  catalogModels?: ProviderModelOption[];
  providerPresets?: ProviderPresetOption[];
}

export interface ChannelAccount {
  channelId: string;
  accountId: string;
  fourState?: Record<string, unknown> | string;
  online?: boolean;
  pairingParseOk?: boolean;
  pendingPairings?: Array<{ senderId: string; expiresAtMs: number }>;
  fourStateLines?: string[];
}

export interface GatewayServiceStatus {
  installed?: boolean;
  running?: boolean;
  state?: string;
  detail?: string;
  [key: string]: unknown;
}

export interface PaneSelection {
  targetType: 'empty' | 'local' | 'remote';
  workspaceKey?: string;
  threadId?: string;
  nodeId?: string;
  sessionId?: string;
  projectId?: string;
  resultSyncMode?: 'preview' | 'full';
}

export interface ThreadRuntimeData {
  items: StreamItem[];
  lastSeq: number;
  sourceFormat?: string;
  running: boolean;
  turnId?: string;
  usage?: TurnUsage;
  model?: string;
  context?: ContextPressure;
  loaded: boolean;
  error?: string;
}

export interface StudioState {
  theme: ThemeMode;
  showContextRing: boolean;
  sidebarCollapsed: boolean;
  inspectorOpen: boolean;
  inspectorTab: InspectorTab;
  splitMode: SplitMode;
  focusedPaneId: PaneId;
  panes: Record<PaneId, PaneSelection>;
  daemonStatus: DaemonStatus;
  workspaces: WorkspaceSummary[];
  hiddenWorkspaceKeys: string[];
  hiddenWorkspacePaths: string[];
  workspaceInspects: Record<string, WorkspaceInspectResult>;
  threads: ThreadSummary[];
  activeThreads: Record<string, ActiveThreadEntry>;
  threadData: Record<string, ThreadRuntimeData>;
  nodes: NodeSummary[];
  remoteSessions: RemoteSessionBinding[];
  remoteStreams: Record<string, RemoteStreamState>;
  remoteTurnRunning: Record<string, boolean>;
  remoteReadyResults: Record<string, boolean>;
  localPermissions: PendingPermissionRequest[];
  localQuestions: PendingUserAsk[];
  assistantApprovals: PendingAssistantApproval[];
  remoteApprovals: PendingRemoteApproval[];
  tasks: TaskSummary[];
  experiments: ExperimentJob[];
  experimentsConfigured: boolean;
  configStatus: ConfigStatus | null;
  channels: ChannelAccount[];
  channelsHint?: string;
  channelsError?: string;
  serviceStatus: GatewayServiceStatus | null;
  collapsedWorkspaces: Record<string, boolean>;
  drafts: Record<string, string>;
  draftImages: Record<string, DraftImageAttachment[]>;
  draftFiles: Record<string, DraftFileAttachment[]>;
  composerTargetNode: Record<PaneId, string>; // 'local' or nodeId
  composerFullResult: Record<PaneId, boolean>;
  composerApprovalMode: Record<PaneId, ApprovalModeValue>;
  composerReasoningEffort: Record<PaneId, string>;
  selectedWorkspaceKey?: string;
  lastError?: string | null;
}

export interface TransportEventPayload {
  kind: 'rpc_event' | 'rpc_request' | 'daemon_status' | 'reconnected';
  method?: string;
  id?: number;
  params?: Record<string, unknown>;
  status?: DaemonStatus;
}

export interface IdeaCounts {
  pending: number;
  snoozed: number;
  accepted: number;
  dismissed: number;
  expired: number;
}

export interface IdeaCardRecord {
  ideaId: string;
  title: string;
  summary: string;
  proposedPrompt: string;
  disclosureHint: string;
  triggerKind: string;
  riskLevel: 'read_only' | 'external_action' | 'sensitive' | string;
  sensitivity: string;
  sourceSignalIds: string[];
  dedupeKey: string;
  status: 'pending' | 'accepted' | 'dismissed' | 'snoozed' | 'expired' | string;
  revision: number;
  createdAtMs: number;
  updatedAtMs: number;
  expiresAtMs: number;
  snoozeUntilMs: number;
  acceptedJobId: string;
  decisionReason: string;
}

export interface CompanionBackgroundModel {
  enabled: boolean;
  provider: string;
  model: string;
}

export interface CompanionAvatarConfig {
  kind: '2d' | 'custom_2d' | 'live2d' | 'none' | string;
  modelPath: string;
  runtimePath?: string;
  voiceProvider: 'browser' | 'openai' | 'off' | string;
  voiceId: string;
  ttsModel?: string;
  ttsBaseUrl?: string;
  ttsSpeed?: number;
  autoSpeak?: boolean;
  asrProvider?: 'browser' | 'openai' | 'off' | string;
  asrModel?: string;
  asrBaseUrl?: string;
  petEnabled?: boolean;
  petAlwaysOnTop?: boolean;
  petOpacity?: number;
}

export type CompanionLoadedAvatarAsset =
  | { kind: 'image'; mimeType: string; dataUrl: string }
  | { kind: 'sprites'; sprites: Record<string, string>; fallbackUrl?: string | null }
  | {
      kind: 'live2d';
      name: string;
      modelPath: string;
      expressions: string[];
      motionGroups: string[];
      previewUrl?: string | null;
    };

export interface CompanionBigFiveTraits {
  openness: number;
  conscientiousness: number;
  extraversion: number;
  agreeableness: number;
  stability: number;
}

export interface CompanionPadMood {
  p: number;
  a: number;
  d: number;
}

export interface CompanionDriveState {
  energy: number;
  curiosity: number;
  relatedness: number;
  autonomy: number;
  competence: number;
}

export interface CompanionInnerThought {
  id: string;
  content: string;
  source: string;
  urgency: number;
  createdAtMs: number;
  shared: boolean;
}

export interface CompanionCardLink {
  to: string;
  rel: 'echoes' | 'evolves' | 'supersedes' | 'contrasts' | 'resolves' | 'inspired_by' | string;
  reason: string;
}

export interface CompanionCardBacklink {
  fromId: string;
  rel: string;
  reason: string;
}

export interface CompanionMemoryCard {
  id: string;
  createdAtMs: number;
  updatedAtMs: number;
  kind: 'episode' | 'promise' | 'preference' | 'insight' | 'shared_symbol' | 'repair' | string;
  title: string;
  summary: string;
  rawMaterial: string;
  thoughtAtTime: string;
  moodAtTime: string;
  padAtTime: [number, number, number];
  importance: number;
  pinned: boolean;
  tags: string[];
  keywordsZh: string[];
  keywordsEn: string[];
  supersedes: string[];
  links: CompanionCardLink[];
  backlinks?: CompanionCardBacklink[];
  accessTimestamps?: number[];
  sourceTurnId?: string;
}

export interface CompanionArchiveGrepHit {
  targetId: string;
  scope: 'cards' | 'diary' | 'study' | string;
  relPath: string;
  lineNumber: number;
  snippet: string;
  exactMatch: boolean;
  linkCount: number;
}

export interface CompanionCardSearchHit {
  card: CompanionMemoryCard;
  score: number;
  matchKind: 'exact' | 'lexicon' | 'spread' | 'activation' | string;
  viaCardId?: string;
  viaReason?: string;
}

export interface CompanionExpandedQuery {
  rawTokens: string[];
  expandedTerms: string[];
  regexAlternation: string;
  matchedEntryIds: string[];
}

export interface CompanionLexiconEntry {
  id: string;
  layer: 'core' | 'topic' | 'personal' | string;
  canonical: string;
  zh: string[];
  en: string[];
  relatedTags: string[];
  hitCount: number;
  lastHitAtMs: number;
  createdAtMs: number;
  origin: string;
  pinned: boolean;
}

export interface CompanionLexiconStore {
  version: number;
  lastMaintainedAtMs: number;
  cardsSinceMaintenance: number;
  entries: CompanionLexiconEntry[];
}

export interface CompanionGrepMiss {
  timestampMs: number;
  query: string;
  tokens: string[];
  scope: string;
  hitCount: number;
  expandedUsed: boolean;
  modelTier?: string;
}

export interface CompanionLexiconReport {
  mergedClusters: number;
  addedFromMisses: number;
  addedFromSuggestions: number;
  prunedEntries: number;
  totalEntries: number;
  rolledBackAvailable: boolean;
}

export interface CompanionSharedSymbol {
  id: string;
  phrase: string;
  meaning: string;
  origin: 'user' | 'companion' | 'co_created' | string;
  status: 'proposed' | 'confirmed' | 'deprecated' | string;
  sourceCardId?: string;
  repairNote?: string;
  confirmCount: number;
  lastUsedAtMs: number;
  createdAtMs: number;
}

export interface CompanionEmotionCausePair {
  emotion: string;
  cause: string;
  confidence: number;
}

export interface CompanionDualTrackUserState {
  factualState: string;
  factualUpdatedMs: number;
  personalAffectState: string;
  affectUpdatedMs: number;
  latestEcpe: CompanionEmotionCausePair;
}

export interface CompanionRelationshipState {
  stage: 'orientation' | 'exploratory' | 'affective' | 'stable_companion' | string;
  maxStageCap: 'orientation' | 'exploratory' | 'affective' | 'stable_companion' | string;
  trustScore: number;
  turnCount: number;
  activeDays: number;
  lastActiveDate: string;
  supportMode: 'casual' | 'exploration' | 'validation' | 'insight' | 'action' | string;
  sharedSymbols: CompanionSharedSymbol[];
  userState: CompanionDualTrackUserState;
  repairCount: number;
  boundariesNote: string;
}

export interface CompanionPersona {
  id: string;
  name: string;
  userCallName: string;
  language: string;
  relationshipStyle: string;
  revision: number;
  threadId: string;
  lifeLoopEnabled: boolean;
  lifeTickMinutes: number;
  quietHoursStart: number;
  quietHoursEnd: number;
  proactiveEnabled: boolean;
  proactiveCooldownMinutes: number;
  proactiveDailyLimit: number;
  dailyBackgroundCallLimit: number;
  backgroundModel: CompanionBackgroundModel;
  avatar: CompanionAvatarConfig;
  traits?: CompanionBigFiveTraits;
  memoryToolsEnabled?: boolean;
  onboardingCompleted?: boolean;
  createdAtMs: number;
  updatedAtMs: number;
}

export interface CompanionLifeState {
  mood: string;
  expressionTag: string;
  currentActivity: string;
  innerThought: string;
  currentStudyDocId: string;
  currentStudyTitle: string;
  lastTickMs: number;
  lastUserInteractionMs: number;
  lastProactiveMs: number;
  counterDate: string;
  dailyProactiveCount: number;
  dailyBackgroundCalls: number;
  lastDiaryDate: string;
  latestProactiveMessage: string;
  latestProactiveAtMs: number;
  pad?: CompanionPadMood;
  drives?: CompanionDriveState;
  innerThoughts?: CompanionInnerThought[];
  proactiveThreshold?: number;
  consecutiveIgnoredProactives?: number;
}

export interface CompanionSnapshot {
  persona: CompanionPersona;
  soulMd: string;
  worldviewMd: string;
  userProfileMd: string;
  workspaceDir: string;
  lifeState: CompanionLifeState;
  relationship?: CompanionRelationshipState;
  counts: {
    episodes: number;
    milestones: number;
    studyDocs: number;
    diaries: number;
    cards?: number;
    lexicon?: number;
    grepMisses?: number;
  };
}

export interface CompanionEpisode {
  id: string;
  kind: 'episode' | 'preference' | 'promise' | 'reflection' | string;
  summary: string;
  tags: string[];
  importance: number;
  pinned: boolean;
  createdAtMs: number;
  updatedAtMs: number;
  sourceTurnId?: string;
}

export interface CompanionMilestone {
  id: string;
  title: string;
  date: string;
  note: string;
  createdAtMs: number;
}

export interface CompanionDiarySummary {
  date: string;
  preview: string;
  bytes: number;
}

export interface CompanionStudyDoc {
  docId: string;
  title: string;
  sourceKind: 'file' | 'directory' | 'text' | 'url' | string;
  sourceRef: string;
  contentSha256: string;
  status: 'queued' | 'reading' | 'completed' | 'paused' | string;
  totalChapters: number;
  completedChapters: number;
  chapterTitles: string[];
  createdAtMs: number;
  updatedAtMs: number;
  lastError?: string;
}

export interface CompanionStudyDetail {
  doc: CompanionStudyDoc;
  factsMd: string;
  reflectionsMd: string;
  summaryMd: string;
}

export interface CompanionTimelineEvent {
  id: string;
  kind: 'life' | 'study' | 'memory' | 'diary' | 'proactive' | string;
  title: string;
  detail: string;
  mood: string;
  timestampMs: number;
}

export interface StudioAppInfo {
  version: string;
  os: string;
  arch: string;
  platform: 'windows-x64' | 'macos-arm64' | 'macos-x64' | 'linux-x64' | 'android-arm64' | string;
}

export interface UpdateAssetInfo {
  name: string;
  id: number;
  size: number;
  digest: string;
  downloadUrl: string;
}

export interface CliUpdateStatus {
  currentVersion: string;
  latestVersion: string;
  tagName: string;
  title: string;
  notes: string;
  publishedAt: string;
  releaseUrl: string;
  prerelease: boolean;
  updateAvailable: boolean;
  platform: string;
  asset: UpdateAssetInfo | null;
  installLayout: 'versioned' | 'flat' | 'root_launcher' | 'standalone' | string;
  canSelfUpdate: boolean;
  selfUpdateReason: string;
  executablePath: string;
}

export interface StudioUpdateStatus {
  currentVersion: string;
  latestVersion: string;
  tagName: string;
  title: string;
  notes: string;
  publishedAt: string;
  releaseUrl: string;
  prerelease: boolean;
  updateAvailable: boolean;
  platform: string;
  recommendedAsset: UpdateAssetInfo | null;
  assets: UpdateAssetInfo[];
}

export interface UpdateCheckReport {
  checkedAtMs: number;
  includePrerelease: boolean;
  cli: CliUpdateStatus;
  studio: StudioUpdateStatus;
}

export interface CliUpdateApplyResult {
  ok: boolean;
  canSelfUpdate?: boolean;
  installLayout?: string;
  exitCode: number;
  timedOut?: boolean;
  binaryPath?: string;
  isBundled?: boolean;
  output: string;
  restartRecommended?: boolean;
  message: string;
}
