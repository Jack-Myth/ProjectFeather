"""Unified 8-engine x 21-workload cross-language benchmark showdown on Windows x64."""

import argparse
import ctypes
from ctypes import wintypes
from contextlib import contextmanager
import json
import math
import os
from pathlib import Path
import statistics
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parent.parent
BENCH = ROOT / "benchmarks"

EXTENDED_EXPECTED = {
    "fib_recursive": 121393,
    "tak": 7,
    "binary_trees": 89470293,
    "nbody": 1579915064,
    "sieve": 121013308,
    "poly_dispatch": 21250048,
    "string_dict": 2621440,
}
MIXED_EXPECTED = {
    "merge_sort": 365865366030,
    "edit_distance": 90,
    "particles": 737250846,
    "particle_methods": 737250846,
}
COMP_SCRIPT = {
    "lzss_compress": 1180725244,
    "lzss_decompress": 1653638347,
    "json_parse_script": 1720422677,
    "json_stringify_script": 1720422677,
}
COMP_NATIVE = {
    "json_native_parse": 1720422677,
    "json_native_stringify": 1720422677,
}
COMP_FFI = {
    "ffi_scalar_loop": 2088960,
    "ffi_buffer_ptr": 4171537861,
    "ffi_byref_string": 48280000,
    "ffi_callback_loop": 62881,
}
FIXTURE = ["fixture", "189251", "65536", "10328"]

ENGINES = (
    "F-Interp",
    "F-JIT",
    "F-AOT",
    "LuaJIT",
    "LuaJIT-NoJIT",
    "PUC-Lua",
    "CPython",
    "Node-JIT",
    "Node-Jitless",
)


@contextmanager
def pinned(cpu):
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.GetCurrentProcess.restype = wintypes.HANDLE
    mask = ctypes.c_size_t
    kernel.GetProcessAffinityMask.argtypes = (wintypes.HANDLE, ctypes.POINTER(mask), ctypes.POINTER(mask))
    kernel.SetProcessAffinityMask.argtypes = (wintypes.HANDLE, mask)
    handle = kernel.GetCurrentProcess()
    previous, system = mask(), mask()
    if not kernel.GetProcessAffinityMask(handle, ctypes.byref(previous), ctypes.byref(system)):
        raise ctypes.WinError(ctypes.get_last_error())
    if not kernel.SetProcessAffinityMask(handle, 1 << cpu):
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        yield
    finally:
        kernel.SetProcessAffinityMask(handle, previous)


def run(cmd, cwd, env):
    p = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, timeout=300)
    if p.returncode:
        raise RuntimeError(f"{cmd} failed ({p.returncode})\nSTDOUT:\n{p.stdout}\nSTDERR:\n{p.stderr}")
    return p.stdout.strip()


def make_lua_qpc_wrapper(src_path, clock_path, tmp_dir, is_mixed, batch_mult):
    text = src_path.read_text(encoding="utf-8")
    clock_str = str(clock_path).replace("\\", "\\\\")
    if batch_mult == 1:
        header = f'local _qpc = dofile("{clock_str}")\nos.clock = _qpc\n'
        out = tmp_dir / f"{src_path.parent.name}_qpc.lua"
        out.write_text(header + text, encoding="utf-8")
        return out
    # For PUC-Lua on Windows (1ms CRT clock), run batch_mult*4 invocations per timed batch
    if is_mixed:
        old = "for i = 1, 4 do result = run() end\n    local elapsed = os.clock() - start\n    print(name)\n    print(elapsed * 250)"
        new = f"for i = 1, {4 * batch_mult} do result = run() end\n    local elapsed = os.clock() - start\n    print(name)\n    print(elapsed * {1000.0 / (4 * batch_mult):.9f})"
        assert old in text, "mixed lua patch mismatch"
        patched = text.replace(old, new)
    else:
        old = "local a, b, c, d = run(), run(), run(), run()\n    local elapsed = os.clock() - start\n    print(name)\n    print(elapsed * 250)"
        new = (
            f"local a, b, c, d\n    for _k = 1, {batch_mult} do a, b, c, d = run(), run(), run(), run() end\n"
            f"    local elapsed = os.clock() - start\n    print(name)\n    print(elapsed * {1000.0 / (4 * batch_mult):.9f})"
        )
        assert old in text, "extended lua patch mismatch"
        patched = text.replace(old, new)
    out = tmp_dir / f"{src_path.parent.name}_batched.lua"
    out.write_text(patched, encoding="utf-8")
    return out


def parse_extended(output):
    lines = output.splitlines()
    names = list(EXTENDED_EXPECTED) * 4
    if len(lines) != len(names) * 6:
        raise ValueError(f"extended unexpected lines {len(lines)}")
    times = {k: [] for k in EXTENDED_EXPECTED}
    for idx, exp_name in enumerate(names):
        name, dur, *checks = lines[6 * idx : 6 * idx + 6]
        ms = float(dur)
        if name != exp_name or any(int(float(c)) != EXTENDED_EXPECTED[name] for c in checks) or ms <= 0:
            raise ValueError(f"extended bad sample: {name} {dur} {checks}")
        if idx >= len(EXTENDED_EXPECTED):
            times[name].append(ms)
    return {k: statistics.median(v) for k, v in times.items()}


def parse_mixed(output):
    lines = output.splitlines()
    names = list(MIXED_EXPECTED) * 4
    if len(lines) != len(names) * 3:
        raise ValueError(f"mixed unexpected lines {len(lines)}")
    times = {k: [] for k in MIXED_EXPECTED}
    for idx, exp_name in enumerate(names):
        name, dur, chk = lines[3 * idx : 3 * idx + 3]
        ms = float(dur)
        if name != exp_name or int(float(chk)) != MIXED_EXPECTED[name] or ms <= 0:
            raise ValueError(f"mixed bad sample: {name} {dur} {chk}")
        if idx >= len(MIXED_EXPECTED):
            times[name].append(ms)
    return {k: statistics.median(v) for k, v in times.items()}


def parse_comp(output, expected, has_fixture):
    lines = output.splitlines()
    if has_fixture:
        row = lines.pop(0).split()
        if row != FIXTURE:
            raise ValueError(f"fixture mismatch: {row}")
    if len(lines) != 2 * len(expected):
        raise ValueError(f"comp unexpected lines {len(lines)}: {lines}")
    out = {}
    for idx, (line, exp_name) in enumerate(zip(lines, list(expected) * 2)):
        name, dur, chk = line.split()
        ms = float(dur)
        if name != exp_name or int(float(chk)) != expected[exp_name] or ms <= 0:
            raise ValueError(f"comp bad sample: {line}")
        if idx >= len(expected):
            out[name] = ms
    return out


def geomean(vals):
    return math.exp(sum(math.log(v) for v in vals) / len(vals))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--build", type=Path, default=ROOT / "build/field-opt")
    parser.add_argument("--luajit", type=Path, default=ROOT / ".work/perf-dec06-luajit/src/luajit.exe")
    parser.add_argument("--puc-lua", type=Path, default=ROOT / ".work/cross-language-20261120/lua.exe")
    parser.add_argument(
        "--python",
        type=Path,
        default=Path(r"C:\Users\JackMyth\.cache\codex-runtimes\codex-primary-runtime\dependencies\python\python.exe"),
    )
    parser.add_argument("--node", default="node")
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--cpu", type=int, default=2)
    parser.add_argument("--output", type=Path, default=ROOT / "build/field-opt/meson-logs/grand-showdown.json")
    args = parser.parse_args()

    build = args.build.resolve()
    cc, vm = build / "featherc.exe", build / "feathervm.exe"
    luajit = args.luajit.resolve()
    puc = args.puc_lua.resolve()
    py = args.python.resolve()
    node = args.node
    cwd = build / "benchmarks"
    env = os.environ.copy()
    env["PATH"] = f"{build};{cwd};{env.get('PATH', '')}"

    versions = {
        "LuaJIT": run([luajit, "-v"], cwd, env),
        "PUC-Lua": run([puc, "-v"], cwd, env),
        "CPython": run([py, "--version"], cwd, env),
        "Node": run([node, "-v"], cwd, env),
    }
    print("Versions:", versions, flush=True)

    results = {}  # workload -> engine -> [ms...]
    all_workloads = list(EXTENDED_EXPECTED) + list(MIXED_EXPECTED) + list(COMP_SCRIPT) + list(COMP_NATIVE) + list(COMP_FFI)
    for w in all_workloads:
        results[w] = {e: [] for e in ENGINES}

    with tempfile.TemporaryDirectory(dir=cwd) as tmp_str:
        tmp = Path(tmp_str)
        # Compile all 4 Feather suites
        compiled = {}
        for key, fe_path in (
            ("extended", BENCH / "extended/workloads.fe"),
            ("mixed", BENCH / "mixed/workloads.fe"),
            ("comp", BENCH / "comprehensive/workloads.fe"),
            ("ffi", BENCH / "comprehensive/ffi_workloads.fe"),
        ):
            fbc = tmp / f"{key}.fbc"
            fnc = tmp / f"{key}.fnc"
            run([cc, fe_path, "-o", fbc], cwd, env)
            run([cc, "--aot", fbc, "-o", fnc], cwd, env)
            compiled[key] = (fbc, fnc)

        clock_lua = BENCH / "comprehensive/clock.lua"
        ext_lj = make_lua_qpc_wrapper(BENCH / "extended/workloads.lua", clock_lua, tmp, False, 1)
        mix_lj = make_lua_qpc_wrapper(BENCH / "mixed/workloads.lua", clock_lua, tmp, True, 1)
        ext_puc = make_lua_qpc_wrapper(BENCH / "extended/workloads.lua", clock_lua, tmp, False, 16)
        mix_puc = make_lua_qpc_wrapper(BENCH / "mixed/workloads.lua", clock_lua, tmp, True, 16)

        suites = [
            (
                "extended",
                parse_extended,
                {
                    "F-Interp": [vm, "--jit=off", compiled["extended"][0]],
                    "F-JIT": [vm, "--jit=auto", compiled["extended"][0]],
                    "F-AOT": [vm, compiled["extended"][1]],
                    "LuaJIT": [luajit, ext_lj],
                    "LuaJIT-NoJIT": [luajit, "-joff", ext_lj],
                    "PUC-Lua": [puc, ext_puc],
                    "CPython": [py, BENCH / "extended/workloads.py"],
                    "Node-JIT": [node, BENCH / "extended/workloads.js"],
                    "Node-Jitless": [node, "--jitless", BENCH / "extended/workloads.js"],
                },
            ),
            (
                "mixed",
                parse_mixed,
                {
                    "F-Interp": [vm, "--jit=off", compiled["mixed"][0]],
                    "F-JIT": [vm, "--jit=auto", compiled["mixed"][0]],
                    "F-AOT": [vm, compiled["mixed"][1]],
                    "LuaJIT": [luajit, mix_lj],
                    "LuaJIT-NoJIT": [luajit, "-joff", mix_lj],
                    "PUC-Lua": [puc, mix_puc],
                    "CPython": [py, BENCH / "mixed/workloads.py"],
                    "Node-JIT": [node, BENCH / "mixed/workloads.js"],
                    "Node-Jitless": [node, "--jitless", BENCH / "mixed/workloads.js"],
                },
            ),
            (
                "comp_script",
                lambda out: parse_comp(out, COMP_SCRIPT, True),
                {
                    "F-Interp": [vm, "--jit=off", compiled["comp"][0]],
                    "F-JIT": [vm, "--jit=auto", compiled["comp"][0]],
                    "F-AOT": [vm, compiled["comp"][1]],
                    "LuaJIT": [luajit, BENCH / "comprehensive/workloads.lua"],
                    "LuaJIT-NoJIT": [luajit, "-joff", BENCH / "comprehensive/workloads.lua"],
                    "PUC-Lua": [puc, BENCH / "comprehensive/workloads.lua"],
                    "CPython": [py, BENCH / "comprehensive/workloads.py"],
                    "Node-JIT": [node, BENCH / "comprehensive/workloads.js"],
                    "Node-Jitless": [node, "--jitless", BENCH / "comprehensive/workloads.js"],
                },
            ),
            (
                "comp_native",
                lambda out: parse_comp(out, COMP_NATIVE, False),
                {
                    "F-Interp": [vm, "--jit=off", compiled["comp"][0], "--", "native"],
                    "F-JIT": [vm, "--jit=auto", compiled["comp"][0], "--", "native"],
                    "F-AOT": [vm, compiled["comp"][1], "--", "native"],
                    "CPython": [py, BENCH / "comprehensive/workloads.py", "native"],
                    "Node-JIT": [node, BENCH / "comprehensive/workloads.js", "native"],
                    "Node-Jitless": [node, "--jitless", BENCH / "comprehensive/workloads.js", "native"],
                },
            ),
            (
                "comp_ffi",
                lambda out: parse_comp(out, COMP_FFI, False),
                {
                    "F-Interp": [vm, "--jit=off", compiled["ffi"][0]],
                    "F-JIT": [vm, "--jit=auto", compiled["ffi"][0]],
                    "F-AOT": [vm, compiled["ffi"][1]],
                    "LuaJIT": [luajit, BENCH / "comprehensive/ffi_workloads.lua"],
                    "LuaJIT-NoJIT": [luajit, "-joff", BENCH / "comprehensive/ffi_workloads.lua"],
                    "CPython": [py, BENCH / "comprehensive/ffi_workloads.py"],
                },
            ),
        ]

        with pinned(args.cpu):
            for r in range(args.rounds):
                for sname, parser_fn, cmd_map in suites:
                    eng_list = list(cmd_map)
                    for j in range(len(eng_list)):
                        eng = eng_list[(j + r) % len(eng_list)]
                        out = run(cmd_map[eng], cwd, env)
                        parsed = parser_fn(out)
                        for w, ms in parsed.items():
                            results[w][eng].append(ms)
                print(f"Round {r + 1}/{args.rounds} verified", flush=True)

    medians = {
        w: {e: (statistics.median(vs) if vs else None) for e, vs in emap.items()}
        for w, emap in results.items()
    }
    payload = dict(cpu=args.cpu, rounds=args.rounds, versions=versions, medians_ms=medians, samples_ms=results)
    args.output.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")

    # Print markdown table
    print("\n### GRAND SHOWDOWN (median ms, lower is better)\n")
    print("| Workload | " + " | ".join(ENGINES) + " |")
    print("|---|" + "|".join(["---:"] * len(ENGINES)) + "|")
    for w in all_workloads:
        cells = [f"{medians[w][e]:.3f}" if medians[w][e] is not None else "—" for e in ENGINES]
        print(f"| {w} | " + " | ".join(cells) + " |")

    def print_geomean(title, wlist, engs):
        print(f"\n**{title} (Geomean ratio, lower is faster):**")
        for e in engs:
            r_lj = geomean([medians[w][e] / medians[w]["LuaJIT"] for w in wlist])
            r_nj = geomean([medians[w][e] / medians[w]["LuaJIT-NoJIT"] for w in wlist])
            r_pc = geomean([medians[w][e] / medians[w]["PUC-Lua"] for w in wlist])
            r_nd = geomean([medians[w][e] / medians[w]["Node-JIT"] for w in wlist])
            print(f"- {e}: {r_lj:.3f}x LuaJIT | {r_nj:.3f}x LJ-NoJIT | {r_pc:.3f}x PUC-Lua | {r_nd:.3f}x Node-JIT")

    std11 = list(EXTENDED_EXPECTED) + list(MIXED_EXPECTED)
    print_geomean("Standard 11 Workloads", std11, ENGINES)
    print_geomean("Comprehensive 4 Pure-Script Workloads", list(COMP_SCRIPT), ENGINES)
    print_geomean("All 15 Pure-Script Workloads", std11 + list(COMP_SCRIPT), ENGINES)
    print(f"\nSaved: {args.output}")


if __name__ == "__main__":
    main()
