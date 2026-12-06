"""Build and time the comprehensive suite on Windows x64 (standard library only)."""

import argparse
import ctypes
from ctypes import wintypes
from contextlib import contextmanager
import hashlib
import json
import math
from pathlib import Path
import statistics
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SCRIPT = {
    "lzss_compress": 1180725244,
    "lzss_decompress": 1653638347,
    "json_parse_script": 1720422677,
    "json_stringify_script": 1720422677,
}
NATIVE = {"json_native_parse": 1720422677, "json_native_stringify": 1720422677}
FFI = {
    "ffi_scalar_loop": 2088960,
    "ffi_buffer_ptr": 4171537861,
    "ffi_byref_string": 48280000,
    "ffi_callback_loop": 62881,
}
FIXTURE = {"json_bytes": 189251, "corpus_bytes": 65536, "compressed_bytes": 10328}
ENGINES = ("Interp", "JIT", "AOT", "LuaJIT", "PUC-Lua")


@contextmanager
def pinned(cpu):
    # Windows children inherit the parent's mask from their first instruction.
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.GetCurrentProcess.restype = wintypes.HANDLE
    mask = ctypes.c_size_t
    kernel.GetProcessAffinityMask.argtypes = (wintypes.HANDLE, ctypes.POINTER(mask), ctypes.POINTER(mask))
    kernel.SetProcessAffinityMask.argtypes = (wintypes.HANDLE, mask)
    handle = kernel.GetCurrentProcess()
    previous, system = mask(), mask()
    if not kernel.GetProcessAffinityMask(handle, ctypes.byref(previous), ctypes.byref(system)):
        raise ctypes.WinError(ctypes.get_last_error())
    if cpu < 0 or cpu >= 8 * ctypes.sizeof(mask) or not previous.value & (1 << cpu):
        raise ValueError(f"CPU {cpu} unavailable in affinity mask {previous.value:#x}")
    if not kernel.SetProcessAffinityMask(handle, 1 << cpu):
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        yield
    finally:
        if not kernel.SetProcessAffinityMask(handle, previous):
            raise ctypes.WinError(ctypes.get_last_error())


def run(command, cwd):
    result = subprocess.run(command, cwd=cwd, capture_output=True, text=True, timeout=180)
    if result.returncode:
        raise RuntimeError(f"{command} failed ({result.returncode})\n{result.stdout}\n{result.stderr}")
    return result.stdout.strip()


def samples(command, cwd, expected, fixture):
    lines = run(command, cwd).splitlines()
    if fixture:
        row = lines.pop(0).split()
        if row != ["fixture", *map(str, FIXTURE.values())]:
            raise ValueError(f"fixture mismatch: {row}")
    if len(lines) != 2 * len(expected):
        raise ValueError(f"unexpected sample count from {command}: {len(lines)}")
    result = []
    for i, (line, target) in enumerate(zip(lines, list(expected) * 2)):
        name, elapsed, checksum = line.split()
        ms, checksum = float(elapsed), int(checksum)
        if name != target or checksum != expected[target] or not math.isfinite(ms) or ms <= 0:
            raise ValueError(f"{command}: invalid sample {line}")
        result.append(dict(workload=name, ms=ms, checksum=checksum, warmup=i < len(expected)))
    return result


def summary(rows):
    print("| Workload | Checksum | Interp ms | JIT ms | AOT ms | LuaJIT ms | PUC-Lua ms | Interp/Lua | JIT/Lua | AOT/Lua |")
    print("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
    for name, checksum in (SCRIPT | NATIVE | FFI).items():
        times = []
        for engine in ENGINES:
            values = [s["ms"] for s in rows if s["workload"] == name and s["engine"] == engine and not s["warmup"]]
            times.append(statistics.median(values) if values else None)
        cells = [f"{v:.4f}" if v is not None else "—" for v in times]
        cells.extend(f"{v / times[3]:.2f}×" if times[3] else "—" for v in times[:3])
        print("| " + " | ".join([name, str(checksum), *cells]) + " |")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=ROOT / "build/field-opt")
    parser.add_argument("--luajit", type=Path, default=ROOT / ".work/perf-dec06-luajit/src/luajit.exe")
    puc_default = ROOT / ".work/cross-language-20261120/lua.exe"
    parser.add_argument("--puc-lua", type=Path, default=puc_default if puc_default.is_file() else None)
    parser.add_argument("--output", type=Path, help="raw JSON output path")
    parser.add_argument("--rounds", type=int, default=4)
    parser.add_argument("--cpu", type=int, default=2, help="zero-based logical CPU")
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    build, lua = args.build.resolve(), args.luajit.resolve()
    puc = args.puc_lua.resolve() if args.puc_lua else None
    cc, vm = build / "featherc.exe", build / "feathervm.exe"
    cwd = build / "benchmarks"
    dll = cwd / "ffi-bench-lib.dll"
    if not dll.is_file():
        parser.error(f"build ffi-bench-lib first in {build}")
    rows = []
    stems = ("workloads", "ffi_workloads")
    with tempfile.TemporaryDirectory(dir=cwd) as tmp:
        commands = {}
        for stem in stems:
            fbc, fnc = (Path(tmp) / (stem + ext) for ext in (".fbc", ".fnc"))
            run([cc, HERE / (stem + ".fe"), "-o", fbc], cwd)
            run([cc, "--aot", fbc, "-o", fnc], cwd)
            commands[stem] = ([vm, "--jit=off", fbc], [vm, "--jit=auto", fbc], [vm, fnc], [lua, HERE / (stem + ".lua")])
        if puc:
            commands["workloads"] += ([puc, HERE / "workloads.lua"],)
        commands["native"] = [cmd + ["--", "native"] for cmd in commands["workloads"][:3]]
        suites = {"workloads": SCRIPT, "native": NATIVE, "ffi_workloads": FFI}
        with pinned(args.cpu):
            for r in range(args.rounds):
                for stem, expected in suites.items():
                    count = len(commands[stem])
                    for j in range(count):
                        index = (j + r) % count
                        engine = ENGINES[index]
                        measured = samples(commands[stem][index], cwd, expected, stem == "workloads")
                        rows.extend(dict(round=r + 1, engine=engine, **s) for s in measured)
                print(f"Round {r + 1}/{args.rounds} verified", flush=True)
    binaries = [cc, vm, lua, dll] + ([puc] if puc else [])
    report = dict(cpu=args.cpu, rounds=args.rounds, fixture=FIXTURE, luajit=run([lua, "-v"], cwd),
                  puc_lua=run([puc, "-v"], cwd) if puc else None,
                  binary_sha256={p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in binaries},
                  samples=rows)
    path = args.output or build / "meson-logs/comprehensive-benchmarks.json"
    path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    summary(rows)
    print(path)


if __name__ == "__main__":
    main()
