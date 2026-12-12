#!/usr/bin/env python
# vi:ts=4:et

import os
import re
import shutil
import subprocess
import sys
import tempfile
from glob import glob
from setuptools import Command, Extension, setup


def _get_version():
    with open("pyproject.toml", "r") as f:
        for line in f:
            m = re.match(r'^version\s*=\s*"([^"]+)"', line)
            if m:
                return m.group(1)
    return "unknown"


_package_version = _get_version()


class TestCommand(Command):
    user_options = []

    def initialize_options(self):
        pass

    def finalize_options(self):
        pass

    def run(self):
        raise SystemExit(
            subprocess.call([sys.executable,
                             "-m",
                             "pytest"]))


def has_system_lzo2():
    """Return True if liblzo2 can be compiled and linked against."""
    if sys.platform == "win32":
        return False
    test_c = """
    #include <lzo/lzo1x.h>
    int main(void) { return lzo_init() == LZO_E_OK ? 0 : 1; }
    """
    tmpdir = tempfile.mkdtemp()
    try:
        src = os.path.join(tmpdir, "test.c")
        out = os.path.join(tmpdir, "test")
        with open(src, "w") as f:
            f.write(test_c)
        cc = os.environ.get("CC", "cc")
        result = subprocess.run(
            [cc, "-o", out, src, "-llzo2"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        return result.returncode == 0
    finally:
        shutil.rmtree(tmpdir)


def use_system_lzo():
    """Decide between the installed liblzo2 and the bundled LZO sources.

    Set PYTHON_LZO_SYSTEM_LZO=1 to force linking against an installed liblzo2,
    or PYTHON_LZO_SYSTEM_LZO=0 to force building the bundled copy. When the
    variable is unset the choice is auto-detected (Windows always uses the
    bundled copy, since there is no system LZO to link against).
    """
    override = os.environ.get("PYTHON_LZO_SYSTEM_LZO", "").strip().lower()
    if override:
        return override in ("1", "true", "yes", "on")
    return has_system_lzo2()


lzo_dir = os.environ.get("LZO_DIR", "lzo-2.10")  # Relative path.

_use_system_lzo = use_system_lzo()

src_list = ["lzomodule.c"]
if not _use_system_lzo:
    src_list += glob(os.path.join(lzo_dir, "src/*.c"))

setup(
    cmdclass={
        "test": TestCommand
    },
    ext_modules=[
        Extension(
            name="lzo",
            sources=src_list,
            include_dirs=[os.path.join(lzo_dir, "include")],
            libraries=['lzo2'] if _use_system_lzo else [],
            library_dirs=[os.path.join(lzo_dir, "lib")],
            define_macros=[("MODULE_VERSION", '"%s"' % _package_version)],
            #extra_link_args=["-flat_namespace"] if sys.platform == "darwin" else [],
            # The source defines Py_LIMITED_API (see lzomodule.c); this only
            # makes setuptools name the built extension lzo.abi3.so.
            py_limited_api=True,
        )
    ],
    # Required as well: py_limited_api on the Extension alone still produces a
    # cp3XX-cp3XX wheel.  This cp38, Py_LIMITED_API in lzomodule.c and
    # requires-python in pyproject.toml must all name the same version;
    # tools/check_abi_floor.py verifies that in CI.
    options={"bdist_wheel": {"py_limited_api": "cp38"}},
)
