# Changelog

All notable changes to TeleX will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [0.1.0] - 2026-12-27

### Added
- **C/C++ sampling profiler engine (`_telexsys`, `_gc_stats`)**:
  - Asynchronous CPU (`SIGPROF`) and Wall-clock (`SIGALRM`) sampling across threads and processes (`fork`, `spawn`, `forkserver`).
  - Automatic multi-process stack merging (`--merge` / `--no-merge`).
  - User-code `--focus-mode`, `--regex-patterns` filtering, `--tree-mode`, and `--ignore-frozen`.
- **Self-contained interactive HTML flame graph generator**:
  - Compact v2 deduplicated JSON payload embedded in a zero-dependency HTML report.
  - Four synchronized views: Flame Graph (HiDPI Canvas + smooth zoom + minimap + breadcrumbs), Hotspots, Sandwich (Callers/Callees with recursion deduplication), and Call Tree.
  - Classic (right-aligned), Left-Heavy, and Original layouts; Flame / Icicle toggle; Semantic, Classic Flame, Self-Time Heat, and By-File color schemes; Light & Dark themes; PNG and `.folded` export.
- **Python API & ecosystem integrations**:
  - `@profile` decorator and `Profiler` state-machine context manager (`start` / `pause` / `resume` / `stop`).
  - Jupyter / IPython `%%telex` cell magic (`telex.jupyter`).
  - Live HTTP `TeleXMonitor`, `GCAnalyzer`, and interactive `TeleXShell`.
  - PyTorch profiler middleware (`--torch-profile`) and `tracec` Chrome Trace to folded/HTML converter.
  - Persistent `~/.telex/.telexrc` configuration support (`--create-config`).
