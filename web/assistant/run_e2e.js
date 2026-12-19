#!/usr/bin/env node
// 常驻助理 Web 主界面单 W1/W2/W3/W4 的端到端验收(真 exe + 假模型,零真实
// 密钥、零真实网络外呼——模型流量全打本地回环假后端)。承载层与协议层的
// 裸驱动;页(JS)的 UI 交互验收归真实浏览器批次,如实不冒充。
//
// 十幕:
//   1. 启动:真 `lubancode assistant --no-open`,stderr 打 URL(含一次性
//      bootstrap 凭据);监听就绪才打印。
//   2. 认证门(§七):/healthz 只回身份;静态页面壳无 cookie 可加载;
//      bootstrap 交换 204+Set-Cookie(HttpOnly/SameSite=Strict);重放 403;
//      伪造 Origin 403;静态有 cookie 200;manifest 外 404。
//   3. 聊天链路(§五/§六):WS(带 cookie)initialize(1.3 + 助理能力声明)
//      → config/status(未配置)→ config/model/set(指假后端;凭据不回显)
//      → config/status(已配置)→ thread/start → turn/start(clientOperationId)
//      → 假后端回话 → turn/completed → 同键重发零重跑(模型只调一次)。
//   4. 刷新恢复:断开 WS → 新连接(带 cookie)→ thread/read 找回两轮正文。
//   5. 断线合同(W0):假后端扣住(hold)→ turn/start 受理 → 关 WS →
//      放行 → 重连 → operation/read 按原键回 final(模型恰好一次)。
//   6. 重复启动与端口:同 profile 第二个实例退码 2 且只开旧实例页面(旧
//      实例健康);指定端口被占准确报错(非零退出);shutdown 停助理,锁
//      释放后可重启。
//   7. 任务全链(W2):task/create(clientOperationId)→ claimed 事件 →
//      关 WS → 任务照跑 → 重连按 (bootId, seq) 补账(settled 事件不重
//      不漏)→ task/read 查结果(delivered + 冻结正文 + out/<id>.txt)。
//   8. 幂等(W2):同键双提交回原任务(duplicate),任务恰一个、模型恰一次。
//   9. 审批(W2):needs_confirm 工具(write_file)推审批到页面——不答复
//      3 秒超时按拒绝收口(文件不落地);批准后工具执行(文件落地);
//      迟到答复回 stale。
//  10. 周期任务与渠道/服务面(W3/W4):interval 任务 → 首拍执行 → 暂停
//      (不增拍)→ 恢复 → run-now → 取消;坏 cron/坏时区方法面明拒;
//      channel/list|status 空配置如实;配对转发不冒充批准;gateway/
//      service/status 只读投影。
//
// 用法:node web/assistant/run_e2e.js [--binary <lubancode>]
// 找不到可执行文件打印 SKIP 退 0,不冒充通过(与 node-client e2e 同口径)。
'use strict';

const crypto = require('crypto');
const fs = require('fs');
const http = require('http');
const net = require('net');
const os = require('os');
const path = require('path');
const { spawn } = require('child_process');

let passed = 0;
let failed = 0;
const failures = [];

function ok(name, condition, detail) {
  if (condition) {
    ++passed;
    console.log('  PASS ' + name);
  } else {
    ++failed;
    failures.push(name + (detail ? ': ' + detail : ''));
    console.log('  FAIL ' + name + (detail ? ' -- ' + detail : ''));
  }
}

function sleep(ms) {
  return new Promise((resolve) => setTimeout(resolve, ms));
}

function findBinary(explicit) {
  if (explicit) {
    return fs.existsSync(explicit) ? explicit : null;
  }
  const repo = path.resolve(__dirname, '..', '..');
  const candidates = [
    path.join(repo, 'build', 'lubancode'),
    path.join(repo, 'build', 'lubancode.exe'),
    path.join(repo, 'build', 'Debug', 'lubancode.exe'),
    path.join(repo, 'build', 'Release', 'lubancode.exe'),
  ];
  for (const candidate of candidates) {
    if (fs.existsSync(candidate)) {
      return candidate;
    }
  }
  return null;
}

function makeTempRoot(tag) {
  return fs.mkdtempSync(path.join(os.tmpdir(), 'lubancode-assistant-e2e-' + tag + '-'));
}

// ---------------------------------------------------------------------------
// 本地回环假 anthropic 后端。reply 按文本回一幕 SSE;hold 扣住连接不回
// (断线合同幕的"回合在飞行中"闸),release() 把扣住的连接逐个放行——
// 同一条连接继续写 SSE 后收尾,不是断流。
// toolMode(W2 审批幕):请求正文(prompt)里带 "写文件到 <路径>" 时回
// write_file 的 tool_use(needs_confirm 工具,触发助理审批闸);下一轮
// 请求带 tool_result 时回正文收尾。
// ---------------------------------------------------------------------------

class FakeBackend {
  constructor(options) {
    this.options = options || {};
    this.requests = [];
    this.mode = this.options.mode || 'reply';
    this.toolMode = this.options.toolMode || false;
    this.toolUseCounter = 0;
    this.held = [];
    this.server = http.createServer((req, res) => {
      const chunks = [];
      req.on('data', (chunk) => chunks.push(chunk));
      res.on('error', () => { /* 断管忽略 */ });
      req.on('end', () => {
        const body = Buffer.concat(chunks).toString('utf8');
        this.requests.push({
          method: req.method,
          url: req.url,
          headers: req.headers,
          body: body,
        });
        if (this.mode === 'hold') {
          // 扣住:不发头不发正文(头留到 release 时 replyTo 一次性发,
          // 否则 Node 会报 headers already sent)。
          this.held.push(res);
          return;
        }
        this.replyTo(res, body);
      });
    });
  }

  replyTo(res, body) {
    res.writeHead(200, { 'Content-Type': 'text/event-stream', 'Cache-Control': 'no-cache' });
    const sse = (name, object) => res.write('event: ' + name + '\ndata: ' + JSON.stringify(object) + '\n\n');
    sse('message_start', { type: 'message_start', message: { id: 'msg_asst_e2e', model: 'fake-model' } });
    if (this.toolMode && typeof body === 'string') {
      // 顺序有讲究:先判 tool_result 再判"写文件到"——工具结果回传轮的
      // body 里原始 prompt 还在(messages 全量),先查 prompt 会让每轮都
      // 回 tool_use,工具轮死循环(步数帽 × 审批窗,任务永远结不了算)。
      if (body.indexOf('tool_result') !== -1) {
        // 工具结果回来后的收尾轮。
        sse('content_block_start', { type: 'content_block_start', index: 0, content_block: { type: 'text', text: '' } });
        sse('content_block_delta', {
          type: 'content_block_delta', index: 0,
          delta: { type: 'text_delta', text: this.options.toolDoneText || '文件事项已收尾' },
        });
        sse('content_block_stop', { type: 'content_block_stop', index: 0 });
        sse('message_delta', {
          type: 'message_delta', delta: { stop_reason: 'end_turn' },
          usage: { input_tokens: 19, output_tokens: 5 },
        });
        sse('message_stop', { type: 'message_stop' });
        res.end();
        return;
      }
      const writeMatch = /写文件到 ([^\s"']+)/.exec(body);
      if (writeMatch) {
        const targetPath = writeMatch[1].replace(/\\\\/g, '\\');  // JSON 转义还原(幂等)
        const toolId = 'toolu_e2e_' + (++this.toolUseCounter);
        sse('content_block_start', {
          type: 'content_block_start', index: 0,
          content_block: { type: 'tool_use', id: toolId, name: 'write_file', input: {} },
        });
        sse('content_block_delta', {
          type: 'content_block_delta', index: 0,
          delta: {
            type: 'input_json_delta',
            partial_json: JSON.stringify({ path: targetPath, content: '审批放行后写下的内容' }),
          },
        });
        sse('content_block_stop', { type: 'content_block_stop', index: 0 });
        sse('message_delta', {
          type: 'message_delta', delta: { stop_reason: 'tool_use' },
          usage: { input_tokens: 17, output_tokens: 7 },
        });
        sse('message_stop', { type: 'message_stop' });
        res.end();
        return;
      }
    }
    sse('content_block_start', { type: 'content_block_start', index: 0, content_block: { type: 'text', text: '' } });
    sse('content_block_delta', {
      type: 'content_block_delta', index: 0,
      delta: { type: 'text_delta', text: this.options.replyText || '假后端的回话' },
    });
    sse('content_block_stop', { type: 'content_block_stop', index: 0 });
    sse('message_delta', {
      type: 'message_delta', delta: { stop_reason: 'end_turn' },
      usage: { input_tokens: 17, output_tokens: 7 },
    });
    sse('message_stop', { type: 'message_stop' });
    res.end();
  }

  release() {
    const held = this.held.splice(0);
    for (const res of held) {
      this.replyTo(res);
    }
  }

  listen() {
    return new Promise((resolve) => {
      this.server.listen(0, '127.0.0.1', () => resolve(this.server.address().port));
    });
  }

  close() {
    for (const res of this.held.splice(0)) {
      try { res.destroy(); } catch (_) { /* 已断 */ }
    }
    return new Promise((resolve) => this.server.close(resolve));
  }
}

// ---------------------------------------------------------------------------
// 助理实例:spawn 真 exe,收 stderr 抢 URL,提供停/杀。
// ---------------------------------------------------------------------------

class AssistantProcess {
  constructor(binary, root, profile, extraArgs, envOverrides) {
    this.binary = binary;
    this.root = root;
    this.profile = profile;
    this.extraArgs = extraArgs || [];
    this.envOverrides = envOverrides || {};
    this.child = null;
    this.stderrTail = '';
    this.url = '';
    this.exited = null;
  }

  get env() {
    return Object.assign({}, process.env, {
      LUBANCODE_HOME: path.join(this.root, 'home'),
      LUBANCODE_DATA_HOME: path.join(this.root, 'data'),
      LUBANCODE_MANAGED: '1',
      LUBANCODE_TRAJECTORY_V3_NEW_SESSIONS: '1',
      LUBANCODE_ASSISTANT_WEB: path.resolve(__dirname),
      // W2 审批幕:超时政策默认拒绝——把窗口压到 3 秒,验收"不答复即拒"。
      LUBANCODE_ASSISTANT_APPROVAL_TIMEOUT_MS: '3000',
    }, this.envOverrides);
  }

  async start() {
    fs.mkdirSync(path.join(this.root, 'home'), { recursive: true });
    fs.mkdirSync(path.join(this.root, 'data'), { recursive: true });
    const args = ['assistant', '--no-open', '--profile', this.profile].concat(this.extraArgs);
    this.child = spawn(this.binary, args, {
      env: this.env,
      stdio: ['ignore', 'pipe', 'pipe'],
    });
    this.exited = new Promise((resolve) => {
      this.child.on('exit', (code, signal) => resolve({ code: code, signal: signal }));
    });
    let buffer = '';
    this.child.stdout.on('data', () => { /* assistant 的公告走 stderr */ });
    this.child.stderr.setEncoding('utf8');
    this.child.stderr.on('data', (chunk) => {
      buffer += chunk;
      this.stderrTail = (this.stderrTail + chunk).slice(-4000);
      // 自己启动打印"打开地址";重复启动打印"它的页面地址"。
      const hit = /(?:打开地址|它的页面地址):\s*(http:\/\/127\.0\.0\.1:\d+\/#b=[0-9a-f]+)/.exec(buffer);
      if (hit && !this.url) {
        this.url = hit[1];
      }
    });
    for (let i = 0; i < 300 && !this.url && this.child.exitCode === null; ++i) {
      await sleep(50);
    }
    return this.url;
  }

  stop() {
    if (this.child && this.child.exitCode === null) {
      this.child.kill();
    }
  }
}

// ---------------------------------------------------------------------------
// 裸 HTTP 客户端(http 模块;Connection: close 一问一答)
// ---------------------------------------------------------------------------

function httpOnce(port, method, target, body, headers) {
  return new Promise((resolve, reject) => {
    const req = http.request(
      { host: '127.0.0.1', port: port, method: method, path: target, headers: headers || {} },
      (res) => {
        const chunks = [];
        res.on('data', (chunk) => chunks.push(chunk));
        res.on('end', () =>
          resolve({ status: res.statusCode, headers: res.headers, body: Buffer.concat(chunks).toString('utf8') }));
      });
    req.on('error', reject);
    if (body !== undefined && body !== null) {
      req.setHeader('Content-Type', 'text/plain; charset=utf-8');
      req.setHeader('Content-Length', Buffer.byteLength(body));
      req.write(body);
    }
    req.end();
  });
}

// ---------------------------------------------------------------------------
// 裸 WS 客户端(net + 手搓握手/帧;与 C++ 测试册同款)
// ---------------------------------------------------------------------------

class WsClient {
  constructor(port, cookie, takeover, multiplex) {
    this.port = port;
    this.cookie = cookie || '';
    this.takeover = takeover;
    this.multiplex = multiplex;
    this.socket = null;
    this.buffer = Buffer.alloc(0);
    this.inbox = [];
    this.events = [];
    this.closed = false;
    this.nextId = 0;
  }

  connect() {
    const self = this;
    const key = crypto.randomBytes(16).toString('base64');
    return new Promise((resolve, reject) => {
      const target = this.multiplex ? '/ws?multiplex=1' : (this.takeover ? '/ws?takeover=1' : '/ws');
      const lines = [
        'GET ' + target + ' HTTP/1.1',
        'Host: 127.0.0.1:' + self.port,
        'Upgrade: websocket',
        'Connection: Upgrade',
        'Sec-WebSocket-Key: ' + key,
        'Sec-WebSocket-Version: 13',
      ];
      if (self.cookie) {
        lines.push('Cookie: lubancode_assistant_session=' + self.cookie);
      }
      const socket = net.connect(self.port, '127.0.0.1');
      self.socket = socket;
      socket.on('error', (error) => {
        if (!self.closed) { reject(error); }
      });
      let handshake = Buffer.alloc(0);
      let handshaken = false;
      socket.on('data', (chunk) => {
        if (!handshaken) {
          handshake = Buffer.concat([handshake, chunk]);
          const split = handshake.indexOf('\r\n\r\n');
          if (split === -1) {
            return;
          }
          const head = handshake.slice(0, split).toString('utf8');
          if (head.indexOf('HTTP/1.1 101') === -1) {
            self.close();
            reject(new Error('升级被拒: ' + head.split('\r\n')[0]));
            return;
          }
          const expectAccept = crypto.createHash('sha1')
            .update(key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest('base64');
          if (head.indexOf('Sec-WebSocket-Accept: ' + expectAccept) === -1) {
            self.close();
            reject(new Error('accept 对不上'));
            return;
          }
          handshaken = true;
          const rest = handshake.slice(split + 4);
          if (rest.length > 0) {
            self.feed(rest);
          }
          resolve();
          return;
        }
        self.feed(chunk);
      });
      socket.on('close', () => {
        self.closed = true;
      });
      socket.write(lines.join('\r\n') + '\r\n\r\n');
    });
  }

  feed(chunk) {
    this.buffer = Buffer.concat([this.buffer, chunk]);
    while (true) {
      if (this.buffer.length < 2) {
        return;
      }
      const first = this.buffer[0];
      const opcode = first & 0x0F;
      let length = this.buffer[1] & 0x7F;
      let offset = 2;
      if (length === 126) {
        if (this.buffer.length < 4) {
          return;
        }
        length = this.buffer.readUInt16BE(2);
        offset = 4;
      } else if (length === 127) {
        if (this.buffer.length < 10) {
          return;
        }
        length = Number(this.buffer.readBigUInt64BE(2));
        offset = 10;
      }
      if (this.buffer.length < offset + length) {
        return;
      }
      const payload = this.buffer.slice(offset, offset + length).toString('utf8');
      this.buffer = this.buffer.slice(offset + length);
      if (opcode === 0x8) {
        this.closed = true;
        return;
      }
      if (opcode !== 0x1) {
        continue;
      }
      const message = JSON.parse(payload);
      if (message && typeof message.method === 'string') {
        this.events.push(message);
      } else {
        this.inbox.push(message);
      }
    }
  }

  send(object) {
    const payload = Buffer.from(JSON.stringify(object), 'utf8');
    const mask = crypto.randomBytes(4);
    let header;
    if (payload.length <= 125) {
      header = Buffer.from([0x81, 0x80 | payload.length]);
    } else if (payload.length <= 0xFFFF) {
      header = Buffer.alloc(4);
      header[0] = 0x81;
      header[1] = 0x80 | 126;
      header.writeUInt16BE(payload.length, 2);
    } else {
      header = Buffer.alloc(10);
      header[0] = 0x81;
      header[1] = 0x80 | 127;
      header.writeBigUInt64BE(BigInt(payload.length), 2);
    }
    const masked = Buffer.alloc(payload.length);
    for (let i = 0; i < payload.length; ++i) {
      masked[i] = payload[i] ^ mask[i % 4];
    }
    this.socket.write(Buffer.concat([header, mask, masked]));
  }

  request(method, params) {
    const self = this;
    const id = ++this.nextId;
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error('请求超时: ' + method)), 60000);
      self.send({ id: id, method: method, params: params || {} });
      const poll = function () {
        // 先查信箱再判断线:应答与 close 帧可能同一段到(shutdown 就是这
        // 形状——回了再收线),先到先得,不许拿断线盖过应答。
        for (let i = 0; i < self.inbox.length; ++i) {
          if (self.inbox[i].id === id) {
            const reply = self.inbox.splice(i, 1)[0];
            clearTimeout(timer);
            resolve(reply);
            return;
          }
        }
        if (self.closed) {
          clearTimeout(timer);
          reject(new Error('连接已断: ' + method));
          return;
        }
        setTimeout(poll, 25);
      };
      poll();
    });
  }

  waitForEvent(method, predicate, timeoutMs) {
    const self = this;
    const deadline = Date.now() + (timeoutMs || 20000);
    return new Promise((resolve) => {
      const poll = function () {
        const hit = self.events.find(function (event) {
          return event.method === method && (!predicate || predicate(event.params || {}, event));
        });
        if (hit) {
          return resolve(hit);
        }
        if (self.closed || Date.now() > deadline) {
          return resolve(null);
        }
        setTimeout(poll, 25);
      };
      poll();
    });
  }

  close() {
    this.closed = true;
    if (this.socket) {
      this.socket.destroy();
    }
  }
}

// ---------------------------------------------------------------------------
// 幕
// ---------------------------------------------------------------------------

// initialize 被协议明拒的标记(区别于"断线没等来回执"的传输形状)。
class InitializeRejected extends Error {
  constructor(replyError) {
    super('initialize 被拒: ' + JSON.stringify(replyError));
  }
}

// 开一条控制通道(连接 + 握手)。刚断线就重连时,服务端可能还把死连接
// 记在"当前控制连接"上(读到 EOF 有个窗口),新连接会收占用通报——
// 退避重试即过。通报帧若被平台 TCP 收线时序吃掉(windows 腿翻过车,
// 服务端已改体面收线),形状就是"没等来应答就断线"——同样按占用
// 退避重试;initialize 被协议明拒(有错误回执)才真抛。
async function openChannel(field) {
  let lastError = null;
  for (let attempt = 0; attempt < 10; ++attempt) {
    const ws = new WsClient(field.port, field.cookie);
    await ws.connect();
    try {
      const init = await ws.request('initialize', { clientName: 'assistant-e2e' });
      if (init.error) {
        throw new InitializeRejected(init.error);
      }
      ws.initializeResult = init.result;
      ws.send({ method: 'initialized' });
      return ws;
    } catch (error) {
      const occupied = ws.events.some((event) => event.method === 'assistant/connection/occupied');
      ws.close();
      lastError = error;
      if (error instanceof InitializeRejected) {
        throw error;  // 协议明确拒绝:重试无意义
      }
      if (!occupied && attempt >= 2) {
        // 前两把无条件退避(收线时序的窄窗),再往后没通报还断线就不是
        // 占用竞态了,如实抛。
        throw error;
      }
      await sleep(400);
    }
  }
  throw lastError || new Error('openChannel 重试撞满');
}

async function scene1_start(assistant) {
  console.log('幕1 启动:监听就绪才打印 URL');
  const url = await assistant.start();
  ok('启动打印了可复制的 URL(含一次性凭据)', !!url, assistant.stderrTail);
  return url;
}

async function scene2_authGate(url) {
  console.log('幕2 认证门:healthz/静态/交换/重放/伪造 Origin');
  const port = Number(/127\.0\.0\.1:(\d+)/.exec(url)[1]);

  const health = await httpOnce(port, 'GET', '/healthz');
  ok('healthz 200 且只回身份', health.status === 200 &&
    JSON.parse(health.body).service === 'lubancode-assistant');
  ok('healthz 不泄控制凭据', health.body.indexOf('controlSecret') === -1);

  const bare = await httpOnce(port, 'GET', '/');
  ok('首次访问可加载页面壳', bare.status === 200 && bare.body.indexOf('assistant_app.js') !== -1);
  for (const asset of ['/assistant.css', '/assistant_core.js', '/assistant_app.js']) {
    const response = await httpOnce(port, 'GET', asset);
    ok('首次访问可加载 ' + asset, response.status === 200 && response.body.length > 0);
  }
  const privateArtifact = await httpOnce(port, 'GET', '/artifact/private.png');
  ok('未认证仍不能读取 artifact', privateArtifact.status === 401);

  const fragment = /#b=([0-9a-f]+)/.exec(url)[1];
  const exchange = await httpOnce(port, 'POST', '/auth/exchange', fragment);
  ok('bootstrap 交换 204', exchange.status === 204 || exchange.status === 200);
  const setCookie = (exchange.headers['set-cookie'] || []).join('\n');
  ok('Set-Cookie HttpOnly + SameSite=Strict',
    setCookie.indexOf('HttpOnly') !== -1 && setCookie.indexOf('SameSite=Strict') !== -1, setCookie);
  const cookie = /lubancode_assistant_session=([^;\s]+)/.exec(setCookie)[1];

  const replay = await httpOnce(port, 'POST', '/auth/exchange', fragment);
  ok('bootstrap 重放 403(防重放)', replay.status === 403);

  const badOrigin = await httpOnce(port, 'GET', '/', undefined, {
    Cookie: 'lubancode_assistant_session=' + cookie,
    Origin: 'http://evil.example.com',
  });
  ok('伪造 Origin 403', badOrigin.status === 403);

  const authed = await httpOnce(port, 'GET', '/', undefined, {
    Cookie: 'lubancode_assistant_session=' + cookie,
  });
  ok('静态有 cookie 200(页面字节)', authed.status === 200 && authed.body.indexOf('LubanCode 助理') !== -1);
  ok('CSP 头在场', (authed.headers['content-security-policy'] || '') !== '');

  const notListed = await httpOnce(port, 'GET', '/run_e2e.js', undefined, {
    Cookie: 'lubancode_assistant_session=' + cookie,
  });
  ok('manifest 外文件 404(白名单墙)', notListed.status === 404);

  return { port: port, cookie: cookie };
}

async function scene3_chat(field, backend) {
  console.log('幕3 聊天链路:initialize → 首配模型 → 对话 → 幂等重发零重跑');
  const ws = await openChannel(field);
  const init = { result: ws.initializeResult };
  ok('握手钉 1.3', init.result && init.result.protocolVersion === '1.3');
  ok('能力声明是助理模式(detached)',
    init.result && init.result.capabilities &&
    init.result.capabilities.mode === 'assistant' &&
    init.result.capabilities.workLifetime === 'detached');
  ok('助理方法面已声明',
    init.result.capabilities.methods.indexOf('config/model/set') !== -1);
  ws.send({ method: 'initialized' });

  const before = await ws.request('config/status', {});
  ok('首启未配置(configured=false)', before.result && before.result.configured === false);
  ok('状态投影零密钥', JSON.stringify(before.result).indexOf('test-key-e2e') === -1);

  const saved = await ws.request('config/model/set', {
    wire: 'anthropic',
    baseUrl: 'http://127.0.0.1:' + backend.port + '/',
    apiKey: 'test-key-e2e',
    model: 'fake-model',
  });
  ok('config/model/set 保存成功', !saved.error && saved.result && saved.result.saved === true,
    JSON.stringify(saved));
  ok('保存回执不回显密钥', JSON.stringify(saved).indexOf('test-key-e2e') === -1);

  const after = await ws.request('config/status', {});
  ok('保存后 configured=true 且密钥只报来源',
    after.result.configured === true && after.result.apiKeySource === 'inline' &&
    JSON.stringify(after.result).indexOf('test-key-e2e') === -1);

  const started = await ws.request('thread/start', { clientOperationId: 'CREATE-1' });
  const threadId = started.result && started.result.threadId;
  ok('thread/start 开场', !!threadId, JSON.stringify(started));

  const modelCallsBefore = backend.requests.length;
  const accepted = await ws.request('turn/start', {
    threadId: threadId, text: '第一句', clientOperationId: 'OP-1',
  });
  ok('turn/start 受理即回(带 turnId/operationId)',
    accepted.result && !!accepted.result.turnId && !!accepted.result.operationId);
  const completed = await ws.waitForEvent('turn/completed', (params) => params.threadId === threadId);
  ok('收到 turn/completed 终态', !!completed && completed.params.status === 'success');

  const resent = await ws.request('turn/start', {
    threadId: threadId, text: '第一句', clientOperationId: 'OP-1',
  });
  await sleep(400);
  ok('同键重发零重跑(模型恰好一次)',
    backend.requests.length === modelCallsBefore + 1 && !resent.error,
    '模型调用 ' + backend.requests.length + ' 次(基线 ' + modelCallsBefore + ')');

  return { ws: ws, threadId: threadId };
}

async function scene4_refreshRestore(field, chat) {
  console.log('幕4 刷新恢复:断开 → 新连接 → thread/read 找回两轮正文');
  chat.ws.close();
  await sleep(200);
  const ws2 = await openChannel(field);

  const read = await ws2.request('thread/read', { threadId: chat.threadId, lastSeq: 0 });
  const items = (read.result && read.result.items) || [];
  const texts = [];
  for (const item of items) {
    for (const block of item.content || []) {
      if (block.type === 'text') {
        texts.push((item.role === 'user' ? 'U:' : 'A:') + block.text);
      }
    }
  }
  const joined = texts.join('|');
  ok('恢复出用户问句', joined.indexOf('U:第一句') !== -1, joined);
  ok('恢复出助理答句', joined.indexOf('假后端的回话') !== -1, joined);
  ws2.close();
}

async function scene5_detached(field, backend, chat) {
  console.log('幕5 断线合同:关 WS 后已受理回合照跑到终态');
  backend.mode = 'hold';
  const modelCallsBefore = backend.requests.length;
  const ws = await openChannel(field);

  const accepted = await ws.request('turn/start', {
    threadId: chat.threadId, text: '关页之后还跑吗', clientOperationId: 'OP-2',
  });
  ok('hold 模式下 turn/start 仍受理', accepted.result && !!accepted.result.turnId);
  // 关页:硬断(只撤订阅,不取消工作——W0 合同)。
  ws.close();
  await sleep(400);
  ok('断线期间回合还在跑(模型请求已发未收场)',
    backend.requests.length === modelCallsBefore + 1 && backend.held.length >= 1);
  backend.mode = 'reply';
  backend.release();
  // 重连,领域账核对终态(事件可能错过,账不会)。
  const ws2 = await openChannel(field);
  let final = null;
  for (let i = 0; i < 100 && !final; ++i) {
    const read = await ws2.request('operation/read', {
      threadId: chat.threadId, clientOperationId: 'OP-2',
    });
    if (read.result && read.result.status === 'final') {
      final = read.result;
      break;
    }
    await sleep(100);
  }
  ok('operation/read 按原键回 final(关页后任务跑到终态)', !!final, JSON.stringify(final));
  ok('那次模型请求没有被重跑', backend.requests.length === modelCallsBefore + 1);

  // 单控制连接 + 显式接管(§六):ws2 持着控制连接,第三条连接收占用
  // 通报;带 takeover=1 的第四条接管,ws2 被换下。
  const ws3 = new WsClient(field.port, field.cookie);
  await ws3.connect();
  const occupied = await ws3.waitForEvent('assistant/connection/occupied', null, 5000);
  ok('第二页收占用通报(不吊着等)', !!occupied);
  ws3.close();
  const ws4 = new WsClient(field.port, field.cookie, /*takeover=*/true);
  await ws4.connect();
  await ws4.request('initialize', { clientName: 'assistant-e2e' });
  ws4.send({ method: 'initialized' });
  ok('接管连接完成握手', true);
  for (let i = 0; i < 50 && !ws2.closed; ++i) {
    await sleep(50);
  }
  ok('被接管的旧连接被换下(关闭)', ws2.closed);
  ws2.close();
  ws4.close();
}

async function scene6_duplicateAndPorts(binary, root, field, firstExited) {
  console.log('幕6 重复启动/端口冲突/停助理');

  // 重复启动:同 profile 第二个实例——退码 2,不杀原进程,只开旧实例页面。
  const dup = new AssistantProcess(binary, root, 'e2e');
  const dupUrl = await dup.start();
  const exit = await dup.exited;
  ok('重复启动拿到旧实例的新页面地址', !!dupUrl, dup.stderrTail);
  ok('重复启动退码 2', exit.code === 2, JSON.stringify(exit));
  ok('重复启动报了已在运行', dup.stderrTail.indexOf('已在运行') !== -1, dup.stderrTail);
  const healthAgain = await httpOnce(field.port, 'GET', '/healthz');
  ok('原实例仍健康(没被杀)', healthAgain.status === 200);

  // 端口冲突:占一个端口,指定它启动——准确报错非零退出。
  const squatter = net.createServer();
  await new Promise((resolve) => squatter.listen(0, '127.0.0.1', resolve));
  const takenPort = squatter.address().port;
  const clash = new AssistantProcess(binary, makeTempRoot('clash'), 'clash',
    ['--port', String(takenPort)]);
  await clash.start();
  const clashExit = await clash.exited;
  ok('端口被占非零退出', clashExit.code !== 0 && clashExit.code !== null, JSON.stringify(clashExit));
  ok('报错点名端口且说明不偷换', clash.stderrTail.indexOf(String(takenPort)) !== -1 &&
    clash.stderrTail.indexOf('不偷偷换端口') !== -1, clash.stderrTail);
  squatter.close();

  // 停助理:shutdown → 退出码 0;锁释放后可重启。
  const ws = await openChannel(field);
  const shutdownReply = await ws.request('shutdown', {});
  ok('shutdown 应答', !shutdownReply.error, JSON.stringify(shutdownReply));
  const firstExit = await firstExited;
  ok('停止助理后进程退码 0', firstExit.code === 0, JSON.stringify(firstExit));

  const reborn = new AssistantProcess(binary, root, 'e2e');
  const rebornUrl = await reborn.start();
  ok('锁释放后同 profile 可重启', !!rebornUrl, reborn.stderrTail);
  reborn.stop();
  await reborn.exited;
}

// ---------------------------------------------------------------------------
// W2 幕:任务/结果/审批/补账
// ---------------------------------------------------------------------------

// 幕7 任务全链:建任务 → 断线 → 任务完成 → 重连补账 → 查结果。
// 断线期间的事件不丢(服务端事件账),重连按游标补齐,不重复不丢。
async function scene7_tasks(field, backend) {
  console.log('幕7 任务全链:建任务 → 断线 → 完成 → 重连补账 → 查结果');
  const ws = await openChannel(field);
  ok('能力声明带任务/审批方法',
    ws.initializeResult.capabilities.methods.indexOf('task/create') !== -1 &&
    ws.initializeResult.capabilities.methods.indexOf('approval/respond') !== -1 &&
    ws.initializeResult.capabilities.methods.indexOf('assistant/events/read') !== -1);

  const status = await ws.request('assistant/status', {});
  ok('任务面可用(automation.available)', status.result && status.result.automation &&
    status.result.automation.available === true, JSON.stringify(status.result && status.result.automation));
  const bootId = status.result.bootId;

  // 事件游标基线(空账也回形状)。
  const base = await ws.request('assistant/events/read', { bootId: bootId, lastSeq: 0 });
  ok('events/read 回形状(bootId/seq)',
    base.result && base.result.bootId === bootId && Number.isFinite(base.result.currentSeq));

  const modelCallsBefore = backend.requests.length;
  const created = await ws.request('task/create', {
    prompt: '任务:报告仓库当前状态', clientOperationId: 'TASK-1',
  });
  ok('task/create 受理即回(jobId/occurrenceId)',
    created.result && created.result.jobId && created.result.occurrenceId, JSON.stringify(created));
  const jobId = created.result.jobId;

  // 等首枚任务事件(同步泵可能一拍内跑完 claim→执行→结算,事件面按
  // 状态变迁如实发;这里只钉"事件的 jobId 对上、带服务端游标")。
  const firstTaskEvent = await ws.waitForEvent('assistant/task/event',
    (p) => p.jobId === jobId, 15000);
  ok('实时收到任务事件(带服务端游标)', !!firstTaskEvent &&
    Number.isFinite(firstTaskEvent.params.seq), JSON.stringify(firstTaskEvent && firstTaskEvent.params));
  // 游标推进按页面真实语义:实时见过的每枚都推进(前端 noteEventSeq),
  // 这里取实时流里该 jobId 任务事件的最大 seq——快机器上 settled 可能在
  // 断线前就送达,游标已越过;慢机器上 settled 落在断线窗里,靠补账。
  await sleep(300);  // 让同批事件到齐再取游标
  let seenSeq = firstTaskEvent ? firstTaskEvent.params.seq : 0;
  const liveSeqs = [];
  for (const event of ws.events) {
    if (event.method === 'assistant/task/event' && (event.params || {}).jobId === jobId) {
      liveSeqs.push(event.params.seq);
      if (event.params.seq > seenSeq) seenSeq = event.params.seq;
    }
  }

  // 关页:断线期间任务照跑(§八:浏览器不是调度器)。
  ws.close();
  await sleep(600);
  ok('断线期间模型请求已发(任务在跑)', backend.requests.length >= modelCallsBefore + 1);

  // 等任务结算落账(没连接也要完成——进程内泵自转;结算判定走重连后的
  // 领域账,不猜时序)。
  await sleep(2000);

  // 重连:按 (bootId, seenSeq) 补账——断线窗口里的 settled 事件从游标后到。
  const ws2 = await openChannel(field);
  const caught = await ws2.request('assistant/events/read', { bootId: bootId, lastSeq: seenSeq });
  const caughtEvents = (caught.result && caught.result.events) || [];
  ok('补账回增量(不重发已见)',
    caught.result && caught.result.reset === false &&
    caughtEvents.every((e) => e.seq > seenSeq),
    'seenSeq=' + seenSeq + ' live=' + JSON.stringify(liveSeqs) +
    ' caught=' + JSON.stringify(caught.result));
  // 两路合并(实时流 + 补账)核对 settled:快机器全在实时,慢机器在补账
  // ——不丢的判据是两路至少一路有;不重复的判据在下一枚(两路无交集)。
  const settledLive = ws.events.find((event) =>
    event.method === 'assistant/task/event' && (event.params || {}).jobId === jobId &&
    event.params.state === 'settled');
  const settledCaught = caughtEvents.find((e) =>
    e.method === 'assistant/task/event' && e.params.jobId === jobId && e.params.state === 'settled');
  ok('settled 事件两路可达(实时或补账,不丢)', !!settledLive || !!settledCaught,
    'live=' + (settledLive ? 'yes' : 'no') + ' caught=' + (settledCaught ? 'yes' : 'no') +
    ' caughtSeqs=' + JSON.stringify(caughtEvents.map((e) => e.seq)));
  const settledParams = (settledCaught || settledLive || {}).params;
  ok('settled 带结果口径(outcome=succeeded)',
    !!settledParams && settledParams.outcome === 'succeeded', JSON.stringify(settledParams));
  // 恰好性:补账事件 seq 不重复,且与实时见过的 seq 不重叠(不重发)。
  const seqs = caughtEvents.map((e) => e.seq);
  const overlap = seqs.filter((seq) => liveSeqs.indexOf(seq) !== -1);
  ok('补账不重发实时已见(seq 无交集、不重复)',
    seqs.length === new Set(seqs).size && overlap.length === 0,
    'live=' + JSON.stringify(liveSeqs) + ' caught=' + JSON.stringify(seqs));

  // 结果面:task/read 查终态结果(V1 的 out/<deliveryId>.txt 与冻结正文)。
  let read = null;
  for (let i = 0; i < 50; ++i) {
    read = await ws2.request('task/read', { jobId: jobId });
    if (read.result && read.result.occurrences && read.result.occurrences.length > 0 &&
        read.result.occurrences[0].state === 'settled') {
      break;
    }
    await sleep(100);
  }
  const occurrence = read.result && read.result.occurrences && read.result.occurrences[0];
  ok('task/read 回结算的 occurrence', !!occurrence && occurrence.state === 'settled',
    JSON.stringify(read.result));
  if (occurrence && occurrence.state === 'settled' && occurrence.outcome !== 'succeeded') {
    console.log('  (诊断) occurrence 终态非 succeeded: ' + JSON.stringify(occurrence));
  }
  ok('occurrence 带结果(delivered + 冻结正文)',
    !!occurrence && occurrence.result && occurrence.result.deliveryState === 'delivered' &&
    String(occurrence.result.replyText || '').indexOf('假后端的回话') !== -1,
    JSON.stringify(occurrence && occurrence.result));
  ok('结果引用发布文件(out/<id>.txt)',
    !!occurrence && occurrence.result &&
    /delivery\/out\/dl-[0-9a-f]+\.txt$/.test(occurrence.result.publishedPath || ''),
    occurrence && occurrence.result && occurrence.result.publishedPath);
  ws2.close();
  return { jobId: jobId, bootId: bootId };
}

// 幕8 幂等:同 clientOperationId 双提交,恰好一个任务、模型恰好一次。
async function scene8_idempotent(field, backend) {
  console.log('幕8 幂等:同键双提交不重复执行');
  const ws = await openChannel(field);
  const modelCallsBefore = backend.requests.length;
  const first = await ws.request('task/create', {
    prompt: '幂等任务:再说一遍状态', clientOperationId: 'TASK-IDEM',
  });
  ok('首次提交受理', first.result && !!first.result.jobId);
  const jobId = first.result.jobId;

  // 等结算。
  let settled = false;
  let settledDetail = '';
  for (let i = 0; i < 150 && !settled; ++i) {
    const read = await ws.request('task/read', { jobId: jobId });
    if (read.result && read.result.occurrences && read.result.occurrences[0] &&
        read.result.occurrences[0].state === 'settled') {
      settled = true;
      settledDetail = JSON.stringify(read.result.occurrences[0]);
    } else {
      await sleep(100);
    }
  }
  ok('首次任务结算', settled, settledDetail);

  // 同键再交:回原受理(duplicate),不再执行。
  const second = await ws.request('task/create', {
    prompt: '幂等任务:再说一遍状态', clientOperationId: 'TASK-IDEM',
  });
  ok('同键重发回原任务(duplicate=true)',
    second.result && second.result.duplicate === true && second.result.jobId === jobId,
    JSON.stringify(second.result));
  await sleep(800);

  const listed = await ws.request('task/list', {});
  const same = (listed.result.tasks || []).filter((t) => t.prompt.indexOf('幂等任务') !== -1);
  ok('任务恰好一个', same.length === 1, JSON.stringify(same.length));
  ok('模型恰好一次(重发零重跑)',
    backend.requests.length === modelCallsBefore + 1,
    '模型调用 ' + backend.requests.length + ' 次(基线 ' + modelCallsBefore + ')');
  ws.close();
}

// 幕9 审批:超时默认拒绝(工具零执行);批准放行(工具执行);stale 如实回。
async function scene9_approvals(field, backend, root) {
  console.log('幕9 审批:超时拒绝不执行工具;批准放行;stale 如实');
  // 路径用正斜杠(嵌进 prompt → 假后端正则提取 → tool_use input 的
  // JSON 转义链上不生歧义;Windows 侧文件系统照收正斜杠)。
  const declinedPath = path.join(root, 'approval-declined.txt').replace(/\\/g, '/');
  const acceptedPath = path.join(root, 'approval-accepted.txt').replace(/\\/g, '/');
  backend.toolMode = true;

  // -- 超时路:不答复 → 3 秒后按拒绝收口,write_file 不执行。
  const ws = await openChannel(field);
  const timeoutJob = await ws.request('task/create', {
    prompt: '请写文件到 ' + declinedPath, clientOperationId: 'TASK-APPRO-TIMEOUT',
  });
  ok('审批任务受理', timeoutJob.result && !!timeoutJob.result.jobId, JSON.stringify(timeoutJob));
  if (!timeoutJob.result || !timeoutJob.result.jobId) {
    backend.toolMode = false;
    ws.close();
    return;  // 受理没成,后续无从验;如实留在败项里
  }
  const request = await ws.waitForEvent('assistant/approval/request',
    (p) => p.jobId === timeoutJob.result.jobId, 15000);
  ok('审批请求推到页面(带任务归属与工具名)', !!request &&
    request.params.toolName === 'write_file' && request.params.jobId === timeoutJob.result.jobId,
    JSON.stringify(request && request.params));
  // 不答复,等超时收口。
  const resolvedTimeout = await ws.waitForEvent('assistant/approval/resolved',
    (p) => p.requestId === request.params.requestId && p.outcome === 'timeout_declined', 15000);
  ok('超时按拒绝收口(timeout_declined)', !!resolvedTimeout, JSON.stringify(resolvedTimeout));

  let timeoutOutcome = null;
  // 串行泵:审批窗(3s)+ 两轮模型 + 结算,慢机器上宽放等待。
  for (let i = 0; i < 300 && !timeoutOutcome; ++i) {
    const read = await ws.request('task/read', { jobId: timeoutJob.result.jobId });
    if (read.result && read.result.occurrences && read.result.occurrences[0] &&
        read.result.occurrences[0].state === 'settled') {
      timeoutOutcome = read.result.occurrences[0];
    } else {
      await sleep(100);
    }
  }
  ok('超时路任务结算(工具未执行,文件不在)',
    !!timeoutOutcome && !fs.existsSync(declinedPath),
    JSON.stringify(timeoutOutcome));

  // -- 批准路:答复回灌 → 工具执行 → 文件落地。
  const acceptJob = await ws.request('task/create', {
    prompt: '请写文件到 ' + acceptedPath, clientOperationId: 'TASK-APPRO-ACCEPT',
  });
  ok('批准路任务受理', acceptJob.result && !!acceptJob.result.jobId, JSON.stringify(acceptJob));
  if (!acceptJob.result || !acceptJob.result.jobId) {
    backend.toolMode = false;
    ws.close();
    return;
  }
  const acceptRequest = await ws.waitForEvent('assistant/approval/request',
    (p) => p.jobId === acceptJob.result.jobId, 15000);
  ok('第二个审批请求推到页面', !!acceptRequest);
  const respond = await ws.request('approval/respond', {
    requestId: acceptRequest.params.requestId, decision: 'accept',
  });
  ok('批准回执 resolved=true', respond.result && respond.result.resolved === true,
    JSON.stringify(respond));
  let acceptOutcome = null;
  for (let i = 0; i < 300 && !acceptOutcome; ++i) {
    const read = await ws.request('task/read', { jobId: acceptJob.result.jobId });
    if (read.result && read.result.occurrences && read.result.occurrences[0] &&
        read.result.occurrences[0].state === 'settled') {
      acceptOutcome = read.result.occurrences[0];
    } else {
      await sleep(100);
    }
  }
  ok('批准路任务结算且成功', !!acceptOutcome && acceptOutcome.outcome === 'succeeded',
    JSON.stringify(acceptOutcome));
  ok('批准后工具真执行(文件落地)',
    fs.existsSync(acceptedPath) && fs.readFileSync(acceptedPath, 'utf8').indexOf('审批放行后写下的内容') !== -1);

  // -- stale:已 resolved 的审批再答复,如实回 resolved=false。
  const stale = await ws.request('approval/respond', {
    requestId: acceptRequest.params.requestId, decision: 'decline',
  });
  ok('迟到答复回 stale(不冒充已答)',
    stale.result && stale.result.resolved === false && stale.result.reason === 'stale_request_id',
    JSON.stringify(stale.result));

  // -- 补账面:悬着的审批重连后仍可发现(approval/list)。
  const pendingList = await ws.request('approval/list', {});
  ok('approval/list 回形状', pendingList.result && Array.isArray(pendingList.result.pending));
  backend.toolMode = false;
  ws.close();
}

// 幕10(W3/W4):周期任务(interval)→ 暂停 → 恢复 → run-now → 取消;
// 坏 cron 明拒;渠道/服务只读面。
async function scene10_recurringAndFaces(field, backend) {
  console.log('幕10 周期任务:暂停/恢复/run-now;渠道与服务只读面');
  const ws = await openChannel(field);
  const methods = (ws.initializeResult.capabilities.methods || []);
  ok('能力声明带 W3/W4 方法(task/pause、channel/list、gateway/service/status)',
    methods.indexOf('task/pause') !== -1 && methods.indexOf('task/resume') !== -1 &&
    methods.indexOf('channel/list') !== -1 && methods.indexOf('channel/status') !== -1 &&
    methods.indexOf('channel/pairing/respond') !== -1 &&
    methods.indexOf('gateway/service/status') !== -1,
    JSON.stringify(methods));

  // -- 坏规格在方法面明拒不猜(七字段 cron),不落命令。
  const bad = await ws.request('task/create', {
    prompt: '坏 cron', clientOperationId: 'TASK-BADCRON', cronExpr: '0 0 * * * *',
  });
  ok('坏 cron(六字段)明拒', !!bad.error && bad.error.code === -32602,
    JSON.stringify(bad.error || bad.result));
  const badTz = await ws.request('task/create', {
    prompt: '坏时区', clientOperationId: 'TASK-BADTZ', cronExpr: '*/5 * * * *',
    timezone: 'Mars/Olympus',
  });
  ok('认不得的时区明拒', !!badTz.error && badTz.error.code === -32602,
    JSON.stringify(badTz.error || badTz.result));

  // -- 周期任务全链:interval 3 秒 → 首拍执行 → 暂停(不再拍)→ run-now
  // (手动触发)→ 恢复 → 取消收尾。
  const created = await ws.request('task/create', {
    prompt: '周期任务:三秒一拍盯状态', clientOperationId: 'TASK-RECUR-1',
    intervalSeconds: 3, misfirePolicy: 'skip',
  });
  ok('周期任务受理(带 schedule 投影)',
    created.result && created.result.jobId && created.result.schedule &&
    created.result.schedule.kind === 'interval' &&
    created.result.schedule.intervalSeconds === 3 &&
    Number.isFinite(created.result.schedule.nextDueMs),
    JSON.stringify(created.result));
  if (!created.result || !created.result.jobId) {
    ws.close();
    return;
  }
  const jobId = created.result.jobId;

  // 等首拍结算(领域账核对,不猜时序)。
  let firstSettled = null;
  for (let i = 0; i < 150 && !firstSettled; ++i) {
    const read = await ws.request('task/read', { jobId: jobId });
    const occurrence = read.result && read.result.occurrences && read.result.occurrences[0];
    if (occurrence && occurrence.state === 'settled') {
      firstSettled = occurrence;
    } else {
      await sleep(100);
    }
  }
  ok('周期任务首拍按计划执行(结算)', !!firstSettled, JSON.stringify(firstSettled));

  // 暂停:CAS 落账,state=paused。
  const revision = created.result.revision;
  const paused = await ws.request('task/pause', {
    jobId: jobId, expectedRevision: revision, clientOperationId: 'TASK-RECUR-PAUSE',
  });
  ok('task/pause 落账(state=paused)', paused.result && paused.result.state === 'paused',
    JSON.stringify(paused));
  await sleep(4000);  // 过一个周期(3s)再放余量
  const readWhilePaused = await ws.request('task/read', { jobId: jobId });
  const pausedOccurrences = (readWhilePaused.result && readWhilePaused.result.occurrences) || [];
  ok('暂停期间不生成新拍(occurrence 不增)', pausedOccurrences.length === 1,
    'count=' + pausedOccurrences.length);

  // 恢复 → run-now(手动触发一次;V2 语义:paused 的 occurrence 不认领,
  // 手动跑也走 active 面)→ 取消收尾。
  const resumed = await ws.request('task/resume', {
    jobId: jobId, expectedRevision: revision, clientOperationId: 'TASK-RECUR-RESUME',
  });
  ok('task/resume 落账(state=active)', resumed.result && resumed.result.state === 'active',
    JSON.stringify(resumed));
  const runNow = await ws.request('task/run-now', {
    jobId: jobId, clientOperationId: 'TASK-RECUR-RUNNOW',
  });
  ok('run-now 受理(带 occurrenceId)', runNow.result && !!runNow.result.occurrenceId,
    JSON.stringify(runNow));
  let runNowSettled = false;
  for (let i = 0; i < 150 && !runNowSettled; ++i) {
    const read = await ws.request('task/read', { jobId: jobId });
    const occurrences = (read.result && read.result.occurrences) || [];
    const target = occurrences.find(function (o) {
      return o.occurrenceId === (runNow.result && runNow.result.occurrenceId);
    });
    if (target && target.state === 'settled') {
      runNowSettled = true;
    } else {
      await sleep(100);
    }
  }
  ok('run-now 的 occurrence 结算', runNowSettled);
  const cancelled = await ws.request('task/cancel', {
    jobId: jobId, expectedRevision: revision, clientOperationId: 'TASK-RECUR-CANCEL',
  });
  ok('周期任务取消收尾', cancelled.result && cancelled.result.state === 'cancelled',
    JSON.stringify(cancelled));

  // -- W3 渠道/服务只读面:空配置如实,零密钥。
  const channels = await ws.request('channel/list', {});
  ok('channel/list 回形状(空配置 accounts 空 + 指引)',
    channels.result && Array.isArray(channels.result.accounts) &&
    channels.result.accounts.length === 0 &&
    String(channels.result.credentialHint || '').indexOf('不在网页录入') !== -1,
    JSON.stringify(channels.result));
  const channelStatus = await ws.request('channel/status', {
    channelId: 'qqbot', accountId: 'main',
  });
  ok('channel/status 未配置账号如实(第一步卡)',
    channelStatus.result && channelStatus.result.fourState &&
    channelStatus.result.fourState.config_saved === false,
    JSON.stringify(channelStatus.result));
  const pairing = await ws.request('channel/pairing/respond', {
    channelId: 'qqbot', accountId: 'main', token: 'ABCD2345', action: 'approve',
  });
  // 不冒充批准的两种如实形状:没有持锁 gateway → 明拒(gateway.not_running);
  // 本助理任务面持锁(与 gateway 同一把单写者锁)→ 命令投出但没渠道消费,
  // 如实报"没有回执"。两种都不是成功回执。
  const pairingErrorText = JSON.stringify(pairing.error || {});
  ok('配对转发不冒充批准(明拒或如实报无回执)',
    !!pairing.error &&
    (pairingErrorText.indexOf('gateway.not_running') !== -1 ||
      pairingErrorText.indexOf('没有回执') !== -1),
    pairingErrorText);
  const service = await ws.request('gateway/service/status', {});
  ok('gateway/service/status 只读投影(未安装如实)',
    service.result && service.result.installed === false &&
    service.result.gatewayInstance && service.result.gatewayInstance.state === 'running',
    JSON.stringify(service.result));
  ws.close();
}

// ---------------------------------------------------------------------------
// 纯内核单测(零 C++ 构建依赖;覆盖安全 Markdown/代码块/审批卡/检索/状态 reducer)
// ---------------------------------------------------------------------------

function runCoreUnitTests() {
  console.log('内核单测:安全 Markdown / 代码块 / 审批卡片 / 会话筛选 / 节点与任务 reducer');
  const core = require('./assistant_core.js');

  // 1. HTML 转义与 XSS 防护
  const xssPayload = '<script>alert("xss")</script><img src=x onerror=\'alert(1)\'>';
  const escaped = core.escapeHtml(xssPayload);
  ok('escapeHtml 转义尖括号与引号',
    escaped.indexOf('<script>') === -1 &&
    escaped.indexOf('<img') === -1 &&
    escaped.indexOf('&lt;script&gt;') !== -1 &&
    escaped.indexOf('&quot;xss&quot;') !== -1 &&
    escaped.indexOf('&#39;') !== -1, escaped);

  const mdXss = core.renderSafeMarkdownHtml(
    '你好 <script>alert(1)</script> [点我](javascript:alert(2)) [图](data:text/html,<svg>) [文档](/docs/readme)'
  );
  ok('renderSafeMarkdownHtml 中和 script 与危险协议',
    mdXss.indexOf('<script>') === -1 &&
    mdXss.indexOf('javascript:') === -1 &&
    mdXss.indexOf('data:text/html') === -1 &&
    mdXss.indexOf('&lt;script&gt;') !== -1 &&
    mdXss.indexOf('href="/docs/readme"') !== -1, mdXss);

  // 2. 块级与行内 Markdown + 代码块(含流式未闭合代码块)
  const mdSample = [
    '# 标题一',
    '这是 **粗体**、*斜体*、***粗斜***、~~删除~~ 与 `inline_code`。',
    '',
    '- 项 A',
    '  - 子项 A1',
    '- 项 B',
    '',
    '1. 第一步',
    '2. 第二步',
    '',
    '> 引用内容',
    '',
    '```cpp',
    'int main() { return x < 1 ? 0 : 1; }',
    '```',
  ].join('\n');
  const rendered = core.renderSafeMarkdownHtml(mdSample);
  ok('Markdown 渲染标题/粗体/斜体/删除线/行内代码',
    rendered.indexOf('<h1>标题一</h1>') !== -1 &&
    rendered.indexOf('<strong>粗体</strong>') !== -1 &&
    rendered.indexOf('<em>斜体</em>') !== -1 &&
    rendered.indexOf('<strong><em>粗斜</em></strong>') !== -1 &&
    rendered.indexOf('<del>删除</del>') !== -1 &&
    rendered.indexOf('<code>inline_code</code>') !== -1, rendered);
  ok('Markdown 渲染列表/引用/缩进子项',
    rendered.indexOf('<ul>') !== -1 &&
    rendered.indexOf('class="md-indent-1"') !== -1 &&
    rendered.indexOf('<ol>') !== -1 &&
    rendered.indexOf('<blockquote>引用内容</blockquote>') !== -1, rendered);
  ok('Markdown 围栏代码块带语言徽标且转义内部 HTML',
    rendered.indexOf('data-lang="cpp"') !== -1 &&
    rendered.indexOf('<span class="md-lang">cpp</span>') !== -1 &&
    rendered.indexOf('x &lt; 1') !== -1, rendered);

  const streamingBlocks = core.parseMarkdownBlocks('前文\n```python\nprint("hi")');
  ok('流式未闭合代码块可安全解析为 code_block',
    streamingBlocks.length === 2 &&
    streamingBlocks[1].type === 'code_block' &&
    streamingBlocks[1].lang === 'python' &&
    streamingBlocks[1].closed === false &&
    streamingBlocks[1].code === 'print("hi")', JSON.stringify(streamingBlocks));

  // 3. 会话检索与相对时间
  const sampleThreads = [
    { threadId: 't-100', title: '修复 CMake 构建', firstUserText: '看下 windows CI', cwd: '/repo/a' },
    { threadId: 't-200', title: '设计 Web UI', firstUserText: 'ChatGPT 风格布局', cwd: '/repo/b' },
    { threadId: 't-300', title: '数据库迁移', firstUserText: 'SQLite WAL 调优', cwd: '/repo/c' },
  ];
  ok('filterThreads 空查询保留全量', core.filterThreads(sampleThreads, '').length === 3);
  ok('filterThreads 按标题/首句/ID 大小写不敏感筛选',
    core.filterThreads(sampleThreads, 'chatgpt').length === 1 &&
    core.filterThreads(sampleThreads, 'cmake').length === 1 &&
    core.filterThreads(sampleThreads, 't-300').length === 1 &&
    core.filterThreads(sampleThreads, '不存在的词').length === 0);

  const now = 1700000000000;
  ok('formatRelativeTime 覆盖刚刚/分钟/小时/天',
    core.formatRelativeTime(now - 20000, now) === '刚刚' &&
    core.formatRelativeTime(now - 5 * 60000, now) === '5 分钟前' &&
    core.formatRelativeTime(now - 3 * 3600000, now) === '3 小时前' &&
    core.formatRelativeTime(now - 2 * 86400000, now) === '2 天前');

  // 4. 工具元数据与输出预览截断
  const toolMeta = core.extractToolMeta({
    tool: 'run_command',
    status: 'done',
    durationMs: 2350,
    exitCode: 0,
    input: { cmd: 'ls' },
    result: 'ok\nline2',
  });
  ok('extractToolMeta 提取状态/耗时/退出码',
    toolMeta.toolName === 'run_command' &&
    toolMeta.status === 'done' &&
    toolMeta.durationLabel === '2.4s' &&
    toolMeta.exitCode === 0, JSON.stringify(toolMeta));

  const longOut = Array.from({ length: 12 }, (_, idx) => 'row-' + (idx + 1)).join('\n');
  const preview = core.splitOutputPreview(longOut, 4, 200);
  ok('splitOutputPreview 正确切分预览与全文',
    preview.truncated === true &&
    preview.totalLines === 12 &&
    preview.preview.split('\n').length === 4 &&
    preview.full === longOut, JSON.stringify(preview));

  // 5. 审批卡片规范化
  const approval = core.normalizeApprovalCard({
    requestId: 'appro-42',
    toolName: 'write_file',
    risk: 'high',
    summary: '写入配置文件',
    inputPreview: '{"path":"a.json"}',
    createdAtMs: now - 5000,
    timeoutMs: 30000,
    localFallback: true,
    jobId: 'job-99',
  }, now);
  ok('normalizeApprovalCard 规范化风险/摘要/指纹/倒计时/本地回退',
    approval.requestId === 'appro-42' &&
    approval.risk === 'high' &&
    approval.riskLabel === '高风险' &&
    approval.summary === '写入配置文件' &&
    approval.argDigest.indexOf('fnv:') === 0 &&
    approval.remainingSeconds === 25 &&
    approval.localFallback === true, JSON.stringify(approval));

  // 6. 节点健康归一化
  ok('normalizeNodeHealth 覆盖五态与 uiSeq',
    core.normalizeNodeHealth({ connected: false, uiSeq: 1 }).state === 'Offline' &&
    core.normalizeNodeHealth({ connected: true, uiSeq: 5 }).state === 'Healthy' &&
    core.normalizeNodeHealth({ connected: true, automationAvailable: false, uiSeq: 6 }).state === 'Degraded' &&
    core.normalizeNodeHealth({ connected: true, turnRunning: true, uiSeq: 7 }).state === 'Busy' &&
    core.normalizeNodeHealth({ connected: false, recovering: true, uiSeq: 8 }).state === 'Recovering' &&
    core.normalizeNodeHealth({ connected: true, uiSeq: 42 }).uiSeq === 42);

  // 7. 任务/实验与 UI 状态 reducer
  let ui = core.createAssistantUiState();
  ui = core.reduceAssistantUiState(ui, {
    method: 'connection/state',
    params: { connected: true, bootId: 'boot-1', uiSeq: 10 },
  });
  ui = core.reduceAssistantUiState(ui, {
    method: 'experiment/event',
    params: { seq: 12, jobId: 'exp-1', title: 'Sweep LR', status: 'running', logsPreview: 'epoch 1' },
  });
  ui = core.reduceAssistantUiState(ui, {
    method: 'assistant/approval/request',
    params: { seq: 13, requestId: 'appro-1', toolName: 'exec_shell', inputPreview: 'rm -rf tmp' },
  });
  ok('reduceAssistantUiState 推进 uiSeq、追踪实验任务与审批',
    ui.uiSeq === 13 &&
    ui.nodeHealth.state === 'Busy' &&
    ui.jobs.length === 1 &&
    ui.jobs[0].kind === 'experiment' &&
    ui.jobs[0].status === 'running' &&
    ui.approvals.length === 1 &&
    ui.approvals[0].risk === 'high', JSON.stringify(ui));

  ui = core.reduceAssistantUiState(ui, {
    method: 'assistant/approval/resolved',
    params: { seq: 14, requestId: 'appro-1', outcome: 'accepted' },
  });
  const afterLog = core.reduceJobState(ui.jobs, { type: 'log', jobId: 'exp-1', line: 'epoch 2' });
  ok('reduceAssistantUiState 收口审批且 reduceJobState 追加日志',
    ui.uiSeq === 14 &&
    ui.approvals.length === 0 &&
    ui.resolvedApprovals.length === 1 &&
    ui.resolvedApprovals[0].outcome === 'accepted' &&
    afterLog[0].logsPreview === 'epoch 1\nepoch 2', JSON.stringify({ ui, afterLog }));

  // 8. 远程节点健康（含 Unreachable 与独立 alive/online/acceptingWork）及 mergeNodeList
  const nodeReady = core.normalizeNodeHealth({
    nodeId: 'gpu-1',
    state: 'online/ready',
    alive: true,
    online: true,
    acceptingWork: true,
    lastContactMs: now - 5000,
    activeWorkers: 1,
    workerConcurrencyLimit: 4,
    activeExperiments: 2,
    uiSeq: 99,
    reasonCode: '',
  });
  const nodeAliveOffline = core.normalizeNodeHealth({
    readiness: {
      state: 'offline',
      alive: true,
      online: false,
      acceptingWork: false,
      lastContactMs: now - 60000,
      activeWorkers: 0,
      workerConcurrencyLimit: 4,
      activeExperiments: 0,
      reasonCode: 'control_disconnected',
    },
    uiSeq: 100,
  });
  const nodeUnreachable = core.normalizeNodeHealth({
    state: 'unreachable',
    alive: false,
    online: false,
    acceptingWork: false,
    reasonCode: 'heartbeat_timeout',
  });
  ok('normalizeNodeHealth 区分五态+Unreachable 并保持 alive/online/acceptingWork 独立',
    nodeReady.state === 'Healthy' &&
    nodeReady.displayState === 'Online/Ready' &&
    nodeReady.alive === true &&
    nodeReady.online === true &&
    nodeReady.acceptingWork === true &&
    nodeReady.activeWorkers === 1 &&
    nodeReady.workerConcurrencyLimit === 4 &&
    nodeReady.activeExperiments === 2 &&
    nodeReady.uiSeq === 99 &&
    nodeAliveOffline.state === 'Offline' &&
    nodeAliveOffline.alive === true &&
    nodeAliveOffline.online === false &&
    nodeAliveOffline.acceptingWork === false &&
    nodeAliveOffline.reasonCode === 'control_disconnected' &&
    nodeUnreachable.state === 'Unreachable' &&
    nodeUnreachable.displayState === 'Unreachable' &&
    nodeUnreachable.reasonCode === 'heartbeat_timeout' &&
    core.normalizeNodeHealth({ state: 'busy' }).state === 'Busy' &&
    core.normalizeNodeHealth({ state: 'degraded' }).state === 'Degraded' &&
    core.normalizeNodeHealth({ state: 'recovering' }).state === 'Recovering',
    JSON.stringify({ nodeReady, nodeAliveOffline, nodeUnreachable }));

  const existingNodes = [
    { nodeId: 'gpu-1', label: 'GPU Node 1', state: 'Healthy', activeWorkers: 1, readiness: { alive: true, online: true, acceptingWork: true } },
    { nodeId: 'cpu-1', label: 'CPU Node 1', state: 'Healthy', activeWorkers: 0 },
  ];
  const mergedNodes = core.mergeNodeList(existingNodes, [
    { nodeId: 'gpu-1', state: 'Busy', activeWorkers: 4, readiness: { acceptingWork: false }, reasonCode: 'at_capacity' },
    { nodeId: 'gpu-2', label: 'GPU Node 2', state: 'Recovering' },
  ]);
  ok('mergeNodeList 按 nodeId 去重、局部更新 readiness 且不修改原数组',
    mergedNodes.length === 3 &&
    existingNodes.length === 2 &&
    existingNodes[0].state === 'Healthy' &&
    mergedNodes[0].label === 'GPU Node 1' &&
    mergedNodes[0].state === 'Busy' &&
    mergedNodes[0].activeWorkers === 4 &&
    mergedNodes[0].readiness.alive === true &&
    mergedNodes[0].readiness.acceptingWork === false &&
    mergedNodes[0].reasonCode === 'at_capacity' &&
    mergedNodes[2].nodeId === 'gpu-2', JSON.stringify(mergedNodes));

  // 9. preview/full 结果规范化与分块校验重组
  const resPreview = core.normalizeToolResultPayload({
    mode: 'preview',
    truncated: true,
    text: 'head...',
    originalBytes: 4096,
    policyVersion: 'pol-1',
  });
  const resFull = core.normalizeToolResultPayload({
    mode: 'full',
    truncated: false,
    text: 'full body',
    originalBytes: 9,
    policyVersion: 'pol-1',
  });
  const resDisabled = core.normalizeToolResultPayload({
    mode: 'full',
    text: 'should not claim full',
    error: { code: -32001, data: { code: 'full_result_sync_disabled' } },
  });
  const resWorkerDisabled = core.normalizeToolResultPayload({
    errorCode: 'worker.full_result_sync_disabled',
  });
  ok('normalizeToolResultPayload 区分 preview / full / full_result_sync_disabled',
    resPreview.mode === 'preview' && resPreview.truncated === true && resPreview.fullDisabled === false &&
    resPreview.originalBytes === 4096 && resPreview.policyVersion === 'pol-1' &&
    resFull.mode === 'full' && resFull.truncated === false && resFull.text === 'full body' &&
    resDisabled.fullDisabled === true && resDisabled.mode === 'preview' &&
    resDisabled.errorCode === 'full_result_sync_disabled' &&
    resWorkerDisabled.fullDisabled === true && resWorkerDisabled.errorCode === 'worker.full_result_sync_disabled',
    JSON.stringify({ resPreview, resFull, resDisabled, resWorkerDisabled }));

  const assembledOk = core.assembleResultChunks([
    { transfer_id: 'tr-1', chunk_index: 0, total_chunks: 2, byte_offset: 0, total_bytes: 11, data: 'hello ' },
    { transfer_id: 'tr-1', chunk_index: 1, total_chunks: 2, byte_offset: 6, total_bytes: 11, data: 'world' },
  ]);
  const assembledCamel = core.assembleResultChunks([
    { transferId: 'tr-2', chunkIndex: 0, totalChunks: 2, data: '你好' },
    { transferId: 'tr-2', chunkIndex: 1, totalChunks: 2, data: '世界' },
  ]);
  const assembledMissing = core.assembleResultChunks([
    { transfer_id: 'tr-1', chunk_index: 0, total_chunks: 2, data: 'only-first' },
  ]);
  const assembledGap = core.assembleResultChunks([
    { transfer_id: 'tr-1', chunk_index: 0, total_chunks: 3, data: 'a' },
    { transfer_id: 'tr-1', chunk_index: 2, total_chunks: 3, data: 'c' },
  ]);
  const assembledMismatch = core.assembleResultChunks([
    { transfer_id: 'tr-1', chunk_index: 0, total_chunks: 2, data: 'a' },
    { transfer_id: 'tr-OTHER', chunk_index: 1, total_chunks: 2, data: 'b' },
  ]);
  const assembledDup = core.assembleResultChunks([
    { transfer_id: 'tr-1', chunk_index: 0, total_chunks: 2, data: 'a' },
    { transfer_id: 'tr-1', chunk_index: 0, total_chunks: 2, data: 'a' },
  ]);
  ok('assembleResultChunks 校验顺序/transfer_id/total_chunks 且拒收残片',
    assembledOk.ok === true && assembledOk.text === 'hello world' &&
    assembledCamel.ok === true && assembledCamel.text === '你好世界' &&
    assembledMissing.ok === false && assembledMissing.error === 'result_chunk_incomplete_transfer' &&
    assembledGap.ok === false && assembledGap.error === 'result_chunk_out_of_order' &&
    assembledMismatch.ok === false && assembledMismatch.error === 'result_chunk_transfer_mismatch' &&
    assembledDup.ok === false && assembledDup.error === 'result_chunk_duplicate',
    JSON.stringify({ assembledOk, assembledCamel, assembledMissing, assembledGap, assembledMismatch, assembledDup }));

  // 10. ApprovalDecisionMaterial 校验（白名单、sha256、过期、防盲批、本地回退）
  const sha = '0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef';
  const matOk = core.normalizeApprovalMaterial({
    requestId: 'req-1',
    sessionId: 'sess-1',
    toolName: 'write_file',
    toolClass: 'file_edit',
    argumentsSha256: sha,
    policyVersion: 'v2',
    expiresAtMs: now + 10000,
    summaryFields: {
      path: '/repo/a.txt',
      bytes: 42,
      apiKey: 'sk-should-drop',
      raw_arguments_json: '{"secret":"x"}',
      nested: { a: 1 },
    },
  });
  const matFallback = core.normalizeApprovalMaterial({
    requestId: 'req-2',
    toolName: 'run_command',
    toolClass: 'command',
    requires_local_fallback: true,
    fallback_reason: 'missing_required_material',
    summaryFields: { cmd: 'rm -rf /' },
  });
  const matBlind = core.normalizeApprovalMaterial({
    requestId: 'req-3',
    toolName: 'run_command',
    toolClass: 'command',
    summaryFields: {},
  });
  const matReadOnly = core.normalizeApprovalMaterial({
    requestId: 'req-4',
    toolName: 'read_file',
    toolClass: 'read_only',
    summaryFields: {},
  });
  ok('normalizeApprovalMaterial 提取白名单/sha256/过期并标出盲批与本地回退',
    matOk.requestId === 'req-1' &&
    matOk.sessionId === 'sess-1' &&
    matOk.toolClass === 'file_edit' &&
    matOk.argumentsSha256 === sha &&
    matOk.argumentsSha256Prefix === 'sha256: 0123456789ab…' &&
    matOk.policyVersion === 'v2' &&
    matOk.summaryFields.path === '/repo/a.txt' &&
    matOk.summaryFields.bytes === '42' &&
    matOk.summaryFields.apiKey === undefined &&
    matOk.summaryFields.raw_arguments_json === undefined &&
    matOk.summaryFields.nested === undefined &&
    matOk.blindApproval === false &&
    matOk.isExpired(now + 9999) === false &&
    matOk.isExpired(now + 10000) === true &&
    matFallback.requiresLocalFallback === true &&
    matFallback.blindApproval === true &&
    Object.keys(matFallback.summaryFields).length === 0 &&
    matBlind.blindApproval === true &&
    matBlind.blindApprovalReason === 'missing_summary_material' &&
    matReadOnly.blindApproval === false,
    JSON.stringify({ matOk, matFallback, matBlind, matReadOnly }));

  // 11. ExperimentRunner 任务归一化与 reducer
  const expNeedsVerify = core.normalizeExperimentJob({
    job_id: 'ej-1',
    session_id: 'sess-e1',
    client_job_id: 'cj-1',
    state: 'needs_verification',
    exit_code: null,
    cancel_requested: false,
    error_code: 'runner.full_log_sync_disabled',
    logs_preview: 'step 1 ok',
  });
  const expIndet = core.normalizeExperimentJob({
    jobId: 'ej-2',
    sessionId: 'sess-e1',
    clientJobId: 'cj-2',
    state: 'indeterminate',
    exitCode: null,
    cancelRequested: true,
    errorCode: 'runner.job_indeterminate',
  });
  const expCancelled = core.reduceJobState([expNeedsVerify], {
    type: 'upsert',
    job: {
      kind: 'experiment',
      jobId: 'ej-3',
      sessionId: 'sess-e1',
      clientJobId: 'cj-3',
      state: 'running',
      fullLogDisabled: true,
    },
  });
  const expAfterCancel = core.reduceJobState(expCancelled, {
    type: 'status',
    jobId: 'ej-3',
    state: 'cancelled',
    exitCode: 130,
    cancelRequested: true,
  });
  const cancelledItem = expAfterCancel.find((j) => j.jobId === 'ej-3');
  ok('normalizeExperimentJob 与 reduceJobState 支持 needs_verification/indeterminate/cancelled/fullLogDisabled',
    expNeedsVerify.state === 'needs_verification' &&
    expNeedsVerify.jobId === 'ej-1' &&
    expNeedsVerify.sessionId === 'sess-e1' &&
    expNeedsVerify.clientJobId === 'cj-1' &&
    expNeedsVerify.exitCode === null &&
    expNeedsVerify.fullLogDisabled === true &&
    expNeedsVerify.canStop === false &&
    expIndet.state === 'indeterminate' &&
    expIndet.cancelRequested === true &&
    expIndet.canStop === false &&
    cancelledItem &&
    cancelledItem.state === 'cancelled' &&
    cancelledItem.exitCode === 130 &&
    cancelledItem.cancelRequested === true &&
    cancelledItem.fullLogDisabled === true &&
    cancelledItem.canStop === false,
    JSON.stringify({ expNeedsVerify, expIndet, cancelledItem }));

  // 12. 远端节点流状态去重/单调水位/historyGap 与远端 RPC 请求构建器
  const rs0 = core.createRemoteStreamState();
  ok('createRemoteStreamState 返回初始空状态',
    rs0 &&
    typeof rs0.seenKeys === 'object' &&
    Object.keys(rs0.seenKeys).length === 0 &&
    Array.isArray(rs0.records) && rs0.records.length === 0 &&
    rs0.lastUiSeq === 0 &&
    rs0.uiStreamId === '' &&
    rs0.historyGap === false,
    JSON.stringify(rs0));

  const batch1 = core.ingestRemoteStreamBatch(rs0, {
    nodeId: 'gpu-1',
    sessionId: 'rsess-1',
    uiStreamId: 'uis-1',
    uiSeq: 999, // 外层全局推送 seq 不应污染流内 lastUiSeq
    records: [
      {
        uiSeq: 1,
        recordType: 'tool_result_preview',
        sourceId: 'cmd-1:tool:tc-1:res-1',
        payload: {
          toolCallId: 'tc-1',
          resultId: 'res-1',
          text: 'preview head',
          truncated: true,
          redacted: true,
        },
      },
      {
        uiSeq: 2,
        recordType: 'assistant_message',
        sourceId: 'cmd-1:asst',
        payload: { turnId: 'rt-1', text: '远端完成' },
      },
    ],
  });
  ok('ingestRemoteStreamBatch 规范化 tool_result_preview/assistant_message 且忽略外层 uiSeq',
    rs0.records.length === 0 &&
    batch1.added.length === 2 &&
    batch1.state.records.length === 2 &&
    batch1.state.lastUiSeq === 2 &&
    batch1.state.uiStreamId === 'uis-1' &&
    batch1.state.historyGap === false &&
    batch1.added[0].kind === 'tool_result_preview' &&
    batch1.added[0].uiSeq === 1 &&
    batch1.added[0].payload.text === 'preview head' &&
    batch1.added[1].kind === 'assistant_message' &&
    batch1.added[1].uiSeq === 2 &&
    batch1.added[1].payload.text === '远端完成',
    JSON.stringify(batch1));

  // 重复推送/轮询 + 较旧 lastUiSeq + sourceId 兜底去重 + historyGap 粘滞为 true
  const batch2 = core.ingestRemoteStreamBatch(batch1.state, {
    nodeId: 'gpu-1',
    sessionId: 'rsess-1',
    uiStreamId: 'uis-1',
    lastUiSeq: 1,
    historyGap: true,
    records: [
      {
        uiSeq: 1,
        recordType: 'tool_result_preview',
        payload: { text: 'dup-should-skip' },
      },
      {
        recordType: 'session_status',
        sourceId: 'cmd-1:cancel',
        payload: { status: 'cancelled' },
      },
      {
        recordType: 'session_status',
        sourceId: 'cmd-1:cancel',
        payload: { status: 'cancelled' },
      },
    ],
  });
  const batch3 = core.ingestRemoteStreamBatch(batch2.state, {
    nodeId: 'gpu-1',
    sessionId: 'rsess-1',
    uiStreamId: 'uis-1',
    lastUiSeq: 5,
    historyGap: false,
    records: [],
  });
  ok('ingestRemoteStreamBatch 按键与 sourceId 去重、单调推进 lastUiSeq 并保持 historyGap',
    batch2.added.length === 1 &&
    batch2.added[0].kind === 'session_status' &&
    batch2.state.records.length === 3 &&
    batch2.state.lastUiSeq === 2 &&
    batch2.state.historyGap === true &&
    batch3.added.length === 0 &&
    batch3.state.lastUiSeq === 5 &&
    batch3.state.historyGap === true,
    JSON.stringify({ batch2, batch3 }));

  const turnReqDefault = core.buildRemoteTurnStartRequest({
    nodeId: 'gpu-1',
    prompt: '  run check  ',
  });
  const turnReqFull = core.buildRemoteTurnStartRequest({
    nodeId: 'gpu-1',
    prompt: 'inspect full',
    sessionId: 'rsess-1',
    projectId: 'proj-1',
    projectPath: '/repo',
    resultSyncMode: 'full',
    turnId: 'turn-1',
    commandId: 'cmd-1',
  });
  let turnStartRejected = false;
  try { core.buildRemoteTurnStartRequest({ nodeId: '', prompt: 'hi' }); } catch (_) { turnStartRejected = true; }
  let turnStartEmptyPromptRejected = false;
  try { core.buildRemoteTurnStartRequest({ nodeId: 'gpu-1', prompt: '   ' }); } catch (_) { turnStartEmptyPromptRejected = true; }
  ok('buildRemoteTurnStartRequest 默认 preview/autoOpen=true 并校验必填字段',
    turnReqDefault.nodeId === 'gpu-1' &&
    turnReqDefault.prompt === 'run check' &&
    turnReqDefault.autoOpen === true &&
    turnReqDefault.resultSyncMode === 'preview' &&
    turnReqDefault.sessionId === undefined &&
    turnReqFull.resultSyncMode === 'full' &&
    turnReqFull.sessionId === 'rsess-1' &&
    turnReqFull.projectId === 'proj-1' &&
    turnReqFull.projectPath === '/repo' &&
    turnReqFull.turnId === 'turn-1' &&
    turnReqFull.commandId === 'cmd-1' &&
    turnStartRejected === true &&
    turnStartEmptyPromptRejected === true,
    JSON.stringify({ turnReqDefault, turnReqFull }));

  const aprApprove = core.buildRemoteApprovalRespondRequest({
    nodeId: 'gpu-1',
    requestId: 'apr-1',
    sessionId: 'rsess-1',
    decision: 'approve',
    argumentsSha256: sha,
    decidedBy: 'assistant-web',
  });
  const aprDeny = core.buildRemoteApprovalRespondRequest({
    nodeId: 'gpu-1',
    requestId: 'apr-2',
    decision: 'deny',
  });
  let aprBadDecisionRejected = false;
  try { core.buildRemoteApprovalRespondRequest({ nodeId: 'gpu-1', requestId: 'apr-3', decision: 'accept' }); } catch (_) { aprBadDecisionRejected = true; }
  let aprMissingReqRejected = false;
  try { core.buildRemoteApprovalRespondRequest({ nodeId: 'gpu-1', requestId: '', decision: 'deny' }); } catch (_) { aprMissingReqRejected = true; }
  ok('buildRemoteApprovalRespondRequest 校验 decision 并保留可选字段',
    aprApprove.nodeId === 'gpu-1' &&
    aprApprove.requestId === 'apr-1' &&
    aprApprove.sessionId === 'rsess-1' &&
    aprApprove.decision === 'approve' &&
    aprApprove.argumentsSha256 === sha &&
    aprApprove.decidedBy === 'assistant-web' &&
    aprDeny.decision === 'deny' &&
    aprDeny.sessionId === undefined &&
    aprBadDecisionRejected === true &&
    aprMissingReqRejected === true,
    JSON.stringify({ aprApprove, aprDeny }));

  const nodeWithFull = core.normalizeNodeEntry({ nodeId: 'gpu-1', nodeLabel: 'GPU 1', allowFullToolResults: true });
  const nodeNoFull = core.normalizeNodeEntry({ nodeId: 'cpu-1', label: 'CPU 1' });
  ok('normalizeNodeEntry 保留 allowFullToolResults 与 nodeLabel',
    nodeWithFull.allowFullToolResults === true &&
    nodeWithFull.label === 'GPU 1' &&
    nodeNoFull.allowFullToolResults === false &&
    nodeNoFull.label === 'CPU 1',
    JSON.stringify({ nodeWithFull, nodeNoFull }));
}

// ---------------------------------------------------------------------------
// 幕11 分布式远端门面:能力声明/节点注册心跳/全文同步禁令/审批最小材料/实验面
// ---------------------------------------------------------------------------
async function scene11_remoteFacade(field) {
  console.log('幕11 远端门面:node/experiment/result_read_full/approval_extract_material');
  const ws = await openChannel(field);
  const methods = (ws.initializeResult && ws.initializeResult.capabilities &&
    ws.initializeResult.capabilities.methods) || [];
  const requiredMethods = [
    'node/list',
    'node/enroll_token',
    'node/register',
    'node/heartbeat',
    'experiment/list',
    'experiment/cancel',
    'result/read_full',
    'approval/extract_material',
  ];
  const missing = requiredMethods.filter((name) => methods.indexOf(name) === -1);
  ok('capabilities.methods 声明远端门面全部关键方法', missing.length === 0,
    '缺少: ' + missing.join(','));

  const status = await ws.request('assistant/status', {});
  ok('assistant/status 含 nodes 数组与数值 uiSeq',
    !status.error && status.result &&
    Array.isArray(status.result.nodes) &&
    typeof status.result.uiSeq === 'number' &&
    Number.isFinite(status.result.uiSeq),
    JSON.stringify(status));

  const enroll = await ws.request('node/enroll_token', { ttlMs: 60000, maxUses: 1 });
  ok('node/enroll_token 签发一次性令牌',
    !enroll.error && enroll.result &&
    typeof enroll.result.token === 'string' && enroll.result.token.length > 10 &&
    typeof enroll.result.fingerprint === 'string' && enroll.result.fingerprint.length === 64,
    JSON.stringify(enroll));

  const nodeId = 'e2e-node-1';
  const registered = await ws.request('node/register', {
    nodeId: nodeId,
    label: 'E2E Node 1',
    proofSecret: enroll.result.token,
    workerConcurrencyLimit: 2,
  });
  ok('node/register 注册成功且不回显令牌',
    !registered.error && registered.result &&
    registered.result.nodeId === nodeId &&
    registered.result.connectionEpoch === 1 &&
    JSON.stringify(registered).indexOf(enroll.result.token) === -1,
    JSON.stringify(registered));

  const listed = await ws.request('node/list', {});
  const foundNode = listed.result && Array.isArray(listed.result.nodes)
    ? listed.result.nodes.find((n) => n.nodeId === nodeId)
    : null;
  ok('node/list 含已注册节点且不含凭据指纹',
    !!foundNode && listed.result.replace === true &&
    JSON.stringify(listed).indexOf(enroll.result.token) === -1 &&
    JSON.stringify(listed).indexOf(enroll.result.fingerprint) === -1,
    JSON.stringify(listed));

  const hb = await ws.request('node/heartbeat', {
    nodeId: nodeId,
    connectionEpoch: registered.result.connectionEpoch,
    seq: 1,
    state: 'Online/Ready',
    alive: true,
    online: true,
    activeWorkers: 0,
    workerConcurrencyLimit: 2,
    activeExperiments: 0,
    reasonCode: 'ready',
  });
  ok('node/heartbeat 更新节点健康为 Online/Ready',
    !hb.error && hb.result &&
    hb.result.state === 'Online/Ready' &&
    hb.result.online === true &&
    hb.result.acceptingWork === true,
    JSON.stringify(hb));

  const fullDenied = await ws.request('result/read_full', {
    sessionId: 'sess-unauth-e2e',
    toolCallId: 'tc-1',
    resultId: 'res-1',
  });
  ok('result/read_full 未授权时返回 full_result_sync_disabled',
    !!fullDenied.error &&
    fullDenied.error.data &&
    fullDenied.error.data.code === 'full_result_sync_disabled',
    JSON.stringify(fullDenied));

  const extMat = await ws.request('approval/extract_material', {
    requestId: 'apr-ext-1',
    sessionId: 'sess-e2e-1',
    toolName: 'send_email',
    toolClass: 'ExternalAction',
    rawArgumentsJson: '{"to":"user@example.com","token":"secret-tok-123"}',
    summaryFields: { action: 'send', target: 'user@example.com', token: 'secret-tok-123' },
  });
  ok('approval/extract_material 对 ExternalAction 强制 requiresLocalFallback=true 并清空摘要',
    !extMat.error && extMat.result &&
    extMat.result.requiresLocalFallback === true &&
    Object.keys(extMat.result.summaryFields || {}).length === 0 &&
    JSON.stringify(extMat).indexOf('secret-tok-123') === -1,
    JSON.stringify(extMat));

  const cmdMat = await ws.request('approval/extract_material', {
    requestId: 'apr-cmd-1',
    sessionId: 'sess-e2e-1',
    toolName: 'run_shell',
    toolClass: 'Command',
    rawArgumentsJson: '{"cmd":"echo hi","apiKey":"sk-test-secret-999"}',
    summaryFields: {
      executable: '/bin/echo',
      command_summary: 'echo hi',
      cwd: '/tmp',
      apiKey: 'sk-test-secret-999',
      extra_unlisted: 'drop-me',
    },
  });
  ok('approval/extract_material 对 Command 仅保留白名单摘要且不泄密',
    !cmdMat.error && cmdMat.result &&
    cmdMat.result.requiresLocalFallback === false &&
    cmdMat.result.summaryFields.executable === '/bin/echo' &&
    cmdMat.result.summaryFields.command_summary === 'echo hi' &&
    cmdMat.result.summaryFields.apiKey === undefined &&
    cmdMat.result.summaryFields.extra_unlisted === undefined &&
    typeof cmdMat.result.argumentsSha256 === 'string' &&
    cmdMat.result.argumentsSha256.length === 64 &&
    JSON.stringify(cmdMat).indexOf('sk-test-secret-999') === -1,
    JSON.stringify(cmdMat));

  const expList = await ws.request('experiment/list', {});
  ok('experiment/list 未配置 runner 时返回空数组',
    !expList.error && expList.result &&
    Array.isArray(expList.result.jobs) && expList.result.jobs.length === 0,
    JSON.stringify(expList));

  const expLogs = await ws.request('experiment/logs', {
    sessionId: 'sess-e2e-1',
    jobId: 'job-1',
  });
  ok('experiment/logs 返回 runner.full_log_sync_disabled',
    !!expLogs.error &&
    expLogs.error.data &&
    expLogs.error.data.code === 'runner.full_log_sync_disabled',
    JSON.stringify(expLogs));

  ws.close();
}

function sha256Hex(text) {
  return crypto.createHash('sha256').update(text, 'utf8').digest('hex');
}

function signControlRequest(secret, method, targetPath, timestampMs, body) {
  const canonical = method.toUpperCase() + '\n' + targetPath + '\n' + String(timestampMs) + '\n' + sha256Hex(body);
  return crypto.createHmac('sha256', secret).update(canonical, 'utf8').digest('hex');
}

function controlHttpOnce(port, method, targetPath, body, headers) {
  return new Promise((resolve, reject) => {
    const reqHeaders = Object.assign({}, headers || {});
    const payload = body === undefined || body === null ? '' : body;
    if (body !== undefined && body !== null) {
      if (!reqHeaders['Content-Type']) {
        reqHeaders['Content-Type'] = 'application/json; charset=utf-8';
      }
      reqHeaders['Content-Length'] = Buffer.byteLength(payload);
    }
    const req = http.request(
      { host: '127.0.0.1', port: port, method: method, path: targetPath, headers: reqHeaders },
      (res) => {
        const chunks = [];
        res.on('data', (chunk) => chunks.push(chunk));
        res.on('end', () =>
          resolve({ status: res.statusCode, headers: res.headers, body: Buffer.concat(chunks).toString('utf8') }));
      });
    req.on('error', reject);
    if (body !== undefined && body !== null) {
      req.write(payload);
    }
    req.end();
  });
}

function parseSseCommandFrames(body) {
  const out = [];
  const blocks = String(body || '').split('\n\n');
  for (const block of blocks) {
    let eventName = '';
    const dataLines = [];
    for (const line of block.split('\n')) {
      if (line.indexOf('event: ') === 0) {
        eventName = line.slice(7).trim();
      } else if (line.indexOf('data: ') === 0) {
        dataLines.push(line.slice(6));
      }
    }
    if (eventName === 'command' && dataLines.length > 0) {
      out.push(JSON.parse(dataLines.join('\n')));
    }
  }
  return out;
}

// 幕12 远端对话路由 + 内嵌 Control HTTP:真实子进程监听 127.0.0.1:0,
// HMAC 签名模拟节点走 heartbeat/SSE/receipt/ui-stream/approvals 闭环与 fail-closed。
async function scene12_remoteChatRoutingAndLiveNode(resolved) {
  console.log('幕12 远端对话路由与内嵌 Control HTTP 实时节点闭环');
  const remoteRoot = makeTempRoot('remote');
  const sharedSecret = 'e2e-ctrl-secret-' + crypto.randomBytes(12).toString('hex');
  const remoteAssistant = new AssistantProcess(resolved, remoteRoot, 'e2e-remote', [], {
    LUBANCODE_ASSISTANT_CONTROL_LISTEN: '127.0.0.1:0',
    LUBANCODE_ASSISTANT_CONTROL_SECRET: sharedSecret,
  });
  let ws = null;
  try {
    const url = await remoteAssistant.start();
    ok('远端 Control assistant 启动成功', Boolean(url), remoteAssistant.stderrTail);
    const webPort = Number(/127\.0\.0\.1:(\d+)/.exec(url)[1]);
    const fragment = /#b=([0-9a-f]+)/.exec(url)[1];
    const exchange = await httpOnce(webPort, 'POST', '/auth/exchange', fragment);
    ok('幕12 bootstrap 交换成功', exchange.status === 204 || exchange.status === 200);
    const setCookie = (exchange.headers['set-cookie'] || []).join('\n');
    const cookie = /lubancode_assistant_session=([^;\s]+)/.exec(setCookie)[1];

    ws = await openChannel({ port: webPort, cookie: cookie });
    const methods = (ws.initializeResult &&
      ws.initializeResult.capabilities &&
      Array.isArray(ws.initializeResult.capabilities.methods))
      ? ws.initializeResult.capabilities.methods
      : [];
    const requiredRemoteMethods = [
      'remote/session/open',
      'remote/session/list',
      'remote/turn/start',
      'remote/turn/interrupt',
      'remote/stream/read',
      'remote/approval/list',
      'remote/approval/respond',
    ];
    const missingMethods = requiredRemoteMethods.filter((name) => methods.indexOf(name) === -1);
    ok('幕12 capabilities.methods 声明全部 7 个远端对话 RPC', missingMethods.length === 0,
      '缺少: ' + missingMethods.join(','));

    const status = await ws.request('assistant/status', {});
    const ctrlUrl = status.result && status.result.controlListenUrl;
    const ctrlMatch = /^http:\/\/127\.0\.0\.1:(\d+)$/.exec(ctrlUrl || '');
    ok('幕12 assistant/status 暴露 controlListenUrl 与 defaultProjectPath',
      !status.error && !!ctrlMatch &&
      typeof status.result.defaultProjectPath === 'string' &&
      status.result.defaultProjectPath.length > 0 &&
      JSON.stringify(status).indexOf(sharedSecret) === -1,
      JSON.stringify(status));
    const ctrlPort = Number(ctrlMatch[1]);

    const healthz = await controlHttpOnce(ctrlPort, 'GET', '/healthz');
    const readyz = await controlHttpOnce(ctrlPort, 'GET', '/readyz');
    ok('幕12 Control HTTP /healthz 与 /readyz 200 且无凭据泄漏',
      healthz.status === 200 && readyz.status === 200 &&
      healthz.body.indexOf(sharedSecret) === -1 &&
      readyz.body.indexOf(sharedSecret) === -1,
      'healthz=' + healthz.status + ' readyz=' + readyz.status);

    const enroll = await ws.request('node/enroll_token', { ttlMs: 60000, maxUses: 1 });
    const nodeId = 'e2e-live-node';
    const reg = await ws.request('node/register', {
      nodeId: nodeId,
      label: 'E2E Live Node',
      proofSecret: enroll.result.token,
      allowedProjects: ['proj-live'],
      workerConcurrencyLimit: 2,
    });
    ok('幕12 node/register 成功', !reg.error && reg.result && reg.result.nodeId === nodeId,
      JSON.stringify(reg));
    const controllerId = reg.result.controllerId;
    const connEpoch = reg.result.connectionEpoch;
    const bootId = 'boot-e2e-live-1';

    const signedCall = async (method, targetPath, bodyObj, extraHeaders) => {
      const bodyStr = bodyObj === undefined || bodyObj === null ? '' : JSON.stringify(bodyObj);
      const ts = Date.now();
      const headers = Object.assign({
        'X-Luban-Node-Id': nodeId,
        'X-Luban-Timestamp-Ms': String(ts),
        'X-Luban-Signature': signControlRequest(sharedSecret, method, targetPath, ts, bodyStr),
      }, extraHeaders || {});
      return controlHttpOnce(ctrlPort, method, targetPath, bodyObj === undefined ? undefined : bodyStr, headers);
    };

    // Unauthenticated heartbeat rejected.
    const unauthHb = await controlHttpOnce(ctrlPort, 'POST', '/api/v1/remote/heartbeat', '{}');
    ok('幕12 未签名 heartbeat 返回 401', unauthHb.status === 401, String(unauthHb.status));

    const hbPayload = {
      type: 'HEARTBEAT',
      protocolVersion: 1,
      controllerId: controllerId,
      nodeId: nodeId,
      bootId: bootId,
      connectionEpoch: connEpoch,
      seq: 1,
      timestampMs: Date.now(),
      readiness: {
        alive: true,
        online: true,
        acceptingWork: true,
        state: 'healthy',
        activeWorkers: 0,
        workerConcurrencyLimit: 2,
        activeExperiments: 0,
        lastContactMs: Date.now(),
        reasonCode: 'ready',
      },
    };
    const hbRes = await signedCall('POST', '/api/v1/remote/heartbeat', hbPayload);
    ok('幕12 HMAC 签名 heartbeat 返回 200', hbRes.status === 200, hbRes.body);
    const nodePush = await ws.waitForEvent('assistant/node/status',
      (p) => Array.isArray(p.nodes) && p.nodes.some((n) => n.nodeId === nodeId && n.online === true), 5000);
    ok('幕12 heartbeat 推送 assistant/node/status', !!nodePush, JSON.stringify(nodePush));

    // Preview-only node rejects full mode turn/start and result/read_full.
    const deniedFullTurn = await ws.request('remote/turn/start', {
      nodeId: nodeId,
      sessionId: 'sess-live-denied',
      projectId: 'proj-live',
      resultSyncMode: 'full',
      prompt: 'should fail closed',
    });
    ok('幕12 未授权节点请求 full 模式被拒',
      !!deniedFullTurn.error && deniedFullTurn.error.data &&
      deniedFullTurn.error.data.code === 'full_result_sync_disabled',
      JSON.stringify(deniedFullTurn));

    // Start preview turn.
    const sessionId = 'sess-live-1';
    const turnStart = await ws.request('remote/turn/start', {
      nodeId: nodeId,
      sessionId: sessionId,
      projectId: 'proj-live',
      resultSyncMode: 'preview',
      prompt: 'run preview turn',
    });
    ok('幕12 remote/turn/start 入队成功',
      !turnStart.error && turnStart.result &&
      turnStart.result.sessionId === sessionId &&
      turnStart.result.resultSyncMode === 'preview' &&
      typeof turnStart.result.turnId === 'string',
      JSON.stringify(turnStart));
    const turnId = turnStart.result.turnId;

    const sessions = await ws.request('remote/session/list', { nodeId: nodeId });
    ok('幕12 remote/session/list 含新会话',
      !sessions.error && sessions.result && Array.isArray(sessions.result.sessions) &&
      sessions.result.sessions.some((s) => s.sessionId === sessionId),
      JSON.stringify(sessions));

    const emptyStream = await ws.request('remote/stream/read', {
      nodeId: nodeId,
      sessionId: sessionId,
    });
    ok('幕12 推送前 remote/stream/read 返回空数组不报错',
      !emptyStream.error && emptyStream.result &&
      Array.isArray(emptyStream.result.records) && emptyStream.result.records.length === 0,
      JSON.stringify(emptyStream));

    // Poll SSE commands and ack them.
    const sse1 = await signedCall('GET', '/api/v1/remote/commands/sse', undefined, {
      'X-Luban-Connection-Epoch': String(connEpoch),
      'X-Luban-Max-Items': '16',
    });
    ok('幕12 SSE 命令拉取 200', sse1.status === 200, sse1.body);
    const cmds1 = parseSseCommandFrames(sse1.body);
    const opTypes1 = cmds1.map((c) => c.opType || c.operationType);
    ok('幕12 SSE 收到 session.open 与 turn.submit',
      opTypes1.indexOf('session.open') !== -1 && opTypes1.indexOf('turn.submit') !== -1,
      JSON.stringify(cmds1));

    for (const cmd of cmds1) {
      const nowMs = Date.now();
      const ackRes = await signedCall('POST', '/api/v1/remote/commands/receipt', {
        commandId: cmd.commandId,
        targetNodeId: nodeId,
        sessionId: cmd.sessionId || sessionId,
        opType: cmd.opType || cmd.operationType,
        payloadSha256: cmd.payloadSha256,
        state: 'completed',
        connectionEpoch: connEpoch,
        seq: 1,
        createdAtMs: nowMs,
        updatedAtMs: nowMs,
        dispatched: true,
        deduplicated: false,
        resultCode: 'ok',
      });
      ok('幕12 receipt 确认 ' + (cmd.opType || cmd.operationType), ackRes.status === 200, ackRes.body);
    }

    // Push preview + assistant_message UI stream records with exact canonical SHA-256.
    const streamId = 'ui-live-stream-1';
    const makeRec = (uiSeq, recordType, payloadObj) => {
      const canonical = {
        nodeId: nodeId,
        payload: payloadObj,
        policyVersion: 'node-policy-1',
        recordType: recordType,
        sessionId: sessionId,
        sourceCursor: uiSeq,
        sourceId: 'src-' + String(uiSeq),
        uiSeq: uiSeq,
        uiStreamId: streamId,
      };
      return Object.assign({}, canonical, { recordSha256: sha256Hex(JSON.stringify(canonical)) });
    };
    const rec1 = makeRec(1, 'tool_result_preview', {
      preview: 'preview output ok',
      resultId: 'res-live-1',
      toolCallId: 'tc-live-1',
      truncated: true,
    });
    const rec2 = makeRec(2, 'assistant_message', {
      text: 'live-ws-remote-reply',
    });
    const uiPush = await signedCall('POST', '/api/v1/remote/ui-stream', {
      nodeId: nodeId,
      sessionId: sessionId,
      uiStreamId: streamId,
      records: [rec1, rec2],
    });
    ok('幕12 ui-stream 推送 200', uiPush.status === 200, uiPush.body);
    const uiEvent = await ws.waitForEvent('remote/ui_event',
      (p) => p.nodeId === nodeId && p.sessionId === sessionId, 5000);
    ok('幕12 实时推送 remote/ui_event', !!uiEvent && Array.isArray(uiEvent.params.records) &&
      uiEvent.params.records.length === 2, JSON.stringify(uiEvent));

    const readStream = await ws.request('remote/stream/read', {
      nodeId: nodeId,
      sessionId: sessionId,
    });
    ok('幕12 remote/stream/read 回读 2 条记录',
      !readStream.error && readStream.result &&
      Array.isArray(readStream.result.records) && readStream.result.records.length === 2 &&
      readStream.result.records[1].payload.text === 'live-ws-remote-reply',
      JSON.stringify(readStream));

    const fullDenied = await ws.request('result/read_full', {
      nodeId: nodeId,
      sessionId: sessionId,
      toolCallId: 'tc-live-1',
      resultId: 'res-live-1',
      requestIfMissing: true,
      waitMs: 500,
    });
    ok('幕12 result/read_full requestIfMissing 对 preview 节点 fail-closed',
      !!fullDenied.error && fullDenied.error.data &&
      fullDenied.error.data.code === 'full_result_sync_disabled',
      JSON.stringify(fullDenied));

    // Minimal-material approval submission + RPC approve + SSE delivery.
    const argsSha = sha256Hex('{"cmd":"echo hi"}');
    const apprReqId = 'apr-live-e2e-1';
    const apprPush = await signedCall('POST', '/api/v1/remote/approvals', {
      nodeId: nodeId,
      material: {
        requestId: apprReqId,
        sessionId: sessionId,
        toolName: 'run_shell',
        toolClass: 'command',
        argumentsSha256: argsSha,
        policyVersion: 'node-policy-1',
        expiresAtMs: Date.now() + 60000,
        summaryFields: { executable: 'echo', command_summary: 'echo hi', cwd: '.' },
        truncated: false,
        redacted: false,
        requiresLocalFallback: false,
        fallbackReason: '',
      },
    });
    ok('幕12 approvals 提交 200', apprPush.status === 200, apprPush.body);
    const apprEv = await ws.waitForEvent('remote/approval_requested',
      (p) => p.nodeId === nodeId && p.material && p.material.requestId === apprReqId, 5000);
    ok('幕12 实时推送 remote/approval_requested', !!apprEv, JSON.stringify(apprEv));

    const apprList = await ws.request('remote/approval/list', { nodeId: nodeId });
    ok('幕12 remote/approval/list 返回待审批项',
      !apprList.error && apprList.result && Array.isArray(apprList.result.approvals) &&
      apprList.result.approvals.length === 1 &&
      apprList.result.approvals[0].material.requestId === apprReqId,
      JSON.stringify(apprList));

    const apprResp = await ws.request('remote/approval/respond', {
      nodeId: nodeId,
      requestId: apprReqId,
      argumentsSha256: argsSha,
      decision: 'approve',
      decidedBy: 'e2e-scene12',
    });
    ok('幕12 remote/approval/respond 批准成功',
      !apprResp.error && apprResp.result && apprResp.result.ok === true &&
      apprResp.result.decision === 'approve',
      JSON.stringify(apprResp));
    const apprResolved = await ws.waitForEvent('remote/approval_resolved',
      (p) => p.nodeId === nodeId && p.requestId === apprReqId && p.decision === 'approve', 5000);
    ok('幕12 实时推送 remote/approval_resolved', !!apprResolved, JSON.stringify(apprResolved));

    const apprListAfter = await ws.request('remote/approval/list', { nodeId: nodeId });
    ok('幕12 批准后 pending 审批清空',
      !apprListAfter.error && apprListAfter.result &&
      Array.isArray(apprListAfter.result.approvals) &&
      apprListAfter.result.approvals.length === 0,
      JSON.stringify(apprListAfter));

    // Interrupt turn and confirm both approval.decision and turn.cancel arrive on SSE.
    const interrupted = await ws.request('remote/turn/interrupt', {
      nodeId: nodeId,
      sessionId: sessionId,
      turnId: turnId,
    });
    ok('幕12 remote/turn/interrupt 入队成功',
      !interrupted.error && interrupted.result && interrupted.result.turnId === turnId,
      JSON.stringify(interrupted));

    const sse2 = await signedCall('GET', '/api/v1/remote/commands/sse', undefined, {
      'X-Luban-Connection-Epoch': String(connEpoch),
      'X-Luban-Max-Items': '16',
    });
    const opTypes2 = parseSseCommandFrames(sse2.body).map((c) => c.opType || c.operationType);
    ok('幕12 SSE 下发 approval.decision 与 turn.cancel',
      opTypes2.indexOf('approval.decision') !== -1 && opTypes2.indexOf('turn.cancel') !== -1,
      JSON.stringify(opTypes2));
  } finally {
    if (ws) {
      ws.close();
    }
    remoteAssistant.stop();
    await Promise.race([remoteAssistant.exited, sleep(3000)]);
    fs.rmSync(remoteRoot, { recursive: true, force: true });
  }
}

// 幕13 多项目 Studio 与多路复用 WS:验证 --studio 静态清单、workspace/* RPC、
// 双 /ws?multiplex=1 并发不互斥、跨项目 cwd 隔离工具执行及跨窗口审批同步。
async function scene13_multiProjectWorkspacesAndMultiplex(resolved, backend) {
  console.log('幕13 多项目 Studio(--studio)与多路复用 WS 并发隔离闭环');
  const studioRoot = makeTempRoot('studio');
  const projA = path.join(studioRoot, 'proj-alpha');
  const projB = path.join(studioRoot, 'proj-beta');
  fs.mkdirSync(projA, { recursive: true });
  fs.mkdirSync(projB, { recursive: true });
  // Initialize git repo in projA so workspace/inspect reports branch & untracked status.
  const { execFileSync } = require('child_process');
  try {
    execFileSync('git', ['init', '-b', 'main', projA], { stdio: 'ignore' });
  } catch (_) {
    try { execFileSync('git', ['init', projA], { stdio: 'ignore' }); } catch (__) {}
  }

  const repoDist = path.resolve(__dirname, '..', '..', 'apps', 'desktop', 'dist');
  let studioAssetsDir = repoDist;
  if (!fs.existsSync(path.join(repoDist, 'index.html')) ||
      !fs.existsSync(path.join(repoDist, 'studio.css')) ||
      !fs.existsSync(path.join(repoDist, 'studio_app.js'))) {
    studioAssetsDir = path.join(studioRoot, 'studio-dist-stub');
    fs.mkdirSync(studioAssetsDir, { recursive: true });
    fs.writeFileSync(path.join(studioAssetsDir, 'index.html'), '<!doctype html><title>Studio</title><script src="./studio_app.js"></script>');
    fs.writeFileSync(path.join(studioAssetsDir, 'studio.css'), 'body{margin:0}');
    fs.writeFileSync(path.join(studioAssetsDir, 'studio_app.js'), 'console.log("studio");');
  }

  const studioAssistant = new AssistantProcess(
    resolved,
    studioRoot,
    'e2e-studio',
    ['--studio'],
    { LUBANCODE_ASSISTANT_STUDIO_WEB: studioAssetsDir });

  let wsA = null;
  let wsB = null;
  const prevToolMode = backend.toolMode;
  try {
    const url = await studioAssistant.start();
    ok('幕13 --studio assistant 启动成功', Boolean(url), studioAssistant.stderrTail);
    const port = Number(/127\.0\.0\.1:(\d+)/.exec(url)[1]);

    // Verify Studio manifest assets & strict CSP wall.
    const idx = await httpOnce(port, 'GET', '/');
    const css = await httpOnce(port, 'GET', '/studio.css');
    const js = await httpOnce(port, 'GET', '/studio_app.js');
    const legacy = await httpOnce(port, 'GET', '/assistant_app.js');
    ok('幕13 --studio 托管 /, /studio.css, /studio_app.js 且带 CSP',
      idx.status === 200 && css.status === 200 && js.status === 200 &&
      (idx.headers['content-security-policy'] || '').indexOf("default-src 'self'") !== -1,
      'idx=' + idx.status + ' css=' + css.status + ' js=' + js.status);
    ok('幕13 --studio 拒绝旧 manifest 外文件(/assistant_app.js 404)',
      legacy.status === 404, String(legacy.status));

    const fragment = /#b=([0-9a-f]+)/.exec(url)[1];
    const exchange = await httpOnce(port, 'POST', '/auth/exchange', fragment);
    ok('幕13 bootstrap 交换成功', exchange.status === 204 || exchange.status === 200);
    const setCookie = (exchange.headers['set-cookie'] || []).join('\n');
    const cookie = /lubancode_assistant_session=([^;\s]+)/.exec(setCookie)[1];

    // Open two simultaneous multiplexed WS clients.
    wsA = new WsClient(port, cookie, false, true);
    wsB = new WsClient(port, cookie, false, true);
    await wsA.connect();
    await wsB.connect();
    const initA = await wsA.request('initialize', { clientName: 'studio-e2e-a' });
    const initB = await wsB.request('initialize', { clientName: 'studio-e2e-b' });
    ok('幕13 双 /ws?multiplex=1 握手同时成功且无 occupied 拒绝',
      !initA.error && !initB.error &&
      !wsA.events.some((e) => e.method === 'assistant/connection/occupied') &&
      !wsB.events.some((e) => e.method === 'assistant/connection/occupied'),
      JSON.stringify({ initA, initB }));
    wsA.send({ method: 'initialized' });
    wsB.send({ method: 'initialized' });

    const methods = (initA.result && initA.result.capabilities && initA.result.capabilities.methods) || [];
    const requiredStudio = [
      'workspace/list', 'workspace/add', 'workspace/remove', 'workspace/inspect',
      'thread/active', 'permission/respond',
    ];
    const missingStudio = requiredStudio.filter((m) => methods.indexOf(m) === -1);
    ok('幕13 capabilities.methods 声明全部 6 个 Studio 方法', missingStudio.length === 0,
      '缺少: ' + missingStudio.join(','));

    // Register two separate projects and verify live workspace/updated broadcast.
    const addA = await wsA.request('workspace/add', { path: projA, displayName: 'Alpha' });
    const addB = await wsB.request('workspace/add', { path: projB, displayName: 'Beta' });
    ok('幕13 workspace/add 登记两个项目',
      !addA.error && addA.result && addA.result.workspace &&
      !addB.error && addB.result && addB.result.workspace,
      JSON.stringify({ addA, addB }));
    const keyA = addA.result.workspace.workspaceKey;
    const keyB = addB.result.workspace.workspaceKey;
    const wsUpd = await wsB.waitForEvent('workspace/updated', (p) => p.workspaceKey === keyA, 5000);
    ok('幕13 wsB 收到 wsA 触发的 workspace/updated 广播', !!wsUpd, JSON.stringify(wsUpd));

    const listed = await wsB.request('workspace/list', {});
    ok('幕13 workspace/list 含双项目',
      !listed.error && listed.result && Array.isArray(listed.result.workspaces) &&
      listed.result.workspaces.some((w) => w.workspaceKey === keyA && w.pinned === true) &&
      listed.result.workspaces.some((w) => w.workspaceKey === keyB && w.pinned === true),
      JSON.stringify(listed));

    fs.writeFileSync(path.join(projA, 'untracked.txt'), 'probe');
    const inspectA = await wsA.request('workspace/inspect', { workspaceKey: keyA });
    ok('幕13 workspace/inspect 检出 git 未跟踪文件',
      !inspectA.error && inspectA.result && inspectA.result.gitOk === true &&
      inspectA.result.dirtyCount >= 1 &&
      Array.isArray(inspectA.result.files) &&
      inspectA.result.files.some((f) => f.path.indexOf('untracked.txt') !== -1),
      JSON.stringify(inspectA));

    // Configure fake model backend and run concurrent tool turns in projA & projB.
    const cfg = await wsA.request('config/model/set', {
      wire: 'anthropic',
      baseUrl: 'http://127.0.0.1:' + backend.port + '/',
      apiKey: 'sk-studio-fake-key',
      model: 'fake-model',
    });
    ok('幕13 config/model/set 成功', !cfg.error, JSON.stringify(cfg));

    const tA = await wsA.request('thread/start', { cwd: projA, clientOperationId: 'STUDIO-TH-A' });
    const tB = await wsB.request('thread/start', { cwd: projB, clientOperationId: 'STUDIO-TH-B' });
    ok('幕13 双项目 thread/start 成功',
      !tA.error && !tB.error && tA.result.threadId !== tB.result.threadId,
      JSON.stringify({ tA, tB }));
    const threadA = tA.result.threadId;
    const threadB = tB.result.threadId;

    backend.toolMode = true;
    const sA = await wsA.request('turn/start', {
      threadId: threadA, text: '请写文件到 hello-a.txt', clientOperationId: 'STUDIO-TURN-A',
    });
    const sB = await wsB.request('turn/start', {
      threadId: threadB, text: '请写文件到 hello-b.txt', clientOperationId: 'STUDIO-TURN-B',
    });
    ok('幕13 双项目并发 turn/start 受理', !sA.error && !sB.error, JSON.stringify({ sA, sB }));

    const permAOnB = await wsB.waitForEvent('permission/request', (p) => p.threadId === threadA, 10000);
    const permBOnA = await wsA.waitForEvent('permission/request', (p) => p.threadId === threadB, 10000);
    ok('幕13 双窗口均广播收到对方项目的 permission/request',
      !!permAOnB && !!permBOnA,
      JSON.stringify({ permAOnB, permBOnA }));

    const active = await wsB.request('thread/active', {});
    ok('幕13 thread/active 暴露两场活跃回合及挂起审批',
      !active.error && active.result && Array.isArray(active.result.threads) &&
      active.result.threads.some((t) => t.threadId === threadA && t.pendingApprovals.length > 0) &&
      active.result.threads.some((t) => t.threadId === threadB && t.pendingApprovals.length > 0),
      JSON.stringify(active));

    // Cross-window approval: wsB approves threadA, wsA approves threadB!
    const respA = await wsB.request('permission/respond', {
      requestId: permAOnB.params.requestId, decision: 'accept',
    });
    const respB = await wsA.request('permission/respond', {
      requestId: permBOnA.params.requestId, decision: 'accept',
    });
    ok('幕13 跨窗口 permission/respond 批准成功',
      !respA.error && respA.result && respA.result.ok === true &&
      !respB.error && respB.result && respB.result.ok === true,
      JSON.stringify({ respA, respB }));

    const resAOnA = await wsA.waitForEvent('permission/resolved',
      (p) => p.requestId === permAOnB.params.requestId && p.decision === 'accept', 5000);
    const doneA = await wsA.waitForEvent('turn/completed', (p) => p.threadId === threadA, 10000);
    const doneB = await wsB.waitForEvent('turn/completed', (p) => p.threadId === threadB, 10000);
    ok('幕13 广播收到 permission/resolved 与双回合终态',
      !!resAOnA && !!doneA && !!doneB,
      JSON.stringify({ resAOnA, doneA, doneB }));

    // Confirm relative paths wrote strictly into their own project dirs without chdir crosstalk.
    ok('幕13 相对路径写文件严格隔离在各自项目目录(零串目录)',
      fs.existsSync(path.join(projA, 'hello-a.txt')) &&
      fs.existsSync(path.join(projB, 'hello-b.txt')) &&
      !fs.existsSync(path.join(projA, 'hello-b.txt')) &&
      !fs.existsSync(path.join(projB, 'hello-a.txt')));

    const removed = await wsA.request('workspace/remove', { workspaceKey: keyB });
    ok('幕13 workspace/remove 仅取消固定不删项目文件',
      !removed.error && removed.result && removed.result.ok === true &&
      fs.existsSync(path.join(projB, 'hello-b.txt')),
      JSON.stringify(removed));
  } finally {
    backend.toolMode = prevToolMode;
    if (wsA) wsA.close();
    if (wsB) wsB.close();
    studioAssistant.stop();
    await Promise.race([studioAssistant.exited, sleep(3000)]);
    fs.rmSync(studioRoot, { recursive: true, force: true });
  }
}

// ---------------------------------------------------------------------------
// 主流程
// ---------------------------------------------------------------------------

async function main() {
  const args = process.argv.slice(2);
  let binary = null;
  let unitOnly = false;
  for (let i = 0; i < args.length; ++i) {
    if (args[i] === '--binary' && i + 1 < args.length) {
      binary = args[++i];
    } else if (args[i] === '--unit-only') {
      unitOnly = true;
    }
  }

  runCoreUnitTests();
  if (failed > 0) {
    console.log('\n内核单测合计: ' + passed + ' 过 / ' + failed + ' 败');
    process.exit(1);
  }
  if (unitOnly) {
    console.log('\n合计: ' + passed + ' 过 / ' + failed + ' 败');
    return;
  }

  const resolved = findBinary(binary);
  if (!resolved) {
    console.log('\n内核单测合计: ' + passed + ' 过 / ' + failed + ' 败');
    console.log('SKIP: 找不到 lubancode 可执行文件(--binary <路径> 指定)');
    process.exit(0);
  }
  console.log('二进制: ' + resolved);

  const backend = new FakeBackend({ replyText: '假后端的回话' });
  backend.port = await backend.listen();

  const root = makeTempRoot('main');
  const assistant = new AssistantProcess(resolved, root, 'e2e');
  let wsChat = null;
  try {
    const url = await scene1_start(assistant);
    const field = await scene2_authGate(url);
    const chat = await scene3_chat(field, backend);
    wsChat = chat.ws;
    await scene4_refreshRestore(field, chat);
    await scene5_detached(field, backend, chat);
    await scene7_tasks(field, backend);
    await scene8_idempotent(field, backend);
    await scene9_approvals(field, backend, root);
    await scene10_recurringAndFaces(field, backend);
    await scene11_remoteFacade(field);
    await scene12_remoteChatRoutingAndLiveNode(resolved);
    await scene13_multiProjectWorkspacesAndMultiplex(resolved, backend);
    await scene6_duplicateAndPorts(resolved, root, field, assistant.exited);
  } catch (error) {
    ok('e2e 主流程跑完(未抛异常)', false, String((error && error.stack) || error));
    console.log('---- assistant stderr 尾巴(诊断) ----');
    console.log(assistant.stderrTail);
  } finally {
    if (wsChat) {
      wsChat.close();
    }
    assistant.stop();
    await Promise.race([assistant.exited, sleep(3000)]);
    await backend.close().catch(() => {});
    fs.rmSync(root, { recursive: true, force: true });
  }

  console.log('\n合计: ' + passed + ' 过 / ' + failed + ' 败');
  if (failures.length > 0) {
    console.log('败项:');
    for (const line of failures) {
      console.log('  - ' + line);
    }
    process.exit(1);
  }
}

main().catch((error) => {
  console.error('e2e 崩了: ' + ((error && error.stack) || error));
  process.exit(1);
});
