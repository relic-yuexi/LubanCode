import type {
  CliUpdateApplyResult,
  CompanionLoadedAvatarAsset,
  DaemonStatus,
  ExternalTarget,
  StudioAppInfo,
  TransportEventPayload,
} from '../types';

export type TransportEventListener = (event: TransportEventPayload) => void;

export interface RemoteConnectOptions {
  url: string;
  token?: string;
  bootstrapUrl?: string;
}

export interface StudioTransport {
  readonly kind: 'tauri' | 'web';
  connect(): Promise<DaemonStatus>;
  disconnect(): Promise<void>;
  getStatus(): Promise<DaemonStatus>;
  rpc<T = Record<string, unknown>>(method: string, params?: Record<string, unknown>): Promise<T>;
  respondReverse(id: number, result: Record<string, unknown>): Promise<void>;
  onEvent(listener: TransportEventListener): () => void;
  connectProfile?(profile?: string, binaryPath?: string): Promise<DaemonStatus>;
  connectRemote?(opts: RemoteConnectOptions): Promise<DaemonStatus>;
  pickProjectFolder?(): Promise<string | null>;
  pickLubancodeBinary?(): Promise<string | null>;
  pickStudyFile?(): Promise<string | null>;
  notifyCompanion?(title: string, body: string): Promise<void>;
  openInExternal?(target: ExternalTarget, path: string): Promise<void>;
  openSecondaryWindow?(opts: { workspaceKey?: string; threadId?: string; title?: string }): Promise<void>;
  openCompanionPetWindow?(alwaysOnTop?: boolean): Promise<boolean>;
  closeCompanionPetWindow?(): Promise<boolean>;
  setCompanionPetOptions?(opts: { alwaysOnTop?: boolean; compact?: boolean }): Promise<void>;
  focusMainCompanionWindow?(): Promise<void>;
  pickAvatarAsset?(kind: 'image' | 'custom_2d_dir' | 'live2d'): Promise<string | null>;
  readLocalAvatarAsset?(path: string): Promise<CompanionLoadedAvatarAsset>;
  getAppInfo?(): Promise<StudioAppInfo>;
  openExternalUrl?(url: string): Promise<void>;
  runSystemCliUpdate?(opts: {
    binaryPath?: string;
    prerelease?: boolean;
    dryRun?: boolean;
  }): Promise<CliUpdateApplyResult>;
}
