#! /usr/bin/env python
##
## vi:ts=4:et
##
##---------------------------------------------------------------------------##
##
## This file is part of the LZO real-time data compression library.
##
## Copyright (C) 1998-2002 Markus Franz Xaver Johannes Oberhumer
## All Rights Reserved.
##
## The LZO library is free software; you can redistribute it and/or
## modify it under the terms of the GNU General Public License as
## published by the Free Software Foundation; either version 2 of
## the License, or (at your option) any later version.
##
## The LZO library is distributed in the hope that it will be useful,
## but WITHOUT ANY WARRANTY; without even the implied warranty of
## MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
## GNU General Public License for more details.
##
## You should have received a copy of the GNU General Public License
## along with the LZO library; see the file COPYING.
## If not, write to the Free Software Foundation, Inc.,
## 59 Temple Place - Suite 330, Boston, MA 02111-1307, USA.
##
## Markus F.X.J. Oberhumer
## <markus@oberhumer.com>
## http://www.oberhumer.com/opensource/lzo/
##
##---------------------------------------------------------------------------##

import base64
import inspect
import pytest
import random
import shutil
import subprocess
import sys, string

# update sys.path when running in the build directory
from tests.util import get_sys_path
sys.path = get_sys_path()

import lzo


# ***********************************************************************
#  a very simple test driver...
# ***********************************************************************

def print_modinfo():
    #print sys.modules
    mod = sys.modules['lzo']
    #print mod
    d = mod.__dict__
    for k in d.keys():
        print(k, d[k])


def gen(src, level=1):
    a0 = lzo.adler32(src)
    c  = lzo.compress(src, level)
    u1 = lzo.decompress(c)
    a1 = lzo.adler32(u1)
    o  = lzo.optimize(c)
    u2 = lzo.decompress(o)
    a2 = lzo.adler32(u2)
    if src != u1:
        raise lzo.error("internal error 1: %r %r", src, u1)
    if src != u2:
        raise lzo.error("internal error 1: %r %r",  src, u2)
    if a0 != a1 or a0 != a2:
        raise lzo.error("internal error 2")
    print("compressed %6d -> %6d" % (len(src), len(c)))

def gen_all(src):
    all_algos = {"LZO1", "LZO1A", "LZO1B", "LZO1C", "LZO1F", "LZO1X", "LZO1Y", "LZO1Z", "LZO2A"}
    if not src:
        # LZO1 and LZO1A header exception for empty input
        all_algos.remove("LZO1")
        all_algos.remove("LZO1A")
    for algo in all_algos:
        a0 = lzo.adler32(src)
        c  = lzo.compress(src, algorithm=algo)
        u1 = lzo.decompress(c, algorithm=algo)
        a1 = lzo.adler32(u1)
        if src != u1:
            raise lzo.error("internal error 1: %r %r", src, u1)
        if a0 != a1:
            raise lzo.error("internal error 2")
        print("compressed using {} {:6} -> {:6}".format(algo, len(src), len(c)))


def gen_raw(src, level=1):
    a0 = lzo.adler32(src)
    c  = lzo.compress(src, level, False)
    u1 = lzo.decompress(c, False, len(src))
    a1 = lzo.adler32(u1)
    o  = lzo.optimize(c, False, len(src))
    u2 = lzo.decompress(o, False, len(src))
    a2 = lzo.adler32(u2)
    # make sure it still works when you overstate the output buffer length
    u3 = lzo.decompress(c, False, len(src) + 100)
    if src != u1 or src != u2 or src != u3:
        raise lzo.error("internal error 1")
    if a0 != a1 or a0 != a2:
        raise lzo.error("internal error 2")
    print("compressed %6d -> %6d" % (len(src), len(c)))

def test_version():
    if sys.version_info >= (3, 10):
        from importlib.metadata import version
        pkg_version = version("python-lzo")
    else:
        import pkg_resources
        pkg_version = pkg_resources.require("python-lzo")[0].version
    mod_version = lzo.__version__
    assert pkg_version == mod_version, \
        "%r != %r" %(pkg_version, mod_version)

@pytest.mark.parametrize("src, level", [(b"aaaaaaaaaaaaaaaaaaaaaaaa", 1), (b"abcabcabcabcabcabcabcabc", 1), (b"abcabcabcabcabcabcabcabc", 9)])
def test_lzo(src, level):
    gen(src, level)

@pytest.mark.parametrize("src", [b"aaaaaaaaaaaaaaaaaaaaaaaa", b"abcabcabcabcabcabcabcabc"])
def test_lzo_all(src):
    gen_all(src)

# Incompressible data makes the compressor emit long R0 literal runs, whose
# length is a shifted value: an off-by-one in the shift (issue #87 fix) shows
# up as a failed roundtrip only for this kind of input.
def _random_bytes(n, seed=4321):
    rnd = random.Random(seed)
    return bytes(rnd.getrandbits(8) for _ in range(n))


@pytest.mark.parametrize("src", [
    _random_bytes(512),
    _random_bytes(4096, seed=99),
    _random_bytes(300, seed=3) + b"z" * 300 + _random_bytes(300, seed=5),
    bytes(range(256)) * 20,
])
def test_lzo_all_incompressible(src):
    gen_all(src)

@pytest.mark.parametrize("src, level", [(b"aaaaaaaaaaaaaaaaaaaaaaaa", 1), (b"abcabcabcabcabcabcabcabc", 1), (b"abcabcabcabcabcabcabcabc", 9)])
def test_lzo_raw(src, level):
    gen_raw(src, level)


def test_lzo_empty():
    gen(b"")

def test_lzo_empty_all():
    gen_all(b"")

def test_lzo_empty_raw():
    gen_raw(b"")

def test_lzo_big():
    gen(b" " * 131072)

def test_lzo_big_all():
    gen_all(b" " * 131072)

def test_lzo_big_raw():
    gen_raw(b" " * 131072)


def is_pypy():
    if sys.version_info >= (3, 3):
        return sys.implementation.name == "pypy"
    else:
        return "pypy" in sys.version.lower()


if sys.maxsize > 1<<32 and not is_pypy():
    # This test raises OverflowError on 32-bit Pythons. Compressing
    # this much data requires a 64-bit system.
    # On PyPy it raises MemoryError.
    def test_lzo_compress_extremely_big():
        b = lzo.compress(bytes(bytearray((1024**3)*2)))


# ***********************************************************************
#  LZOP container format (https://github.com/jd-boyd/python-lzo/issues/67)
# ***********************************************************************

# Fixtures produced by lzop 1.04 / LZO 2.10.  Keeping them inline means the
# reader is tested even on CI machines without the lzop utility installed.
LZOP_SAMPLE = b"hello world\n" * 100
LZOP_FIXTURES = {
    # default flags: Adler-32 checksum of uncompressed data, stored name
    "default": (
        "iUxaTwANChoKEEAgoAlAAgEDAAABAACBtGsfsiUAAAAACnNhbXBsZS50eHRz9QgRAAAEsAAAACm0"
        "MLfoCWhlbGxvIHdvcmxkCiAAAAAAdywADXJsZApoZWxsbyB3b3JsZAoRAAAAAAAA",
        LZOP_SAMPLE,
    ),
    # --crc32: CRC-32 header and block checksums
    "crc32": (
        "iUxaTwANChoKEEAgoBABAQUDABEAAACBtGsfsiUAAAAACnNhbXBsZS50eHRfy+SDAAAEsAAAACld"
        "sPkuCWhlbGxvIHdvcmxkCiAAAAAAdywADXJsZApoZWxsbyB3b3JsZAoRAAAAAAAA",
        LZOP_SAMPLE,
    ),
    # -F: no checksums at all
    "no_checksum": (
        "iUxaTwANChoKEEAgoAlAAQUDAAAAAACBtGsfsiUAAAAACnNhbXBsZS50eHR0MAgTAAAEsAAAACkJ"
        "aGVsbG8gd29ybGQKIAAAAAB3LAANcmxkCmhlbGxvIHdvcmxkChEAAAAAAAA=",
        LZOP_SAMPLE,
    ),
    # a stored (uncompressed) block
    "stored": (
        "iUxaTwANChoKEEAgoAlAAQUDAAABAACBtGsfsjAAAAAACHRpbnkudHh0ZVgHXwAAAAMAAAADAk0B"
        "J2FiYwAAAAA=",
        b"abc",
    ),
    "empty": (
        "iUxaTwANChoKEEAgoAlAAQUDAAABAACBtGsfsjAAAAAACWVtcHR5LnR4dG0ZB8sAAAAA",
        b"",
    ),
    # stdin/stdout flags and an empty file name
    "stdin": (
        "iUxaTwANChoKEEAgoAlAAQUDAAANAAAAAGsfsl0AAAAAACsjAwkAAASwAAAAKbQwt+gJaGVs"
        "bG8gd29ybGQKIAAAAAB3LAANcmxkCmhlbGxvIHdvcmxkChEAAAAAAAA=",
        LZOP_SAMPLE,
    ),
    # F_H_PATH: a path was stored in the header
    "path": (
        "iUxaTwANChoKEEAgoBABAQUDACABAACBtGsfsl0AAAAAEHN1Yi9wYXRobmFtZS50eHSswAp/AAAD"
        "6AAAACCq9NTQAnh4eHh4IAAAALYQAAx4eHh4eHh4eHh4eHh4eHgRAAAAAAAA",
        b"x" * 1000,
    ),
    # multipart archive: two members concatenated in one file
    "multipart": (
        "iUxaTwANChoKEEAgoAlAAQUDAAQJAACBtGsfsmIAAAAABmYxLnR4dFhlBm4AAAAKAAAAChUPA4Fo"
        "ZWxsbyBvbmUKAAAAAIlMWk8ADQoaChBAIKAJQAEFAwAECQAAgbRrH7JiAAAAAAZmMi50eHRYagZvAAAA"
        "DgAAAA4oQQUTaGVsbG8gdHdvIHR3bwoAAAAA",
        b"hello one\nhello two two\n",
    ),
}


def _randbytes(n, seed):
    rnd = random.Random(seed)
    if hasattr(rnd, "randbytes"):
        return rnd.randbytes(n)
    return bytes(rnd.getrandbits(8) for _ in range(n))


@pytest.mark.parametrize("name", sorted(LZOP_FIXTURES))
@pytest.mark.parametrize("api", ["lzop_decompress", "decompress"])
def test_lzop_read_fixtures(name, api):
    payload, expected = LZOP_FIXTURES[name]
    data = base64.b64decode(payload)
    if api == "lzop_decompress":
        assert lzo.lzop_decompress(data) == expected
    else:
        # decompress() auto-detects the lzop magic when header=True
        assert lzo.decompress(data) == expected


@pytest.mark.parametrize("level", [1, 5, 9])
def test_lzop_roundtrip(level):
    for src in [b"", b"abc", LZOP_SAMPLE, b"abcdefgh" * 40000,
                _randbytes(300000, 17)]:
        compressed = lzo.lzop_compress(src, level)
        assert compressed.startswith(b"\x89LZO\x00\r\n\x1a\n")
        assert lzo.lzop_decompress(compressed) == src
        assert lzo.decompress(compressed) == src


def test_lzop_bad_level():
    for level in (0, -1, 10):
        with pytest.raises(lzo.error):
            lzo.lzop_compress(b"hello", level)


@pytest.mark.parametrize("name", sorted(LZOP_FIXTURES))
def test_lzop_rejects_corrupt_input(name):
    payload, expected = LZOP_FIXTURES[name]
    data = bytearray(base64.b64decode(payload))

    # truncated at every byte of the header/block/EOF marker
    for cut in range(len(data)):
        try:
            out = lzo.lzop_decompress(bytes(data[:cut]))
        except lzo.error:
            continue
        # A multipart stream can legitimately be truncated exactly on a
        # member boundary, leaving the preceding complete member.
        if name == "multipart" and out == b"hello one\n":
            continue
        raise AssertionError("truncated input accepted at %d" % cut)

    # flip the header checksum
    bad = bytearray(data)
    bad[9] ^= 0x01
    with pytest.raises(lzo.error):
        lzo.lzop_decompress(bytes(bad))

    # change block data (any checksummed fixture must reject this)
    if name in ("default", "crc32", "stored", "stdin", "path", "multipart"):
        bad = bytearray(data)
        bad[-5] ^= 0x01
        with pytest.raises(lzo.error):
            lzo.lzop_decompress(bytes(bad))


def test_lzop_rejects_bad_magic_and_garbage():
    with pytest.raises(lzo.error):
        lzo.lzop_decompress(b"")
    with pytest.raises(lzo.error):
        lzo.lzop_decompress(b"not an lzop file")
    with pytest.raises(lzo.error):
        lzo.decompress(b"\x89LZO\x00\r\n\x1a\n" + b"x" * 16)

    rnd = random.Random(20240220)
    for _ in range(200):
        payload = b"\x89LZO\x00\r\n\x1a\n" + \
            bytes(rnd.getrandbits(8) for _ in range(rnd.choice([0, 5, 32, 128])))
        try:
            lzo.lzop_decompress(payload)
        except lzo.error:
            pass


def test_lzop_rejects_bogus_block_size():
    payload = base64.b64decode(LZOP_FIXTURES["default"][0])
    # header is 48 bytes; block starts with dst_len, src_len
    for dst_len in (0xffffffff, 0x04000001, 0x00100000):
        bad = bytearray(payload)
        bad[48:52] = dst_len.to_bytes(4, "big")
        # remove any remaining data so the size check triggers first
        with pytest.raises(lzo.error):
            lzo.lzop_decompress(bytes(bad))


@pytest.mark.skipif(shutil.which("lzop") is None, reason="lzop utility not installed")
@pytest.mark.parametrize("level", [1, 5, 9])
def test_lzop_utility_interop(tmp_path, level):
    src = LZOP_SAMPLE + bytes(range(256)) * 1100
    compressed = lzo.lzop_compress(src, level)
    out_path = tmp_path / ("roundtrip-%d.lzo" % level)
    out_path.write_bytes(compressed)
    subprocess.run(["lzop", "-t", str(out_path)], check=True,
                   stdout=subprocess.DEVNULL)

    # and in the other direction: lzop writes, python-lzo reads
    src_path = tmp_path / "input.txt"
    src_path.write_bytes(src)
    lzo_path = tmp_path / ("from-lzop-%d.lzo" % level)
    subprocess.run(["lzop", "-f", "-%d" % level, "-o", str(lzo_path),
                    str(src_path)], check=True, stdout=subprocess.DEVNULL)
    assert lzo.lzop_decompress(lzo_path.read_bytes()) == src


# ***********************************************************************
#  malformed input (https://github.com/jd-boyd/python-lzo/issues/87)
#
#  decoders must reject anything that is not a valid stream for the
#  requested algorithm instead of trusting the lengths inside it: the
#  LZO1/LZO1A and lzo1x_optimize() routines in liblzo 2.10 have no bounds
#  checks of their own, so a bad stream used to read and write past the
#  buffers and corrupt the heap.
# ***********************************************************************

ALL_ALGORITHMS = ["LZO1", "LZO1A", "LZO1B", "LZO1C", "LZO1F",
                  "LZO1X", "LZO1Y", "LZO1Z", "LZO2A"]

# The three re-creators from the issue, verbatim.
#
# re-creator 1, from the issue body: LZO1A, headerless, buflen=500
RECREATOR_1 = base64.b64decode(
        "/wEdADavVXD1oYELeveMr0vHCmYPTPoxqw4HegY2nqHVRtv9df2xsVmz8UULJZKAHD9808mt"
        "Kmk39dGImf+K2mB/hZP3HE0kGCxETaBN4mH23t7ZT+OeBFB+cqgI1F882YEWCREFc2UQ"
        "XIfbuPtxCO+mmI8UVUDob17rdF4Wul4ziIpuOQ+TTKmEHUtTTtV5Z19JvC35U5mILuX"
        "N0yrVOCmQEXdMPisHGcr0roFHeyuURhMcn7h0bfGWl3unZ++6x051IydsKu0=")
# re-creator 2, the script posted in the comments (recr.py): LZO1, headerless,
# buflen=5000.  That script also has a commented out `data = data[:-25]` line.
RECREATOR_2 = base64.b64decode(
        "9gAmgnQOMXth6xu9R+bKgGQ5zwFM2ZIMjBzA7bTN5Bsl+Yv4NQkvR8pXKX9ROY9oy0G4b"
        "nNO9KnXF+uYwoPvwl4jdLKFsClVsXpbb+hmgrFjfjCRAVL9H9emWqkA/6tiHRvx5/Sk3c"
        "wQhpdqA/unYOlmuHUcmSmR7BtnkHGZ4VCH5G+ylOKenAO9T3VVkldrAy+uVGSlnmqzIN"
        "y9LvyJlpUwniLdXqw6jRz1XOepJ4RD40i0v2aPMcBsiRv2mlXlMfoS2mgseBLzVhBvLM"
        "i8g8yzHATvowUZKDGNXDDtNesCowoE2SY7dL32SrgDrkB0vaFVCsznXLSzN7sFowSISb"
        "WWmbaeEIt+LV56yI3INiD7TKZufC7qvsgMoB05T4vMw8vdo8jUth0pNP68J0BU4G3jg7"
        "iYf8f0cTwmCQPjWgpcvwBgTnCyGfplNdXq7wSt+yTcmqOOSDoOC7kLYq0Kn48gwGCBub"
        "6gvTghnW6knEyB9uTKYvQ341FEw6uc6nuzuBkw91vCTRf1uMktvqPPQv4GExKdWS0VcS"
        "6Lu1R52sfUaL2anFUZrT3bD6EO/ubnUfGU7SYVcaXiz+FK9LwOnE4kk/yCikaAW3Tkkra"
        "2D/HvdVocD6DiUZvvFt24hOxwNacP4XE9QW5ljLNLNMH+vDO6y+SEXFmSQcsv3ks5+Lv"
        "dt1CjGraTadMYVAA5g1sx9pXMI0hPGGsJDoSKvQGYfdNSp+9L1/5enCWvmTROb2iFipP"
        "tEb3+FV3HyMx5fZX9SPfidtz3eG6M2BZQ3ig+vPJruwBXV4mdDJnMDfPfAp7OaaL+LQR"
        "R8U+5yzQTRNkx7KlMqzta3lWc6WdvgkWoQAsKu6BkyMsvoAgwVMVWMuUErLXT5oCAT7C"
        "8k1b7bXPIbVWYCYyBU3QCa+WQSf6Qj/D1qdlCMqEjiryL7w==")
# re-creator 3, from the last comment: LZO1 with the metadata header left on
RECREATOR_3 = b"\xf0\x1e\xc4\x07^\xf6\x03\x9e8\xe0]C\xf3A{\xe3m\xbc\xdb^\xf4\xeb\x8eE"


def test_issue_87_recreator_1():
    """LZO1A, headerless, buflen=500 -- used to corrupt the heap"""
    with pytest.raises(lzo.error):
        lzo.decompress(RECREATOR_1, False, 500, algorithm="LZO1A")


# cut=0 is recr.py as posted; the other cuts include its commented out
# `data = data[:-25]`, which used to succeed and return 4702 bytes of heap
# contents instead of raising.
@pytest.mark.parametrize("cut", [0, 1, 7, 25, 60])
def test_issue_87_recreator_2(cut):
    """recr.py: LZO1, headerless, buflen=5000"""
    data = RECREATOR_2[:len(RECREATOR_2) - cut] if cut else RECREATOR_2
    with pytest.raises(lzo.error):
        lzo.decompress(data, False, 5000, algorithm="LZO1")


def test_issue_87_recreator_3():
    """LZO1 with the metadata header -- used to segfault"""
    with pytest.raises(lzo.error):
        lzo.decompress(RECREATOR_3, True, algorithm="LZO1")


@pytest.mark.parametrize("algorithm", ALL_ALGORITHMS)
def test_decompress_garbage(algorithm):
    """random bytes must never crash any algorithm, header or not"""
    rnd = random.Random(20240822)
    for _ in range(60):
        payload = bytes(rnd.getrandbits(8) for _ in range(rnd.choice([8, 32, 300])))
        for header, buflen in ((False, 4096), (True, -1)):
            try:
                out = lzo.decompress(payload, header, buflen, algorithm=algorithm)
            except (lzo.error, MemoryError):
                continue
            # nothing sane can come out of random input, but if it does it
            # must at least be within the output bound we gave it
            assert not header and len(out) <= buflen


@pytest.mark.parametrize("algorithm", ALL_ALGORITHMS)
def test_decompress_garbage_with_plausible_header(algorithm):
    """a header that claims a small output size, followed by garbage"""
    rnd = random.Random(87187)
    for _ in range(60):
        claimed = rnd.choice([0, 1, 64, 5000])
        payload = b"\xf0" + claimed.to_bytes(4, "big") + \
            bytes(rnd.getrandbits(8) for _ in range(rnd.choice([8, 64, 200])))
        try:
            out = lzo.decompress(payload, True, algorithm=algorithm)
        except (lzo.error, MemoryError):
            continue
        assert len(out) == claimed


def test_optimize_issue_87():
    """optimize() used to run lzo1x_optimize() straight into a bad stream"""
    payloads = [
        bytes.fromhex("f0abe6e48cc9a2d64c327eb1368714bdd670abe11d8e1e436b3bd323797e8e0e7b"),
        bytes.fromhex("f1987f94cc7411d717f14579b2aa100fbbb34fa593feaed27248b762e3ab5805f0"),
    ]
    for payload in payloads:
        with pytest.raises(lzo.error):
            lzo.optimize(payload, False, 64)


def test_optimize_garbage():
    rnd = random.Random(64)
    for _ in range(120):
        payload = bytes(rnd.getrandbits(8) for _ in range(rnd.choice([4, 16, 64, 300])))
        try:
            lzo.optimize(payload, False, rnd.choice([0, 1, 64, 5000]))
        except lzo.error:
            pass
        try:
            lzo.optimize(payload, True)
        except lzo.error:
            pass


def test_optimize_header_length_is_unsigned():
    """in[1] >> 24 used to shift a signed char (undefined behaviour)"""
    with pytest.raises(lzo.error):
        lzo.optimize(b"\xf0\xff\xff\xff\xff" + b"\x00" * 8, True)


def test_decompress_header_length_is_bounded():
    """the 4-byte length in the header must not pick the allocation size"""
    for claimed in (1 << 31, (1 << 32) - 1):
        payload = b"\xf0" + claimed.to_bytes(4, "big") + b"\x00" * 16
        with pytest.raises(lzo.error):
            lzo.decompress(payload, True, algorithm="LZO1X")
        with pytest.raises(lzo.error):
            lzo.optimize(payload, True)


# ***********************************************************************
#  buffer protocol input (https://github.com/jd-boyd/python-lzo/issues/41)
# ***********************************************************************

def _array_b(s):
    import array
    return array.array("B", s)


@pytest.mark.parametrize("make", [
    bytearray,
    memoryview,
    lambda s: memoryview(bytearray(s)),
    # a contiguous slice with a non-zero offset into the exporter
    lambda s: memoryview(b"xx" + s + b"yy")[2:-2],
    _array_b,
])
def test_buffer_input_roundtrip(make):
    src = b"hello world\n" * 100
    obj = make(src)

    compressed = lzo.compress(obj)
    assert compressed == lzo.compress(src)
    assert lzo.decompress(compressed) == src
    assert lzo.decompress(memoryview(compressed)) == src
    assert lzo.optimize(memoryview(compressed)) == lzo.optimize(compressed)
    assert lzo.adler32(obj) == lzo.adler32(src)
    assert lzo.crc32(obj) == lzo.crc32(src)

    lzop = lzo.lzop_compress(obj)
    assert lzo.lzop_decompress(memoryview(lzop)) == src
    assert lzo.decompress(memoryview(lzop)) == src


def test_buffer_input_headerless():
    src = b"abc" * 500
    raw = lzo.compress(src, 1, False)
    assert lzo.decompress(memoryview(raw), False, len(src)) == src
    assert lzo.optimize(memoryview(raw), False, len(src)) == \
        lzo.optimize(raw, False, len(src))


def test_buffer_input_does_not_lock_exporter():
    src = bytearray(b"abc" * 100)
    # Hold the memoryview and release it explicitly: PyPy only frees a
    # temporary memoryview when the GC gets round to it, which pins the
    # exporter for reasons that have nothing to do with lzo.
    mv = memoryview(src)
    lzo.compress(mv)
    mv.release()
    lzo.decompress(lzo.compress(src))
    # a leaked buffer export from lzo would make bytearray refuse to resize
    src.extend(b"more")


def test_buffer_input_str_still_supported():
    assert lzo.decompress(lzo.compress("hello")) == b"hello"


def test_buffer_input_errors():
    with pytest.raises(TypeError):
        lzo.compress(123)

    noncontiguous = memoryview(b"abcdefgh")[::2]
    with pytest.raises((BufferError, TypeError)):
        lzo.compress(noncontiguous)
    with pytest.raises((BufferError, TypeError)):
        lzo.decompress(noncontiguous)

    released = memoryview(b"abc")
    released.release()
    with pytest.raises((ValueError, TypeError)):
        lzo.compress(released)


def test_buffer_input_shared_memory():
    try:
        from multiprocessing import shared_memory
    except ImportError:
        pytest.skip("multiprocessing.shared_memory not available")

    src = b"shared memory input" * 100
    try:
        shm = shared_memory.SharedMemory(create=True, size=len(src))
    except OSError as exc:
        pytest.skip("cannot create shared memory: %s" % exc)
    try:
        shm.buf[:len(src)] = src
        mv = memoryview(shm.buf)[:len(src)]
        compressed = lzo.compress(mv)
        assert lzo.decompress(memoryview(compressed)) == src
        mv.release()
    finally:
        shm.close()
        shm.unlink()
