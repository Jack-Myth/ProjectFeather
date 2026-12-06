'use strict';
const { performance } = require('node:perf_hooks');

function fib(n) {
    if (n < 2) return n;
    return fib(n - 1) + fib(n - 2);
}

function fibRecursive() {
    return fib(26);
}

function tak(x, y, z) {
    if (y < x) {
        return tak(tak(x - 1, y, z), tak(y - 1, z, x), tak(z - 1, x, y));
    }
    return z;
}

function takWorkload() {
    return tak(18, 12, 6);
}

class Node {
    constructor(val) {
        this.left = null;
        this.right = null;
        this.val = val;
    }
}

function buildTree(depth, val) {
    const node = new Node(val);
    if (0 < depth) {
        node.left = buildTree(depth - 1, val * 2);
        node.right = buildTree(depth - 1, val * 2 + 1);
    }
    return node;
}

function treeSum(node) {
    if (node.left === null) return node.val;
    return node.val + treeSum(node.left) + treeSum(node.right);
}

function binaryTrees() {
    let total = 0;
    let seed = 1;
    while (seed < 3) {
        total = total + treeSum(buildTree(12, seed));
        seed = seed + 1;
    }
    return total;
}

class Body {
    constructor(x, y, z, vx, vy, vz, mass) {
        this.x = x;
        this.y = y;
        this.z = z;
        this.vx = vx;
        this.vy = vy;
        this.vz = vz;
        this.mass = mass;
    }
}

function makeBody(x, y, z, vx, vy, vz, mass) {
    return new Body(x, y, z, vx, vy, vz, mass);
}

function sqrt(x) {
    let r = 1.0;
    let i = 0;
    while (i < 5) {
        r = 0.5 * (r + x / r);
        i = i + 1;
    }
    return r;
}

function quantize(x) {
    return Math.floor((x + 4) * 100000 + 0.5);
}

function nbody() {
    const bodies = [
        makeBody(0, 0, 0, 0, 0, 0, 1),
        makeBody(0.39, 0, 0.01, 0, 1.60, 0.02, 0.000000166),
        makeBody(0, 0.72, 0.02, -1.18, 0, 0.01, 0.00000245),
        makeBody(-1, 0, 0, 0, -1, 0, 0.00000300),
        makeBody(0, -1.52, 0.03, 0.81, 0, -0.01, 0.000000323),
    ];
    let step = 0;
    while (step < 2000) {
        let i = 0;
        while (i < 5) {
            const a = bodies[i];
            let j = i + 1;
            while (j < 5) {
                const b = bodies[j];
                const dx = a.x - b.x;
                const dy = a.y - b.y;
                const dz = a.z - b.z;
                const d2 = dx * dx + dy * dy + dz * dz;
                const factor = 0.001 / (d2 * sqrt(d2));
                const pullA = b.mass * factor;
                const pullB = a.mass * factor;
                a.vx = a.vx - dx * pullA;
                b.vx = b.vx + dx * pullB;
                a.vy = a.vy - dy * pullA;
                b.vy = b.vy + dy * pullB;
                a.vz = a.vz - dz * pullA;
                b.vz = b.vz + dz * pullB;
                j = j + 1;
            }
            i = i + 1;
        }
        i = 0;
        while (i < 5) {
            const b = bodies[i];
            b.x = b.x + 0.001 * b.vx;
            b.y = b.y + 0.001 * b.vy;
            b.z = b.z + 0.001 * b.vz;
            i = i + 1;
        }
        step = step + 1;
    }
    let checksum = 0;
    let i = 0;
    while (i < 5) {
        const b = bodies[i];
        const pos = quantize(b.x) + 3 * quantize(b.y) + 5 * quantize(b.z);
        const vel = quantize(b.vx) + 7 * quantize(b.vy) + 11 * quantize(b.vz);
        checksum = checksum + (i + 1) * (pos + 13 * vel);
        i = i + 1;
    }
    return checksum;
}

function sieve() {
    const prime = [];
    let i = 0;
    while (i < 50001) {
        prime.push(true);
        i = i + 1;
    }
    let p = 2;
    while (p * p < 50001) {
        if (prime[p]) {
            let multiple = p * p;
            while (multiple < 50001) {
                prime[multiple] = false;
                multiple = multiple + p;
            }
        }
        p = p + 1;
    }
    let total = 0;
    i = 2;
    while (i < 50001) {
        if (prime[i]) {
            total = total + i;
        }
        i = i + 1;
    }
    return total;
}

class Shape {
    constructor() { this.size = 1; }
}
class Circle extends Shape {
    advance() { this.size += 1; }
    score() { return this.size * 2; }
}
class Rect extends Shape {
    advance() { this.size += 2; }
    score() { return this.size * 3; }
}
class Triangle extends Shape {
    advance() { this.size += 3; }
    score() { return this.size * 4; }
}
class Rhombus extends Shape {
    advance() { this.size += 4; }
    score() { return this.size * 5; }
}

function polyDispatch() {
    const items = [];
    let group = 0;
    while (group < 64) {
        items.push(new Circle());
        items.push(new Rect());
        items.push(new Triangle());
        items.push(new Rhombus());
        group = group + 1;
    }
    let total = 0;
    let frame = 0;
    while (frame < 128) {
        let i = 0;
        while (i < 256) {
            const shape = items[i];
            shape.advance();
            total = total + shape.score();
            i = i + 1;
        }
        frame = frame + 1;
    }
    return total;
}

function stringDict() {
    const suffixes = [];
    const counts = Object.create(null);
    const hex = '0123456789abcdef';
    let hi = 0;
    while (hi < 16) {
        const a = hex[hi];
        let lo = 0;
        while (lo < 16) {
            const suffix = a + hex[lo];
            suffixes.push(suffix);
            counts['k_' + suffix] = hi * 16 + lo;
            lo = lo + 1;
        }
        hi = hi + 1;
    }
    let total = 0;
    let index = 0;
    let op = 0;
    while (op < 16384) {
        const key = 'k_' + suffixes[index];
        const value = counts[key] + 1;
        counts[key] = value;
        total = total + value;
        index = index + 73;
        if (255 < index) index = index - 256;
        op = op + 1;
    }
    return total;
}

function measure(name, run) {
    const start = performance.now();
    const r1 = run();
    const r2 = run();
    const r3 = run();
    const r4 = run();
    const elapsed = performance.now() - start;
    console.log(name);
    console.log((elapsed / 4).toFixed(6));
    console.log(r1);
    console.log(r2);
    console.log(r3);
    console.log(r4);
}

for (let batch = 0; batch < 4; batch += 1) {
    measure('fib_recursive', fibRecursive);
    measure('tak', takWorkload);
    measure('binary_trees', binaryTrees);
    measure('nbody', nbody);
    measure('sieve', sieve);
    measure('poly_dispatch', polyDispatch);
    measure('string_dict', stringDict);
}
