// LubanCode 助理主界面——页面逻辑(W1/W2/W3/W4 + ChatGPT 式工作台)。
//
// 纪律:
//   - 页面只是订阅与投影:真账在服务端(SessionService/V3),刷新后凭
//     thread/list + thread/read 恢复,localStorage 只存非账本的 UI 偏好
//     (theme / sidebarCollapsed);
//   - 凭据不进 localStorage/URL(bootstrap fragment 交换完立即清);
//   - 零 innerHTML:所有消息与 Markdown 节点均由 AST + createElement/textContent
//     构建,杜绝 XSS;
//   - 断线不等于停止:WS 断了显示"已断线",在跑任务照跑,重连后补账。
'use strict';

(function () {
  const core = window.LubanAssistant;

  // ---- DOM ----
  const el = function (id) { return document.getElementById(id); };
  const connState = el('conn-state');
  const assistantMeta = el('assistant-meta');
  const transcript = el('transcript');
  const threadList = el('thread-list');
  const threadIdLabel = el('thread-id-label');
  const turnStatusLabel = el('turn-status-label');
  const composer = el('composer');
  const sayInput = el('say-input');
  const sendButton = el('send-button');
  const interruptButton = el('interrupt-button');
  const newThreadButton = el('new-thread-button');
  const welcome = el('welcome');
  const noticeOverlay = el('notice-overlay');
  const noticeTitle = el('notice-title');
  const noticeBody = el('notice-body');
  const noticeAction = el('notice-action');
  const configForm = el('config-form');
  const configStatusLine = el('config-status-line');
  const configSaveResult = el('config-save-result');
  const configTestResult = el('config-test-result');
  const stopAssistantButton = el('stop-assistant-button');

  // 侧栏 / 检索 / 主题 / 检查器 DOM
  const sidebarCollapseBtn = el('sidebar-collapse-button');
  const sidebarExpandBtn = el('sidebar-expand-button');
  const sidebarBackdrop = el('sidebar-backdrop');
  const threadSearchInput = el('thread-search-input');
  const threadSearchClear = el('thread-search-clear');
  const threadSearchCount = el('thread-search-count');
  const historyEmpty = el('history-empty');
  const themeToggleBtn = el('theme-toggle-button');
  const themeIconSun = el('theme-icon-sun');
  const themeIconMoon = el('theme-icon-moon');
  const themeToggleLabel = el('theme-toggle-label');
  const nodeHealthPill = el('node-health-pill');
  const nodeHealthLabel = el('node-health-label');
  const uiSeqBadge = el('ui-seq-badge');
  const inspectorToggleBtn = el('inspector-toggle-button');
  const inspectorCloseBtn = el('inspector-close-button');
  const inspectorBackdrop = el('inspector-backdrop');
  const inspectorDrawer = el('inspector-drawer');
  const inspectorBadge = el('inspector-badge');
  const inspectorNodeBadge = el('inspector-node-badge');
  const inspectorNodeState = el('inspector-node-state');
  const inspectorUiSeq = el('inspector-ui-seq');
  const inspectorConnDetail = el('inspector-conn-detail');
  const inspectorBootId = el('inspector-boot-id');
  const inspectorSelectedNode = el('inspector-selected-node');
  const inspectorNodeRefresh = el('inspector-node-refresh');
  const inspectorNodeList = el('inspector-node-list');
  const inspectorExpRefresh = el('inspector-experiment-refresh');
  const inspectorExpList = el('inspector-experiment-list');
  const inspectorExpEmpty = el('inspector-experiment-empty');
  const inspectorJobRefresh = el('inspector-job-refresh');
  const inspectorOpenTasks = el('inspector-open-tasks');
  const inspectorJobList = el('inspector-job-list');
  const inspectorJobEmpty = el('inspector-job-empty');

  // W2:任务/结果/审批
  const taskForm = el('task-form');
  const taskPrompt = el('task-prompt');
  const taskCreateResult = el('task-create-result');
  const taskFaceHint = el('task-face-hint');
  const taskListEl = el('task-list');
  const taskEmptyHint = el('task-empty-hint');
  const resultListEl = el('result-list');
  const resultEmptyHint = el('result-empty-hint');
  const approvalListEl = el('approval-list');
  const approvalEmptyHint = el('approval-empty-hint');
  const approvalBadge = el('approval-badge');

  let channel = null;
  let serverCapabilities = {};
  let takeoverArmed = false;
  let occupiedAutoRetried = false;
  let currentThreadId = '';
  let turnRunning = false;
  let isConnected = false;
  let isRecovering = false;
  let answeredApprovals = new Set();

  function hasCapabilityMethod(methodName) {
    const methods = serverCapabilities && serverCapabilities.methods;
    return Array.isArray(methods) && methods.indexOf(methodName) !== -1;
  }

  // ---- 页面投影状态(真账在服务端;这里只是缓存) ----
  let taskSnapshot = { tasks: [], automationAvailable: true };
  let jobsState = [];
  let experimentJobs = [];
  let externalNodes = [];
  let selectedNodeId = 'local';
  let pendingApprovals = [];
  let resolvedApprovals = [];
  let lastEventBootId = '';
  let lastEventSeq = 0;
  let uiSeq = 0;
  let taskRefreshTimer = null;
  let connDetailText = '等待连接';
  let remoteNodeSessions = {}; // nodeId -> { sessionId, projectId, projectPath, resultSyncMode, activeTurnId, streamState, historyGapShown }
  let remoteApprovals = []; // [{ nodeId, material, recordedAtMs, resolved, decision }]
  let remoteStreamPollTimer = null;
  let remoteApprovalPollTimer = null;
  let remoteStreamPollInFlight = false;
  let remoteApprovalPollInFlight = false;
  let remoteActivePollNodeId = '';
  let remoteToolCardMap = {}; // key -> remote tool card record
  let remoteApprovalCardMap = new Map(); // nodeId|requestId -> { li, entry }
  let remoteFullWaiters = new Map(); // nodeId|sessionId|toolCallId|resultId -> trigger fn

  // ---- UI 偏好:仅存主题与侧栏折叠状态(不存任何业务账或凭据) ----
  function safeStorageGet(key) {
    try { return localStorage.getItem(key); } catch (_) { return null; }
  }
  function safeStorageSet(key, val) {
    try { localStorage.setItem(key, val); } catch (_) { /* 忽略隐私模式限制 */ }
  }

  function isNarrowViewport() {
    return window.innerWidth <= 780;
  }
  function isInspectorOverlayViewport() {
    return window.innerWidth <= 1120;
  }

  function resolveEffectiveTheme() {
    const attr = document.documentElement.getAttribute('data-theme');
    if (attr === 'dark' || attr === 'light') return attr;
    if (window.matchMedia && window.matchMedia('(prefers-color-scheme: dark)').matches) {
      return 'dark';
    }
    return 'light';
  }

  function applyTheme(theme) {
    if (theme === 'dark' || theme === 'light') {
      document.documentElement.setAttribute('data-theme', theme);
      safeStorageSet('assistant.theme', theme);
    } else {
      document.documentElement.removeAttribute('data-theme');
    }
    const effective = resolveEffectiveTheme();
    if (themeIconSun && themeIconMoon) {
      themeIconSun.hidden = effective === 'dark';
      themeIconMoon.hidden = effective !== 'dark';
    }
    if (themeToggleLabel) {
      themeToggleLabel.textContent = effective === 'dark' ? '浅色' : '深色';
    }
  }

  applyTheme(safeStorageGet('assistant.theme') || '');
  if (themeToggleBtn) {
    themeToggleBtn.addEventListener('click', function () {
      applyTheme(resolveEffectiveTheme() === 'dark' ? 'light' : 'dark');
    });
  }

  function setSidebarCollapsed(collapsed) {
    if (isNarrowViewport()) {
      document.body.classList.toggle('mobile-sidebar-open', !collapsed);
      if (sidebarBackdrop) sidebarBackdrop.hidden = collapsed;
    } else {
      document.body.classList.toggle('sidebar-collapsed', collapsed);
      document.body.classList.remove('mobile-sidebar-open');
      if (sidebarBackdrop) sidebarBackdrop.hidden = true;
      safeStorageSet('assistant.sidebarCollapsed', collapsed ? '1' : '0');
    }
    if (sidebarCollapseBtn) sidebarCollapseBtn.setAttribute('aria-expanded', collapsed ? 'false' : 'true');
    if (sidebarExpandBtn) sidebarExpandBtn.setAttribute('aria-expanded', collapsed ? 'false' : 'true');
  }

  if (safeStorageGet('assistant.sidebarCollapsed') === '1' && !isNarrowViewport()) {
    document.body.classList.add('sidebar-collapsed');
  }
  if (sidebarCollapseBtn) {
    sidebarCollapseBtn.addEventListener('click', function () { setSidebarCollapsed(true); });
  }
  if (sidebarExpandBtn) {
    sidebarExpandBtn.addEventListener('click', function () {
      if (isNarrowViewport()) {
        setSidebarCollapsed(document.body.classList.contains('mobile-sidebar-open'));
      } else {
        setSidebarCollapsed(false);
      }
    });
  }
  if (sidebarBackdrop) {
    sidebarBackdrop.addEventListener('click', function () { setSidebarCollapsed(true); });
  }

  function setInspectorOpen(open) {
    document.body.classList.toggle('inspector-open', open);
    if (inspectorDrawer) inspectorDrawer.hidden = !open;
    if (inspectorToggleBtn) inspectorToggleBtn.setAttribute('aria-expanded', open ? 'true' : 'false');
    if (inspectorBackdrop) inspectorBackdrop.hidden = !(open && isInspectorOverlayViewport());
    if (open) {
      renderInspector();
    }
  }

  if (inspectorToggleBtn) {
    inspectorToggleBtn.addEventListener('click', function () {
      setInspectorOpen(!document.body.classList.contains('inspector-open'));
    });
  }
  if (inspectorCloseBtn) {
    inspectorCloseBtn.addEventListener('click', function () { setInspectorOpen(false); });
  }
  if (inspectorBackdrop) {
    inspectorBackdrop.addEventListener('click', function () { setInspectorOpen(false); });
  }
  if (inspectorOpenTasks) {
    inspectorOpenTasks.addEventListener('click', function () {
      selectView('tasks');
      if (isInspectorOverlayViewport()) setInspectorOpen(false);
      refreshTasks();
    });
  }
  if (inspectorNodeRefresh) {
    inspectorNodeRefresh.addEventListener('click', function () { refreshNodes(); });
  }
  if (inspectorExpRefresh) {
    inspectorExpRefresh.addEventListener('click', function () { refreshExperiments(); });
  }
  if (inspectorJobRefresh) {
    inspectorJobRefresh.addEventListener('click', function () { refreshTasks(); });
  }
  window.addEventListener('resize', function () {
    const open = document.body.classList.contains('inspector-open');
    if (inspectorBackdrop) inspectorBackdrop.hidden = !(open && isInspectorOverlayViewport());
    if (!isNarrowViewport() && sidebarBackdrop) {
      document.body.classList.remove('mobile-sidebar-open');
      sidebarBackdrop.hidden = true;
    }
  });

  // ---- 安全剪贴板复制(代码块一键复制) ----
  function copyTextToClipboard(text, button) {
    const done = function () {
      if (!button) return;
      button.textContent = '已复制';
      button.classList.add('copied');
      setTimeout(function () {
        button.textContent = '复制';
        button.classList.remove('copied');
      }, 1600);
    };
    const fallback = function () {
      try {
        const area = document.createElement('textarea');
        area.value = text;
        area.setAttribute('readonly', '');
        area.style.position = 'fixed';
        area.style.top = '-9999px';
        document.body.appendChild(area);
        area.select();
        document.execCommand('copy');
        document.body.removeChild(area);
        done();
      } catch (_) {
        if (button) button.textContent = '复制失败';
      }
    };
    if (navigator.clipboard && typeof navigator.clipboard.writeText === 'function') {
      navigator.clipboard.writeText(text).then(done, fallback);
    } else {
      fallback();
    }
  }

  // ---- 零 innerHTML 安全 Markdown DOM 渲染 ----
  function appendInlineTokens(parent, text) {
    const tokens = core.parseInlineTokens(text);
    for (const token of tokens) {
      switch (token.type) {
        case 'code': {
          const code = document.createElement('code');
          code.textContent = token.text;
          parent.appendChild(code);
          break;
        }
        case 'bold_italic': {
          const strong = document.createElement('strong');
          const em = document.createElement('em');
          em.textContent = token.text;
          strong.appendChild(em);
          parent.appendChild(strong);
          break;
        }
        case 'bold': {
          const strong = document.createElement('strong');
          strong.textContent = token.text;
          parent.appendChild(strong);
          break;
        }
        case 'italic': {
          const em = document.createElement('em');
          em.textContent = token.text;
          parent.appendChild(em);
          break;
        }
        case 'strike': {
          const del = document.createElement('del');
          del.textContent = token.text;
          parent.appendChild(del);
          break;
        }
        case 'link': {
          const safeHref = core.sanitizeUrl(token.href);
          if (safeHref) {
            const a = document.createElement('a');
            a.setAttribute('href', safeHref);
            a.setAttribute('rel', 'noopener noreferrer');
            a.setAttribute('target', '_blank');
            a.textContent = token.text;
            parent.appendChild(a);
          } else {
            parent.appendChild(document.createTextNode(token.text));
          }
          break;
        }
        default: {
          const lines = String(token.text || '').split('\n');
          for (let i = 0; i < lines.length; ++i) {
            if (i > 0) parent.appendChild(document.createElement('br'));
            if (lines[i]) parent.appendChild(document.createTextNode(lines[i]));
          }
          break;
        }
      }
    }
  }

  function renderMarkdownInto(container, markdownText) {
    container.textContent = '';
    const blocks = core.parseMarkdownBlocks(markdownText);
    for (const block of blocks) {
      switch (block.type) {
        case 'code_block': {
          const wrap = document.createElement('div');
          wrap.className = 'md-code-block';
          if (block.lang) wrap.setAttribute('data-lang', block.lang);
          const head = document.createElement('div');
          head.className = 'md-code-head';
          const langBadge = document.createElement('span');
          langBadge.className = 'md-lang';
          langBadge.textContent = block.lang || 'text';
          const copyBtn = document.createElement('button');
          copyBtn.type = 'button';
          copyBtn.className = 'copy-code-btn';
          copyBtn.textContent = '复制';
          const codeText = block.code || '';
          copyBtn.addEventListener('click', function () {
            copyTextToClipboard(codeText, copyBtn);
          });
          head.appendChild(langBadge);
          head.appendChild(copyBtn);
          const pre = document.createElement('pre');
          const codeEl = document.createElement('code');
          codeEl.textContent = codeText;
          pre.appendChild(codeEl);
          wrap.appendChild(head);
          wrap.appendChild(pre);
          container.appendChild(wrap);
          break;
        }
        case 'heading': {
          const lvl = Math.min(6, Math.max(1, block.level));
          const h = document.createElement('h' + lvl);
          appendInlineTokens(h, block.text);
          container.appendChild(h);
          break;
        }
        case 'hr': {
          container.appendChild(document.createElement('hr'));
          break;
        }
        case 'blockquote': {
          const bq = document.createElement('blockquote');
          appendInlineTokens(bq, block.text);
          container.appendChild(bq);
          break;
        }
        case 'list': {
          const listEl = document.createElement(block.ordered ? 'ol' : 'ul');
          for (const item of block.items) {
            const li = document.createElement('li');
            if (item.depth > 0) li.className = 'md-indent-' + item.depth;
            appendInlineTokens(li, item.text);
            listEl.appendChild(li);
          }
          container.appendChild(listEl);
          break;
        }
        case 'paragraph':
        default: {
          const p = document.createElement('p');
          appendInlineTokens(p, block.text);
          container.appendChild(p);
          break;
        }
      }
    }
  }

  // ---- 滚动纪律:仅在用户接近底部时自动跟随 ----
  function isNearBottom() {
    return (transcript.scrollHeight - transcript.scrollTop - transcript.clientHeight) < 120;
  }
  function scrollToBottom(force) {
    if (force || isNearBottom()) {
      transcript.scrollTop = transcript.scrollHeight;
    }
  }

  // ---- 流水表 ----
  let itemRows = new Map(); // itemId -> entry record
  let historyToolCards = new Map(); // tool_use_id -> tool card record
  let streamApprovalCards = new Map(); // requestId -> card element
  let rafScheduled = false;
  let dirtyMarkdownRows = new Set();

  function flushDirtyMarkdown() {
    rafScheduled = false;
    const rows = Array.from(dirtyMarkdownRows);
    dirtyMarkdownRows.clear();
    const shouldScroll = isNearBottom();
    for (const row of rows) {
      if (row.kind === 'assistant' && row.mdEl) {
        renderMarkdownInto(row.mdEl, row.rawText);
      } else if (row.kind === 'thinking' && row.bodyEl) {
        row.bodyEl.textContent = row.rawText;
        if (row.metaEl) row.metaEl.textContent = row.rawText.length + ' 字';
      } else if (row.kind === 'tool' && row.update) {
        row.update();
      }
    }
    if (shouldScroll) transcript.scrollTop = transcript.scrollHeight;
  }

  function scheduleRowRender(row) {
    dirtyMarkdownRows.add(row);
    if (rafScheduled) return;
    rafScheduled = true;
    if (typeof window.requestAnimationFrame === 'function') {
      window.requestAnimationFrame(flushDirtyMarkdown);
    } else {
      setTimeout(flushDirtyMarkdown, 16);
    }
  }

  function resetTranscript() {
    transcript.textContent = '';
    welcome.hidden = false;
    itemRows = new Map();
    historyToolCards = new Map();
    streamApprovalCards = new Map();
    remoteToolCardMap = {};
    remoteApprovalCardMap = new Map();
    dirtyMarkdownRows.clear();
  }

  function appendBubble(kind, label, text) {
    welcome.hidden = true;
    const li = document.createElement('li');
    li.className = 'msg ' + kind;
    if (kind === 'assistant') {
      const avatar = document.createElement('span');
      avatar.className = 'msg-avatar';
      avatar.setAttribute('aria-hidden', 'true');
      avatar.textContent = '✳';
      const wrap = document.createElement('div');
      wrap.className = 'msg-body-wrap';
      if (label) {
        const name = document.createElement('span');
        name.className = 'label';
        name.textContent = label;
        wrap.appendChild(name);
      }
      const md = document.createElement('div');
      md.className = 'md-content';
      renderMarkdownInto(md, text || '');
      wrap.appendChild(md);
      li.appendChild(avatar);
      li.appendChild(wrap);
      transcript.appendChild(li);
      scrollToBottom(false);
      return md;
    }
    if (label && kind !== 'user') {
      const name = document.createElement('span');
      name.className = 'label';
      name.textContent = label;
      li.appendChild(name);
    }
    const body = document.createElement('span');
    body.textContent = text || '';
    li.appendChild(body);
    transcript.appendChild(li);
    scrollToBottom(kind === 'user');
    return body;
  }

  function appendThinkingBlock(text, streaming) {
    welcome.hidden = true;
    const li = document.createElement('li');
    li.className = 'msg';
    const details = document.createElement('details');
    details.className = 'thinking-block' + (streaming ? ' streaming' : '');
    const summary = document.createElement('summary');
    const title = document.createElement('span');
    title.textContent = streaming ? '正在思考…' : '思考过程';
    const meta = document.createElement('span');
    meta.className = 'thinking-meta';
    meta.textContent = (text || '').length > 0 ? ((text || '').length + ' 字') : '';
    summary.appendChild(title);
    summary.appendChild(meta);
    const body = document.createElement('div');
    body.className = 'thinking-body';
    body.textContent = text || '';
    details.appendChild(summary);
    details.appendChild(body);
    li.appendChild(details);
    transcript.appendChild(li);
    scrollToBottom(false);
    return {
      kind: 'thinking',
      li: li,
      details: details,
      titleEl: title,
      metaEl: meta,
      bodyEl: body,
      rawText: text || '',
    };
  }

  function buildOutputSection(labelText, rawText) {
    const section = document.createElement('div');
    section.className = 'tool-card-section';
    const split = core.splitOutputPreview(rawText, 6, 420);
    let expanded = false;

    const head = document.createElement('div');
    head.className = 'tool-section-label';
    const title = document.createElement('span');
    title.textContent = labelText;
    head.appendChild(title);

    const pre = document.createElement('pre');
    pre.className = 'tool-pre';
    pre.textContent = split.preview;

    if (split.truncated) {
      const toggle = document.createElement('button');
      toggle.type = 'button';
      toggle.className = 'tool-toggle-btn';
      toggle.textContent = '展开全部 (' + split.totalLines + ' 行)';
      toggle.addEventListener('click', function () {
        expanded = !expanded;
        pre.textContent = expanded ? split.full : split.preview;
        toggle.textContent = expanded ? '收起预览' : ('展开全部 (' + split.totalLines + ' 行)');
      });
      head.appendChild(toggle);
    }

    section.appendChild(head);
    section.appendChild(pre);
    return section;
  }

  function hasStructuredResultFields(val) {
    if (!val || typeof val !== 'object' || Array.isArray(val)) return false;
    return (
      val.mode !== undefined ||
      val.truncated !== undefined ||
      val.fullDisabled !== undefined ||
      val.full_disabled !== undefined ||
      val.resultId !== undefined ||
      val.result_id !== undefined ||
      val.policyVersion !== undefined ||
      val.policy_version !== undefined ||
      val.errorCode !== undefined ||
      val.error_code !== undefined
    );
  }

  function isStructuredToolResultObject(val) {
    if (!val || typeof val !== 'object' || Array.isArray(val)) return false;
    return hasStructuredResultFields(val) ||
      val.toolCallId !== undefined ||
      val.tool_call_id !== undefined;
  }

  function createToolCardRecord(item) {
    const startedAtMs = Date.now();
    const meta = core.extractToolMeta(item);
    const li = document.createElement('li');
    li.className = 'msg';
    const card = document.createElement('div');
    card.className = 'tool-card';

    const head = document.createElement('div');
    head.className = 'tool-card-head';
    const nameEl = document.createElement('span');
    nameEl.className = 'tool-card-name';
    const statusPill = document.createElement('span');
    statusPill.className = 'status-pill';
    const metaWrap = document.createElement('span');
    metaWrap.className = 'tool-card-meta';
    const durationEl = document.createElement('span');
    const exitEl = document.createElement('code');
    metaWrap.appendChild(durationEl);
    metaWrap.appendChild(exitEl);
    head.appendChild(nameEl);
    head.appendChild(statusPill);
    head.appendChild(metaWrap);

    const bodyContainer = document.createElement('div');
    card.appendChild(head);
    card.appendChild(bodyContainer);
    li.appendChild(card);

    const fullState = {
      showingFull: false,
      fullText: null,
      loading: false,
      notice: '',
      fullDisabled: false,
    };

    const record = {
      kind: 'tool',
      li: li,
      startedAtMs: startedAtMs,
      item: Object.assign({}, item || {}),
      rawText: meta.outputText || '',
      update: function () {
        const curItem = record.item || {};
        const structuredSrc = isStructuredToolResultObject(curItem.result)
          ? curItem.result
          : (hasStructuredResultFields(curItem) ? curItem : null);
        const resultPayload = structuredSrc ? core.normalizeToolResultPayload(structuredSrc) : null;
        if (resultPayload && resultPayload.fullDisabled && !fullState.fullDisabled) {
          fullState.fullDisabled = true;
          if (!fullState.notice) {
            fullState.notice = '节点或当前会话未开启全文同步 (full_result_sync_disabled)，继续显示 preview';
          }
        }
        const m = core.extractToolMeta(Object.assign({}, curItem, {
          text: record.rawText || curItem.text,
        }));
        nameEl.textContent = m.toolName;
        statusPill.className = 'status-pill ' + m.status;
        statusPill.textContent = m.statusLabel;
        durationEl.textContent = m.durationLabel || '';
        if (m.exitCode != null) {
          exitEl.textContent = 'exit ' + m.exitCode;
          exitEl.hidden = false;
        } else {
          exitEl.textContent = '';
          exitEl.hidden = true;
        }
        bodyContainer.textContent = '';
        if (m.inputText && m.inputText !== '{}') {
          bodyContainer.appendChild(buildOutputSection('参数', m.inputText));
        }

        const displayMode = fullState.showingFull
          ? 'full'
          : (resultPayload ? resultPayload.mode : null);
        const baseOutputText = fullState.showingFull && fullState.fullText !== null
          ? fullState.fullText
          : (resultPayload ? resultPayload.text : m.outputText);

        const reqSessionId = String(
          (resultPayload && resultPayload.sessionId) || curItem.sessionId || curItem.session_id || currentThreadId || ''
        );
        const reqToolCallId = String(
          (resultPayload && resultPayload.toolCallId) || curItem.toolCallId || curItem.tool_call_id || curItem.id || ''
        );
        const reqResultId = String(
          (resultPayload && resultPayload.resultId) || curItem.resultId || curItem.result_id || ''
        );
        const canRequestFull = Boolean(
          resultPayload &&
          (resultPayload.mode === 'preview' &&
            (resultPayload.truncated || reqResultId || reqToolCallId))
        ) || Boolean(reqResultId && reqToolCallId);

        if (baseOutputText || resultPayload) {
          const outText = baseOutputText ||
            (resultPayload && resultPayload.status === 'metadata_only' ? '(二进制或仅元数据结果)' : '');
          const outSection = fullState.showingFull && fullState.fullText !== null
            ? (function () {
              const sec = document.createElement('div');
              sec.className = 'tool-card-section';
              const hd = document.createElement('div');
              hd.className = 'tool-section-label';
              const lbl = document.createElement('span');
              lbl.textContent = m.isError ? '错误输出' : '输出';
              hd.appendChild(lbl);
              const pre = document.createElement('pre');
              pre.className = 'tool-pre';
              pre.textContent = outText;
              sec.appendChild(hd);
              sec.appendChild(pre);
              return sec;
            })()
            : buildOutputSection(m.isError ? '错误输出' : '输出', outText);
          const headLabel = outSection.querySelector('.tool-section-label');
          if (headLabel && (displayMode || canRequestFull)) {
            const actionWrap = document.createElement('span');
            actionWrap.className = 'tool-section-actions';
            if (displayMode) {
              const modeBadge = document.createElement('span');
              modeBadge.className = 'tool-mode-badge ' + displayMode;
              modeBadge.textContent = displayMode === 'full' ? 'full' : 'preview';
              actionWrap.appendChild(modeBadge);
            }
            if (canRequestFull) {
              const fullBtn = document.createElement('button');
              fullBtn.type = 'button';
              fullBtn.className = 'tool-toggle-btn tool-full-btn';
              fullBtn.disabled = fullState.loading;
              fullBtn.textContent = fullState.loading
                ? '读取中…'
                : (fullState.showingFull ? '切回 preview' : '读取全文 (full)');
              fullBtn.addEventListener('click', function () {
                if (fullState.showingFull) {
                  fullState.showingFull = false;
                  record.update();
                  return;
                }
                if (fullState.fullText !== null) {
                  fullState.showingFull = true;
                  fullState.notice = '';
                  record.update();
                  return;
                }
                if (!channel || !hasCapabilityMethod('result/read_full')) {
                  fullState.notice = '当前服务未开启 result/read_full，继续显示 preview';
                  record.update();
                  return;
                }
                fullState.loading = true;
                fullState.notice = '';
                record.update();
                channel.request('result/read_full', {
                  sessionId: reqSessionId,
                  toolCallId: reqToolCallId,
                  resultId: reqResultId,
                }).then(function (reply) {
                  fullState.loading = false;
                  const normalized = core.normalizeToolResultPayload(
                    reply && reply.error ? reply : (reply && reply.result)
                  );
                  if (normalized.fullDisabled) {
                    fullState.fullDisabled = true;
                    fullState.showingFull = false;
                    fullState.notice = '节点或当前会话未开启全文同步 (full_result_sync_disabled)，继续显示 preview';
                  } else if (reply && reply.result && Array.isArray(reply.result.chunks)) {
                    const assembled = core.assembleResultChunks(reply.result.chunks);
                    if (!assembled.ok) {
                      fullState.showingFull = false;
                      fullState.notice = '分块校验失败 (' + assembled.error + ')，继续显示 preview';
                    } else {
                      fullState.fullText = assembled.text;
                      fullState.showingFull = true;
                      fullState.notice = '';
                    }
                  } else if (normalized.errorCode) {
                    fullState.showingFull = false;
                    fullState.notice = '读取全文失败 (' + normalized.errorCode + ')，继续显示 preview';
                  } else if (normalized.mode === 'full') {
                    fullState.fullText = normalized.text;
                    fullState.showingFull = true;
                    fullState.notice = '';
                  } else {
                    fullState.showingFull = false;
                    fullState.notice = '服务端未返回 full 模式结果，继续显示 preview';
                  }
                  record.update();
                }).catch(function () {
                  fullState.loading = false;
                  fullState.showingFull = false;
                  fullState.notice = '读取全文请求失败，继续显示 preview';
                  record.update();
                });
              });
              actionWrap.appendChild(fullBtn);
            }
            headLabel.appendChild(actionWrap);
          }
          if (fullState.notice) {
            const notice = document.createElement('div');
            notice.className = 'tool-result-notice';
            notice.textContent = fullState.notice;
            outSection.appendChild(notice);
          }
          bodyContainer.appendChild(outSection);
        }
      },
    };
    record.update();
    return record;
  }

  function appendToolCard(item) {
    welcome.hidden = true;
    const record = createToolCardRecord(item);
    transcript.appendChild(record.li);
    scrollToBottom(false);
    return record;
  }

  // ---- 统一交互式审批卡片(流内 + 审批页共用) ----
  function formatApprovalOutcomeText(outcome) {
    if (outcome === 'accepted') return '已批准';
    if (outcome === 'declined') return '已拒绝';
    if (outcome === 'timeout_declined') return '超时拒绝(未执行)';
    if (outcome === 'stale') return '已失效';
    return outcome || '已收口';
  }

  function buildApprovalCard(rawParams, options) {
    const opts = options || {};
    const actionable = opts.actionable !== false;
    const nowMs = Date.now();
    const cardModel = core.normalizeApprovalCard(rawParams, nowMs);
    const material = core.normalizeApprovalMaterial(rawParams);
    const isExpired = material.isExpired(nowMs);
    const summaryKeys = Object.keys(material.summaryFields);
    const blockApproveForBlind = material.hasMaterial && material.blindApproval && !material.requiresLocalFallback;
    const cannotApprove = material.requiresLocalFallback || isExpired || blockApproveForBlind;

    const card = document.createElement(opts.asListItem ? 'li' : 'div');
    card.className = 'approval-card risk-' + cardModel.risk + (actionable ? '' : ' resolved');
    card.dataset.requestId = cardModel.requestId;

    const head = document.createElement('div');
    head.className = 'approval-card-head';
    const tool = document.createElement('span');
    tool.className = 'approval-tool';
    tool.textContent = cardModel.toolName;
    head.appendChild(tool);

    if (material.toolClass && material.toolClass !== 'unknown') {
      const clsBadge = document.createElement('span');
      clsBadge.className = 'tool-class-badge';
      clsBadge.textContent = material.toolClass;
      head.appendChild(clsBadge);
    }

    const riskBadge = document.createElement('span');
    riskBadge.className = 'risk-badge ' + cardModel.risk;
    riskBadge.textContent = cardModel.riskLabel;
    head.appendChild(riskBadge);

    if (material.requiresLocalFallback) {
      const fb = document.createElement('span');
      fb.className = 'fallback-badge';
      fb.textContent = 'requires_local_fallback';
      head.appendChild(fb);
    }

    if (!actionable) {
      const outcomeEl = document.createElement('span');
      const isTimeout = cardModel.outcome === 'timeout_declined';
      outcomeEl.className = 'approval-outcome ' + (cardModel.outcome === 'accepted' ? 'accepted' : (isTimeout ? 'timeout' : 'declined'));
      outcomeEl.textContent = formatApprovalOutcomeText(cardModel.outcome);
      head.appendChild(outcomeEl);
    } else if (isExpired) {
      const expChip = document.createElement('span');
      expChip.className = 'status-pill failed';
      expChip.textContent = '已过期';
      head.appendChild(expChip);
    } else {
      const waitChip = document.createElement('span');
      waitChip.className = 'status-pill warn';
      waitChip.textContent = '等待审批';
      head.appendChild(waitChip);
    }
    card.appendChild(head);

    const summary = document.createElement('p');
    summary.className = 'approval-summary';
    summary.textContent = cardModel.summary;
    card.appendChild(summary);

    const metaRow = document.createElement('div');
    metaRow.className = 'approval-meta-row';
    const digestText = material.argumentsSha256Prefix || cardModel.argDigest;
    if (digestText) {
      const digestWrap = document.createElement('span');
      digestWrap.textContent = material.argumentsSha256Prefix ? '' : '摘要 ';
      const digestCode = document.createElement('code');
      digestCode.textContent = digestText;
      if (material.argumentsSha256) digestCode.title = material.argumentsSha256;
      digestWrap.appendChild(digestCode);
      metaRow.appendChild(digestWrap);
    }
    if (material.policyVersion) {
      const policyWrap = document.createElement('span');
      policyWrap.textContent = 'policy ';
      const policyCode = document.createElement('code');
      policyCode.textContent = material.policyVersion;
      policyWrap.appendChild(policyCode);
      metaRow.appendChild(policyWrap);
    }
    if (cardModel.expiresAtMs > 0 && actionable) {
      const exp = document.createElement('span');
      exp.className = 'approval-expiry';
      exp.dataset.expiresAtMs = String(cardModel.expiresAtMs);
      if (isExpired) {
        exp.textContent = '已过期';
        exp.classList.add('expired', 'urgent');
      } else {
        const secLeft = Math.max(0, Math.ceil((cardModel.expiresAtMs - nowMs) / 1000));
        exp.textContent = '剩余 ' + secLeft + ' 秒';
        if (secLeft <= 10) exp.classList.add('urgent');
      }
      metaRow.appendChild(exp);
    }
    if (cardModel.jobId) {
      const job = document.createElement('span');
      job.textContent = '任务 ' + cardModel.jobId.slice(0, 20) +
        (cardModel.occurrenceId ? ' · ' + cardModel.occurrenceId.slice(0, 14) : '');
      metaRow.appendChild(job);
    }
    if (metaRow.childNodes.length > 0) card.appendChild(metaRow);

    if (summaryKeys.length > 0) {
      const dl = document.createElement('dl');
      dl.className = 'approval-material-fields';
      for (let i = 0; i < summaryKeys.length; ++i) {
        const k = summaryKeys[i];
        const dt = document.createElement('dt');
        dt.textContent = k;
        const dd = document.createElement('dd');
        dd.textContent = material.summaryFields[k];
        dl.appendChild(dt);
        dl.appendChild(dd);
      }
      card.appendChild(dl);
    }

    if (material.requiresLocalFallback) {
      const fbBanner = document.createElement('div');
      fbBanner.className = 'approval-fallback-banner';
      fbBanner.textContent = '需在执行节点本地审批 (requires_local_fallback)' +
        (material.fallbackReason ? ' · ' + material.fallbackReason : '');
      card.appendChild(fbBanner);
    } else if (blockApproveForBlind) {
      const blindBanner = document.createElement('div');
      blindBanner.className = 'approval-blind-banner';
      blindBanner.textContent = '缺少必要审批摘要 (summaryFields 为空)，已禁用远程批准以防盲批。';
      card.appendChild(blindBanner);
    }

    if (cardModel.inputPreview && !material.requiresLocalFallback) {
      card.appendChild(buildOutputSection('参数预览', cardModel.inputPreview));
    }

    if (cardModel.reason && !actionable) {
      const reasonLine = document.createElement('div');
      reasonLine.className = 'hint';
      reasonLine.textContent = '备注: ' + cardModel.reason;
      card.appendChild(reasonLine);
    }

    if (actionable) {
      const reasonInput = document.createElement('input');
      reasonInput.type = 'text';
      reasonInput.className = 'approval-reason-input';
      reasonInput.placeholder = material.requiresLocalFallback
        ? '可选：填写拒绝原因（需在执行节点本地批准）…'
        : '可选：填写批准或拒绝原因…';
      reasonInput.setAttribute('aria-label', '审批原因（可选）');
      card.appendChild(reasonInput);

      const ops = document.createElement('div');
      ops.className = 'approval-actions';
      let acceptBtn = null;
      if (!material.requiresLocalFallback) {
        acceptBtn = document.createElement('button');
        acceptBtn.type = 'button';
        acceptBtn.className = 'primary';
        acceptBtn.dataset.approvalAccept = '1';
        acceptBtn.textContent = isExpired ? '已过期' : '批准';
        acceptBtn.disabled = cannotApprove;
      }
      const declineBtn = document.createElement('button');
      declineBtn.type = 'button';
      declineBtn.className = 'danger-btn';
      declineBtn.textContent = '拒绝';

      const submitDecision = function (decision, clickedBtn) {
        if (decision === 'accept' && (material.requiresLocalFallback || blockApproveForBlind || material.isExpired(Date.now()))) {
          if (acceptBtn) {
            acceptBtn.disabled = true;
            if (material.isExpired(Date.now())) acceptBtn.textContent = '已过期';
          }
          return;
        }
        const reason = reasonInput.value.trim();
        if (acceptBtn) acceptBtn.disabled = true;
        declineBtn.disabled = true;
        reasonInput.disabled = true;
        if (opts.onDecision) {
          opts.onDecision(cardModel.requestId, decision, reason, clickedBtn, card, {
            acceptBtn: acceptBtn,
            declineBtn: declineBtn,
            reasonInput: reasonInput,
            material: material,
            cannotApprove: cannotApprove,
          });
        }
      };
      if (acceptBtn) {
        acceptBtn.addEventListener('click', function () { submitDecision('accept', acceptBtn); });
        ops.appendChild(acceptBtn);
      }
      declineBtn.addEventListener('click', function () { submitDecision('decline', declineBtn); });
      ops.appendChild(declineBtn);
      card.appendChild(ops);
    }
    return card;
  }

  function appendStreamApprovalCard(params, source) {
    if (!params || !params.requestId) return;
    if (answeredApprovals.has(params.requestId) || streamApprovalCards.has(params.requestId)) return;
    welcome.hidden = true;
    const li = document.createElement('li');
    li.className = 'msg';
    const card = buildApprovalCard(params, {
      actionable: true,
      asListItem: false,
      onDecision: function (requestId, decision, reason, clickedBtn, cardEl, controls) {
        if (source === 'permission') {
          answeredApprovals.add(requestId);
          const payload = { decision: decision };
          if (reason) payload.reason = reason;
          channel.answerServerRequest(requestId, payload);
          const resolvedCard = buildApprovalCard(
            Object.assign({}, params, {
              outcome: decision === 'accept' ? 'accepted' : 'declined',
              reason: reason,
            }),
            { actionable: false, asListItem: false }
          );
          li.textContent = '';
          li.appendChild(resolvedCard);
          streamApprovalCards.delete(requestId);
        } else {
          respondApproval(requestId, decision, clickedBtn, reason, function (okResult) {
            if (okResult) {
              answeredApprovals.add(requestId);
              const resolvedCard = buildApprovalCard(
                Object.assign({}, params, {
                  outcome: decision === 'accept' ? 'accepted' : 'declined',
                  reason: reason,
                }),
                { actionable: false, asListItem: false }
              );
              li.textContent = '';
              li.appendChild(resolvedCard);
              streamApprovalCards.delete(requestId);
            } else {
              if (controls.acceptBtn) {
                const expiredNow = controls.material && controls.material.isExpired(Date.now());
                controls.acceptBtn.disabled = Boolean(controls.cannotApprove || expiredNow);
                if (expiredNow) controls.acceptBtn.textContent = '已过期';
              }
              controls.declineBtn.disabled = false;
              controls.reasonInput.disabled = false;
            }
          }, controls.material);
        }
      },
    });
    li.appendChild(card);
    transcript.appendChild(li);
    streamApprovalCards.set(params.requestId, li);
    scrollToBottom(true);
  }

  function updateStreamApprovalResolved(params) {
    if (!params || !params.requestId) return;
    const li = streamApprovalCards.get(params.requestId);
    if (!li) return;
    const resolvedCard = buildApprovalCard(params, { actionable: false, asListItem: false });
    li.textContent = '';
    li.appendChild(resolvedCard);
    streamApprovalCards.delete(params.requestId);
  }

  // 每秒刷新仍在等待审批的倒计时标签，并在过期后禁用批准按钮
  setInterval(function () {
    const nodes = document.querySelectorAll('.approval-expiry[data-expires-at-ms]');
    if (!nodes.length) return;
    const now = Date.now();
    nodes.forEach(function (node) {
      const exp = Number(node.dataset.expiresAtMs);
      if (!Number.isFinite(exp) || exp <= 0) return;
      if (now >= exp) {
        node.textContent = '已过期';
        node.classList.add('expired', 'urgent');
        const card = node.closest ? node.closest('.approval-card') : null;
        if (card) {
          const acceptBtn = card.querySelector('button[data-approval-accept="1"]');
          if (acceptBtn) {
            acceptBtn.disabled = true;
            acceptBtn.textContent = '已过期';
          }
        }
        return;
      }
      const left = Math.max(0, Math.ceil((exp - now) / 1000));
      node.textContent = '剩余 ' + left + ' 秒';
      node.classList.toggle('urgent', left <= 10);
    });
  }, 1000);

  // ---- 实时 item 事件 → 流水 ----
  function handleItemEvent(method, params) {
    if (!params || params.threadId !== currentThreadId) return;
    if (method === 'item/started') {
      const item = params.item || {};
      const itemType = item.type || 'text';
      if (itemType === 'text' || itemType === 'assistant') {
        const mdEl = appendBubble('assistant', '助理', item.text || '');
        itemRows.set(item.id, { kind: 'assistant', mdEl: mdEl, rawText: item.text || '' });
      } else if (itemType === 'thinking') {
        const rec = appendThinkingBlock(item.text || '', true);
        itemRows.set(item.id, rec);
      } else if (itemType === 'tool' || itemType === 'command') {
        const rec = appendToolCard(Object.assign({}, item, { status: 'running' }));
        itemRows.set(item.id, rec);
      } else if (itemType === 'error') {
        const body = appendBubble('error', '错误', item.text || '');
        itemRows.set(item.id, { kind: 'error', bodyEl: body, rawText: item.text || '' });
      } else {
        const rec = appendToolCard(item);
        itemRows.set(item.id, rec);
      }
    } else if (method === 'item/delta') {
      const row = itemRows.get(params.itemId);
      if (!row) return;
      row.rawText = (row.rawText || '') + (params.delta || '');
      if (row.kind === 'error' && row.bodyEl) {
        row.bodyEl.textContent = row.rawText;
        scrollToBottom(false);
      } else {
        scheduleRowRender(row);
      }
    } else if (method === 'item/completed') {
      const item = params.item || {};
      const row = itemRows.get(item.id);
      if (row) {
        if (row.kind === 'assistant') {
          if (item.text) row.rawText = item.text;
          renderMarkdownInto(row.mdEl, row.rawText);
          scrollToBottom(false);
        } else if (row.kind === 'thinking') {
          if (item.text) row.rawText = item.text;
          row.details.classList.remove('streaming');
          row.titleEl.textContent = '思考过程';
          row.metaEl.textContent = row.rawText.length > 0 ? (row.rawText.length + ' 字') : '';
          row.bodyEl.textContent = row.rawText;
        } else if (row.kind === 'tool') {
          row.item = Object.assign({}, row.item, item, {
            status: item.cancelled ? 'cancelled' : (item.isError ? 'failed' : 'done'),
            durationMs: Number.isFinite(item.durationMs)
              ? item.durationMs
              : Math.max(0, Date.now() - row.startedAtMs),
          });
          if (item.text) row.rawText = item.text;
          row.update();
          scrollToBottom(false);
        } else if (row.kind === 'error' && row.bodyEl && item.text) {
          row.bodyEl.textContent = item.text;
        }
      } else if (item.text || item.result !== undefined) {
        if (item.type === 'thinking') {
          appendThinkingBlock(item.text || '', false);
        } else if (item.type === 'tool' || item.type === 'command') {
          appendToolCard(Object.assign({}, item, {
            status: item.cancelled ? 'cancelled' : (item.isError ? 'failed' : 'done'),
          }));
        } else if (item.type === 'error') {
          appendBubble('error', '错误', item.text || '');
        } else {
          appendBubble('assistant', '助理', item.text || '');
        }
      }
    }
  }

  function setTurnRunning(running, lastStatus) {
    turnRunning = running;
    sendButton.disabled = running;
    interruptButton.disabled = !running;
    const statuses = {
      completed: '已完成',
      succeeded: '已完成',
      success: '已完成',
      failed: '执行失败',
      interrupted: '已停止',
      cancelled: '已取消',
    };
    turnStatusLabel.textContent = running ? '正在生成…'
      : (lastStatus ? (statuses[lastStatus] || lastStatus) : '');
    updateNodeHealthUI();
  }

  // thread/read 的历史条目 → 流水(把 tool_use 与 tool_result 合并进同一张卡片)
  function renderHistoryItem(entry) {
    if (entry.kind === 'compact_marker') {
      appendBubble('tool', '上下文压缩', '已压缩历史上下文(seq ' + entry.seq + ')');
      return;
    }
    for (const block of entry.content || []) {
      if (block.type === 'text' && block.text) {
        appendBubble(entry.role === 'user' ? 'user' : 'assistant',
          entry.role === 'user' ? '你' : '助理', block.text);
      } else if (block.type === 'thinking' && block.text) {
        appendThinkingBlock(block.text, false);
      } else if (block.type === 'tool_use') {
        const rec = appendToolCard({
          id: block.id || '',
          toolCallId: block.id || '',
          sessionId: currentThreadId || '',
          tool: block.name || 'tool',
          input: block.input || {},
          status: 'done',
        });
        if (block.id) historyToolCards.set(block.id, rec);
      } else if (block.type === 'tool_result') {
        const paired = block.tool_use_id ? historyToolCards.get(block.tool_use_id) : null;
        if (paired) {
          paired.item = Object.assign({}, paired.item, {
            toolCallId: block.tool_use_id || paired.item.toolCallId || '',
            resultId: block.resultId || block.result_id || paired.item.resultId || '',
            sessionId: block.sessionId || block.session_id || paired.item.sessionId || currentThreadId || '',
            result: block.content,
            isError: Boolean(block.isError),
            status: block.isError ? 'failed' : 'done',
          });
          paired.update();
        } else {
          appendToolCard({
            id: block.tool_use_id || '',
            toolCallId: block.tool_use_id || '',
            resultId: block.resultId || block.result_id || '',
            sessionId: block.sessionId || block.session_id || currentThreadId || '',
            tool: block.name || '工具结果',
            result: block.content,
            isError: Boolean(block.isError),
            status: block.isError ? 'failed' : 'done',
          });
        }
      }
    }
  }

  // ---- 历史侧栏(检索 + 时间戳 + 高亮) ----
  let knownThreads = [];
  let threadSearchQuery = '';

  function renderThreadList() {
    const filtered = core.filterThreads(knownThreads, threadSearchQuery);
    threadList.textContent = '';
    if (threadSearchClear) threadSearchClear.hidden = !threadSearchQuery;
    if (threadSearchCount) {
      threadSearchCount.textContent = knownThreads.length > 0
        ? (threadSearchQuery ? (filtered.length + '/' + knownThreads.length) : String(knownThreads.length))
        : '';
    }
    historyEmpty.hidden = filtered.length > 0;
    historyEmpty.textContent = threadSearchQuery
      ? '没有匹配的对话。'
      : '新的想法，从这里开始。';

    for (const entry of filtered.slice(0, 80)) {
      const li = document.createElement('li');
      if (entry.threadId === currentThreadId) li.classList.add('active');
      const button = document.createElement('button');
      button.type = 'button';
      const titleEl = document.createElement('span');
      titleEl.className = 'thread-item-title';
      titleEl.textContent = entry.title || entry.firstUserText || String(entry.threadId).slice(0, 12);
      const metaEl = document.createElement('span');
      metaEl.className = 'thread-item-meta';
      const timeText = core.formatRelativeTime(entry.updatedAt || entry.createdAt);
      if (timeText) {
        const timeSpan = document.createElement('span');
        timeSpan.textContent = timeText;
        metaEl.appendChild(timeSpan);
      }
      if (Number.isFinite(entry.messageCount) && entry.messageCount > 0) {
        const countSpan = document.createElement('span');
        countSpan.className = 'thread-count';
        countSpan.textContent = entry.messageCount + ' 条';
        metaEl.appendChild(countSpan);
      }
      button.title = (entry.title || '') + ' · ' + (entry.updatedAt || '') +
        ' · ' + (entry.messageCount || 0) + ' 条';
      button.appendChild(titleEl);
      if (metaEl.childNodes.length > 0) button.appendChild(metaEl);
      button.addEventListener('click', function () {
        selectView('chat');
        openThread(entry.threadId);
        renderThreadList();
        if (isNarrowViewport()) setSidebarCollapsed(true);
      });
      li.appendChild(button);
      threadList.appendChild(li);
    }
  }

  if (threadSearchInput) {
    threadSearchInput.addEventListener('input', function () {
      threadSearchQuery = threadSearchInput.value;
      renderThreadList();
    });
  }
  if (threadSearchClear) {
    threadSearchClear.addEventListener('click', function () {
      threadSearchQuery = '';
      if (threadSearchInput) threadSearchInput.value = '';
      renderThreadList();
      if (threadSearchInput) threadSearchInput.focus();
    });
  }

  function refreshThreadList() {
    if (!channel) return Promise.resolve();
    return channel.request('thread/list', { scope: 'cwd' }).then(function (reply) {
      knownThreads = (reply.result && reply.result.threads) || [];
      renderThreadList();
    }).catch(function () { /* 列表失败不掀聊天 */ });
  }

  function openThread(threadId) {
    currentThreadId = threadId;
    sessionStorage.setItem('assistant.lastThread', threadId);
    const entry = knownThreads.find(function (thread) { return thread.threadId === threadId; });
    threadIdLabel.textContent = entry && (entry.title || entry.firstUserText) || '对话 ' + String(threadId).slice(0, 8);
    threadIdLabel.title = threadIdLabel.textContent;
    resetTranscript();
    setTurnRunning(false, '');
    channel.request('thread/read', { threadId: threadId, lastSeq: 0 }).then(function (reply) {
      const result = reply.result || {};
      if (result.sourceFormat === 'v2') {
        appendBubble('tool', '旧账', '这场是旧格式账,只支持新会话');
        return;
      }
      for (const item of result.items || []) {
        renderHistoryItem(item);
      }
      scrollToBottom(true);
    }).catch(function (error) {
      appendBubble('error', '历史读取失败', String(error.message || error));
    });
  }

  // ---- 节点健康、节点选择与 ExperimentRunner 检查器 ----
  function refreshNodes() {
    if (!channel || !hasCapabilityMethod('node/list')) return Promise.resolve();
    return channel.request('node/list', {}).then(function (reply) {
      if (!reply || reply.error) return;
      const incoming = Array.isArray(reply.result)
        ? reply.result
        : ((reply.result && Array.isArray(reply.result.nodes)) ? reply.result.nodes : []);
      externalNodes = (reply.result && reply.result.replace === true)
        ? core.mergeNodeList([], incoming)
        : core.mergeNodeList(externalNodes, incoming);
      if (selectedNodeId !== 'local' && !externalNodes.some(function (n) {
        return String(n.nodeId || n.node_id || n.id || '') === selectedNodeId;
      })) {
        selectedNodeId = 'local';
      }
      updateNodeHealthUI();
    }).catch(function () { /* 节点列表失败不掀主界面 */ });
  }

  function refreshExperiments() {
    if (!channel || !hasCapabilityMethod('experiment/list')) {
      renderInspectorExperiments();
      return Promise.resolve();
    }
    return channel.request('experiment/list', {}).then(function (reply) {
      if (!reply || reply.error) return;
      const rawJobs = Array.isArray(reply.result)
        ? reply.result
        : ((reply.result && Array.isArray(reply.result.jobs)) ? reply.result.jobs
          : ((reply.result && Array.isArray(reply.result.experiments)) ? reply.result.experiments : []));
      experimentJobs = rawJobs.map(core.normalizeExperimentJob);
      renderInspectorExperiments();
    }).catch(function () { /* 实验列表失败不掀检查器 */ });
  }

  function cancelExperimentJob(job, button) {
    if (!channel || !job || !job.jobId) return;
    if (!hasCapabilityMethod('experiment/cancel')) {
      if (button) button.title = '服务端未开启 experiment/cancel';
      return;
    }
    if (button) button.disabled = true;
    channel.request('experiment/cancel', {
      sessionId: job.sessionId || currentThreadId || '',
      jobId: job.jobId,
    }).then(function (reply) {
      if (reply && reply.error) {
        if (button) {
          button.disabled = false;
          button.textContent = '取消失败';
        }
        return;
      }
      experimentJobs = core.reduceJobState(experimentJobs, {
        type: 'status',
        jobId: job.jobId,
        cancelRequested: true,
        state: (reply && reply.result && reply.result.state) || job.state,
      });
      renderInspectorExperiments();
      refreshExperiments();
    }).catch(function () {
      if (button) button.disabled = false;
    });
  }

  function renderInspectorExperiments() {
    if (!inspectorExpList || !inspectorExpEmpty) return;
    inspectorExpList.textContent = '';
    const canList = hasCapabilityMethod('experiment/list');
    const canCancel = hasCapabilityMethod('experiment/cancel');
    inspectorExpEmpty.hidden = experimentJobs.length > 0;
    if (experimentJobs.length === 0) {
      inspectorExpEmpty.textContent = canList
        ? '当前没有 ExperimentRunner 任务。'
        : '服务端未声明 experiment/list，实验面板待接入。';
      return;
    }
    for (const job of experimentJobs.slice(0, 20)) {
      const li = document.createElement('li');
      li.className = 'inspector-job-card inspector-exp-card';

      const head = document.createElement('div');
      head.className = 'inspector-job-head';
      const title = document.createElement('span');
      title.className = 'inspector-job-title';
      title.textContent = job.title || job.clientJobId || job.jobId;
      title.title = job.jobId + (job.clientJobId ? ' (' + job.clientJobId + ')' : '');
      const statusChip = document.createElement('span');
      statusChip.className = 'status-pill ' + job.state;
      statusChip.textContent = job.state;
      statusChip.title = job.statusLabel;
      head.appendChild(title);
      if (job.cancelRequested) {
        const cancelChip = document.createElement('span');
        cancelChip.className = 'state-chip warn';
        cancelChip.textContent = '取消中';
        head.appendChild(cancelChip);
      }
      head.appendChild(statusChip);
      li.appendChild(head);

      const meta = document.createElement('div');
      meta.className = 'inspector-exp-meta';
      const idSpan = document.createElement('span');
      idSpan.textContent = 'job ' + (job.jobId ? job.jobId.slice(0, 14) : '-');
      meta.appendChild(idSpan);
      if (job.exitCode !== null && job.exitCode !== undefined) {
        const exitSpan = document.createElement('span');
        exitSpan.textContent = 'exit ' + job.exitCode;
        meta.appendChild(exitSpan);
      }
      if (job.errorCode) {
        const errSpan = document.createElement('span');
        errSpan.textContent = 'err ' + job.errorCode;
        meta.appendChild(errSpan);
      }
      li.appendChild(meta);

      const logBox = document.createElement('pre');
      logBox.className = 'inspector-job-log';
      logBox.textContent = job.logsPreview || '';
      logBox.hidden = !job.logsPreview;
      li.appendChild(logBox);

      const noticeBox = document.createElement('div');
      noticeBox.className = 'inspector-exp-notice';
      noticeBox.hidden = !job.fullLogDisabled;
      if (job.fullLogDisabled) {
        noticeBox.textContent = '完整日志同步已禁用 (runner.full_log_sync_disabled)';
      }
      li.appendChild(noticeBox);

      const actions = document.createElement('div');
      actions.className = 'inspector-job-actions';
      const fullLogBtn = document.createElement('button');
      fullLogBtn.type = 'button';
      fullLogBtn.textContent = '完整日志';
      fullLogBtn.addEventListener('click', function () {
        if (job.fullLogDisabled || !hasCapabilityMethod('experiment/logs')) {
          noticeBox.textContent = '完整日志同步已禁用 (runner.full_log_sync_disabled)';
          noticeBox.hidden = false;
          return;
        }
        channel.request('experiment/logs', {
          sessionId: job.sessionId || currentThreadId || '',
          jobId: job.jobId,
        }).then(function (reply) {
          const errCode = (reply && reply.error && (reply.error.reason || reply.error.code || reply.error.message)) ||
            (reply && reply.result && (reply.result.errorCode || reply.result.error_code));
          if (errCode === 'runner.full_log_sync_disabled' || (reply && reply.result && reply.result.fullLogDisabled)) {
            noticeBox.textContent = '完整日志同步已禁用 (runner.full_log_sync_disabled)';
            noticeBox.hidden = false;
            return;
          }
          if (reply && reply.result && typeof reply.result.logs === 'string') {
            logBox.textContent = reply.result.logs;
            logBox.hidden = false;
            noticeBox.hidden = true;
          } else {
            noticeBox.textContent = '完整日志同步已禁用 (runner.full_log_sync_disabled)';
            noticeBox.hidden = false;
          }
        }).catch(function () {
          noticeBox.textContent = '完整日志同步已禁用 (runner.full_log_sync_disabled)';
          noticeBox.hidden = false;
        });
      });
      actions.appendChild(fullLogBtn);

      if (job.canStop && job.jobId) {
        const cancelBtn = document.createElement('button');
        cancelBtn.type = 'button';
        cancelBtn.className = 'danger-btn';
        cancelBtn.textContent = '取消';
        cancelBtn.disabled = !canCancel;
        if (!canCancel) cancelBtn.title = '服务端未开启 experiment/cancel';
        cancelBtn.addEventListener('click', function () {
          cancelExperimentJob(job, cancelBtn);
        });
        actions.appendChild(cancelBtn);
      }
      li.appendChild(actions);
      inspectorExpList.appendChild(li);
    }
  }

  // ---- 远端节点会话、流合并、工具全文拉取与远端审批 ----
  function getRemoteNodeSession(nodeId) {
    const id = String(nodeId || '').trim();
    if (!id || id === 'local') return null;
    if (!remoteNodeSessions[id]) {
      remoteNodeSessions[id] = {
        sessionId: '',
        projectId: '',
        projectPath: '',
        resultSyncMode: 'preview',
        activeTurnId: '',
        streamState: core.createRemoteStreamState(),
        historyGapShown: false,
      };
    }
    return remoteNodeSessions[id];
  }

  function findRemoteNode(nodeId) {
    const id = String(nodeId || '').trim();
    for (let i = 0; i < externalNodes.length; ++i) {
      const normalized = core.normalizeNodeEntry(externalNodes[i], 0);
      if (normalized.nodeId === id) {
        return normalized;
      }
    }
    return null;
  }

  function effectiveRemoteResultSyncMode(nodeId) {
    const node = findRemoteNode(nodeId);
    const rs = getRemoteNodeSession(nodeId);
    if (rs && rs.resultSyncMode === 'full' && node && node.allowFullToolResults === true) {
      return 'full';
    }
    return 'preview';
  }

  function makeRemoteToolKey(nodeId, sessionId, toolCallId, resultId, fallback) {
    if (toolCallId || resultId) {
      return [nodeId || '', sessionId || '', toolCallId || '', resultId || ''].join('|');
    }
    return [nodeId || '', sessionId || '', fallback || ''].join('|');
  }

  function makeRemoteApprovalKey(nodeId, requestId) {
    return String(nodeId || '') + '|' + String(requestId || '');
  }

  function countPendingRemoteApprovals() {
    let n = 0;
    for (let i = 0; i < remoteApprovals.length; ++i) {
      if (!remoteApprovals[i].resolved) ++n;
    }
    return n;
  }

  function stopRemotePollers() {
    if (remoteStreamPollTimer) {
      clearInterval(remoteStreamPollTimer);
      remoteStreamPollTimer = null;
    }
    if (remoteApprovalPollTimer) {
      clearInterval(remoteApprovalPollTimer);
      remoteApprovalPollTimer = null;
    }
    remoteActivePollNodeId = '';
  }

  function pollRemoteStreamOnce(nodeId) {
    if (!channel || !hasCapabilityMethod('remote/stream/read') || remoteStreamPollInFlight) return;
    const rs = getRemoteNodeSession(nodeId);
    if (!rs || !rs.sessionId) return;
    remoteStreamPollInFlight = true;
    const req = {
      nodeId: nodeId,
      sessionId: rs.sessionId,
      afterUiSeq: rs.streamState.lastUiSeq,
      maxRecords: 100,
    };
    if (rs.streamState.uiStreamId) req.uiStreamId = rs.streamState.uiStreamId;
    channel.request('remote/stream/read', req).then(function (reply) {
      if (reply && !reply.error && reply.result) {
        applyRemoteStreamBatch(Object.assign({ nodeId: nodeId, sessionId: rs.sessionId }, reply.result));
      }
    }).catch(function () { /* 轮询失败留待下拍重试 */ }).finally(function () {
      remoteStreamPollInFlight = false;
    });
  }

  function pollRemoteApprovalsOnce(nodeId) {
    if (!channel || !hasCapabilityMethod('remote/approval/list') || remoteApprovalPollInFlight) return;
    remoteApprovalPollInFlight = true;
    const req = (nodeId && nodeId !== 'local') ? { nodeId: nodeId } : {};
    channel.request('remote/approval/list', req).then(function (reply) {
      if (reply && !reply.error && reply.result && Array.isArray(reply.result.approvals)) {
        syncRemoteApprovalsList(reply.result.approvals);
      }
    }).catch(function () { /* 轮询失败留待下拍重试 */ }).finally(function () {
      remoteApprovalPollInFlight = false;
    });
  }

  function startRemotePollers(nodeId) {
    if (!nodeId || nodeId === 'local') return;
    stopRemotePollers();
    remoteActivePollNodeId = nodeId;
    pollRemoteStreamOnce(nodeId);
    pollRemoteApprovalsOnce(nodeId);
    remoteStreamPollTimer = setInterval(function () {
      const rs = getRemoteNodeSession(nodeId);
      if (!channel || !rs || !rs.sessionId || !rs.activeTurnId) {
        stopRemotePollers();
        return;
      }
      pollRemoteStreamOnce(nodeId);
    }, 250);
    remoteApprovalPollTimer = setInterval(function () {
      const rs = getRemoteNodeSession(nodeId);
      if (!channel || !rs || !rs.activeTurnId) {
        if (remoteApprovalPollTimer) {
          clearInterval(remoteApprovalPollTimer);
          remoteApprovalPollTimer = null;
        }
        return;
      }
      pollRemoteApprovalsOnce(nodeId);
    }, 250);
  }

  function renderOrUpdateRemoteToolCard(nodeId, sessionId, rec) {
    welcome.hidden = true;
    const p = (rec && rec.payload && typeof rec.payload === 'object') ? rec.payload : {};
    const toolCallId = String(p.toolCallId || p.tool_call_id || '');
    const resultId = String(p.resultId || p.result_id || '');
    const operationId = String(p.operationId || p.operation_id || '');
    const turnId = String(p.turnId || p.turn_id || '');
    const persistedEventId = String(p.persistedEventId || p.persisted_event_id || '');
    const effectiveSessionId = String(p.sessionId || p.session_id || sessionId || '');
    const key = makeRemoteToolKey(
      nodeId,
      effectiveSessionId,
      toolCallId,
      resultId,
      String(rec.uiStreamId || '') + ':' + String(rec.uiSeq || 0)
    );

    let entry = remoteToolCardMap[key];
    if (!entry) {
      const li = document.createElement('li');
      li.className = 'msg';
      const card = document.createElement('div');
      card.className = 'tool-card';
      card.dataset.remoteToolKey = key;

      const head = document.createElement('div');
      head.className = 'tool-card-head';
      const nameEl = document.createElement('span');
      nameEl.className = 'tool-card-name';
      const remoteBadge = document.createElement('span');
      remoteBadge.className = 'remote-node-badge';
      remoteBadge.textContent = '远端 · ' + nodeId;
      const flagsWrap = document.createElement('span');
      flagsWrap.className = 'tool-card-meta';
      head.appendChild(nameEl);
      head.appendChild(remoteBadge);
      head.appendChild(flagsWrap);

      const bodyWrap = document.createElement('div');
      card.appendChild(head);
      card.appendChild(bodyWrap);
      li.appendChild(card);

      entry = {
        key: key,
        nodeId: nodeId,
        sessionId: effectiveSessionId,
        toolCallId: toolCallId,
        resultId: resultId,
        operationId: operationId,
        turnId: turnId,
        persistedEventId: persistedEventId,
        toolName: String(p.toolName || p.tool_name || p.tool || toolCallId || '远端工具'),
        previewText: '',
        status: String(p.status || ''),
        truncated: Boolean(p.truncated),
        redacted: Boolean(p.redacted),
        showingFull: false,
        fullText: null,
        fullRedacted: false,
        loading: false,
        notice: '',
        li: li,
        nameEl: nameEl,
        flagsWrap: flagsWrap,
        bodyWrap: bodyWrap,
        render: null,
        requestFull: null,
      };
      remoteToolCardMap[key] = entry;
      transcript.appendChild(li);
    }

    if (p.toolName || p.tool_name || p.tool) {
      entry.toolName = String(p.toolName || p.tool_name || p.tool);
    }
    if (effectiveSessionId) entry.sessionId = effectiveSessionId;
    if (toolCallId) entry.toolCallId = toolCallId;
    if (resultId) entry.resultId = resultId;
    if (operationId) entry.operationId = operationId;
    if (turnId) entry.turnId = turnId;
    if (persistedEventId) entry.persistedEventId = persistedEventId;
    if (typeof p.text === 'string') entry.previewText = p.text;
    else if (typeof p.preview === 'string') entry.previewText = p.preview;
    if (p.status !== undefined) entry.status = String(p.status || '');
    if (typeof p.truncated === 'boolean') entry.truncated = p.truncated;
    if (typeof p.redacted === 'boolean') entry.redacted = p.redacted;

    const waiterKey = [entry.nodeId, entry.sessionId, entry.toolCallId, entry.resultId].join('|');

    entry.requestFull = function (forceRead) {
      if (!forceRead && entry.fullText !== null) {
        entry.showingFull = true;
        entry.notice = '';
        entry.render();
        return;
      }
      if (!channel || !hasCapabilityMethod('result/read_full')) {
        entry.notice = '当前服务未开启 result/read_full，继续显示 preview';
        entry.render();
        return;
      }
      entry.loading = true;
      entry.notice = '';
      entry.render();
      const reqPayload = {
        nodeId: entry.nodeId,
        sessionId: entry.sessionId,
        toolCallId: entry.toolCallId,
        resultId: entry.resultId,
        requestIfMissing: true,
        waitMs: 3000,
      };
      if (entry.operationId) reqPayload.operationId = entry.operationId;
      if (entry.turnId) reqPayload.turnId = entry.turnId;
      if (entry.persistedEventId) reqPayload.persistedEventId = entry.persistedEventId;

      channel.request('result/read_full', reqPayload).then(function (reply) {
        entry.loading = false;
        const normalized = core.normalizeToolResultPayload(
          reply && reply.error ? reply : (reply && reply.result)
        );
        if (normalized.fullDisabled) {
          remoteFullWaiters.delete(waiterKey);
          entry.showingFull = false;
          entry.notice = '节点或当前会话未开启全文同步 (full_result_sync_disabled)，继续显示 preview';
        } else if (reply && reply.result && reply.result.status === 'pending') {
          entry.showingFull = false;
          const cmdLabel = reply.result.commandId ? (' (' + reply.result.commandId + ')') : '';
          entry.notice = '正在向远端节点请求完整结果' + cmdLabel + '，等待回传…';
          remoteFullWaiters.set(waiterKey, function () {
            entry.requestFull(true);
          });
        } else if (reply && reply.result && Array.isArray(reply.result.chunks)) {
          remoteFullWaiters.delete(waiterKey);
          const assembled = core.assembleResultChunks(reply.result.chunks);
          if (!assembled.ok) {
            entry.showingFull = false;
            entry.notice = '分块校验失败 (' + assembled.error + ')，继续显示 preview';
          } else {
            entry.fullText = assembled.text;
            entry.fullRedacted = Boolean(assembled.redacted);
            entry.showingFull = true;
            entry.notice = '';
          }
        } else if (normalized.errorCode) {
          remoteFullWaiters.delete(waiterKey);
          entry.showingFull = false;
          entry.notice = '读取完整结果失败 (' + normalized.errorCode + ')，继续显示 preview';
        } else if (normalized.mode === 'full') {
          remoteFullWaiters.delete(waiterKey);
          entry.fullText = normalized.text;
          entry.fullRedacted = Boolean(normalized.redacted);
          entry.showingFull = true;
          entry.notice = '';
        } else {
          remoteFullWaiters.delete(waiterKey);
          entry.showingFull = false;
          entry.notice = '服务端未返回 full 模式结果，继续显示 preview';
        }
        entry.render();
      }).catch(function () {
        entry.loading = false;
        entry.showingFull = false;
        entry.notice = '读取完整结果请求失败，继续显示 preview';
        entry.render();
      });
    };

    entry.render = function () {
      entry.nameEl.textContent = entry.toolName;
      entry.flagsWrap.textContent = '';

      const activeRedacted = entry.showingFull ? (entry.fullRedacted || entry.redacted) : entry.redacted;
      if (activeRedacted) {
        const redBadge = document.createElement('span');
        redBadge.className = 'tool-flag-badge';
        redBadge.textContent = '已脱敏';
        entry.flagsWrap.appendChild(redBadge);
      }
      if (!entry.showingFull && entry.truncated) {
        const truncBadge = document.createElement('span');
        truncBadge.className = 'tool-flag-badge';
        truncBadge.textContent = '已截断';
        entry.flagsWrap.appendChild(truncBadge);
      }

      entry.bodyWrap.textContent = '';
      const sec = document.createElement('div');
      sec.className = 'tool-card-section';
      const headLabel = document.createElement('div');
      headLabel.className = 'tool-section-label';
      const titleSpan = document.createElement('span');
      titleSpan.textContent = entry.showingFull ? '完整结果' : '结果预览';
      headLabel.appendChild(titleSpan);

      const actionWrap = document.createElement('span');
      actionWrap.className = 'tool-section-actions';
      const modeBadge = document.createElement('span');
      modeBadge.className = 'tool-mode-badge ' + (entry.showingFull ? 'full' : 'preview');
      modeBadge.textContent = entry.showingFull ? 'full' : 'preview';
      actionWrap.appendChild(modeBadge);

      if (entry.toolCallId && entry.resultId) {
        const fullBtn = document.createElement('button');
        fullBtn.type = 'button';
        fullBtn.className = 'tool-toggle-btn tool-full-btn';
        fullBtn.disabled = entry.loading;
        fullBtn.textContent = entry.loading
          ? '读取中…'
          : (entry.showingFull ? '切回 preview' : '查看完整结果');
        fullBtn.addEventListener('click', function () {
          if (entry.showingFull) {
            entry.showingFull = false;
            entry.render();
          } else {
            entry.requestFull(false);
          }
        });
        actionWrap.appendChild(fullBtn);
      }

      headLabel.appendChild(actionWrap);
      sec.appendChild(headLabel);

      const pre = document.createElement('pre');
      pre.className = 'tool-pre';
      if (entry.showingFull && entry.fullText !== null) {
        pre.textContent = entry.fullText;
      } else if (entry.previewText) {
        pre.textContent = entry.previewText;
      } else if (entry.status === 'metadata_only') {
        pre.textContent = '(二进制或仅元数据结果)';
      } else if (entry.status === 'capture_incomplete') {
        pre.textContent = '(本地捕获不完整，未发布预览正文)';
      } else {
        pre.textContent = '';
      }
      sec.appendChild(pre);

      if (entry.notice) {
        const noticeEl = document.createElement('div');
        noticeEl.className = 'tool-result-notice';
        noticeEl.textContent = entry.notice;
        sec.appendChild(noticeEl);
      }
      entry.bodyWrap.appendChild(sec);
    };

    entry.render();
    scrollToBottom(false);
  }

  function handleRemoteResultReady(params) {
    if (!params) return;
    const key = [
      String(params.nodeId || ''),
      String(params.sessionId || ''),
      String(params.toolCallId || ''),
      String(params.resultId || ''),
    ].join('|');
    const waiter = remoteFullWaiters.get(key);
    if (waiter) {
      remoteFullWaiters.delete(key);
      waiter();
    }
  }

  function applyRemoteStreamBatch(payload) {
    if (!payload || typeof payload !== 'object') return;
    const nodeId = String(payload.nodeId || payload.node_id || selectedNodeId || '');
    if (!nodeId || nodeId === 'local') return;
    const rs = getRemoteNodeSession(nodeId);
    if (!rs) return;
    if (payload.sessionId && !rs.sessionId) {
      rs.sessionId = String(payload.sessionId);
    }

    const ingested = core.ingestRemoteStreamBatch(rs.streamState, payload);
    rs.streamState = ingested.state;

    if (rs.streamState.historyGap && !rs.historyGapShown) {
      rs.historyGapShown = true;
      appendBubble('tool', '远端流 · ' + nodeId, '较早的远端流事件已被裁剪 (historyGap)，当前显示保留范围内的记录。');
    }

    for (let i = 0; i < ingested.added.length; ++i) {
      const rec = ingested.added[i];
      const kind = rec.kind;
      const p = (rec.payload && typeof rec.payload === 'object') ? rec.payload : {};
      const recSessionId = rec.sessionId || rs.sessionId || '';

      if (kind === 'tool_result_preview') {
        renderOrUpdateRemoteToolCard(nodeId, recSessionId, rec);
      } else if (kind === 'assistant_message') {
        const text = String(p.text || p.content || '');
        appendBubble('assistant', '远端 · ' + nodeId, text);
        const msgTurnId = String(p.turnId || p.turn_id || '');
        const isTurnDone = p.streaming !== true && p.partial !== true && (
          p.status === 'completed' ||
          p.status === 'done' ||
          p.turnCompleted === true ||
          (msgTurnId && rs.activeTurnId && msgTurnId === rs.activeTurnId) ||
          (!msgTurnId && rs.activeTurnId && p.status === undefined)
        );
        if (isTurnDone) {
          rs.activeTurnId = '';
          if (selectedNodeId === nodeId || remoteActivePollNodeId === nodeId) {
            setTurnRunning(false, '');
            stopRemotePollers();
          }
        }
      } else if (kind === 'session_status') {
        const st = String(p.status || p.state || '').toLowerCase();
        if (st === 'cancelled' || st === 'canceled') {
          rs.activeTurnId = '';
          appendBubble('tool', '远端 · ' + nodeId, '远端回合已取消');
          if (selectedNodeId === nodeId || remoteActivePollNodeId === nodeId) {
            setTurnRunning(false, 'cancelled');
            stopRemotePollers();
          }
        } else if (st === 'completed' || st === 'failed') {
          rs.activeTurnId = '';
          if (selectedNodeId === nodeId || remoteActivePollNodeId === nodeId) {
            setTurnRunning(false, st);
            stopRemotePollers();
          }
        }
      } else if (kind === 'approval_decision') {
        markRemoteApprovalResolved({
          nodeId: nodeId,
          requestId: String(p.requestId || p.request_id || ''),
          sessionId: String(p.sessionId || p.session_id || recSessionId),
          decision: String(p.decision || p.outcome || ''),
        });
      } else if (kind === 'error') {
        appendBubble('error', '远端错误 · ' + nodeId, String(p.message || p.error || p.code || '未知远端错误'));
        if (rs.activeTurnId && (p.fatal === true || (p.turnId && String(p.turnId) === rs.activeTurnId))) {
          rs.activeTurnId = '';
          if (selectedNodeId === nodeId || remoteActivePollNodeId === nodeId) {
            setTurnRunning(false, 'failed');
            stopRemotePollers();
          }
        }
      }
    }
  }

  function buildRemoteApprovalCard(entry, options) {
    const opts = options || {};
    const nowMs = Date.now();
    const material = core.normalizeApprovalMaterial(entry.material || {});
    const isExpired = material.isExpired(nowMs);
    const resolved = Boolean(entry.resolved);
    const blockApproveForBlind = material.hasMaterial && material.blindApproval && !material.requiresLocalFallback;
    const cannotApprove = material.requiresLocalFallback || isExpired || blockApproveForBlind;
    const summaryKeys = Object.keys(material.summaryFields);

    const card = document.createElement(opts.asListItem ? 'li' : 'div');
    card.className = 'approval-card risk-medium' + (resolved ? ' resolved' : '');
    card.dataset.remoteNodeId = entry.nodeId || '';
    card.dataset.requestId = material.requestId || '';

    const head = document.createElement('div');
    head.className = 'approval-card-head';
    const tool = document.createElement('span');
    tool.className = 'approval-tool';
    tool.textContent = material.toolName;
    head.appendChild(tool);

    const remoteBadge = document.createElement('span');
    remoteBadge.className = 'remote-node-badge';
    remoteBadge.textContent = '远端审批 · ' + (entry.nodeId || '-');
    head.appendChild(remoteBadge);

    if (material.toolClass && material.toolClass !== 'unknown') {
      const clsBadge = document.createElement('span');
      clsBadge.className = 'tool-class-badge';
      clsBadge.textContent = material.toolClass;
      head.appendChild(clsBadge);
    }

    if (material.requiresLocalFallback) {
      const fb = document.createElement('span');
      fb.className = 'fallback-badge';
      fb.textContent = 'requires_local_fallback';
      head.appendChild(fb);
    }

    if (resolved) {
      const dec = String(entry.decision || '');
      const outcomeEl = document.createElement('span');
      const isApprove = dec === 'approve' || dec === 'accepted';
      outcomeEl.className = 'approval-outcome ' + (isApprove ? 'accepted' : 'declined');
      outcomeEl.textContent = isApprove ? '已批准' : ((dec === 'deny' || dec === 'declined') ? '已拒绝' : (dec || '已收口'));
      head.appendChild(outcomeEl);
    } else if (isExpired) {
      const expChip = document.createElement('span');
      expChip.className = 'status-pill failed';
      expChip.textContent = '已过期';
      head.appendChild(expChip);
    } else {
      const waitChip = document.createElement('span');
      waitChip.className = 'status-pill warn';
      waitChip.textContent = '等待审批';
      head.appendChild(waitChip);
    }
    card.appendChild(head);

    const metaRow = document.createElement('div');
    metaRow.className = 'approval-meta-row';
    if (material.argumentsSha256Prefix) {
      const digestWrap = document.createElement('span');
      const digestCode = document.createElement('code');
      digestCode.textContent = material.argumentsSha256Prefix;
      if (material.argumentsSha256) digestCode.title = material.argumentsSha256;
      digestWrap.appendChild(digestCode);
      metaRow.appendChild(digestWrap);
    }
    if (material.policyVersion) {
      const policyWrap = document.createElement('span');
      policyWrap.textContent = 'policy ';
      const policyCode = document.createElement('code');
      policyCode.textContent = material.policyVersion;
      policyWrap.appendChild(policyCode);
      metaRow.appendChild(policyWrap);
    }
    if (material.expiresAtMs > 0 && !resolved) {
      const exp = document.createElement('span');
      exp.className = 'approval-expiry';
      exp.dataset.expiresAtMs = String(material.expiresAtMs);
      if (isExpired) {
        exp.textContent = '已过期';
        exp.classList.add('expired', 'urgent');
      } else {
        const secLeft = Math.max(0, Math.ceil((material.expiresAtMs - nowMs) / 1000));
        exp.textContent = '剩余 ' + secLeft + ' 秒';
        if (secLeft <= 10) exp.classList.add('urgent');
      }
      metaRow.appendChild(exp);
    }
    if (metaRow.childNodes.length > 0) card.appendChild(metaRow);

    if (summaryKeys.length > 0) {
      const dl = document.createElement('dl');
      dl.className = 'approval-material-fields';
      for (let i = 0; i < summaryKeys.length; ++i) {
        const k = summaryKeys[i];
        const dt = document.createElement('dt');
        dt.textContent = k;
        const dd = document.createElement('dd');
        dd.textContent = material.summaryFields[k];
        dl.appendChild(dt);
        dl.appendChild(dd);
      }
      card.appendChild(dl);
    }

    if (material.requiresLocalFallback) {
      const fbBanner = document.createElement('div');
      fbBanner.className = 'approval-fallback-banner';
      fbBanner.textContent = '需在执行节点本地审批 (requires_local_fallback)' +
        (material.fallbackReason ? ' · ' + material.fallbackReason : '');
      card.appendChild(fbBanner);
    } else if (blockApproveForBlind) {
      const blindBanner = document.createElement('div');
      blindBanner.className = 'approval-blind-banner';
      blindBanner.textContent = '缺少必要审批摘要 (summaryFields 为空)，已禁用远程批准以防盲批。';
      card.appendChild(blindBanner);
    }

    if (!resolved) {
      const noticeEl = document.createElement('div');
      noticeEl.className = 'tool-result-notice';
      noticeEl.hidden = true;
      card.appendChild(noticeEl);

      const ops = document.createElement('div');
      ops.className = 'approval-actions';
      let approveBtn = null;
      if (!material.requiresLocalFallback) {
        approveBtn = document.createElement('button');
        approveBtn.type = 'button';
        approveBtn.className = 'primary';
        approveBtn.dataset.approvalAccept = '1';
        approveBtn.textContent = isExpired ? '已过期' : '批准';
        approveBtn.disabled = cannotApprove;
      }
      const denyBtn = document.createElement('button');
      denyBtn.type = 'button';
      denyBtn.className = 'danger-btn';
      denyBtn.textContent = '拒绝';

      const submitRemoteDecision = function (decision) {
        if (!channel || !hasCapabilityMethod('remote/approval/respond')) {
          noticeEl.textContent = '当前服务未开启 remote/approval/respond';
          noticeEl.hidden = false;
          return;
        }
        if (decision === 'approve' && (material.requiresLocalFallback || blockApproveForBlind || material.isExpired(Date.now()))) {
          if (approveBtn) {
            approveBtn.disabled = true;
            if (material.isExpired(Date.now())) approveBtn.textContent = '已过期';
          }
          return;
        }
        let req;
        try {
          req = core.buildRemoteApprovalRespondRequest({
            nodeId: entry.nodeId,
            requestId: material.requestId,
            sessionId: material.sessionId,
            decision: decision,
            argumentsSha256: material.argumentsSha256,
            decidedBy: 'assistant-web',
          });
        } catch (err) {
          noticeEl.textContent = String((err && err.message) || err);
          noticeEl.hidden = false;
          return;
        }
        if (approveBtn) approveBtn.disabled = true;
        denyBtn.disabled = true;
        noticeEl.hidden = true;
        channel.request('remote/approval/respond', req).then(function (reply) {
          if (!reply || reply.error || (reply.result && reply.result.ok === false)) {
            const errMsg = (reply && reply.error && (reply.error.message || (reply.error.data && reply.error.data.code))) || '远端审批提交失败';
            noticeEl.textContent = String(errMsg);
            noticeEl.hidden = false;
            if (approveBtn) {
              const expNow = material.isExpired(Date.now());
              approveBtn.disabled = Boolean(cannotApprove || expNow);
              if (expNow) approveBtn.textContent = '已过期';
            }
            denyBtn.disabled = false;
            return;
          }
          markRemoteApprovalResolved({
            nodeId: entry.nodeId,
            requestId: material.requestId,
            sessionId: material.sessionId,
            decision: (reply.result && reply.result.decision) || decision,
          });
        }).catch(function () {
          noticeEl.textContent = '远端审批请求出错';
          noticeEl.hidden = false;
          if (approveBtn) approveBtn.disabled = Boolean(cannotApprove || material.isExpired(Date.now()));
          denyBtn.disabled = false;
        });
      };

      if (approveBtn) {
        approveBtn.addEventListener('click', function () { submitRemoteDecision('approve'); });
        ops.appendChild(approveBtn);
      }
      denyBtn.addEventListener('click', function () { submitRemoteDecision('deny'); });
      ops.appendChild(denyBtn);
      card.appendChild(ops);
    }

    return card;
  }

  function renderRemoteApprovalInTranscript(entry) {
    const material = entry && entry.material ? entry.material : {};
    const requestId = String(material.requestId || material.request_id || '');
    if (!entry || !entry.nodeId || !requestId) return;
    const key = makeRemoteApprovalKey(entry.nodeId, requestId);
    const existingDom = remoteApprovalCardMap.get(key);
    if (existingDom) {
      existingDom.entry = entry;
      existingDom.li.textContent = '';
      existingDom.li.appendChild(buildRemoteApprovalCard(entry, { asListItem: false }));
      return;
    }
    if (entry.resolved) return;
    welcome.hidden = true;
    const li = document.createElement('li');
    li.className = 'msg';
    li.appendChild(buildRemoteApprovalCard(entry, { asListItem: false }));
    transcript.appendChild(li);
    remoteApprovalCardMap.set(key, { li: li, entry: entry });
    scrollToBottom(true);
  }

  function upsertRemoteApproval(rawEntry) {
    if (!rawEntry || typeof rawEntry !== 'object') return;
    const nodeId = String(rawEntry.nodeId || '');
    const material = (rawEntry.material && typeof rawEntry.material === 'object') ? rawEntry.material : {};
    const requestId = String(material.requestId || material.request_id || '');
    if (!nodeId || !requestId) return;
    const key = makeRemoteApprovalKey(nodeId, requestId);

    let entry = null;
    for (let i = 0; i < remoteApprovals.length; ++i) {
      const cur = remoteApprovals[i];
      const curReqId = String((cur.material && (cur.material.requestId || cur.material.request_id)) || '');
      if (makeRemoteApprovalKey(cur.nodeId, curReqId) === key) {
        entry = cur;
        break;
      }
    }
    if (entry) {
      entry.material = Object.assign({}, entry.material, material);
      if (rawEntry.recordedAtMs) entry.recordedAtMs = rawEntry.recordedAtMs;
      if (rawEntry.resolved === true) {
        entry.resolved = true;
        if (rawEntry.decision) entry.decision = String(rawEntry.decision);
      }
    } else {
      entry = {
        nodeId: nodeId,
        material: material,
        recordedAtMs: rawEntry.recordedAtMs || Date.now(),
        resolved: Boolean(rawEntry.resolved),
        decision: String(rawEntry.decision || ''),
      };
      remoteApprovals.unshift(entry);
      if (remoteApprovals.length > 50) remoteApprovals.length = 50;
    }

    renderRemoteApprovalInTranscript(entry);
    renderApprovals();
    updateNodeHealthUI();
  }

  function markRemoteApprovalResolved(params) {
    if (!params) return;
    const nodeId = String(params.nodeId || '');
    const requestId = String(params.requestId || params.request_id || '');
    if (!requestId) return;
    const decision = String(params.decision || '');

    let matched = null;
    for (let i = 0; i < remoteApprovals.length; ++i) {
      const cur = remoteApprovals[i];
      const curReqId = String((cur.material && (cur.material.requestId || cur.material.request_id)) || '');
      if (curReqId === requestId && (!nodeId || cur.nodeId === nodeId)) {
        cur.resolved = true;
        if (decision) cur.decision = decision;
        matched = cur;
        break;
      }
    }
    if (!matched && nodeId) {
      matched = {
        nodeId: nodeId,
        material: {
          requestId: requestId,
          sessionId: String(params.sessionId || ''),
        },
        recordedAtMs: Date.now(),
        resolved: true,
        decision: decision,
      };
      remoteApprovals.unshift(matched);
      if (remoteApprovals.length > 50) remoteApprovals.length = 50;
    }
    if (matched) {
      renderRemoteApprovalInTranscript(matched);
    }
    renderApprovals();
    updateNodeHealthUI();
  }

  function syncRemoteApprovalsList(approvals) {
    if (!Array.isArray(approvals)) return;
    for (let i = 0; i < approvals.length; ++i) {
      upsertRemoteApproval(approvals[i]);
    }
  }

  function updateNodeHealthUI() {
    const activeJobs = jobsState.filter(function (j) { return j.status === 'running'; }).length;
    const health = core.normalizeNodeHealth({
      connected: isConnected,
      recovering: isRecovering,
      automationAvailable: taskSnapshot.automationAvailable,
      turnRunning: turnRunning,
      activeJobs: activeJobs,
      uiSeq: Math.max(uiSeq, lastEventSeq),
      bootId: lastEventBootId,
      nodes: externalNodes,
      detail: connDetailText,
    });

    if (nodeHealthPill) {
      nodeHealthPill.className = 'health-pill ' + health.tone;
      nodeHealthPill.title = '节点状态: ' + health.displayState + ' (' + health.label + ') · uiSeq ' + health.uiSeq;
    }
    if (nodeHealthLabel) nodeHealthLabel.textContent = health.displayState;
    if (uiSeqBadge) uiSeqBadge.textContent = 'seq ' + health.uiSeq;

    if (inspectorNodeBadge) inspectorNodeBadge.className = 'health-pill ' + health.tone;
    if (inspectorNodeState) inspectorNodeState.textContent = health.displayState + ' · ' + health.label;
    if (inspectorUiSeq) inspectorUiSeq.textContent = String(health.uiSeq);
    if (inspectorConnDetail) inspectorConnDetail.textContent = connDetailText;
    if (inspectorBootId) inspectorBootId.textContent = health.bootId ? health.bootId.slice(0, 16) : '-';
    if (inspectorSelectedNode) inspectorSelectedNode.textContent = selectedNodeId || 'local';

    if (inspectorBadge) {
      const needsAttention = pendingApprovals.length > 0 || countPendingRemoteApprovals() > 0 || activeJobs > 0 || health.state === 'Degraded';
      inspectorBadge.hidden = !needsAttention;
    }

    if (inspectorNodeList) {
      inspectorNodeList.textContent = '';
      const hasLocalInList = health.nodes.some(function (n) { return n.nodeId === 'local'; });
      if (health.nodes.length > 0 && !hasLocalInList) {
        const isLocalSelected = selectedNodeId === 'local';
        const localLi = document.createElement('li');
        localLi.className = 'inspector-node-item' + (isLocalSelected ? ' selected' : '');
        localLi.dataset.nodeId = 'local';

        const lHead = document.createElement('div');
        lHead.className = 'inspector-job-head';
        const lName = document.createElement('span');
        lName.className = 'inspector-job-title';
        lName.textContent = 'local · 本地节点';
        const lBadge = document.createElement('span');
        lBadge.className = 'health-pill ' + health.tone;
        lBadge.textContent = health.displayState;
        lHead.appendChild(lName);
        lHead.appendChild(lBadge);
        localLi.appendChild(lHead);

        const lActions = document.createElement('div');
        lActions.className = 'inspector-node-actions';
        const lHint = document.createElement('span');
        lHint.textContent = '本机会话';
        const lBtn = document.createElement('button');
        lBtn.type = 'button';
        lBtn.className = 'mini-button';
        lBtn.textContent = isLocalSelected ? '当前目标' : '设为目标';
        lBtn.setAttribute('aria-pressed', isLocalSelected ? 'true' : 'false');
        lBtn.addEventListener('click', function (ev) {
          ev.stopPropagation();
          selectedNodeId = 'local';
          updateNodeHealthUI();
        });
        lActions.appendChild(lHint);
        lActions.appendChild(lBtn);
        localLi.appendChild(lActions);
        localLi.addEventListener('click', function () {
          selectedNodeId = 'local';
          updateNodeHealthUI();
        });
        inspectorNodeList.appendChild(localLi);
      }

      for (const node of health.nodes) {
        const isSelected = node.nodeId === selectedNodeId;
        const li = document.createElement('li');
        li.className = 'inspector-node-item' + (isSelected ? ' selected' : '');
        li.dataset.nodeId = node.nodeId;

        const head = document.createElement('div');
        head.className = 'inspector-job-head';
        const name = document.createElement('span');
        name.className = 'inspector-job-title';
        name.textContent = node.label;
        const badge = document.createElement('span');
        badge.className = 'health-pill ' + node.tone;
        badge.textContent = node.displayState;
        badge.title = node.stateLabel +
          ' | alive=' + node.alive +
          ' online=' + node.online +
          ' acceptingWork=' + node.acceptingWork;
        head.appendChild(name);
        head.appendChild(badge);
        li.appendChild(head);

        const meta = document.createElement('div');
        meta.className = 'inspector-node-meta';
        const lastContactLabel = node.lastContactMs
          ? (core.formatRelativeTime(node.lastContactMs) || String(node.lastContactMs))
          : '-';
        const contactSpan = document.createElement('span');
        contactSpan.textContent = 'lastContact ' + lastContactLabel;
        const workersSpan = document.createElement('span');
        workersSpan.textContent = 'workers ' + node.activeWorkers + '/' + node.workerConcurrencyLimit;
        const expSpan = document.createElement('span');
        expSpan.textContent = 'experiments ' + node.activeExperiments;
        const seqSpan = document.createElement('span');
        seqSpan.textContent = 'seq ' + node.uiSeq;
        meta.appendChild(contactSpan);
        meta.appendChild(workersSpan);
        meta.appendChild(expSpan);
        meta.appendChild(seqSpan);
        li.appendChild(meta);

        if (node.reasonCode || node.detail) {
          const d = document.createElement('div');
          d.className = 'hint';
          d.textContent = [node.reasonCode, node.detail].filter(Boolean).join(' · ');
          li.appendChild(d);
        }

        if (node.nodeId !== 'local') {
          const rs = getRemoteNodeSession(node.nodeId);
          if (node.allowFullToolResults !== true && rs && rs.resultSyncMode === 'full') {
            rs.resultSyncMode = 'preview';
          }
          const remoteRow = document.createElement('div');
          remoteRow.className = 'inspector-node-remote-row';
          const remoteMeta = document.createElement('span');
          remoteMeta.className = 'inspector-node-remote-meta';
          const parts = [];
          if (rs && rs.sessionId) parts.push('session ' + rs.sessionId.slice(0, 14));
          if (rs && rs.projectId) parts.push('project ' + rs.projectId.slice(0, 14));
          remoteMeta.textContent = parts.length > 0 ? parts.join(' · ') : '未绑定远端会话';
          remoteMeta.title = rs && (rs.sessionId || rs.projectId)
            ? [rs.sessionId ? ('session: ' + rs.sessionId) : '', rs.projectId ? ('project: ' + rs.projectId) : ''].filter(Boolean).join('\n')
            : '发送消息时将自动打开远端会话';

          const fullLabel = document.createElement('label');
          fullLabel.className = 'remote-full-toggle';
          fullLabel.title = node.allowFullToolResults === true
            ? '显式允许本节点远端会话拉取完整工具结果 (full)'
            : '节点未启用全文同步 (allowFullToolResults=false)';
          const fullCheckbox = document.createElement('input');
          fullCheckbox.type = 'checkbox';
          fullCheckbox.checked = Boolean(node.allowFullToolResults === true && rs && rs.resultSyncMode === 'full');
          fullCheckbox.disabled = node.allowFullToolResults !== true;
          const fullText = document.createElement('span');
          fullText.textContent = 'Full 全文';
          fullLabel.addEventListener('click', function (ev) { ev.stopPropagation(); });
          fullCheckbox.addEventListener('click', function (ev) { ev.stopPropagation(); });
          fullCheckbox.addEventListener('change', function () {
            const sessionState = getRemoteNodeSession(node.nodeId);
            if (!sessionState) return;
            const wantFull = Boolean(fullCheckbox.checked && node.allowFullToolResults === true);
            sessionState.resultSyncMode = wantFull ? 'full' : 'preview';
            if (channel && hasCapabilityMethod('remote/session/open') && sessionState.sessionId) {
              const openReq = {
                nodeId: node.nodeId,
                sessionId: sessionState.sessionId,
                resultSyncMode: sessionState.resultSyncMode,
              };
              if (sessionState.projectId) openReq.projectId = sessionState.projectId;
              if (sessionState.projectPath) openReq.projectPath = sessionState.projectPath;
              channel.request('remote/session/open', openReq).then(function (reply) {
                if (!reply || reply.error) {
                  sessionState.resultSyncMode = 'preview';
                } else if (reply.result && reply.result.resultSyncMode) {
                  sessionState.resultSyncMode = (reply.result.resultSyncMode === 'full' && node.allowFullToolResults === true)
                    ? 'full' : 'preview';
                }
                updateNodeHealthUI();
              }).catch(function () {
                sessionState.resultSyncMode = 'preview';
                updateNodeHealthUI();
              });
            } else {
              updateNodeHealthUI();
            }
          });
          fullLabel.appendChild(fullCheckbox);
          fullLabel.appendChild(fullText);
          remoteRow.appendChild(remoteMeta);
          remoteRow.appendChild(fullLabel);
          li.appendChild(remoteRow);
        }

        const actions = document.createElement('div');
        actions.className = 'inspector-node-actions';
        const readinessText = document.createElement('span');
        readinessText.textContent = node.acceptingWork ? '接单中' : (node.online ? '在线未接单' : (node.alive ? '存活离线' : '不可用'));
        const selectBtn = document.createElement('button');
        selectBtn.type = 'button';
        selectBtn.className = 'mini-button';
        selectBtn.textContent = isSelected ? '当前目标' : '设为目标';
        selectBtn.setAttribute('aria-pressed', isSelected ? 'true' : 'false');
        selectBtn.addEventListener('click', function (ev) {
          ev.stopPropagation();
          selectedNodeId = node.nodeId;
          updateNodeHealthUI();
        });
        actions.appendChild(readinessText);
        actions.appendChild(selectBtn);
        li.appendChild(actions);

        li.addEventListener('click', function () {
          selectedNodeId = node.nodeId;
          updateNodeHealthUI();
        });
        inspectorNodeList.appendChild(li);
      }
    }
  }

  function renderInspectorJobs() {
    if (!inspectorJobList || !inspectorJobEmpty) return;
    inspectorJobList.textContent = '';
    inspectorJobEmpty.hidden = jobsState.length > 0;
    for (const job of jobsState.slice(0, 30)) {
      const li = document.createElement('li');
      li.className = 'inspector-job-card';

      const head = document.createElement('div');
      head.className = 'inspector-job-head';
      const title = document.createElement('span');
      title.className = 'inspector-job-title';
      title.textContent = job.title;
      title.title = job.title;
      const kindChip = document.createElement('span');
      kindChip.className = 'state-chip';
      kindChip.textContent = job.kindLabel;
      const statusChip = document.createElement('span');
      statusChip.className = 'status-pill ' + job.status;
      statusChip.textContent = job.statusLabel;
      head.appendChild(title);
      head.appendChild(kindChip);
      head.appendChild(statusChip);
      li.appendChild(head);

      const logBox = document.createElement('pre');
      logBox.className = 'inspector-job-log';
      logBox.textContent = job.logsPreview || '';
      logBox.hidden = !job.logsPreview;
      li.appendChild(logBox);

      const actions = document.createElement('div');
      actions.className = 'inspector-job-actions';
      const logBtn = document.createElement('button');
      logBtn.type = 'button';
      logBtn.textContent = logBox.hidden ? '日志' : '收起日志';
      logBtn.addEventListener('click', function () {
        if (logBox.hidden) {
          logBox.hidden = false;
          logBtn.textContent = '收起日志';
          if (job.kind === 'experiment' && job.fullLogDisabled) {
            logBox.textContent = '完整日志同步已禁用 (runner.full_log_sync_disabled)';
          } else if (!logBox.textContent && channel && job.jobId) {
            logBox.textContent = '读取中…';
            channel.request('task/read', { jobId: job.jobId }).then(function (reply) {
              const occs = (reply.result && reply.result.occurrences) || [];
              const lines = [];
              for (const o of occs.slice(0, 5)) {
                lines.push((stateLabel[o.state] || o.state) + (o.outcome ? ' · ' + (outcomeLabel[o.outcome] || o.outcome) : '') + (o.detail ? ' · ' + o.detail : ''));
                if (o.result && o.result.replyText) lines.push(String(o.result.replyText).slice(0, 300));
              }
              logBox.textContent = lines.join('\n') || '暂无日志输出。';
            }).catch(function () {
              logBox.textContent = '日志读取失败。';
            });
          }
        } else {
          logBox.hidden = true;
          logBtn.textContent = '日志';
        }
      });
      actions.appendChild(logBtn);

      if (job.canStop && job.jobId) {
        const stopBtn = document.createElement('button');
        stopBtn.type = 'button';
        stopBtn.className = 'danger-btn';
        stopBtn.textContent = '停止';
        stopBtn.addEventListener('click', function () {
          if (job.kind === 'experiment') cancelExperimentJob(job, stopBtn);
          else cancelTask(job.jobId, job.revision, stopBtn);
        });
        actions.appendChild(stopBtn);
      }
      li.appendChild(actions);
      inspectorJobList.appendChild(li);
    }
  }

  function renderInspector() {
    updateNodeHealthUI();
    renderInspectorExperiments();
    renderInspectorJobs();
  }

  // ---- 连接与认证 ----
  function setConn(text, on, recovering) {
    isConnected = Boolean(on);
    isRecovering = Boolean(recovering);
    connDetailText = text;
    connState.textContent = text;
    connState.className = 'state ' + (on ? 'on' : 'off');
    el('runtime-label').textContent = on ? '本地运行' : (recovering ? '重连中' : '等待连接');
    el('runtime-pill').classList.toggle('connected', on);
    el('runtime-pill').title = text;
    updateNodeHealthUI();
  }

  let noticePreviousFocus = null;
  function showNotice(title, body, actionText, action) {
    if (noticeOverlay.hidden) noticePreviousFocus = document.activeElement;
    noticeTitle.textContent = title;
    noticeBody.textContent = body;
    if (actionText) {
      noticeAction.textContent = actionText;
      noticeAction.hidden = false;
      noticeAction.onclick = function () {
        hideNotice();
        action();
      };
    } else {
      noticeAction.hidden = true;
    }
    noticeOverlay.hidden = false;
    el('notice-box').focus();
  }

  function hideNotice() {
    noticeOverlay.hidden = true;
    if (noticePreviousFocus && noticePreviousFocus.isConnected) noticePreviousFocus.focus();
  }
  el('notice-close').addEventListener('click', hideNotice);
  noticeOverlay.addEventListener('keydown', function (event) {
    if (event.key === 'Escape') { event.preventDefault(); hideNotice(); }
    if (event.key !== 'Tab') return;
    const buttons = Array.from(noticeOverlay.querySelectorAll('button')).filter(function (button) { return !button.hidden && !button.disabled; });
    const first = buttons[0], last = buttons[buttons.length - 1];
    if (!first) return;
    if (event.shiftKey && (document.activeElement === first || document.activeElement === el('notice-box'))) {
      event.preventDefault(); last.focus();
    } else if (!event.shiftKey && (document.activeElement === last || document.activeElement === el('notice-box'))) {
      event.preventDefault(); first.focus();
    }
  });

  function noteUiSeq(params) {
    if (!params) return;
    if (Number.isFinite(params.uiSeq) && params.uiSeq > uiSeq) uiSeq = params.uiSeq;
    if (Number.isFinite(params.seq) && params.seq > uiSeq) uiSeq = params.seq;
  }

  function attachChannelHandlers() {
    channel.onEvent('*', function (params) {
      noteUiSeq(params);
      updateNodeHealthUI();
    });
    channel.onEvent('item/started', function (params) { handleItemEvent('item/started', params); });
    channel.onEvent('item/delta', function (params) { handleItemEvent('item/delta', params); });
    channel.onEvent('item/completed', function (params) { handleItemEvent('item/completed', params); });
    channel.onEvent('turn/completed', function (params) {
      if (params.threadId !== currentThreadId) return;
      setTurnRunning(false, params.executionStatus || params.status || 'completed');
      refreshThreadList();
    });
    channel.onEvent('permission/request', function (params) {
      if (params.threadId && params.threadId !== currentThreadId) return;
      appendStreamApprovalCard(params, 'permission');
    });
    channel.onEvent('assistant/task/event', function (params) {
      noteEventSeq(params);
      if (params && params.jobId) {
        jobsState = core.reduceJobState(jobsState, { type: 'upsert', job: params.job || params });
        renderInspector();
      }
      scheduleTaskRefresh();
    });
    channel.onEvent('assistant/job/event', function (params) {
      noteEventSeq(params);
      jobsState = core.reduceJobState(jobsState, {
        type: params && params.jobId ? 'upsert' : 'snapshot',
        job: (params && params.job) || params,
        tasks: params && params.tasks,
      });
      renderInspector();
    });
    channel.onEvent('experiment/event', function (params) {
      noteEventSeq(params);
      const jobPayload = Object.assign({ kind: 'experiment' }, (params && params.job) || params || {});
      jobsState = core.reduceJobState(jobsState, {
        type: 'upsert',
        job: jobPayload,
      });
      if (jobPayload.jobId || jobPayload.job_id) {
        experimentJobs = core.reduceJobState(experimentJobs, {
          type: 'upsert',
          job: jobPayload,
        });
      } else if (params && Array.isArray(params.jobs)) {
        experimentJobs = core.reduceJobState(experimentJobs, {
          type: 'experiment_snapshot',
          jobs: params.jobs,
        });
      }
      renderInspector();
    });
    channel.onEvent('node/status', function (params) {
      noteEventSeq(params);
      if (params && Array.isArray(params.nodes)) {
        externalNodes = params.replace === true
          ? core.mergeNodeList([], params.nodes)
          : core.mergeNodeList(externalNodes, params.nodes);
      } else if (params) {
        externalNodes = core.mergeNodeList(externalNodes, params);
      }
      updateNodeHealthUI();
    });
    channel.onEvent('assistant/node/status', function (params) {
      noteEventSeq(params);
      if (params && Array.isArray(params.nodes)) {
        externalNodes = params.replace === true
          ? core.mergeNodeList([], params.nodes)
          : core.mergeNodeList(externalNodes, params.nodes);
      } else if (params) {
        externalNodes = core.mergeNodeList(externalNodes, params);
      }
      updateNodeHealthUI();
    });
    channel.onEvent('assistant/approval/request', function (params) {
      noteEventSeq(params);
      upsertPendingApproval(params);
      appendStreamApprovalCard(params, 'approval');
    });
    channel.onEvent('assistant/approval/resolved', function (params) {
      noteEventSeq(params);
      resolvePendingApproval(params);
      updateStreamApprovalResolved(params);
    });
    channel.onEvent('remote/ui_event', function (params) {
      noteUiSeq(params);
      applyRemoteStreamBatch(params);
    });
    channel.onEvent('remote/approval_requested', function (params) {
      noteUiSeq(params);
      if (params && params.nodeId && params.material) {
        upsertRemoteApproval({
          nodeId: params.nodeId,
          material: params.material,
          recordedAtMs: Date.now(),
          resolved: false,
        });
      }
    });
    channel.onEvent('remote/approval_resolved', function (params) {
      noteUiSeq(params);
      markRemoteApprovalResolved(params);
    });
    channel.onEvent('remote/result_ready', function (params) {
      noteUiSeq(params);
      handleRemoteResultReady(params);
    });
  }

  function connectChannel() {
    channel = new core.ProtocolChannel({
      port: Number(window.location.port) || 80,
      path: takeoverArmed ? '/ws?takeover=1' : '/ws',
      onDisconnect: function () {
        stopRemotePollers();
        setConn('已断线(任务仍在跑,重连后补账)', false, true);
        setTurnRunning(false, '');
        scheduleReconnect();
      },
      onOccupied: function () {
        if (!occupiedAutoRetried) {
          occupiedAutoRetried = true;
          setTimeout(function () { connectChannel(); }, 400);
          return;
        }
        showNotice('已有页面持有控制连接',
          '这个助理已有一页连着。接管会替换那页的控制连接,不影响在跑的任务。',
          '接管', function () {
            takeoverArmed = true;
            if (channel) channel.close();
            connectChannel();
          });
      },
    });
    attachChannelHandlers();
    channel.connect().then(function (init) {
      const compat = core.checkProtocolCompat(init);
      if (!compat.ok) {
        showNotice('协议不匹配', compat.reason);
        return;
      }
      serverCapabilities = (init && init.capabilities) || {};
      takeoverArmed = false;
      occupiedAutoRetried = false;
      setConn('已连接', true, false);
      channel.request('assistant/status', {}).then(function (reply) {
        const status = reply.result || {};
        lastEventBootId = status.bootId || lastEventBootId;
        if (Array.isArray(status.nodes)) externalNodes = core.mergeNodeList(externalNodes, status.nodes);
        if (Number.isFinite(status.uiSeq)) uiSeq = Math.max(uiSeq, status.uiSeq);
        assistantMeta.textContent = status.cwd || ('工作空间 · ' + (status.profile || 'default'));
        assistantMeta.title = assistantMeta.textContent;
        const info = el('assistant-info');
        info.textContent = '';
        const automation = status.automation || {};
        const automationLine = automation.available
          ? '可用(单次/周期任务/审批/结果)'
          : ('不可用:' + (automation.reason || '未知原因'));
        const rows = [
          ['工作目录', status.cwd || ''],
          ['bootId', status.bootId || ''],
          ['断线合同', 'detached(关页不停任务)'],
          ['任务面', automationLine],
        ];
        for (const pair of rows) {
          const dt = document.createElement('dt'); dt.textContent = pair[0];
          const dd = document.createElement('dd'); dd.textContent = pair[1];
          info.appendChild(dt); info.appendChild(dd);
        }
        taskSnapshot.automationAvailable = automation.available !== false;
        taskFaceHint.hidden = automation.available !== false;
        if (!taskSnapshot.automationAvailable) {
          taskFaceHint.textContent = '任务面不可用:' + (automation.reason || '未知原因') + '。聊天不受影响。';
          taskForm.querySelector('button[type=submit]').disabled = true;
        }
        updateNodeHealthUI();
        catchUpMissedEvents(status.bootId || '');
      }).catch(function () { /* 状态失败不掀 */ });
      refreshThreadList().then(function () {
        const last = sessionStorage.getItem('assistant.lastThread');
        const known = knownThreads.some(function (t) { return t.threadId === last; });
        if (last && known) openThread(last);
      });
      refreshConfigStatus();
      refreshTasks();
      refreshApprovals();
      refreshNodes();
      refreshExperiments();
      if (hasCapabilityMethod('remote/approval/list')) {
        pollRemoteApprovalsOnce('');
      }
    }).catch(function (error) {
      setConn('连不上', false, false);
      showNotice('连接失败',
        String(error.message || error) + '。若会话已过期,从 lubancode assistant 打印的新地址进入。');
    });
  }

  let reconnectTimer = null;
  function scheduleReconnect() {
    if (reconnectTimer) return;
    reconnectTimer = setTimeout(function () {
      reconnectTimer = null;
      connectChannel();
    }, 2000);
  }

  // ---- 模型配置 ----
  const uaPresetSelect = el('config-ua-preset');
  const uaInput = el('config-user-agent');
  let uaPresetsLoaded = false;

  function syncUaSelectFromInput() {
    if (!uaPresetSelect || !uaInput) return;
    const current = uaInput.value.trim();
    if (!current) {
      uaPresetSelect.value = '';
      return;
    }
    for (let i = 0; i < uaPresetSelect.options.length; ++i) {
      const opt = uaPresetSelect.options[i];
      if (opt.value && opt.value !== '__custom__' && opt.value === current) {
        uaPresetSelect.value = opt.value;
        return;
      }
    }
    uaPresetSelect.value = '__custom__';
  }

  if (uaPresetSelect && uaInput) {
    uaPresetSelect.addEventListener('change', function () {
      if (uaPresetSelect.value === '') {
        uaInput.value = '';
      } else if (uaPresetSelect.value === '__custom__') {
        uaInput.focus();
      } else {
        uaInput.value = uaPresetSelect.value;
      }
    });
    uaInput.addEventListener('input', syncUaSelectFromInput);
  }

  function populateUaPresets(presets) {
    if (!uaPresetSelect || uaPresetsLoaded || !Array.isArray(presets) || presets.length === 0) return;
    uaPresetsLoaded = true;
    uaPresetSelect.textContent = '';
    const defOpt = document.createElement('option');
    defOpt.value = '';
    defOpt.textContent = '默认（不覆盖）';
    uaPresetSelect.appendChild(defOpt);
    for (let i = 0; i < presets.length; ++i) {
      const p = presets[i];
      if (!p || !p.value) continue;
      const opt = document.createElement('option');
      opt.value = String(p.value);
      opt.textContent = String(p.name || p.id) + ' (' + String(p.value) + ')';
      uaPresetSelect.appendChild(opt);
    }
    const customOpt = document.createElement('option');
    customOpt.value = '__custom__';
    customOpt.textContent = '自定义字符串…';
    uaPresetSelect.appendChild(customOpt);
    syncUaSelectFromInput();
  }

  function refreshConfigStatus() {
    if (!channel) return;
    channel.request('config/status', {}).then(function (reply) {
      const status = reply.result || {};
      populateUaPresets(status.userAgentPresets);
      const where = status.apiKeySource === 'inline' ? '已存配置文件(不回显)'
        : (status.apiKeySource && status.apiKeySource.indexOf('env:') === 0
          ? ('环境变量 ' + status.apiKeySource.slice(4)) : '未配置');
      const uaSuffix = status.userAgent ? (' · UA:' + status.userAgent) : '';
      configStatusLine.textContent = status.configured
        ? ('已配置:' + (status.provider || '?') + ' · ' + (status.model || '?') +
          ' · ' + (status.baseUrl || '') + ' · 密钥:' + where + uaSuffix)
        : '还没配模型——填下面的表单,保存后即可聊天。';
      if (status.baseUrl && !el('config-base-url').value) el('config-base-url').value = status.baseUrl;
      if (status.model && !el('config-model').value) el('config-model').value = status.model;
      if (typeof status.userAgent === 'string' && uaInput && !uaInput.dataset.dirty) {
        uaInput.value = status.userAgent;
        syncUaSelectFromInput();
      }
    }).catch(function () { /* 状态失败不掀 */ });
  }

  if (uaInput) uaInput.addEventListener('change', function () { uaInput.dataset.dirty = '1'; });
  if (uaPresetSelect) uaPresetSelect.addEventListener('change', function () { if (uaInput) uaInput.dataset.dirty = '1'; });

  configForm.addEventListener('submit', function (event) {
    event.preventDefault();
    if (!channel) return;
    configSaveResult.textContent = '保存中…';
    channel.request('config/model/set', {
      wire: el('config-wire').value,
      baseUrl: el('config-base-url').value.trim(),
      apiKey: el('config-api-key').value,
      model: el('config-model').value.trim(),
      userAgent: uaInput ? uaInput.value.trim() : '',
    }).then(function (reply) {
      if (reply.error) {
        configSaveResult.textContent = '保存失败:' + (reply.error.message || '未知错误');
        return;
      }
      configSaveResult.textContent = '已保存(' + ((reply.result && reply.result.model) || '') + ')';
      el('config-api-key').value = '';
      if (uaInput) delete uaInput.dataset.dirty;
      refreshConfigStatus();
    }).catch(function (error) {
      configSaveResult.textContent = '保存出错:' + String(error.message || error);
    });
  });

  el('config-test-button').addEventListener('click', function () {
    if (!channel) return;
    configTestResult.textContent = '测试中…';
    channel.request('config/test', {}).then(function (reply) {
      const result = reply.result || {};
      configTestResult.textContent = (result.reachable ? '端点可达' : '连不上') +
        (result.detail ? ':' + result.detail : '');
    }).catch(function (error) {
      configTestResult.textContent = '测试出错:' + String(error.message || error);
    });
  });

  stopAssistantButton.addEventListener('click', function () {
    if (!channel) return;
    showNotice('停止助理?',
      '会停掉整个助理进程;在跑的任务按打断收口。只停当前任务用聊天页的"停止"。',
      '确认停止', function () {
        channel.request('shutdown', {}).then(function () {
          setConn('助理已停止', false, false);
        }).catch(function () { /* 进程退出会断线 */ });
      });
  });

  // ---- 聊天 ----
  let startingThread = null;
  function startNewThread() {
    if (!channel) return Promise.resolve(false);
    if (startingThread) return startingThread;
    selectView('chat');
    newThreadButton.disabled = true;
    const opId = newOperationId();
    startingThread = channel.request('thread/start', { clientOperationId: opId }).then(function (reply) {
      if (reply.error) {
        appendBubble('error', '开会话失败', reply.error.message || '');
        return false;
      }
      const result = reply.result || {};
      if (result.duplicate && result.threadId) {
        openThread(result.threadId);
        return true;
      }
      currentThreadId = result.threadId || '';
      sessionStorage.setItem('assistant.lastThread', currentThreadId);
      threadIdLabel.textContent = '新对话';
      threadIdLabel.title = '';
      resetTranscript();
      setTurnRunning(false, '');
      refreshThreadList();
      if (isNarrowViewport()) setSidebarCollapsed(true);
      sayInput.focus();
      return Boolean(currentThreadId);
    }).catch(function (error) {
      appendBubble('error', '开会话出错', String(error.message || error));
      return false;
    }).finally(function () {
      startingThread = null;
      newThreadButton.disabled = false;
    });
    return startingThread;
  }
  newThreadButton.addEventListener('click', function () { startNewThread(); });
  document.querySelectorAll('[data-prompt]').forEach(function (button) {
    button.addEventListener('click', function () {
      sayInput.value = button.dataset.prompt;
      sayInput.dispatchEvent(new Event('input'));
      sayInput.focus();
    });
  });

  let submitting = false;
  composer.addEventListener('submit', async function (event) {
    event.preventDefault();
    const text = sayInput.value.trim();
    if (!text || !channel || submitting || turnRunning) return;
    if (selectedNodeId !== 'local' && hasCapabilityMethod('remote/turn/start')) {
      const targetNodeId = selectedNodeId;
      const rs = getRemoteNodeSession(targetNodeId);
      const mode = effectiveRemoteResultSyncMode(targetNodeId);
      let req;
      try {
        req = core.buildRemoteTurnStartRequest({
          nodeId: targetNodeId,
          prompt: text,
          sessionId: rs && rs.sessionId ? rs.sessionId : '',
          projectId: rs && rs.projectId ? rs.projectId : '',
          projectPath: rs && rs.projectPath ? rs.projectPath : '',
          resultSyncMode: mode,
          commandId: newOperationId(),
          autoOpen: true,
        });
      } catch (err) {
        appendBubble('error', '远端发送失败', String((err && err.message) || err));
        return;
      }
      sayInput.value = '';
      sayInput.style.height = '';
      appendBubble('user', '你', text);
      setTurnRunning(true, '');
      channel.request('remote/turn/start', req).then(function (reply) {
        if (!reply || reply.error) {
          setTurnRunning(false, '');
          const errMsg = (reply && reply.error && (reply.error.message || (reply.error.data && reply.error.data.code))) || '未知错误';
          appendBubble('error', '远端发送失败', String(errMsg));
          return;
        }
        const result = reply.result || {};
        const effectiveNodeId = result.nodeId || targetNodeId;
        const sessionState = getRemoteNodeSession(effectiveNodeId);
        if (sessionState) {
          if (result.sessionId) sessionState.sessionId = String(result.sessionId);
          if (result.projectId) sessionState.projectId = String(result.projectId);
          if (result.projectPath) sessionState.projectPath = String(result.projectPath);
          if (result.turnId) sessionState.activeTurnId = String(result.turnId);
          if (result.resultSyncMode) {
            const nodeObj = findRemoteNode(effectiveNodeId);
            sessionState.resultSyncMode = (result.resultSyncMode === 'full' && nodeObj && nodeObj.allowFullToolResults === true)
              ? 'full' : 'preview';
          }
        }
        updateNodeHealthUI();
        startRemotePollers(effectiveNodeId);
      }).catch(function (error) {
        setTurnRunning(false, '');
        appendBubble('error', '远端发送出错', String((error && error.message) || error));
      });
      return;
    }
    submitting = true;
    if (!currentThreadId) {
      const created = await startNewThread();
      if (!created) { submitting = false; return; }
    }
    submitting = false;
    sayInput.value = '';
    sayInput.style.height = '';
    appendBubble('user', '你', text);
    const opId = newOperationId();
    setTurnRunning(true, '');
    channel.request('turn/start', {
      threadId: currentThreadId,
      text: text,
      clientOperationId: opId,
    }).then(function (reply) {
      if (reply.error) {
        setTurnRunning(false, '');
        appendBubble('error', '发送失败', reply.error.message || '');
      }
    }).catch(function (error) {
      setTurnRunning(false, '');
      appendBubble('error', '发送出错', String(error.message || error));
    });
  });

  interruptButton.addEventListener('click', function () {
    if (!channel) return;
    if (selectedNodeId !== 'local') {
      const rs = getRemoteNodeSession(selectedNodeId);
      if (rs && rs.sessionId && rs.activeTurnId && hasCapabilityMethod('remote/turn/interrupt')) {
        channel.request('remote/turn/interrupt', {
          nodeId: selectedNodeId,
          sessionId: rs.sessionId,
          turnId: rs.activeTurnId,
        }).catch(function () { /* 断线时按钮自然失效 */ });
        return;
      }
    }
    if (!currentThreadId) return;
    channel.request('turn/interrupt', { threadId: currentThreadId }).catch(function () { /* 断线时按钮自然失效 */ });
  });

  sayInput.addEventListener('keydown', function (event) {
    if (event.key === 'Enter' && !event.shiftKey && !event.isComposing) {
      event.preventDefault();
      composer.requestSubmit();
    }
  });
  sayInput.addEventListener('input', function () {
    sayInput.style.height = 'auto';
    sayInput.style.height = Math.min(sayInput.scrollHeight, 220) + 'px';
  });

  // ---- W2:任务 / 结果 / 审批 / 补账;W4:周期/暂停/恢复/run-now ----
  function newOperationId() {
    return (window.crypto && crypto.randomUUID) ? crypto.randomUUID() : String(Date.now());
  }

  const scheduleKind = el('task-schedule-kind');
  const scheduleOnce = el('task-schedule-once');
  const scheduleInterval = el('task-schedule-interval');
  const scheduleCron = el('task-schedule-cron');
  const scheduleMisfireWrap = el('task-schedule-misfire-wrap');
  const notifyWrap = el('task-notify-wrap');

  function applyScheduleKind() {
    const kind = scheduleKind.value;
    scheduleOnce.hidden = kind !== 'once';
    scheduleInterval.hidden = kind !== 'interval';
    scheduleCron.hidden = kind !== 'cron';
    scheduleMisfireWrap.hidden = kind === 'once';
    notifyWrap.hidden = kind === 'once';
  }
  scheduleKind.addEventListener('change', applyScheduleKind);
  applyScheduleKind();

  function noteEventSeq(params) {
    if (params && Number.isFinite(params.seq) && params.seq > lastEventSeq) {
      lastEventSeq = params.seq;
      lastEventBootId = lastEventBootId || '';
    }
    noteUiSeq(params);
  }

  function catchUpMissedEvents(currentBootId) {
    if (!channel) return;
    const bootId = lastEventBootId || currentBootId;
    channel.request('assistant/events/read', { bootId: bootId, lastSeq: lastEventSeq })
      .then(function (reply) {
        const result = reply.result;
        if (!result || reply.error) return;
        lastEventBootId = result.bootId || currentBootId;
        if (result.reset) {
          pendingApprovals = [];
          resolvedApprovals = [];
        }
        for (const entry of result.events || []) {
          applyAssistantEvent(entry.method, entry.params || {});
          if (entry.seq > lastEventSeq) lastEventSeq = entry.seq;
          if (entry.seq > uiSeq) uiSeq = entry.seq;
        }
        if (result.reset) {
          refreshTasks();
          refreshApprovals();
        }
        renderApprovals();
        updateNodeHealthUI();
      }).catch(function () { /* 补账失败不掀 */ });
  }

  function applyAssistantEvent(method, params) {
    if (method === 'assistant/task/event') {
      scheduleTaskRefresh();
    } else if (method === 'assistant/approval/request') {
      upsertPendingApproval(params);
    } else if (method === 'assistant/approval/resolved') {
      resolvePendingApproval(params);
    }
  }

  function scheduleTaskRefresh() {
    if (taskRefreshTimer) return;
    taskRefreshTimer = setTimeout(function () {
      taskRefreshTimer = null;
      refreshTasks();
    }, 400);
  }

  function refreshTasks() {
    if (!channel) return Promise.resolve();
    return channel.request('task/list', {}).then(function (reply) {
      if (reply.error) return;
      taskSnapshot.tasks = (reply.result && reply.result.tasks) || [];
      jobsState = core.reduceJobState(jobsState, { type: 'snapshot', tasks: taskSnapshot.tasks });
      renderTasks();
      renderResults();
      renderInspector();
    }).catch(function () { /* 列表失败不掀 */ });
  }

  function refreshApprovals() {
    if (!channel) return Promise.resolve();
    return channel.request('approval/list', {}).then(function (reply) {
      if (reply.error) return;
      pendingApprovals = (reply.result && reply.result.pending) || [];
      renderApprovals();
      updateNodeHealthUI();
    }).catch(function () { /* 失败不掀 */ });
  }

  const outcomeLabel = {
    succeeded: '成功', failed: '失败', needs_review: '待核对', cancelled: '已取消',
  };
  const stateLabel = { scheduled: '排队', claimed: '执行中', settled: '已结算' };
  const deliveryLabel = { delivered: '已投递', pending: '待投递', flagged: '投递异常' };
  const misfireLabel = { coalesce: '错过合并补一拍', skip: '错过跳过' };

  function chip(text, cls) {
    const span = document.createElement('span');
    span.className = 'state-chip' + (cls ? ' ' + cls : '');
    span.textContent = text;
    return span;
  }

  function scheduleLine(task) {
    const schedule = task.schedule || {};
    if (schedule.kind === 'interval') return '周期:每 ' + schedule.intervalSeconds + ' 秒';
    if (schedule.kind === 'cron') return 'cron: ' + (schedule.cronExpr || '?') + '(' + (schedule.timezone || 'UTC') + ')';
    return '单次';
  }

  function nextDueText(task) {
    const schedule = task.schedule || {};
    if (!Number.isFinite(schedule.nextDueMs)) return '';
    const due = Number(schedule.nextDueMs);
    const delta = due - Date.now();
    if (schedule.kind === 'once') {
      return delta <= 0 ? '已到期' : ('还差 ' + Math.round(delta / 1000) + ' 秒');
    }
    return delta <= 0 ? '即将执行' : ('下次 ' + Math.round(delta / 1000) + ' 秒后');
  }

  function renderTasks() {
    taskListEl.textContent = '';
    const tasks = taskSnapshot.tasks;
    taskEmptyHint.hidden = tasks.length > 0;
    for (const task of tasks) {
      const card = document.createElement('li');
      card.className = 'task-card';
      const head = document.createElement('div');
      head.className = 'head';
      const prompt = document.createElement('span');
      prompt.className = 'prompt';
      prompt.textContent = task.prompt || task.jobId;
      head.appendChild(prompt);
      const latest = task.latest || {};
      if (latest.state) {
        head.appendChild(chip(stateLabel[latest.state] || latest.state, latest.state === 'claimed' ? 'ok' : ''));
      }
      if (latest.outcome) {
        head.appendChild(chip(outcomeLabel[latest.outcome] || latest.outcome,
          latest.outcome === 'succeeded' ? 'ok' : (latest.outcome === 'needs_review' || latest.outcome === 'failed' ? 'warn' : '')));
      }
      if (task.state && task.state !== 'active') {
        head.appendChild(chip(task.state === 'cancelled' ? '任务已取消' : (task.state === 'paused' ? '已暂停' : task.state), 'warn'));
      }
      card.appendChild(head);

      const scheduleRow = document.createElement('div');
      scheduleRow.className = 'schedule-line';
      let line = scheduleLine(task);
      const nextText = nextDueText(task);
      if (nextText && task.state !== 'cancelled') line += ' · ' + nextText;
      const misfire = (task.schedule || {}).misfirePolicy;
      if ((task.schedule || {}).kind !== 'once' && misfire && misfireLabel[misfire]) {
        line += ' · ' + misfireLabel[misfire];
      }
      if ((task.schedule || {}).notifyOnChange) line += ' · 有变化才投递';
      scheduleRow.textContent = line;
      card.appendChild(scheduleRow);

      const ops = document.createElement('div');
      ops.className = 'ops';
      const detailButton = document.createElement('button');
      detailButton.type = 'button';
      detailButton.textContent = '详情/结果';
      const detailHost = document.createElement('div');
      detailHost.className = 'detail';
      detailHost.hidden = true;
      detailButton.addEventListener('click', function () {
        detailHost.hidden = !detailHost.hidden;
        if (!detailHost.hidden && detailHost.textContent === '') fillTaskDetail(task.jobId, detailHost);
      });
      ops.appendChild(detailButton);
      if (task.state === 'active') {
        const runNowButton = document.createElement('button');
        runNowButton.type = 'button';
        runNowButton.textContent = '立即执行';
        runNowButton.addEventListener('click', function () { runNowTask(task.jobId, runNowButton); });
        ops.appendChild(runNowButton);
        const pauseButton = document.createElement('button');
        pauseButton.type = 'button';
        pauseButton.textContent = '暂停';
        pauseButton.addEventListener('click', function () { stateTask('task/pause', task.jobId, task.revision, pauseButton); });
        ops.appendChild(pauseButton);
      }
      if (task.state === 'paused') {
        const resumeButton = document.createElement('button');
        resumeButton.type = 'button';
        resumeButton.textContent = '恢复';
        resumeButton.addEventListener('click', function () { stateTask('task/resume', task.jobId, task.revision, resumeButton); });
        ops.appendChild(resumeButton);
      }
      if (task.state === 'active' || task.state === 'paused') {
        const cancelButton = document.createElement('button');
        cancelButton.type = 'button';
        cancelButton.textContent = '取消任务';
        cancelButton.addEventListener('click', function () { cancelTask(task.jobId, task.revision, cancelButton); });
        ops.appendChild(cancelButton);
      }
      card.appendChild(ops);
      card.appendChild(detailHost);
      taskListEl.appendChild(card);
    }
  }

  function fillTaskDetail(jobId, host) {
    if (!channel) return;
    host.textContent = '读取中…';
    channel.request('task/read', { jobId: jobId }).then(function (reply) {
      host.textContent = '';
      if (reply.error) {
        host.textContent = '读取失败:' + (reply.error.message || '');
        return;
      }
      const job = (reply.result && reply.result.job) || {};
      if (job.schedule && job.schedule.kind && job.schedule.kind !== 'once') {
        const scheduleLineDiv = document.createElement('div');
        scheduleLineDiv.className = 'schedule-line';
        scheduleLineDiv.textContent = scheduleLine(Object.assign({}, job, { schedule: job.schedule })) +
          (job.schedule.misfirePolicy && misfireLabel[job.schedule.misfirePolicy]
            ? ' · ' + misfireLabel[job.schedule.misfirePolicy] : '');
        host.appendChild(scheduleLineDiv);
      }
      const occurrences = (reply.result && reply.result.occurrences) || [];
      if (occurrences.length === 0) {
        host.textContent = '还没有执行记录。';
        return;
      }
      for (const occurrence of occurrences) {
        const line = document.createElement('div');
        let text = (stateLabel[occurrence.state] || occurrence.state) +
          (occurrence.outcome ? ' · ' + (outcomeLabel[occurrence.outcome] || occurrence.outcome) : '') +
          (occurrence.detail ? ' · ' + occurrence.detail : '');
        if (occurrence.observed) {
          text += ' · 观察:' + (occurrence.observed.changed ? '有变化' : '无变化') +
            (occurrence.observed.delivered ? '(已投递)' : '(未投递)');
        }
        line.textContent = text;
        host.appendChild(line);
        const result = occurrence.result;
        if (result) {
          const delivery = document.createElement('div');
          delivery.textContent = '结果:' + (deliveryLabel[result.deliveryState] || result.deliveryState) +
            (result.publishedPath ? '(' + result.publishedPath + ')' : '');
          host.appendChild(delivery);
          if (result.replyText) {
            const body = document.createElement('div');
            body.textContent = result.replyText;
            host.appendChild(body);
          }
        }
      }
    }).catch(function (error) {
      host.textContent = '读取出错:' + String(error.message || error);
    });
  }

  function cancelTask(jobId, revision, button) {
    if (!channel) return;
    button.disabled = true;
    channel.request('task/cancel', {
      jobId: jobId, expectedRevision: revision, clientOperationId: newOperationId(),
    }).then(function (reply) {
      if (reply.error) {
        button.disabled = false;
        button.textContent = '取消失败';
        return;
      }
      refreshTasks();
    }).catch(function () { button.disabled = false; });
  }

  function runNowTask(jobId, button) {
    if (!channel) return;
    button.disabled = true;
    channel.request('task/run-now', {
      jobId: jobId, clientOperationId: newOperationId(),
    }).then(function (reply) {
      button.disabled = false;
      if (reply.error) {
        button.textContent = '触发失败:' + (reply.error.message || '');
        return;
      }
      button.textContent = '已触发';
      scheduleTaskRefresh();
    }).catch(function () { button.disabled = false; });
  }

  function stateTask(method, jobId, revision, button) {
    if (!channel) return;
    button.disabled = true;
    channel.request(method, {
      jobId: jobId, expectedRevision: revision, clientOperationId: newOperationId(),
    }).then(function (reply) {
      if (reply.error) {
        button.disabled = false;
        button.textContent = (method === 'task/pause' ? '暂停' : '恢复') + '失败(核对后重试)';
        return;
      }
      refreshTasks();
    }).catch(function () { button.disabled = false; });
  }

  function renderResults() {
    resultListEl.textContent = '';
    let shown = 0;
    for (const task of taskSnapshot.tasks) {
      const latest = task.latest;
      if (!latest || latest.state !== 'settled' || !latest.result) continue;
      ++shown;
      const card = document.createElement('li');
      card.className = 'result-card';
      const head = document.createElement('div');
      head.className = 'head';
      const prompt = document.createElement('span');
      prompt.className = 'prompt';
      prompt.textContent = task.prompt || task.jobId;
      head.appendChild(prompt);
      const result = latest.result || {};
      const state = result.deliveryState || '';
      head.appendChild(chip(outcomeLabel[latest.outcome] || latest.outcome || '',
        latest.outcome === 'succeeded' ? 'ok' : 'warn'));
      head.appendChild(chip(deliveryLabel[state] || state,
        state === 'delivered' ? 'ok' : (state === 'flagged' ? 'warn' : '')));
      card.appendChild(head);
      if (result.replyText) {
        const body = document.createElement('div');
        body.className = 'detail md-content';
        renderMarkdownInto(body, result.replyText);
        card.appendChild(body);
      }
      resultListEl.appendChild(card);
    }
    resultEmptyHint.hidden = shown > 0;
  }

  function upsertPendingApproval(params) {
    if (!params || !params.requestId) return;
    if (!pendingApprovals.some(function (item) { return item.requestId === params.requestId; })) {
      pendingApprovals.push(params);
    }
    renderApprovals();
    updateNodeHealthUI();
  }

  function resolvePendingApproval(params) {
    if (!params || !params.requestId) return;
    pendingApprovals = pendingApprovals.filter(function (item) { return item.requestId !== params.requestId; });
    resolvedApprovals.unshift(params);
    if (resolvedApprovals.length > 20) resolvedApprovals.length = 20;
    renderApprovals();
    updateNodeHealthUI();
    scheduleTaskRefresh();
  }

  function renderApprovals() {
    approvalListEl.textContent = '';
    const pending = pendingApprovals;
    const pendingRemote = remoteApprovals.filter(function (item) { return !item.resolved; });
    const resolvedRemote = remoteApprovals.filter(function (item) { return Boolean(item.resolved); });
    const totalPending = pending.length + pendingRemote.length;
    approvalEmptyHint.hidden = totalPending > 0;
    approvalBadge.hidden = totalPending === 0;
    approvalBadge.textContent = totalPending > 0 ? String(totalPending) : '';
    for (const item of pendingRemote) {
      approvalListEl.appendChild(buildRemoteApprovalCard(item, { asListItem: true }));
    }
    for (const item of pending) {
      approvalListEl.appendChild(buildApprovalCard(item, {
        actionable: true,
        asListItem: true,
        onDecision: function (requestId, decision, reason, clickedBtn, _card, controls) {
          respondApproval(requestId, decision, clickedBtn, reason, function (okResult) {
            if (!okResult) {
              if (controls.acceptBtn) {
                const expiredNow = controls.material && controls.material.isExpired(Date.now());
                controls.acceptBtn.disabled = Boolean(controls.cannotApprove || expiredNow);
                if (expiredNow) controls.acceptBtn.textContent = '已过期';
              }
              controls.declineBtn.disabled = false;
              controls.reasonInput.disabled = false;
            }
          }, controls.material);
        },
      }));
    }
    for (const item of resolvedRemote) {
      approvalListEl.appendChild(buildRemoteApprovalCard(item, { asListItem: true }));
    }
    for (const item of resolvedApprovals) {
      approvalListEl.appendChild(buildApprovalCard(item, { actionable: false, asListItem: true }));
    }
  }

  function respondApproval(requestId, decision, button, reason, callback, material) {
    if (!channel) return;
    if (button) button.disabled = true;
    const payload = { requestId: requestId, decision: decision };
    if (reason) payload.reason = reason;
    if (material && material.hasMaterial) {
      if (material.sessionId) payload.sessionId = material.sessionId;
      if (material.argumentsSha256) payload.argumentsSha256 = material.argumentsSha256;
      if (material.policyVersion) payload.policyVersion = material.policyVersion;
    }
    channel.request('approval/respond', payload)
      .then(function (reply) {
        if (reply.error || !reply.result || reply.result.resolved !== true) {
          if (button) {
            button.disabled = false;
            button.textContent = '答复迟到(已失效)';
          }
          refreshApprovals();
          if (callback) callback(false);
          return;
        }
        refreshApprovals();
        if (callback) callback(true);
      }).catch(function () {
        if (button) button.disabled = false;
        if (callback) callback(false);
      });
  }

  taskForm.addEventListener('submit', function (event) {
    event.preventDefault();
    if (!channel) return;
    const prompt = taskPrompt.value.trim();
    if (!prompt) return;
    if (!taskSnapshot.automationAvailable) {
      taskCreateResult.textContent = '任务面不可用(见设置页运行信息)';
      return;
    }
    const kind = scheduleKind.value;
    const request = { prompt: prompt, clientOperationId: newOperationId() };
    if (kind === 'once') {
      const minutes = Number(el('task-due-in-minutes').value) || 0;
      if (minutes > 0) request.dueAtMs = Date.now() + minutes * 60 * 1000;
    } else if (kind === 'interval') {
      const seconds = Number(el('task-interval-seconds').value) || 0;
      if (seconds <= 0) {
        taskCreateResult.textContent = '间隔秒须是正整数(1 秒 ~ 10 年)';
        return;
      }
      request.intervalSeconds = seconds;
    } else if (kind === 'cron') {
      const cronExpr = el('task-cron-expr').value.trim();
      if (!cronExpr) {
        taskCreateResult.textContent = 'cron 表达式要有(五字段:分 时 日 月 周)';
        return;
      }
      request.cronExpr = cronExpr;
      const timezone = el('task-timezone').value.trim();
      if (timezone) request.timezone = timezone;
    }
    if (kind !== 'once') {
      request.misfirePolicy = el('task-misfire').value;
      if (el('task-notify-on-change').checked) request.notifyOnChange = true;
    }
    taskCreateResult.textContent = '提交中…';
    const opId = request.clientOperationId;
    channel.request('task/create', request).then(function (reply) {
      if (reply.error) {
        taskCreateResult.textContent = '创建失败:' + (reply.error.message || '');
        return;
      }
      const result = reply.result || {};
      taskCreateResult.textContent = result.duplicate ? '已受理(重复提交回原任务)'
        : (kind === 'once' ? '已受理,执行中' : '已受理,按计划调度');
      taskPrompt.value = '';
      refreshTasks();
    }).catch(function (error) {
      taskCreateResult.textContent = '提交出错(' + String(error.message || error) + ');重试会复用同一操作号,不会建两个任务';
      sessionStorage.setItem('assistant.retryTaskOp', opId);
      sessionStorage.setItem('assistant.retryTaskPrompt', prompt);
    });
  });

  el('task-refresh-button').addEventListener('click', function () { refreshTasks(); });
  el('result-refresh-button').addEventListener('click', function () { refreshTasks(); });

  // ---- W3:渠道面 ----
  const channelAccountList = el('channel-account-list');
  const channelEmptyHint = el('channel-empty-hint');
  const pairingList = el('pairing-list');
  const pairingEmptyHint = el('pairing-empty-hint');

  const fourStateLabel = {
    config_saved: '配置已存', online: '在线', paired: '身份已配对', model_ready: '模型配置齐全',
  };

  function renderFourState(account) {
    const four = account.fourState || {};
    const box = document.createElement('div');
    box.className = 'four-state';
    const steps = [
      ['config_saved', four.config_saved === true, null],
      ['online', four.online === true, null],
      ['paired', four.paired === true, four.paired === 'unreadable' ? '配对账读不懂' : null],
      ['model_ready', four.model_ready === true, null],
    ];
    for (const step of steps) {
      const row = document.createElement('span');
      const ok = step[1];
      row.className = 'state-chip ' + (ok ? 'ok' : 'warn');
      row.textContent = (ok ? '✓ ' : '✗ ') + (step[2] || fourStateLabel[step[0]] || step[0]);
      box.appendChild(row);
    }
    return box;
  }

  function buildPairingRow(entry, account) {
    const li = document.createElement('li');
    li.className = 'pairing-card';
    const head = document.createElement('div');
    head.className = 'head';
    const who = document.createElement('span');
    who.className = 'tool';
    who.textContent = entry.senderId || '?';
    head.appendChild(who);
    const left = Math.max(0, Math.round((Number(entry.expiresAtMs) - Date.now()) / 1000));
    head.appendChild(chip(left > 0 ? ('' + left + ' 秒内有效') : '已过期', left > 0 ? '' : 'warn'));
    head.appendChild(chip(account.channelId + '/' + account.accountId, ''));
    li.appendChild(head);
    const ops = document.createElement('div');
    ops.className = 'ops';
    const approve = document.createElement('button');
    approve.type = 'button';
    approve.textContent = '批准';
    approve.addEventListener('click', function () { respondPairing(account, entry, 'approve', approve); });
    const reject = document.createElement('button');
    reject.type = 'button';
    reject.textContent = '拒绝';
    reject.addEventListener('click', function () { respondPairing(account, entry, 'reject', reject); });
    ops.appendChild(approve);
    ops.appendChild(reject);
    li.appendChild(ops);
    return li;
  }

  function respondPairing(account, entry, action, button) {
    if (!channel) return;
    button.disabled = true;
    channel.request('channel/pairing/respond', {
      channelId: account.channelId,
      accountId: account.accountId,
      token: entry.senderId,
      action: action,
    }).then(function (reply) {
      if (reply.error) {
        button.disabled = false;
        button.textContent = action === 'approve' ? '批准失败' : '拒绝失败';
        button.title = reply.error.message || '';
        return;
      }
      refreshChannels();
    }).catch(function () { button.disabled = false; });
  }

  el('pairing-by-code-form').addEventListener('submit', function (event) {
    event.preventDefault();
    if (!channel) return;
    const form = event.target;
    const codeInput = form.querySelector('#pairing-code-input');
    const resultSpan = form.querySelector('#pairing-code-result');
    const channelSelect = form.querySelector('#pairing-code-channel');
    const code = (codeInput.value || '').trim();
    if (!code) return;
    const parts = (channelSelect.value || '').split('/');
    const buttons = form.querySelectorAll('button[type=submit]');
    for (const button of buttons) button.disabled = true;
    channel.request('channel/pairing/respond', {
      channelId: parts[0] || 'qqbot',
      accountId: parts[1] || 'main',
      token: code,
      action: 'approve',
    }).then(function (reply) {
      for (const button of buttons) button.disabled = false;
      if (reply.error) {
        resultSpan.textContent = '失败:' + (reply.error.message || '');
        return;
      }
      const result = reply.result || {};
      resultSpan.textContent = result.resolved
        ? ('已批准 ' + (result.senderId || '?') + '(提醒 TA 重发消息)')
        : ('没批上:' + (result.reason || '未知') + (result.detail ? '(' + result.detail + ')' : ''));
      codeInput.value = '';
      refreshChannels();
    }).catch(function (error) {
      for (const button of buttons) button.disabled = false;
      resultSpan.textContent = '出错:' + String(error.message || error);
    });
  });

  function refreshChannels() {
    if (!channel) return Promise.resolve();
    return channel.request('channel/list', {}).then(function (reply) {
      if (reply.error) {
        channelEmptyHint.textContent = '渠道状态读取失败:' + (reply.error.message || '');
        channelEmptyHint.hidden = false;
        return;
      }
      const result = reply.result || {};
      const accounts = result.accounts || [];
      channelAccountList.textContent = '';
      channelEmptyHint.hidden = accounts.length > 0;
      if (accounts.length === 0) {
        channelEmptyHint.textContent = result.channelsError
          ? ('渠道配置读不了:' + result.channelsError)
          : '还没有配置渠道账号。用 lubancode im / lubancode channel setup 配置后,这里展示在线与配对状态。';
      }
      const pairings = [];
      for (const account of accounts) {
        const card = document.createElement('li');
        card.className = 'task-card';
        const head = document.createElement('div');
        head.className = 'head';
        const name = document.createElement('span');
        name.className = 'prompt';
        name.textContent = account.channelId + ' / ' + account.accountId;
        head.appendChild(name);
        card.appendChild(head);
        card.appendChild(renderFourState(account));
        for (const line of account.fourStateLines || []) {
          const row = document.createElement('div');
          row.className = 'hint';
          row.textContent = line;
          card.appendChild(row);
        }
        channelAccountList.appendChild(card);
        for (const entry of account.pendingPairings || []) {
          pairings.push({ entry: entry, account: account });
        }
      }
      pairingList.textContent = '';
      pairingEmptyHint.hidden = pairings.length > 0;
      for (const item of pairings) pairingList.appendChild(buildPairingRow(item.entry, item.account));
      const codeChannel = el('pairing-code-channel');
      codeChannel.textContent = '';
      for (const account of accounts) {
        const option = document.createElement('option');
        option.value = account.channelId + '/' + account.accountId;
        option.textContent = account.channelId + '/' + account.accountId;
        codeChannel.appendChild(option);
      }
    }).catch(function () { /* 列表失败不掀设置页 */ });
  }

  el('channel-refresh-button').addEventListener('click', function () { refreshChannels(); });

  // ---- W4:系统托管只读投影 ----
  function refreshServiceStatus() {
    if (!channel) return;
    const line = el('service-status-line');
    channel.request('gateway/service/status', {}).then(function (reply) {
      if (reply.error) {
        line.textContent = '读取失败:' + (reply.error.message || '');
        return;
      }
      const result = reply.result || {};
      const record = result.installRecord;
      if (result.installed && record) {
        line.textContent = '已安装:版本 ' + (record.lubancodeVersion || '?') +
          ',装于 ' + new Date(Number(record.installedAtMs) || 0).toLocaleString() +
          '(exe: ' + (record.exePath || '?') + ')';
      } else if (result.installRecordError) {
        line.textContent = '安装记录读不懂:' + result.installRecordError;
      } else {
        line.textContent = '未安装(要用开机自启/崩溃拉起,在命令行跑 lubancode gateway service install)';
      }
      const instance = result.gatewayInstance || {};
      const instanceText = instance.state === 'running'
        ? 'gateway 实例在跑(' + (instance.detail || '') + ')'
        : (instance.state === 'stale_lock' ? '锁是陈旧的(上次进程已退出)'
          : instance.state === 'lock_unreadable' ? '锁读不懂,人工核一下'
            : 'gateway 实例没在跑');
      line.textContent += '。' + instanceText + '。';
    }).catch(function () { line.textContent = '读取失败(服务已断线?)'; });
  }

  el('service-refresh-button').addEventListener('click', function () { refreshServiceStatus(); });

  // ---- 视图切换 ----
  const views = {
    chat: el('chat-view'),
    config: el('config-view'),
    tasks: el('tasks-view'),
    results: el('results-view'),
    approvals: el('approvals-view'),
  };
  function selectView(name) {
    for (const key of Object.keys(views)) views[key].hidden = key !== name;
    document.querySelectorAll('#topnav button[data-view]').forEach(function (button) {
      const active = button.dataset.view === name;
      button.classList.toggle('active', active);
      if (active) button.setAttribute('aria-current', 'page');
      else button.removeAttribute('aria-current');
    });
  }
  document.querySelectorAll('#topnav button[data-view]').forEach(function (button) {
    button.addEventListener('click', function () {
      const name = button.dataset.view;
      selectView(name);
      if (isNarrowViewport()) setSidebarCollapsed(true);
      if (name === 'config') {
        refreshConfigStatus();
        refreshChannels();
        refreshServiceStatus();
      }
      if (name === 'tasks' || name === 'results') refreshTasks();
      if (name === 'approvals') {
        refreshApprovals();
        if (hasCapabilityMethod('remote/approval/list')) {
          pollRemoteApprovalsOnce('');
        }
      }
    });
  });

  // ---- 启动:fragment 换 cookie → 连 WS ----
  window.addEventListener('DOMContentLoaded', function () {
    updateNodeHealthUI();
    const fragment = core.readBootstrapFragment();
    const boot = fragment
      ? core.exchangeBootstrap(fragment).then(function (result) {
        if (result.ok) {
          core.clearBootstrapFragment();
          return true;
        }
        showNotice('进入链接已失效', result.reason);
        return false;
      })
      : Promise.resolve(true);
    boot.then(function (authed) {
      if (!authed) return;
      connectChannel();
    });
  });
})();
