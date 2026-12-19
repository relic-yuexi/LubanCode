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
  const inspectorNodeList = el('inspector-node-list');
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
  let takeoverArmed = false;
  let occupiedAutoRetried = false;
  let currentThreadId = '';
  let turnRunning = false;
  let isConnected = false;
  let isRecovering = false;
  let answeredApprovals = new Set();

  // ---- 页面投影状态(真账在服务端;这里只是缓存) ----
  let taskSnapshot = { tasks: [], automationAvailable: true };
  let jobsState = [];
  let externalNodes = [];
  let pendingApprovals = [];
  let resolvedApprovals = [];
  let lastEventBootId = '';
  let lastEventSeq = 0;
  let uiSeq = 0;
  let taskRefreshTimer = null;
  let connDetailText = '等待连接';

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

    const record = {
      kind: 'tool',
      li: li,
      startedAtMs: startedAtMs,
      item: Object.assign({}, item || {}),
      rawText: meta.outputText || '',
      update: function () {
        const m = core.extractToolMeta(Object.assign({}, record.item, {
          text: record.rawText || record.item.text,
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
        if (m.outputText) {
          bodyContainer.appendChild(buildOutputSection(m.isError ? '错误输出' : '输出', m.outputText));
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
    const cardModel = core.normalizeApprovalCard(rawParams);
    const card = document.createElement(opts.asListItem ? 'li' : 'div');
    card.className = 'approval-card risk-' + cardModel.risk + (actionable ? '' : ' resolved');
    card.dataset.requestId = cardModel.requestId;

    const head = document.createElement('div');
    head.className = 'approval-card-head';
    const tool = document.createElement('span');
    tool.className = 'approval-tool';
    tool.textContent = cardModel.toolName;
    head.appendChild(tool);

    const riskBadge = document.createElement('span');
    riskBadge.className = 'risk-badge ' + cardModel.risk;
    riskBadge.textContent = cardModel.riskLabel;
    head.appendChild(riskBadge);

    if (cardModel.localFallback) {
      const fb = document.createElement('span');
      fb.className = 'fallback-badge';
      fb.textContent = '需本地回退';
      head.appendChild(fb);
    }

    if (!actionable) {
      const outcomeEl = document.createElement('span');
      const isTimeout = cardModel.outcome === 'timeout_declined';
      outcomeEl.className = 'approval-outcome ' + (cardModel.outcome === 'accepted' ? 'accepted' : (isTimeout ? 'timeout' : 'declined'));
      outcomeEl.textContent = formatApprovalOutcomeText(cardModel.outcome);
      head.appendChild(outcomeEl);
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
    if (cardModel.argDigest) {
      const digestWrap = document.createElement('span');
      digestWrap.textContent = '摘要 ';
      const digestCode = document.createElement('code');
      digestCode.textContent = cardModel.argDigest;
      digestWrap.appendChild(digestCode);
      metaRow.appendChild(digestWrap);
    }
    if (cardModel.expiresAtMs > 0 && actionable) {
      const exp = document.createElement('span');
      exp.className = 'approval-expiry';
      exp.dataset.expiresAtMs = String(cardModel.expiresAtMs);
      const secLeft = Math.max(0, Math.ceil((cardModel.expiresAtMs - Date.now()) / 1000));
      exp.textContent = secLeft > 0 ? ('剩余 ' + secLeft + ' 秒') : '即将超时';
      if (secLeft <= 10) exp.classList.add('urgent');
      metaRow.appendChild(exp);
    }
    if (cardModel.jobId) {
      const job = document.createElement('span');
      job.textContent = '任务 ' + cardModel.jobId.slice(0, 20) +
        (cardModel.occurrenceId ? ' · ' + cardModel.occurrenceId.slice(0, 14) : '');
      metaRow.appendChild(job);
    }
    if (metaRow.childNodes.length > 0) card.appendChild(metaRow);

    if (cardModel.inputPreview) {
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
      reasonInput.placeholder = '可选：填写批准或拒绝原因…';
      reasonInput.setAttribute('aria-label', '审批原因（可选）');
      card.appendChild(reasonInput);

      const ops = document.createElement('div');
      ops.className = 'approval-actions';
      const acceptBtn = document.createElement('button');
      acceptBtn.type = 'button';
      acceptBtn.className = 'primary';
      acceptBtn.textContent = '批准';
      const declineBtn = document.createElement('button');
      declineBtn.type = 'button';
      declineBtn.className = 'danger-btn';
      declineBtn.textContent = '拒绝';

      const submitDecision = function (decision, clickedBtn) {
        const reason = reasonInput.value.trim();
        acceptBtn.disabled = true;
        declineBtn.disabled = true;
        reasonInput.disabled = true;
        if (opts.onDecision) {
          opts.onDecision(cardModel.requestId, decision, reason, clickedBtn, card, {
            acceptBtn: acceptBtn,
            declineBtn: declineBtn,
            reasonInput: reasonInput,
          });
        }
      };
      acceptBtn.addEventListener('click', function () { submitDecision('accept', acceptBtn); });
      declineBtn.addEventListener('click', function () { submitDecision('decline', declineBtn); });
      ops.appendChild(acceptBtn);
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
              controls.acceptBtn.disabled = false;
              controls.declineBtn.disabled = false;
              controls.reasonInput.disabled = false;
            }
          });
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

  // 每秒刷新仍在等待审批的倒计时标签
  setInterval(function () {
    const nodes = document.querySelectorAll('.approval-expiry[data-expires-at-ms]');
    if (!nodes.length) return;
    const now = Date.now();
    nodes.forEach(function (node) {
      const exp = Number(node.dataset.expiresAtMs);
      if (!Number.isFinite(exp) || exp <= 0) return;
      const left = Math.max(0, Math.ceil((exp - now) / 1000));
      node.textContent = left > 0 ? ('剩余 ' + left + ' 秒') : '即将超时';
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
          tool: block.name || 'tool',
          input: block.input || {},
          status: 'done',
        });
        if (block.id) historyToolCards.set(block.id, rec);
      } else if (block.type === 'tool_result') {
        const paired = block.tool_use_id ? historyToolCards.get(block.tool_use_id) : null;
        if (paired) {
          paired.item = Object.assign({}, paired.item, {
            result: block.content,
            isError: Boolean(block.isError),
            status: block.isError ? 'failed' : 'done',
          });
          paired.update();
        } else {
          appendToolCard({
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

  // ---- 节点健康与检查器 ----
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
      nodeHealthPill.title = '节点状态: ' + health.state + ' (' + health.label + ') · uiSeq ' + health.uiSeq;
    }
    if (nodeHealthLabel) nodeHealthLabel.textContent = health.state;
    if (uiSeqBadge) uiSeqBadge.textContent = 'seq ' + health.uiSeq;

    if (inspectorNodeBadge) inspectorNodeBadge.className = 'health-pill ' + health.tone;
    if (inspectorNodeState) inspectorNodeState.textContent = health.state + ' · ' + health.label;
    if (inspectorUiSeq) inspectorUiSeq.textContent = String(health.uiSeq);
    if (inspectorConnDetail) inspectorConnDetail.textContent = connDetailText;
    if (inspectorBootId) inspectorBootId.textContent = health.bootId ? health.bootId.slice(0, 16) : '-';

    if (inspectorBadge) {
      const needsAttention = pendingApprovals.length > 0 || activeJobs > 0 || health.state === 'Degraded';
      inspectorBadge.hidden = !needsAttention;
    }

    if (inspectorNodeList) {
      inspectorNodeList.textContent = '';
      for (const node of health.nodes) {
        const li = document.createElement('li');
        li.className = 'inspector-node-item';
        const head = document.createElement('div');
        head.className = 'inspector-job-head';
        const name = document.createElement('span');
        name.className = 'inspector-job-title';
        name.textContent = node.label;
        const badge = document.createElement('span');
        badge.className = 'health-pill ' + node.tone;
        badge.textContent = node.state;
        head.appendChild(name);
        head.appendChild(badge);
        li.appendChild(head);
        if (node.detail) {
          const d = document.createElement('div');
          d.className = 'hint';
          d.textContent = node.detail;
          li.appendChild(d);
        }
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
          if (!logBox.textContent && channel && job.jobId) {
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
          cancelTask(job.jobId, job.revision, stopBtn);
        });
        actions.appendChild(stopBtn);
      }
      li.appendChild(actions);
      inspectorJobList.appendChild(li);
    }
  }

  function renderInspector() {
    updateNodeHealthUI();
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
      jobsState = core.reduceJobState(jobsState, {
        type: 'upsert',
        job: Object.assign({ kind: 'experiment' }, (params && params.job) || params || {}),
      });
      renderInspector();
    });
    channel.onEvent('node/status', function (params) {
      noteEventSeq(params);
      if (params && Array.isArray(params.nodes)) {
        externalNodes = params.nodes.slice();
      } else if (params && (params.nodeId || params.id)) {
        const nid = String(params.nodeId || params.id);
        const idx = externalNodes.findIndex(function (n) { return String(n.nodeId || n.id) === nid; });
        if (idx >= 0) externalNodes[idx] = Object.assign({}, externalNodes[idx], params);
        else externalNodes.push(params);
      }
      updateNodeHealthUI();
    });
    channel.onEvent('assistant/node/status', function (params) {
      noteEventSeq(params);
      if (params && Array.isArray(params.nodes)) {
        externalNodes = params.nodes.slice();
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
  }

  function connectChannel() {
    channel = new core.ProtocolChannel({
      port: Number(window.location.port) || 80,
      path: takeoverArmed ? '/ws?takeover=1' : '/ws',
      onDisconnect: function () {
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
      takeoverArmed = false;
      occupiedAutoRetried = false;
      setConn('已连接', true, false);
      channel.request('assistant/status', {}).then(function (reply) {
        const status = reply.result || {};
        lastEventBootId = status.bootId || lastEventBootId;
        if (Array.isArray(status.nodes)) externalNodes = status.nodes.slice();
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
    if (!channel || !currentThreadId) return;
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
    approvalEmptyHint.hidden = pending.length > 0;
    approvalBadge.hidden = pending.length === 0;
    approvalBadge.textContent = pending.length > 0 ? String(pending.length) : '';
    for (const item of pending) {
      approvalListEl.appendChild(buildApprovalCard(item, {
        actionable: true,
        asListItem: true,
        onDecision: function (requestId, decision, reason, clickedBtn, _card, controls) {
          respondApproval(requestId, decision, clickedBtn, reason, function (okResult) {
            if (!okResult) {
              controls.acceptBtn.disabled = false;
              controls.declineBtn.disabled = false;
              controls.reasonInput.disabled = false;
            }
          });
        },
      }));
    }
    for (const item of resolvedApprovals) {
      approvalListEl.appendChild(buildApprovalCard(item, { actionable: false, asListItem: true }));
    }
  }

  function respondApproval(requestId, decision, button, reason, callback) {
    if (!channel) return;
    if (button) button.disabled = true;
    const payload = { requestId: requestId, decision: decision };
    if (reason) payload.reason = reason;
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
      if (name === 'approvals') refreshApprovals();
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
