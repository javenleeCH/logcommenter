// LogCommenter VSCode 插件薄壳（M2，TypeScript）
// 职责：拿选区/光标 → 调引擎（长驻 MCP 服务优先，短生命周期 CLI 自动回退）
// → 解析 TextEdit JSON → applyEdit 落地。不解析源码；所有语义决策在
// CLI/引擎（LogEngine）内，插件只做选区→调用→applyEdit。
//
// MCP 优先（logcommenter.useMcp，默认开）：<cli> --mcp 常驻服务，索引 +
// 探查过 TU 的 AST 缓存，重复观测免重 parse（实测 0.92s→0.026s）。
// 旧版 CLI 不支持 --mcp / 握手失败 / 进程崩溃 / 请求超时 → 回退短生命周期
// CLI（行为与旧版完全一致）；旧版 CLI 本会话永久回退，崩溃则下次调用重建。
//
// 协议（CLI 输出，见 src/logengine/text_edit.{h,cpp}）：
//   单文件：{ "file": "a.cpp", "edits": [...] }
//   跨文件：[ { "file": "a.cpp", "edits": [...] }, { "file": "a.h", "edits": [...] } ]
//   line/col 均 1-based；start==end 为纯插入，text 插入到 (line,col) 字符之前；
//   col = 行长+1 表示行尾。col 是 UTF-8 字节列（LibTooling spelling column）。
// 本插件负责：1-based → 0-based；字节列 ↔ UTF-16 字符列（VSCode 用 UTF-16 code units）。

import * as vscode from 'vscode';
import { execFile } from 'child_process';
import * as path from 'path';
import * as fs from 'fs';
import * as https from 'https';
import { byteColToUtf16, utf16ColToByte, normalizeGroups, EditGroup } from './protocol';
import {
  McpClient, McpError, McpSpawnError, McpUnsupportedError, cliArgsToToolCall
} from './mcp';

const CLI_TIMEOUT_MS = 20000;
// CLI 自动下载：GitHub release latest 的固定 asset 名（见 .github/workflows/release.yml）
const RELEASE_BASE =
  'https://github.com/javenleeCH/logcommenter/releases/latest/download/';

let channel: vscode.OutputChannel | undefined;
let _context: vscode.ExtensionContext | undefined;

// ---------------------------------------------------------------------------
// MCP 长驻服务（优先路径）：会话状态与回退策略
// ---------------------------------------------------------------------------

let mcpClient: McpClient | undefined;
// 本会话永久回退 CLI：旧版 CLI 不支持 --mcp，或连续失败达上限
let mcpFallback = false;
let mcpFailCount = 0;
const MCP_MAX_CONSECUTIVE_FAILURES = 3;

export function activate(context: vscode.ExtensionContext): void {
  _context = context;
  channel = vscode.window.createOutputChannel('LogCommenter');
  context.subscriptions.push(
    vscode.commands.registerCommand('logcommenter.inject', () => inject(false)),
    vscode.commands.registerCommand('logcommenter.injectFriend', () => inject(true)),
    vscode.commands.registerCommand('logcommenter.comment', () => comment()),
    vscode.commands.registerCommand('logcommenter.strip', (uri?: vscode.Uri) => strip(uri)),
    channel
  );
}

export function deactivate(): void {
  // 长驻 MCP 子进程必须显式杀掉（CLI 回退路径无常驻资源）
  mcpClient?.dispose();
  mcpClient = undefined;
}

// ---------------------------------------------------------------------------
// 定位
// ---------------------------------------------------------------------------

function wordAt(editor: vscode.TextEditor, pos: vscode.Position): string {
  const range = editor.document.getWordRangeAtPosition(pos);
  if (!range) return '';
  return editor.document.getText(range).trim();
}

interface Target {
  name: string;
  pos: vscode.Position;
  // 整行选区（整行文本 / 跨行）：不做标识符匹配，交给 CLI 的位置/整行兜底
  lineOnly: boolean;
}

// 取注入目标：变量名 + 光标位置（VSCode Position）。
// 语义：有位置时以位置为准（CLI 收到 --position 后按 AST 节点范围过滤），
// --var 仅作无位置时的名字回退；选中整行时 name 为空，走整行兜底而不是报错。
function resolveTarget(editor: vscode.TextEditor): Target {
  const sel = editor.selection;
  const doc = editor.document;
  if (!sel.isEmpty) {
    if (sel.start.line === sel.end.line) {
      const selected = doc.getText(sel).trim();
      const lineText = doc.lineAt(sel.start.line).text.trim();
      // 整行选区（三击 / 从行首到行尾）→ 整行模式
      if (selected === lineText) {
        return { name: '', pos: sel.start, lineOnly: true };
      }
      return { name: selected, pos: sel.start, lineOnly: false };
    }
    // 跨行选区：以起点行整行兜底
    return { name: '', pos: sel.start, lineOnly: true };
  }
  const pos = sel.active;
  return { name: wordAt(editor, pos), pos, lineOnly: false };
}

// ---------------------------------------------------------------------------
// CLI 执行与路径定位
// ---------------------------------------------------------------------------

interface CliResolved {
  // 实际交给 execFile 的命令（绝对路径或 PATH 裸名）
  bin: string;
  // 配置显式指定的解析后绝对路径；空 = 走 PATH fallback
  configuredPath?: string;
}

function resolveCli(rootDir: string | undefined): CliResolved {
  const cfg = vscode.workspace.getConfiguration('logcommenter');
  let p = (cfg.get<string>('cliPath', '') || '').trim();
  if (!p) {
    // 已自动下载过的 CLI 优先于 PATH（版本随 release 更新，行为可预期）
    const auto = autoCliBin();
    if (fs.existsSync(auto)) return { bin: auto };
    // Windows 下 CreateProcess 不展开 PATHEXT，裸名直接给 .exe；其他平台给可执行名
    const fallback = process.platform === 'win32' ? 'logcommenter.exe' : 'logcommenter';
    return { bin: fallback };
  }
  let abs = p;
  // 相对路径按 workspace 根解析（execFile 不带 shell，否则按 VSCode 进程 cwd 查找，易 ENOENT）
  if (!path.isAbsolute(abs) && rootDir) abs = path.resolve(rootDir, abs);
  return { bin: abs, configuredPath: abs };
}

// ---------------------------------------------------------------------------
// CLI 自动下载（首次 ENOENT 时从 GitHub release latest 拉取，解压到 globalStorage）
// ---------------------------------------------------------------------------

function autoCliDir(): string {
  return path.join(context().globalStorageUri.fsPath, 'cli');
}

function autoCliBin(): string {
  return path.join(autoCliDir(),
    process.platform === 'win32' ? 'logcommenter.exe' : 'logcommenter');
}

function downloadFile(url: string, dest: string, redirects = 0): Promise<void> {
  return new Promise<void>((resolve, reject) => {
    if (redirects > 5) return reject(new Error('CLI 下载重定向过多'));
    https.get(url, { headers: { 'User-Agent': 'logcommenter-vscode' } }, res => {
      const sc = res.statusCode || 0;
      if (sc >= 300 && sc < 400 && res.headers.location) {
        res.resume();
        const next = new URL(res.headers.location, url).href;
        return resolve(downloadFile(next, dest, redirects + 1));
      }
      if (sc !== 200) {
        res.resume();
        return reject(new Error('CLI 下载失败：HTTP ' + sc + '（' + url + '）'));
      }
      const out = fs.createWriteStream(dest);
      res.pipe(out);
      out.on('finish', () => out.close(() => resolve()));
      out.on('error', reject);
      res.on('error', reject);
    }).on('error', reject);
  });
}

function extractZip(zip: string, dest: string): Promise<void> {
  return new Promise<void>((resolve, reject) => {
    let cmd: string;
    let args: string[];
    if (process.platform === 'win32') {
      // Windows release zip 由 Compress-Archive 打包（条目反斜杠分隔），
      // unzip/bsdtar 不认，必须用 PowerShell Expand-Archive 解压
      const q = (s: string) => "'" + s.replace(/'/g, "''") + "'";
      cmd = 'powershell.exe';
      args = ['-NoProfile', '-Command',
        'Expand-Archive -LiteralPath ' + q(zip) + ' -DestinationPath ' + q(dest) + ' -Force'];
    } else {
      cmd = 'unzip';
      args = ['-o', zip, '-d', dest];
    }
    execFile(cmd, args, { timeout: 120000, windowsHide: true }, (err, _o, stderr) => {
      if (err) {
        return reject(new Error('CLI 解压失败：' + ((stderr || '').trim() || err.message)));
      }
      resolve();
    });
  });
}

async function autoDownloadCli(): Promise<string> {
  const bin = autoCliBin();
  if (fs.existsSync(bin)) return bin;
  if (process.platform !== 'win32' && process.platform !== 'linux') {
    throw new Error('CLI 自动下载暂仅支持 Windows/Linux；macOS 请源码构建后设置 logcommenter.cliPath');
  }
  const asset = process.platform === 'win32'
    ? 'logcommenter-windows-x86_64.zip' : 'logcommenter-linux-x86_64.zip';
  const url = RELEASE_BASE + asset;
  return vscode.window.withProgress({
    location: vscode.ProgressLocation.Notification,
    title: 'LogCommenter: 首次使用，正在从 GitHub release 下载 CLI…',
    cancellable: false
  }, async () => {
    const dir = autoCliDir();
    fs.mkdirSync(dir, { recursive: true });
    const zip = path.join(dir, asset);
    channel?.appendLine('[auto] download ' + url);
    await downloadFile(url, zip);
    await extractZip(zip, dir);
    fs.rmSync(zip, { force: true });
    if (!fs.existsSync(bin)) {
      throw new Error('CLI 下载包中未找到 ' + path.basename(bin) + '（release 资产布局变化？）');
    }
    if (process.platform !== 'win32') fs.chmodSync(bin, 0o755);
    channel?.appendLine('[auto] CLI ready: ' + bin);
    return bin;
  });
}

function rootDir(): string | undefined {
  return vscode.workspace.workspaceFolders?.[0]?.uri.fsPath;
}

async function resolveCompileCommands(
  context: vscode.ExtensionContext, startDir: string): Promise<string> {
  const cfg = vscode.workspace.getConfiguration('logcommenter');
  const p = cfg.get<string>('compileCommands', '');
  if (p) return p;
  // 向上探测 + workspaceState 缓存（同一目录只探一次）
  const cacheKey = 'cc:' + startDir;
  const cached = context.workspaceState.get<string>(cacheKey);
  if (cached && fs.existsSync(cached)) return cached;
  let dir = startDir;
  for (;;) {
    const cand = path.join(dir, 'compile_commands.json');
    if (fs.existsSync(cand)) {
      void context.workspaceState.update(cacheKey, cand);
      return cand;
    }
    const parent = path.dirname(dir);
    if (parent === dir) break;
    dir = parent;
  }
  throw new Error(
    '未找到 compile_commands.json（自 ' + startDir +
    ' 向上探测；可设置 logcommenter.compileCommands 指定）');
}

interface CliResult {
  stdout: string;
  // 成功路径上的 stderr = CLI 的降级提示（如编译参数缺失）；错误路径已在 reject
  stderr: string;
}

function execCliOnce(bin: string, args: string[]): Promise<CliResult> {
  return new Promise<CliResult>((resolve, reject) => {
    execFile(bin, args, {
      timeout: CLI_TIMEOUT_MS,
      maxBuffer: 32 * 1024 * 1024,
      windowsHide: true
    }, (err, stdout, stderr) => {
      if (err) return reject(err);
      resolve({ stdout, stderr });
    });
  });
}

function friendlyExecError(bin: string, err: unknown): Error {
  const e = err as NodeJS.ErrnoException & { killed?: boolean };
  if (e.killed) return new Error('CLI 超时（' + CLI_TIMEOUT_MS / 1000 + 's）');
  if (e.code === 'ENOENT') {
    return new Error(
      '无法启动 CLI：' + bin + '（文件不存在或不在 PATH，自动下载也未成功）。' +
      '请在设置 logcommenter.cliPath 中填入 logcommenter.exe 的绝对路径；' +
      'release 解压时须保持 lib/clang 目录与 exe 同级。');
  }
  const msg = ((err as { stderr?: string }).stderr || '').trim();
  return new Error(msg ? msg.split('\n')[0] : (e.message || String(err)));
}

async function runCli(args: string[]): Promise<CliResult> {
  const { bin, configuredPath } = resolveCli(rootDir());
  // 配置了具体路径：前置存在性检查，避免 spawn ENOENT 的英文晦涩报错
  if (configuredPath && !fs.existsSync(configuredPath)) {
    throw new Error(
      '配置的 CLI 不存在：' + configuredPath +
      '。请检查设置 logcommenter.cliPath（填 logcommenter.exe 的绝对路径）；' +
      '留空则自动下载或从 PATH 查找 logcommenter。');
  }
  channel?.appendLine('$ ' + bin + ' ' + args.join(' '));
  try {
    return await execCliOnce(bin, args);
  } catch (err) {
    // 未配置路径且 PATH 无 CLI → 首次自动下载 release 版并重试一次
    if ((err as NodeJS.ErrnoException).code === 'ENOENT' && !configuredPath) {
      const auto = await autoDownloadCli();
      channel?.appendLine('$ ' + auto + ' ' + args.join(' '));
      try {
        return await execCliOnce(auto, args);
      } catch (err2) {
        throw friendlyExecError(auto, err2);
      }
    }
    throw friendlyExecError(bin, err);
  }
}

// ---------------------------------------------------------------------------
// 统一操作入口：MCP 优先 + CLI 自动回退
// ---------------------------------------------------------------------------

// 取（必要时重建）MCP 客户端：进程崩溃后 alive=false，下次调用自动重新
// spawn + 握手。spawn ENOENT 且未配置路径时复用 CLI 自动下载再重试一次。
async function ensureMcpClient(): Promise<McpClient> {
  if (mcpClient && mcpClient.alive) return mcpClient;
  mcpClient = undefined;
  const { bin, configuredPath } = resolveCli(rootDir());
  const opts = (b: string) => ({
    bin: b,
    onLog: (line: string) => channel?.appendLine('[mcp] ' + line),
    onExit: (code: number | null) =>
      channel?.appendLine('[mcp] 进程退出 code=' + code)
  });
  channel?.appendLine('[mcp] spawn ' + bin + ' --mcp');
  try {
    mcpClient = await McpClient.start(opts(bin));
  } catch (err) {
    if (err instanceof McpSpawnError && err.code === 'ENOENT' && !configuredPath) {
      const auto = await autoDownloadCli();
      channel?.appendLine('[mcp] spawn ' + auto + ' --mcp');
      mcpClient = await McpClient.start(opts(auto));
    } else {
      throw err;
    }
  }
  return mcpClient;
}

// 命令统一走这里：构造好的 CLI args 先换算 MCP tools/call（两条路径共用
// 同一份操作描述）；MCP 不可用时回退 runCli，行为与旧版完全一致。
// 回退策略：
//   - useMcp=false / args 无法映射 → 直接 CLI；
//   - 旧版 CLI（McpUnsupportedError）→ 本会话永久回退（记 channel 日志）；
//   - 进程/协议级失败（崩溃、握手失败、超时、JSON-RPC error）→ 本次操作
//     回退 CLI，连续失败达上限后本会话永久回退；
//   - 工具级 isError（引擎错误）→ 与 CLI 路径同因，直接提示不重复执行。
async function runOperation(args: string[]): Promise<CliResult> {
  const useMcp = vscode.workspace.getConfiguration('logcommenter')
    .get<boolean>('useMcp', true);
  const call = useMcp && !mcpFallback ? cliArgsToToolCall(args) : undefined;
  if (call) {
    try {
      const client = await ensureMcpClient();
      channel?.appendLine('[mcp] tools/call ' + call.name + ' ' +
        String(call.arguments.file ?? ''));
      const out = await client.callTool(call.name, call.arguments);
      mcpFailCount = 0;
      if (out.isError) {
        // 引擎级错误（文本与 CLI stderr 同源）：直接抛给命令提示
        throw new Error(out.text);
      }
      // warning 项对齐 CLI stderr 的降级提示体验
      return { stdout: out.text, stderr: out.warning };
    } catch (err) {
      if (err instanceof McpUnsupportedError) {
        mcpFallback = true;
        channel?.appendLine('[mcp] ' + err.message + '；本会话永久回退短生命周期 CLI');
      } else if (err instanceof McpError) {
        if (++mcpFailCount >= MCP_MAX_CONSECUTIVE_FAILURES) {
          mcpFallback = true;
          channel?.appendLine('[mcp] 连续 ' + mcpFailCount +
            ' 次失败，本会话永久回退短生命周期 CLI');
        } else {
          channel?.appendLine('[mcp] 回退 CLI：' + err.message);
        }
      } else {
        throw err; // 引擎级错误：不回退（CLI 同因），交给命令提示
      }
    }
  }
  return runCli(args);
}

// ---------------------------------------------------------------------------
// TextEdit JSON → VSCode WorkspaceEdit
// ---------------------------------------------------------------------------

async function applyEdits(groups: EditGroup[]): Promise<{ ok: boolean; count: number }> {
  const we = new vscode.WorkspaceEdit();
  let count = 0;
  for (const g of groups) {
    const uri = vscode.Uri.file(g.file);
    const doc = await vscode.workspace.openTextDocument(uri);
    for (const e of g.edits || []) {
      const r = e.range;
      const sLine = r.start.line - 1;
      const eLine = r.end.line - 1;
      const startChar = byteColToUtf16(doc.lineAt(sLine).text, r.start.col);
      if (r.start.line === r.end.line && r.start.col === r.end.col) {
        we.insert(uri, new vscode.Position(sLine, startChar), e.text);
      } else {
        const endChar = byteColToUtf16(doc.lineAt(eLine).text, r.end.col);
        we.replace(uri, new vscode.Range(sLine, startChar, eLine, endChar), e.text);
      }
      count++;
    }
  }
  const ok = await vscode.workspace.applyEdit(we);
  return { ok, count };
}

// ---------------------------------------------------------------------------
// 命令
// ---------------------------------------------------------------------------

async function inject(withFriend: boolean): Promise<void> {
  const editor = vscode.window.activeTextEditor;
  if (!editor) return void vscode.window.showErrorMessage('LogCommenter: 请先打开文件');
  const { name, pos, lineOnly } = resolveTarget(editor);
  if (!name && !lineOnly) {
    return void vscode.window.showErrorMessage(
      'LogCommenter: 未选中变量，或光标不在标识符上（C++ 标识符仅含字母/数字/下划线）；' +
      '也可选中整行做整行注入');
  }
  if (withFriend) {
    const ok = await vscode.window.showWarningMessage(
      'LogCommenter: 对象不可直接 << 时将向类定义处注入 friend operator<<' +
      '（可能修改头文件）。继续？', { modal: true }, '继续');
    if (ok !== '继续') return;
  }
  try {
    const cc = await resolveCompileCommands(context(), path.dirname(editor.document.uri.fsPath));
    const lineText = editor.document.lineAt(pos.line).text;
    // --position 始终传（有位置时 CLI 以位置为准）；--var 仅在拿到标识符时传，
    // 整行选区不传，直接走 CLI 的整行兜底。
    const args = ['--inject', '--file', editor.document.uri.fsPath];
    if (name) args.push('--var', name);
    args.push(
      '--position', (pos.line + 1) + ':' + utf16ColToByte(lineText, pos.character),
      '--compile-commands', cc
    );
    if (withFriend) args.push('--friend');
    const tmpl = (vscode.workspace.getConfiguration('logcommenter')
      .get<string>('template', '') || '').trim();
    if (tmpl) args.push('--template', tmpl);
    const { stdout, stderr } = await runOperation(args);
    // 降级提示（CLI 的 warning：如编译参数缺失，已产出模板日志）
    const warn = stderr.trim();
    if (warn) {
      channel?.appendLine('[warn] ' + warn);
      void vscode.window.showWarningMessage('LogCommenter: ' + warn.split('\n')[0]);
    }
    const groups = normalizeGroups(stdout);
    const { ok: applied, count } = await applyEdits(groups);
    if (!applied) return void vscode.window.showErrorMessage('LogCommenter: applyEdit 失败');
    const files = groups.map(g => path.basename(g.file)).join(', ');
    channel?.appendLine('-> 已插入 ' + count + ' 处 edit：' + files);
    void vscode.window.setStatusBarMessage('LogCommenter: 已注入 ' + count + ' 处观测日志', 3000);
  } catch (err) {
    void vscode.window.showErrorMessage('LogCommenter: ' +
      (err instanceof Error ? err.message : String(err)));
  }
}

async function comment(): Promise<void> {
  const editor = vscode.window.activeTextEditor;
  if (!editor) return void vscode.window.showErrorMessage('LogCommenter: 请先打开文件');
  try {
    const cc = await resolveCompileCommands(context(), path.dirname(editor.document.uri.fsPath));
    const marker = (vscode.workspace.getConfiguration('logcommenter')
      .get<string>('marker', 'pengtest') || 'pengtest').trim() || 'pengtest';
    const args = [
      '--comment',
      '--file', editor.document.uri.fsPath,
      '--marker', marker,
      '--compile-commands', cc
    ];
    const { stdout, stderr } = await runOperation(args);
    const warn = stderr.trim();
    if (warn) {
      channel?.appendLine('[warn] ' + warn);
      void vscode.window.showWarningMessage('LogCommenter: ' + warn.split('\n')[0]);
    }
    const groups = normalizeGroups(stdout);
    const { ok: applied, count } = await applyEdits(groups);
    if (!applied) return void vscode.window.showErrorMessage('LogCommenter: applyEdit 失败');
    channel?.appendLine('-> 已注释 ' + count + ' 处日志');
    if (count === 0) {
      void vscode.window.showInformationMessage('LogCommenter: 未找到带 ' + marker + ' 标记的日志');
    } else {
      void vscode.window.setStatusBarMessage('LogCommenter: 已注释 ' + count + ' 处日志', 3000);
    }
  } catch (err) {
    void vscode.window.showErrorMessage('LogCommenter: ' +
      (err instanceof Error ? err.message : String(err)));
  }
}

// 移除观测日志（--strip）：按 "[obs] 标记约定整行删除，纯文本、无需
// compile_commands。editor/context 作用于当前文件；explorer/context 可作用于
// 目录（递归批量，模态确认）或单个源文件。
async function strip(target?: vscode.Uri): Promise<void> {
  let file: string;
  let isDir = false;
  if (target) {
    file = target.fsPath;
    try {
      isDir = fs.statSync(file).isDirectory();
    } catch {
      return void vscode.window.showErrorMessage('LogCommenter: 无法访问 ' + file);
    }
  } else {
    const editor = vscode.window.activeTextEditor;
    if (!editor) return void vscode.window.showErrorMessage('LogCommenter: 请先打开文件');
    file = editor.document.uri.fsPath;
  }
  if (isDir) {
    const ok = await vscode.window.showWarningMessage(
      'LogCommenter: 将递归移除目录内所有观测日志（按 "[obs] 标记整行删除，' +
      '含被注释掉的观测行；friend 注入不受影响）。继续？',
      { modal: true }, '继续');
    if (ok !== '继续') return;
  }
  try {
    const { stdout } = await runOperation(['--strip', '--file', file]);
    const groups = normalizeGroups(stdout);
    const { ok: applied, count } = await applyEdits(groups);
    if (!applied) return void vscode.window.showErrorMessage('LogCommenter: applyEdit 失败');
    channel?.appendLine('-> 已移除 ' + count + ' 处观测日志');
    if (count === 0) {
      void vscode.window.showInformationMessage('LogCommenter: 未找到观测日志（"[obs] 标记）');
    } else {
      void vscode.window.setStatusBarMessage('LogCommenter: 已移除 ' + count + ' 处观测日志', 3000);
    }
  } catch (err) {
    void vscode.window.showErrorMessage('LogCommenter: ' +
      (err instanceof Error ? err.message : String(err)));
  }
}

// 命令回调需要 ExtensionContext（compile_commands 缓存用）；activate 时闭包注入
function context(): vscode.ExtensionContext {
  if (!_context) throw new Error('extension not activated');
  return _context;
}
