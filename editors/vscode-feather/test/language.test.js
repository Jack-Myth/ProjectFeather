'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const { pathToFileURL } = require('node:url');
const { FeatherLspClient, resolveCompilerExecutable } = require('../src/lspClient');

const REPO_ROOT = path.resolve(__dirname, '..', '..', '..');
const FIXTURE_DIR = path.join(REPO_ROOT, 'tests', 'fixtures', 'syntax');

function findFeatherc() {
  for (const sub of ['custom-syntax', 'debug', 'release']) {
    const exe = path.join(REPO_ROOT, 'build', sub, process.platform === 'win32' ? 'featherc.exe' : 'featherc');
    if (fs.existsSync(exe)) return exe;
  }
  return null;
}

test('resolveCompilerExecutable prefers configured path then workspace build', () => {
  const existing = new Set([path.join('C:\\ws', 'build', 'debug', 'featherc.exe')]);
  assert.equal(
    resolveCompilerExecutable('C:\\ws', 'featherc', p => existing.has(p), 'win32'),
    'featherc'
  );
  assert.equal(
    resolveCompilerExecutable('C:\\ws', '', p => existing.has(p), 'win32'),
    path.join('C:\\ws', 'build', 'debug', 'featherc.exe')
  );
  assert.equal(
    resolveCompilerExecutable('C:\\ws', 'tools/featherc.exe', () => false, 'win32'),
    path.resolve('C:\\ws', 'tools/featherc.exe')
  );
});

test('featherc --lsp serves semanticTokens, completion, hover, definition, and diagnostics for native, VB, and Python .fe files', async t => {
  const featherc = findFeatherc();
  if (!featherc) {
    t.skip('featherc executable not built yet');
    return;
  }

  const diagsByUri = new Map();
  let diagWaiter = null;
  const client = new FeatherLspClient({
    executable: featherc,
    rootUri: pathToFileURL(REPO_ROOT).toString(),
    onDiagnostics(uri, diags) {
      diagsByUri.set(uri, diags);
      if (diagWaiter) {
        const fn = diagWaiter;
        diagWaiter = null;
        fn(uri, diags);
      }
    }
  });
  t.after(() => client.dispose());

  const init = await client.start();
  assert.equal(init.serverInfo.name, 'featherc-lsp');
  assert.ok(init.capabilities.semanticTokensProvider);

  // 1. 打开 VB 风格 mixed-vb.fe（导入原生 mixed-native.fe）
  const vbFile = path.join(FIXTURE_DIR, 'mixed-vb.fe');
  const vbUri = pathToFileURL(vbFile).toString();
  const vbText = fs.readFileSync(vbFile, 'utf8');
  const waitVbDiag = new Promise(resolve => { diagWaiter = resolve; });
  client.notify('textDocument/didOpen', {
    textDocument: { uri: vbUri, languageId: 'feather', version: 1, text: vbText }
  });
  await waitVbDiag;
  assert.deepEqual(diagsByUri.get(vbUri), []);

  // 语义高亮非空
  const vbTokens = await client.request('textDocument/semanticTokens/full', { textDocument: { uri: vbUri } });
  assert.ok(Array.isArray(vbTokens.data) && vbTokens.data.length > 0);

  // 点号成员补全：nativeMod.Triple
  const lines = vbText.split(/\r?\n/);
  const callLine = lines.findIndex(l => l.includes('nativeMod.Triple'));
  const dotCol = lines[callLine].indexOf('nativeMod.') + 'nativeMod.'.length;
  const vbCompletions = await client.request('textDocument/completion', {
    textDocument: { uri: vbUri },
    position: { line: callLine, character: dotCol }
  });
  assert.ok(vbCompletions.some(item => item.label === 'Triple'));

  // 关键字与类型补全保留 .fgrammar 原始大小写（如 Dim / Number）
  const vbTopCompletions = await client.request('textDocument/completion', {
    textDocument: { uri: vbUri },
    position: { line: callLine, character: 0 }
  });
  assert.ok(vbTopCompletions.some(item => item.label === 'Dim'));
  assert.ok(vbTopCompletions.some(item => item.label === 'Number'));

  // 跨文件跳转：从 VB 的 nativeMod.Triple 跳转到原生 mixed-native.fe
  const vbDef = await client.request('textDocument/definition', {
    textDocument: { uri: vbUri },
    position: { line: callLine, character: dotCol + 2 }
  });
  assert.ok(vbDef && vbDef.uri.endsWith('mixed-native.fe'));

  // 悬停提示
  const vbHover = await client.request('textDocument/hover', {
    textDocument: { uri: vbUri },
    position: { line: callLine, character: dotCol + 2 }
  });
  assert.ok(vbHover && vbHover.contents.value.includes('Triple'));

  // 2. 编辑态容错：在 VB 文件里写残缺的 `nativeMod.` 产生诊断报错，但快照仍能补全 Triple
  const brokenText = vbText.replace('nativeMod.Triple(a + b)', 'nativeMod.');
  const waitBroken = new Promise(resolve => { diagWaiter = resolve; });
  client.notify('textDocument/didChange', {
    textDocument: { uri: vbUri, version: 2 },
    contentChanges: [{ text: brokenText }]
  });
  await waitBroken;
  assert.ok((diagsByUri.get(vbUri) || []).length > 0, 'broken VB file should report diagnostics');

  const fallbackCompletions = await client.request('textDocument/completion', {
    textDocument: { uri: vbUri },
    position: { line: callLine, character: dotCol }
  });
  assert.ok(fallbackCompletions.some(item => item.label === 'Triple'), 'snapshot fallback should still complete Triple');

  // 恢复 mixed-vb.fe 为合法源码，验证后续跨文件引用实时恢复正常
  const waitRestore = new Promise(resolve => { diagWaiter = resolve; });
  client.notify('textDocument/didChange', {
    textDocument: { uri: vbUri, version: 3 },
    contentChanges: [{ text: vbText }]
  });
  await waitRestore;
  assert.deepEqual(diagsByUri.get(vbUri), []);

  // 3. 打开 Python 风格 mixed-py.fe，跨文件跳转到 VB 风格的 mixed-vb.fe
  const pyFile = path.join(FIXTURE_DIR, 'mixed-py.fe');
  const pyUri = pathToFileURL(pyFile).toString();
  const pyText = fs.readFileSync(pyFile, 'utf8');
  const waitPyDiag = new Promise(resolve => { diagWaiter = resolve; });
  client.notify('textDocument/didOpen', {
    textDocument: { uri: pyUri, languageId: 'feather', version: 1, text: pyText }
  });
  await waitPyDiag;
  assert.deepEqual(diagsByUri.get(pyUri), []);

  const pyLines = pyText.split(/\r?\n/);
  const pyCallLine = pyLines.findIndex(l => l.includes('vbMod.AddAndTriple'));
  const pyMemberCol = pyLines[pyCallLine].indexOf('vbMod.') + 'vbMod.'.length + 2;
  const pyDef = await client.request('textDocument/definition', {
    textDocument: { uri: pyUri },
    position: { line: pyCallLine, character: pyMemberCol }
  });
  assert.ok(pyDef && pyDef.uri.endsWith('mixed-vb.fe'));
});
