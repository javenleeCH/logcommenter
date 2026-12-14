// LogCommenter MCP stdio 客户端（长驻服务模式，AST 缓存加速重复观测）。
// 不依赖 vscode，可独立单测（tsc 编译后 node --test）。
//
// 协议（服务端 src/clang/mcp_server.cpp，JSON-RPC 2.0 按行分帧）：
//   启动 <cli> --mcp；stdout 每行一个完整 JSON 消息（日志/计时在 stderr）。
//   握手 initialize → result，再发 notifications/initialized 通知（无响应）。
//   tools/call {name, arguments} → result {content:[{type:"text",text:...}],
//   isError?:true}；content[0].text 与 CLI stdout 的 TextEdit JSON 完全同格式，
//   可选 "warning: " 项对应 CLI 的 stderr 降级提示。
//   旧版 CLI 不认识 --mcp：早期退出（码 2）且 stderr 含 unknown option。
//
// 分层：纯逻辑（LineFramer / ResponseRouter / cliArgsToToolCall /
// parseToolResult）可单测；McpClient 组装 spawn + 握手 + 超时 + 死亡处理。

import { spawn, ChildProcessWithoutNullStreams } from 'child_process';

// ---------------------------------------------------------------------------
// 错误分类（extension 的回退决策依据）
// ---------------------------------------------------------------------------

export class McpError extends Error {}

// spawn 失败（ENOENT 等）：code 保留 NodeJS.ErrnoException.code，
// extension 据此走自动下载重试。
export class McpSpawnError extends McpError {
  constructor(message: string, public readonly code?: string) {
    super(message);
  }
}

// 旧版 CLI 不支持 --mcp（早期退出 + stderr 含 unknown option）：
// 本会话永久回退短生命周期 CLI，不再重试。
export class McpUnsupportedError extends McpError {}

// 请求超时：进程状态可能失步，客户端已自杀，下次调用重新 spawn。
export class McpTimeoutError extends McpError {}

// 进程已退出/被 dispose：pending 全部 reject，下次调用重新 spawn。
export class McpDeadError extends McpError {}

// JSON-RPC error 响应（如 -32602 参数错误）：协议层失败，回退 CLI。
export class JsonRpcError extends McpError {
  constructor(public readonly rpcCode: number, message: string) {
    super(message);
  }
}

// ---------------------------------------------------------------------------
// 行分帧器：stdout 字节流 → 完整行（粘包/半包；容忍 CRLF）
// ---------------------------------------------------------------------------

export class LineFramer {
  private buf = '';

  // 喂入一段文本，返回其中完整行（不含换行符；空行原样返回，由调用方跳过）。
  feed(chunk: string): string[] {
    this.buf += chunk;
    const out: string[] = [];
    let idx: number;
    while ((idx = this.buf.indexOf('\n')) >= 0) {
      let line = this.buf.slice(0, idx);
      this.buf = this.buf.slice(idx + 1);
      if (line.endsWith('\r')) line = line.slice(0, -1);
      out.push(line);
    }
    return out;
  }

  // 尚未成行的剩余文本（半包）。
  get remainder(): string {
    return this.buf;
  }
}

// ---------------------------------------------------------------------------
// 响应路由：id → Promise 映射（JSON-RPC 请求/响应配对）
// ---------------------------------------------------------------------------

export interface JsonRpcResponse {
  id?: number | string | null;
  result?: unknown;
  error?: { code: number; message: string };
}

interface Pending {
  resolve: (result: unknown) => void;
  reject: (err: Error) => void;
}

export class ResponseRouter {
  private pending = new Map<number, Pending>();
  private nextId = 1;

  alloc(): number {
    return this.nextId++;
  }

  register(id: number): Promise<unknown> {
    return new Promise<unknown>((resolve, reject) => {
      this.pending.set(id, { resolve, reject });
    });
  }

  // 收到一条响应消息：id 命中则 settle（error 响应 → reject JsonRpcError），
  // 返回是否命中。通知/未知 id 返回 false。
  handle(msg: JsonRpcResponse): boolean {
    if (typeof msg.id !== 'number') return false;
    const p = this.pending.get(msg.id);
    if (!p) return false;
    this.pending.delete(msg.id);
    if (msg.error) {
      p.reject(new JsonRpcError(msg.error.code, msg.error.message));
    } else {
      p.resolve(msg.result);
    }
    return true;
  }

  reject(id: number, err: Error): boolean {
    const p = this.pending.get(id);
    if (!p) return false;
    this.pending.delete(id);
    p.reject(err);
    return true;
  }

  // 进程死亡/dispose：所有 pending 一律 reject，不得让命令挂死。
  rejectAll(err: Error): void {
    const all = [...this.pending.values()];
    this.pending.clear();
    for (const p of all) p.reject(err);
  }

  get size(): number {
    return this.pending.size;
  }
}

// ---------------------------------------------------------------------------
// CLI args → MCP tools/call 换算
// ---------------------------------------------------------------------------

export type ToolName = 'inject' | 'comment' | 'strip';

export interface ToolCall {
  name: ToolName;
  arguments: Record<string, string | boolean>;
}

// 把插件构造的 CLI 参数数组换算为 MCP tool 调用（两条路径共用同一份
// 操作描述，语义决策都在引擎）。无法映射（未知旗标/缺必需参数）返回
// undefined，调用方回退 CLI——不冒险猜语义。
export function cliArgsToToolCall(args: string[]): ToolCall | undefined {
  let name: ToolName | undefined;
  const a: Record<string, string | boolean> = {};
  const valueFlags: Record<string, string> = {
    '--file': 'file',
    '--var': 'var',
    '--position': 'position',
    '--compile-commands': 'compile_commands',
    '--marker': 'marker',
    '--template': 'template'
  };
  for (let i = 0; i < args.length; i++) {
    const k = args[i];
    if (k === '--inject') name = 'inject';
    else if (k === '--comment') name = 'comment';
    else if (k === '--strip') name = 'strip';
    else if (k === '--friend') a.friend = true;
    else if (k === '--write') a.write = true;
    else if (valueFlags[k]) {
      const v = args[++i];
      if (v === undefined) return undefined;
      a[valueFlags[k]] = v;
    } else {
      return undefined; // 未知旗标：交给 CLI
    }
  }
  if (!name) return undefined;
  if (typeof a.file !== 'string' || !a.file) return undefined;
  if (name !== 'strip' &&
      (typeof a.compile_commands !== 'string' || !a.compile_commands)) {
    return undefined;
  }
  return { name, arguments: a };
}

// ---------------------------------------------------------------------------
// tools/call 结果解析
// ---------------------------------------------------------------------------

export interface ToolOutcome {
  // content[0].text：TextEdit JSON（与 CLI stdout 同格式）；isError 时为错误消息
  text: string;
  // "warning: " 项（去掉前缀，对齐 CLI stderr 的降级提示文本）
  warning: string;
  isError: boolean;
}

export function parseToolResult(result: unknown): ToolOutcome {
  const r = result as { content?: unknown; isError?: unknown } | null;
  if (!r || !Array.isArray(r.content) || r.content.length === 0) {
    throw new McpError('MCP 响应缺少 content');
  }
  let text = '';
  let warning = '';
  for (const item of r.content) {
    const c = item as { type?: unknown; text?: unknown };
    if (c?.type !== 'text' || typeof c.text !== 'string') continue;
    if (c.text.startsWith('warning: ')) {
      warning = c.text.slice('warning: '.length);
    } else if (!text) {
      text = c.text;
    }
  }
  if (!text) throw new McpError('MCP 响应 content 无文本项');
  return { text, warning, isError: r.isError === true };
}

// ---------------------------------------------------------------------------
// MCP 客户端：spawn + 握手 + 请求超时 + 死亡处理
// ---------------------------------------------------------------------------

export interface McpStartOptions {
  bin: string;
  // initialize 的 clientInfo.version（extension 传已安装扩展的 packageJSON.version；
  // 不传时为 0.0.0-dev）
  clientVersion?: string;
  // 请求超时（冷解析重 TU 可能 >20s，默认 60s）
  requestTimeoutMs?: number;
  // 握手超时（进程启动 + initialize，正常毫秒级）
  handshakeTimeoutMs?: number;
  // stderr 行回调（日志/计时；extension 转 OutputChannel）
  onLog?: (line: string) => void;
  // 进程退出回调（extension 记日志；pending 已在内部 reject）
  onExit?: (code: number | null) => void;
}

const DEFAULT_REQUEST_TIMEOUT_MS = 60000;
const DEFAULT_HANDSHAKE_TIMEOUT_MS = 15000;
const STDERR_TAIL_MAX = 8192;

export class McpClient {
  private proc: ChildProcessWithoutNullStreams;
  private framer = new LineFramer();
  private router = new ResponseRouter();
  private dead = false;
  private exited = false;
  private handshakeDone = false;
  private spawnError: NodeJS.ErrnoException | undefined;
  private stderrTail = '';
  private closed: Promise<void>;
  private requestTimeoutMs: number;
  private handshakeTimeoutMs: number;
  private clientVersion: string;
  private onLog?: (line: string) => void;
  private onExit?: (code: number | null) => void;

  // 启动并完成握手；失败时进程已被清理。旧版 CLI → McpUnsupportedError，
  // spawn ENOENT → McpSpawnError（extension 据此自动下载重试）。
  static async start(opts: McpStartOptions): Promise<McpClient> {
    const c = new McpClient(opts);
    try {
      await c.handshake();
    } catch (err) {
      // 旧版 CLI 检测：握手完成前进程已退出且 stderr 含 unknown option。
      // 'exit' 可能先于 stderr 冲刷，等 'close'（至多 1s）再分类。
      if (c.exited && !c.handshakeDone) {
        await Promise.race([c.closed, delay(1000)]);
        if (/unknown option/i.test(c.stderrTail)) {
          c.dispose();
          throw new McpUnsupportedError(
            'CLI 不支持 --mcp（旧版 release）：' + c.stderrTail.trim().split('\n')[0]);
        }
      }
      c.dispose();
      if (c.spawnError) {
        throw new McpSpawnError(
          '无法启动 MCP 服务：' + opts.bin + '（' + c.spawnError.message + '）',
          c.spawnError.code);
      }
      throw err;
    }
    return c;
  }

  private constructor(opts: McpStartOptions) {
    this.requestTimeoutMs = opts.requestTimeoutMs ?? DEFAULT_REQUEST_TIMEOUT_MS;
    this.handshakeTimeoutMs = opts.handshakeTimeoutMs ?? DEFAULT_HANDSHAKE_TIMEOUT_MS;
    this.clientVersion = opts.clientVersion ?? '0.0.0-dev';
    this.onLog = opts.onLog;
    this.onExit = opts.onExit;
    this.proc = spawn(opts.bin, ['--mcp'], {
      windowsHide: true,
      stdio: ['pipe', 'pipe', 'pipe']
    });
    this.closed = new Promise<void>(resolve => {
      this.proc.once('close', () => resolve());
    });
    // spawn 失败（ENOENT 等）：'error' 事件异步到达，标记死亡并记录分类依据
    this.proc.on('error', (err: NodeJS.ErrnoException) => {
      this.spawnError = err;
      this.markDead(new McpSpawnError('MCP 进程错误：' + err.message, err.code));
    });
    this.proc.on('exit', code => {
      this.exited = true;
      this.markDead(new McpDeadError('MCP 进程退出（code=' + code + '）'));
      this.onExit?.(code);
    });
    this.proc.stdout.setEncoding('utf8');
    this.proc.stdout.on('data', (chunk: string) => {
      for (const line of this.framer.feed(chunk)) {
        if (!line.trim()) continue;
        let msg: JsonRpcResponse;
        try {
          msg = JSON.parse(line) as JsonRpcResponse;
        } catch {
          this.onLog?.('[mcp] 无法解析的 stdout 行：' + line.slice(0, 200));
          continue;
        }
        this.router.handle(msg);
      }
    });
    this.proc.stderr.setEncoding('utf8');
    this.proc.stderr.on('data', (chunk: string) => {
      this.stderrTail = (this.stderrTail + chunk).slice(-STDERR_TAIL_MAX);
      for (const line of chunk.split('\n')) {
        if (line.trim()) this.onLog?.(line.replace(/\r$/, ''));
      }
    });
    // 进程死亡后写 stdin 会 EPIPE：吞掉（pending 已 reject）
    this.proc.stdin.on('error', () => { /* 死亡路径已处理 */ });
  }

  get alive(): boolean {
    return !this.dead;
  }

  private markDead(err: Error): void {
    if (this.dead) return;
    this.dead = true;
    this.router.rejectAll(err);
  }

  private async handshake(): Promise<void> {
    const result = await this.request('initialize', {
      protocolVersion: '2024-11-05',
      capabilities: {},
      clientInfo: { name: 'logcommenter-vscode', version: this.clientVersion }
    }, this.handshakeTimeoutMs) as { serverInfo?: { name?: string } } | null;
    if (!result || result.serverInfo?.name !== 'logcommenter') {
      throw new McpError('MCP 握手响应异常（serverInfo 不符）');
    }
    this.handshakeDone = true;
    // 通知无响应，直接写
    this.write({ jsonrpc: '2.0', method: 'notifications/initialized' });
  }

  private write(msg: Record<string, unknown>): void {
    this.proc.stdin.write(JSON.stringify(msg) + '\n');
  }

  private request(method: string, params?: unknown,
                  timeoutMs = this.requestTimeoutMs): Promise<unknown> {
    if (this.dead) {
      return Promise.reject(new McpDeadError('MCP 进程已退出'));
    }
    const id = this.router.alloc();
    const p = this.router.register(id);
    // 超时：reject 本请求并杀进程（服务端单线程串行，超时后状态可能失步；
    // 下次调用重新 spawn 重建会话）
    const timer = setTimeout(() => {
      this.router.reject(id, new McpTimeoutError(
        'MCP 请求超时（' + timeoutMs / 1000 + 's）：' + method));
      this.dispose();
    }, timeoutMs);
    try {
      this.write({ jsonrpc: '2.0', id, method, params });
    } catch (err) {
      clearTimeout(timer);
      this.router.reject(id, new McpDeadError('MCP stdin 写入失败：' + String(err)));
    }
    return p.then(
      v => { clearTimeout(timer); return v; },
      e => { clearTimeout(timer); throw e; });
  }

  // tools/call：返回解析后的结果（isError 由调用方决定提示方式）。
  // 进程死亡/超时/协议错误以 reject 抛出（McpDeadError/McpTimeoutError/JsonRpcError）。
  async callTool(name: ToolName, args: Record<string, string | boolean>):
      Promise<ToolOutcome> {
    const result = await this.request('tools/call', { name, arguments: args });
    return parseToolResult(result);
  }

  // 杀进程并 reject 所有 pending（deactivate / 超时自杀 / 启动失败清理）。
  dispose(): void {
    this.markDead(new McpDeadError('MCP 客户端已关闭'));
    try {
      this.proc.kill();
    } catch { /* 已退出 */ }
  }
}

function delay(ms: number): Promise<void> {
  return new Promise(resolve => setTimeout(resolve, ms));
}