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

# PyPy has no stable ABI: the filename it loads extensions from is tied to the
# exact PyPy version (lzo.pypy311-pp80-win_amd64.pyd), so a Limited-API build
# cannot be imported there.  Worse, setuptools only recognises a non-CPython
# interpreter by EXT_SUFFIX not starting with ".cpython-", except on Windows
# where any "*.pyd" suffix is taken as abi3-capable and the module is renamed
# to lzo.pyd -- which PyPy never looks for, so `import lzo` fails with a bare
# ModuleNotFoundError (this is what broke windows-latest @ pypy-3.11).  Build
# against the Limited API on CPython only; PyPy gets a normal version-specific
# extension and a pypy-tagged wheel.
_limited_api = sys.implementation.name == "cpython"

_define_macros = [("MODULE_VERSION", '"%s"' % _package_version)]
if not _limited_api:
    # Tells lzomodule.c not to define Py_LIMITED_API.
    _define_macros.append(("PYTHON_LZO_NO_LIMITED_API", "1"))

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
            define_macros=_define_macros,
            #extra_link_args=["-flat_namespace"] if sys.platform == "darwin" else [],
            # On CPython the source defines Py_LIMITED_API (see lzomodule.c);
            # this only makes setuptools name the extension lzo.abi3.so.  It is
            # off on PyPy, which has no stable ABI (see _limited_api above).
            py_limited_api=_limited_api,
        )
    ],
    # Required as well: py_limited_api on the Extension alone still produces a
    # cp3XX-cp3XX wheel.  This cp38, Py_LIMITED_API in lzomodule.c and
    # requires-python in pyproject.toml must all name the same version;
    # tools/check_abi_floor.py verifies that in CI.  bdist_wheel ignores this
    # tag on anything that is not cp3XX, so PyPy wheels stay pypy-tagged.
    options={"bdist_wheel": {"py_limited_api": "cp38"}},
)
