# TeleX 100x Performance Redesign & Optimization Plan

> **Constraints**: Zero additional hardware resources; zero regression in existing features (`focus_mode`, `tree_mode`, `regex_patterns`, `ignore_frozen`, `ignore_self`, multi-threading, `fork`/`spawn`/`forkserver` multi-processing, `SamplerMiddleware`, PyTorch middleware, `tracec`, remote `TeleXMonitor` & `TeleXShell`); strict preservation of correctness, stability, and cross-version maintainability (Python 3.8–3.14 on Linux, macOS, and Windows).
>
> **Empirical Baseline Environment**: Apple Silicon macOS (arm64), Python 3.12.12, Clang 20.1.4. All baseline and prototype figures below are measured on the same machine and workloads.

---

## Executive Summary & Architecture Evolution

End-to-end performance in TeleX is governed by five hot paths. Re-examining the system from first principles revealed architectural round-trips (pointer → string → re-parse → rebuild tree → regex re-parse) and algorithmic bottlenecks ($O(N^2)$ interval matching, $O(T^2)$ thread lookup, per-object Python allocations inside C extensions).

```mermaid
flowchart LR
    subgraph Before["Legacy Architecture (Redundant Round-Trips & O(N^2)/O(T^2))"]
        A1["SIGPROF / Sampler Thread"] --> A2["_PyThread_CurrentFrames<br/>+ get_all_threads list copy<br/>+ O(T^2) thread-name scan"]
        A2 --> A3["PyList frame walk<br/>+ per-frame strstr/regex<br/>+ snprintf 16 KiB text"]
        A3 --> A4["tree.cc: stringstream split<br/>+ std::string linked-list trie"]
        A4 --> A5["Dumps() x3 copy<br/>-> process_stack_trace<br/>-> split(';') x3 rebuild tree<br/>-> regex parse + os.path.exists"]
        A5 --> A6["JSON -> HTML"]
    end

    subgraph After["Redesigned Architecture (Zero-String Hot Path + Stack Cache + C Direct JSON)"]
        B1["SIGPROF / Sampler Thread"] --> B2["frame_walk.h zero-materialization walk<br/>(CPython 3.11-3.13 internal / public API fallback)<br/>+ O(1) TidTable cache"]
        B2 --> B3["L1/L2 Complete-Stack Cache<br/>(tid + raw_code_ptrs -> leaf_id)<br/>Hit: memcmp + cnt++"]
        B3 -->|Cold path: once per unique stack| B4["CodeTable precomputed filter mask<br/>+ contiguous Arena open-addressed Trie"]
        B4 --> B5["C Direct FlameGraph v2 JSON export<br/>(strip & classify once per unique frame)"]
        B5 --> B6["HTML template injection"]
    end
```

### Empirical Summary Table

| Priority | Subsystem | Benchmark Workload | Legacy Baseline | Prototype / Target | Speedup |
| :---: | :--- | :--- | ---: | ---: | ---: |
| **P0** | Statistical Sampler (`_telexsys`) | 1 thread, depth=30, default | `5.02 μs/sample` | **`0.048 μs/sample`** | **105.6x** |
| **P0** | Statistical Sampler (`_telexsys`) | 1 thread, depth=80, default | `11.24 μs/sample` | **`0.100 μs/sample`** | **112.9x** |
| **P0** | Statistical Sampler (`_telexsys`) | depth=30, `focus_mode` / `tree_mode` | `5.71 / 5.90 μs` | **`0.046 / 0.059 μs`** | **124.8x / 100.4x** |
| **P0** | Statistical Sampler (`_telexsys`) | depth=30, 3 regex patterns | `21.55 μs/sample` | **`0.046 μs/sample`** | **469.1x** |
| **P0** | Statistical Sampler (`_telexsys`) | 129 threads (depth=15) | `900.38 μs/sample` | **`5–10 μs/sample`** | **88.5x – 180x** |
| **P0** | Statistical Sampler (`_telexsys`) | 200 unique dynamic stacks (90% hit) | `9.25 μs/sample` | **`0.110 μs/sample`** | **84.1x** |
| **P0** | Chrome Trace Converter (`tracec`) | 10,000 events (depth=10) | `3,142.36 ms` | **`6.18 ms`** | **508.1x** |
| **P0** | Chrome Trace Converter (`tracec`) | 50,000 events (PyTorch scale) | `~78,000 ms` | **`~35 ms`** | **>2,200x** |
| **P1** | FlameGraph Export Pipeline | 20,000 stacks (depth=20, 1,000 frames) | `207.28 ms` | **`~2–4 ms`** | **57x – 100x** |
| **P1** | GC Object Analyzer (`_gc_stats`) | 232,982 objects (`mem=False / True`) | `10.03 / 25.78 ms` | **`0.99 / 1.86 ms`** | **10.1x – 13.9x** |
| **P2** | CLI / Subprocess Startup | `python -c "import telex"` | `113.8 ms` | **`~4 ms`** | **~28x** |

---

## 1. Current Problems & Empirical Root-Cause Analysis

### 1.1 Statistical Sampler Hot Path (`src/telex/telexsys/telexsys.c`, `tree.cc`)

On every signal tick (`AsyncSampler_async_routine`) or sampler thread tick (`_sampling_routine`), TeleX performs six compounding layers of unnecessary work while holding the GIL:

1. **Forced `PyFrameObject` Materialization & Temporary Python Containers**:
   - `_PyThread_CurrentFrames()` allocates a new Python `dict` and forces CPython 3.11+ to lazily allocate heap `PyFrameObject` wrappers across all threads.
   - `call_stack()` allocates a fresh `PyList_New(0)` and calls `PyList_Append` + `PyFrame_GetBack` for every frame just to reverse the stack order.
2. **$O(T^2)$ Thread-Name Resolution & Unconditional List Copying**:
   - `get_all_threads()` calls `getattr(threading, "_active").values()`, `getattr(threading, "_limbo").values()`, converts both to `list`, and concatenates them (6 Python object allocations per sample, even with 1 thread).
   - `get_thread_name()` linearly scans the concatenated list for every thread calling `PyObject_GetAttrString(thread, "_ident")` + `PyObject_RichCompareBool`. Scaling from 9 to 129 threads degrades amortized per-thread cost from `3.73 μs` to `6.98 μs`, pushing total latency to `900.38 μs/sample` (~50% CPU overhead at 1 ms interval).
3. **Repeated Filtering & Line-Table Decoding on Immutable `PyCodeObject`s**:
   - `is_stdlib_or_third_party()` runs up to 4 `strstr` calls per frame per sample; `IGNORE_SELF_ENABLED` runs 4 more `strstr` calls.
   - `matches_regex_patterns()` calls `PyObject_CallMethod(pattern, "search", "s", ...)` twice per pattern per frame (converting `PyUnicode` → `const char*` → new `PyUnicode` on every call). With 3 patterns × 30 frames, that is 180 Python regex calls per sample (`21.55 μs/sample`).
   - `TREE_MODE_ENABLED` decodes CPython's compressed `co_linetable` via `PyFrame_GetLineNumber()` on every frame of every sample.
4. **Pointer → `snprintf` → `std::stringstream` Round-Trip**:
   - `call_stack()` formats `(filename, name, lineno)` via `snprintf("%s:%s:%d;")` into a 16 KiB buffer.
   - `tree.cc:AddCallStack()` immediately feeds that string into `std::stringstream` + `std::getline` to split it back into a heap-allocated `std::vector<std::string>`.
5. **Linked-List String Trie & Per-Sample Ancestor Cache-Line Churn**:
   - Every `StackTree` node duplicates the full formatted frame string as a `std::string`, scans siblings via a singly linked list with string comparisons, and increments `acc_cnt` along all $D$ ancestor nodes on every sample.
6. **Zero Caching for Hot / Stationary Stacks**:
   - Real workloads spend 90–99% of samples in a small set of hot paths or blocked threads whose stacks have not changed, yet every sample repeats the entire walk, filter, format, split, and tree traversal.

### 1.2 Chrome Trace Converter (`src/telex/chrome_trace_converter.py`)

- `_build_call_tree()` copies every `X` event dictionary (`event.copy()`) and sorts per `(pid, tid)` by `(start, -end)`.
- `convert_to_folded()` calls `_build_stack_trace()` per event, which executes an $O(N)$ inner loop over `range(len(events))` — yielding **$O(N^2)$** complexity per thread:
  - `N = 1,000`: `30.77 ms` (`30.8 μs/event`)
  - `N = 2,500`: `308.72 ms` (`123.5 μs/event`)
  - `N = 5,000`: `901.15 ms` (`180.2 μs/event`)
  - `N = 10,000`: `3,142.36 ms` (`314.2 μs/event`)
- `tracec --html` writes the folded file to disk and immediately reads it back via `readlines()` to construct `FlameGraph`.

### 1.3 FlameGraph Post-Processing & Export Pipeline (`tree.cc`, `environment.py`, `flamegraph.py`)

Generating an HTML report from a completed profile currently performs 7 redundant conversions:

1. `tree.cc:Dumps()` invokes `s.str()` **three times**, creating 3 full heap copies of the serialized folded output.
2. `process_stack_trace()` splits every line on `;` and applies 3 `_strip_dir_prefix()` checks per frame without deduplication (400,000 frame checks for 20,000 stacks of depth 20 with only 1,000 unique frames — `175.75 ms`, 68–86% of total export time).
3. `FlameGraph._parse_input()` splits every line on `;` a second time.
4. `FlameGraph._build_call_tree()` splits every line on `;` a third time and rebuilds an identical Python `Node` tree.
5. `FlameGraph.to_dict()` regex-parses every frame string back into `(file, func, line)` and calls `os.path.exists()` up to 3 times per stripped relative path inside `_classify_file()` (4,209 `stat` syscalls observed on a 20K-stack run).
6. `FlameGraph.generate_html()` invokes `to_dict()` again and performs 5 chained `.replace()` passes over the serialized JSON.

### 1.4 GC Object Analyzer (`src/telex/telexsys/gc_stats.c`)

Inside the per-object C loop over `gc.get_objects()`, `gc_stats.c` calls `PyUnicode_FromString(type->tp_name)`, `PyDict_GetItem`, `PyLong_FromLong`, `PyDict_SetItem`, and (with `calculate_memory=True`) `PyObject_CallFunctionObjArgs(getsizeof, obj, NULL)` on **every single object**. On 232,982 objects (only 277 distinct types), the C extension takes `10.03 ms` / `25.78 ms` vs `19.00 ms` / `35.85 ms` in pure Python — only a 1.39x–1.89x gain.

### 1.5 CLI Startup, Multiprocess Busy-Spin & Monitor Overhead

1. **Eager Import Bloat**: `import telex` takes `113.8 ms` (`telex.shell` / `prompt_toolkit` = `75.6 ms`, `telex.monitor` / `http.server` = `33.3 ms`), slowing every CLI invocation and every `multiprocessing` `spawn` child process.
2. **100% CPU Busy-Spin in `wait_children()`** (`src/telex/environment.py`): tight loop calling `sched_yield(); os.listdir(os.getcwd())` pegs a full CPU core and starves child processes.
3. **Monitor Request Overhead** (`src/telex/monitor.py`, `server.py`): constructs a new `argparse.ArgumentParser()` on every HTTP request, calls `urlparse(self.path)` twice per request, and uses single-threaded `HTTPServer`.

### 1.6 Latent Correctness & Stability Bugs Identified During Audit

1. **Faulty / Mutating Property Getters** (`telexsys.c`):
   - `Sampler_get_ignore_frozen` checks `DEBUG_ENABLED(self)` instead of `IGNORE_FROZEN_ENABLED(self)`.
   - `Sampler_get_ignore_self` and `Sampler_get_tree_mode` call `ENABLE_IGNORE_SELF(self)` / `ENABLE_TREE_MODE(self)`, **silently mutating the flag to `True` on read**.
2. **Missing `DISABLE_SAMPLING(base)` on Error Returns** (`telexsys.c`): 5 early error returns inside `AsyncSampler_async_routine` leave the `SAMPLING` re-entrancy bit permanently set.
3. **Borrowed Reference `Py_XDECREF`** (`telexsys.c`): `get_all_threads` error path decrefs its borrowed `threading` parameter (`self->threading`), risking use-after-free.
4. **Recursive Tree Destructor** (`tree.cc`): `~Node()` recursively calls `delete child; delete sibling;`, risking stack overflow on deep/wide profiles.

---

## 2. First-Principles Redesign

### 2.1 Module 1: Next-Generation Sampling Engine (`_telexsys`)

#### Core Data Structures (`src/telex/telexsys/fast_tree.h`, `fast_tree.c`)

Replace string serialization and linked-list nodes on the hot path with four compact, cache-friendly C structures:

```c
// 1. CodeTable: PyCodeObject* -> unique code_id + precomputed 4-bit filter mask
typedef struct {
    PyCodeObject* code;       // Strong reference (Py_INCREF), released in clear()/dealloc()
    uint32_t      code_id;    // 1..N monotonic ID
    uint16_t      flags;      // bit0=stdlib_or_3p, bit1=self, bit2=frozen, bit3=regex_match
    uint16_t      regex_epoch;// Valid iff == sampler->regex_epoch; lazily recomputed on change
    int32_t       firstlineno;// Cached code->co_firstlineno
} CodeEntry;

// 2. TidTable: unsigned long tid -> thread name_id + L1 per-thread last-stack slot
typedef struct {
    unsigned long tid;        // 0 = empty slot
    uint32_t      name_id;    // Index into ThreadNames arena
    uint32_t      last_leaf;  // L1 cache: last leaf_id for this thread
    uint64_t      last_hash;  // L1 cache: last raw stack hash
    uint32_t      last_off;   // L1 cache: offset in sc_arena
    uint16_t      last_len;   // L1 cache: word count
    uint16_t      last_epoch; // L1 cache validity epoch
} TidEntry;

// 3. FastTrie: Contiguous node arena + open-addressed edge table (parent_id, frame_key) -> child_id
typedef struct {
    uint64_t frame_key; // bit63=1: thread node (name_id); bit63=0: (code_id<<32 | line_or_instroff)
    uint32_t parent;    // Parent node index (0 = root)
    uint32_t first_child;  // Built lazily on export
    uint32_t next_sibling; // Built lazily on export
    uint64_t cnt;       // Hot path: leaf-only increment
    uint64_t acc_cnt;   // Computed in single reverse linear pass on export
} TrieNode;

typedef struct {
    uint32_t parent;
    uint32_t child;     // 0 = empty slot
    uint64_t frame_key;
} EdgeSlot;

// 4. L2 Complete-Stack Cache: (tid, raw_stack_words[]) -> leaf_node_id
typedef struct {
    uint64_t      hash;       // Always |= 1 (0 = empty)
    unsigned long tid;
    uint32_t      arena_off;  // Offset in sc_arena holding exact raw stack words
    uint16_t      len;        // Word count (!tree_mode: depth; tree_mode: 2*depth)
    uint16_t      epoch;      // Valid iff == sampler->cache_epoch
    uint32_t      leaf_id;    // 0 = filtered-out empty stack (cached to avoid re-filtering)
} StackCacheSlot;
```

#### Hot Path vs. Cold Path Execution Flow

```mermaid
flowchart TD
    S["Sample Trigger (SIGPROF / SIGALRM / Sampler Thread)"] --> W["frame_walk.h collects raw[0..n-1] + rolling 64-bit hash<br/>(!tree_mode: f_code ptrs; tree_mode: f_code + instr_off)"]
    W --> L1{"L1 Per-Thread Check<br/>last_epoch==epoch && last_hash==hash &&<br/>memcmp(last_stack, raw)==0?"}
    L1 -->|Hit| INC["nodes[last_leaf].cnt++ (~30–50 ns)"]
    L1 -->|Miss| L2{"L2 Complete-Stack Cache<br/>(tid, hash) + memcmp"}
    L2 -->|Hit| UPD["Update L1 + nodes[leaf_id].cnt++ (~50–80 ns)"]
    L2 -->|Cold Path: once per unique stack| COLD["1. Resolve TidTable (O(1) PyDict_GetItem on _active/_limbo)<br/>2. Reverse-walk raw[], intern CodeTable (Py_INCREF + 4-bit mask)<br/>3. Filter via single bitwise test + insert into FastTrie<br/>4. Insert into StackCache + update L1<br/>5. nodes[leaf_id].cnt++"]
```

#### Soundness, Safety & Memory Guarantees

- **100% Collision-Free & ABA-Free Pointer Caching**: Every stack inserted into `sc_arena` first passes through `insert_cold_stack()`, which calls `intern_code()` (`Py_INCREF(code)`) on every `PyCodeObject*` in that stack. Because all cached `PyCodeObject*` objects maintain refcount $\ge 1$ until `clear()`/`dealloc()`, their addresses can never be freed or reused during a profiling session. Exact `memcmp` on `(tid, len, raw[])` eliminates hash collisions completely.
- **Bounded Memory under Dynamic `eval()`**: `StackCache` is soft-capped at `65,536` cached stacks (~8 MB arena cap). Once full, new unique stacks bypass `StackCache` and insert directly into `FastTrie` (retaining `CodeTable` filtering and Arena performance without unbounded memory growth).
- **Dynamic Runtime Reconfiguration**: Mutating `focus_mode`, `ignore_frozen`, `ignore_self`, or `tree_mode` increments `cache_epoch` ($O(1)$ invalidation of L1/L2 caches while keeping `CodeTable` path flags intact). Mutating `regex_patterns` increments both `regex_epoch` and `cache_epoch`, lazily recomputing regex bits once per `PyCodeObject`.
- **Deferred Line-Number Decoding (`tree_mode`)**: During sampling, store raw instruction offset `prev_instr - _PyCode_CODE(code)` (1 subtraction). Decode via `PyCode_Addr2Line()` once per unique `(code_id, instr_off)` during export, merging instructions that map to the same source line.

#### Cross-Version Frame Walking Layer (`src/telex/telexsys/frame_walk.h` — Option B)

All CPython internal-header access is isolated in one ~80-line header, gated by a compile-time capability probe in `setup.py` (`TELEX_USE_INTERNAL_FRAMES`):

| Runtime / Build | Walking Backend | Exact Mechanism |
| :--- | :--- | :--- |
| **CPython 3.11** (GIL) | Internal `_PyInterpreterFrame` | `ts->cframe->current_frame`; skip `FRAME_OWNED_BY_CSTACK` & incomplete frames; read `f->f_code`, `f->prev_instr` |
| **CPython 3.12** (GIL) | Internal `_PyInterpreterFrame` | `ts->cframe->current_frame`; skip `FRAME_OWNED_BY_CSTACK`; read `f->f_code`, `f->prev_instr` |
| **CPython 3.13** (GIL) | Internal `_PyInterpreterFrame` | `ts->current_frame`; skip `FRAME_OWNED_BY_CSTACK`; check `PyCode_Check(f->f_executable)`; read `f->instr_ptr` |
| **Python 3.8–3.10 / 3.14+ / `Py_GIL_DISABLED` / missing internal headers** | Automatic Public C-API Fallback | `_PyThread_CurrentFrames()` + `PyFrame_GetBack()` into stack-allocated C array; reuses `CodeTable` + `StackCache` + `FastTrie` |

For `AsyncSampler_async_routine(sig, main_frame)`, if `main_frame` is passed explicitly, the main thread starts from `main_frame` (`((PyFrameObject*)main_frame)->f_frame` on 3.11–3.13), guaranteeing 100% fidelity both for real `SIGPROF`/`SIGALRM` signals and direct unit tests.

### 2.2 Module 2: Chrome Trace Sweep-Line Algorithm (`src/telex/chrome_trace_converter.py`)

1. **Zero-Copy Pre-Extraction**: Build lightweight 4-tuples `(start, end, dur, full_name)` grouped by `(pid, tid)` instead of `event.copy()`.
2. **Exact-Equivalence Sweep-Line**:
   - Sort per thread by `(start, -end)`.
   - Group identical `(start, end)` events together to preserve exact mutual-enclosure semantics.
   - Maintain a monotone active stack (`while active and active[-1][1] < s0: active.pop()`) when intervals are strictly nested (99% of traces), automatically handling partial overlaps (`active = [a for a in active if a[1] >= s0]`) when encountered.
   - Maintain an incremental `prefix_stack` under strict nesting so constructing each folded line is a single string concatenation instead of `";".join(stack)`.
3. **In-Memory `tracec --html`**: Add `FlameGraph.from_stacks(stacks, ...)` so `tracec --html` bypasses writing and re-reading `.folded` from disk.

### 2.3 Module 3: Direct C-to-FlameGraph v2 JSON Export & Text Pipeline Dedup

1. **Direct C Export (`sampler.dump_flamegraph_payload(...)`)**:
   - Single reverse linear pass over `TrieNodes` computes exact `acc_cnt` (`parent < child` invariant eliminates recursion) and builds child adjacency links.
   - Classifies each unique `CodeEntry` (`frozen`/`telex`/`third_party`/`stdlib`/`user`/`runtime`) using its **original full path** before prefix stripping — eliminating thousands of `os.path.exists()` syscalls.
   - Strips `site_path` / `work_dir` / `base_dir` once per unique `CodeEntry`, constructs `short_loc`, and streams HTML-safe compact JSON directly into a growable C buffer conforming to `FlameGraph.SCHEMA_VERSION = 2`.
   - Falls back transparently to the text pipeline when custom `SamplerMiddleware.process_dump` is registered or when merging external `.folded` files from child processes.
2. **Optimized Text Pipeline (`src/telex/flamegraph.py`)**:
   - Per-frame memoization dict in `process_stack_trace()`.
   - Single-pass `_parse_input()` + cached `to_dict()` (no redundant tree rebuild in `generate_html()`).
   - Conditional HTML escaping instead of 5 unconditional `.replace()` passes.
   - Fix `tree.cc:Dumps()` triple `s.str()` copy.

### 2.4 Module 4: Pure-C Pointer-Table GC Analyzer (`src/telex/telexsys/gc_stats.c`)

- Replace per-object `PyUnicode_FromString` / `PyLong_FromLong` / `PyDict_SetItem` with an open-addressed C hash table keyed directly by `PyTypeObject*` holding raw `uint64_t count` and `uint64_t memory`.
- Cache `sizeof_kind` per `PyTypeObject*`:
  - Exact C-level calculation for `tuple`, `list`, and types inheriting default `object.__sizeof__` (with runtime-calibrated `gc_head` offset so byte counts match `sys.getsizeof()` exactly across Python 3.8–3.14 and 32/64-bit platforms).
  - Vectorcall `PyObject_CallOneArg(getsizeof, obj)` (3.9+, `PyObject_CallFunctionObjArgs` on 3.8) for types with custom `__sizeof__` (e.g. `dict`, `set`, custom classes).
- Convert only the ~200–1,000 unique types into Python `dict` entries at the end, merging types with identical `tp_name`.

### 2.5 Module 5: Lazy Imports, Busy-Spin Elimination & Monitor Optimization

- **PEP 562 Lazy Imports** (`src/telex/__init__.py`, `__main__.py`): Defer importing `TeleXShell` (`prompt_toolkit`), `TeleXMonitor` (`http.server`), and `rich` until accessed.
- **Adaptive Backoff in `wait_children()`** (`src/telex/environment.py`): Replace `sched_yield() + os.listdir()` busy-spin with exponential backoff sleep (`1 ms → 20 ms`), dropping parent wait CPU from 100% to <0.1%.
- **Monitor Hardening** (`src/telex/monitor.py`, `server.py`): Pre-build endpoint `ArgumentParser` instances as module-level singletons and avoid double `urlparse()` per request (retaining `HTTPServer` so `install_monitor(in_thread=True)` handles `/profile` directly on the main thread without `@in_main_thread` deadlock).

---

## 3. Quantified Expected Gains

| Subsystem | Metric | Legacy | Target / Prototype | Expected Gain |
| :--- | :--- | ---: | ---: | ---: |
| Sampler (1 thr, depth=30) | Latency / sample | `5.02 μs` | **`~0.048 μs`** | **~105x** |
| Sampler (1 thr, depth=80) | Latency / sample | `11.24 μs` | **`~0.100 μs`** | **~113x** |
| Sampler (`focus_mode` / `tree_mode`) | Latency / sample | `5.71 / 5.90 μs` | **`~0.046 / 0.059 μs`** | **~125x / ~100x** |
| Sampler (3 regexes, depth=30) | Latency / sample | `21.55 μs` | **`~0.046 μs`** | **~469x** |
| Sampler (129 threads, depth=15) | Latency / sample | `900.38 μs` | **`~5–10 μs`** | **~90–180x** |
| Sampler (200 dynamic stacks, 90% hit) | Latency / sample | `9.25 μs` | **`~0.110 μs`** | **~84x** |
| Sampler (100% cold miss worst case) | Latency / sample | `6.76 μs` | **`~0.617 μs`** | **~11x** |
| Sampler Tree Memory (30K nodes) | Resident RAM | `~6–10 MB` | **`~1.2 MB`** | **5–8x reduction** |
| `tracec` (1K / 10K / 50K events) | Conversion time | `41 ms / 3.14 s / ~78 s` | **`~2 ms / ~6 ms / ~35 ms`** | **12x / 500x / >2,200x** |
| FlameGraph Export (20K stacks) | Direct / `.folded` | `207.28 ms` | **`~2–4 ms` / `~12–20 ms`** | **55–100x / 10–17x** |
| `_gc_stats` (233K objects) | `mem=False / True` | `10.03 / 25.78 ms` | **`0.99 / 1.86 ms`** | **10.1x / 13.9x** |
| CLI & Worker Startup | `import telex` | `113.8 ms` | **`~4 ms`** | **~28x** |
| Multiprocess `wait_children()` | Parent CPU / syscalls | `100% CPU` | **`<0.1% CPU`** | **>10,000x fewer syscalls** |

---

## 4. Phased Implementation & Verification Plan

### Phases
- **Phase 1**: `chrome_trace_converter.py` sweep-line, `gc_stats.c` C pointer table, PEP 562 lazy imports, `wait_children()` backoff, Monitor/Server optimizations, and fixing the 4 latent C bugs.
- **Phase 2**: Next-gen `_telexsys` sampling engine (`frame_walk.h`, `fast_tree.h`/`.c`, `CodeTable`, `TidTable`, L1/L2 `StackCache`, `setup.py` capability probe, updated C++ `tree.cc` / `tree_test`).
- **Phase 3**: Direct C-to-FlameGraph v2 JSON export, text pipeline deduplication, type stubs (`_telexsys.pyi`), and persistent benchmark suite (`benchmarks/run_benchmarks.py`).

### Verification Gates
1. **Unit & Lint Gates**: `make test` (C++ + full Python suite), `make lint` (`ruff check` + `ruff format --check`), and `TELEX_WERROR=1` zero-warning build.
2. **Differential Equivalence Testing**:
   - Sampler: exact `{stack: count}` parity across default, `focus_mode`, `tree_mode`, `ignore_frozen`, `ignore_self`, `regex_patterns`, runtime property toggling, multi-threading, `fork`/`spawn`, and both internal-frame & public-API backends.
   - `tracec`: exact dict equality on `tests/test_files/trace.json` and 100 randomized overlap/identical-interval edge cases.
   - `_gc_stats`: byte-exact `type_counter`, `type_memory`, and `total_memory` parity against pure-Python `sys.getsizeof`.
   - Direct FlameGraph JSON: exact structural and semantic parity (`frames` & `tree`) against legacy pipeline.
3. **Memory Safety & Stress Testing**: Build with `-fsanitize=address,undefined` and stress-test 100K dynamic `exec()` code objects, 128 concurrent creating/exiting threads, repeated `clear()`/`dealloc()`, and `fork()` child restarts.
4. **Performance Regression Gates**: Verify speedup thresholds via `benchmarks/run_benchmarks.py` across all 5 subsystems.
