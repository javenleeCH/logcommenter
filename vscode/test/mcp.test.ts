// MCP 客户端单测：npm test（tsc 编译后 node --test dist/test/）。
// 纯逻辑覆盖：行分帧器（粘包/半包/多行/CRLF）、id 响应路由（含错误响应/
// 死亡 reject）、CLI args→MCP arguments 换算、tools/call 结果解析。
// 集成冒烟（可选）：设置 LOGCOMMENTER_TEST_CLI/_SRC/_CC 环境变量后对真实
// CLI 跑 握手→inject→缓存命中→dispose；未设置时跳过（CI plugin job 纯逻辑）。
import { test } from 'node:test';
import assert from 'node:assert';
import {
  LineFramer, ResponseRouter, JsonRpcError,
  cliArgsToToolCall, parseToolResult,
  McpClient, McpDeadError, McpError
} from '../src/mcp';

// ---------------------------------------------------------------------------
// LineFramer
// ---------------------------------------------------------------------------

test('分帧：单行完整消息', () => {
  const f = new LineFramer();
  assert.deepStrictEqual(f.feed('{"a":1}\n'), ['{"a":1}']);
  assert.strictEqual(f.remainder, '');
});

test('分帧：粘包（一次 chunk 多行）', () => {
  const f = new LineFramer();
  assert.deepStrictEqual(f.feed('{"id":1}\n{"id":2}\n{"id":3}\n'),
    ['{"id":1}', '{"id":2}', '{"id":3}']);
});

test('分帧：半包（跨 chunk 拼接）', () => {
  const f = new LineFramer();
  assert.deepStrictEqual(f.feed('{"id":'), []);
  assert.strictEqual(f.remainder, '{"id":');
  assert.deepStrictEqual(f.feed('1,"result"'), []);
  assert.deepStrictEqual(f.feed(':null}\n{"id":2}\n'),
    ['{"id":1,"result":null}', '{"id":2}']);
  assert.strictEqual(f.remainder, '');
});

test('分帧：逐字节喂入仍正确成行', () => {
  const f = new LineFramer();
  const msg = '{"jsonrpc":"2.0","id":7}\n';
  const lines: string[] = [];
  for (const ch of msg) lines.push(...f.feed(ch));
  assert.deepStrictEqual(lines, ['{"jsonrpc":"2.0","id":7}']);
});

test('分帧：CRLF 与空行', () => {
  const f = new LineFramer();
  assert.deepStrictEqual(f.feed('{"id":1}\r\n\r\n{"id":2}\r\n'),
    ['{"id":1}', '', '{"id":2}']);
});

test('分帧：尾部半包保留在 remainder', () => {
  const f = new LineFramer();
  assert.deepStrictEqual(f.feed('{"id":1}\n{"id":'), ['{"id":1}']);
  assert.strictEqual(f.remainder, '{"id":');
});

// ---------------------------------------------------------------------------
// ResponseRouter
// ---------------------------------------------------------------------------

test('路由：id 匹配 resolve（乱序响应）', async () => {
  const r = new ResponseRouter();
  const id1 = r.alloc();
  const id2 = r.alloc();
  const p1 = r.register(id1);
  const p2 = r.register(id2);
  assert.strictEqual(r.size, 2);
  assert.strictEqual(r.handle({ id: id2, result: 'second' }), true);
  assert.strictEqual(r.handle({ id: id1, result: 'first' }), true);
  assert.strictEqual(await p2, 'second');
  assert.strictEqual(await p1, 'first');
  assert.strictEqual(r.size, 0);
});

test('路由：error 响应 reject JsonRpcError（保留 code）', async () => {
  const r = new ResponseRouter();
  const id = r.alloc();
  const p = r.register(id);
  r.handle({ id, error: { code: -32602, message: 'file required' } });
  await assert.rejects(p, (e: unknown) => {
    assert.ok(e instanceof JsonRpcError);
    assert.strictEqual(e.rpcCode, -32602);
    assert.strictEqual(e.message, 'file required');
    return true;
  });
});

test('路由：通知/未知 id 不命中', () => {
  const r = new ResponseRouter();
  assert.strictEqual(r.handle({ id: null, error: { code: -32700, message: 'x' } }), false);
  assert.strictEqual(r.handle({ id: 999, result: 1 }), false);
  const id = r.alloc();
  void r.register(id);
  assert.strictEqual(r.handle({ id: id + 1, result: 1 }), false);
  assert.strictEqual(r.size, 1);
});

test('路由：rejectAll 清空全部 pending（进程死亡不挂死）', async () => {
  const r = new ResponseRouter();
  const ps = [r.register(r.alloc()), r.register(r.alloc())];
  r.rejectAll(new McpDeadError('进程退出'));
  for (const p of ps) {
    await assert.rejects(p, McpDeadError);
  }
  assert.strictEqual(r.size, 0);
});

test('路由：单条超时 reject 不影响其他', async () => {
  const r = new ResponseRouter();
  const id1 = r.alloc();
  const id2 = r.alloc();
  const p1 = r.register(id1);
  const p2 = r.register(id2);
  assert.strictEqual(r.reject(id1, new Error('timeout')), true);
  await assert.rejects(p1, /timeout/);
  r.handle({ id: id2, result: 'ok' });
  assert.strictEqual(await p2, 'ok');
});

// ---------------------------------------------------------------------------
// cliArgsToToolCall
// ---------------------------------------------------------------------------

test('换算：inject 全参数', () => {
  const call = cliArgsToToolCall([
    '--inject', '--file', 'D:/a b/sample.cpp',
    '--var', 'total', '--position', '10:8',
    '--compile-commands', 'D:/build/compile_commands.json',
    '--friend', '--template', 'std::cerr << "[obs] {var}=" << {expr};'
  ]);
  assert.ok(call);
  assert.strictEqual(call.name, 'inject');
  assert.deepStrictEqual(call.arguments, {
    file: 'D:/a b/sample.cpp',
    var: 'total',
    position: '10:8',
    compile_commands: 'D:/build/compile_commands.json',
    friend: true,
    template: 'std::cerr << "[obs] {var}=" << {expr};'
  });
});

test('换算：comment 带 marker', () => {
  const call = cliArgsToToolCall([
    '--comment', '--file', '/x/a.cpp', '--marker', 'MYTAG',
    '--compile-commands', '/x/cc.json'
  ]);
  assert.ok(call);
  assert.strictEqual(call.name, 'comment');
  assert.strictEqual(call.arguments.marker, 'MYTAG');
  assert.strictEqual(call.arguments.compile_commands, '/x/cc.json');
});

test('换算：strip 无需 compile_commands', () => {
  const call = cliArgsToToolCall(['--strip', '--file', '/x/dir']);
  assert.ok(call);
  assert.strictEqual(call.name, 'strip');
  assert.deepStrictEqual(call.arguments, { file: '/x/dir' });
});

test('换算：整行注入（无 --var，仅 --position）', () => {
  const call = cliArgsToToolCall([
    '--inject', '--file', '/x/a.cpp', '--position', '5:1',
    '--compile-commands', '/x/cc.json'
  ]);
  assert.ok(call);
  assert.strictEqual(call.arguments.var, undefined);
  assert.strictEqual(call.arguments.position, '5:1');
});

test('换算：未知旗标/缺必需参数 → undefined（回退 CLI）', () => {
  // 未知旗标
  assert.strictEqual(cliArgsToToolCall(
    ['--inject', '--file', 'a.cpp', '--compile-commands', 'c.json', '--future-flag']),
    undefined);
  // 无动作
  assert.strictEqual(cliArgsToToolCall(['--file', 'a.cpp']), undefined);
  // inject 缺 compile_commands
  assert.strictEqual(cliArgsToToolCall(['--inject', '--file', 'a.cpp']), undefined);
  // 缺 file
  assert.strictEqual(cliArgsToToolCall(
    ['--comment', '--compile-commands', 'c.json']), undefined);
  // 值旗标缺值
  assert.strictEqual(cliArgsToToolCall(
    ['--inject', '--file']), undefined);
  // 空数组
  assert.strictEqual(cliArgsToToolCall([]), undefined);
});

// ---------------------------------------------------------------------------
// parseToolResult
// ---------------------------------------------------------------------------

test('结果解析：正常 TextEdit JSON 文本', () => {
  const out = parseToolResult({
    content: [{ type: 'text', text: '{"file":"a.cpp","edits":[]}' }]
  });
  assert.strictEqual(out.text, '{"file":"a.cpp","edits":[]}');
  assert.strictEqual(out.warning, '');
  assert.strictEqual(out.isError, false);
});

test('结果解析：warning 项去前缀（对齐 CLI stderr 文本）', () => {
  const out = parseToolResult({
    content: [
      { type: 'text', text: '{"file":"a.cpp","edits":[]}' },
      { type: 'text', text: 'warning: file not found in compile_commands: a.cpp' }
    ]
  });
  assert.strictEqual(out.warning, 'file not found in compile_commands: a.cpp');
  assert.strictEqual(out.isError, false);
});

test('结果解析：isError=true（错误消息在 text）', () => {
  const out = parseToolResult({
    content: [{ type: 'text', text: 'error: clang tool failed with code 1' }],
    isError: true
  });
  assert.strictEqual(out.isError, true);
  assert.strictEqual(out.text, 'error: clang tool failed with code 1');
});

test('结果解析：畸形响应抛 McpError', () => {
  assert.throws(() => parseToolResult(null), McpError);
  assert.throws(() => parseToolResult({}), McpError);
  assert.throws(() => parseToolResult({ content: [] }), McpError);
  assert.throws(() => parseToolResult({ content: [{ type: 'image' }] }), McpError);
});

// ---------------------------------------------------------------------------
// 集成冒烟（可选）：真实 CLI 的 握手→inject→缓存命中→dispose
// ---------------------------------------------------------------------------

const cli = process.env.LOGCOMMENTER_TEST_CLI;
const src = process.env.LOGCOMMENTER_TEST_SRC;
const cc = process.env.LOGCOMMENTER_TEST_CC;

test('集成：MCP 握手/inject/缓存命中/dispose', { skip: !(cli && src && cc) },
    async () => {
  const client = await McpClient.start({ bin: cli!, requestTimeoutMs: 60000 });
  try {
    assert.strictEqual(client.alive, true);
    const args = { file: src!, compile_commands: cc!, var: 'total' };
    const t0 = Date.now();
    const out1 = await client.callTool('inject', args);
    const cold = Date.now() - t0;
    assert.strictEqual(out1.isError, false);
    const d1 = JSON.parse(out1.text) as { edits: unknown[] };
    assert.ok(d1.edits.length > 0, 'inject 应产出 edit');
    const t1 = Date.now();
    const out2 = await client.callTool('inject', args);
    const hit = Date.now() - t1;
    // 缓存命中：输出字节级一致且显著更快（AST 常驻免重 parse）
    assert.strictEqual(out2.text, out1.text);
    assert.ok(hit < cold, `缓存命中应更快：cold=${cold}ms hit=${hit}ms`);
    // strip 无需 compile_commands
    const s = await client.callTool('strip', { file: src! });
    assert.strictEqual(s.isError, false);
    JSON.parse(s.text);
  } finally {
    client.dispose();
  }
  assert.strictEqual(client.alive, false);
  // dispose 后调用必须立即 reject（不挂死）
  await assert.rejects(
    client.callTool('strip', { file: src! }), McpDeadError);
});