import { describe, expect, it } from 'vitest';
import {
  formatBytes,
  formatCliInstallCommand,
  formatInstallLayoutLabel,
  formatPublishedDate,
  hasAnyUpdate,
} from './updates';
import type { UpdateCheckReport } from '../types';

function makeReport(studioUp: boolean, cliUp: boolean): UpdateCheckReport {
  return {
    checkedAtMs: 1798545600000,
    includePrerelease: true,
    studio: {
      currentVersion: '0.1.4',
      latestVersion: studioUp ? '0.1.5' : '0.1.4',
      tagName: studioUp ? 'studio-v0.1.5' : 'studio-v0.1.4',
      title: 'Studio',
      notes: '',
      publishedAt: '2026-12-30T06:00:00Z',
      releaseUrl: '',
      prerelease: false,
      updateAvailable: studioUp,
      platform: 'macos-arm64',
      recommendedAsset: null,
      assets: [],
    },
    cli: {
      currentVersion: '0.26.284-beta.6',
      latestVersion: cliUp ? '0.26.284-beta.7' : '0.26.284-beta.6',
      tagName: cliUp ? 'v0.26.284-beta.7' : 'v0.26.284-beta.6',
      title: 'CLI',
      notes: '',
      publishedAt: '2026-12-30T06:00:00Z',
      releaseUrl: '',
      prerelease: true,
      updateAvailable: cliUp,
      platform: 'macos-arm64',
      asset: null,
      installLayout: 'versioned',
      canSelfUpdate: true,
      selfUpdateReason: '',
      executablePath: '/usr/local/bin/lubancode',
    },
  };
}

describe('updates helpers', () => {
  it('detects whether Studio or CLI has an update available', () => {
    expect(hasAnyUpdate(null)).toBe(false);
    expect(hasAnyUpdate(makeReport(false, false))).toBe(false);
    expect(hasAnyUpdate(makeReport(true, false))).toBe(true);
    expect(hasAnyUpdate(makeReport(false, true))).toBe(true);
  });

  it('formats sizes, dates, layouts, and install commands', () => {
    expect(formatBytes(0)).toBe('大小未知');
    expect(formatBytes(2048)).toBe('2.0 KiB');
    expect(formatBytes(5 * 1024 * 1024)).toBe('5.0 MiB');
    expect(formatPublishedDate('2026-12-30T06:00:00Z')).toBe('2026-12-30');
    expect(formatInstallLayoutLabel('versioned')).toContain('一键更新');
    expect(formatCliInstallCommand('windows-x64')).toContain('install.ps1');
    expect(formatCliInstallCommand('linux-x64')).toContain('install.sh');
  });
});
