import { useEffect, useMemo, useRef, useState } from 'react';
import {
  FolderGit2,
  Heart,
  Loader2,
  MessageSquare,
  MessageSquareText,
  Search,
  Server,
  Sparkles,
} from 'lucide-react';
import {
  buildSwitcherItems,
  fuzzyFilterSwitcherItems,
  type SwitcherItem,
} from '../lib/switcher';
import { searchLoadedThreadMessages } from '../lib/chatNav';
import type {
  AppMode,
  NodeSummary,
  SplitMode,
  ThemeMode,
  ThreadRuntimeData,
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
  threadData?: Record<string, ThreadRuntimeData>;
  companionThreadId?: string;
  companionName?: string;
  onDeepSearchThreads?: () => Promise<number>;
  deepSearching?: boolean;
  unloadedThreadCount?: number;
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

  const filtered = useMemo(() => {
    const base = fuzzyFilterSwitcherItems(allItems, query);
    const trimmed = query.trim();
    if (trimmed.length < 2 || !props.threadData) return base;
    const messageHits = searchLoadedThreadMessages({
      threads: props.threads,
      threadData: props.threadData,
      companionThreadId: props.companionThreadId,
      companionName: props.companionName,
      query: trimmed,
      limit: 24,
    });
    const mapped: SwitcherItem[] = messageHits.map((hit) => ({
      id: hit.id,
      kind: 'message',
      title: hit.threadTitle,
      subtitle: `${hit.before}${hit.match}${hit.after}`,
      keywords: trimmed,
      threadId: hit.threadId,
      workspaceKey: hit.workspaceKey,
      messageItemId: hit.itemId,
      isCompanion: hit.isCompanion,
      snippetBefore: hit.before,
      snippetMatch: hit.match,
      snippetAfter: hit.after,
    }));
    return [...base, ...mapped];
  }, [
    allItems,
    props.companionName,
    props.companionThreadId,
    props.threadData,
    props.threads,
    query,
  ]);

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

  const visibleItems = filtered.slice(0, 48);

  const handleKeyDown = (e: React.KeyboardEvent) => {
    if (e.nativeEvent.isComposing || e.keyCode === 229) return;
    if (e.key === 'Escape') {
      e.preventDefault();
      props.onClose();
    } else if (e.key === 'ArrowDown') {
      e.preventDefault();
      setActiveIdx((i) => Math.min(Math.max(0, visibleItems.length - 1), i + 1));
    } else if (e.key === 'ArrowUp') {
      e.preventDefault();
      setActiveIdx((i) => Math.max(0, i - 1));
    } else if (e.key === 'Enter' && visibleItems[activeIdx]) {
      e.preventDefault();
      props.onSelect(visibleItems[activeIdx]);
      props.onClose();
    }
  };

  const renderIcon = (item: SwitcherItem) => {
    if (item.kind === 'workspace') return <FolderGit2 size={14} className="text-amber" />;
    if (item.kind === 'thread') return <MessageSquare size={14} className="text-accent" />;
    if (item.kind === 'message') {
      return item.isCompanion ? (
        <Heart size={14} className="text-amber" />
      ) : (
        <MessageSquareText size={14} className="text-emerald" />
      );
    }
    if (item.kind === 'node') return <Server size={14} className="text-emerald" />;
    return <Sparkles size={14} className="text-muted" />;
  };

  const kindLabel = (kind: SwitcherItem['kind']): string => {
    switch (kind) {
      case 'workspace':
        return '项目';
      case 'thread':
        return '对话';
      case 'message':
        return '消息';
      case 'node':
        return '节点';
      default:
        return '操作';
    }
  };

  const showDeepScan =
    Boolean(props.onDeepSearchThreads) &&
    query.trim().length >= 2 &&
    (props.unloadedThreadCount ?? 0) > 0;

  return (
    <div className="modal-backdrop" onMouseDown={props.onClose}>
      <div
        className="switcher-modal"
        onMouseDown={(e) => e.stopPropagation()}
        onKeyDown={handleKeyDown}
        role="dialog"
        aria-label="快速切换与消息搜索"
      >
        <div className="switcher-input-row">
          <Search size={15} className="text-muted" />
          <input
            ref={inputRef}
            type="text"
            className="switcher-input"
            value={query}
            onChange={(e) => setQuery(e.target.value)}
            placeholder="搜索项目、对话标题、历史消息正文、节点或快捷操作…"
          />
          <kbd className="kbd">ESC</kbd>
        </div>
        {showDeepScan && (
          <div className="switcher-deep-row">
            <span className="text-muted">
              尚有 {props.unloadedThreadCount} 条近期对话未加载正文缓存
            </span>
            <button
              type="button"
              className="btn btn-xs btn-secondary"
              disabled={props.deepSearching}
              onClick={() => void props.onDeepSearchThreads?.()}
            >
              {props.deepSearching ? (
                <Loader2 size={11} className="spin" />
              ) : (
                <Search size={11} />
              )}
              <span>{props.deepSearching ? '扫描中…' : '搜索全部历史正文'}</span>
            </button>
          </div>
        )}
        <div className="switcher-results">
          {visibleItems.length === 0 ? (
            <div className="switcher-empty">没有匹配项</div>
          ) : (
            visibleItems.map((item, idx) => (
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
                {renderIcon(item)}
                <div className="switcher-item-text">
                  <span className="switcher-item-title">{item.title}</span>
                  {item.kind === 'message' && item.snippetMatch ? (
                    <span className="switcher-item-sub">
                      {item.snippetBefore}
                      <mark className="chat-nav-mark">{item.snippetMatch}</mark>
                      {item.snippetAfter}
                    </span>
                  ) : (
                    <span className="switcher-item-sub mono">{item.subtitle}</span>
                  )}
                </div>
                <span className="badge badge-muted">{kindLabel(item.kind)}</span>
              </button>
            ))
          )}
        </div>
      </div>
    </div>
  );
}
