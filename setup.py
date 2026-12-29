import os
import platform
import shlex
import sys
import tempfile

from setuptools import Extension, find_packages, setup  # type: ignore
from setuptools.command.build_ext import build_ext  # type: ignore

# Detect platform
IS_WINDOWS = sys.platform == "win32" or platform.system() == "Windows"
IS_MACOS = sys.platform == "darwin"
IS_LINUX = sys.platform.startswith("linux")


def prepare_flags():
    """Prepare compiler flags based on platform."""
    if IS_WINDOWS:
        # MSVC flags (both extensions are pure C)
        flags = shlex.split(os.environ.get("TELEX_FLAGS", ""))
        default_flags = ["/W4", "/O2"]
        for flag in default_flags:
            if flag not in flags:
                flags.append(flag)
        return [f for f in flags if f]
    else:
        # GCC/Clang flags for Unix-like systems
        flags = shlex.split(os.environ.get("TELEX_FLAGS", ""))
        if "-g" not in flags and not any(f.startswith("-O") for f in flags):
            flags.append("-O2")

        # Only enforce -Werror when explicitly requested (e.g. TELEX_WERROR=1 in CI)
        if os.environ.get("TELEX_WERROR") == "1" and "-Werror" not in flags:
            flags.append("-Werror")

        if "-Wextra" not in flags:
            flags.append("-Wextra")

        if "-Wall" not in flags:
            flags.append("-Wall")
        return [f for f in flags if f]


def probe_internal_frames(compiler, include_dirs) -> bool:
    """Probe whether CPython 3.11-3.13 internal frame headers compile cleanly.

    Returns False (safe automatic fallback to public C-API) if:
    - TELEX_NO_INTERNAL_FRAMES=1 is set in the environment
    - Python version is outside 3.11..3.13 or not CPython
    - Free-threaded build (Py_GIL_DISABLED) is active
    - Internal headers are omitted by the Python distribution
    """
    if os.environ.get("TELEX_NO_INTERNAL_FRAMES") == "1":
        return False
    if platform.python_implementation() != "CPython":
        return False
    if not ((3, 11) <= sys.version_info[:2] <= (3, 13)):
        return False
    if hasattr(sys, "_is_gil_enabled") and not sys._is_gil_enabled():
        return False

    probe_src = """
#define Py_BUILD_CORE_MODULE
#include <Python.h>
#include <internal/pycore_frame.h>
#include <internal/pycore_interp.h>
#include <internal/pycore_pystate.h>
int telex_probe(PyThreadState* ts, PyFrameObject* fo) {
    _PyInterpreterFrame* mf = fo ? fo->f_frame : NULL;
    (void)mf;
#if PY_VERSION_HEX >= 0x030D0000
    _PyInterpreterFrame* f = ts->current_frame;
    if (!f || f->owner == FRAME_OWNED_BY_CSTACK || f->f_executable == NULL ||
        !PyCode_Check(f->f_executable) || _PyFrame_IsIncomplete(f)) return 0;
    return (f->instr_ptr - _PyCode_CODE((PyCodeObject*)f->f_executable)) >= 0;
#elif PY_VERSION_HEX >= 0x030C0000
    _PyInterpreterFrame* f = ts->cframe ? ts->cframe->current_frame : NULL;
    if (!f || f->owner == FRAME_OWNED_BY_CSTACK || f->f_code == NULL ||
        _PyFrame_IsIncomplete(f)) return 0;
    return (f->prev_instr - _PyCode_CODE(f->f_code)) >= 0;
#else
    _PyInterpreterFrame* f = ts->cframe ? ts->cframe->current_frame : NULL;
    if (!f || f->f_code == NULL || _PyFrame_IsIncomplete(f)) return 0;
    return (f->prev_instr - _PyCode_CODE(f->f_code)) >= 0;
#endif
}
"""
    with tempfile.TemporaryDirectory() as tmpdir:
        src_path = os.path.join(tmpdir, "probe_frames.c")
        with open(src_path, "w", encoding="utf-8") as fp:
            fp.write(probe_src)
        try:
            compiler.compile(
                [src_path],
                output_dir=tmpdir,
                include_dirs=include_dirs,
            )
            return True
        except Exception:
            return False


flags = prepare_flags()


class Builder(build_ext):
    def build_extensions(self):
        use_internal = probe_internal_frames(self.compiler, self.include_dirs)
        macro_val = "1" if use_internal else "0"
        for ext in self.extensions:
            if ext.name == "telex._telexsys":
                ext.define_macros = [
                    *(ext.define_macros or []),
                    ("TELEX_USE_INTERNAL_FRAMES", macro_val),
                ]
        super().build_extensions()


ext_modules = [
    Extension(
        name="telex._telexsys",
        sources=[
            "src/telex/telexsys/telexsys.c",
            "src/telex/telexsys/fast_tree.c",
            "src/telex/telexsys/inject.c",
        ],
        include_dirs=["src/telex/telexsys"],
        extra_compile_args=flags,
        language="c",
    ),
    Extension(
        name="telex._gc_stats",
        sources=["src/telex/telexsys/gc_stats.c"],
        include_dirs=["src/telex/telexsys"],
        extra_compile_args=flags,
        language="c",
    ),
]

setup(
    packages=find_packages(where="src"),
    package_dir={"": "src"},
    include_package_data=False,
    package_data={
        "telex": [
            "flamegraph_template.html",
            "*.pyi",
            "py.typed",
        ],
    },
    ext_modules=ext_modules,
    cmdclass={"build_ext": Builder},
)
