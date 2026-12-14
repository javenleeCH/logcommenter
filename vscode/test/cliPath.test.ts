// CLI 路径解析与自动下载计划单测：npm test（tsc 编译后 node --test dist/test/）。
// 覆盖：配置绝对/相对/留空各分支、globalStorage 优先于 PATH、都没有时走下载回退、
// Windows 与非 Windows 的二进制名/解压命令差异。
// 平台与存在性判断全部注入（不依赖运行平台）；真实文件系统用例只动 os.tmpdir()。
import { test } from 'node:test';
import assert from 'node:assert';
import * as fs from 'fs';
import * as os from 'os';
import * as path from 'path';
import {
  cliBinaryName, globalStorageCliDir, globalStorageCliBin, resolveCliPath,
  isAutoDownloadSupported, releaseAssetName, releaseAssetUrl, extractZipCommand,
  shouldAutoDownload, RELEASE_BASE
} from '../src/cliPath';

function makeTempDir(): string {
  return fs.mkdtempSync(path.join(os.tmpdir(), 'logc-cli-'));
}

function touch(file: string): string {
  fs.mkdirSync(path.dirname(file), { recursive: true });
  fs.writeFileSync(file, '');
  return file;
}

const GS = path.resolve(os.tmpdir(), 'logc-globalstorage');
const WS = path.resolve(os.tmpdir(), 'logc-workspace');

test('二进制名：Windows 带 .exe，其他平台不带', () => {
  assert.strictEqual(cliBinaryName('win32'), 'logcommenter.exe');
  assert.strictEqual(cliBinaryName('linux'), 'logcommenter');
  assert.strictEqual(cliBinaryName('darwin'), 'logcommenter');
  // 默认取当前平台
  assert.strictEqual(cliBinaryName(), cliBinaryName(process.platform));
});

test('自动下载目录布局：<globalStorage>/cli/<平台二进制>', () => {
  assert.strictEqual(globalStorageCliDir('/gs'), path.join('/gs', 'cli'));
  assert.strictEqual(globalStorageCliBin('/gs', 'win32'),
    path.join('/gs', 'cli', 'logcommenter.exe'));
  assert.strictEqual(globalStorageCliBin('/gs', 'linux'),
    path.join('/gs', 'cli', 'logcommenter'));
  assert.strictEqual(globalStorageCliBin('/gs'), globalStorageCliBin('/gs', process.platform));
});

test('CLI 路径：配置绝对路径直接用（不探测存在性）', () => {
  const abs = path.resolve(os.tmpdir(), 'tools', 'logcommenter.exe');
  const probed: string[] = [];
  const r = resolveCliPath({
    configured: abs,
    workspaceRoot: WS, // 绝对路径不受 workspace 根影响
    globalStoragePath: GS,
    platform: 'win32',
    exists: p => { probed.push(p); return false; }
  });
  assert.strictEqual(r.bin, abs);
  assert.strictEqual(r.configuredPath, abs);
  assert.strictEqual(r.source, 'configured');
  assert.deepStrictEqual(probed, [], '配置路径不做存在性探测（由调用方前置检查）');
});

test('CLI 路径：相对路径按 workspace 根解析', () => {
  const rel = path.join('tools', 'logcommenter.exe');
  const r = resolveCliPath({
    configured: rel, workspaceRoot: WS, globalStoragePath: GS, platform: 'win32'
  });
  assert.strictEqual(r.bin, path.resolve(WS, rel));
  assert.strictEqual(r.configuredPath, path.resolve(WS, rel));
  assert.strictEqual(r.source, 'configured');
  assert.ok(path.isAbsolute(r.bin));
  // 首尾空白先 trim 再解析
  const r2 = resolveCliPath({
    configured: '  ' + rel + '  ', workspaceRoot: WS, globalStoragePath: GS, platform: 'win32'
  });
  assert.strictEqual(r2.bin, path.resolve(WS, rel));
  // 无 workspace 根：保持相对（旧行为，交给 spawn 按 cwd 找）
  const r3 = resolveCliPath({
    configured: rel, globalStoragePath: GS, platform: 'win32'
  });
  assert.strictEqual(r3.bin, rel);
  assert.strictEqual(r3.configuredPath, rel);
  assert.strictEqual(r3.source, 'configured');
});

test('CLI 路径：留空 + 已自动下载 → globalStorage/cli 下平台二进制', () => {
  for (const [platform, name] of [
    ['win32', 'logcommenter.exe'], ['linux', 'logcommenter']
  ] as const) {
    const gs = makeTempDir();
    try {
      const bin = touch(globalStorageCliBin(gs, platform));
      assert.strictEqual(path.basename(bin), name);
      // 默认 exists（真实 fs）
      const r = resolveCliPath({ configured: '', workspaceRoot: WS, globalStoragePath: gs, platform });
      assert.strictEqual(r.bin, bin);
      assert.strictEqual(r.source, 'auto');
      assert.strictEqual(r.configuredPath, undefined, '未配置路径时不得带 configuredPath');
      // 空白配置等同留空
      const r2 = resolveCliPath({ configured: '   ', globalStoragePath: gs, platform });
      assert.strictEqual(r2.bin, bin);
      assert.strictEqual(r2.source, 'auto');
    } finally {
      fs.rmSync(gs, { recursive: true, force: true });
    }
  }
});

test('CLI 路径：留空 + 未下载 → PATH 裸名（Windows 带 .exe）', () => {
  for (const [platform, name] of [
    ['win32', 'logcommenter.exe'], ['linux', 'logcommenter'], ['darwin', 'logcommenter']
  ] as const) {
    const r = resolveCliPath({
      configured: '', workspaceRoot: WS, globalStoragePath: GS, platform,
      exists: () => false
    });
    assert.strictEqual(r.bin, name);
    assert.strictEqual(r.source, 'path');
    assert.strictEqual(r.configuredPath, undefined);
  }
});

test('CLI 路径：globalStorage 优先于 PATH（只探 auto 一次，PATH 交给 spawn）', () => {
  const auto = globalStorageCliBin(GS, 'linux');
  const probed: string[] = [];
  const r = resolveCliPath({
    configured: '', workspaceRoot: WS, globalStoragePath: GS, platform: 'linux',
    exists: p => { probed.push(p); return p === auto; }
  });
  assert.strictEqual(r.bin, auto);
  assert.strictEqual(r.source, 'auto');
  assert.deepStrictEqual(probed, [auto], 'PATH 裸名不做存在性探测（由 spawn 报 ENOENT）');
});

test('CLI 路径：二进制名与平台不符不算命中（如 Windows 只有无 .exe 的文件）', () => {
  const gs = makeTempDir();
  try {
    touch(path.join(gs, 'cli', 'logcommenter')); // 非 Windows 平台名
    const r = resolveCliPath({ configured: '', globalStoragePath: gs, platform: 'win32' });
    assert.strictEqual(r.bin, 'logcommenter.exe');
    assert.strictEqual(r.source, 'path');
    const r2 = resolveCliPath({ configured: '', globalStoragePath: gs, platform: 'linux' });
    assert.strictEqual(r2.bin, path.join(gs, 'cli', 'logcommenter'));
    assert.strictEqual(r2.source, 'auto');
  } finally {
    fs.rmSync(gs, { recursive: true, force: true });
  }
});

test('下载回退：仅 ENOENT 且未配置路径时才下载重试', () => {
  const pathRes = resolveCliPath({
    configured: '', globalStoragePath: GS, platform: 'linux', exists: () => false
  });
  assert.strictEqual(pathRes.source, 'path');
  assert.strictEqual(shouldAutoDownload('ENOENT', pathRes), true);
  assert.strictEqual(shouldAutoDownload('EACCES', pathRes), false);
  assert.strictEqual(shouldAutoDownload(undefined, pathRes), false);
  // 配置了路径：用户自己管，不下载
  const cfgRes = resolveCliPath({
    configured: '/x/logcommenter', globalStoragePath: GS, platform: 'linux'
  });
  assert.strictEqual(shouldAutoDownload('ENOENT', cfgRes), false);
  // 已下载命中但 spawn 仍 ENOENT：同样允许走下载重试（与旧行为一致）
  const autoRes = resolveCliPath({
    configured: '', globalStoragePath: GS, platform: 'linux', exists: () => true
  });
  assert.strictEqual(autoRes.source, 'auto');
  assert.strictEqual(shouldAutoDownload('ENOENT', autoRes), true);
});

test('下载计划：release latest 平台资产名与 URL', () => {
  assert.strictEqual(isAutoDownloadSupported('win32'), true);
  assert.strictEqual(isAutoDownloadSupported('linux'), true);
  assert.strictEqual(isAutoDownloadSupported('darwin'), false);
  assert.strictEqual(releaseAssetName('win32'), 'logcommenter-windows-x86_64.zip');
  assert.strictEqual(releaseAssetName('linux'), 'logcommenter-linux-x86_64.zip');
  assert.strictEqual(releaseAssetUrl('win32'), RELEASE_BASE + 'logcommenter-windows-x86_64.zip');
  assert.strictEqual(releaseAssetUrl('linux'), RELEASE_BASE + 'logcommenter-linux-x86_64.zip');
  assert.strictEqual(RELEASE_BASE,
    'https://github.com/javenleeCH/logcommenter/releases/latest/download/');
  assert.throws(() => releaseAssetName('darwin'),
    /CLI 自动下载暂仅支持 Windows\/Linux/);
});

test('解压命令：Windows 用 PowerShell Expand-Archive，其他平台 unzip', () => {
  const w = extractZipCommand("C:\\a b\\it's.zip", 'C:\\dest dir', 'win32');
  assert.strictEqual(w.cmd, 'powershell.exe');
  assert.deepStrictEqual(w.args, ['-NoProfile', '-Command',
    "Expand-Archive -LiteralPath 'C:\\a b\\it''s.zip' -DestinationPath 'C:\\dest dir' -Force"]);
  const l = extractZipCommand('/tmp/a.zip', '/tmp/dest', 'linux');
  assert.strictEqual(l.cmd, 'unzip');
  assert.deepStrictEqual(l.args, ['-o', '/tmp/a.zip', '-d', '/tmp/dest']);
  // 默认取当前平台
  assert.deepStrictEqual(extractZipCommand('/tmp/a.zip', '/tmp/dest'),
    extractZipCommand('/tmp/a.zip', '/tmp/dest', process.platform));
});
