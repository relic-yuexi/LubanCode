import { useState } from 'react';
import {
  AlertTriangle,
  HelpCircle,
  ShieldAlert,
  ShieldCheck,
  X,
} from 'lucide-react';
import type {
  PendingAssistantApproval,
  PendingPermissionRequest,
  PendingRemoteApproval,
  PendingUserAsk,
} from '../types';

export function PermissionCard({
  item,
  onRespond,
  compact = false,
  onJump,
}: {
  item: PendingPermissionRequest;
  onRespond: (
    item: PendingPermissionRequest,
    decision: 'accept' | 'acceptForSession' | 'decline' | 'cancel',
  ) => void;
  compact?: boolean;
  onJump?: () => void;
}) {
  const inputText = item.input ? JSON.stringify(item.input, null, 2) : '';
  const preview = compact && inputText.length > 160 ? `${inputText.slice(0, 160)}…` : inputText;

  return (
    <div className={`approval-card ${compact ? 'approval-compact' : ''}`}>
      <div className="approval-head">
        <ShieldCheck size={15} className="text-amber" />
        <span className="approval-title">工具审批 · {item.tool}</span>
        <span className="badge badge-amber">本地</span>
        {onJump && (
          <button type="button" className="btn-link approval-jump" onClick={onJump}>
            跳转会话
          </button>
        )}
      </div>
      {item.reason && <div className="approval-reason">{item.reason}</div>}
      {preview && <pre className="approval-pre mono">{preview}</pre>}
      <div className="approval-actions">
        <button
          type="button"
          className="btn btn-sm btn-primary"
          onClick={() => onRespond(item, 'accept')}
        >
          允许一次
        </button>
        <button
          type="button"
          className="btn btn-sm btn-secondary"
          onClick={() => onRespond(item, 'acceptForSession')}
        >
          本会话允许
        </button>
        <button
          type="button"
          className="btn btn-sm btn-danger"
          onClick={() => onRespond(item, 'decline')}
        >
          拒绝
        </button>
        {!compact && (
          <button
            type="button"
            className="btn btn-sm btn-ghost"
            onClick={() => onRespond(item, 'cancel')}
            title="取消"
          >
            <X size={13} />
          </button>
        )}
      </div>
    </div>
  );
}

export function AskUserCard({
  item,
  onRespond,
  compact = false,
  onJump,
}: {
  item: PendingUserAsk;
  onRespond: (item: PendingUserAsk, answers: string[], cancelled?: boolean) => void;
  compact?: boolean;
  onJump?: () => void;
}) {
  const [selected, setSelected] = useState<string[]>([]);
  const [customText, setCustomText] = useState('');

  const toggleOption = (label: string) => {
    if (item.multiSelect) {
      setSelected((prev) =>
        prev.includes(label) ? prev.filter((x) => x !== label) : [...prev, label],
      );
    } else {
      setSelected([label]);
    }
  };

  const handleSubmit = () => {
    const answers = customText.trim() ? [...selected, customText.trim()] : selected;
    if (answers.length === 0) return;
    onRespond(item, answers, false);
  };

  return (
    <div className={`approval-card approval-ask ${compact ? 'approval-compact' : ''}`}>
      <div className="approval-head">
        <HelpCircle size={15} className="text-accent" />
        <span className="approval-title">{item.header || '等待确认'}</span>
        <span className="badge badge-info">提问</span>
        {onJump && (
          <button type="button" className="btn-link approval-jump" onClick={onJump}>
            跳转会话
          </button>
        )}
      </div>
      <div className="approval-question">{item.question}</div>

      {item.options.length > 0 && (
        <div className="ask-options">
          {item.options.map((opt) => {
            const active = selected.includes(opt.label);
            return (
              <button
                key={opt.label}
                type="button"
                className={`ask-option ${active ? 'ask-option-active' : ''}`}
                onClick={() => toggleOption(opt.label)}
              >
                <span className="ask-option-label">{opt.label}</span>
                {opt.description && (
                  <span className="ask-option-desc">{opt.description}</span>
                )}
              </button>
            );
          })}
        </div>
      )}

      <input
        type="text"
        className="input input-sm"
        value={customText}
        onChange={(e) => setCustomText(e.target.value)}
        placeholder="输入自定义答复…"
      />

      <div className="approval-actions">
        <button
          type="button"
          className="btn btn-sm btn-primary"
          disabled={selected.length === 0 && !customText.trim()}
          onClick={handleSubmit}
        >
          提交答复
        </button>
        <button
          type="button"
          className="btn btn-sm btn-ghost"
          onClick={() => onRespond(item, [], true)}
        >
          取消
        </button>
      </div>
    </div>
  );
}

export function AssistantApprovalCard({
  item,
  onRespond,
  compact = false,
}: {
  item: PendingAssistantApproval;
  onRespond: (item: PendingAssistantApproval, decision: 'accept' | 'decline') => void;
  compact?: boolean;
}) {
  return (
    <div className={`approval-card ${compact ? 'approval-compact' : ''}`}>
      <div className="approval-head">
        <ShieldCheck size={15} className="text-amber" />
        <span className="approval-title">后台任务审批 · {item.toolName}</span>
        <span className="badge badge-amber">任务</span>
      </div>
      {item.jobId && (
        <div className="approval-meta mono">任务 ID: {item.jobId}</div>
      )}
      {item.inputPreview && (
        <pre className="approval-pre mono">
          {compact && item.inputPreview.length > 160
            ? `${item.inputPreview.slice(0, 160)}…`
            : item.inputPreview}
        </pre>
      )}
      <div className="approval-actions">
        <button
          type="button"
          className="btn btn-sm btn-primary"
          onClick={() => onRespond(item, 'accept')}
        >
          允许
        </button>
        <button
          type="button"
          className="btn btn-sm btn-danger"
          onClick={() => onRespond(item, 'decline')}
        >
          拒绝
        </button>
      </div>
    </div>
  );
}

export function RemoteApprovalCard({
  item,
  onRespond,
  compact = false,
  onJump,
}: {
  item: PendingRemoteApproval;
  onRespond: (item: PendingRemoteApproval, decision: 'approve' | 'deny') => void;
  compact?: boolean;
  onJump?: () => void;
}) {
  const mat = item.material;
  const fallback = Boolean(mat.requiresLocalFallback);
  const summaryEntries = mat.summaryFields ? Object.entries(mat.summaryFields) : [];

  return (
    <div className={`approval-card approval-remote ${fallback ? 'approval-fallback' : ''} ${compact ? 'approval-compact' : ''}`}>
      <div className="approval-head">
        <ShieldAlert size={15} className={fallback ? 'text-danger' : 'text-amber'} />
        <span className="approval-title">远端审批 · {mat.toolName}</span>
        <span className="badge badge-purple">{mat.toolClass}</span>
        <span className="badge badge-muted mono">{item.nodeId}</span>
        {onJump && (
          <button type="button" className="btn-link approval-jump" onClick={onJump}>
            跳转会话
          </button>
        )}
      </div>

      <div className="approval-digest-row mono">
        <span className="approval-digest-label">SHA-256:</span>
        <code className="approval-digest" title={mat.argumentsSha256}>
          {compact ? `${mat.argumentsSha256.slice(0, 16)}…` : mat.argumentsSha256}
        </code>
        {mat.policyVersion && (
          <span className="approval-meta">policy {mat.policyVersion}</span>
        )}
      </div>

      {fallback && (
        <div className="approval-warning">
          <AlertTriangle size={14} />
          <span>
            需要本地节点兜底处理：远端已隐去敏感参数，不允许直接远程放行。
            {mat.fallbackReason ? ` (${mat.fallbackReason})` : ''}
          </span>
        </div>
      )}

      {!fallback && summaryEntries.length > 0 && (
        <div className="approval-summary-grid mono">
          {summaryEntries.map(([k, v]) => (
            <div key={k} className="approval-summary-item">
              <span className="text-muted">{k}:</span> <span>{v}</span>
            </div>
          ))}
        </div>
      )}

      <div className="approval-actions">
        <button
          type="button"
          className="btn btn-sm btn-primary"
          disabled={fallback}
          title={fallback ? 'requiresLocalFallback 为真，请在本地节点审批' : '批准此远端操作'}
          onClick={() => onRespond(item, 'approve')}
        >
          允许
        </button>
        <button
          type="button"
          className="btn btn-sm btn-danger"
          onClick={() => onRespond(item, 'deny')}
        >
          拒绝
        </button>
      </div>
    </div>
  );
}
