import { useState } from 'react';
import {
  CheckCircle2,
  ChevronDown,
  ChevronRight,
  Download,
  Loader2,
  Terminal,
  Wrench,
  XCircle,
  Ban,
} from 'lucide-react';
import type { StreamItem } from '../types';
import { formatDurationMs } from '../lib/state';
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

function summarizeInput(input: StreamItem['input']): string {
  if (!input) return '';
  if (typeof input === 'string') return input;
  if (typeof input.command === 'string') return input.command;
  if (typeof input.path === 'string') return input.path;
  if (typeof input.file_path === 'string') return input.file_path;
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

export function ToolCard({
  item,
  onLoadFullResult,
}: {
  item: StreamItem;
  onLoadFullResult?: (item: StreamItem) => Promise<void>;
}) {
  const [expanded, setExpanded] = useState(
    Boolean(item.status === 'failed' || item.diff),
  );
  const [loadingFull, setLoadingFull] = useState(false);

  const duration = formatDurationMs(item.startedAtMs, item.endedAtMs);
  const inputSummary = summarizeInput(item.input);
  const output = item.fullResultLoaded ? item.fullResultText : item.resultText;
  const isCommand = item.kind === 'command' || item.toolName === 'run_command';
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

  return (
    <div className={`tool-card tool-status-${item.status}`}>
      <div className="tool-card-header-row">
        <button
          type="button"
          className="tool-card-toggle"
          onClick={() => setExpanded((v) => !v)}
        >
          {expanded ? <ChevronDown size={14} /> : <ChevronRight size={14} />}
          {isCommand ? <Terminal size={13} className="text-muted" /> : <Wrench size={13} className="text-muted" />}
          <span className="tool-name mono">{item.toolName || 'tool'}</span>
          {inputSummary && <span className="tool-summary mono">{inputSummary}</span>}
        </button>

        <div className="tool-card-meta">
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

      {item.diff && <DiffView diff={item.diff} defaultExpanded={expanded || true} />}

      {expanded && (
        <div className="tool-card-body">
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
