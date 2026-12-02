'use strict';

const primitives = ['number', 'byte', 'bool', 'string', 'dynamic', 'void', 'pointer', 'ByteBuffer', 'Array', 'Error'];
const abiTypes = ['int8', 'uint8', 'int16', 'uint16', 'int32', 'uint32', 'float32', 'float64', 'intptr', 'pointer'];
const identifier = /^[A-Za-z_]\w*$/;

// Keep source offsets (UTF-16, as in VS Code) and pair delimiters even in partially written files.
function indexSource(source) {
  const tokens = [];
  const delimiters = [];
  const ignore = [];
  for (const m of source.matchAll(/(^[\t ]*[#$&>][^\n]*)|\/\/[^\n]*|"(?:\\[^\n]|[^"\\\n])*"?|[A-Za-z_]\w*|\d+(?:\.\d+)?(?:[eE][+-]?\d+)?|->|==|!=|[^\s]/gm)) {
    const token = { text: m[0], start: m.index, end: m.index + m[0].length };
    if (m[1] || token.text.startsWith('//')) { ignore.push(token); continue; }
    if (token.text.startsWith('"')) ignore.push(token);
    const i = tokens.length;
    tokens.push(token);
    if (['(', '{', '['].includes(token.text)) delimiters.push(i);
    else if (delimiters.length && ({ ')': '(', '}': '{', ']': '[' })[token.text] === tokens[delimiters.at(-1)].text) {
      token.pair = delimiters.pop();
      tokens[token.pair].pair = i;
    }
  }
  const module = { tokens, ignore, functionTypes: new Map(), symbols: [], locals: [], exports: new Map(), source };
  const scope = (parent, start, end) => ({ parent, start, end, names: new Map() });
  const root = module.root = scope(null, 0, source.length + 1);
  const bodies = new Map();
  const scopes = module.scopes = [root];
  let current = root;
  const word = i => tokens[i]?.text;
  function declare(i, kind, group = current, name = word(i)) {
    const s = { name, kind, module, group, token: tokens[i], position: i };
    group.names.set(s.name, s);
    module.symbols.push(s);
    return s;
  }
  function parseType(i, depth = 0) {
    if (depth > 128) return;
    if (identifier.test(word(i) || '')) {
      const end = word(i + 1) === '.' && identifier.test(word(i + 2) || '') ? i + 3 : i + 1;
      return { text: tokens.slice(i, end).map(t => t.text).join(''), end };
    }
    const close = tokens[i]?.pair;
    if (word(i) !== '(' || !close || word(close + 1) !== '->') return;
    const params = [];
    for (let j = i + 1; j < close;) {
      const start = j;
      if (word(j) === 'byref') j++;
      const name = word(j + 1) === ':' ? word(j) : '';
      if (name) j += 2;
      const param = parseType(j, depth + 1);
      if (!param) return;
      params.push({ name, type: param.text, label: source.slice(tokens[start].start, tokens[param.end - 1].end) });
      j = param.end;
      if (j < close && word(j++) !== ',') return;
    }
    const result = parseType(close + 2, depth + 1);
    if (!result) return;
    const text = source.slice(tokens[i].start, tokens[result.end - 1].end);
    module.functionTypes.set(text, { module, params, type: result.text });
    return { text, end: result.end };
  }
  const typeAt = i => parseType(i)?.text;
  for (let i = 0; i < tokens.length; i++) {
    const w = word(i);
    if (w === '{') {
      current = bodies.get(i) || scope(current, tokens[i].end, tokens[tokens[i].pair]?.start ?? source.length + 1);
      scopes.push(current);
    } else if (w === '}') current = current.parent || root;
    else if (w === 'import' && current === root && identifier.test(word(i + 1) || '')) {
      const binding = declare(i + 1, 'variable');
      if (word(i + 2) === 'from') {
        try { binding.path = JSON.parse(word(i + 3)); } catch { }
      } else binding.path = binding.name;
    } else if (w === 'typedef' && current === root && identifier.test(word(i + 1) || '') && word(i + 2) === '=') {
      const rhs = parseType(i + 3);
      if (rhs) {
        const alias = declare(i + 1, 'type');
        alias.alias = rhs.text;
        alias.header = source.slice(tokens[i].start, tokens[rhs.end - 1].end);
      }
    } else if (['class', 'interface', 'var', 'def', '@'].includes(w)) {
      const lambda = w === '@';
      const foreign = w === 'def' && word(i - 1) === 'declare';
      let nameIndex = i + 1;
      if (foreign && tokens[i + 2]?.pair) {
        let end = tokens[i + 2].pair + 1;
        while (end < tokens.length && ![';', '{', 'def'].includes(word(end))) {
          if (word(end) === 'as' && identifier.test(word(end + 1) || '')) { nameIndex = end + 1; break; }
          end++;
        }
      }
      const meta = current.owner && w === 'def' && word(i + 1) === 'meta' && word(i + 2) === ':';
      if (meta) nameIndex = i + 3;
      const name = word(nameIndex);
      if (!lambda && !identifier.test(name || '')) continue;
      const owner = current.owner;
      const kind = w === 'var' ? (owner ? 'field' : 'variable') : w === 'def' ? (owner ? 'method' : 'function') : w;
      const s = lambda ? {} : declare(nameIndex, kind, current, meta ? 'meta:' + name : name);
      if (current === root && word(i - (foreign ? 2 : 1)) === 'export') module.exports.set(name, s);
      if (w === 'var') {
        let j = i + 2;
        if (word(j) === ':') { const annotation = parseType(j + 1); s.type = annotation?.text; j = annotation?.end ?? j + 1; }
        if (word(j) === '=') {
          const first = j + 1;
          for (j = first; j < tokens.length && ![';', '}', 'var', 'def'].includes(word(j)); j++) {
            if (tokens[j].pair > j) j = tokens[j].pair;
          }
          s.init = [first, j - 1];
        }
        if (!s.type && !owner && s.init) module.locals.push(s);
      } else {
        let j = meta ? nameIndex + 1 : i + (lambda ? 1 : 2);
        const body = scope(current, 0, source.length + 1);
        if (w === 'class' || w === 'interface') {
          if (word(j) === 'extend') s.base = typeAt(j + 1);
          while (j < tokens.length && !['{', ';', '}'].includes(word(j))) j++;
          s.header = source.slice(tokens[i].start, tokens[j - 1].end).replace(/\s+/g, ' ').trim();
          body.owner = s;
          s.members = body.names;
        } else {
          s.static = word(i - 1) === 'static';
          s.override = word(i - 1) === 'override';
          s.owner = owner;
          s.params = [];
          if (word(j) === '(') {
            const close = tokens[j].pair;
            if (!close) continue;
            for (let k = j + 1; k < close;) {
              const start = k;
              while (k < close && word(k) !== ',') { if (tokens[k].pair > k) k = tokens[k].pair; k++; }
              const parameter = word(start) === '.' && word(start+1) === '.' && word(start+2) === '.' ? start+3 : word(start) === 'byref' ? start+1 : start;
              if (identifier.test(word(parameter))) {
                const p = declare(parameter, 'parameter', body);
                if (word(parameter + 1) === ':') p.type = typeAt(parameter + 2);
                p.label = source.slice(tokens[start].start, tokens[k - 1].end);
                s.params.push(p);
              }
              k++;
            }
            j = close + 1;
          }
          if (word(j) === ':') { const annotation = parseType(j + 1); s.type = annotation?.text; j = annotation?.end ?? j + 1; }
          if (foreign && word(j) === ';') {
            s.kind = 'type';
            s.callback = true;
            s.header = source.slice(tokens[i - 1].start, tokens[j].start).trim();
          }
          if (foreign && word(j) === 'from') {
            s.header = source.slice(tokens[i - 1].start, tokens[Math.max(j + 1, nameIndex)]?.end);
            s.scriptType = /^(intptr|u?int(8|16|32)|float(32|64))$/.test(s.type) ? 'number' : s.type;
          }
          if (owner && !s.static) body.names.set('this', { name: 'this', kind: 'parameter', module, type: owner.name });
        }
        if (word(j) === '{') {
          body.start = tokens[j].end;
          body.end = tokens[tokens[j].pair]?.start ?? source.length + 1;
          bodies.set(j, body);
        }
      }
    }
  }
  return module;
}

const bufferClass = indexSource('class ByteBuffer { var Length: number; def Get(index: number): byte {} def ToString(): string {} }').root.names.get('ByteBuffer');

function insight(module, offset, load = () => undefined) {
  const { tokens } = module;
  const imports = new Map();
  function imported(from, spec) {
    if (!imports.has(from)) imports.set(from, new Map());
    const aliases = imports.get(from);
    if (!aliases.has(spec)) aliases.set(spec, load(from, spec));
    return aliases.get(spec);
  }
  const scope = module.scopes.findLast(s => s.start <= offset && offset <= s.end) || module.root;
  function lookup(name, from = scope, pos = offset) {
    for (let group = from; group; group = group.parent) {
      const s = group.names.get(name);
      if (s && !['method', 'field'].includes(s.kind) && (s.kind !== 'variable' || !group.parent || s.token.start <= pos)) return s;
    }
  }
  function named(name, mod) {
    const [alias, member] = (name || '').split('.');
    if (!member) return mod.root.names.get(alias) || (alias === 'ByteBuffer' ? bufferClass : undefined);
    const path = mod.root.names.get(alias)?.path;
    return path && imported(mod, path)?.exports.get(member);
  }
  function members(cls, qualified, includeMeta = false) {
    const result = new Map(), seen = new Set();
    while (cls?.members && !seen.has(cls) && seen.size < 256) {
      seen.add(cls);
      for (const [name, s] of cls.members) {
        if ((includeMeta || !name.startsWith('meta:')) && !result.has(name) && (qualified ? s.kind === 'method' : !s.static)) result.set(name, s);
      }
      cls = named(cls.base, cls.module);
    }
    return result;
  }
  const busy = new Set();
  function value(type, mod, name = '') {
    const seen = new Set();
    while (type && !seen.has(type)) {
      seen.add(type);
      const signature = mod.functionTypes?.get(type);
      if (signature) return { kind: 'call', type, fn: { ...signature, name } };
      const cls = named(type, mod);
      if (!cls?.alias) return { kind: 'value', type, cls };
      type = cls.alias;
    }
  }
  function state(s, qualified = false) {
    if (!s || s.callback || busy.has(s)) return;
    if (s.members) return { kind: 'class', cls: s };
    if (s.path) return { kind: 'module', mod: imported(s.module, s.path) };
    if (s.kind === 'method' && qualified && !s.static) return { kind: 'reference', fn: s };
    if (s.params) return { kind: 'call', fn: s };
    if (s.type) return value(s.type, s.module, s.name);
    if (s.init) {
      busy.add(s);
      const [first, last] = s.init;
      const v = expression(s.module, last, s.group, first);
      busy.delete(s);
      return v;
    }
  }
  function hook(receiver, name) {
    if (receiver?.kind === 'value') return members(receiver.cls, false, true).get('meta:' + name);
  }
  function indexed(receiver, name, keyType) {
    const member = entries(receiver).get(name);
    if (member) return state(member, receiver.kind === 'class');
    const getter = hook(receiver, 'index');
    if (!getter) return;
    if (name === undefined && (!keyType || ['dynamic', 'string'].includes(keyType)) &&
        [...entries(receiver).values()].some(s => s.kind === 'field' && s.type !== getter.type))
      return value('dynamic', getter.module);
    return value(getter.type, getter.module);
  }
  function entries(v) {
    if (v?.kind === 'module') return v.mod?.exports || new Map();
    if (v?.kind === 'reference') {
      const f = v.fn;
      const self = { name: 'this', label: 'this: ' + f.owner.name };
      return new Map([['Invoke', { ...f, name: 'Invoke', kind: 'method', override: false, params: [self, ...f.params] }]]);
    }
    return members(v?.cls, v?.kind === 'class');
  }
  let depth = 0;
  function expression(mod, i, group, first) {
    if (depth >= 256) return;
    depth++;
    try { return evaluate(mod, i, group, first); } finally { depth--; }
  }
  function evaluate(mod, i, group, first) {
    const t = mod.tokens;
    if (!t[i] || i < 0 || (first !== undefined && i < first)) return;
    if (first !== undefined && first < i) {
      // Split on the lowest-precedence outer operator. Delimiter pairs skip nested arguments.
      let split = -1, precedence = 4;
      for (let j = first; j <= i; j++) {
        if (t[j].pair > j) { j = t[j].pair; continue; }
        const op = t[j].text;
        const rank = ['==', '!=', '<'].includes(op) ? 1 : ['+', '-'].includes(op) ? 2 : ['*', '/'].includes(op) ? 3 : 4;
        if (rank < 4 && rank <= precedence) { precedence = rank; split = j; }
      }
      if (split >= 0) {
        if (precedence === 1) return value('bool', mod);
        const right = expression(mod, i, group, split + 1);
        const left = split === first ? right : expression(mod, split - 1, group, first);
        if (left?.type === 'number' && right?.type === 'number') return value('number', mod);
        if (t[split].text === '+' && left?.type === 'string' && right?.type === 'string') return value('string', mod);
        return;
      }
    }
    const w = t[i].text;
    if (w === ']' && t[i].pair !== undefined) {
      const open = t[i].pair;
      const receiver = expression(mod, open - 1, group, first);
      const literal = i === open + 2 && t[open + 1].text.startsWith('"');
      let key;
      if (literal) { try { key = JSON.parse(t[open + 1].text); } catch {} }
      return indexed(receiver, key, expression(mod, i - 1, group, open + 1)?.type);
    }
    if (t[i].pair !== undefined && w === ')') {
      const open = t[i].pair;
      if (first === open || t[open - 1]?.text === 'return' || (!identifier.test(t[open - 1]?.text || '') && ![')', ']'].includes(t[open - 1]?.text))) return expression(mod, i - 1, group, open + 1);
      const f = expression(mod, open - 1, group, first);
      if (f?.kind === 'class') return { kind: 'value', type: f.cls.name, cls: f.cls };
      const metaCall = hook(f, 'call');
      if (metaCall) return value(metaCall.type, metaCall.module);
      if (f?.kind === 'call') return value(f.fn.scriptType || f.fn.type, f.fn.module);
      if (t[open - 1]?.text === 'ByteBuffer') return value('ByteBuffer', mod);
      if (t[open - 1]?.text === 'byte') return value('byte', mod);
      return;
    }
    const cast = t[i - 1]?.text === 'as' ? w : t[i - 3]?.text === 'as' && t[i - 1]?.text === '.' ? t[i - 2].text + '.' + w : '';
    if (cast) return value(cast, mod);
    if (t[i - 1]?.text === '.') {
      const receiver = expression(mod, i - 2, group, first);
      return indexed(receiver, w, 'string');
    }
    if (first !== undefined && i !== first) return;
    if (w.startsWith('"')) return value('string', mod);
    if (/^\d/.test(w)) return value('number', mod);
    if (['true', 'false'].includes(w)) return value('bool', mod);
    return state(lookup(w, group, t[i].start));
  }
  function label(s) {
    if (!s) return;
    if (s.kind === 'type') return s.header || s.name;
    if (s.header) return s.header;
    if (s.params) {
      const modifier = s.static ? 'static ' : s.override ? 'override ' : '';
      const parameters = s.params.map(p => p.label).join(', ');
      return modifier + 'def ' + s.name + '(' + parameters + ')' + (s.type ? ': ' + s.type : '');
    }
    const type = hint(s);
    return type ? s.name + ': ' + type : s.name;
  }
  function prior(pos) {
    let lo = 0, hi = tokens.length;
    while (lo < hi) { const mid = (lo + hi) >>> 1; if (tokens[mid].start < pos) lo = mid + 1; else hi = mid; }
    return lo - 1;
  }
  const before = prior(offset);
  function symbolAt(i) {
    const declared = module.symbols.find(s => s.token === tokens[i]);
    if (declared) return declared;
    if (tokens[i - 1]?.text === '.') return entries(expression(module, i - 2, scope)).get(tokens[i].text);
    return lookup(tokens[i]?.text);
  }
  function complete() {
    let i = before;
    if (tokens[i]?.end === offset && identifier.test(tokens[i].text)) i--;
    const qualified = tokens[i]?.text === '.';
    let context = qualified ? i - 2 : i;
    while (tokens[context]?.text === ',') {
      let prev = context - 2;
      if (tokens[prev]?.text === '.') prev -= 2;
      if (!['implement', ','].includes(tokens[prev]?.text)) break;
      context = prev;
    }
    const marker = tokens[context]?.text;
    if (marker === ':') {
      let j = context - 1;
      while (j >= 0 && !['def', '{', '}', ';'].includes(tokens[j].text)) j--;
      if (tokens[j]?.text === 'def' && tokens[j - 1]?.text === 'declare') {
        const result = tokens[context - 1]?.text === ')';
        const extra = result ? ['void'] : tokens[context - 2]?.text === 'byref' ? [] : ['utf8z', 'utf16z'];
        const symbols = [...abiTypes, ...extra].map(name => ({ name, kind: 'type', type: name, module }));
        if (!result && tokens[context - 2]?.text !== 'byref') symbols.push(...module.symbols.filter(s => s.callback));
        return { only: true, symbols };
      }
    }
    const typesOnly = [':', 'as', 'implement', 'extend'].includes(marker);
    const allowed = s => !typesOnly || (marker === 'extend' ? s.kind === 'class' :
      marker === 'implement' ? s.kind === 'interface' : !!s.members || s.kind === 'type');
    if (qualified) return { only: true, symbols: [...entries(expression(module, i - 1, scope)).values()].filter(allowed) };
    const dict = new Map();
    for (let group = scope; group; group = group.parent) {
      for (const [name, s] of group.names) if (!dict.has(name) && lookup(name) === s &&
        !['field', 'method'].includes(s.kind) && (allowed(s) || s.path)) dict.set(name, s);
    }
    if (marker === ':' || marker === 'as') for (const name of primitives) {
      if (name === 'void' && !(marker === ':' && tokens[context - 1]?.text === ')')) continue;
      if (name === 'dynamic' && marker === 'as') continue;
      dict.set(name, { name, kind: 'type', type: name, module });
    }
    return { only: typesOnly, symbols: [...dict.values()] };
  }
  function signature() {
    let commas = 0;
    for (let i = before; i >= 0; i--) {
      const t = tokens[i];
      if (t.pair !== undefined && t.pair < i) { i = t.pair; continue; }
      if ([';', '{', '}'].includes(t.text)) break;
      if (t.text === ',') commas++;
      if (t.text === '(') {
        const f = expression(module, i - 1, scope);
        const fn = f?.kind === 'call' ? f.fn : hook(f, 'call');
        if (fn) return { fn, active: commas };
        break;
      }
    }
  }
  function hint(s) {
    const v = state(s);
    if (v?.kind === 'value') return v.type;
    if (v?.kind === 'call') return s.type || '(' + v.fn.params.map(p => p.label).join(', ') + ') -> ' + (v.fn.type || 'dynamic');
    if (v?.kind === 'reference') return v.fn.owner.name + '.' + v.fn.name;
  }
  const tokenAt = tokens[before + 1]?.start === offset ? before + 1 : before;
  const hidden = module.ignore.some(t => t.start < offset && (offset < t.end ||
    (offset === t.end && (t.text.startsWith('//') || !t.text.endsWith('"')))));
  return { complete, signature, label, hint, hidden, hover: () => tokens[tokenAt]?.end >= offset && symbolAt(tokenAt) };
}

module.exports = { indexSource, insight };
