// Run with node benchmarks/aot.mjs build/aot-release from the project root.
import { spawn, execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, writeFileSync, mkdirSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { createInterface } from 'node:readline';

const build = resolve(process.argv[2] ?? 'build/aot-release');
const compiler = join(build, 'featherc.exe');
const vm = join(build, 'feathervm.exe');
const cpp = readFileSync(new URL('./Runtime.cpp', import.meta.url), 'utf8');
const source = cpp.match(/auto Program = Compile\(R"\(([\s\S]*?)\)"\);/)[1];
const workloads = [...cpp.matchAll(/MeasureFunction\("([^"]+)", Machine, Program.Functions.at\("([^"]+)"\), (\d+)\);/g)];
const directory = mkdtempSync(join(tmpdir(), 'feather-bench-'));
const isolated = join(directory, 'single');
mkdirSync(isolated);
const rounds = 7, batch = 4;
const runners = [];

async function start(label, file, args, cwd) {
    const child = spawn(file, args, { cwd, stdio: ['pipe', 'pipe', 'inherit'], windowsHide: true });
    const lines = createInterface({ input: child.stdout })[Symbol.asyncIterator]();
    runners.push({ label, child, lines });
    if ((await lines.next()).value !== 'ready') throw Error(label + ' initialization failed');
}

try {
    const main = workloads.map(([, , name, expected]) =>
        'if (command == "' + name + '") { var i = 0; while (i < ' + batch +
        ') { if (' + name + '() != ' + expected + ') { throw Error("benchmark result"); } i = i + 1; } }').join('\n');
    writeFileSync(join(directory, 'main.fe'), 'import stdio;\n' + source.replace('import child;', 'import child from "./child";') +
        '\ndef main() { stdio.Console.PrintLine("ready"); while (true) { var command = stdio.Console.InputLine();' +
        'if (command == "stop") { return; }' + main + 'stdio.Console.PrintLine("done"); } }');
    writeFileSync(join(directory, 'child.fe'), source.match(/export def arithmetic\(\) \{[\s\S]*?return i;\s*\}/)[0]);
    for (const name of ['child', 'main']) {
        execFileSync(compiler, [name + '.fe', '-o', name + '.fbc'], {cwd: directory});
        execFileSync(compiler, ['--aot', name + '.fe'], {cwd: directory});
    }
    const exe = join(isolated, 'app.exe');
    execFileSync(compiler, ['--aot', '--exe', 'main.fe', '-o', exe], {cwd: directory});
    await start('Interpreter', vm, ['--jit=off', 'main.fbc'], directory);
    await start('AsmJit', vm, ['--jit=auto', 'main.fbc'], directory);
    await start('FNC', vm, ['main.fnc'], directory);
    await start('EXE', exe, [], isolated);
    console.log('workload,' + runners.map(r => r.label).join(','));
    for (const [, label, name] of workloads) {
        const samples = runners.map(() => []);
        for (let n = 0; n <= rounds; ++n) {
            for (let j = 0; j < runners.length; ++j) {
                const index = (n + j) % runners.length;
                const {child, lines} = runners[index];
                const begin = process.hrtime.bigint();
                child.stdin.write(name + '\n');
                if ((await lines.next()).value !== 'done') throw Error('benchmark failed: ' + label);
                if (n) samples[index].push(Number(process.hrtime.bigint() - begin) / 1e6 / batch);
            }
        }
        console.log(label + ',' + samples.map(s => s.sort((a,b) => a-b)[Math.floor(rounds/2)].toFixed(3)).join(','));
    }
} finally {
    await Promise.all(runners.map(({child}) => new Promise(resolve => {
        if (child.exitCode !== null || child.signalCode !== null) return resolve();
        child.once('exit', resolve);
        child.stdin.end('stop\n');
    })));
    rmSync(directory, {recursive: true, force: true});
}
