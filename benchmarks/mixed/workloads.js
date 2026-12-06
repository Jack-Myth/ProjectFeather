'use strict';
const { performance } = require('node:perf_hooks');

function nextValue(x) {
    let value = x * 3 + 1;
    while (value > 65535) value = value - 65536;
    return value;
}

function mergeSort() {
    const values = [0];
    const scratch = [0];
    let state = 17;
    let i = 1;
    while (i < 4097) {
        state = nextValue(state);
        values.push(state);
        scratch.push(0);
        i = i + 1;
    }
    let width = 1;
    let cur = values;
    let tmp = scratch;
    while (width < 4096) {
        let left = 1;
        while (left < 4097) {
            const middle = left + width;
            const stop = middle + width;
            let a = left;
            let b = middle;
            let out = left;
            while (out < stop) {
                let takeLeft = false;
                if (b === stop) {
                    takeLeft = true;
                } else if (a < middle) {
                    takeLeft = cur[a] < cur[b];
                }
                if (takeLeft) {
                    tmp[out] = cur[a];
                    a = a + 1;
                } else {
                    tmp[out] = cur[b];
                    b = b + 1;
                }
                out = out + 1;
            }
            left = stop;
        }
        const swap = cur;
        cur = tmp;
        tmp = swap;
        width = width * 2;
    }
    let checksum = 0;
    i = 1;
    while (i < 4097) {
        checksum = checksum + i * cur[i];
        i = i + 1;
    }
    return checksum;
}

function sequence(seed) {
    const values = [0];
    let i = 1;
    while (i < 257) {
        seed = nextValue(seed);
        values.push(seed < 32768);
        i = i + 1;
    }
    return values;
}

function editDistance() {
    const a = sequence(17);
    const b = sequence(43);
    let previous = [0];
    let current = [0];
    let j = 1;
    while (j < 257) {
        previous.push(j);
        current.push(0);
        j = j + 1;
    }
    let i = 1;
    while (i < 257) {
        current[0] = i;
        j = 1;
        while (j < 257) {
            let best = previous[j - 1];
            if (a[i] !== b[j]) best = best + 1;
            const deletion = previous[j] + 1;
            if (deletion < best) best = deletion;
            const insertion = current[j - 1] + 1;
            if (insertion < best) best = insertion;
            current[j] = best;
            j = j + 1;
        }
        const swap = previous;
        previous = current;
        current = swap;
        i = i + 1;
    }
    return previous[256];
}

function advance(p) {
    p.x = p.x + p.vx;
    p.y = p.y + p.vy;
    if (p.x > 255) { p.x = 510 - p.x; p.vx = -p.vx; }
    if (p.x < 0) { p.x = -p.x; p.vx = -p.vx; }
    if (p.y > 255) { p.y = 510 - p.y; p.vy = -p.vy; }
    if (p.y < 0) { p.y = -p.y; p.vy = -p.vy; }
}

class Particle {
    constructor(x, y, vx, vy) {
        this.x = x;
        this.y = y;
        this.vx = vx;
        this.vy = vy;
    }
    advance() {
        this.x = this.x + this.vx;
        this.y = this.y + this.vy;
        if (this.x > 255) { this.x = 510 - this.x; this.vx = -this.vx; }
        if (this.x < 0) { this.x = -this.x; this.vx = -this.vx; }
        if (this.y > 255) { this.y = 510 - this.y; this.vy = -this.vy; }
        if (this.y < 0) { this.y = -this.y; this.vy = -this.vy; }
    }
}

function makeParticles() {
    const items = [null];
    let i = 1;
    while (i < 257) {
        items.push(new Particle(i - 1, 256 - i, 3, 2));
        i = i + 1;
    }
    return items;
}

function particleChecksum(items) {
    let checksum = 0;
    let i = 1;
    while (i < 257) {
        const p = items[i];
        checksum = checksum + i * (p.x + 257 * p.y + 11 * p.vx + p.vy);
        i = i + 1;
    }
    return checksum;
}

function particles() {
    const items = makeParticles();
    let frame = 0;
    while (frame < 256) {
        let i = 1;
        while (i < 257) {
            advance(items[i]);
            i = i + 1;
        }
        frame = frame + 1;
    }
    return particleChecksum(items);
}

function particleMethods() {
    const items = makeParticles();
    let frame = 0;
    while (frame < 256) {
        let i = 1;
        while (i < 257) {
            items[i].advance();
            i = i + 1;
        }
        frame = frame + 1;
    }
    return particleChecksum(items);
}

function measure(name, run) {
    const start = performance.now();
    let result = 0;
    for (let i = 0; i < 4; i += 1) result = run();
    const elapsed = performance.now() - start;
    console.log(name);
    console.log((elapsed / 4).toFixed(6));
    console.log(result);
}

for (let batch = 0; batch < 4; batch += 1) {
    measure('merge_sort', mergeSort);
    measure('edit_distance', editDistance);
    measure('particles', particles);
    measure('particle_methods', particleMethods);
}
