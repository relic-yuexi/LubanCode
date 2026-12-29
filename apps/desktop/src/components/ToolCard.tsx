import { useMemo, useState } from 'react';
import {
  Bot,
  CheckCircle2,
  ChevronDown,
  ChevronRight,
  Download,
  GitBranch,
  Layers,
  Loader2,
  Terminal,
  Wrench,
  XCircle,
  Ban,
} from 'lucide-react';
import type { StreamItem } from '../types';
import {
  extractSubagentMeta,
  formatDurationMs,
  isSubagentToolName,
  isToolStreamItem,
} from '../lib/state';
import { DiffView } from './DiffView';

function statusIcon(status: StreamItem['status']) {
  switch (status) {
    case 'running':
    case 'pending':
      return <Loader2 size={14} className="spin text-accent" />;
    case 'succeeded':
      return <CheckCircle2 size={14} className="text-emerald" />;
    case 'failed':
      return <XCircle size={14} className="text-danger" />;
    case 'declined':
    case 'cancelled':
      return <Ban size={14} className="text-amber" />;
  }
}

function statusLabel(status: StreamItem['status']): string {
  switch (status) {
    case 'pending':
      return '等待中';
    case 'running':
      return '执行中';
    case 'succeeded':
      return '完成';
    case 'failed':
      return '失败';
    case 'declined':
      return '已拒绝';
    case 'cancelled':
      return '已取消';
  }
}

export function summarizeToolInput(input: StreamItem['input']): string {
  if (!input) return '';
  if (typeof input === 'string') return input;
  if (typeof input.command === 'string') return input.command;
  if (typeof input.path === 'string') return input.path;
  if (typeof input.file_path === 'string') return input.file_path;
  if (typeof input.pattern === 'string') return input.pattern;
  if (typeof input.query === 'string') return input.query;
  const keys = Object.keys(input);
  if (keys.length === 0) return '';
  try {
    const str = JSON.stringify(input);
    return str.length > 140 ? `${str.slice(0, 140)}…` : str;
  } catch {
    return '';
  }
}

function EmbeddedThinkingItem({ text }: { text: string }) {
  const [open, setOpen] = useState(false);
  const firstLine = text.trim().split('\n')[0] || '';
  return (
    <div className="tool-embedded-thinking">
      <button
        type="button"
        className="thinking-toggle tool-embedded-thinking-toggle"
        onClick={() => setOpen((v) => !v)}
      >
        {open ? <ChevronDown size={13} /> : <ChevronRight size={13} />}
        <span className="tool-embedded-thinking-label">思考过程</span>
        {!open && firstLine && (
          <span className="tool-summary">{firstLine}</span>
        )}
      </button>
      {open && <pre className="thinking-body mono">{text}</pre>}
    </div>
  );
}

export function ToolCard({
  item,
  embedded = false,
  defaultExpanded = false,
  onLoadFullResult,
}: {
  item: StreamItem;
  embedded?: boolean;
  defaultExpanded?: boolean;
  onLoadFullResult?: (item: StreamItem) => Promise<void>;
}) {
  const isSubagent = isSubagentToolName(item.toolName);
  const [expanded, setExpanded] = useState(defaultExpanded);
  const [loadingFull, setLoadingFull] = useState(false);

  const duration = formatDurationMs(item.startedAtMs, item.endedAtMs);
  const subMeta = isSubagent ? extractSubagentMeta(item.input) : null;
  const inputSummary = subMeta
    ? subMeta.title
    : summarizeToolInput(item.input) || item.diff?.path || '';
  const output = item.fullResultLoaded ? item.fullResultText : item.resultText;
  const isCommand =
    item.kind === 'command' ||
    item.toolName === 'run_command' ||
    item.toolName === 'bash';
  const canFetchFull =
    Boolean(onLoadFullResult) &&
    Boolean(item.nodeId && item.sessionId && item.toolCallId && item.resultId) &&
    !item.fullResultLoaded;

  const handleLoadFull = async () => {
    if (!onLoadFullResult || loadingFull) return;
    setLoadingFull(true);
    try {
      await onLoadFullResult(item);
      setExpanded(true);
    } finally {
      setLoadingFull(false);
    }
  };

  if (isSubagent && subMeta) {
    const childTools = item.subagentChildTools ?? [];
    const activeChild = [...childTools].reverse().find((c) => c.status === 'running');
    const stepCount = item.subagentSteps;
    const subToolCount = item.subagentTools ?? (childTools.length > 0 ? childTools.length : undefined);
    const livePreviewLine =
      item.status === 'running' && item.subagentLiveText
        ? item.subagentLiveText.trim().split('\n').pop()?.slice(0, 120)
        : '';

    return (
      <div
        className={`tool-card tool-card-subagent ${
          embedded ? 'tool-card-embedded' : ''
        } tool-status-${item.status}`}
      >
        <div className="tool-card-header-row">
          <button
            type="button"
            className="tool-card-toggle"
            onClick={() => setExpanded((v) => !v)}
          >
            {expanded ? <ChevronDown size={14} /> : <ChevronRight size={14} />}
            <Bot size={14} className="text-accent" />
            <span className="subagent-role-badge mono">
              {subMeta.agentType}
              {subMeta.background ? ' · 后台' : ''}
            </span>
            <span className="subagent-title">{subMeta.title}</span>
          </button>

          <div className="tool-card-meta">
            {(stepCount !== undefined || subToolCount !== undefined) && (
              <span className="subagent-stats-pill mono">
                {stepCount !== undefined && <span>{stepCount} 步</span>}
                {stepCount !== undefined && subToolCount !== undefined && <span>·</span>}
                {subToolCount !== undefined && <span>{subToolCount} 工具</span>}
              </span>
            )}
            {duration && <span className="tool-duration mono">{duration}</span>}
            <span className="tool-status-pill">
              {statusIcon(item.status)}
              <span>{statusLabel(item.status)}</span>
            </span>
          </div>
        </div>

        {!expanded && item.status === 'running' && (activeChild || livePreviewLine) && (
          <div className="subagent-live-strip mono">
            {activeChild ? (
              <>
                <Loader2 size={11} className="spin text-accent" />
                <span className="subagent-live-tool">{activeChild.toolName}</span>
                {activeChild.inputSummary && (
                  <span className="subagent-live-summary">{activeChild.inputSummary}</span>
                )}
              </>
            ) : (
              <span className="subagent-live-summary">{livePreviewLine}</span>
            )}
          </div>
        )}

        {expanded && (
          <div className="tool-card-body">
            {subMeta.prompt && (
              <div className="tool-section">
                <div className="tool-section-label">子代理任务指令</div>
                <pre className="tool-pre mono">{subMeta.prompt}</pre>
              </div>
            )}

            {childTools.length > 0 && (
              <div className="tool-section">
                <div className="tool-section-label">
                  子代理工具轨迹 ({childTools.length})
                </div>
                <div className="subagent-child-list">
                  {childTools.map((child) => {
                    const childDur = formatDurationMs(child.startedAtMs, child.endedAtMs);
                    return (
                      <div
                        key={child.id}
                        className={`subagent-child-row subagent-child-${child.status}`}
                      >
                        <span className="subagent-child-status">{statusIcon(child.status)}</span>
                        <span className="subagent-child-name mono">{child.toolName}</span>
                        {child.inputSummary && (
                          <span className="subagent-child-input mono">{child.inputSummary}</span>
                        )}
                        {childDur && (
                          <span className="subagent-child-dur mono">{childDur}</span>
                        )}
                      </div>
                    );
                  })}
                </div>
              </div>
            )}

            {item.status === 'running' && item.subagentLiveText && !output && (
              <div className="tool-section">
                <div className="tool-section-label">实时思考 / 输出</div>
                <pre className="tool-pre mono">{item.subagentLiveText}</pre>
              </div>
            )}

            {output && (
              <div className="tool-section">
                <div className="tool-section-label-row">
                  <span className="tool-section-label">
                    {item.fullResultLoaded ? '子代理完整报告' : '子代理返回结果'}
                  </span>
                  {item.errorCode && (
                    <span className="badge badge-err mono">{item.errorCode}</span>
                  )}
                </div>
                <pre className={`tool-pre mono ${item.isError ? 'tool-pre-err' : ''}`}>
                  {output}
                </pre>
              </div>
            )}

            {canFetchFull && (
              <div className="tool-full-row">
                <button
                  type="button"
                  className="btn btn-sm btn-secondary"
                  onClick={handleLoadFull}
                  disabled={loadingFull}
                >
                  {loadingFull ? <Loader2 size={12} className="spin" /> : <Download size={12} />}
                  <span>拉取全文 (result/read_full)</span>
                </button>
              </div>
            )}
          </div>
        )}
      </div>
    );
  }

  return (
    <div
      className={`tool-card ${embedded ? 'tool-card-embedded' : ''} tool-status-${item.status}`}
    >
      <div className="tool-card-header-row">
        <button
          type="button"
          className="tool-card-toggle"
          onClick={() => setExpanded((v) => !v)}
        >
          {expanded ? <ChevronDown size={14} /> : <ChevronRight size={14} />}
          {isCommand ? (
            <Terminal size={13} className="text-muted" />
          ) : (
            <Wrench size={13} className="text-muted" />
          )}
          <span className="tool-name mono">{item.toolName || 'tool'}</span>
          {inputSummary && <span className="tool-summary mono">{inputSummary}</span>}
        </button>

        <div className="tool-card-meta">
          {item.diff && (item.diff.addedLines > 0 || item.diff.removedLines > 0) && (
            <span className="diff-stats mono">
              <span className="diff-stat-add">+{item.diff.addedLines}</span>
              <span className="diff-stat-del">-{item.diff.removedLines}</span>
            </span>
          )}
          {item.exitCode !== undefined && item.exitCode !== null && (
            <span className={`badge mono ${item.exitCode === 0 ? 'badge-ok' : 'badge-err'}`}>
              exit {item.exitCode}
            </span>
          )}
          {duration && <span className="tool-duration mono">{duration}</span>}
          <span className="tool-status-pill">
            {statusIcon(item.status)}
            <span>{statusLabel(item.status)}</span>
          </span>
        </div>
      </div>

      {expanded && (
        <div className="tool-card-body">
          {item.diff && <DiffView diff={item.diff} defaultExpanded />}

          {item.input && (
            <div className="tool-section">
              <div className="tool-section-label">参数</div>
              <pre className="tool-pre mono">
                {typeof item.input === 'string'
                  ? item.input
                  : JSON.stringify(item.input, null, 2)}
              </pre>
            </div>
          )}

          {output && (
            <div className="tool-section">
              <div className="tool-section-label-row">
                <span className="tool-section-label">
                  {item.fullResultLoaded ? '完整输出' : '输出预览'}
                </span>
                {item.errorCode && (
                  <span className="badge badge-err mono">{item.errorCode}</span>
                )}
              </div>
              <pre className={`tool-pre mono ${item.isError ? 'tool-pre-err' : ''}`}>
                {output}
              </pre>
            </div>
          )}

          {canFetchFull && (
            <div className="tool-full-row">
              <button
                type="button"
                className="btn btn-sm btn-secondary"
                onClick={handleLoadFull}
                disabled={loadingFull}
              >
                {loadingFull ? <Loader2 size={12} className="spin" /> : <Download size={12} />}
                <span>拉取全文 (result/read_full)</span>
              </button>
            </div>
          )}
        </div>
      )}
    </div>
  );
}

export function ToolGroupCard({
  items,
  toolCount,
  thinkingCount,
  onLoadFullResult,
}: {
  items: StreamItem[];
  toolCount: number;
  thinkingCount: number;
  onLoadFullResult?: (item: StreamItem) => Promise<void>;
}) {
  const [open, setOpen] = useState(false);

  const summary = useMemo(() => {
    const toolItems = items.filter(isToolStreamItem);
    let runningItem: StreamItem | undefined;
    let completedCount = 0;
    let failedCount = 0;
    let subagentCount = 0;
    let totalAdded = 0;
    let totalRemoved = 0;
    let minStart: number | undefined;
    let maxEnd: number | undefined;
    const counts = new Map<string, number>();

    for (const it of toolItems) {
      const isSub = isSubagentToolName(it.toolName);
      if (isSub) subagentCount++;
      const name = isSub ? '子代理' : it.toolName || (it.kind === 'diff' ? 'diff' : 'tool');
      counts.set(name, (counts.get(name) ?? 0) + 1);
      if (it.status === 'running' || it.status === 'pending') {
        runningItem = it;
      } else {
        completedCount++;
      }
      if (it.status === 'failed') {
        failedCount++;
      }
      if (it.diff) {
        totalAdded += it.diff.addedLines;
        totalRemoved += it.diff.removedLines;
      }
      if (typeof it.startedAtMs === 'number') {
        minStart = minStart === undefined ? it.startedAtMs : Math.min(minStart, it.startedAtMs);
      }
      if (typeof it.endedAtMs === 'number') {
        maxEnd = maxEnd === undefined ? it.endedAtMs : Math.max(maxEnd, it.endedAtMs);
      }
    }

    const describeSingle = (target: StreamItem): string => {
      if (isSubagentToolName(target.toolName)) {
        const meta = extractSubagentMeta(target.input);
        return `子代理(${meta.agentType}) · ${meta.title}`;
      }
      const inp = summarizeToolInput(target.input) || target.diff?.path || '';
      return `${target.toolName || 'tool'}${inp ? ` · ${inp}` : ''}`;
    };

    let previewText = '';
    if (runningItem) {
      previewText = describeSingle(runningItem);
    } else if (toolItems.length === 1) {
      previewText = describeSingle(toolItems[0]);
    } else {
      const entries = Array.from(counts.entries());
      const head = entries
        .slice(0, 4)
        .map(([name, cnt]) => (cnt > 1 ? `${name} ×${cnt}` : name));
      if (entries.length > 4) {
        head.push(`+${entries.length - 4}`);
      }
      previewText = head.join(' · ');
    }

    const duration =
      !runningItem && minStart !== undefined && maxEnd !== undefined
        ? formatDurationMs(minStart, maxEnd)
        : '';

    return {
      runningItem,
      completedCount,
      failedCount,
      subagentCount,
      totalAdded,
      totalRemoved,
      previewText,
      duration,
    };
  }, [items]);

  const titleText = summary.runningItem
    ? `正在调用工具 (${summary.completedCount}/${toolCount})`
    : `已调用 ${toolCount} 个工具`;

  return (
    <div
      className={`tool-group-card ${summary.failedCount > 0 ? 'tool-group-has-error' : ''} ${
        summary.runningItem ? 'tool-group-running' : ''
      }`}
    >
      <button
        type="button"
        className="tool-group-header"
        onClick={() => setOpen((v) => !v)}
        aria-expanded={open}
      >
        <div className="tool-group-header-left">
          {open ? <ChevronDown size={14} /> : <ChevronRight size={14} />}
          {summary.runningItem ? (
            <Loader2 size={14} className="spin text-accent" />
          ) : summary.failedCount > 0 ? (
            <XCircle size={14} className="text-danger" />
          ) : (
            <Layers size={14} className="text-emerald" />
          )}
          <span className="tool-group-title">{titleText}</span>
          {thinkingCount > 0 && (
            <span className="tool-group-subtag">含思考</span>
          )}
          {summary.subagentCount > 0 && (
            <span className="tool-group-subtag tool-group-subtag-subagent">
              <GitBranch size={11} />
              <span>
                {summary.subagentCount > 1
                  ? `子代理 ×${summary.subagentCount}`
                  : '含子代理'}
              </span>
            </span>
          )}
          {summary.previewText && (
            <span className="tool-group-preview mono">{summary.previewText}</span>
          )}
        </div>

        <div className="tool-group-header-right">
          {(summary.totalAdded > 0 || summary.totalRemoved > 0) && (
            <span className="diff-stats mono">
              <span className="diff-stat-add">+{summary.totalAdded}</span>
              <span className="diff-stat-del">-{summary.totalRemoved}</span>
            </span>
          )}
          {summary.failedCount > 0 && (
            <span className="badge badge-err mono">{summary.failedCount} 失败</span>
          )}
          {summary.duration && (
            <span className="tool-duration mono">{summary.duration}</span>
          )}
          <span className="tool-group-action-hint">
            {open ? '收起' : '展开'}
          </span>
        </div>
      </button>

      {open && (
        <div className="tool-group-body">
          {items.map((item) => {
            if (item.kind === 'thinking') {
              return <EmbeddedThinkingItem key={item.id} text={item.text} />;
            }
            if (item.kind === 'diff' && item.diff && !item.resultText && !item.input && !item.toolName) {
              return <DiffView key={item.id} diff={item.diff} defaultExpanded={false} />;
            }
            return (
              <ToolCard
                key={item.id}
                item={item}
                embedded
                onLoadFullResult={onLoadFullResult}
              />
            );
          })}
        </div>
      )}
    </div>
  );
}
