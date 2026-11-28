'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const { registerLanguage } = require('../src/language');

test('providers use unsaved module declarations and invalidate changed documents', () => {
  const folder = path.resolve(__dirname, '../../../tests/fixtures');
  function document(file) {
    const fsPath = path.join(folder, file);
    return {
      uri: { fsPath, scheme: 'file' }, text: fs.readFileSync(fsPath, 'utf8'), version: 1,
      getText() { return this.text; }, offsetAt(n) { return n; }, positionAt(n) { return n; }
    };
  }
  const base = document('oop-base.fe'), leaf = document('oop-leaf.fe');
  const api = {};
  class Item { constructor(label) { this.label = label; } }
  const vscode = {
    CompletionItemKind: {}, InlayHintKind: {}, CompletionItem: Item, SnippetString: Item, ParameterInformation: Item,
    SignatureHelp: class { }, SignatureInformation: Item, Hover: Item,
    MarkdownString: class { appendCodeblock(s) { return s; } },
    InlayHint: class { constructor(offset, label) { this.offset = offset; this.label = label; } },
    languages: {}, workspace: { textDocuments: [leaf, base], onDidCloseTextDocument() { } }
  };
  for (const provider of ['Definition', 'CompletionItem', 'InlayHints', 'SignatureHelp', 'Hover']) {
    vscode.languages['register' + provider + 'Provider'] = (_, p) => Object.assign(api, p);
  }
  registerLanguage(vscode, { subscriptions: [] });
  const after = text => leaf.text.indexOf(text) + text.length;
  function fields() { return api.provideCompletionItems(leaf, after('if (boss.')).map(i => i.label); }
  assert.ok(fields().includes('hp'));
  base.text = base.text.replace('var hp', 'var changed: bool;\n var hp');
  base.version++;
  assert.ok(fields().includes('changed'));
  assert.equal(api.provideHover(leaf, after('if (boss.Rem')).label, 'def Remaining(): number');
  const call = api.provideSignatureHelp(leaf, after('method.Invoke(boss,'));
  assert.equal(call.activeParameter, 1);
  assert.equal(call.signatures[0].parameters[0].label, 'this: Damageable');
  const hints = api.provideInlayHints(leaf, { start: 0, end: leaf.text.length });
  assert.ok(hints.some(h => h.label === ': FinalBoss'));
  assert.ok(hints.some(h => h.label === ': Damageable.Hit'));

  base.text = 'export declare def GetExitCodeProcess(process: pointer, byref code: uint32): int32 from "kernel32.dll" as ReadCode;';
  leaf.text = 'var api = import("./oop-base"); var result = api.ReadCode(null, byref code);';
  base.version++;
  leaf.version++;
  const foreign = api.provideSignatureHelp(leaf, after('api.ReadCode(null,'));
  assert.equal(foreign.activeParameter, 1);
  assert.equal(foreign.signatures[0].parameters[1].label, 'byref code: uint32');
  assert.match(foreign.signatures[0].label, /GetExitCodeProcess.*as ReadCode/);
  assert.ok(api.provideInlayHints(leaf, { start: 0, end: leaf.text.length }).some(h => h.label === ': number'));
  assert.ok(!api.provideCompletionItems(leaf, after('api.')).some(item => item.label === 'GetExitCodeProcess'));

  leaf.text = 'def Increment(byref value: number) { value = value + 1; } var n = 1; Increment(byref n);';
  leaf.version++;
  assert.equal(api.provideSignatureHelp(leaf, leaf.text.lastIndexOf('Increment(') + 10)
    .signatures[0].parameters[0].label, 'byref value: number');

  leaf.text = 'type Transform = (value: number, string) -> number; def Use(fn: Transform) { var result = fn(3, "x"); }';
  leaf.version++;
  const callback = api.provideSignatureHelp(leaf, after('fn(3,'));
  assert.equal(callback.activeParameter, 1);
  assert.deepEqual(callback.signatures[0].parameters.map(p => p.label), ['value: number', 'string']);
  assert.ok(api.provideInlayHints(leaf, { start: 0, end: leaf.text.length }).some(h => h.label === ': number'));

  leaf.text = 'declare def Convert(value: int32): int32; declare def Set(fn: Convert): void from "a.dll";';
  leaf.version++;
  assert.match(api.provideHover(leaf, after('def Conv')).label, /declare def Convert/);
  assert.ok(api.provideCompletionItems(leaf, after('fn:')).some(item => item.label === 'Convert'));

  const declarations = fs.mkdtempSync(path.join(require('node:os').tmpdir(), 'feather-declarations-'));
  try {
    fs.writeFileSync(path.join(declarations, 'stdio.fdecl'),
      'export class Console { static def PrintLine(value: dynamic): void {} }');
    fs.writeFileSync(path.join(declarations, 'audio.fdecl'),
      'export class Sound { def Seek(seconds: number): bool {} }\nexport def Open(path: string): Sound {}');
    vscode.workspace.getConfiguration = () => ({ get: () => declarations });
    leaf.text = 'var stdio = import("stdio"); stdio.Console.PrintLine("hello");';
    leaf.version++;
    assert.ok(api.provideCompletionItems(leaf, after('stdio.Console.')).some(item => item.label === 'PrintLine'));
    assert.equal(api.provideSignatureHelp(leaf, after('PrintLine(')).signatures[0].label, 'static def PrintLine(value: dynamic): void');
    leaf.text = 'var a = import("audio"); var s = a.Open("test.wav"); s.Seek(1);';
    leaf.version++;
    assert.ok(api.provideCompletionItems(leaf, after('s.')).some(item => item.label === 'Seek'));
    assert.equal(api.provideSignatureHelp(leaf, after('s.Seek(')).signatures[0].label, 'def Seek(seconds: number): bool');
  } finally {
    fs.rmSync(declarations, { recursive: true });
  }
});

test('metamethods infer missing member and call results', () => {
  const { indexSource, insight } = require('../src/types');
  const source = 'class Bag { var title: string; def meta:index(key: string): number {} def meta:call(): bool {} } ' +
    'def test(b: Bag, k: string) { var f = b.title; var n = b.missing; var x = b[k]; var y = b(); }';
  const mod = indexSource(source);
  const hints = Object.fromEntries(mod.locals.filter(s => s.init).map(s => [s.name, insight(mod, s.token.start).hint(s)]));
  assert.deepEqual(hints, { f: 'string', n: 'number', x: 'dynamic', y: 'bool' });
});
