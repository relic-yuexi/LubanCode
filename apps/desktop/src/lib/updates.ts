import type { UpdateCheckReport } from '../types';

export function detectBrowserPlatform(): string {
  if (typeof navigator === 'undefined') return 'linux-x64';
  const ua = `${navigator.userAgent || ''} ${navigator.platform || ''}`.toLowerCase();
  if (ua.includes('android')) return 'android-arm64';
  if (ua.includes('win')) return 'windows-x64';
  if (ua.includes('mac')) {
    return ua.includes('arm') || ua.includes('apple') ? 'macos-arm64' : 'macos-x64';
  }
  return 'linux-x64';
}

export function formatBytes(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes <= 0) return '大小未知';
  if (bytes >= 1024 * 1024) return `${(bytes / (1024 * 1024)).toFixed(1)} MiB`;
  if (bytes >= 1024) return `${(bytes / 1024).toFixed(1)} KiB`;
  return `${bytes} B`;
}

export function hasAnyUpdate(report: UpdateCheckReport | null): boolean {
  if (!report) return false;
  return Boolean(report.studio.updateAvailable || report.cli.updateAvailable);
}

export function formatCliInstallCommand(platform: string): string {
  if (platform === 'windows-x64') {
    return 'powershell -ExecutionPolicy Bypass -c "irm https://raw.githubusercontent.com/relic-yuexi/LubanCode/main/scripts/install.ps1 | iex"';
  }
  return 'curl -fsSL https://raw.githubusercontent.com/relic-yuexi/LubanCode/main/scripts/install.sh | bash';
}

export function formatPublishedDate(iso: string): string {
  if (!iso) return '';
  const date = new Date(iso);
  if (Number.isNaN(date.getTime())) return iso;
  return date.toISOString().slice(0, 10);
}

export function formatInstallLayoutLabel(layout: string): string {
  switch (layout) {
    case 'versioned':
      return '受管版本化安装（支持一键更新）';
    case 'flat':
      return '平铺安装';
    case 'root_launcher':
      return '固定入口启动器';
    default:
      return '内置/便携版引擎';
  }
}
