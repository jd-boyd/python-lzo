#!/usr/bin/env python3
"""Check that the three places pinning our stable-ABI floor agree.

One abi3 wheel is only tagged correctly when all three of these say the
same Python version:

    pyproject.toml   requires-python                     who may install us
    lzomodule.c      #define Py_LIMITED_API 0x03MM0000    what we compile against
    setup.py         bdist_wheel py_limited_api "cp3M"    the tag installers match

Drift here is silent and only shows up at install time: a tag below the
Limited API level claims support the build does not have, and a tag or
requires-python above it drops versions the others still promise.

Exit status is 0 when they agree, 1 (with a report) when they do not.
Runs on Python 3.8 and newer, standard library only.
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def read(name):
    path = ROOT / name
    try:
        return path.read_text(encoding="utf-8")
    except OSError as exc:
        sys.exit("{}: {}".format(path, exc.strerror))


def requires_python_floor():
    """Return the floor from the ">=X.Y" clause of requires-python."""
    match = re.search(
        r"^\s*requires-python\s*=\s*[\"']([^\"']+)[\"']",
        read("pyproject.toml"),
        re.MULTILINE,
    )
    if not match:
        sys.exit("pyproject.toml: no requires-python entry found")
    spec = match.group(1)
    match = re.search(r">=\s*(\d+)\.(\d+)", spec)
    if not match:
        sys.exit(
            'pyproject.toml: requires-python = "{}" has no ">=X.Y" floor '
            "to compare against".format(spec)
        )
    return int(match.group(1)), int(match.group(2)), spec


def limited_api_floor():
    """Return the version encoded in Py_LIMITED_API, as 0x03MM0000."""
    match = re.search(
        r"^\s*#\s*define\s+Py_LIMITED_API\s+(\S+)",
        read("lzomodule.c"),
        re.MULTILINE,
    )
    if not match:
        sys.exit('lzomodule.c: no "#define Py_LIMITED_API ..." found')
    raw = match.group(1)
    try:
        value = int(raw, 0)
    except ValueError:
        sys.exit(
            "lzomodule.c: Py_LIMITED_API {} is not an integer; "
            "write it as 0x03MM0000".format(raw)
        )
    major, minor = (value >> 24) & 0xFF, (value >> 16) & 0xFF
    if major != 3 or minor == 0:
        sys.exit(
            "lzomodule.c: Py_LIMITED_API {} does not look like 0x03MM0000 "
            "(got {}.{})".format(raw, major, minor)
        )
    return major, minor, raw


def wheel_tag_floor():
    """Return the version encoded in the bdist_wheel py_limited_api tag."""
    match = re.search(r"py_limited_api\s*[\"']?\s*:\s*[\"']?cp(\d+)", read("setup.py"))
    if not match:
        sys.exit(
            'setup.py: no bdist_wheel py_limited_api "cpXX" tag found; without '
            "it the wheel is tagged cp3XX-cp3XX and abi3 is not in use"
        )
    digits = match.group(1)
    major, minor = int(digits[0]), int(digits[1:])
    if major != 3:
        sys.exit("setup.py: py_limited_api cp{} is not a CPython 3 tag".format(digits))
    return major, minor, "cp" + digits


def main():
    places = [
        ("pyproject.toml requires-python",) + requires_python_floor(),
        ("lzomodule.c    Py_LIMITED_API",) + limited_api_floor(),
        ("setup.py       py_limited_api",) + wheel_tag_floor(),
    ]

    width = max(len(label) for label, _, _, _ in places)
    for label, major, minor, raw in places:
        print("{:<{w}}  = {:<12} -> Python {}.{}".format(label, raw, major, minor, w=width))

    floors = {(major, minor) for _, major, minor, _ in places}
    if len(floors) == 1:
        print("\nOK: all three agree on Python {}.{}".format(*floors.pop()))
        return 0

    print("\nFAIL: these must be changed together:")
    for label, major, minor, _ in places:
        print("  {:<{w}}  Python {}.{}".format(label, major, minor, w=width))
    print(
        "\nSet lzomodule.c's Py_LIMITED_API to 0x03MM0000 and setup.py's\n"
        'py_limited_api to "cp3M" for the same MM as requires-python.'
    )
    return 1


if __name__ == "__main__":
    sys.exit(main())
