"""
Python FlameGraph Generator
============================

Generates a modern, self-contained interactive HTML flame graph report
from folded stack trace data.

Input format:
  Each line should contain a semicolon-separated stack trace followed by a space and a count:
    func_a;func_b;func_c 100
    func_a;func_d 50
"""  # noqa: E501

from __future__ import annotations

import datetime
import functools
import html
import json
import os
import re
import sys
from collections import defaultdict
from typing import Any

# Pattern matching standard TeleX frames: "<file>:<func>:<lineno>"
# Uses greedy match on file so Windows drive letters (e.g. C:\a\b.py:fn:12) work cleanly.
_FRAME_WITH_LINE_RE = re.compile(r"^(.*):([^:]+):(\d+)$")
_THREAD_NAME_RE = re.compile(
    r"^(?:MainThread|Dummy-\d+|Thread-\d+|Thread\([^)]+\)|ThreadPoolExecutor.*|.*Thread)$"
)
_TEMPLATE_PLACEHOLDER_RE = re.compile(r"__TELEX_(?:ORIENTATION|TITLE|DATA_JSON)__")
_STDLIB_PY_RE = re.compile(r"(?:^|/)python3\.\d+/")
_TELEX_PKG_DIR = os.path.dirname(os.path.abspath(__file__)).replace("\\", "/").lower()


@functools.lru_cache(maxsize=1)
def _load_html_template() -> str:
    """Load and cache the self-contained HTML report template from disk."""
    base = os.path.dirname(os.path.abspath(__file__))
    template_path = os.path.join(base, "flamegraph_template.html")
    with open(template_path, encoding="utf-8") as f:
        return f.read()


def _short_location(file_path: str, line: int | None) -> str:
    """Build a compact human-readable file:line label."""
    if not file_path:
        return ""
    norm = file_path.replace("\\", "/")
    parts = [p for p in norm.split("/") if p]
    if len(parts) >= 2:
        short = f"{parts[-2]}/{parts[-1]}"
    elif parts:
        short = parts[-1]
    else:
        short = file_path
    return f"{short}:{line}" if line is not None else short


class FlameGraph:
    """Builds a structured call tree and renders an interactive HTML flame graph."""

    SCHEMA_VERSION = 2

    class Node:
        __slots__ = (
            "children",
            "depth",
            "name",
            "parent",
            "self_samples",
            "total",
        )

        def __init__(self, name: str):
            """Initialize a flame graph node with the given name."""
            self.name = name
            self.total = 0
            self.self_samples = 0
            self.children: dict[str, FlameGraph.Node] = {}
            self.depth = 0
            self.parent: FlameGraph.Node | None = None

        def __str__(self) -> str:
            return f"{self.name} ({self.total})"

        def __repr__(self) -> str:
            return f"{self.name} ({self.total})"

    def __init__(
        self,
        lines: list[str],
        height: int = 20,
        width: int = 1200,
        minwidth: float = 0.1,
        title: str = "TeleX Flame Graph",
        countname: str = "samples",
        command: str = "",
        package_path: str = "",
        work_dir: str = "",
        inverted: bool = False,
        interval: int | None = None,
        time_mode: str | None = None,
    ) -> None:
        """Initialize a FlameGraph instance with given parameters.

        Args:
            lines: List of folded stack trace lines to process.
            height: Target row height in pixels for flame graph frames (default: 20).
            width: Nominal viewport width hint in pixels (default: 1200).
            minwidth: Minimum width threshold in pixels (default: 0.1).
            title: Report title (default: "TeleX Flame Graph").
            countname: Unit label for counts/samples (default: "samples").
            command: Command that generated the profile data.
            package_path: Path to the Python environment / site-packages parent.
            work_dir: Working directory for the profiled run.
            inverted: When True, render with root frame at the top (icicle layout).
            interval: Optional sampling interval in microseconds.
            time_mode: Optional timer mode ("cpu" or "wall").
        """
        self.lines = lines
        self.height = height
        self.width = width
        self.minwidth = minwidth
        self.countname = countname
        self.title = title
        self.command = command
        self.work_dir = work_dir
        self.package_path = package_path
        self.inverted = inverted
        self.interval = interval
        self.time_mode = time_mode

        self.stacks: dict[str, int] = defaultdict(int)
        self.total_samples = 0
        self.max_depth = 0
        self._html_generated = False
        self._cached_html = ""
        self._file_cat_cache: dict[str, str] = {}

    def _parse_input(self) -> None:
        """Parse folded stack lines and aggregate stack counts.

        Resets previously parsed state so repeated calls are idempotent.

        Example input line:
            func_a;func_b;func_c 100
        """
        self.stacks = defaultdict(int)
        self.total_samples = 0
        self.max_depth = 0
        self._html_generated = False
        self._cached_html = ""

        for line in self.lines:
            line = line.strip()
            if not line:  # pragma: no cover
                continue

            parts: list[str] = line.rsplit(" ", 1)
            if len(parts) != 2:  # pragma: no cover
                print(f"Invalid line(ignored): {line}", file=sys.stderr)
                continue

            stack, count_str = parts[0].strip(), parts[1].strip()
            if not stack:
                print(f"Invalid line(ignored): {line}", file=sys.stderr)
                continue

            try:
                count = int(count_str)
            except ValueError:  # pragma: no cover
                print(f"Invalid line(ignored): {line}", file=sys.stderr)
                continue

            if count <= 0:
                print(f"Invalid line(ignored): {line}", file=sys.stderr)
                continue

            frames = stack.split(";")

            self.stacks[stack] += count
            self.total_samples += count
            self.max_depth = max(self.max_depth, len(frames))

    def parse_input(self) -> None:
        """Public interface for parsing input."""
        self._parse_input()

    @property
    def sample_count(self) -> int:
        return self.total_samples

    def _build_call_tree(self) -> FlameGraph.Node:
        """Build a hierarchical call tree with inclusive and exclusive (self) counts."""
        root = self.Node("root")

        for stack, count in self.stacks.items():
            frames = stack.split(";")
            node = root
            node.total += count

            for depth, frame in enumerate(frames, start=1):
                if frame not in node.children:
                    child = self.Node(frame)
                    child.depth = depth
                    child.parent = node
                    node.children[frame] = child

                node = node.children[frame]
                node.total += count

            node.self_samples += count

        return root

    def _classify_file(self, file_path: str) -> str:
        """Classify a source file path into a semantic layer."""
        cached = self._file_cat_cache.get(file_path)
        if cached is not None:
            return cached

        norm = file_path.replace("\\", "/")
        lower = norm.lower()

        if "<frozen" in lower or "importlib._bootstrap" in lower:
            cat = "frozen"
        elif norm in ("<string>", "<telex-cell>", "<stdin>", "<module>"):
            cat = "user"
        elif norm.startswith("<") and norm.endswith(">"):
            cat = "runtime"
        elif (
            lower.startswith(_TELEX_PKG_DIR + "/")
            or "/site-packages/telex/" in lower
            or "/dist-packages/telex/" in lower
            or lower.startswith("telex/")
            or lower.startswith("src/telex/")
            or "/src/telex/" in lower
        ):
            cat = "telex"
        elif "site-packages" in lower or "dist-packages" in lower:
            cat = "third_party"
        elif (
            "/lib/python" in lower
            or "/lib64/python" in lower
            or "cpython-" in lower
            or _STDLIB_PY_RE.search(lower) is not None
        ):
            cat = "stdlib"
        else:
            # Disambiguate stripped relative paths (process_stack_trace strips prefixes)
            cat = "user"
            if not os.path.isabs(file_path):
                in_work = bool(
                    self.work_dir and os.path.exists(os.path.join(self.work_dir, norm))
                )
                if not in_work and self.package_path:
                    site_cand = os.path.join(self.package_path, "site-packages", norm)
                    pkg_cand = os.path.join(self.package_path, norm)
                    if os.path.exists(site_cand):
                        cat = "third_party"
                    elif os.path.exists(pkg_cand):
                        cat = "stdlib"

        self._file_cat_cache[file_path] = cat
        return cat

    def _parse_frame(self, raw: str, depth: int) -> dict[str, Any]:
        """Parse a raw frame string into structured metadata for rich visualization."""
        if depth == 0 and raw == "root":
            return {
                "raw": "root",
                "func": "All",
                "file": "",
                "line": None,
                "loc": "",
                "short_loc": "",
                "cat": "runtime",
            }

        if raw.startswith("Process(") and raw.endswith(")"):
            return {
                "raw": raw,
                "func": raw,
                "file": "",
                "line": None,
                "loc": "",
                "short_loc": "",
                "cat": "process",
            }

        match = _FRAME_WITH_LINE_RE.match(raw)
        if match:
            file_part = match.group(1)
            func_part = match.group(2)
            # Guard against C++ scoped names like `aten::mm:123` or `cat::op:5`
            if file_part and not file_part.endswith(":") and "::" not in file_part:
                line_num = int(match.group(3))
                loc = f"{file_part}:{line_num}"
                return {
                    "raw": raw,
                    "func": func_part,
                    "file": file_part,
                    "line": line_num,
                    "loc": loc,
                    "short_loc": _short_location(file_part, line_num),
                    "cat": self._classify_file(file_part),
                }

        # Check for thread frames (commonly top-level or Chrome trace Thread(tid))
        if _THREAD_NAME_RE.match(raw) or (
            depth == 1 and ":" not in raw and "/" not in raw and "\\" not in raw
        ):
            return {
                "raw": raw,
                "func": raw,
                "file": "",
                "line": None,
                "loc": "",
                "short_loc": "",
                "cat": "thread",
            }

        # Generic fallback (e.g. Chrome trace C++ ops like `aten::mm` or `func (file)`)
        cat = "frozen" if "<frozen" in raw else "user"
        return {
            "raw": raw,
            "func": raw,
            "file": "",
            "line": None,
            "loc": "",
            "short_loc": "",
            "cat": cat,
        }

    def to_dict(self) -> dict[str, Any]:
        """Serialize the parsed flame graph into the compact v2 JSON data format."""
        root = self._build_call_tree()

        frames: list[dict[str, Any]] = []
        frame_index: dict[tuple[str, int], int] = {}

        def intern_frame(raw: str, depth: int) -> int:
            # Depth bucket distinguishes root (0), top-level (1), and deeper (2)
            depth_bucket = 0 if depth == 0 else (1 if depth == 1 else 2)
            key = (raw, depth_bucket)
            idx = frame_index.get(key)
            if idx is None:
                idx = len(frames)
                frame_index[key] = idx
                frames.append(self._parse_frame(raw, depth))
            return idx

        # Iterative tree serialization to avoid RecursionError on deep stacks
        encoded_tree: list[Any] | None = None
        if root.total > 0:
            root_fid = intern_frame(root.name, root.depth)
            encoded_tree = [root_fid, root.total, root.self_samples]
            stack: list[tuple[FlameGraph.Node, list[Any]]] = [(root, encoded_tree)]
            while stack:
                curr_node, curr_encoded = stack.pop()
                if not curr_node.children:
                    continue
                encoded_children: list[Any] = []
                child_pairs: list[tuple[FlameGraph.Node, list[Any]]] = []
                for ch in curr_node.children.values():
                    ch_fid = intern_frame(ch.name, ch.depth)
                    ch_encoded: list[Any] = [ch_fid, ch.total, ch.self_samples]
                    encoded_children.append(ch_encoded)
                    if ch.children:
                        child_pairs.append((ch, ch_encoded))
                curr_encoded.append(encoded_children)
                # Push in reverse order to preserve left-to-right frame interning order
                for pair in reversed(child_pairs):
                    stack.append(pair)

        try:
            from ._telexsys import __version__ as telex_version
        except Exception:  # pragma: no cover
            telex_version = ""

        meta = {
            "title": self.title,
            "countname": self.countname,
            "command": self.command,
            "package_path": self.package_path,
            "work_dir": self.work_dir,
            "inverted": self.inverted,
            "width": self.width,
            "height": self.height,
            "minwidth": self.minwidth,
            "total_samples": self.total_samples,
            "max_depth": self.max_depth,
            "unique_stacks": len(self.stacks),
            "unique_frames": max(0, len(frames) - (1 if encoded_tree else 0)),
            "interval_us": self.interval,
            "time_mode": self.time_mode,
            "telex_version": telex_version,
            "generated_at": datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S"),
        }

        return {
            "version": self.SCHEMA_VERSION,
            "meta": meta,
            "frames": frames,
            "tree": encoded_tree,
        }

    def _get_template(self) -> str:
        """Return the cached self-contained HTML report template."""
        return _load_html_template()

    def generate_html(self) -> str:
        """Generate a self-contained interactive HTML flame graph report."""
        if self._html_generated:
            return self._cached_html

        payload = self.to_dict()
        raw_json = json.dumps(payload, ensure_ascii=False, separators=(",", ":"))
        # Escape HTML-significant chars and JS line separators for safe <script> embedding
        json_data = (
            raw_json.replace("&", "\\u0026")
            .replace("<", "\\u003c")
            .replace(">", "\\u003e")
            .replace("\u2028", "\\u2028")
            .replace("\u2029", "\\u2029")
        )

        orientation = "inverted" if self.inverted else "standard"
        replacements = {
            "__TELEX_ORIENTATION__": orientation,
            "__TELEX_TITLE__": html.escape(self.title),
            "__TELEX_DATA_JSON__": json_data,
        }
        template = self._get_template()
        rendered = _TEMPLATE_PLACEHOLDER_RE.sub(
            lambda m: replacements[m.group(0)], template
        )

        self._cached_html = rendered
        self._html_generated = True
        return self._cached_html


def _strip_dir_prefix(item: str, prefix: str) -> str:
    """Strip a directory prefix only on a path separator boundary."""
    if not prefix:
        return item
    clean_prefix = prefix.rstrip("/\\")
    if not clean_prefix:
        return item
    if item.startswith(clean_prefix + "/"):
        return item[len(clean_prefix) + 1 :]
    if item.startswith(clean_prefix + "\\"):
        return item[len(clean_prefix) + 1 :]
    return item


def process_stack_trace(lines: list[str], site_path: str, work_dir: str) -> list[str]:
    res: list[str] = []
    base_dir = os.path.dirname(site_path.rstrip("/\\")) if site_path else ""
    for line in lines:
        line = line.strip()
        if not line:  # pragma: no cover
            continue
        t = []
        for item in line.split(";"):
            item = _strip_dir_prefix(item, site_path)
            item = _strip_dir_prefix(item, work_dir)
            item = _strip_dir_prefix(item, base_dir)
            item = item.lstrip("/\\")
            t.append(item)
        res.append(";".join(t))
    return res
