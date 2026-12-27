import os
import platform
import shlex
import subprocess
import sys

from setuptools import Extension, find_packages, setup  # type: ignore
from setuptools.command.build_ext import build_ext  # type: ignore

# Detect platform
IS_WINDOWS = sys.platform == "win32" or platform.system() == "Windows"
IS_MACOS = sys.platform == "darwin"
IS_LINUX = sys.platform.startswith("linux")


def prepare_flags():
    """Prepare compiler flags based on platform."""
    if IS_WINDOWS:
        # MSVC flags
        flags = shlex.split(os.environ.get("TELEX_FLAGS", ""))
        default_flags = ["/W4", "/EHsc", "/O2"]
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


flags = prepare_flags()


class Builder(build_ext):
    def run(self):
        os.makedirs(self.build_temp, exist_ok=True)
        if IS_WINDOWS:
            # On Windows, compile tree.cc first as a separate step via MSVC
            from distutils.ccompiler import new_compiler
            from distutils.sysconfig import customize_compiler

            compiler = new_compiler(compiler=None)
            customize_compiler(compiler)

            if hasattr(compiler, "compiler_type") and compiler.compiler_type == "msvc":
                extra_args = ["/std:c++14", "/EHsc"] + [
                    f for f in flags if f not in ["/EHsc", "/std:c++14"]
                ]
            else:
                extra_args = flags

            objects = compiler.compile(
                ["src/telex/telexsys/tree.cc"],
                output_dir=self.build_temp,
                extra_postargs=extra_args,
            )
            self.tree_objects = objects
        else:
            cxx = shlex.split(os.environ.get("CXX", "g++"))
            cxxflags = shlex.split(os.environ.get("CXXFLAGS", ""))
            archflags = shlex.split(os.environ.get("ARCHFLAGS", ""))
            tree_obj = os.path.join(self.build_temp, "tree.o")
            cmd = [
                *cxx,
                "-c",
                "-std=c++11",
                "-fPIC",
                "src/telex/telexsys/tree.cc",
                "-pthread",
                "-o",
                tree_obj,
                *flags,
                *cxxflags,
                *archflags,
            ]
            subprocess.check_call(cmd)
            self.tree_objects = [tree_obj]
        super().run()

    def build_extensions(self):
        # Add tree object files to the telexsys extension
        if hasattr(self, "tree_objects"):
            for ext in self.extensions:
                if ext.name == "telex._telexsys":
                    if IS_WINDOWS:
                        if not hasattr(ext, "extra_objects"):
                            ext.extra_objects = []
                        ext.extra_objects.extend(self.tree_objects)
                    else:
                        ext.extra_link_args.extend(self.tree_objects)
        super().build_extensions()


ext_modules = [
    Extension(
        name="telex._telexsys",
        sources=[
            "src/telex/telexsys/telexsys.c",
            "src/telex/telexsys/inject.c",
        ],
        include_dirs=["src/telex/telexsys"],
        extra_compile_args=flags,
        language="c++",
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
