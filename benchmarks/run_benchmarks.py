"""
TeleX End-to-End Performance Benchmark Suite
============================================

Reproducible benchmarks across all 5 core subsystems of TeleX:
  1. Statistical Sampler Hot Path (_telexsys.AsyncSampler)
  2. Chrome Trace Converter (tracec / ChromeTraceConverter)
  3. FlameGraph Export Pipeline (Direct C Export vs Folded Text Pipeline)
  4. GC Object Analyzer (_gc_stats vs Python fallback)
  5. CLI / Module Import Latency

Run:
    uv run --no-sync python benchmarks/run_benchmarks.py
"""

from __future__ import annotations

import gc
import json
import os
import random
import site
import subprocess
import sys
import threading
import time

from telex import _gc_stats, _telexsys
from telex.chrome_trace_converter import ChromeTraceConverter
from telex.flamegraph import FlameGraph, process_stack_trace
from telex.gc_analyzer import GCAnalyzer
from telex.sampler import TelexSysAsyncSampler


def _header(title: str) -> None:
    print("\n" + "=" * 78)
    print(f"  {title}")
    print("=" * 78)


def bench_sampler() -> None:
    active = _telexsys._INTERNAL_FRAMES_ACTIVE
    _header(f"1. SAMPLER HOT PATH (_INTERNAL_FRAMES_ACTIVE={active})")

    def run_single(label: str, depth: int, n_iters: int, **kwargs) -> None:
        sampler = TelexSysAsyncSampler(**kwargs)
        sampler.sampling_tid = threading.get_ident()
        _telexsys.AsyncSampler.start(sampler)

        def inner(d: int) -> float:
            if d > 0:
                return inner(d - 1)
            frame = sys._getframe()
            for _ in range(10):
                sampler._async_routine(0, frame)
            sampler.clear()
            t0 = time.perf_counter()
            for _ in range(n_iters):
                sampler._async_routine(0, frame)
            return time.perf_counter() - t0

        dt = inner(depth)
        _telexsys.AsyncSampler.stop(sampler)
        us = dt * 1e6 / n_iters
        print(f"  {label:<34} | {us:7.3f} us/sample ({1e6 / us:10,.0f} samples/s)")

    run_single("1 thr, depth=5,  default", 5, 20_000)
    run_single("1 thr, depth=30, default", 30, 10_000)
    run_single("1 thr, depth=80, default", 80, 5_000)
    run_single("1 thr, depth=30, focus_mode", 30, 10_000, focus_mode=True)
    run_single("1 thr, depth=30, tree_mode", 30, 10_000, tree_mode=True)
    run_single(
        "1 thr, depth=30, 3 miss regex",
        30,
        5_000,
        regex_patterns=["zzz1", "zzz2", "zzz3"],
    )

    # Dynamic changing stack benchmark (90% hit / 10% miss)
    funcs: list = []
    for i in range(60):
        ns: dict = {}
        exec(
            f"def fn_{i}(path, idx, cb):\n"
            f"    if idx >= len(path):\n"
            f"        cb(0, sys._getframe())\n"
            f"        return\n"
            f"    funcs[path[idx]](path, idx + 1, cb)\n",
            {"sys": sys, "funcs": funcs},
            ns,
        )
        funcs.append(ns[f"fn_{i}"])

    rng = random.Random(42)
    paths = [[rng.randrange(60) for _ in range(15)] for _ in range(200)] * 10
    s_dyn = TelexSysAsyncSampler()
    s_dyn.sampling_tid = threading.get_ident()
    _telexsys.AsyncSampler.start(s_dyn)
    acc_ns = 0

    def cb(sig, frame):
        nonlocal acc_ns
        t0 = time.perf_counter_ns()
        s_dyn._async_routine(sig, frame)
        acc_ns += time.perf_counter_ns() - t0

    for p in paths:
        funcs[p[0]](p, 1, cb)
    _telexsys.AsyncSampler.stop(s_dyn)
    print(
        f"  {'Dynamic 200 stacks (90% hit)':<34} | "
        f"{acc_ns / 1000 / len(paths):7.3f} us/sample"
    )

    # Multi-thread scaling
    for nt in [8, 32, 64, 128]:
        stop_ev = threading.Event()
        barrier = threading.Barrier(nt + 1)

        def worker():
            def rec(d: int):
                if d == 0:
                    barrier.wait()
                    stop_ev.wait()
                    return
                rec(d - 1)

            rec(15)

        threads = [threading.Thread(target=worker, daemon=True) for _ in range(nt)]
        for t in threads:
            t.start()
        barrier.wait()

        s_mt = TelexSysAsyncSampler()
        s_mt.sampling_tid = threading.get_ident()
        _telexsys.AsyncSampler.start(s_mt)
        frame = sys._getframe()
        n_iters = 2000
        for _ in range(5):
            s_mt._async_routine(0, frame)
        s_mt.clear()
        t0 = time.perf_counter()
        for _ in range(n_iters):
            s_mt._async_routine(0, frame)
        dt = time.perf_counter() - t0
        _telexsys.AsyncSampler.stop(s_mt)

        stop_ev.set()
        for t in threads:
            t.join()
        us = dt * 1e6 / n_iters
        print(
            f"  threads={nt + 1:3d} (depth=15)           | "
            f"{us:7.2f} us/sample ({us / (nt + 1):5.3f} us/thread)"
        )


def bench_chrome_trace() -> None:
    _header("2. CHROME TRACE CONVERTER (tracec)")

    trace_path = "tests/test_files/trace.json"
    if os.path.exists(trace_path):
        conv = ChromeTraceConverter(trace_path)
        conv.load_trace()
        t0 = time.perf_counter()
        stacks = conv.convert_to_folded()
        dt = (time.perf_counter() - t0) * 1000
        print(
            f"  Real trace.json (1,092 X events)   | {dt:7.2f} ms ({len(stacks)} stacks)"
        )

    for n_events in [1_000, 10_000, 50_000]:
        events = []
        for b in range(n_events // 10):
            base = b * 1000
            for d in range(10):
                events.append(
                    {
                        "ph": "X",
                        "pid": 1,
                        "tid": 1,
                        "ts": base + d * 10,
                        "dur": (10 - d) * 20,
                        "cat": "cpu_op",
                        "name": f"op_{d}_{b % 20}",
                    }
                )
        conv = ChromeTraceConverter("dummy.json")
        conv.events = events
        t0 = time.perf_counter()
        stacks = conv.convert_to_folded()
        dt = (time.perf_counter() - t0) * 1000
        print(
            f"  Synthetic N={n_events:6,d} events         | "
            f"{dt:7.2f} ms ({dt * 1000 / n_events:5.2f} us/event, {len(stacks)} stacks)"
        )


def bench_flamegraph_export() -> None:
    _header("3. FLAMEGRAPH EXPORT (Direct C-to-HTML vs Text Pipeline)")
    site_path = site.getsitepackages()[0]
    work_dir = os.getcwd()
    package_path = os.path.dirname(site_path)

    # Populate a real sampler with 2,000 unique depth-15 stacks
    funcs: list = []
    for i in range(60):
        ns: dict = {}
        exec(
            f"def fg_fn_{i}(path, idx, s):\n"
            f"    if idx >= len(path):\n"
            f"        s._async_routine(0, sys._getframe())\n"
            f"        return\n"
            f"    funcs[path[idx]](path, idx + 1, s)\n",
            {"sys": sys, "funcs": funcs},
            ns,
        )
        funcs.append(ns[f"fg_fn_{i}"])

    rng = random.Random(7)
    s = TelexSysAsyncSampler()
    s.sampling_tid = threading.get_ident()
    _telexsys.AsyncSampler.start(s)
    for _ in range(2000):
        p = [rng.randrange(60) for _ in range(15)]
        funcs[p[0]](p, 1, s)
    _telexsys.AsyncSampler.stop(s)

    # Direct C export
    t0 = time.perf_counter()
    html_direct, _n_samples = FlameGraph.render_from_sampler(
        s,
        site_path=site_path,
        package_path=package_path,
        work_dir=work_dir,
    )
    t_direct = (time.perf_counter() - t0) * 1000

    # Text pipeline on same sampler
    t0 = time.perf_counter()
    lines = process_stack_trace(s.dumps().splitlines(), site_path, work_dir)
    fg = FlameGraph(lines, package_path=package_path, work_dir=work_dir)
    fg.parse_input()
    html_text = fg.generate_html()
    t_text = (time.perf_counter() - t0) * 1000

    # Verify structural parity between direct and text JSON payloads
    def extract_json(h: str) -> dict:
        marker = '<script id="telex-profile-data" type="application/json">'
        start = h.index(marker) + len(marker)
        end = h.index("</script>", start)
        return json.loads(h[start:end])

    d_direct = extract_json(html_direct)
    d_text = extract_json(html_text)
    assert d_direct["meta"]["total_samples"] == d_text["meta"]["total_samples"]
    assert d_direct["meta"]["max_depth"] == d_text["meta"]["max_depth"]
    assert d_direct["meta"]["unique_stacks"] == d_text["meta"]["unique_stacks"]

    print(
        f"  2,000 unique depth-15 stacks       | "
        f"direct C={t_direct:6.2f} ms vs text={t_text:6.2f} ms "
        f"(direct speedup: {t_text / t_direct:4.1f}x) | parity=OK"
    )

    # High-cardinality 20,000 folded lines text pipeline
    unique_frames = [
        f"{work_dir}/app/mod_{i // 10}.py:fn_{i}:{100 + i}" for i in range(1000)
    ]
    folded_20k = [
        ";".join(
            ["MainThread"] + [unique_frames[(i * 31 + d * 17) % 1000] for d in range(19)]
        )
        + " 5"
        for i in range(20_000)
    ]
    t0 = time.perf_counter()
    proc = process_stack_trace(folded_20k, site_path, work_dir)
    t1 = time.perf_counter()
    fg2 = FlameGraph(proc, package_path=package_path, work_dir=work_dir)
    fg2.parse_input()
    html_20k = fg2.generate_html()
    t2 = time.perf_counter()
    print(
        f"  20,000 folded lines (text path)    | "
        f"process_stack_trace={(t1 - t0) * 1000:5.1f} ms, "
        f"FlameGraph={(t2 - t1) * 1000:5.1f} ms, total={(t2 - t0) * 1000:5.1f} ms "
        f"({len(html_20k) / 1024:.0f} KB)"
    )


def bench_gc_stats() -> None:
    _header("4. GC OBJECT ANALYZER (_gc_stats vs Python fallback)")

    class DummyObj:
        def __init__(self, x: int):
            self.x = x

    payload = [
        {"a": i}
        if i % 4 == 0
        else ([i, i + 1] if i % 4 == 1 else (DummyObj(i) if i % 4 == 2 else (i, [i])))
        for i in range(200_000)
    ]
    objs = gc.get_objects()
    an = GCAnalyzer()
    for mem in [False, True]:
        t0 = time.perf_counter()
        _gc_stats.calculate_stats(objs, mem)
        t_c = (time.perf_counter() - t0) * 1000
        t0 = time.perf_counter()
        an._calculate_stats_python(objs, mem)
        t_py = (time.perf_counter() - t0) * 1000
        print(
            f"  N={len(objs):7,d} objects, mem={mem!s:5s}  | "
            f"_gc_stats={t_c:6.2f} ms vs Py={t_py:6.2f} ms ({t_py / t_c:5.1f}x)"
        )
    del payload


def bench_startup() -> None:
    _header("5. CLI / MODULE IMPORT LATENCY")
    for cmd in [
        [sys.executable, "-c", "pass"],
        [sys.executable, "-c", "import telex"],
    ]:
        times = []
        for _ in range(5):
            t0 = time.perf_counter()
            subprocess.run(
                cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True
            )
            times.append((time.perf_counter() - t0) * 1000)
        print(f"  {' '.join(cmd[1:]):<34} | median={sorted(times)[2]:6.1f} ms")


if __name__ == "__main__":
    bench_sampler()
    bench_chrome_trace()
    bench_flamegraph_export()
    bench_gc_stats()
    bench_startup()
