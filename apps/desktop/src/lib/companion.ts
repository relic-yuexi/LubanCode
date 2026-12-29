import type {
  CompanionBackgroundModel,
  CompanionStudyDoc,
  ThreadSummary,
  WorkspaceSummary,
} from '../types';
import { normalizePath } from './state';

export function moodMeta(mood: string | undefined): { label: string; toneClass: string } {
  const key = (mood || 'calm').toLowerCase();
  switch (key) {
    case 'warm':
      return { label: '温暖', toneClass: 'mood-warm' };
    case 'curious':
      return { label: '好奇', toneClass: 'mood-curious' };
    case 'focused':
      return { label: '专注', toneClass: 'mood-focused' };
    case 'thoughtful':
      return { label: '沉思', toneClass: 'mood-thoughtful' };
    case 'reflective':
      return { label: '静思', toneClass: 'mood-thoughtful' };
    case 'happy':
      return { label: '开心', toneClass: 'mood-happy' };
    case 'sleepy':
      return { label: '困倦', toneClass: 'mood-sleepy' };
    default:
      return { label: '平静', toneClass: 'mood-calm' };
  }
}

export function studyStatusLabel(status: string | undefined): string {
  switch (status) {
    case 'reading':
      return '研读中';
    case 'completed':
      return '已读完';
    case 'paused':
      return '已暂停';
    default:
      return '待阅读';
  }
}

export function studyProgressPercent(doc: Pick<CompanionStudyDoc, 'completedChapters' | 'totalChapters'>): number {
  if (!doc.totalChapters || doc.totalChapters <= 0) return 0;
  return Math.max(0, Math.min(100, Math.round((doc.completedChapters / doc.totalChapters) * 100)));
}

export function formatBackgroundModelBadge(bg: CompanionBackgroundModel | undefined): string {
  if (!bg || !bg.enabled || (!bg.provider.trim() && !bg.model.trim())) {
    return '跟随主模型';
  }
  const p = bg.provider.trim();
  const m = bg.model.trim();
  if (p && m) return `${p} / ${m}`;
  return p || m;
}

export function formatQuietHours(start: number, end: number): string {
  if (start === end) return '未启用';
  const fmt = (h: number) => `${String(Math.max(0, Math.min(23, h))).padStart(2, '0')}:00`;
  return `${fmt(start)} – ${fmt(end)}`;
}

export function memoryKindLabel(kind: string): string {
  switch (kind) {
    case 'preference':
      return '偏好';
    case 'promise':
      return '约定';
    case 'reflection':
      return '感悟';
    default:
      return '回忆';
  }
}

export function timelineKindLabel(kind: string): string {
  switch (kind) {
    case 'study':
      return '学习';
    case 'memory':
      return '记忆';
    case 'diary':
      return '日记';
    case 'proactive':
      return '问候';
    default:
      return '日常';
  }
}

export function isCompanionWorkspacePath(
  path: string | undefined | null,
  companionWorkspaceDir?: string,
): boolean {
  const norm = normalizePath(path).toLowerCase();
  if (!norm) return false;
  if (companionWorkspaceDir) {
    const target = normalizePath(companionWorkspaceDir).toLowerCase();
    if (target && (norm === target || norm.startsWith(`${target}/`))) {
      return true;
    }
  }
  return /\/companions\/[^/]+\/workspace(\/|$)/.test(norm);
}

export function filterDevWorkspaces(
  workspaces: WorkspaceSummary[],
  companionWorkspaceDir?: string,
): WorkspaceSummary[] {
  return workspaces.filter((ws) => !isCompanionWorkspacePath(ws.rootPath, companionWorkspaceDir));
}

export function filterDevThreads(
  threads: ThreadSummary[],
  companionWorkspaceDir?: string,
  companionThreadId?: string,
): ThreadSummary[] {
  return threads.filter((t) => {
    if (companionThreadId && t.threadId === companionThreadId) return false;
    return !isCompanionWorkspacePath(t.cwd, companionWorkspaceDir);
  });
}
