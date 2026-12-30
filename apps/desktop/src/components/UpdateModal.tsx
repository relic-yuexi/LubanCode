import { useState } from 'react';
import {
  ArrowDownToLine,
  Check,
  Copy,
  Download,
  ExternalLink,
  Loader2,
  RefreshCw,
  RotateCcw,
  Terminal,
  X,
} from 'lucide-react';
import type { CliUpdateApplyResult, UpdateCheckReport } from '../types';
import {
  formatBytes,
  formatCliInstallCommand,
  formatInstallLayoutLabel,
  formatPublishedDate,
} from '../lib/updates';
import { MarkdownView } from './MarkdownView';

export function UpdateModal({
  open,
  studioVersion,
  platform,
  report,
  checking,
  error,
  includePrerelease,
  cliUpdating,
  cliResult,
  connected,
  isTauri,
  onClose,
  onTogglePrerelease,
  onCheck,
  onApplyCliUpdate,
  onRestartDaemon,
  onOpenUrl,
}: {
  open: boolean;
  studioVersion: string;
  platform: string;
  report: UpdateCheckReport | null;
  checking: boolean;
  error: string | null;
  includePrerelease: boolean;
  cliUpdating: boolean;
  cliResult: CliUpdateApplyResult | null;
  connected: boolean;
  isTauri: boolean;
  onClose: () => void;
  onTogglePrerelease: (next: boolean) => void;
  onCheck: () => Promise<void>;
  onApplyCliUpdate: (dryRun: boolean) => Promise<void>;
  onRestartDaemon: () => Promise<void>;
  onOpenUrl: (url: string) => void;
}) {
  const [copiedCmd, setCopiedCmd] = useState(false);

  if (!open) return null;

  const studio = report?.studio;
  const cli = report?.cli;
  const installCmd = formatCliInstallCommand(platform || studio?.platform || 'linux-x64');

  const copyInstallCmd = () => {
    void navigator.clipboard?.writeText(installCmd).then(() => {
      setCopiedCmd(true);
      window.setTimeout(() => setCopiedCmd(false), 1800);
    });
  };

  return (
    <div className="modal-backdrop" onMouseDown={onClose}>
      <div
        className="dialog-modal update-modal"
        onMouseDown={(e) => e.stopPropagation()}
        role="dialog"
        aria-modal="true"
        aria-label="版本与更新"
      >
        <div className="dialog-head">
          <span className="dialog-title">
            <ArrowDownToLine size={15} />
            <span>版本与更新</span>
          </span>
          <button type="button" className="icon-btn-xs" onClick={onClose} aria-label="关闭">
            <X size={14} />
          </button>
        </div>

        <div className="dialog-body update-modal-body">
          <div className="update-toolbar">
            <label className="companion-check">
              <input
                type="checkbox"
                checked={includePrerelease}
                onChange={(e) => onTogglePrerelease(e.target.checked)}
              />
              <span>包含 Beta 预发布版本</span>
            </label>
            <div className="update-toolbar-right">
              {report?.checkedAtMs ? (
                <span className="text-muted mono update-time">
                  {new Date(report.checkedAtMs).toLocaleTimeString()}
                </span>
              ) : null}
              <button
                type="button"
                className="btn btn-xs btn-secondary"
                onClick={() => void onCheck()}
                disabled={checking || !connected}
              >
                {checking ? <Loader2 size={12} className="spin" /> : <RefreshCw size={12} />}
                <span>{checking ? '检查中…' : '重新检查'}</span>
              </button>
            </div>
          </div>

          {!connected && (
            <div className="feedback-line text-amber">
              本地服务未连接，请先连接守护进程后再检查更新信息。
            </div>
          )}
          {error && <div className="feedback-line text-danger">{error}</div>}

          {/* Studio Client Card */}
          <section className="update-card">
            <div className="update-card-head">
              <div className="update-card-title-row">
                <strong>LubanCode Studio 桌面客户端</strong>
                <span className="badge badge-muted mono">当前 {studioVersion}</span>
                {studio?.latestVersion && (
                  <span
                    className={`badge mono ${studio.updateAvailable ? 'badge-ok' : 'badge-muted'}`}
                  >
                    {studio.updateAvailable
                      ? `新版本 ${studio.latestVersion}`
                      : `已是最新 ${studio.latestVersion}`}
                  </span>
                )}
              </div>
              {studio?.publishedAt && (
                <span className="text-muted mono update-time">
                  {formatPublishedDate(studio.publishedAt)}
                </span>
              )}
            </div>

            {studio?.notes ? (
              <div className="update-notes">
                <MarkdownView content={studio.notes} />
              </div>
            ) : (
              <p className="insp-desc">
                {checking
                  ? '正在拉取 GitHub Release 更新说明…'
                  : '点击“重新检查”获取最新桌面安装包与更新说明。'}
              </p>
            )}

            <div className="update-actions">
              {studio?.recommendedAsset?.downloadUrl && (
                <button
                  type="button"
                  className="btn btn-xs btn-primary"
                  onClick={() => onOpenUrl(studio.recommendedAsset!.downloadUrl)}
                >
                  <Download size={12} />
                  <span>
                    下载 {studio.recommendedAsset.name}（{formatBytes(studio.recommendedAsset.size)}）
                  </span>
                </button>
              )}
              {studio?.releaseUrl && (
                <button
                  type="button"
                  className="btn btn-xs btn-ghost"
                  onClick={() => onOpenUrl(studio.releaseUrl)}
                >
                  <ExternalLink size={12} />
                  <span>打开发布页</span>
                </button>
              )}
            </div>
          </section>

          {/* CLI / Engine Core Card */}
          <section className="update-card">
            <div className="update-card-head">
              <div className="update-card-title-row">
                <Terminal size={13} />
                <strong>LubanCode CLI / 引擎内核</strong>
                <span className="badge badge-muted mono">
                  当前 {cli?.currentVersion || '—'}
                </span>
                {cli?.latestVersion && (
                  <span
                    className={`badge mono ${cli.updateAvailable ? 'badge-ok' : 'badge-muted'}`}
                  >
                    {cli.updateAvailable
                      ? `新版本 ${cli.latestVersion}`
                      : `已是最新 ${cli.latestVersion}`}
                  </span>
                )}
              </div>
              {cli?.publishedAt && (
                <span className="text-muted mono update-time">
                  {formatPublishedDate(cli.publishedAt)}
                </span>
              )}
            </div>

            {cli && (
              <div className="insp-desc">
                安装形态：<strong>{formatInstallLayoutLabel(cli.installLayout)}</strong>
                {cli.executablePath ? (
                  <span className="mono text-muted"> · {cli.executablePath}</span>
                ) : null}
              </div>
            )}

            {cli?.notes ? (
              <div className="update-notes">
                <MarkdownView content={cli.notes} />
              </div>
            ) : (
              <p className="insp-desc">
                支持检查与一键事务更新受管安装的 CLI 内核（含技能保护与校验回滚）。
              </p>
            )}

            <div className="update-actions">
              <button
                type="button"
                className="btn btn-xs btn-secondary"
                disabled={cliUpdating || !connected}
                onClick={() => void onApplyCliUpdate(true)}
              >
                <span>预演更新</span>
              </button>
              <button
                type="button"
                className="btn btn-xs btn-primary"
                disabled={cliUpdating || !connected}
                onClick={() => void onApplyCliUpdate(false)}
              >
                {cliUpdating ? (
                  <Loader2 size={12} className="spin" />
                ) : (
                  <ArrowDownToLine size={12} />
                )}
                <span>{cliUpdating ? '正在更新 CLI…' : '一键更新 CLI'}</span>
              </button>
              {cli?.releaseUrl && (
                <button
                  type="button"
                  className="btn btn-xs btn-ghost"
                  onClick={() => onOpenUrl(cli.releaseUrl)}
                >
                  <ExternalLink size={12} />
                  <span>发布页</span>
                </button>
              )}
              {isTauri && cliResult?.restartRecommended && (
                <button
                  type="button"
                  className="btn btn-xs btn-secondary"
                  onClick={() => void onRestartDaemon()}
                >
                  <RotateCcw size={12} />
                  <span>重启本地服务以生效</span>
                </button>
              )}
            </div>

            {cliResult && (
              <div className="update-result-wrap">
                <div className={`feedback-line ${cliResult.ok ? 'text-emerald' : 'text-amber'}`}>
                  {cliResult.message}
                  {cliResult.binaryPath ? (
                    <span className="mono text-muted">（{cliResult.binaryPath}）</span>
                  ) : null}
                </div>
                {cliResult.output && <pre className="update-log mono">{cliResult.output}</pre>}
              </div>
            )}

            {cli && !cli.canSelfUpdate && (
              <div className="update-install-hint">
                <span className="text-muted">
                  {cli.selfUpdateReason || '当前运行内置/便携版引擎；如需单独安装或更新系统 CLI：'}
                </span>
                <div className="token-row">
                  <code className="mono token-text">{installCmd}</code>
                  <button
                    type="button"
                    className="icon-btn-xs"
                    onClick={copyInstallCmd}
                    title="复制安装命令"
                    aria-label="复制安装命令"
                  >
                    {copiedCmd ? <Check size={12} /> : <Copy size={12} />}
                  </button>
                </div>
              </div>
            )}
          </section>
        </div>
      </div>
    </div>
  );
}
