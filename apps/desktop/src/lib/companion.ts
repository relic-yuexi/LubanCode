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
  hiddenWorkspaceKeys: string[] = [],
  hiddenWorkspacePaths: string[] = [],
): ThreadSummary[] {
  const hiddenKeySet = new Set(hiddenWorkspaceKeys.filter(Boolean));
  const hiddenNormPaths = hiddenWorkspacePaths
    .map((p) => normalizePath(p).toLowerCase())
    .filter(Boolean);
  return threads.filter((t) => {
    if (companionThreadId && t.threadId === companionThreadId) return false;
    if (t.workspaceKey && hiddenKeySet.has(t.workspaceKey)) return false;
    if (isCompanionWorkspacePath(t.cwd, companionWorkspaceDir)) return false;
    if (hiddenNormPaths.length > 0 && t.cwd) {
      const normCwd = normalizePath(t.cwd).toLowerCase();
      if (hiddenNormPaths.some((root) => normCwd === root || normCwd.startsWith(`${root}/`))) {
        return false;
      }
    }
    return true;
  });
}

export function padToMeterPercent(v: number | undefined): number {
  if (typeof v !== 'number' || !Number.isFinite(v)) return 50;
  return Math.max(0, Math.min(100, Math.round(((v + 1) / 2) * 100)));
}

export function unitToMeterPercent(v: number | undefined): number {
  if (typeof v !== 'number' || !Number.isFinite(v)) return 0;
  return Math.max(0, Math.min(100, Math.round(v * 100)));
}

export function bigFiveLabel(key: string): string {
  switch (key) {
    case 'openness':
      return '开放性';
    case 'conscientiousness':
      return '尽责性';
    case 'extraversion':
      return '外向性';
    case 'agreeableness':
      return '宜人性';
    case 'stability':
      return '情绪稳定';
    default:
      return key;
  }
}

export function driveLabel(key: string): string {
  switch (key) {
    case 'energy':
      return '精力';
    case 'curiosity':
      return '好奇心';
    case 'relatedness':
      return '联结感';
    case 'autonomy':
      return '自主空间';
    case 'competence':
      return '胜任感';
    default:
      return key;
  }
}

export function cardKindLabel(kind: string): string {
  switch (kind) {
    case 'promise':
      return '约定';
    case 'preference':
      return '偏好';
    case 'insight':
      return '洞见';
    case 'shared_symbol':
      return '私密词';
    case 'repair':
      return '修复';
    default:
      return '经历';
  }
}

export function cardLinkRelLabel(rel: string): string {
  switch (rel) {
    case 'evolves':
      return '演化自';
    case 'supersedes':
      return '更新替代';
    case 'contrasts':
      return '对照';
    case 'resolves':
      return '化解';
    case 'inspired_by':
      return '启发自';
    default:
      return '呼应';
  }
}

export function lexiconLayerLabel(layer: string): string {
  switch (layer) {
    case 'core':
      return '核心';
    case 'personal':
      return '私密';
    default:
      return '主题';
  }
}

export function relationshipStageLabel(stage: string): string {
  switch (stage) {
    case 'exploratory':
      return '探索';
    case 'affective':
      return '亲近';
    case 'stable_companion':
      return '稳定陪伴';
    default:
      return '初识';
  }
}

export function supportModeLabel(mode: string): string {
  switch (mode) {
    case 'exploration':
      return '倾听探索';
    case 'validation':
      return '共情安抚';
    case 'insight':
      return '梳理视角';
    case 'action':
      return '温和建议';
    default:
      return '轻松闲聊';
  }
}

export function matchKindLabel(matchKind: string): string {
  switch (matchKind) {
    case 'exact':
      return '原词命中';
    case 'lexicon':
      return '词表扩展';
    case 'spread':
      return '关联扩散';
    default:
      return '激活度';
  }
}
