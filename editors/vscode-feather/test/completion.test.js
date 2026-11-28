'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const { KEYWORDS, BUILTINS, SNIPPETS } = require('../src/completion');
const { indexSource, insight } = require('../src/types');

function cursor(text) {
  const offset = text.indexOf('|');
  return insight(indexSource(text.replace('|', '')), offset);
}
function names(info) { return info.complete().symbols.map(s => s.name); }

test('language vocabulary and snippets', () => {
  for (const keyword of ['export', 'class', 'extend', 'implement', 'override', 'static', 'as'])
    assert.ok(KEYWORDS.some(([name]) => name === keyword));
  assert.ok(BUILTINS.some(([name]) => name === 'import'));
  for (const name of ['def', 'class', 'interface', 'lambda', 'lambda0'])
    assert.ok(SNIPPETS.some(([key]) => key === name));
});
test('variables, function and lambda parameters follow lexical scope', () => {
  const info = cursor('var global = 2; def f(other) {} var fn = @(x = byte(1), y = "),") { var local = 4; | var later = 2; };');
  assert.deepEqual(names(info).sort(), ['f', 'fn', 'global', 'local', 'x', 'y']);
});
test('comments and strings do not declare symbols', () => {
  assert.deepEqual(names(cursor('// var ignored = 1;\nvar text = "def fake()"; |')), ['text']);
  assert.ok(cursor('// boss.|').hidden);
  assert.ok(cursor('var s = "boss.|";').hidden);
});
test('instance, class, and dynamic have different completions', () => {
  const base = 'class Map { var length: number; static def Empty(): Map {} def Size(): number {} } ';
  assert.deepEqual(names(cursor(base + 'var m = Map(); m.|')), ['length', 'Size']);
  assert.deepEqual(names(cursor(base + 'Map.|')), ['Empty', 'Size']);
  assert.deepEqual(names(cursor(base + 'var m: dynamic = Map(); m.|')), []);
  assert.deepEqual(names(cursor(base + 'var m: dynamic = Map(); (m as Map).|')), ['length', 'Size']);
  assert.deepEqual(names(cursor(base + 'Map.Empty().|')), ['length', 'Size']);
});
test('signatures retain parameter types and default expressions', () => {
  const source = 'class C { def Hit(n: number, b: byte = byte(1)): bool {} } var hit = C.Hit; ';
  const info = cursor(source + 'hit.Invoke(C(), |');
  const { fn, active } = info.signature();
  assert.equal(info.label(fn), 'def Invoke(this: C, n: number, b: byte = byte(1)): bool');
  assert.equal(active, 1);
  assert.deepEqual(names(cursor(source + 'hit.|')), ['Invoke']);
});
test('type annotations and hover', () => {
  const source = 'interface I { def Hit(x: number): bool; } class Enemy implement I { def Hit(x: number): bool {} } ';
  assert.ok(names(cursor(source + 'var e: |')).includes('I'));
  const hover = cursor(source + 'var e = Enemy(); e.H|it(1);');
  assert.equal(hover.label(hover.hover()), 'def Hit(x: number): bool');
  const local = cursor(source + 'var |e = Enemy();');
  assert.equal(local.label(local.hover()), 'e: Enemy');
});
test('source imports expose exported declarations and transitive inherited members', () => {
  const fixture = name => fs.readFileSync(path.resolve(__dirname, '../../../tests/fixtures', name + '.fe'), 'utf8');
  const modules = new Map(['oop-base', 'oop-main', 'oop-leaf'].map(name => ['./' + name, indexSource(fixture(name))]));
  const leaf = modules.get('./oop-leaf');
  const at = text => insight(leaf, leaf.source.indexOf(text) + text.length, (_, name) => modules.get(name));
  assert.deepEqual(names(at('if (boss.')).sort(), ['Hit', 'Remaining', 'hp']);
  assert.deepEqual(names(at('method.')), ['Invoke']);
  assert.deepEqual(names(at('if (combat.')).sort(), ['Apply', 'Damageable', 'Enemy', 'Lookup']);
  const middle = modules.get('./oop-main');
  assert.deepEqual(names(insight(middle, middle.source.indexOf('this.') + 5, (_, n) => modules.get(n))).sort(), ['Hit', 'Remaining', 'hp']);
});
