// LogCommenter compile_commands.json 探测（纯逻辑）。
// 不依赖 vscode，可独立单测（tsc 编译后 node --test）。
//
// 规则（与旧 extension.ts resolveCompileCommands 完全一致）：
//   1. 配置项 logcommenter.compileCommands 非空 → 直接采用（不探测、不校验存在性，
//      也不 trim：与旧行为一致）；
//   2. workspaceState 缓存命中且文件仍在 → 直接采用；
//   3. 否则从 startDir 起逐级向上找 compile_commands.json（就近优先），
//      命中结果由调用方写回缓存（source === 'walk'）；
//   4. 到根仍未命中 → 抛 CompileCommandsNotFoundError（提示可配置指定）。
// 缓存键与探测顺序都在这里，extension 只负责读/写 workspaceState。

import * as path from 'path';
import * as fs from 'fs';

// 存在性判断（默认 fs.existsSync；单测可注入）
export type FileExists = (filePath: string) => boolean;

export const COMPILE_COMMANDS_FILE = 'compile_commands.json';

export interface CompileCommandsLookup {
  // 配置项 logcommenter.compileCommands 的原始值；非空直接采用
  configured?: string;
  // 该起点目录上次探测的结果（workspaceState 里的值）
  cached?: string;
  // 存在性判断，默认 fs.existsSync
  exists?: FileExists;
}

export type CompileCommandsSource = 'configured' | 'cached' | 'walk';

export interface CompileCommandsResult {
  // 交给 CLI --compile-commands 的路径
  path: string;
  // 命中来源；'walk' 时调用方应把 path 写入 cacheKey
  source: CompileCommandsSource;
  cacheKey: string;
}

export class CompileCommandsNotFoundError extends Error {}

export function compileCommandsCacheKey(startDir: string): string {
  return 'cc:' + startDir;
}

export function findCompileCommands(
  startDir: string, opts: CompileCommandsLookup = {}): CompileCommandsResult {
  const exists = opts.exists ?? fs.existsSync;
  const cacheKey = compileCommandsCacheKey(startDir);
  if (opts.configured) {
    return { path: opts.configured, source: 'configured', cacheKey };
  }
  if (opts.cached && exists(opts.cached)) {
    return { path: opts.cached, source: 'cached', cacheKey };
  }
  let dir = startDir;
  for (;;) {
    const cand = path.join(dir, COMPILE_COMMANDS_FILE);
    if (exists(cand)) return { path: cand, source: 'walk', cacheKey };
    const parent = path.dirname(dir);
    if (parent === dir) break; // 已到根
    dir = parent;
  }
  throw new CompileCommandsNotFoundError(
    '未找到 compile_commands.json（自 ' + startDir +
    ' 向上探测；可设置 logcommenter.compileCommands 指定）');
}
