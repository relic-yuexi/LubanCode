import { invoke } from '@tauri-apps/api/core';
import { listen, type UnlistenFn } from '@tauri-apps/api/event';
import type {
  CliUpdateApplyResult,
  CompanionLoadedAvatarAsset,
  DaemonStatus,
  ExternalTarget,
  StudioAppInfo,
  TransportEventPayload,
} from '../types';
import type { RemoteConnectOptions, StudioTransport, TransportEventListener } from './types';

export function isTauriRuntime(): boolean {
  return typeof window !== 'undefined' && '__TAURI_INTERNALS__' in window;
}

interface TauriDaemonEvent {
  kind: 'rpc_event' | 'rpc_request' | 'daemon_status';
  method?: string;
  id?: number;
  params?: Record<string, unknown>;
  status?: DaemonStatus;
}

export class TauriIpcTransport implements StudioTransport {
  readonly kind = 'tauri' as const;
  private listeners = new Set<TransportEventListener>();
  private unlisten: UnlistenFn | null = null;
  private cachedStatus: DaemonStatus = { connected: false, mode: 'local' };

  async ensureListener(): Promise<void> {
    if (this.unlisten) return;
    this.unlisten = await listen<TauriDaemonEvent>('luban://daemon-event', (event) => {
      const payload = event.payload;
      if (!payload || typeof payload !== 'object') return;
      if (payload.kind === 'daemon_status' && payload.status) {
        const wasConnected = this.cachedStatus.connected;
        this.cachedStatus = payload.status;
        this.emit({ kind: 'daemon_status', status: payload.status });
        if (!wasConnected && payload.status.connected) {
          this.emit({ kind: 'reconnected', status: payload.status });
        }
        return;
      }
      this.emit({
        kind: payload.kind,
        method: payload.method,
        id: payload.id,
        params: payload.params ?? {},
      });
    });
  }

  private emit(event: TransportEventPayload): void {
    for (const cb of this.listeners) {
      cb(event);
    }
  }

  onEvent(listener: TransportEventListener): () => void {
    this.listeners.add(listener);
    void this.ensureListener().catch(() => undefined);
    return () => {
      this.listeners.delete(listener);
    };
  }

  async getStatus(): Promise<DaemonStatus> {
    const status = await invoke<DaemonStatus>('daemon_status');
    this.cachedStatus = status;
    return status;
  }

  async connect(): Promise<DaemonStatus> {
    await this.ensureListener();
    const status = await this.getStatus();
    if (status.connected) {
      this.emit({ kind: 'daemon_status', status });
      return status;
    }
    return this.connectProfile();
  }

  async connectProfile(profile?: string, binaryPath?: string): Promise<DaemonStatus> {
    await this.ensureListener();
    const status = await invoke<DaemonStatus>('daemon_connect', {
      profile: profile || undefined,
      binaryPath: binaryPath || undefined,
    });
    this.cachedStatus = status;
    this.emit({ kind: 'daemon_status', status });
    if (status.connected) {
      this.emit({ kind: 'reconnected', status });
    }
    return status;
  }

  async connectRemote(opts: RemoteConnectOptions): Promise<DaemonStatus> {
    await this.ensureListener();
    const status = await invoke<DaemonStatus>('daemon_connect_remote', {
      url: opts.url,
      token: opts.token || undefined,
      bootstrapUrl: opts.bootstrapUrl || undefined,
    });
    this.cachedStatus = status;
    this.emit({ kind: 'daemon_status', status });
    if (status.connected) {
      this.emit({ kind: 'reconnected', status });
    }
    return status;
  }

  async disconnect(): Promise<void> {
    await invoke('daemon_disconnect');
    this.cachedStatus = { connected: false, mode: this.cachedStatus.mode };
    this.emit({ kind: 'daemon_status', status: this.cachedStatus });
  }

  async rpc<T = Record<string, unknown>>(
    method: string,
    params: Record<string, unknown> = {},
  ): Promise<T> {
    return invoke<T>('daemon_rpc', { method, params });
  }

  async respondReverse(id: number, result: Record<string, unknown>): Promise<void> {
    await invoke('daemon_respond', { id, result });
  }

  async pickProjectFolder(): Promise<string | null> {
    return invoke<string | null>('pick_project_folder');
  }

  async pickLubancodeBinary(): Promise<string | null> {
    return invoke<string | null>('pick_lubancode_binary');
  }

  async pickStudyFile(): Promise<string | null> {
    return invoke<string | null>('pick_study_file');
  }

  async notifyCompanion(title: string, body: string): Promise<void> {
    await invoke('send_companion_notification', { title, body });
  }

  async openInExternal(target: ExternalTarget, path: string): Promise<void> {
    await invoke('open_in_external', { target, path });
  }

  async openSecondaryWindow(opts: {
    workspaceKey?: string;
    threadId?: string;
    title?: string;
  }): Promise<void> {
    await invoke('open_secondary_window', {
      workspaceKey: opts.workspaceKey || undefined,
      threadId: opts.threadId || undefined,
      title: opts.title || undefined,
    });
  }

  async openCompanionPetWindow(alwaysOnTop = true): Promise<boolean> {
    return invoke<boolean>('open_companion_pet_window', { alwaysOnTop });
  }

  async closeCompanionPetWindow(): Promise<boolean> {
    return invoke<boolean>('close_companion_pet_window');
  }

  async setCompanionPetOptions(opts: {
    alwaysOnTop?: boolean;
    compact?: boolean;
  }): Promise<void> {
    await invoke('set_companion_pet_options', {
      alwaysOnTop: opts.alwaysOnTop,
      compact: opts.compact,
    });
  }

  async focusMainCompanionWindow(): Promise<void> {
    await invoke('focus_main_companion_window');
  }

  async pickAvatarAsset(kind: 'image' | 'custom_2d_dir' | 'live2d'): Promise<string | null> {
    return invoke<string | null>('pick_avatar_asset', { kind });
  }

  async readLocalAvatarAsset(path: string): Promise<CompanionLoadedAvatarAsset> {
    return invoke<CompanionLoadedAvatarAsset>('read_local_avatar_asset', { path });
  }

  async getAppInfo(): Promise<StudioAppInfo> {
    return invoke<StudioAppInfo>('get_app_info');
  }

  async openExternalUrl(url: string): Promise<void> {
    await invoke('open_external_url', { url });
  }

  async runSystemCliUpdate(opts: {
    binaryPath?: string;
    prerelease?: boolean;
    dryRun?: boolean;
  }): Promise<CliUpdateApplyResult> {
    return invoke<CliUpdateApplyResult>('run_system_cli_update', {
      customBinary: opts.binaryPath ?? null,
      prerelease: Boolean(opts.prerelease),
      dryRun: Boolean(opts.dryRun),
    });
  }
}
