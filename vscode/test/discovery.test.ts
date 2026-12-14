// compile_commands 探测单测：npm test（tsc 编译后 node --test dist/test/）。
// 覆盖：起点命中、逐级向上（就近优先）、到根仍未命中、配置覆盖、缓存命中/失效。
// 命中用例用 os.tmpdir() 临时目录（不依赖真实仓库布局）；未命中用例注入 exists
// （保证确定性：临时目录的祖先链上碰巧有 compile_commands.json 也不会误命中）。
import { test } from 'node:test';
import assert from 'node:assert';
import * as fs from 'fs';
import * as os from 'os';
import * as path from 'path';
import {
  findCompileCommands, compileCommandsCacheKey, CompileCommandsNotFoundError
} from '../src/discovery';

function makeTempDir(): string {
  return fs.mkdtempSync(path.join(os.tmpdir(), 'logc-cc-'));
}

function touch(file: string): string {
  fs.mkdirSync(path.dirname(file), { recursive: true });
  fs.writeFileSync(file, '[]');
  return file;
}

test('探测：起点目录命中', () => {
  const dir = makeTempDir();
  try {
    const file = touch(path.join(dir, 'compile_commands.json'));
    const r = findCompileCommands(dir);
    assert.strictEqual(r.path, file);
    assert.strictEqual(r.source, 'walk');
    assert.strictEqual(r.cacheKey, compileCommandsCacheKey(dir));
    assert.strictEqual(r.cacheKey, 'cc:' + dir);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('探测：逐级向上命中（就近优先）', () => {
  const root = makeTempDir();
  try {
    const top = touch(path.join(root, 'compile_commands.json'));
    const near = touch(path.join(root, 'a', 'b', 'compile_commands.json'));
    // a/b/c：最近的是 a/b
    const start = path.join(root, 'a', 'b', 'c');
    fs.mkdirSync(start, { recursive: true });
    assert.strictEqual(findCompileCommands(start).path, near);
    // a/b（自身命中）
    assert.strictEqual(findCompileCommands(path.join(root, 'a', 'b')).path, near);
    // x/y：中途没有，向上找到根下的那个
    const start2 = path.join(root, 'x', 'y');
    fs.mkdirSync(start2, { recursive: true });
    const r = findCompileCommands(start2);
    assert.strictEqual(r.path, top);
    assert.strictEqual(r.source, 'walk');
  } finally {
    fs.rmSync(root, { recursive: true, force: true });
  }
});

test('探测：到根仍未命中 → 抛错并提示可配置', () => {
  const start = path.join(os.tmpdir(), 'logc-cc-missing', 'a', 'b');
  const probed: string[] = [];
  assert.throws(
    () => findCompileCommands(start, {
      exists: p => { probed.push(p); return false; }
    }),
    (e: unknown) => {
      assert.ok(e instanceof CompileCommandsNotFoundError);
      assert.ok(e instanceof Error);
      assert.match(e.message, /未找到 compile_commands\.json/);
      assert.ok(e.message.includes(start), '错误消息应带探测起点');
      assert.ok(e.message.includes('logcommenter.compileCommands'), '错误消息应提示配置项');
      return true;
    });
  // 自起点逐级向上，每级只探一次，最后停在根目录
  assert.strictEqual(probed[0], path.join(start, 'compile_commands.json'));
  const last = probed[probed.length - 1];
  assert.strictEqual(last, path.join(path.parse(start).root, 'compile_commands.json'));
  assert.strictEqual(path.dirname(last), path.dirname(path.dirname(last)),
    '最后一个候选必须在根目录（再向上 dirname 不变）');
});

test('探测：配置覆盖（非空配置直接采用，不探测）', () => {
  const probed: string[] = [];
  const r = findCompileCommands('/any/start', {
    configured: '/custom/cc.json',
    cached: '/cached/compile_commands.json',
    exists: p => { probed.push(p); return true; }
  });
  assert.strictEqual(r.path, '/custom/cc.json');
  assert.strictEqual(r.source, 'configured');
  assert.deepStrictEqual(probed, [], '配置非空时不应做任何存在性探测');
});

test('探测：配置优先于起点目录里真实存在的文件', () => {
  const dir = makeTempDir();
  try {
    touch(path.join(dir, 'compile_commands.json'));
    const configured = path.join(dir, 'elsewhere', 'cc.json');
    const r = findCompileCommands(dir, { configured });
    assert.strictEqual(r.path, configured);
    assert.strictEqual(r.source, 'configured');
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('探测：配置值原样返回（空白字符串也按已配置处理，保持旧行为）', () => {
  const r = findCompileCommands('/any/start', { configured: '  ', exists: () => true });
  assert.strictEqual(r.path, '  ');
  assert.strictEqual(r.source, 'configured');
});

test('探测：缓存命中（文件仍在）直接采用，不再逐级探测', () => {
  const dir = makeTempDir();
  try {
    const file = touch(path.join(dir, 'compile_commands.json'));
    const probed: string[] = [];
    const r = findCompileCommands(path.join(dir, 'deep'), {
      cached: file,
      exists: p => { probed.push(p); return fs.existsSync(p); }
    });
    assert.strictEqual(r.path, file);
    assert.strictEqual(r.source, 'cached');
    assert.deepStrictEqual(probed, [file], '缓存命中只校验缓存路径一次');
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('探测：缓存失效（文件已删）→ 重新逐级探测', () => {
  const dir = makeTempDir();
  try {
    const file = touch(path.join(dir, 'compile_commands.json'));
    const stale = path.join(dir, 'stale', 'compile_commands.json');
    const r = findCompileCommands(dir, { cached: stale });
    assert.strictEqual(r.path, file);
    assert.strictEqual(r.source, 'walk');
    // 配置优先于缓存
    const r2 = findCompileCommands(dir, { configured: 'X', cached: file });
    assert.strictEqual(r2.path, 'X');
    assert.strictEqual(r2.source, 'configured');
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('探测：缓存键 = cc: + 起点目录', () => {
  assert.strictEqual(compileCommandsCacheKey('/a/b'), 'cc:/a/b');
  assert.strictEqual(compileCommandsCacheKey('D:\\ws\\src'), 'cc:D:\\ws\\src');
});
