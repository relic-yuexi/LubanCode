import { useEffect, useMemo, useRef, useState } from 'react';
import {
  FolderGit2,
  MessageSquare,
  Search,
  Server,
  Sparkles,
} from 'lucide-react';
import {
  buildSwitcherItems,
  fuzzyFilterSwitcherItems,
  type SwitcherItem,
} from '../lib/switcher';
import type {
  AppMode,
  NodeSummary,
  SplitMode,
  ThemeMode,
  ThreadSummary,
  WorkspaceSummary,
} from '../types';

interface QuickSwitcherProps {
  open: boolean;
  workspaces: WorkspaceSummary[];
  threads: ThreadSummary[];
  nodes: NodeSummary[];
  splitMode: SplitMode;
  theme: ThemeMode;
  appMode?: AppMode;
  onClose: () => void;
  onSelect: (item: SwitcherItem) => void;
}

export function QuickSwitcher(props: QuickSwitcherProps) {
  const [query, setQuery] = useState('');
  const [activeIdx, setActiveIdx] = useState(0);
  const inputRef = useRef<HTMLInputElement | null>(null);

  const allItems = useMemo(
    () =>
      buildSwitcherItems({
        workspaces: props.workspaces,
        threads: props.threads,
        nodes: props.nodes,
        splitMode: props.splitMode,
        theme: props.theme,
        appMode: props.appMode,
      }),
    [props.workspaces, props.threads, props.nodes, props.splitMode, props.theme, props.appMode],
  );

  const filtered = useMemo(
    () => fuzzyFilterSwitcherItems(allItems, query),
    [allItems, query],
  );

  useEffect(() => {
    if (props.open) {
      setQuery('');
      setActiveIdx(0);
      setTimeout(() => inputRef.current?.focus(), 0);
    }
  }, [props.open]);

  useEffect(() => {
    setActiveIdx(0);
  }, [query]);

  if (!props.open) return null;

  const handleKeyDown = (e: React.KeyboardEvent) => {
    if (e.key === 'Escape') {
      e.preventDefault();
      props.onClose();
    } else if (e.key === 'ArrowDown') {
      e.preventDefault();
      setActiveIdx((i) => Math.min(Math.max(0, filtered.length - 1), i + 1));
    } else if (e.key === 'ArrowUp') {
      e.preventDefault();
      setActiveIdx((i) => Math.max(0, i - 1));
    } else if (e.key === 'Enter' && filtered[activeIdx]) {
      e.preventDefault();
      props.onSelect(filtered[activeIdx]);
      props.onClose();
    }
  };

  const renderIcon = (kind: SwitcherItem['kind']) => {
    if (kind === 'workspace') return <FolderGit2 size={14} className="text-amber" />;
    if (kind === 'thread') return <MessageSquare size={14} className="text-accent" />;
    if (kind === 'node') return <Server size={14} className="text-emerald" />;
    return <Sparkles size={14} className="text-muted" />;
  };

  return (
    <div className="modal-backdrop" onMouseDown={props.onClose}>
      <div
        className="switcher-modal"
        onMouseDown={(e) => e.stopPropagation()}
        onKeyDown={handleKeyDown}
        role="dialog"
        aria-label="快速切换"
      >
        <div className="switcher-input-row">
          <Search size={15} className="text-muted" />
          <input
            ref={inputRef}
            type="text"
            className="switcher-input"
            value={query}
            onChange={(e) => setQuery(e.target.value)}
            placeholder="搜索项目、会话、节点或快捷操作…"
          />
          <kbd className="kbd">ESC</kbd>
        </div>
        <div className="switcher-results">
          {filtered.length === 0 ? (
            <div className="switcher-empty">没有匹配项</div>
          ) : (
            filtered.slice(0, 40).map((item, idx) => (
              <button
                key={item.id}
                type="button"
                className={`switcher-item ${idx === activeIdx ? 'switcher-item-active' : ''}`}
                onMouseEnter={() => setActiveIdx(idx)}
                onClick={() => {
                  props.onSelect(item);
                  props.onClose();
                }}
              >
                {renderIcon(item.kind)}
                <div className="switcher-item-text">
                  <span className="switcher-item-title">{item.title}</span>
                  <span className="switcher-item-sub mono">{item.subtitle}</span>
                </div>
                <span className="badge badge-muted">{item.kind}</span>
              </button>
            ))
          )}
        </div>
      </div>
    </div>
  );
}
