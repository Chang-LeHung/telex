"""
Regression and differential-equivalence tests for TeleX performance redesign:
  - Sampler getter non-mutation & cache invalidation on runtime reconfiguration
  - Direct C-to-FlameGraph v2 JSON export parity vs folded text pipeline
  - ChromeTraceConverter sweep-line exact equivalence on randomized overlap edge cases
  - _gc_stats byte-exact sys.getsizeof parity across diverse object layouts
  - Lazy top-level imports in telex.__init__
"""

from __future__ import annotations

import gc
import json
import os
import random
import re
import site
import sys
import threading
from collections import defaultdict

from telex import _gc_stats, _telexsys
from telex.chrome_trace_converter import ChromeTraceConverter
from telex.flamegraph import FlameGraph, process_stack_trace
from telex.sampler import TelexSysAsyncSampler

from .base import TestBase


def _extract_embedded_json(html_content: str) -> dict:
    marker = '<script id="telex-profile-data" type="application/json">'
    start = html_content.index(marker) + len(marker)
    end = html_content.index("</script>", start)
    return json.loads(html_content[start:end])


class TestPerformanceOptimizations(TestBase):
    def test_sampler_getters_do_not_mutate_flags(self):
        for cls in (_telexsys.Sampler, _telexsys.AsyncSampler):
            s = cls()
            self.assertFalse(s.ignore_frozen)
            self.assertFalse(s.ignore_self)
            self.assertFalse(s.tree_mode)
            self.assertFalse(s.focus_mode)
            # Re-reading must never mutate flags
            self.assertFalse(s.ignore_frozen)
            self.assertFalse(s.ignore_self)
            self.assertFalse(s.tree_mode)

            s.debug = True
            self.assertFalse(s.ignore_frozen)
            s.ignore_frozen = True
            self.assertTrue(s.ignore_frozen)
            s.ignore_self = True
            self.assertTrue(s.ignore_self)
            s.tree_mode = True
            self.assertTrue(s.tree_mode)

    def test_sampler_dynamic_reconfiguration_invalidates_cache(self):
        s = TelexSysAsyncSampler(focus_mode=False, tree_mode=False)
        s.sampling_tid = threading.get_ident()
        _telexsys.AsyncSampler.start(s)

        def leaf_marker(n: int) -> None:
            if n > 0:
                leaf_marker(n - 1)
                return
            s._async_routine(0, sys._getframe())

        try:
            for _ in range(5):
                leaf_marker(3)
            self.assertIn("leaf_marker", s.dumps())

            # Changing regex to non-matching must immediately invalidate stack cache
            s.clear()
            s.regex_patterns = [re.compile("no_such_symbol_xyz")]
            for _ in range(5):
                leaf_marker(3)
            self.assertEqual(s.dumps(), "")

            # Changing regex to match leaf_marker must capture only matching frames
            s.clear()
            s.regex_patterns = [re.compile("leaf_marker")]
            for _ in range(5):
                leaf_marker(3)
            dump = s.dumps()
            self.assertIn("leaf_marker", dump)
            for line in dump.splitlines():
                stack_part = line.rsplit(" ", 1)[0]
                frames = stack_part.split(";")[1:]  # skip thread name
                self.assertEqual(len(frames), 4)
                for fr in frames:
                    self.assertIn("leaf_marker", fr)
        finally:
            _telexsys.AsyncSampler.stop(s)

    def test_direct_c_flamegraph_export_matches_text_pipeline(self):
        site_path = site.getsitepackages()[0]
        work_dir = os.getcwd()
        package_path = os.path.dirname(site_path)

        s = TelexSysAsyncSampler(ignore_self=False)
        s.sampling_tid = threading.get_ident()
        _telexsys.AsyncSampler.start(s)

        def branch_a(depth: int) -> None:
            if depth > 0:
                branch_a(depth - 1)
                return
            s._async_routine(0, sys._getframe())

        def branch_b() -> None:
            branch_a(2)
            s._async_routine(0, sys._getframe())

        try:
            for _ in range(10):
                branch_a(4)
            for _ in range(7):
                branch_b()
        finally:
            _telexsys.AsyncSampler.stop(s)

        html_direct, total_direct = FlameGraph.render_from_sampler(
            s,
            site_path=site_path,
            package_path=package_path,
            work_dir=work_dir,
            full_path=False,
        )
        lines = process_stack_trace(s.dumps().splitlines(), site_path, work_dir)
        fg = FlameGraph(lines, package_path=package_path, work_dir=work_dir)
        fg.parse_input()
        html_text = fg.generate_html()

        d_direct = _extract_embedded_json(html_direct)
        d_text = _extract_embedded_json(html_text)

        self.assertEqual(total_direct, fg.sample_count)
        self.assertEqual(d_direct["version"], d_text["version"])
        self.assertEqual(
            d_direct["meta"]["total_samples"], d_text["meta"]["total_samples"]
        )
        self.assertEqual(d_direct["meta"]["max_depth"], d_text["meta"]["max_depth"])
        self.assertEqual(
            d_direct["meta"]["unique_stacks"], d_text["meta"]["unique_stacks"]
        )

        # Verify total & self sample attribution by function name matches identically
        def aggregate_by_raw(payload: dict) -> dict[str, tuple[int, int]]:
            frames = payload["frames"]
            totals: dict[str, list[int]] = defaultdict(lambda: [0, 0])

            def walk(node: list) -> None:
                raw = frames[node[0]]["raw"]
                totals[raw][0] += node[1]
                totals[raw][1] += node[2]
                if len(node) > 3:
                    for ch in node[3]:
                        walk(ch)

            walk(payload["tree"])
            return {k: (v[0], v[1]) for k, v in totals.items()}

        self.assertEqual(aggregate_by_raw(d_direct), aggregate_by_raw(d_text))

    def test_chrome_trace_sweep_line_randomized_differential(self):
        rng = random.Random(2026)
        for trial in range(25):
            evs = []
            for _ in range(60):
                ts = rng.choice([0, 5, 10, 10, 20, 35, 50])
                dur = rng.choice([0, 5, 10, 15, 25, 40])
                ev = {
                    "ph": "X",
                    "pid": rng.choice([1, 2]),
                    "tid": rng.choice([10, 20]),
                    "ts": ts,
                    "dur": dur,
                }
                if rng.random() > 0.1:
                    ev["name"] = f"op_{rng.randrange(6)}"
                if rng.random() > 0.5:
                    ev["cat"] = f"cat_{rng.randrange(3)}"
                evs.append(ev)

            # Reference O(N^2) via _build_call_tree + _build_stack_trace
            ref = ChromeTraceConverter("dummy.json")
            ref.events = evs
            te = ref._build_call_tree()
            ref_stacks: dict[str, int] = defaultdict(int)
            for (pid, tid), tevs in te.items():
                for idx, ev in enumerate(tevs):
                    if ev.get("dur", 0) <= 0:
                        continue
                    st = ref._build_stack_trace(tevs, idx, ev["start"])
                    if not st:
                        continue
                    line = ref._format_stack_line(pid, tid, st)
                    ref_stacks[line] += max(1, round(ev["dur"] * 100))

            fast = ChromeTraceConverter("dummy.json")
            fast.events = evs
            fast_stacks = fast.convert_to_folded()

            self.assertEqual(
                dict(ref_stacks),
                dict(fast_stacks),
                f"Sweep-line mismatch on trial {trial}",
            )

    def test_gc_stats_byte_exact_sizeof_parity(self):
        class Plain:
            def __init__(self, x: int):
                self.x = x

        class Slotted:
            __slots__ = ("a", "b")

            def __init__(self, a: int, b: int):
                self.a = a
                self.b = b

        class CustomSize:
            def __sizeof__(self) -> int:
                return 4096

        items = [
            {"k": 1},
            [1, 2, 3],
            (1, 2, 3, 4),
            Plain(42),
            Slotted(1, 2),
            CustomSize(),
            {1, 2, 3},
            bytearray(100),
        ] * 50
        objs = gc.get_objects()
        res = _gc_stats.calculate_stats(objs, True)
        expected_total = sum(sys.getsizeof(o) for o in objs)
        self.assertEqual(res["total_objects"], len(objs))
        self.assertEqual(res["total_memory"], expected_total)
        # Keep items alive until after measurement
        self.assertEqual(len(items), 400)

    def test_gc_stats_mutating_sizeof_safety(self):
        # Custom __sizeof__ shrinking objects & dropping a heap class must not crash
        holder: list = []
        should_clear = [False]

        def make_heap_instance():
            class Ephemeral:
                def __sizeof__(self):
                    if should_clear[0]:
                        holder.clear()
                    return 256

            return Ephemeral()

        inst = make_heap_instance()
        expected_mem = sys.getsizeof(inst)
        should_clear[0] = True
        holder.extend([inst, 1, 2, 3, 4])
        del inst
        res = _gc_stats.calculate_stats(holder, True)
        self.assertEqual(res["total_objects"], 1)
        self.assertEqual(res["total_memory"], expected_mem)
        self.assertEqual(res["type_counter"], {"Ephemeral": 1})

    def test_tree_mode_call_site_line_numbers(self):
        s = TelexSysAsyncSampler(tree_mode=True, ignore_self=False)
        s.sampling_tid = threading.get_ident()
        _telexsys.AsyncSampler.start(s)
        recorded_lines: list[int] = []

        def callee():
            recorded_lines.append(sys._getframe().f_lineno + 1)
            s._async_routine(0, sys._getframe())

        def caller():
            callee()
            callee()

        try:
            caller()
        finally:
            _telexsys.AsyncSampler.stop(s)

        dump = s.dumps()
        # Two distinct call-site lines in caller() must produce 2 distinct stack lines
        lines = [ln for ln in dump.splitlines() if "callee" in ln]
        self.assertEqual(len(lines), 2)
        self.assertEqual(sum(int(ln.rsplit(" ", 1)[1]) for ln in lines), 2)

    def test_recycled_tid_updates_thread_name(self):
        s = TelexSysAsyncSampler(ignore_self=False)
        s.sampling_tid = threading.get_ident()
        _telexsys.AsyncSampler.start(s)
        try:
            # Spawn sequential threads (OS commonly recycles pthread_t between runs)
            for idx in range(20):
                ready = threading.Event()
                release = threading.Event()

                def worker(r=ready, rel=release):
                    r.set()
                    rel.wait()

                t = threading.Thread(target=worker, name=f"RecycledWorker-{idx}")
                t.start()
                ready.wait()
                for _ in range(3):
                    s._async_routine(0, sys._getframe())
                release.set()
                t.join()
        finally:
            _telexsys.AsyncSampler.stop(s)

        dump = s.dumps()
        for idx in range(20):
            self.assertIn(f"RecycledWorker-{idx};", dump)

    def test_duplicate_code_labels_merged(self):
        s = TelexSysAsyncSampler(ignore_self=False)
        s.sampling_tid = threading.get_ident()
        _telexsys.AsyncSampler.start(s)
        try:
            for _ in range(10):
                exec(
                    "s._async_routine(0, sys._getframe())",
                    {"s": s, "sys": sys},
                )
        finally:
            _telexsys.AsyncSampler.stop(s)

        dump_lines = s.dumps().splitlines()
        # All 10 distinct <string>:<module>:1 PyCodeObjects must merge into ONE line!
        self.assertEqual(len(dump_lines), 1)
        self.assertTrue(dump_lines[0].endswith(" 10"))

    def test_flamegraph_attribute_mutation_updates_to_dict_and_html(self):
        fg = FlameGraph(["MainThread;app.py:run:10 5"], title="Initial", inverted=False)
        fg.parse_input()
        d1 = fg.to_dict()
        h1 = fg.generate_html()
        self.assertEqual(d1["meta"]["title"], "Initial")
        self.assertIn("<title>Initial</title>", h1)

        # Mutate returned dict (must not corrupt internal cache) & mutate fg attributes
        d1["meta"]["title"] = "Corrupted"
        fg.title = "Updated Title"
        fg.inverted = True
        d2 = fg.to_dict()
        h2 = fg.generate_html()
        self.assertEqual(d2["meta"]["title"], "Updated Title")
        self.assertTrue(d2["meta"]["inverted"])
        self.assertIn("<title>Updated Title</title>", h2)
        self.assertIn('data-orientation="inverted"', h2)

    def test_chrome_trace_touching_intervals(self):
        events = [
            {"ph": "X", "pid": 1, "tid": 1, "ts": 0, "dur": 10, "name": "a"},
            {"ph": "X", "pid": 1, "tid": 1, "ts": 10, "dur": 10, "name": "b"},
            {"ph": "X", "pid": 1, "tid": 1, "ts": 20, "dur": 10, "name": "c"},
            {"ph": "X", "pid": 1, "tid": 1, "ts": 22, "dur": 5, "name": "c_child"},
        ]
        conv = ChromeTraceConverter("dummy.json")
        conv.events = events
        stacks = conv.convert_to_folded()
        self.assertEqual(
            dict(stacks),
            {
                "Process(1);Thread(1);a": 1000,
                "Process(1);Thread(1);b": 1000,
                "Process(1);Thread(1);c": 1000,
                "Process(1);Thread(1);c;c_child": 500,
            },
        )

    def test_lazy_exports_in_dir_and_c_setter_safety(self):
        import telex

        names = dir(telex)
        self.assertIn("TeleXMonitor", names)
        self.assertIn("TeleXShell", names)

        s = _telexsys.AsyncSampler()
        s.sampling_tid = threading.get_ident()
        s.start()
        try:
            with self.assertRaises(TypeError):
                s._async_routine(0, "not_a_frame")  # type: ignore[arg-type]
            # Verify SAMPLING lock was properly released after TypeError
            s._async_routine(0, sys._getframe())
            self.assertEqual(s.sampling_times, 1)
        finally:
            s.stop()

        # Deleting C properties must raise AttributeError, not segfault
        with self.assertRaises(AttributeError):
            del s.focus_mode
        with self.assertRaises(AttributeError):
            del s.regex_patterns

        # Mutating caller's regex list must not corrupt sampler's internal tuple
        pats = [re.compile("foo")]
        s.regex_patterns = pats
        pats.clear()
        self.assertEqual(len(s.regex_patterns), 1)

    def test_negative_sampling_interval_raises_value_error(self):
        s = _telexsys.Sampler()
        with self.assertRaises(ValueError):
            s.sampling_interval = -5
        s.sampling_interval = 0
        self.assertEqual(s.sampling_interval, 0)
        s.sampling_interval = 1000
        self.assertEqual(s.sampling_interval, 1000)

    def test_regex_callback_mutating_sampler_config_mid_sample(self):
        s = TelexSysAsyncSampler(focus_mode=False, tree_mode=False)
        s.sampling_tid = threading.get_ident()
        _telexsys.AsyncSampler.start(s)
        mutated = [False]

        class MutatingPattern:
            def search(self, text: str):
                if not mutated[0]:
                    mutated[0] = True
                    # Drop original regex_tuple and switch filter config mid-sample
                    s.regex_patterns = None
                    s.focus_mode = True
                return None

        def probe_fn():
            s._async_routine(0, sys._getframe())

        try:
            s.regex_patterns = [MutatingPattern()]
            # First sample runs MutatingPattern.search() -> clears regex & sets focus_mode
            probe_fn()
            self.assertTrue(mutated[0])
            self.assertIsNone(s.regex_patterns)
            self.assertTrue(s.focus_mode)

            # Subsequent samples at the same call site (WITHOUT s.clear()) must NOT
            # hit a poisoned L1/L2 cache from sample 1; they must record under the
            # new config (regex=None, focus_mode=True).
            for _ in range(5):
                probe_fn()
            dump = s.dumps()
            self.assertIn("probe_fn", dump)
        finally:
            _telexsys.AsyncSampler.stop(s)

    def test_gc_stats_evil_metaclass_getattr_mutating_objects(self):
        # Regression test for UAF when getattr(tp, "__sizeof__") clears `objects`
        holder: list = []

        class EvilMeta(type):
            def __getattribute__(cls, name):
                if name == "__sizeof__":
                    holder.clear()
                return super().__getattribute__(name)

        class Evil(metaclass=EvilMeta):
            def __sizeof__(self):
                return 128

        inst = Evil()
        expected = sys.getsizeof(inst)
        holder.append(inst)
        del inst
        res = _gc_stats.calculate_stats(holder, True)
        self.assertEqual(res["total_objects"], 1)
        self.assertEqual(res["total_memory"], expected)
        self.assertEqual(res["type_counter"], {"Evil": 1})

    def test_regex_epoch_not_poisoned_when_regex_changes_mid_stack(self):
        # Regression test: mutating regex_patterns on frame 0 must NOT stamp
        # stale regex results onto subsequent frames under the new regex_epoch.
        s = TelexSysAsyncSampler(focus_mode=False, tree_mode=False)
        s.sampling_tid = threading.get_ident()
        _telexsys.AsyncSampler.start(s)
        switched = [False]

        class SwitchingPattern:
            def search(self, text: str):
                if not switched[0]:
                    switched[0] = True
                    s.regex_patterns = [re.compile("target_leaf_marker")]
                return None

        def target_leaf_marker():
            s._async_routine(0, sys._getframe())

        def outer_caller():
            target_leaf_marker()

        try:
            s.regex_patterns = [SwitchingPattern()]
            outer_caller()
            self.assertTrue(switched[0])
            # Without calling s.clear(), subsequent samples must re-evaluate
            # target_leaf_marker under the new regex_epoch and record it!
            for _ in range(5):
                outer_caller()
            dump = s.dumps()
            self.assertIn("target_leaf_marker", dump)
        finally:
            _telexsys.AsyncSampler.stop(s)

    def test_cross_thread_cold_queue_epoch_not_poisoned(self):
        # Regression test: mutating focus_mode in thread 1's cold callback must
        # NOT allow thread 2 (still in the same cold_q with stale cfg) to populate
        # the new epoch's L1/L2 cache with stale focus_mode=False stdlib frames.
        s = TelexSysAsyncSampler(focus_mode=False, tree_mode=False)
        s.sampling_tid = threading.get_ident()
        _telexsys.AsyncSampler.start(s)

        ready = threading.Event()
        release = threading.Event()

        def worker():
            ready.set()
            release.wait()

        t = threading.Thread(target=worker, name="ColdQueueWorker")
        t.start()
        ready.wait()

        switched = [False]

        class FocusFlipPattern:
            def search(self, text: str):
                if not switched[0]:
                    switched[0] = True
                    s.focus_mode = True
                    s.regex_patterns = None
                return None

        try:
            s.regex_patterns = [FocusFlipPattern()]
            # Sample 1: cold_q has MainThread + ColdQueueWorker (blocked in threading.py)
            s._async_routine(0, sys._getframe())
            self.assertTrue(switched[0])
            self.assertTrue(s.focus_mode)

            # Subsequent 10 samples under focus_mode=True (NO s.clear()) must NOT
            # hit a poisoned L1/L2 cache containing stdlib threading.py frames!
            for _ in range(10):
                s._async_routine(0, sys._getframe())

            dump = s.dumps()
            worker_stdlib_samples = 0
            for line in dump.splitlines():
                if line.startswith("ColdQueueWorker;") and "threading.py" in line:
                    worker_stdlib_samples += int(line.rsplit(" ", 1)[1])
            # At most 1 sample from Sample 1 itself (never cached for samples 2..11)
            self.assertLessEqual(worker_stdlib_samples, 1)
        finally:
            release.set()
            t.join()
            _telexsys.AsyncSampler.stop(s)

    def test_regex_pattern_del_sees_invalidated_cache(self):
        s = _telexsys.AsyncSampler()
        s.sampling_tid = threading.get_ident()
        s.start()

        def del_probe():
            s._async_routine(0, sys._getframe())

        class EvilDelPat:
            def search(self, text):
                return None

            def __del__(self):
                del_probe()

        try:
            s.regex_patterns = [EvilDelPat()]
            del_probe()
            # Replacing regex_patterns must invalidate caches BEFORE EvilDelPat.__del__
            s.regex_patterns = [re.compile("del_probe")]
            self.assertIn("del_probe", s.dumps())
        finally:
            s.stop()

    def test_recycled_tid_with_gc_aba_pointer_reuse(self):
        s = TelexSysAsyncSampler(ignore_self=False)
        s.sampling_tid = threading.get_ident()
        _telexsys.AsyncSampler.start(s)
        try:
            for idx in range(30):
                ready = threading.Event()
                release = threading.Event()

                def worker(r=ready, rel=release):
                    r.set()
                    rel.wait()

                t = threading.Thread(target=worker, name=f"ABAWorker-{idx}")
                t.start()
                ready.wait()
                s._async_routine(0, sys._getframe())
                release.set()
                t.join()
                # Explicitly drop reference & GC so pymalloc may reuse the Thread address
                del t
                gc.collect()
        finally:
            _telexsys.AsyncSampler.stop(s)

        dump = s.dumps()
        for idx in range(30):
            self.assertIn(f"ABAWorker-{idx};", dump)

    def test_flamegraph_to_dict_deep_isolation_and_path_reclassification(self):
        import tempfile

        with tempfile.TemporaryDirectory() as tmpdir:
            pkg_file = os.path.join(tmpdir, "mod.py")
            with open(pkg_file, "w", encoding="utf-8") as f:
                f.write("# dummy\n")

            fg = FlameGraph(
                ["MainThread;mod.py:run:10 5"],
                work_dir=tmpdir,
                package_path="",
            )
            fg.parse_input()
            d1 = fg.to_dict()
            cats1 = {f["func"]: f["cat"] for f in d1["frames"]}
            self.assertEqual(cats1["run"], "user")

            # Mutate nested frames and tree in the returned dict
            d1["frames"][0]["func"] = "CORRUPTED"
            d1["tree"][1] = 999999
            d1["tree"][3].clear()

            d2 = fg.to_dict()
            self.assertEqual(d2["tree"][1], 5)
            self.assertEqual(len(d2["tree"][3]), 1)
            self.assertNotIn("CORRUPTED", [f["func"] for f in d2["frames"]])

            # Changing work_dir / package_path must invalidate cached graph & re-classify
            fg.work_dir = ""
            fg.package_path = tmpdir
            d3 = fg.to_dict()
            cats3 = {f["func"]: f["cat"] for f in d3["frames"]}
            self.assertEqual(cats3["run"], "stdlib")
