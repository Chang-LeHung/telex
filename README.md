<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="https://raw.githubusercontent.com/Chang-LeHung/telex/master/docs/assets/logo-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="https://raw.githubusercontent.com/Chang-LeHung/telex/master/docs/assets/logo.svg" />
  <img alt="TeleX — Remote Python Profiler &amp; Diagnostics" src="https://raw.githubusercontent.com/Chang-LeHung/telex/master/docs/assets/logo.svg" width="260" />
</picture>

<p><strong>Low-overhead Python sampling profiler, live remote diagnostics, and self-contained interactive HTML flame graphs.</strong></p>

[![CI](https://img.shields.io/github/actions/workflow/status/Chang-LeHung/telex/ci.yml?branch=master&style=flat-square&label=CI)](https://github.com/Chang-LeHung/telex/actions/workflows/ci.yml)
[![PyPI](https://img.shields.io/pypi/v/telex?style=flat-square&color=c2410c)](https://pypi.org/project/telex/)
[![Python](https://img.shields.io/pypi/pyversions/telex?style=flat-square)](https://pypi.org/project/telex/)
[![Platforms](https://img.shields.io/badge/platform-Linux%20%7C%20macOS%20%7C%20Windows-111827?style=flat-square)](https://github.com/Chang-LeHung/telex)
[![License](https://img.shields.io/badge/license-Apache--2.0-2563eb?style=flat-square)](https://github.com/Chang-LeHung/telex/blob/master/LICENSE)

<p>
  <a href="#installation">Installation</a> &nbsp;·&nbsp;
  <a href="#quick-start">Quick Start</a> &nbsp;·&nbsp;
  <a href="#remote-live-diagnostics">Remote Diagnostics</a> &nbsp;·&nbsp;
  <a href="#interactive-html-flame-graph">HTML Flame Graph</a> &nbsp;·&nbsp;
  <a href="#pytorch--chrome-trace-tracec">PyTorch &amp; TraceC</a> &nbsp;·&nbsp;
  <a href="#cli-reference">CLI Reference</a>
</p>

</div>

---

<p align="center">
  <img src="https://raw.githubusercontent.com/Chang-LeHung/telex/master/docs/assets/flamegraph-preview.png" alt="TeleX Interactive HTML Flame Graph" width="100%" />
</p>

<p align="center">
  <sub>Single-file offline HTML report — HiDPI Canvas flame graph, smooth zoom transitions, minimap, Hotspots, Sandwich (Callers/Callees), and Call Tree.</sub>
</p>

---

## Why TeleX?

TeleX combines a native **C/C++ statistical sampler**, a **remote HTTP diagnostic monitor + interactive shell**, and a **modern single-file HTML analyzer** — designed to pinpoint Python bottlenecks locally or inside live services with minimal overhead.

| Capability | Details |
| --- | --- |
| **Native Sampling Engine** | C/C++ extension (`_telexsys`) using `SIGPROF` (CPU time) and `SIGALRM` (Wall-clock time) with microsecond intervals. |
| **Multi-Thread & Multi-Process** | Tracks all Python threads and automatically instruments `fork`, `spawn`, and `forkserver` child processes, merging profiles into one view. |
| **Live Remote Diagnostics** | Embed `telex.install_monitor()` in long-running services and attach via `TeleX Shell` to dump thread stacks, profile on demand, and inspect GC state. |
| **Interactive HTML Reports** | Zero-dependency offline `.html` with 4 synchronized views (**Flame Graph**, **Hotspots**, **Sandwich**, **Call Tree**), PNG & `.folded` export, and Light/Dark themes. |
| **Noise-Free Filtering** | `--focus-mode` isolates user code from stdlib/third-party noise; `--regex-patterns` filters stacks by symbol or file path. |
| **Ecosystem Ready** | CLI (`telex`), `@profile` & `Profiler` API, Jupyter `%%telex` cell magic, PyTorch Profiler middleware, and `tracec` Chrome Trace converter. |

---

## Installation

```bash
pip install telex
# or with uv
uv add telex
```

Optional integrations:

```bash
pip install "telex[jupyter]"   # Jupyter / IPython %%telex cell magic
pip install "telex[torch]"     # PyTorch profiler middleware
pip install "telex[all]"       # All optional dependencies
```

Supports **Python 3.8 – 3.14** on **Linux**, **macOS**, and **Windows**.

---

## Quick Start

### 1. Command Line Profiling

```bash
# Profile a script -> outputs result.html
telex app.py

# Tune sampling interval (2000 μs = 2 ms) and pass script arguments after `--`
telex app.py --interval 2000 -o profile.html -- --epochs 10 --batch-size 64

# Profile a Python module or inline command
telex -m pytest
telex -c "sum(i * i for i in range(10_000_000))"

# Focus only on your own code (hide stdlib & third-party frames)
telex --focus-mode app.py

# Filter stacks with one or more regex patterns
telex --regex-patterns "my_app|worker" app.py

# Use wall-clock timer to capture I/O wait, locks, and sleep
telex --time wall app.py

# Render / merge one or more existing .folded stack files into HTML
telex -p worker1.folded worker2.folded -o merged.html
```

### 2. Python API (`@profile` & `Profiler`)

```python
from telex import Profiler, profile

# Decorator API
@profile(sampling_interval=2000, focus_mode=True, file="compute.html")
def compute():
    return sum(i * i for i in range(5_000_000))

compute()

# Context manager with fine-grained pause / resume control
with Profiler(sampling_interval=2000, output="pipeline.html") as prof:
    prepare_data()
    prof.pause()
    wait_for_external_io()
    prof.resume()
    run_inference()
```

### 3. Jupyter / IPython Cell Magic

```python
%load_ext telex.jupyter
```

```python
%%telex --interval 2000 --focus-mode --var report_html
def fib(n):
    return n if n <= 1 else fib(n - 1) + fib(n - 2)

fib(32)
```

The interactive flame graph renders inline in the notebook output cell (and optionally stores the raw HTML string in `report_html`).

---

## Remote Live Diagnostics

TeleX ships a lightweight embedded HTTP monitor (`TeleXMonitor`) and an interactive diagnostic CLI (`TeleXShell`) with tab completion and history — inspect production or staging Python processes without restarting them.

**1. Enable the monitor inside your service:**

```python
import telex

# Starts a daemon HTTP diagnostic server on 127.0.0.1:8026
monitor = telex.install_monitor(host="127.0.0.1", port=8026)
```

**2. Attach from another terminal with `telex`:**

```text
$ telex
Welcome to TeleX Shell 0.1.0
>>> attach 127.0.0.1:8026
Attached to 127.0.0.1:8026
>>> stack --strip-site-packages       # dump live call stacks of all threads
>>> profile start --interval 2000     # start on-demand profiling
>>> profile stop -f live.html         # stop & export interactive HTML flame graph
>>> gc-status                         # inspect GC thresholds & counts
>>> gc-stats                          # detailed per-generation GC statistics
>>> gc-objects                        # top tracked object types (C-accelerated)
>>> gc-garbage                        # list uncollectable reference cycles
>>> gc-monitor                        # monitor live GC collection activity
>>> shutdown                          # gracefully stop the monitor server
```

---

## Interactive HTML Flame Graph

Every TeleX profile outputs a **single self-contained `.html` file** — share it over Slack, attach it to a PR, or open it offline in any browser:

- **Executive Summary Strip**: Total samples & estimated duration, code-layer breakdown bar (`User Code` / `Stdlib` / `3rd Party` / `Frozen` / `TeleX`), max depth, **Top Self-Time Hotspot**, and **Heaviest Call Path** (click to jump).
- **4 Synchronized Views**:
  1. **Flame Graph**: HiDPI Canvas renderer with smooth 180ms zoom transitions, interactive minimap, clickable breadcrumbs, thread/process filter, `Classic` (right-aligned) / `Left-Heavy` / `Original` layouts, `Flame` / `Icicle` flip, and 4 color schemes (`Semantic`, `Classic Flame`, `Self-Time Heat`, `By File`).
  2. **Hotspots**: Flat profile ranked by Self or Total time with category filters and inline heat bars.
  3. **Sandwich**: Upstream **Callers** and downstream **Callees** for any function, with accurate recursion deduplication.
  4. **Call Tree**: Expandable top-down tree with one-click **Expand Hot Path** to drill straight to the bottleneck leaf.
- **Built-in Export & Themes**: Crisp **PNG** snapshot export, `.folded` download, and instant **Light / Dark** toggle.

### Keyboard Shortcuts

| Shortcut | Action |
| --- | --- |
| `1` `2` `3` `4` | Switch view (`Flame Graph` / `Hotspots` / `Sandwich` / `Call Tree`) |
| `/` or `⌘/Ctrl+F` | Focus live search (supports regex `.*`, case toggle `Aa`, and exact match %) |
| `i` | Flip Flame / Icicle orientation |
| `t` | Toggle Light / Dark theme |
| `r` or `Esc` | Reset zoom / close Frame Inspector drawer |
| `Right-Click` | Open **Frame Inspector** (full call path, callers, callees, copy symbol) |
| `?` | Show shortcut cheatsheet |

---

## PyTorch & Chrome Trace (`tracec`)

Enable PyTorch profiler middleware alongside TeleX sampling:

```bash
telex --torch-profile --torch-activities cpu --torch-activities cuda \
      --torch-export-chrome-trace train.py
```

Convert any Chrome Trace Event JSON (e.g. from `torch.profiler`, Chrome DevTools, or Perfetto) into folded stacks and an interactive TeleX HTML flame graph using **`tracec`**:

```bash
tracec trace.json -o trace.folded --html trace.html --title "Training Step"
```

---

## Configuration & Sampling Interval

Generate a persistent default config at `~/.telex/.telexrc`:

```bash
telex --create-config
```

Command-line flags always take precedence over `~/.telex/.telexrc`.

### Recommended Sampling Intervals

| Workload Duration | Recommended `--interval` (μs) |
| --- | --- |
| `< 100 ms` | `10` – `500` |
| Seconds | `1000` – `4000` |
| Minutes | `8000` – `10000` (default: `8000`) |
| Hours | `10000+` |

---

## CLI Reference

<details>
<summary><strong>Click to expand full <code>telex</code> CLI options</strong></summary>

| Flag | Default | Description |
| --- | --- | --- |
| `-o, --output FILE` | `result.html` | Output path for the interactive HTML flame graph. |
| `-i, --interval US` | `8000` | Sampling interval in microseconds (min `5`). |
| `--time {cpu,wall}` | `cpu` | Timer source: `cpu` (`SIGPROF`) or `wall` (`SIGALRM`). |
| `--focus-mode` | `False` | Focus on user code by excluding stdlib & third-party packages. |
| `--regex-patterns PAT` | `None` | Filter frames by regex (repeatable). |
| `--ignore-frozen` | `False` | Exclude frozen modules (e.g. `importlib._bootstrap`). |
| `--include-telex` | `False` | Include TeleX's own frames in stack traces. |
| `--full-path` | `False` | Keep absolute file paths instead of stripping prefixes. |
| `--tree-mode` | `False` | Record call-site line numbers instead of function definition lines. |
| `--inverted` | `False` | Open report in Icicle (top-down) orientation by default. |
| `--merge / --no-merge` | `True` | Merge child process profiles (or emit `pid-ppid.html` per process). |
| `--timeout SEC` | `10` | Seconds to wait for child processes before merging. |
| `--folded-save` | `False` | Also save raw folded stack traces. |
| `--folded-file FILE` | `result.folded` | Output path for folded stacks when `--folded-save` is enabled. |
| `-p, --parse` | `False` | Render HTML flame graph from one or more `.folded` input files. |
| `-c, --cmd CODE` | `None` | Profile a Python command string. |
| `-m, --module MOD` | `None` | Profile a library module as a script. |
| `--torch-profile` | `False` | Enable PyTorch profiler integration (`--torch-*` options available). |
| `--create-config` | `False` | Create example `~/.telex/.telexrc` and exit. |
| `--debug` | `False` | Print sampler diagnostics and overhead metrics. |

</details>

---

## Development

```bash
git clone https://github.com/Chang-LeHung/telex.git
cd telex
uv sync --all-extras
make test      # build C++ tests & run Python unittest suite
make lint      # ruff check & ruff format --check
make coverage  # full coverage report
```

## License

Licensed under the [Apache License 2.0](https://github.com/Chang-LeHung/telex/blob/master/LICENSE).
