import type { DaemonStatus, TransportEventPayload } from '../types';
import type { StudioTransport, TransportEventListener } from './types';

interface PendingCall {
  resolve: (value: unknown) => void;
  reject: (err: Error) => void;
  timer: ReturnType<typeof setTimeout>;
}

const RPC_TIMEOUT_MS = 30_000;
const BASE_BACKOFF_MS = 800;
const MAX_BACKOFF_MS = 12_000;

function extractBootstrapToken(): string | null {
  if (typeof window === 'undefined') return null;
  const hash = window.location.hash;
  if (!hash) return null;
  const match = hash.match(/[#&]b=([^&]+)/);
  if (!match) return null;
  const token = decodeURIComponent(match[1]);
  // Strip bootstrap token immediately from URL fragment
  const cleaned = window.location.pathname + window.location.search;
  window.history.replaceState(null, '', cleaned);
  return token;
}

export class BrowserWsTransport implements StudioTransport {
  readonly kind = 'web' as const;
  private listeners = new Set<TransportEventListener>();
  private socket: WebSocket | null = null;
  private nextId = 1;
  private pending = new Map<number, PendingCall>();
  private shouldReconnect = true;
  private reconnectAttempts = 0;
  private reconnectTimer: ReturnType<typeof setTimeout> | null = null;
  private bootstrapped = false;
  private status: DaemonStatus = { connected: false, mode: 'web' };
  private hadConnectedOnce = false;

  private emit(event: TransportEventPayload): void {
    for (const cb of this.listeners) {
      cb(event);
    }
  }

  private setStatus(next: DaemonStatus): void {
    this.status = next;
    this.emit({ kind: 'daemon_status', status: next });
  }

  onEvent(listener: TransportEventListener): () => void {
    this.listeners.add(listener);
    return () => {
      this.listeners.delete(listener);
    };
  }

  async getStatus(): Promise<DaemonStatus> {
    return this.status;
  }

  private async exchangeBootstrapToken(): Promise<void> {
    if (this.bootstrapped) return;
    const token = extractBootstrapToken();
    if (!token) {
      this.bootstrapped = true;
      return;
    }
    const resp = await fetch('/auth/exchange', {
      method: 'POST',
      headers: { 'Content-Type': 'text/plain; charset=utf-8' },
      body: token,
      credentials: 'same-origin',
    });
    if (!resp.ok && resp.status !== 204) {
      throw new Error(`认证交换失败 (HTTP ${resp.status})`);
    }
    this.bootstrapped = true;
  }

  async connect(): Promise<DaemonStatus> {
    this.shouldReconnect = true;
    if (this.reconnectTimer) {
      clearTimeout(this.reconnectTimer);
      this.reconnectTimer = null;
    }

    try {
      await this.exchangeBootstrapToken();
    } catch (err) {
      const message = err instanceof Error ? err.message : String(err);
      this.setStatus({ connected: false, mode: 'web', lastError: message });
      return this.status;
    }

    return this.openSocket();
  }

  private openSocket(): Promise<DaemonStatus> {
    if (this.socket && this.socket.readyState === WebSocket.OPEN) {
      return Promise.resolve(this.status);
    }
    if (typeof window === 'undefined') {
      return Promise.resolve({ connected: false, mode: 'web' });
    }

    const proto = window.location.protocol === 'https:' ? 'wss:' : 'ws:';
    const wsUrl = `${proto}//${window.location.host}/ws?multiplex=1`;

    return new Promise((resolve) => {
      let settled = false;
      const ws = new WebSocket(wsUrl);
      this.socket = ws;

      ws.addEventListener('open', async () => {
        try {
          await this.sendRawRpc('initialize', { clientName: 'lubancode-studio-web' });
          this.sendNotification('initialized', {});
          const reconnected = this.hadConnectedOnce;
          this.hadConnectedOnce = true;
          this.reconnectAttempts = 0;
          const nextStatus: DaemonStatus = {
            connected: true,
            mode: 'web',
            url: `${window.location.protocol}//${window.location.host}`,
            port: window.location.port ? Number(window.location.port) : undefined,
            lastError: null,
          };
          this.setStatus(nextStatus);
          if (reconnected) {
            this.emit({ kind: 'reconnected', status: nextStatus });
          }
          if (!settled) {
            settled = true;
            resolve(nextStatus);
          }
        } catch (err) {
          const message = err instanceof Error ? err.message : String(err);
          const nextStatus: DaemonStatus = { connected: false, mode: 'web', lastError: message };
          this.setStatus(nextStatus);
          ws.close();
          if (!settled) {
            settled = true;
            resolve(nextStatus);
          }
        }
      });

      ws.addEventListener('message', (ev) => {
        this.handleMessage(String(ev.data ?? ''));
      });

      ws.addEventListener('close', () => {
        if (this.socket === ws) {
          this.socket = null;
        }
        this.rejectAllPending('WebSocket 连接已断开');
        const nextStatus: DaemonStatus = {
          connected: false,
          mode: 'web',
          lastError: this.shouldReconnect ? '连接已断开，正在重连…' : null,
        };
        this.setStatus(nextStatus);
        if (!settled) {
          settled = true;
          resolve(nextStatus);
        }
        if (this.shouldReconnect) {
          this.scheduleReconnect();
        }
      });

      ws.addEventListener('error', () => {
        // Close event will handle state transition & reconnect
      });
    });
  }

  private scheduleReconnect(): void {
    if (this.reconnectTimer || !this.shouldReconnect) return;
    const delay = Math.min(MAX_BACKOFF_MS, BASE_BACKOFF_MS * Math.pow(1.8, this.reconnectAttempts));
    this.reconnectAttempts++;
    this.reconnectTimer = setTimeout(() => {
      this.reconnectTimer = null;
      if (!this.shouldReconnect) return;
      void this.openSocket();
    }, delay);
  }

  private rejectAllPending(reason: string): void {
    for (const [, call] of this.pending) {
      clearTimeout(call.timer);
      call.reject(new Error(reason));
    }
    this.pending.clear();
  }

  private handleMessage(raw: string): void {
    let msg: Record<string, unknown>;
    try {
      const parsed = JSON.parse(raw);
      if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) return;
      msg = parsed as Record<string, unknown>;
    } catch {
      return;
    }

    const hasId = typeof msg.id === 'number';
    const hasMethod = typeof msg.method === 'string';

    // Response to our RPC request
    if (hasId && !hasMethod) {
      const id = msg.id as number;
      const call = this.pending.get(id);
      if (!call) return;
      this.pending.delete(id);
      clearTimeout(call.timer);
      if (msg.error && typeof msg.error === 'object') {
        const errObj = msg.error as Record<string, unknown>;
        call.reject(new Error(String(errObj.message ?? errObj.code ?? 'RPC 错误')));
      } else {
        call.resolve(msg.result ?? {});
      }
      return;
    }

    // Server-initiated reverse request (id === 0 or any numeric id with method)
    if (hasId && hasMethod) {
      this.emit({
        kind: 'rpc_request',
        id: msg.id as number,
        method: msg.method as string,
        params:
          msg.params && typeof msg.params === 'object'
            ? (msg.params as Record<string, unknown>)
            : {},
      });
      return;
    }

    // Notification / event
    if (hasMethod) {
      this.emit({
        kind: 'rpc_event',
        method: msg.method as string,
        params:
          msg.params && typeof msg.params === 'object'
            ? (msg.params as Record<string, unknown>)
            : {},
      });
    }
  }

  private sendNotification(method: string, params: Record<string, unknown>): void {
    if (!this.socket || this.socket.readyState !== WebSocket.OPEN) return;
    this.socket.send(JSON.stringify({ method, params }));
  }

  private sendRawRpc<T>(method: string, params: Record<string, unknown>): Promise<T> {
    if (!this.socket || this.socket.readyState !== WebSocket.OPEN) {
      return Promise.reject(new Error('WebSocket 未连接'));
    }
    const id = this.nextId++;
    const payload = JSON.stringify({ id, method, params });
    return new Promise<T>((resolve, reject) => {
      const timer = setTimeout(() => {
        this.pending.delete(id);
        reject(new Error(`RPC 超时: ${method}`));
      }, RPC_TIMEOUT_MS);
      this.pending.set(id, {
        resolve: resolve as (v: unknown) => void,
        reject,
        timer,
      });
      this.socket!.send(payload);
    });
  }

  async rpc<T = Record<string, unknown>>(
    method: string,
    params: Record<string, unknown> = {},
  ): Promise<T> {
    return this.sendRawRpc<T>(method, params);
  }

  async respondReverse(id: number, result: Record<string, unknown>): Promise<void> {
    if (!this.socket || this.socket.readyState !== WebSocket.OPEN) {
      throw new Error('WebSocket 未连接');
    }
    this.socket.send(JSON.stringify({ id, result }));
  }

  async disconnect(): Promise<void> {
    this.shouldReconnect = false;
    if (this.reconnectTimer) {
      clearTimeout(this.reconnectTimer);
      this.reconnectTimer = null;
    }
    if (this.socket) {
      this.socket.close();
      this.socket = null;
    }
    this.rejectAllPending('已主动断开连接');
    this.setStatus({ connected: false, mode: 'web', lastError: null });
  }
}
