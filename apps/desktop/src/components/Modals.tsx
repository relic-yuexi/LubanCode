import { useState } from 'react';
import { FolderPlus, Plug, Unplug, X } from 'lucide-react';
import type { DaemonStatus } from '../types';

export function AddProjectModal({
  open,
  onClose,
  onSubmit,
}: {
  open: boolean;
  onClose: () => void;
  onSubmit: (path: string, displayName?: string) => Promise<void>;
}) {
  const [path, setPath] = useState('');
  const [displayName, setDisplayName] = useState('');
  const [error, setError] = useState<string | null>(null);
  const [submitting, setSubmitting] = useState(false);

  if (!open) return null;

  const handleSubmit = async (e: React.FormEvent) => {
    e.preventDefault();
    if (!path.trim()) {
      setError('请输入项目目录路径');
      return;
    }
    setSubmitting(true);
    setError(null);
    try {
      await onSubmit(path.trim(), displayName.trim() || undefined);
      setPath('');
      setDisplayName('');
      onClose();
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      setSubmitting(false);
    }
  };

  return (
    <div className="modal-backdrop" onMouseDown={onClose}>
      <div className="dialog-modal" onMouseDown={(e) => e.stopPropagation()} role="dialog" aria-label="添加项目">
        <div className="dialog-head">
          <span className="dialog-title">
            <FolderPlus size={15} />
            <span>添加项目</span>
          </span>
          <button type="button" className="icon-btn-xs" onClick={onClose}>
            <X size={14} />
          </button>
        </div>
        <form className="dialog-body" onSubmit={handleSubmit}>
          <label className="field">
            <span className="field-label">项目根目录路径</span>
            <input
              type="text"
              className="input input-sm mono"
              placeholder="/path/to/repo"
              value={path}
              onChange={(e) => setPath(e.target.value)}
              autoFocus
            />
          </label>
          <label className="field">
            <span className="field-label">显示名称 (可选)</span>
            <input
              type="text"
              className="input input-sm"
              placeholder="留空自动使用目录名"
              value={displayName}
              onChange={(e) => setDisplayName(e.target.value)}
            />
          </label>
          {error && <div className="feedback-line text-danger">{error}</div>}
          <div className="dialog-actions">
            <button type="button" className="btn btn-sm btn-ghost" onClick={onClose}>
              取消
            </button>
            <button type="submit" className="btn btn-sm btn-primary" disabled={submitting}>
              {submitting ? '添加中…' : '添加并打开'}
            </button>
          </div>
        </form>
      </div>
    </div>
  );
}

export function ConnectionModal({
  open,
  isTauri,
  status,
  onClose,
  onConnectLocal,
  onConnectRemote,
  onDisconnect,
}: {
  open: boolean;
  isTauri: boolean;
  status: DaemonStatus;
  onClose: () => void;
  onConnectLocal: (profile?: string) => Promise<void>;
  onConnectRemote: (opts: { url: string; token?: string; bootstrapUrl?: string }) => Promise<void>;
  onDisconnect: () => Promise<void>;
}) {
  const [profile, setProfile] = useState(status.profile || '');
  const [remoteUrl, setRemoteUrl] = useState('');
  const [token, setToken] = useState('');
  const [bootstrapUrl, setBootstrapUrl] = useState('');
  const [busy, setBusy] = useState(false);
  const [err, setErr] = useState<string | null>(null);

  if (!open) return null;

  const runAction = async (fn: () => Promise<void>) => {
    setBusy(true);
    setErr(null);
    try {
      await fn();
      onClose();
    } catch (e) {
      setErr(e instanceof Error ? e.message : String(e));
    } finally {
      setBusy(false);
    }
  };

  return (
    <div className="modal-backdrop" onMouseDown={onClose}>
      <div className="dialog-modal" onMouseDown={(e) => e.stopPropagation()} role="dialog" aria-label="连接管理">
        <div className="dialog-head">
          <span className="dialog-title">
            <Plug size={15} />
            <span>守护进程连接</span>
          </span>
          <button type="button" className="icon-btn-xs" onClick={onClose}>
            <X size={14} />
          </button>
        </div>

        <div className="dialog-body">
          <div className="conn-summary-card mono">
            <div>
              状态:{' '}
              <strong className={status.connected ? 'text-emerald' : 'text-amber'}>
                {status.connected ? '已连接' : '未连接'}
              </strong>
            </div>
            {status.mode && <div>模式: {status.mode}</div>}
            {status.url && <div>端点: {status.url}</div>}
            {status.pid ? <div>PID: {status.pid}</div> : null}
            {status.lastError && <div className="text-danger">错误: {status.lastError}</div>}
          </div>

          {isTauri ? (
            <>
              <div className="dialog-section">
                <div className="field-label">本地守护进程</div>
                <div className="inline-form">
                  <input
                    className="input input-sm mono"
                    placeholder="profile (留空默认)"
                    value={profile}
                    onChange={(e) => setProfile(e.target.value)}
                  />
                  <button
                    type="button"
                    className="btn btn-sm btn-primary"
                    disabled={busy}
                    onClick={() => void runAction(() => onConnectLocal(profile.trim() || undefined))}
                  >
                    连接本地
                  </button>
                </div>
              </div>

              <div className="dialog-section">
                <div className="field-label">连接远程端点 (WSS / 隧道)</div>
                <input
                  className="input input-sm mono"
                  placeholder="ws://127.0.0.1:PORT/ws?multiplex=1"
                  value={remoteUrl}
                  onChange={(e) => setRemoteUrl(e.target.value)}
                />
                <input
                  className="input input-sm mono"
                  placeholder="bootstrapUrl (可选, 如 http://.../auth/exchange)"
                  value={bootstrapUrl}
                  onChange={(e) => setBootstrapUrl(e.target.value)}
                />
                <input
                  className="input input-sm mono"
                  type="password"
                  placeholder="Token / 一次性凭据 (可选)"
                  value={token}
                  onChange={(e) => setToken(e.target.value)}
                />
                <button
                  type="button"
                  className="btn btn-sm btn-secondary"
                  disabled={busy || !remoteUrl.trim()}
                  onClick={() =>
                    void runAction(() =>
                      onConnectRemote({
                        url: remoteUrl.trim(),
                        token: token.trim() || undefined,
                        bootstrapUrl: bootstrapUrl.trim() || undefined,
                      }),
                    )
                  }
                >
                  连接远程
                </button>
              </div>
            </>
          ) : (
            <div className="dialog-section">
              <p className="insp-desc">
                当前运行在 Web 模式，自动连接同源 `/ws?multiplex=1`。如需直连其他远程守护端点，请使用桌面端 Tauri 应用。
              </p>
              <button
                type="button"
                className="btn btn-sm btn-primary"
                disabled={busy}
                onClick={() => void runAction(() => onConnectLocal())}
              >
                重新连接同源服务
              </button>
            </div>
          )}

          {err && <div className="feedback-line text-danger">{err}</div>}

          <div className="dialog-actions">
            {status.connected && (
              <button
                type="button"
                className="btn btn-sm btn-danger"
                disabled={busy}
                onClick={() => void runAction(onDisconnect)}
              >
                <Unplug size={12} />
                <span>断开连接</span>
              </button>
            )}
            <button type="button" className="btn btn-sm btn-ghost" onClick={onClose}>
              关闭
            </button>
          </div>
        </div>
      </div>
    </div>
  );
}
