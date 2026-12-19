import { useState } from 'react';
import { AlertTriangle, ChevronDown, ChevronRight, FileDiff } from 'lucide-react';
import type { DiffTable } from '../types';

export function DiffView({
  diff,
  defaultExpanded = true,
}: {
  diff: DiffTable;
  defaultExpanded?: boolean;
}) {
  const [expanded, setExpanded] = useState(defaultExpanded);

  return (
    <div className="diff-card">
      <button
        type="button"
        className="diff-header"
        onClick={() => setExpanded((v) => !v)}
      >
        <span className="diff-header-left">
          {expanded ? <ChevronDown size={14} /> : <ChevronRight size={14} />}
          <FileDiff size={14} className="diff-icon" />
          <span className="diff-path mono">{diff.path}</span>
          {!diff.oldExists && <span className="badge badge-info">新文件</span>}
          {!diff.located && (
            <span className="badge badge-warn">
              <AlertTriangle size={11} /> 未唯一定位
            </span>
          )}
          {diff.replacedCount > 0 && (
            <span className="diff-meta">{diff.replacedCount} 处替换</span>
          )}
        </span>
        <span className="diff-stats mono">
          <span className="diff-stat-add">+{diff.addedLines}</span>
          <span className="diff-stat-del">-{diff.removedLines}</span>
        </span>
      </button>

      {expanded && (
        <div className="diff-body mono">
          {diff.rows.length === 0 ? (
            <div className="diff-empty">无行级变更</div>
          ) : (
            <table className="diff-table">
              <tbody>
                {diff.rows.map((row, idx) => (
                  <tr key={idx} className={`diff-row diff-row-${row.kind}`}>
                    <td className="diff-lineno">{row.oldNo > 0 ? row.oldNo : ''}</td>
                    <td className="diff-lineno">{row.newNo > 0 ? row.newNo : ''}</td>
                    <td className="diff-sign">
                      {row.kind === 'add' ? '+' : row.kind === 'del' ? '-' : ' '}
                    </td>
                    <td className="diff-code">{row.text || ' '}</td>
                  </tr>
                ))}
              </tbody>
            </table>
          )}
        </div>
      )}
    </div>
  );
}
