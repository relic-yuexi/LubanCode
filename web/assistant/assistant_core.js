// LubanCode 助理主界面——内核(W1/W4 + 富交互纯函数)。
//
// 纯逻辑,零 DOM:协议通道(WebSocket 上的 AppServer 1.3 协议)+ 事件账
// reducer + bootstrap 交换 + 安全 Markdown 渲染 + 审批/节点/任务状态投影。
// 页面(assistant_app.js)与 Node e2e(run_e2e.js)吃同一份内核——页上怎么走
// 协议与渲染,e2e 就怎么验,不许测试另开一条路。
//
// 复用参考前端(examples/web-console)的协议客户端与事件账经验,按
// 助理模式裁剪:
//   - 认证不是首帧 token 门,是本地会话 cookie(bootstrap 交换发放,
//     HttpOnly,JS 读不到——所以交换走 fetch,不走 WS);
//   - 断线合同是 detached:WS 断了只影响订阅,重连后凭领域快照
//     (thread/list、thread/read、operation/read)补账,不把页面当账本;
//   - 占用/接管:第二条控制连接收到 assistant/connection/occupied 通报,
//     用户显式接管时带 ?takeover=1 重连。
'use strict';

(function (root) {
  // 协议兼容声明(壳不捆绑内核,版本对齐靠声明+连上核对):本前端按
  // 助理模式(capabilities.mode === 'assistant')与 1.x 协议面验过。
  const PROTOCOL_COMPAT = { min: '1.3', max: '1.3' };

  function compareVersions(a, b) {
    const pa = String(a || '').split('.');
    const pb = String(b || '').split('.');
    for (let i = 0; i < 2; ++i) {
      const na = parseInt(pa[i], 10) || 0;
      const nb = parseInt(pb[i], 10) || 0;
      if (na !== nb) return na < nb ? -1 : 1;
    }
    return 0;
  }

  function checkProtocolCompat(initializeResult) {
    const version = initializeResult && initializeResult.protocolVersion;
    const caps = (initializeResult && initializeResult.capabilities) || {};
    if (!version) {
      return { ok: false, reason: '内核没报协议版本' };
    }
    if (compareVersions(version, PROTOCOL_COMPAT.min) < 0 ||
        compareVersions(version, PROTOCOL_COMPAT.max) > 0) {
      return { ok: false, reason: '内核协议 ' + version + ',本前端声明兼容 ' +
        PROTOCOL_COMPAT.min + ' ~ ' + PROTOCOL_COMPAT.max };
    }
    if (caps.mode !== 'assistant' || caps.workLifetime !== 'detached') {
      return { ok: false, reason: '对端不是助理模式服务(capabilities.mode != assistant)' };
    }
    return { ok: true };
  }

  // -------------------------------------------------------------------------
  // bootstrap 交换:URL fragment 里的一次性凭据(#b=...)换会话 cookie。
  // fragment 本就不发往服务端;交换成功立即清 fragment(history.replaceState,
  // 不留历史记录)。同源 fetch 自带/续 cookie;HttpOnly 由服务端 Set-Cookie。
  // 返回 {ok, reason?};浏览器拒 cookie 时如实报,不降级免认证。
  // -------------------------------------------------------------------------
  function exchangeBootstrap(secret) {
    return fetch('/auth/exchange', {
      method: 'POST',
      credentials: 'same-origin',
      headers: { 'Content-Type': 'text/plain; charset=utf-8' },
      body: secret,
    }).then(function (reply) {
      if (reply.status === 204 || reply.status === 200) {
        return { ok: true };
      }
      return { ok: false, reason: reply.status === 403 ? '凭据无效或已用过(重启 lubancode assistant 拿新地址)' : ('交换失败 HTTP ' + reply.status) };
    }).catch(function (error) {
      return { ok: false, reason: '交换请求发不出: ' + error };
    });
  }

  function readBootstrapFragment() {
    const hash = window.location.hash || '';
    const hit = /^#b=([0-9a-f]{16,256})$/.exec(hash);
    return hit ? hit[1] : '';
  }

  function clearBootstrapFragment() {
    if (window.location.hash && window.location.hash.indexOf('#b=') === 0) {
      history.replaceState(null, '', window.location.pathname);
    }
  }

  // -------------------------------------------------------------------------
  // 协议通道(cookie 已就绪后连 /ws;请求/事件与 web-console 同款)
  // -------------------------------------------------------------------------
  const DEFAULT_REQUEST_TIMEOUT_MS = 60000;

  function ProtocolChannel(options) {
    const opts = options || {};
    this.port = opts.port;
    this.host = opts.host || window.location.hostname || '127.0.0.1';
    this.path = opts.path || '/ws';
    this.socketFactory = opts.socketFactory || null; // e2e 注入;缺省用全局 WebSocket
    this.onDisconnect = opts.onDisconnect || null;
    this.onOccupied = opts.onOccupied || null;

    this.nextId = 1;
    this.pending = new Map();
    this.events = [];
    this.handlers = new Map();
    this.socket = null;
    this.closed = false;
    this.initializeResult = null;
    this.messagesReceived = 0;
  }

  ProtocolChannel.prototype.connect = function () {
    const self = this;
    const factory = this.socketFactory || (typeof WebSocket !== 'undefined' ? WebSocket : null);
    if (!factory) {
      return Promise.reject(new Error('没有可用的 WebSocket 实现'));
    }
    return new Promise(function (resolve, reject) {
      let settled = false;
      const url = 'ws://' + self.host + ':' + self.port + self.path;
      const socket = new factory(url);
      self.socket = socket;
      socket.onopen = function () {
        // 认证在升级前的 HTTP 层(cookie);这里直接握手。
        self.request('initialize', { clientName: 'assistant-web' }).then(function (reply) {
          if (settled) return;
          settled = true;
          self.initializeResult = reply.result || null;
          self.notify('initialized');
          resolve(self.initializeResult);
        }, function (error) {
          if (!settled) { settled = true; reject(error); }
        });
      };
      socket.onmessage = function (frame) {
        self.handleMessage(typeof frame.data === 'string' ? frame.data : String(frame.data));
      };
      socket.onclose = function () {
        if (!settled) {
          settled = true;
          reject(new Error('连接被服务端关了(没有会话权限或服务已收线)'));
        }
        self.teardown();
      };
      socket.onerror = function () {
        if (!settled) {
          settled = true;
          reject(new Error('WebSocket 连接失败'));
        }
      };
    });
  };

  ProtocolChannel.prototype.handleMessage = function (text) {
    ++this.messagesReceived;
    let message = null;
    try { message = JSON.parse(text); } catch (_) { return; }
    if (message && typeof message.method === 'string') {
      this.events.push(message);
      if (this.events.length > 4000) {
        this.events.splice(0, this.events.length - 4000);
      }
      if (message.method === 'assistant/connection/occupied' && this.onOccupied) {
        this.onOccupied(message.params || {});
      }
      const list = this.handlers.get(message.method);
      if (list) {
        for (const fn of list) {
          try { fn(message.params || {}, message); } catch (_) { /* 不掀通道 */ }
        }
      }
      const catchAll = this.handlers.get('*');
      if (catchAll) {
        for (const fn of catchAll) {
          try { fn(message.params || {}, message); } catch (_) { /* 同上 */ }
        }
      }
      return;
    }
    if (message && Number.isFinite(message.id)) {
      const entry = this.pending.get(message.id);
      if (entry) {
        this.pending.delete(message.id);
        clearTimeout(entry.timer);
        entry.resolve(message);
      }
    }
  };

  ProtocolChannel.prototype.request = function (method, params, timeoutMs) {
    const self = this;
    if (this.closed || !this.socket) {
      return Promise.reject(new Error('通道已关: ' + method));
    }
    const id = this.nextId++;
    return new Promise(function (resolve, reject) {
      const timer = setTimeout(function () {
        self.pending.delete(id);
        reject(new Error('请求超时: ' + method));
      }, timeoutMs || DEFAULT_REQUEST_TIMEOUT_MS);
      self.pending.set(id, { resolve: resolve, reject: reject, timer: timer });
      self.socket.send(JSON.stringify({ id: id, method: method, params: params || {} }));
    });
  };

  ProtocolChannel.prototype.notify = function (method, params) {
    if (this.closed || !this.socket) return;
    this.socket.send(JSON.stringify({ method: method, params: params || {} }));
  };

  // 服务端反向请求(permission/request / user/ask)的响应信封:id 恒 0,
  // 配对靠 requestId。
  ProtocolChannel.prototype.answerServerRequest = function (requestId, payload) {
    this.sendRaw(JSON.stringify({ id: 0, result: Object.assign({ requestId: requestId }, payload || {}) }));
  };

  ProtocolChannel.prototype.sendRaw = function (text) {
    if (!this.closed && this.socket) this.socket.send(text);
  };

  ProtocolChannel.prototype.onEvent = function (method, fn) {
    if (!this.handlers.has(method)) this.handlers.set(method, []);
    this.handlers.get(method).push(fn);
  };

  ProtocolChannel.prototype.close = function () {
    this.teardown();
    if (this.socket) {
      try { this.socket.close(); } catch (_) { /* 已断 */ }
    }
  };

  ProtocolChannel.prototype.teardown = function () {
    if (this.closed) return;
    this.closed = true;
    for (const entry of this.pending.values()) {
      clearTimeout(entry.timer);
      entry.reject(new Error('连接收线'));
    }
    this.pending.clear();
    if (this.onDisconnect) this.onDisconnect();
  };

  // -------------------------------------------------------------------------
  // 安全转义与零 XSS Markdown 解析/渲染(纯函数,零外部依赖)
  //
  // 原则:所有文本在生成 HTML 前必须先经过 escapeHtml;页面 DOM 渲染可直接
  // 消费 parseMarkdownBlocks / parseInlineTokens 构建 createElement + textContent
  // 节点(连 innerHTML 都不碰),同时提供 renderSafeMarkdownHtml 给纯文本快照与
  // 单测核验转义安全性。
  // -------------------------------------------------------------------------
  function escapeHtml(text) {
    return String(text == null ? '' : text)
      .replace(/&/g, '&amp;')
      .replace(/</g, '&lt;')
      .replace(/>/g, '&gt;')
      .replace(/"/g, '&quot;')
      .replace(/'/g, '&#39;');
  }

  function sanitizeLanguageTag(lang) {
    const cleaned = String(lang || '').trim().toLowerCase().replace(/[^a-z0-9_+#.-]/g, '');
    return cleaned.slice(0, 32);
  }

  function sanitizeUrl(rawUrl) {
    const trimmed = String(rawUrl || '').trim();
    if (!trimmed) return '';
    // 允许站内相对路径与锚点
    if (trimmed.charAt(0) === '#' || (trimmed.charAt(0) === '/' && trimmed.charAt(1) !== '/')) {
      return trimmed;
    }
    // 禁止 control chars / javascript: / data: / vbscript: 等危险协议
    const compact = trimmed.replace(/[\u0000-\u0020]+/g, '').toLowerCase();
    if (compact.indexOf('http:') === 0 || compact.indexOf('https:') === 0) {
      return trimmed;
    }
    return '';
  }

  // 解析行内 Markdown token:
  //   code, bold_italic, bold, italic, strike, link, text
  function parseInlineTokens(source) {
    const text = String(source == null ? '' : source);
    const tokens = [];
    let cursor = 0;

    function pushText(chunk) {
      if (!chunk) return;
      if (tokens.length > 0 && tokens[tokens.length - 1].type === 'text') {
        tokens[tokens.length - 1].text += chunk;
      } else {
        tokens.push({ type: 'text', text: chunk });
      }
    }

    while (cursor < text.length) {
      const rest = text.slice(cursor);

      // 行内代码: `...` 或 ``...``
      if (rest.charAt(0) === '`') {
        let tickCount = 1;
        while (tickCount < rest.length && rest.charAt(tickCount) === '`') ++tickCount;
        const fence = rest.slice(0, tickCount);
        const closeIndex = rest.indexOf(fence, tickCount);
        if (closeIndex !== -1) {
          const inner = rest.slice(tickCount, closeIndex);
          tokens.push({ type: 'code', text: inner });
          cursor += closeIndex + tickCount;
          continue;
        }
        pushText(fence);
        cursor += tickCount;
        continue;
      }

      // 链接: [label](url)
      if (rest.charAt(0) === '[') {
        const linkMatch = /^\[([^\]\n]+)\]\(([^)\s]+)\)/.exec(rest);
        if (linkMatch) {
          const safeHref = sanitizeUrl(linkMatch[2]);
          if (safeHref) {
            tokens.push({ type: 'link', text: linkMatch[1], href: safeHref });
          } else {
            pushText(linkMatch[1]);
          }
          cursor += linkMatch[0].length;
          continue;
        }
      }

      // 粗斜体: ***...***
      if (rest.slice(0, 3) === '***') {
        const m = /^\*\*\*([^\n*](?:[\s\S]*?[^\n*])?)\*\*\*/.exec(rest);
        if (m) {
          tokens.push({ type: 'bold_italic', text: m[1] });
          cursor += m[0].length;
          continue;
        }
      }

      // 粗体: **...** 或 __...__
      if (rest.slice(0, 2) === '**' || rest.slice(0, 2) === '__') {
        const marker = rest.slice(0, 2);
        const closeIndex = rest.indexOf(marker, 2);
        if (closeIndex > 2) {
          const inner = rest.slice(2, closeIndex);
          if (inner.indexOf('\n') === -1) {
            tokens.push({ type: 'bold', text: inner });
            cursor += closeIndex + 2;
            continue;
          }
        }
      }

      // 删除线: ~~...~~
      if (rest.slice(0, 2) === '~~') {
        const closeIndex = rest.indexOf('~~', 2);
        if (closeIndex > 2) {
          const inner = rest.slice(2, closeIndex);
          if (inner.indexOf('\n') === -1) {
            tokens.push({ type: 'strike', text: inner });
            cursor += closeIndex + 2;
            continue;
          }
        }
      }

      // 斜体: *...* 或 _..._(避免破坏 foo_bar_baz)
      const ch = rest.charAt(0);
      if (ch === '*' || ch === '_') {
        const prev = cursor > 0 ? text.charAt(cursor - 1) : '';
        const isWordPrev = ch === '_' && /[a-zA-Z0-9]/.test(prev);
        if (!isWordPrev && rest.length > 2 && rest.charAt(1) !== ' ' && rest.charAt(1) !== ch) {
          const closeIndex = rest.indexOf(ch, 1);
          if (closeIndex > 1) {
            const inner = rest.slice(1, closeIndex);
            const nextChar = rest.charAt(closeIndex + 1) || '';
            const isWordNext = ch === '_' && /[a-zA-Z0-9]/.test(nextChar);
            if (!isWordNext && inner.indexOf('\n') === -1 && inner.charAt(inner.length - 1) !== ' ') {
              tokens.push({ type: 'italic', text: inner });
              cursor += closeIndex + 1;
              continue;
            }
          }
        }
      }

      pushText(ch);
      cursor += 1;
    }

    return tokens;
  }

  // 解析块级 Markdown:
  //   code_block, heading, hr, blockquote, list, paragraph
  // 对流式输出未闭合的 ``` 代码块也能安全收口为 open: true 的 code_block。
  function parseMarkdownBlocks(source) {
    const normalized = String(source == null ? '' : source).replace(/\r\n/g, '\n').replace(/\r/g, '\n');
    if (!normalized) return [];

    const lines = normalized.split('\n');
    const blocks = [];
    let i = 0;

    function isBlockBoundary(line) {
      return /^(`{3,}|~{3,})/.test(line) ||
        /^(#{1,6})\s+/.test(line) ||
        /^\s{0,3}(?:-{3,}|\*{3,}|_{3,})\s*$/.test(line) ||
        /^\s*>\s?/.test(line) ||
        /^\s*[-*+]\s+/.test(line) ||
        /^\s*\d+[.)]\s+/.test(line);
    }

    while (i < lines.length) {
      const line = lines[i];

      // 跳过纯空行
      if (/^\s*$/.test(line)) {
        ++i;
        continue;
      }

      // 围栏代码块: ```lang 或 ~~~lang
      const fenceMatch = /^(`{3,}|~{3,})([^\n]*)$/.exec(line);
      if (fenceMatch) {
        const fenceChar = fenceMatch[1].charAt(0);
        const fenceLen = fenceMatch[1].length;
        const lang = sanitizeLanguageTag(fenceMatch[2].trim().split(/\s+/)[0] || '');
        const codeLines = [];
        let closed = false;
        ++i;
        while (i < lines.length) {
          const cur = lines[i];
          const closeRe = new RegExp('^' + (fenceChar === '`' ? '`' : '~') + '{' + fenceLen + ',}\\s*$');
          if (closeRe.test(cur)) {
            closed = true;
            ++i;
            break;
          }
          codeLines.push(cur);
          ++i;
        }
        blocks.push({
          type: 'code_block',
          lang: lang,
          code: codeLines.join('\n'),
          closed: closed,
        });
        continue;
      }

      // 标题: # ~ ######
      const headingMatch = /^(#{1,6})\s+(.*)$/.exec(line);
      if (headingMatch) {
        blocks.push({
          type: 'heading',
          level: headingMatch[1].length,
          text: headingMatch[2].trim(),
        });
        ++i;
        continue;
      }

      // 分隔线
      if (/^\s{0,3}(?:-{3,}|\*{3,}|_{3,})\s*$/.test(line)) {
        blocks.push({ type: 'hr' });
        ++i;
        continue;
      }

      // 引用块
      if (/^\s*>\s?/.test(line)) {
        const quoteLines = [];
        while (i < lines.length && /^\s*>\s?/.test(lines[i])) {
          quoteLines.push(lines[i].replace(/^\s*>\s?/, ''));
          ++i;
        }
        blocks.push({
          type: 'blockquote',
          text: quoteLines.join('\n'),
        });
        continue;
      }

      // 列表(无序/有序)
      const ulMatch = /^(\s*)([-*+])\s+(.*)$/.exec(line);
      const olMatch = /^(\s*)(\d+)[.)]\s+(.*)$/.exec(line);
      if (ulMatch || olMatch) {
        const ordered = Boolean(olMatch);
        const items = [];
        while (i < lines.length) {
          const cur = lines[i];
          const m = ordered
            ? /^(\s*)(\d+)[.)]\s+(.*)$/.exec(cur)
            : /^(\s*)([-*+])\s+(.*)$/.exec(cur);
          if (m) {
            items.push({
              depth: Math.min(3, Math.floor(m[1].length / 2)),
              text: m[3],
            });
            ++i;
            continue;
          }
          // 允许续行(缩进文本)
          if (items.length > 0 && /^\s{2,}\S/.test(cur)) {
            items[items.length - 1].text += '\n' + cur.trim();
            ++i;
            continue;
          }
          break;
        }
        blocks.push({
          type: 'list',
          ordered: ordered,
          items: items,
        });
        continue;
      }

      // 普通段落
      const paraLines = [line];
      ++i;
      while (i < lines.length && !/^\s*$/.test(lines[i]) && !isBlockBoundary(lines[i])) {
        paraLines.push(lines[i]);
        ++i;
      }
      blocks.push({
        type: 'paragraph',
        text: paraLines.join('\n'),
      });
    }

    return blocks;
  }

  function renderInlineSafeHtml(source) {
    const tokens = parseInlineTokens(source);
    let out = '';
    for (const token of tokens) {
      const safeText = escapeHtml(token.text);
      switch (token.type) {
        case 'code':
          out += '<code>' + safeText + '</code>';
          break;
        case 'bold_italic':
          out += '<strong><em>' + safeText + '</em></strong>';
          break;
        case 'bold':
          out += '<strong>' + safeText + '</strong>';
          break;
        case 'italic':
          out += '<em>' + safeText + '</em>';
          break;
        case 'strike':
          out += '<del>' + safeText + '</del>';
          break;
        case 'link': {
          const safeHref = escapeHtml(sanitizeUrl(token.href));
          out += safeHref
            ? '<a href="' + safeHref + '" rel="noopener noreferrer" target="_blank">' + safeText + '</a>'
            : safeText;
          break;
        }
        default:
          out += safeText.replace(/\n/g, '<br>');
          break;
      }
    }
    return out;
  }

  function renderSafeMarkdownHtml(source) {
    const blocks = parseMarkdownBlocks(source);
    const parts = [];
    for (const block of blocks) {
      switch (block.type) {
        case 'code_block': {
          const langAttr = block.lang ? ' data-lang="' + escapeHtml(block.lang) + '"' : '';
          const badge = escapeHtml(block.lang || 'text');
          parts.push(
            '<div class="md-code-block"' + langAttr + '>' +
            '<div class="md-code-head"><span class="md-lang">' + badge + '</span></div>' +
            '<pre><code>' + escapeHtml(block.code) + '</code></pre>' +
            '</div>'
          );
          break;
        }
        case 'heading': {
          const tag = 'h' + Math.min(6, Math.max(1, block.level));
          parts.push('<' + tag + '>' + renderInlineSafeHtml(block.text) + '</' + tag + '>');
          break;
        }
        case 'hr':
          parts.push('<hr>');
          break;
        case 'blockquote':
          parts.push('<blockquote>' + renderInlineSafeHtml(block.text) + '</blockquote>');
          break;
        case 'list': {
          const tag = block.ordered ? 'ol' : 'ul';
          const lis = block.items.map(function (item) {
            const cls = item.depth > 0 ? ' class="md-indent-' + item.depth + '"' : '';
            return '<li' + cls + '>' + renderInlineSafeHtml(item.text) + '</li>';
          }).join('');
          parts.push('<' + tag + '>' + lis + '</' + tag + '>');
          break;
        }
        case 'paragraph':
        default:
          parts.push('<p>' + renderInlineSafeHtml(block.text) + '</p>');
          break;
      }
    }
    return parts.join('');
  }

  // -------------------------------------------------------------------------
  // 会话检索与时间格式化(侧栏过滤)
  // -------------------------------------------------------------------------
  function parseTimestampMs(value) {
    if (value == null || value === '') return 0;
    if (typeof value === 'number' && Number.isFinite(value)) {
      // 兼容秒级时间戳
      return value > 0 && value < 1e12 ? value * 1000 : value;
    }
    const parsed = Date.parse(String(value));
    return Number.isFinite(parsed) ? parsed : 0;
  }

  function formatRelativeTime(value, nowMs) {
    const ts = parseTimestampMs(value);
    if (!ts) return '';
    const ref = Number.isFinite(nowMs) ? nowMs : Date.now();
    const diffMs = Math.max(0, ref - ts);
    const sec = Math.floor(diffMs / 1000);
    if (sec < 60) return '刚刚';
    const min = Math.floor(sec / 60);
    if (min < 60) return min + ' 分钟前';
    const hr = Math.floor(min / 60);
    if (hr < 24) return hr + ' 小时前';
    const day = Math.floor(hr / 24);
    if (day < 30) return day + ' 天前';
    const d = new Date(ts);
    const month = String(d.getMonth() + 1).padStart(2, '0');
    const date = String(d.getDate()).padStart(2, '0');
    return d.getFullYear() + '-' + month + '-' + date;
  }

  function filterThreads(threads, query) {
    const list = Array.isArray(threads) ? threads : [];
    const q = String(query || '').trim().toLowerCase();
    const filtered = q
      ? list.filter(function (entry) {
        if (!entry) return false;
        const haystack = [
          entry.title || '',
          entry.firstUserText || '',
          entry.threadId || '',
          entry.cwd || '',
        ].join(' ').toLowerCase();
        return haystack.indexOf(q) !== -1;
      })
      : list.slice();
    return filtered;
  }

  // -------------------------------------------------------------------------
  // 工具卡片 / 摘要 / 输出预览辅助
  // -------------------------------------------------------------------------
  function computeShortDigest(input) {
    const str = typeof input === 'string' ? input : JSON.stringify(input == null ? '' : input);
    // 确定性 FNV-1a 32 位哈希(非加密摘要,仅用于在服务端未提供 argDigest 时做短指纹展示)
    let h = 0x811c9dc5;
    for (let i = 0; i < str.length; ++i) {
      h ^= str.charCodeAt(i);
      h = Math.imul(h, 0x01000193);
    }
    return 'fnv:' + (h >>> 0).toString(16).padStart(8, '0');
  }

  function splitOutputPreview(text, maxLines, maxChars) {
    const full = String(text == null ? '' : text);
    const lineCap = Number.isFinite(maxLines) && maxLines > 0 ? maxLines : 6;
    const charCap = Number.isFinite(maxChars) && maxChars > 0 ? maxChars : 420;
    const lines = full.split('\n');
    const totalLines = lines.length;
    let preview = lines.slice(0, lineCap).join('\n');
    let truncated = totalLines > lineCap;
    if (preview.length > charCap) {
      preview = preview.slice(0, charCap);
      truncated = true;
    }
    return {
      preview: preview,
      full: full,
      truncated: truncated,
      totalLines: totalLines,
    };
  }

  function formatDurationMs(durationMs) {
    if (!Number.isFinite(durationMs) || durationMs < 0) return '';
    if (durationMs < 1000) return Math.round(durationMs) + 'ms';
    if (durationMs < 60000) return (durationMs / 1000).toFixed(durationMs < 10000 ? 1 : 0) + 's';
    const min = Math.floor(durationMs / 60000);
    const sec = Math.round((durationMs % 60000) / 1000);
    return min + 'm' + (sec > 0 ? sec + 's' : '');
  }

  function extractToolMeta(item) {
    const src = item || {};
    const toolName = src.tool || src.toolName || src.name || 'tool';
    const isError = Boolean(src.isError || src.status === 'failed' || src.status === 'error');
    const cancelled = Boolean(src.cancelled || src.status === 'cancelled');
    let status = 'running';
    if (cancelled) status = 'cancelled';
    else if (isError) status = 'failed';
    else if (src.status === 'done' || src.status === 'completed' || src.status === 'succeeded') status = 'done';

    let durationMs = null;
    if (Number.isFinite(src.durationMs)) durationMs = src.durationMs;
    else if (Number.isFinite(src.duration_ms)) durationMs = src.duration_ms;
    else if (Number.isFinite(src.startedAtMs) && Number.isFinite(src.completedAtMs)) {
      durationMs = Math.max(0, src.completedAtMs - src.startedAtMs);
    }

    let exitCode = null;
    if (Number.isFinite(src.exitCode)) exitCode = src.exitCode;
    else if (Number.isFinite(src.exit_code)) exitCode = src.exit_code;
    else if (src.result && typeof src.result === 'object' && Number.isFinite(src.result.exitCode)) {
      exitCode = src.result.exitCode;
    }

    let inputText = '';
    if (src.input !== undefined) {
      inputText = typeof src.input === 'string' ? src.input : JSON.stringify(src.input, null, 2);
    }
    let outputText = '';
    if (src.result !== undefined) {
      outputText = typeof src.result === 'string' ? src.result : JSON.stringify(src.result, null, 2);
    } else if (src.content !== undefined) {
      outputText = typeof src.content === 'string' ? src.content : JSON.stringify(src.content, null, 2);
    } else if (src.text !== undefined) {
      outputText = String(src.text);
    }

    const statusLabelMap = {
      running: '运行中',
      done: '已完成',
      failed: '失败',
      cancelled: '已取消',
    };

    return {
      toolName: String(toolName),
      status: status,
      statusLabel: statusLabelMap[status] || status,
      isError: isError,
      cancelled: cancelled,
      durationMs: durationMs,
      durationLabel: durationMs != null ? formatDurationMs(durationMs) : '',
      exitCode: exitCode,
      inputText: inputText,
      outputText: outputText,
    };
  }

  // -------------------------------------------------------------------------
  // 审批卡片规范化(兼容 permission/request 与 assistant/approval/request)
  // -------------------------------------------------------------------------
  function normalizeRiskLevel(rawRisk, toolName) {
    const r = String(rawRisk || '').trim().toLowerCase();
    if (r === 'critical' || r === 'severe') return 'critical';
    if (r === 'high' || r === 'danger' || r === 'dangerous') return 'high';
    if (r === 'medium' || r === 'moderate' || r === 'warn' || r === 'warning') return 'medium';
    if (r === 'low' || r === 'safe' || r === 'info') return 'low';
    const name = String(toolName || '').toLowerCase();
    if (/delete|remove|rm_|exec|shell|command|sudo|deploy|publish/.test(name)) return 'high';
    if (/write|edit|patch|create|update|navigate|click|post/.test(name)) return 'medium';
    return 'medium';
  }

  function normalizeApprovalCard(params, nowMs) {
    const p = params || {};
    const ref = Number.isFinite(nowMs) ? nowMs : Date.now();
    const toolName = String(p.toolName || p.tool || '工具');
    const risk = normalizeRiskLevel(p.risk || p.riskLevel, toolName);
    const riskLabelMap = {
      low: '低风险',
      medium: '中风险',
      high: '高风险',
      critical: '极高风险',
    };
    const inputPreview = p.inputPreview != null
      ? String(p.inputPreview)
      : (p.input !== undefined ? (typeof p.input === 'string' ? p.input : JSON.stringify(p.input)) : '');
    const summary = String(p.decisionSummary || p.summary || '').trim() ||
      (inputPreview ? ('请求执行 ' + toolName + '：' + inputPreview.slice(0, 120)) : ('请求执行工具 ' + toolName));
    const argDigest = String(p.argDigest || p.argumentsDigest || p.digest || '').trim() ||
      (inputPreview ? computeShortDigest(inputPreview) : '');

    let expiresAtMs = 0;
    if (Number.isFinite(p.expiresAtMs)) {
      expiresAtMs = p.expiresAtMs;
    } else if (Number.isFinite(p.deadlineWallMs)) {
      expiresAtMs = p.deadlineWallMs;
    } else if (Number.isFinite(p.createdAtMs) && Number.isFinite(p.timeoutMs) && p.timeoutMs > 0) {
      expiresAtMs = p.createdAtMs + p.timeoutMs;
    }
    const remainingSeconds = expiresAtMs > 0 ? Math.max(0, Math.ceil((expiresAtMs - ref) / 1000)) : null;

    const localFallback = Boolean(
      p.localFallback === true ||
      p.requiresLocalFallback === true ||
      p.fallbackRequired === true ||
      p.executionMode === 'local_fallback'
    );

    return {
      requestId: String(p.requestId || ''),
      toolName: toolName,
      risk: risk,
      riskLabel: riskLabelMap[risk] || '中风险',
      summary: summary,
      argDigest: argDigest,
      inputPreview: inputPreview,
      expiresAtMs: expiresAtMs,
      remainingSeconds: remainingSeconds,
      localFallback: localFallback,
      jobId: p.jobId ? String(p.jobId) : '',
      occurrenceId: p.occurrenceId ? String(p.occurrenceId) : '',
      threadId: p.threadId ? String(p.threadId) : '',
      source: p.source || (p.jobId ? 'task' : 'chat'),
      outcome: p.outcome ? String(p.outcome) : '',
      reason: p.reason ? String(p.reason) : '',
    };
  }

  // -------------------------------------------------------------------------
  // 节点健康与后台任务/ExperimentRunner reducer(右侧检查器用)
  // -------------------------------------------------------------------------
  const NODE_HEALTH_STATES = {
    Healthy: { state: 'Healthy', label: '健康', tone: 'ok' },
    Degraded: { state: 'Degraded', label: '降级', tone: 'warn' },
    Busy: { state: 'Busy', label: '繁忙', tone: 'busy' },
    Recovering: { state: 'Recovering', label: '恢复中', tone: 'recovering' },
    Offline: { state: 'Offline', label: '离线', tone: 'off' },
  };

  function normalizeNodeStateName(raw) {
    const s = String(raw || '').trim().toLowerCase();
    if (s === 'healthy' || s === 'ok' || s === 'online' || s === 'ready') return 'Healthy';
    if (s === 'degraded' || s === 'warn' || s === 'warning' || s === 'partial') return 'Degraded';
    if (s === 'busy' || s === 'running' || s === 'active' || s === 'loaded') return 'Busy';
    if (s === 'recovering' || s === 'reconnecting' || s === 'syncing' || s === 'starting') return 'Recovering';
    return 'Offline';
  }

  function normalizeNodeHealth(input) {
    const src = input || {};
    let stateName = 'Offline';
    if (src.health || src.nodeState || src.state) {
      stateName = normalizeNodeStateName(src.health || src.nodeState || src.state);
    } else if (src.recovering || src.reconnecting) {
      stateName = 'Recovering';
    } else if (!src.connected) {
      stateName = 'Offline';
    } else if (src.automationAvailable === false || src.degraded) {
      stateName = 'Degraded';
    } else if (src.turnRunning || (Number.isFinite(src.activeJobs) && src.activeJobs > 0)) {
      stateName = 'Busy';
    } else {
      stateName = 'Healthy';
    }
    const meta = NODE_HEALTH_STATES[stateName] || NODE_HEALTH_STATES.Offline;
    const uiSeq = Number.isFinite(src.uiSeq)
      ? src.uiSeq
      : (Number.isFinite(src.lastEventSeq) ? src.lastEventSeq : 0);
    const rawNodes = Array.isArray(src.nodes) ? src.nodes : [];
    const nodes = rawNodes.map(function (n) {
      const ns = normalizeNodeStateName(n && (n.health || n.state || n.status));
      const nm = NODE_HEALTH_STATES[ns] || NODE_HEALTH_STATES.Offline;
      return {
        nodeId: String((n && (n.nodeId || n.id || n.name)) || 'local'),
        label: String((n && (n.label || n.name || n.nodeId)) || '本地节点'),
        state: nm.state,
        stateLabel: nm.label,
        tone: nm.tone,
        uiSeq: Number.isFinite(n && n.uiSeq) ? n.uiSeq : uiSeq,
        detail: String((n && n.detail) || ''),
      };
    });
    return {
      state: meta.state,
      label: meta.label,
      tone: meta.tone,
      uiSeq: uiSeq,
      bootId: String(src.bootId || ''),
      detail: String(src.detail || ''),
      nodes: nodes,
    };
  }

  function normalizeJobEntry(task) {
    const t = task || {};
    const latest = t.latest || {};
    const schedule = t.schedule || {};
    const rawState = String(latest.state || t.status || t.state || 'scheduled').toLowerCase();
    const rawOutcome = String(latest.outcome || t.outcome || '').toLowerCase();
    let status = 'queued';
    if (t.state === 'cancelled' || rawOutcome === 'cancelled') status = 'cancelled';
    else if (t.state === 'paused' || rawState === 'paused') status = 'paused';
    else if (rawState === 'claimed' || rawState === 'running' || rawState === 'active') status = 'running';
    else if (rawState === 'settled' || rawState === 'completed' || rawState === 'done') {
      status = rawOutcome === 'failed' ? 'failed' : (rawOutcome === 'needs_review' ? 'warn' : 'done');
    } else if (rawState === 'failed' || rawState === 'error') status = 'failed';

    const statusLabelMap = {
      queued: '排队中',
      running: '运行中',
      paused: '已暂停',
      done: '已完成',
      warn: '待核对',
      failed: '失败',
      cancelled: '已取消',
    };
    const kind = t.kind === 'experiment' || t.runner === 'experiment'
      ? 'experiment'
      : (schedule.kind && schedule.kind !== 'once' ? 'recurring' : 'task');
    const kindLabelMap = { experiment: '实验', recurring: '周期', task: '任务' };
    const logsPreview = String(
      t.logsPreview ||
      t.logTail ||
      (latest.result && latest.result.replyText) ||
      latest.detail ||
      t.detail ||
      ''
    );
    const canStop = t.state === 'active' || t.state === 'paused' ||
      status === 'running' || status === 'queued' || status === 'paused';

    return {
      jobId: String(t.jobId || t.id || ''),
      title: String(t.prompt || t.title || t.name || t.jobId || '未命名任务'),
      kind: kind,
      kindLabel: kindLabelMap[kind] || '任务',
      state: String(t.state || 'active'),
      revision: Number.isFinite(t.revision) ? t.revision : undefined,
      status: status,
      statusLabel: statusLabelMap[status] || status,
      outcome: rawOutcome,
      progress: Number.isFinite(t.progress) ? Math.max(0, Math.min(1, t.progress)) : null,
      logsPreview: logsPreview,
      canStop: canStop,
      updatedAtMs: parseTimestampMs(t.updatedAtMs || latest.updatedAtMs || latest.settledAtMs || t.createdAtMs),
    };
  }

  function reduceJobState(currentJobs, event) {
    const list = Array.isArray(currentJobs) ? currentJobs.slice() : [];
    const ev = event || {};
    if (ev.type === 'snapshot' && Array.isArray(ev.tasks)) {
      return ev.tasks.map(normalizeJobEntry);
    }
    if (ev.type === 'upsert' && ev.job) {
      const normalized = normalizeJobEntry(ev.job);
      if (!normalized.jobId) return list;
      const idx = list.findIndex(function (j) { return j.jobId === normalized.jobId; });
      if (idx >= 0) {
        const merged = Object.assign({}, list[idx], normalized);
        if (!normalized.logsPreview && list[idx].logsPreview) {
          merged.logsPreview = list[idx].logsPreview;
        }
        list[idx] = merged;
      } else {
        list.unshift(normalized);
      }
      return list;
    }
    if (ev.type === 'log' && ev.jobId) {
      const idx = list.findIndex(function (j) { return j.jobId === String(ev.jobId); });
      if (idx >= 0) {
        const prev = list[idx];
        const nextLog = ((prev.logsPreview ? prev.logsPreview + '\n' : '') + String(ev.line || '')).slice(-2000);
        list[idx] = Object.assign({}, prev, { logsPreview: nextLog });
      }
      return list;
    }
    if (ev.type === 'status' && ev.jobId) {
      const idx = list.findIndex(function (j) { return j.jobId === String(ev.jobId); });
      if (idx >= 0) {
        list[idx] = normalizeJobEntry(Object.assign({}, list[idx], {
          state: ev.state || list[idx].state,
          latest: {
            state: ev.occurrenceState || ev.status || list[idx].status,
            outcome: ev.outcome || list[idx].outcome,
            detail: ev.detail || '',
          },
          logsPreview: ev.logsPreview !== undefined ? ev.logsPreview : list[idx].logsPreview,
        }));
      }
      return list;
    }
    return list;
  }

  function createAssistantUiState() {
    return {
      uiSeq: 0,
      bootId: '',
      connected: false,
      recovering: false,
      turnRunning: false,
      automationAvailable: true,
      jobs: [],
      approvals: [],
      resolvedApprovals: [],
      nodes: [],
      nodeHealth: normalizeNodeHealth({ connected: false, uiSeq: 0 }),
    };
  }

  function advanceUiSeq(state, params) {
    const seq = params && (Number.isFinite(params.uiSeq) ? params.uiSeq
      : (Number.isFinite(params.seq) ? params.seq : null));
    if (seq != null && seq > state.uiSeq) {
      state.uiSeq = seq;
    }
  }

  function reduceAssistantUiState(prevState, message) {
    const state = Object.assign(createAssistantUiState(), prevState || {});
    state.jobs = Array.isArray(state.jobs) ? state.jobs.slice() : [];
    state.approvals = Array.isArray(state.approvals) ? state.approvals.slice() : [];
    state.resolvedApprovals = Array.isArray(state.resolvedApprovals) ? state.resolvedApprovals.slice() : [];
    state.nodes = Array.isArray(state.nodes) ? state.nodes.slice() : [];

    const msg = message || {};
    const method = msg.method || '';
    const params = msg.params || {};
    advanceUiSeq(state, params);

    switch (method) {
      case 'connection/state':
        state.connected = Boolean(params.connected);
        state.recovering = Boolean(params.recovering);
        if (params.bootId) state.bootId = String(params.bootId);
        if (typeof params.automationAvailable === 'boolean') {
          state.automationAvailable = params.automationAvailable;
        }
        break;
      case 'node/status':
      case 'assistant/node/status':
        if (Array.isArray(params.nodes)) {
          state.nodes = params.nodes.slice();
        } else if (params.nodeId || params.id) {
          const nid = String(params.nodeId || params.id);
          const idx = state.nodes.findIndex(function (n) { return String(n.nodeId || n.id) === nid; });
          if (idx >= 0) state.nodes[idx] = Object.assign({}, state.nodes[idx], params);
          else state.nodes.push(params);
        }
        break;
      case 'task/snapshot':
        state.jobs = reduceJobState(state.jobs, { type: 'snapshot', tasks: params.tasks || [] });
        break;
      case 'assistant/task/event':
      case 'assistant/job/event':
        state.jobs = reduceJobState(state.jobs, {
          type: params.jobId ? 'upsert' : 'snapshot',
          job: params.job || params,
          tasks: params.tasks,
        });
        break;
      case 'experiment/event':
        state.jobs = reduceJobState(state.jobs, {
          type: params.jobId ? 'upsert' : 'snapshot',
          job: Object.assign({ kind: 'experiment' }, params.job || params),
          tasks: params.tasks,
        });
        break;
      case 'assistant/approval/request':
      case 'permission/request': {
        const card = normalizeApprovalCard(params);
        if (card.requestId && !state.approvals.some(function (a) { return a.requestId === card.requestId; })) {
          state.approvals.push(card);
        }
        break;
      }
      case 'assistant/approval/resolved': {
        const rid = String(params.requestId || '');
        const existing = state.approvals.find(function (a) { return a.requestId === rid; });
        state.approvals = state.approvals.filter(function (a) { return a.requestId !== rid; });
        state.resolvedApprovals.unshift(Object.assign({}, existing || {}, params, {
          requestId: rid,
          outcome: String(params.outcome || 'resolved'),
        }));
        if (state.resolvedApprovals.length > 20) state.resolvedApprovals.length = 20;
        break;
      }
      case 'turn/started':
        state.turnRunning = true;
        break;
      case 'turn/completed':
        state.turnRunning = false;
        break;
      default:
        break;
    }

    const activeJobs = state.jobs.filter(function (j) { return j.status === 'running'; }).length;
    state.nodeHealth = normalizeNodeHealth({
      connected: state.connected,
      recovering: state.recovering,
      automationAvailable: state.automationAvailable,
      turnRunning: state.turnRunning,
      activeJobs: activeJobs,
      uiSeq: state.uiSeq,
      bootId: state.bootId,
      nodes: state.nodes,
      health: params.health,
    });
    return state;
  }

  // -------------------------------------------------------------------------
  // 聊天事件账 reducer(页面只读不写;真账在服务端,刷新走 thread/read)
  // -------------------------------------------------------------------------
  function ChatState() {
    this.threads = [];               // thread/list 的投影(展示用)
    this.currentThreadId = '';
    this.itemsByThread = {};         // threadId -> [item](仅本轮在场的增量的画)
    this.turnStatusByThread = {};    // threadId -> running | 最近 completed params
    this.approvals = [];             // 悬着的 permission/request
    this.questions = [];             // 悬着的 user/ask
    this.overflow = { dropped: 0, coalesced: 0 };
    this.uiSeq = 0;
    this.jobs = [];
    this.nodeHealth = normalizeNodeHealth({ connected: false, uiSeq: 0 });
    this.listeners = [];
  }

  ChatState.prototype.onChange = function (fn) { this.listeners.push(fn); };
  ChatState.prototype.emitChange = function () {
    for (const fn of this.listeners) {
      try { fn(this); } catch (_) { /* 渲染炸了不掀账 */ }
    }
  };

  ChatState.prototype.items = function () {
    return this.itemsByThread[this.currentThreadId] || [];
  };

  ChatState.prototype.upsertItem = function (threadId, itemId, patch, createType) {
    const items = this.itemsByThread[threadId] || (this.itemsByThread[threadId] = []);
    let item = null;
    for (const candidate of items) {
      if (candidate.id === itemId) { item = candidate; break; }
    }
    if (!item) {
      item = { id: itemId, type: createType || 'text', text: '', status: 'open' };
      items.push(item);
    }
    Object.assign(item, patch);
    return item;
  };

  ChatState.prototype.apply = function (params, message) {
    const method = message && message.method;
    advanceUiSeq(this, params);
    switch (method) {
      case 'turn/started':
        this.turnStatusByThread[params.threadId] = { status: 'running', turnId: params.turnId };
        break;
      case 'item/started':
        this.upsertItem(params.threadId, params.item && params.item.id,
          Object.assign({ status: 'open' }, params.item), params.item && params.item.type);
        break;
      case 'item/delta': {
        const item = this.upsertItem(params.threadId, params.itemId, {});
        item.text = (item.text || '') + (params.delta || '');
        break;
      }
      case 'item/completed':
        this.upsertItem(params.threadId, params.item && params.item.id,
          Object.assign({ status: 'done' }, params.item));
        break;
      case 'turn/completed':
        this.turnStatusByThread[params.threadId] = params;
        break;
      case 'queue/overflow':
        this.overflow.dropped += params.dropped || 0;
        this.overflow.coalesced += params.coalesced || 0;
        break;
      case 'permission/request':
        this.approvals.push(params);
        break;
      case 'user/ask':
        this.questions.push(params);
        break;
      case 'assistant/task/event':
      case 'assistant/job/event':
        this.jobs = reduceJobState(this.jobs, { type: 'upsert', job: params.job || params });
        break;
      case 'experiment/event':
        this.jobs = reduceJobState(this.jobs, {
          type: 'upsert',
          job: Object.assign({ kind: 'experiment' }, params.job || params),
        });
        break;
      default:
        break;
    }
    this.emitChange();
  };

  ChatState.prototype.attach = function (channel) {
    const self = this;
    channel.onEvent('*', function (params, message) { self.apply(params || {}, message); });
  };

  const api = {
    PROTOCOL_COMPAT: PROTOCOL_COMPAT,
    checkProtocolCompat: checkProtocolCompat,
    exchangeBootstrap: exchangeBootstrap,
    readBootstrapFragment: readBootstrapFragment,
    clearBootstrapFragment: clearBootstrapFragment,
    ProtocolChannel: ProtocolChannel,
    ChatState: ChatState,
    // 安全 Markdown 与渲染纯函数
    escapeHtml: escapeHtml,
    sanitizeUrl: sanitizeUrl,
    sanitizeLanguageTag: sanitizeLanguageTag,
    parseInlineTokens: parseInlineTokens,
    parseMarkdownBlocks: parseMarkdownBlocks,
    renderSafeMarkdownHtml: renderSafeMarkdownHtml,
    // 侧栏筛选与时间
    filterThreads: filterThreads,
    formatRelativeTime: formatRelativeTime,
    // 工具卡片与审批规范化
    computeShortDigest: computeShortDigest,
    splitOutputPreview: splitOutputPreview,
    formatDurationMs: formatDurationMs,
    extractToolMeta: extractToolMeta,
    normalizeRiskLevel: normalizeRiskLevel,
    normalizeApprovalCard: normalizeApprovalCard,
    // 节点健康与后台任务 reducer
    NODE_HEALTH_STATES: NODE_HEALTH_STATES,
    normalizeNodeHealth: normalizeNodeHealth,
    normalizeJobEntry: normalizeJobEntry,
    reduceJobState: reduceJobState,
    createAssistantUiState: createAssistantUiState,
    reduceAssistantUiState: reduceAssistantUiState,
  };

  if (typeof module !== 'undefined' && module.exports) {
    module.exports = api; // Node e2e 走这条(与页上同一份代码)
  }
  root.LubanAssistant = api;
})(typeof window !== 'undefined' ? window : globalThis);
