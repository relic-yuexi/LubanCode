import { useEffect, useMemo, useRef, useState } from 'react';
import {
  ArrowDownToLine,
  ArrowUpToLine,
  ChevronDown,
  ChevronUp,
  ListTree,
  Search,
  X,
} from 'lucide-react';
import type {
  ChatRoleFilter,
  ChatSearchMatch,
  ChatSearchRole,
  ChatTurnOutlineItem,
} from '../lib/chatNav';

function roleBadgeLabel(
  role: ChatSearchRole,
  mode: 'dev' | 'companion',
  assistantLabel: string,
): string {
  if (role === 'user') return mode === 'companion' ? '我' : '提问';
  if (role === 'assistant') return mode === 'companion' ? assistantLabel : '回复';
  if (role === 'thinking') return '思考';
  if (role === 'notice') return '提示';
  return '工具';
}

export function ChatSearchBar({
  open,
  mode,
  assistantLabel = '伴侣',
  query,
  roleFilter,
  matches,
  activeMatchIndex,
  inputRef,
  onQueryChange,
  onRoleFilterChange,
  onStep,
  onSelectMatch,
  onClose,
}: {
  open: boolean;
  mode: 'dev' | 'companion';
  assistantLabel?: string;
  query: string;
  roleFilter: ChatRoleFilter;
  matches: ChatSearchMatch[];
  activeMatchIndex: number;
  inputRef: React.RefObject<HTMLInputElement | null>;
  onQueryChange: (q: string) => void;
  onRoleFilterChange: (filter: ChatRoleFilter) => void;
  onStep: (delta: -1 | 1) => void;
  onSelectMatch: (index: number) => void;
  onClose: () => void;
}) {
  const [listExpanded, setListExpanded] = useState(true);

  useEffect(() => {
    if (query.trim()) {
      setListExpanded(true);
    }
  }, [query]);

  if (!open) return null;

  const hasQuery = query.trim().length > 0;
  const countText = !hasQuery
    ? '输入关键词'
    : matches.length === 0
      ? '无匹配'
      : `${activeMatchIndex + 1} / ${matches.length}`;

  const filterOptions: Array<{ id: ChatRoleFilter; label: string }> =
    mode === 'companion'
      ? [
          { id: 'all', label: '全部' },
          { id: 'user', label: '我' },
          { id: 'assistant', label: assistantLabel },
        ]
      : [
          { id: 'all', label: '全部' },
          { id: 'user', label: '提问' },
          { id: 'assistant', label: '回复' },
          { id: 'tool', label: '工具' },
        ];

  return (
    <div className="chat-search-bar" role="search" aria-label="对话内搜索">
      <div className="chat-search-row">
        <div className="chat-search-input-wrap">
          <Search size={13} className="text-muted shrink-0" />
          <input
            ref={inputRef}
            type="text"
            className="chat-search-input"
            value={query}
            onChange={(e) => onQueryChange(e.target.value)}
            onKeyDown={(e) => {
              if (e.nativeEvent.isComposing || e.keyCode === 229) return;
              if (e.key === 'Escape') {
                e.preventDefault();
                onClose();
              } else if (e.key === 'Enter') {
                e.preventDefault();
                if (matches.length > 0) {
                  onStep(e.shiftKey ? -1 : 1);
                }
              }
            }}
            placeholder={mode === 'companion' ? '搜索当前对话内容…' : '搜索当前对话、代码或工具输出…'}
            aria-label="搜索关键词"
          />
          {query && (
            <button
              type="button"
              className="icon-btn-xs"
              onClick={() => {
                onQueryChange('');
                inputRef.current?.focus();
              }}
              title="清空"
              aria-label="清空搜索"
            >
              <X size={12} />
            </button>
          )}
        </div>

        <span
          className={`chat-search-count mono ${hasQuery && matches.length === 0 ? 'text-amber' : 'text-muted'}`}
          aria-live="polite"
        >
          {countText}
        </span>

        <button
          type="button"
          className="icon-btn-xs"
          disabled={matches.length === 0}
          onClick={() => onStep(-1)}
          title="上一条匹配 (Shift+Enter)"
          aria-label="上一条匹配"
        >
          <ChevronUp size={14} />
        </button>
        <button
          type="button"
          className="icon-btn-xs"
          disabled={matches.length === 0}
          onClick={() => onStep(1)}
          title="下一条匹配 (Enter)"
          aria-label="下一条匹配"
        >
          <ChevronDown size={14} />
        </button>

        <div className="chat-search-filters" role="group" aria-label="按角色筛选">
          {filterOptions.map((opt) => (
            <button
              key={opt.id}
              type="button"
              className={`chat-search-filter-btn ${roleFilter === opt.id ? 'active' : ''}`}
              onClick={() => onRoleFilterChange(opt.id)}
            >
              {opt.label}
            </button>
          ))}
        </div>

        {matches.length > 0 && (
          <button
            type="button"
            className="btn btn-xs btn-ghost"
            onClick={() => setListExpanded((v) => !v)}
          >
            {listExpanded ? '收起列表' : '展开列表'}
          </button>
        )}

        <button
          type="button"
          className="icon-btn-xs"
          onClick={onClose}
          title="关闭搜索 (Esc)"
          aria-label="关闭搜索"
        >
          <X size={14} />
        </button>
      </div>

      {hasQuery && matches.length > 0 && listExpanded && (
        <div className="chat-search-results" role="listbox" aria-label="搜索结果列表">
          {matches.slice(0, 60).map((m, idx) => (
            <button
              key={m.id}
              type="button"
              role="option"
              aria-selected={idx === activeMatchIndex}
              className={`chat-search-result-item ${idx === activeMatchIndex ? 'active' : ''}`}
              onClick={() => onSelectMatch(idx)}
            >
              <span className="chat-search-result-meta">
                {m.turnIndex > 0 && <span className="badge badge-muted mono">#{m.turnIndex}</span>}
                <span className="badge badge-info">
                  {roleBadgeLabel(m.role, mode, assistantLabel)}
                </span>
                {m.matchCount > 1 && (
                  <span className="text-muted mono">{m.matchCount} 处</span>
                )}
              </span>
              <span className="chat-search-result-snippet">
                {m.before}
                <mark className="chat-nav-mark">{m.match}</mark>
                {m.after}
              </span>
            </button>
          ))}
          {matches.length > 60 && (
            <div className="chat-search-more text-muted">
              仅展示前 60 条，共 {matches.length} 条匹配，可用上下箭头跳转全部。
            </div>
          )}
        </div>
      )}
    </div>
  );
}

export function ChatOutlinePopover({
  open,
  turns,
  activeTurnIndex,
  showToolCount = false,
  onSelectTurn,
  onClose,
}: {
  open: boolean;
  turns: ChatTurnOutlineItem[];
  activeTurnIndex: number;
  showToolCount?: boolean;
  onSelectTurn: (turn: ChatTurnOutlineItem) => void;
  onClose: () => void;
}) {
  const [filterText, setFilterText] = useState('');
  const popRef = useRef<HTMLDivElement | null>(null);
  const filterRef = useRef<HTMLInputElement | null>(null);

  useEffect(() => {
    if (!open) return;
    setFilterText('');
    const t = window.setTimeout(() => filterRef.current?.focus(), 0);
    const onPointerDown = (e: MouseEvent) => {
      if (popRef.current && !popRef.current.contains(e.target as Node)) {
        onClose();
      }
    };
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.key === 'Escape') {
        e.preventDefault();
        onClose();
      }
    };
    document.addEventListener('mousedown', onPointerDown);
    window.addEventListener('keydown', onKeyDown);
    return () => {
      window.clearTimeout(t);
      document.removeEventListener('mousedown', onPointerDown);
      window.removeEventListener('keydown', onKeyDown);
    };
  }, [onClose, open]);

  const filteredTurns = useMemo(() => {
    const q = filterText.trim().toLowerCase();
    if (!q) return turns;
    return turns.filter(
      (t) => t.preview.toLowerCase().includes(q) || `#${t.index}`.includes(q),
    );
  }, [filterText, turns]);

  if (!open) return null;

  return (
    <div
      ref={popRef}
      className="chat-outline-popover"
      role="dialog"
      aria-label="对话目录"
    >
      <div className="chat-outline-head">
        <span>对话目录 · 共 {turns.length} 轮</span>
        <button
          type="button"
          className="icon-btn-xs"
          onClick={onClose}
          title="关闭目录 (Esc)"
          aria-label="关闭目录"
        >
          <X size={13} />
        </button>
      </div>
      {turns.length > 4 && (
        <div className="chat-outline-filter-wrap">
          <input
            ref={filterRef}
            type="text"
            className="chat-outline-filter"
            value={filterText}
            onChange={(e) => setFilterText(e.target.value)}
            placeholder="筛选轮次提问…"
            aria-label="筛选轮次提问"
          />
        </div>
      )}
      <div className="chat-outline-list">
        {filteredTurns.length === 0 ? (
          <div className="chat-outline-empty text-muted">没有匹配的轮次</div>
        ) : (
          filteredTurns.map((turn) => (
            <button
              key={turn.itemId}
              type="button"
              className={`chat-outline-item ${turn.index === activeTurnIndex ? 'active' : ''}`}
              onClick={() => {
                onSelectTurn(turn);
                onClose();
              }}
              title={turn.preview}
            >
              <span className="chat-outline-num mono">#{turn.index}</span>
              <span className="chat-outline-preview">{turn.preview}</span>
              {showToolCount && turn.toolCount > 0 && (
                <span className="badge badge-muted mono">{turn.toolCount} 工具</span>
              )}
            </button>
          ))
        )}
      </div>
    </div>
  );
}

export function ChatJumpRail({
  turnsCount,
  activeTurnIndex,
  awayFromBottom,
  isRunning = false,
  outlineOpen,
  onScrollTop,
  onPrevTurn,
  onToggleOutline,
  onNextTurn,
  onScrollBottom,
}: {
  turnsCount: number;
  activeTurnIndex: number;
  awayFromBottom: boolean;
  isRunning?: boolean;
  outlineOpen: boolean;
  onScrollTop: () => void;
  onPrevTurn: () => void;
  onToggleOutline: () => void;
  onNextTurn: () => void;
  onScrollBottom: () => void;
}) {
  if (turnsCount < 2 && !awayFromBottom) return null;

  const displayTurn = turnsCount > 0 ? Math.min(turnsCount, Math.max(1, activeTurnIndex || 1)) : 0;

  return (
    <nav className="chat-jump-rail" aria-label="对话快速跳转">
      <button
        type="button"
        className="chat-jump-btn"
        onClick={onScrollTop}
        title="回到顶部"
        aria-label="回到顶部"
      >
        <ArrowUpToLine size={13} />
      </button>
      {turnsCount >= 2 && (
        <>
          <button
            type="button"
            className="chat-jump-btn"
            onClick={onPrevTurn}
            disabled={displayTurn <= 1}
            title="上一轮提问"
            aria-label="上一轮提问"
          >
            <ChevronUp size={14} />
          </button>
          <button
            type="button"
            className={`chat-jump-pill mono ${outlineOpen ? 'active' : ''}`}
            onClick={onToggleOutline}
            title="展开对话目录 (⌘G / Ctrl+G)"
            aria-label="展开对话目录"
            aria-expanded={outlineOpen}
          >
            <ListTree size={11} />
            <span>
              {displayTurn}/{turnsCount}
            </span>
          </button>
          <button
            type="button"
            className="chat-jump-btn"
            onClick={onNextTurn}
            disabled={displayTurn >= turnsCount}
            title="下一轮提问"
            aria-label="下一轮提问"
          >
            <ChevronDown size={14} />
          </button>
        </>
      )}
      <button
        type="button"
        className={`chat-jump-btn ${awayFromBottom ? 'chat-jump-bottom-active' : ''}`}
        onClick={onScrollBottom}
        title={isRunning ? '回到底部查看最新输出' : '回到底部'}
        aria-label="回到底部"
      >
        <ArrowDownToLine size={13} />
      </button>
    </nav>
  );
}
