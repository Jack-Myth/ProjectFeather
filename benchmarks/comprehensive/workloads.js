'use strict';
const { performance } = require('node:perf_hooks');

function document() {
    const rows = [];
    for (let i = 0; i < 900; i += 1) {
        const active = i % 3 === 0 ? 'true' : 'false';
        const extra = i % 2 === 0 ? ',"retry":null' : '';
        const id = String(i);
        rows.push(
            '{"active":' + active + ',"delta":-' + (i % 41) +
            '.25,"device":"edge-' + (i % 37) + '","id":' + id +
            ',"meta":{"path":"C:\\\\logs\\\\edge","site":"north"},' +
            '"note":"probe \\"' + id + '\\"\\nline\\tend"' + extra +
            ',"samples":[' + id + ',null,false,3.5],"tags":["ingest","temperature"]}'
        );
    }
    return '[' + rows.join(',') + ']';
}

function numbers(s) {
    const buf = Buffer.from(s, 'utf8');
    const out = new Array(buf.length);
    for (let i = 0; i < buf.length; i += 1) out[i] = buf[i];
    return out;
}

function hash3(input, i) {
    return ((input[i] * 31 + input[i + 1]) * 31 + input[i + 2]) & 4095;
}

function compress(input) {
    const head = new Array(4096).fill(-1);
    const previous = new Array(4096).fill(-1);
    const packed = [];
    const n = input.length;
    let pos = 0;
    while (pos < n) {
        const flagIndex = packed.length;
        packed.push(0);
        let flags = 0;
        for (let bit = 0; bit < 8 && pos < n; bit += 1) {
            let length = 0;
            let distance = 0;
            if (pos + 2 < n) {
                let candidate = head[hash3(input, pos)];
                let probes = 0;
                while (candidate >= 0 && pos - candidate <= 4096 && probes < 32) {
                    let k = 0;
                    while (k < 18 && pos + k < n && input[pos + k] === input[candidate + k]) k += 1;
                    if (k > length) { length = k; distance = pos - candidate; }
                    if (k === 18) break;
                    candidate = previous[candidate & 4095];
                    probes += 1;
                }
            }
            if (length >= 3) {
                flags |= 1 << bit;
                packed.push((distance - 1) & 255);
                packed.push((((distance - 1) >> 8) << 4) | (length - 3));
            } else {
                packed.push(input[pos]);
                length = 1;
            }
            for (let j = 0; j < length; j += 1) {
                if (pos + 2 < n) {
                    const h = hash3(input, pos);
                    previous[pos & 4095] = head[h];
                    head[h] = pos;
                }
                pos += 1;
            }
        }
        packed[flagIndex] = flags;
    }
    return packed;
}

function decompress(packed) {
    const output = [];
    let p = 0;
    const n = packed.length;
    while (p < n) {
        const flags = packed[p];
        p += 1;
        for (let bit = 0; bit < 8 && p < n; bit += 1) {
            const low = packed[p];
            p += 1;
            if ((flags & (1 << bit)) === 0) {
                output.push(low);
            } else {
                const high = packed[p];
                p += 1;
                const fromIndex = output.length - (1 + low + ((high >> 4) << 8));
                const length = 3 + (high & 15);
                for (let j = 0; j < length; j += 1) output.push(output[fromIndex + j]);
            }
        }
    }
    return output;
}

function hashBytes(bytes) {
    let h = 1;
    for (let i = 0; i < bytes.length; i += 1) h = (h * 131 + bytes[i]) % 2147483647;
    return h;
}

function checkBytes(a, b) {
    if (a.length !== b.length) throw new Error('LZSS length');
    for (let i = 0; i < a.length; i += 1) {
        if (a[i] !== b[i]) throw new Error('LZSS data');
    }
}

class Member {
    constructor(key, value) {
        this.key = key;
        this.value = value;
        this.next = null;
    }
}

class JsonObject {
    constructor() {
        this.first = null;
        this.last = null;
    }
    add(key, value) {
        let p = this.first;
        while (p !== null) {
            if (p.key === key) throw new Error('duplicate key');
            p = p.next;
        }
        const member = new Member(key, value);
        if (this.last === null) this.first = member;
        else this.last.next = member;
        this.last = member;
    }
}

class Reader {
    constructor(s) {
        this.source = s;
        this.pos = 0;
    }
    peek() {
        if (this.pos === this.source.length) return -1;
        return this.source.charCodeAt(this.pos);
    }
    space() {
        let c = this.peek();
        while (c === 32 || c === 9 || c === 10 || c === 13) {
            this.pos += 1;
            c = this.peek();
        }
    }
    take(c) {
        if (this.peek() !== c) throw new Error('unexpected JSON token');
        this.pos += 1;
    }
    literal(token) {
        if (this.source.slice(this.pos, this.pos + token.length) !== token) {
            throw new Error('invalid literal');
        }
        this.pos += token.length;
    }
    hex4() {
        let n = 0;
        for (let i = 0; i < 4; i += 1) {
            const c = this.peek();
            if (c >= 48 && c <= 57) n = n * 16 + c - 48;
            else if (c >= 65 && c <= 70) n = n * 16 + c - 55;
            else if (c >= 97 && c <= 102) n = n * 16 + c - 87;
            else throw new Error('invalid hex digit');
            this.pos += 1;
        }
        return n;
    }
    escape() {
        const c = this.peek();
        this.pos += 1;
        if (c === 34 || c === 47 || c === 92) return String.fromCharCode(c);
        if (c === 98) return '\b';
        if (c === 102) return '\f';
        if (c === 110) return '\n';
        if (c === 114) return '\r';
        if (c === 116) return '\t';
        if (c !== 117) throw new Error('invalid escape');
        let point = this.hex4();
        if (point >= 55296 && point <= 56319) {
            this.literal('\\u');
            const low = this.hex4();
            if (low < 56320 || low > 57343) throw new Error('invalid surrogate pair');
            point = 65536 + (point - 55296) * 1024 + low - 56320;
        }
        return String.fromCodePoint(point);
    }
    readString() {
        this.take(34);
        let start = this.pos;
        let value = '';
        while (true) {
            const c = this.peek();
            if (c < 32) throw new Error('invalid string');
            if (c === 34 || c === 92) {
                value += this.source.slice(start, this.pos);
                this.pos += 1;
                if (c === 34) return value;
                value += this.escape();
                start = this.pos;
            } else {
                this.pos += 1;
            }
        }
    }
    digits() {
        const start = this.pos;
        let c = this.peek();
        while (c >= 48 && c <= 57) {
            this.pos += 1;
            c = this.peek();
        }
        if (start === this.pos) throw new Error('expected digit');
    }
    readNumber() {
        const start = this.pos;
        if (this.peek() === 45) this.pos += 1;
        if (this.peek() === 48) this.pos += 1;
        else this.digits();
        if (this.peek() === 46) { this.pos += 1; this.digits(); }
        let c = this.peek();
        if (c === 101 || c === 69) {
            this.pos += 1;
            c = this.peek();
            if (c === 43 || c === 45) this.pos += 1;
            this.digits();
        }
        const n = Number(this.source.slice(start, this.pos));
        if (!Number.isFinite(n)) throw new Error('nonfinite number');
        return n;
    }
    value() {
        this.space();
        const c = this.peek();
        if (c === 34) return this.readString();
        if (c === 110) { this.literal('null'); return null; }
        if (c === 116) { this.literal('true'); return true; }
        if (c === 102) { this.literal('false'); return false; }
        if (c === 91) {
            this.pos += 1;
            const items = [];
            this.space();
            if (this.peek() !== 93) {
                while (true) {
                    items.push(this.value());
                    this.space();
                    if (this.peek() !== 44) break;
                    this.pos += 1;
                }
            }
            this.take(93);
            return items;
        }
        if (c === 123) {
            this.pos += 1;
            const obj = new JsonObject();
            this.space();
            if (this.peek() !== 125) {
                while (true) {
                    this.space();
                    const key = this.readString();
                    this.space();
                    this.take(58);
                    obj.add(key, this.value());
                    this.space();
                    if (this.peek() !== 44) break;
                    this.pos += 1;
                }
            }
            this.take(125);
            return obj;
        }
        return this.readNumber();
    }
}

function parse(s) {
    const r = new Reader(s);
    const val = r.value();
    r.space();
    if (r.pos !== s.length) throw new Error('trailing JSON');
    return val;
}

const HEX = '0123456789abcdef';
function quote(s) {
    let result = '"';
    let start = 0;
    for (let i = 0; i < s.length; i += 1) {
        const c = s.charCodeAt(i);
        if (c >= 32 && c !== 34 && c !== 92) continue;
        result += s.slice(start, i);
        if (c === 34) result += '\\"';
        else if (c === 92) result += '\\\\';
        else if (c === 10) result += '\\n';
        else if (c === 9) result += '\\t';
        else if (c === 13) result += '\\r';
        else if (c === 8) result += '\\b';
        else if (c === 12) result += '\\f';
        else result += '\\u00' + HEX[c >> 4] + HEX[c & 15];
        start = i + 1;
    }
    return result + s.slice(start) + '"';
}

function write(val, parts) {
    if (val === null) parts.push('null');
    else if (typeof val === 'boolean') parts.push(val ? 'true' : 'false');
    else if (typeof val === 'number') parts.push(String(val));
    else if (typeof val === 'string') parts.push(quote(val));
    else if (Array.isArray(val)) {
        parts.push('[');
        for (let i = 0; i < val.length; i += 1) {
            if (i > 0) parts.push(',');
            write(val[i], parts);
        }
        parts.push(']');
    } else {
        parts.push('{');
        let m = val.first;
        while (m !== null) {
            parts.push(quote(m.key));
            parts.push(':');
            write(m.value, parts);
            m = m.next;
            if (m !== null) parts.push(',');
        }
        parts.push('}');
    }
}

function stringify(val) {
    const parts = [];
    write(val, parts);
    return parts.join('');
}

function checkDocument(encoded, source) {
    if (encoded !== source) throw new Error('JSON canonical bytes differ');
    return hashBytes(numbers(encoded));
}

function report(name, ms, checksum) {
    console.log(`${name} ${ms.toFixed(9)} ${checksum}`);
}

const doc = document();
if (process.argv[2] === 'native') {
    const graph = JSON.parse(doc);
    for (let batch = 0; batch < 2; batch += 1) {
        let start = performance.now();
        const parsed = JSON.parse(doc);
        let dt = performance.now() - start;
        report('json_native_parse', dt, checkDocument(JSON.stringify(parsed), doc));

        start = performance.now();
        const encoded = JSON.stringify(graph);
        dt = performance.now() - start;
        report('json_native_stringify', dt, checkDocument(encoded, doc));
    }
} else {
    const probe = parse(' \r\n[{},[],"\\u96ea\\ud83d\\ude00",-1.25e2,true,false,null]\t');
    if (stringify(probe) !== '[{},[],"雪😀",-125,true,false,null]') throw new Error('JSON grammar');
    const corpus = numbers(doc.slice(0, 65536));
    const reference = compress(corpus);
    console.log(`fixture ${Buffer.byteLength(doc, 'utf8')} ${corpus.length} ${reference.length}`);
    const graph = parse(doc);
    for (let batch = 0; batch < 2; batch += 1) {
        let start = performance.now();
        const packed = compress(corpus);
        let dt = performance.now() - start;
        checkBytes(decompress(packed), corpus);
        report('lzss_compress', dt, hashBytes(packed));

        start = performance.now();
        const decoded = decompress(reference);
        dt = performance.now() - start;
        checkBytes(decoded, corpus);
        report('lzss_decompress', dt, hashBytes(decoded));

        start = performance.now();
        const parsed = parse(doc);
        dt = performance.now() - start;
        report('json_parse_script', dt, checkDocument(stringify(parsed), doc));

        start = performance.now();
        const encoded = stringify(graph);
        dt = performance.now() - start;
        report('json_stringify_script', dt, checkDocument(encoded, doc));
    }
}
