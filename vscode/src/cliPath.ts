// LogCommenter CLI 路径解析与自动下载计划（纯逻辑）。
// 不依赖 vscode，可独立单测（tsc 编译后 node --test）。
//
// 路径解析规则（与旧 extension.ts resolveCli 完全一致）：
//   配置绝对路径 → 直接用；配置相对路径 → 按 workspace 根解析（无 workspace 根时
//   保持相对）；留空（trim 后为空）→ 已自动下载的 CLI（<globalStorage>/cli 下
//   的平台二进制）优先，其次 PATH 裸名（Windows 必须带 .exe：CreateProcess
//   不展开 PATHEXT）。
// 下载回退（spawn/execFile ENOENT 且未配置路径时）：从 GitHub release latest
// 拉平台 zip 解压后重试一次；Windows 必须用 PowerShell Expand-Archive（release
// zip 由 Compress-Archive 打包、条目反斜杠分隔，unzip/bsdtar 不认）。
// 实际的网络下载与进度提示留在 extension.ts，这里只给纯计划（资产名/URL/解压命令）。

import * as path from 'path';
import * as fs from 'fs';
import { FileExists } from './discovery';

// GitHub release latest 的固定 asset 基址（见 .github/workflows/release.yml）
export const RELEASE_BASE =
  'https://github.com/javenleeCH/logcommenter/releases/latest/download/';

// 平台二进制名：Windows 裸名直接给 .exe，其他平台给可执行名
export function cliBinaryName(platform: string = process.platform): string {
  return platform === 'win32' ? 'logcommenter.exe' : 'logcommenter';
}

// 已自动下载的 CLI 存放目录：<globalStorage>/cli
export function globalStorageCliDir(globalStoragePath: string): string {
  return path.join(globalStoragePath, 'cli');
}

export function globalStorageCliBin(
  globalStoragePath: string, platform: string = process.platform): string {
  return path.join(globalStorageCliDir(globalStoragePath), cliBinaryName(platform));
}

export interface CliPathLookup {
  // 配置项 logcommenter.cliPath 的原始值（内部 trim；空 = 自动）
  configured?: string;
  // workspaceFolders[0].uri.fsPath（无 workspace 时 undefined）
  workspaceRoot?: string;
  // context.globalStorageUri.fsPath
  globalStoragePath: string;
  platform?: string;
  // 存在性判断（只用于 globalStorage 下的自动下载 CLI），默认 fs.existsSync
  exists?: FileExists;
}

export type CliSource = 'configured' | 'auto' | 'path';

export interface CliResolution {
  // 实际交给 execFile/spawn 的命令（绝对路径或 PATH 裸名）
  bin: string;
  // 配置显式指定的解析后路径；undefined = 未配置（PATH 失败可走自动下载回退）
  configuredPath?: string;
  source: CliSource;
}

export function resolveCliPath(opts: CliPathLookup): CliResolution {
  const exists = opts.exists ?? fs.existsSync;
  const platform = opts.platform ?? process.platform;
  const p = (opts.configured || '').trim();
  if (!p) {
    // 已自动下载过的 CLI 优先于 PATH（版本随 release 更新，行为可预期）
    const auto = globalStorageCliBin(opts.globalStoragePath, platform);
    if (exists(auto)) return { bin: auto, source: 'auto' };
    return { bin: cliBinaryName(platform), source: 'path' };
  }
  let abs = p;
  // 相对路径按 workspace 根解析（execFile 不带 shell，否则按 VSCode 进程 cwd 查找，易 ENOENT）
  if (!path.isAbsolute(abs) && opts.workspaceRoot) {
    abs = path.resolve(opts.workspaceRoot, abs);
  }
  return { bin: abs, configuredPath: abs, source: 'configured' };
}

// ---------------------------------------------------------------------------
// 自动下载计划（release latest 资产 + 解压命令）
// ---------------------------------------------------------------------------

export function isAutoDownloadSupported(platform: string): boolean {
  return platform === 'win32' || platform === 'linux';
}

export function releaseAssetName(platform: string): string {
  if (platform === 'win32') return 'logcommenter-windows-x86_64.zip';
  if (platform === 'linux') return 'logcommenter-linux-x86_64.zip';
  throw new Error(
    'CLI 自动下载暂仅支持 Windows/Linux；macOS 请源码构建后设置 logcommenter.cliPath');
}

export function releaseAssetUrl(platform: string): string {
  return RELEASE_BASE + releaseAssetName(platform);
}

export interface ExtractCommand {
  cmd: string;
  args: string[];
}

export function extractZipCommand(
  zip: string, dest: string, platform: string = process.platform): ExtractCommand {
  if (platform === 'win32') {
    // Windows release zip 由 Compress-Archive 打包（条目反斜杠分隔），
    // unzip/bsdtar 不认，必须用 PowerShell Expand-Archive 解压
    const q = (s: string) => "'" + s.replace(/'/g, "''") + "'";
    return {
      cmd: 'powershell.exe',
      args: ['-NoProfile', '-Command',
        'Expand-Archive -LiteralPath ' + q(zip) + ' -DestinationPath ' + q(dest) + ' -Force']
    };
  }
  return { cmd: 'unzip', args: ['-o', zip, '-d', dest] };
}

// 启动失败后是否走「下载 release 版并重试一次」：仅 ENOENT（命令不存在）
// 且未显式配置路径时（配置了路径说明用户自己管）。
export function shouldAutoDownload(
  code: string | undefined, resolution: { configuredPath?: string }): boolean {
  return code === 'ENOENT' && !resolution.configuredPath;
}
