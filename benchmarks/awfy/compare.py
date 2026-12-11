"""Run the pinned AWFY revision on logical CPU 2. All children run serially."""
import argparse
from ctypes import POINTER, WinDLL, WinError, byref, c_size_t, get_last_error, wintypes
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
REV = "d3faaf2f9a003c522d900f14acde245afc99c4f7"
ENGINES = ("F-Interp", "F-JIT", "F-AOT", "LuaJIT", "Node-JIT", "Node-Jitless", "CPython")
# For the default AWFY inner loop this is the repeat count. For CD, DeltaBlue,
# Havlak, Mandelbrot and NBody it is the official problem-size argument.
INPUTS = dict(Bounce=400, List=256, Mandelbrot=370, NBody=250000, Permute=320,
              Queens=200, Sieve=200, Storage=64, Towers=96, CD=10,
              DeltaBlue=500, Havlak=1, Json=20, Richards=6)

# The entry point and its support classes form one program image in every VM mode.
SUPPORT = {
    "NBody": ("Field",), "Permute": ("Field",), "Queens": ("Field", "ArrayFields"),
    "Towers": ("Field",), "Richards": ("Field", "ArrayFields"),
    "CD": ("Field", "Vector"), "Json": ("Field", "Vector"),
    "DeltaBlue": ("Field", "Vector", "Dictionary"), "Havlak": ("Field", "ArrayFields", "Vector", "Dictionary"),
}


def pin():
    kernel = WinDLL("kernel32", use_last_error=True)
    kernel.GetCurrentProcess.restype = wintypes.HANDLE
    kernel.SetProcessAffinityMask.argtypes = (wintypes.HANDLE, c_size_t)
    kernel.GetProcessAffinityMask.argtypes = (wintypes.HANDLE, POINTER(c_size_t), POINTER(c_size_t))
    handle = kernel.GetCurrentProcess()
    mask, system = c_size_t(), c_size_t()
    if not kernel.SetProcessAffinityMask(handle, 4):
        raise WinError(get_last_error())
    if not kernel.GetProcessAffinityMask(handle, byref(mask), byref(system)) or mask.value != 4:
        raise RuntimeError("CPU 2 affinity verification failed")


def run(cmd, cwd, timeout=600):
    p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, errors="replace",
                       timeout=timeout)
    if p.returncode:
        raise RuntimeError(f"{Path(cmd[0]).name} exit {p.returncode}: {p.stdout} {p.stderr}".strip())
    return p.stdout


def feather_source(name, inner, rounds):
    files = (*SUPPORT.get(name, ()), name)
    source = "\n".join((HERE / f"{part}.fe").read_text(encoding="utf-8") for part in files)
    return source + f"""
import io from "stdio";
import time;
def main(): void {{
    var bench = {name}();
    for (var sample = 0; sample <= {rounds}; sample += 1) {{
        var start = time.Monotonic();
        if (!bench.InnerBenchmarkLoop({inner})) {{ throw Error("AWFY verification failed"); }}
        var elapsed = time.Monotonic() - start;
        io.Console.PrintLine(elapsed * 1000);
    }}
}}
"""


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--upstream", required=True, type=Path)
    p.add_argument("--output", required=True, type=Path)
    p.add_argument("--build", type=Path, default=ROOT / "build/aot-pgo-final")
    p.add_argument("--luajit", default=ROOT / ".work/perf-dec06-luajit/src/luajit.exe")
    p.add_argument("--node", default="node")
    p.add_argument("--python", default=sys.executable)
    p.add_argument("--rounds", type=int, default=3)
    p.add_argument("--benchmarks", nargs="+", choices=INPUTS, default=list(INPUTS))
    p.add_argument("--engines", nargs="+", choices=ENGINES, default=ENGINES)
    a = p.parse_args()
    if a.rounds < 1:
        p.error("--rounds must be positive")
    pin()
    upstream = a.upstream.resolve()
    if run(["git", "rev-parse", "HEAD"], upstream).strip() != REV or run(
            ["git", "status", "--porcelain", "--untracked-files=no"], upstream).strip():
        p.error("official reference sources must match " + REV)
    build = a.build.resolve()
    cc, vm = build / "featherc.exe", build / "feathervm.exe"
    node, lua, python = (shutil.which(str(x)) or str(x) for x in (a.node, a.luajit, a.python))
    engines = set(a.engines)
    versions = {}
    for key, exe, flag in (("Node", node, "-v"), ("LuaJIT", lua, "-v"), ("CPython", python, "-V")):
        if any(e.startswith(key) for e in engines):
            versions[key] = run([exe, flag], HERE).strip()
    data = dict(revision=REV, node_flags=["--single-threaded"], jitless_flag="--jitless",
                feather_modes={"F-Interp": "--jit=off", "F-JIT": "--jit=auto", "F-AOT": ".fnc"},
                sources_sha256={f.name: hashlib.sha256(f.read_bytes()).hexdigest()
                                for f in sorted(HERE.glob("*.fe"))},
                executable_paths={"Node": node, "LuaJIT": lua, "CPython": python},
                upstream=str(upstream), cpu=2, affinity_mask=4, build=str(build), versions=versions,
                binaries={x.name: hashlib.sha256(x.read_bytes()).hexdigest() for x in (cc, vm)},
                warmups=1, rounds=a.rounds, inputs=INPUTS, results={})
    a.output.parent.mkdir(parents=True, exist_ok=True)
    os.environ.update(PYTHONDONTWRITEBYTECODE="1", UV_THREADPOOL_SIZE="1",
                      CMAKE_BUILD_PARALLEL_LEVEL="4")
    failed = False
    with tempfile.TemporaryDirectory(dir=build) as temp:
        tmp = Path(temp)
        for index, name in enumerate(a.benchmarks):
            row = data["results"][name] = {}
            inner = INPUTS[name]
            order = ENGINES[index % len(ENGINES):] + ENGINES[:index % len(ENGINES)]
            src, fbc, fnc = (tmp / (name + ext) for ext in (".fe", ".fbc", ".fnc"))
            for engine in order:
                if engine not in engines:
                    continue
                try:
                    if engine.startswith("F-"):
                        if not fbc.exists():
                            src.write_text(feather_source(name, inner, a.rounds), encoding="utf-8")
                            run([cc, src, "-o", fbc], build)
                        if engine == "F-AOT":
                            run([cc, "--aot", fbc, "-o", fnc], build)
                            cmd = [vm, fnc]
                        else:
                            cmd = [vm, "--jit=auto" if engine == "F-JIT" else "--jit=off", fbc]
                        samples = list(map(float, run(cmd, build).splitlines()))
                    else:
                        args = [name, str(1 + a.rounds), str(inner)]
                        if engine == "LuaJIT":
                            clock = (HERE.parent / "comprehensive/clock.lua").as_posix()
                            cmd = [lua, "-e", f'package.loaded.socket={{gettime=dofile([[{clock}]])}}', "harness.lua"]
                            lang = "Lua"
                        elif engine == "CPython":
                            cmd, lang = [python, "harness.py"], "Python"
                        else:
                            cmd, lang = [node, "--single-threaded"], "JavaScript"
                            if engine == "Node-Jitless":
                                cmd.append("--jitless")
                            cmd.append("harness.js")
                        out = run(cmd + args, upstream / "benchmarks" / lang)
                        samples = [float(x) / 1000 for x in re.findall(
                            rf"^{name}: iterations=1 runtime: (\d+)us$", out, re.M)]
                    if len(samples) != a.rounds + 1 or not all(math.isfinite(x) and x > 0 for x in samples):
                        raise ValueError(f"invalid sample stream {samples}")
                    row[engine] = dict(warmup_ms=samples[0], samples_ms=samples[1:],
                                       median_ms=statistics.median(samples[1:]))
                    print(name, engine, row[engine]["median_ms"], flush=True)
                except (OSError, RuntimeError, ValueError, subprocess.TimeoutExpired) as exc:
                    failed = True
                    row[engine] = dict(error=str(exc))
                    print(name, engine, str(exc)[:700], flush=True)
                partial = a.output.with_suffix(a.output.suffix + ".tmp")
                partial.write_text(json.dumps(data, indent=2), encoding="utf-8")
                partial.replace(a.output)
    summary = {}
    for engine in a.engines:
        if engine == "F-AOT":
            continue
        ratios = {}
        for name, row in data["results"].items():
            aot_ms = row.get("F-AOT", {}).get("median_ms")
            other_ms = row.get(engine, {}).get("median_ms")
            if aot_ms and other_ms:
                ratios[name] = other_ms / aot_ms
        if ratios:
            summary[engine] = dict(paired=len(ratios), wins=sum(r > 1 for r in ratios.values()),
                                   ties=sum(r == 1 for r in ratios.values()),
                                   losses=sum(r < 1 for r in ratios.values()),
                                   geomean_other_over_aot=statistics.geometric_mean(ratios.values()),
                                   other_over_aot=ratios)
    data["aot_comparison"] = summary
    partial = a.output.with_suffix(a.output.suffix + ".tmp")
    partial.write_text(json.dumps(data, indent=2), encoding="utf-8")
    partial.replace(a.output)
    print("\nMedian milliseconds")
    print("\t".join(("Benchmark", "Input", *a.engines)))
    for name, row in data["results"].items():
        values = [
            f"{row[engine]['median_ms']:.3f}" if "median_ms" in row[engine] else "FAIL"
            for engine in a.engines
        ]
        print("\t".join((name, str(INPUTS[name]), *values)))
    if summary:
        print("\nF-AOT vs opponent (wins/losses/ties, paired workloads, geometric mean opponent/AOT)")
        for engine, stat in summary.items():
            print(f"{engine}: {stat['wins']}/{stat['losses']}/{stat['ties']} "
                  f"n={stat['paired']} {stat['geomean_other_over_aot']:.3f}x")
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
