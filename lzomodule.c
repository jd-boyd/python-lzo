/* lzomodule.c -- Python bindings for the LZO compression library

   This file is part of the LZO real-time data compression library.

   Copyright (C) 2002 Markus Franz Xaver Johannes Oberhumer
   Copyright (C) 2001 Markus Franz Xaver Johannes Oberhumer
   Copyright (C) 2000 Markus Franz Xaver Johannes Oberhumer
   Copyright (C) 1999 Markus Franz Xaver Johannes Oberhumer
   Copyright (C) 1998 Markus Franz Xaver Johannes Oberhumer

   The LZO library is free software; you can redistribute it and/or
   modify it under the terms of the GNU General Public License as
   published by the Free Software Foundation; either version 2 of
   the License, or (at your option) any later version.

   The LZO library is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with the LZO library; see the file COPYING.
   If not, write to the Free Software Foundation, Inc.,
   59 Temple Place - Suite 330, Boston, MA 02111-1307, USA.

   Markus F.X.J. Oberhumer
   <markus@oberhumer.com>
   http://www.oberhumer.com/opensource/lzo/
 */


#ifndef MODULE_VERSION
#  define MODULE_VERSION  "unknown"
#endif

#define PY_SSIZE_T_CLEAN

/* Build against the Limited API so one wheel serves every Python >= 3.8
 * (requires-python in pyproject.toml).  This value, the bdist_wheel tag in
 * setup.py and that requires-python floor must all name the same version;
 * tools/check_abi_floor.py verifies that in CI.
 *
 * PyPy has no stable ABI -- it loads extensions from a version-specific
 * filename -- so setup.py defines PYTHON_LZO_NO_LIMITED_API when building
 * there and we use cpyext's own (version-locked) API instead.
 */
#ifndef PYTHON_LZO_NO_LIMITED_API
#  define Py_LIMITED_API 0x03080000
#endif

#include <Python.h>
#include <string.h>
#include <lzo/lzo1.h>
#include <lzo/lzo1a.h>
#include <lzo/lzo1b.h>
#include <lzo/lzo1c.h>
#include <lzo/lzo1f.h>
#include <lzo/lzo1x.h>
#include <lzo/lzo1y.h>
#include <lzo/lzo1z.h>
#include <lzo/lzo2a.h>

/* Ensure we have updated versions */
#if !defined(LZO_VERSION) || (LZO_VERSION < 0x1070)
#  error "Need LZO version 1.07 or greater"
#endif

#undef UNUSED
#define UNUSED(var)     ((void)&var)

/* Slack added to the buffers handed to lzo1x_optimize(), which reads and
 * writes a few bytes past the token it is currently looking at. */
#define LZO_OPTIMIZE_SLACK  64

/* Upper bound on how far a valid stream can expand per input byte: the
 * longest match token (3 bytes) emits at most 286 bytes, and long literal
 * runs carry their bytes verbatim, so ~95x is the real ceiling.  This keeps
 * a bogus 4-byte length field from choosing the size of the allocation. */
#define LZO_MAX_EXPANSION   256
#define LZO_EXPANSION_SLACK 65536

/* LZOP container format (issue #67).  The 5-byte header written by
 * compress() is python-lzo's own format and is unrelated to the lzop file
 * format, which wraps LZO1X streams in a magic number, a file header and
 * 256 KiB blocks. */
#define LZOP_MAGIC_SIZE        9
#define LZOP_VERSION           0x1040
#define LZOP_VERSION_NEEDED    0x0940
#define LZOP_BLOCK_SIZE        (256u * 1024u)
#define LZOP_MAX_BLOCK_SIZE    (64u * 1024u * 1024u)
#define LZOP_HEADER_SIZE       38   /* magic + fixed header + checksum */
#define LZOP_MAX_COMPRESSED(x) ((size_t) (x) + (size_t) (x) / 16 + 64 + 3)

#define LZOP_F_ADLER32_D       0x00000001u
#define LZOP_F_ADLER32_C       0x00000002u
#define LZOP_F_STDIN           0x00000004u
#define LZOP_F_STDOUT          0x00000008u
#define LZOP_F_NAME_DEFAULT    0x00000010u
#define LZOP_F_DOSISH          0x00000020u
#define LZOP_F_H_EXTRA_FIELD   0x00000040u
#define LZOP_F_H_GMTDIFF       0x00000080u
#define LZOP_F_CRC32_D         0x00000100u
#define LZOP_F_CRC32_C         0x00000200u
#define LZOP_F_MULTIPART       0x00000400u
#define LZOP_F_H_FILTER        0x00000800u
#define LZOP_F_H_CRC32         0x00001000u
#define LZOP_F_H_PATH          0x00002000u
#define LZOP_F_OS_MASK         0xff000000u
#define LZOP_F_OS_UNIX         0x03000000u
#define LZOP_F_CS_MASK         0x00f00000u
#define LZOP_F_MASK            0x00003fffu
#define LZOP_F_RESERVED        ((~(LZOP_F_MASK | LZOP_F_OS_MASK | LZOP_F_CS_MASK)) & 0xffffffffu)

#define LZOP_METHOD_LZO1X_1     1
#define LZOP_METHOD_LZO1X_1_15  2
#define LZOP_METHOD_LZO1X_999   3

static const unsigned char lzop_magic[LZOP_MAGIC_SIZE] = {
    0x89, 0x4c, 0x5a, 0x4f, 0x00, 0x0d, 0x0a, 0x1a, 0x0a
};

static PyObject *LzoError;

// custom function type definitions to allow compatibility of various algorithms
typedef int (*lzo_compress_fn)(const lzo_bytep, lzo_uint, lzo_bytep, lzo_uintp, lzo_voidp);
typedef int (*lzo_decompress_fn)(const lzo_bytep, lzo_uint, lzo_bytep, lzo_uintp, lzo_voidp /* NOT USED */);

/*
 * Input buffers (issue #41).
 *
 * Every entry point accepts str (encoded as UTF-8, as the old "s#" format
 * did), bytes, and any other object supporting the buffer protocol
 * (bytearray, memoryview, mmap, array, ...).  The bytes are used in place
 * rather than copied into a temporary bytes object.
 *
 * The Py_buffer API only joined the Limited API in Python 3.11, but this
 * extension is built against 3.8 and must keep working on 3.8-3.10.  There
 * PyObject_AsReadBuffer (deprecated, but still exported for the stable ABI)
 * gives us the pointer; a memoryview pins the exporter's memory while we
 * release the GIL so a bytearray cannot be resized underneath us.  On
 * non-Limited-API builds (PyPy) the regular Py_buffer API is used.
 */
#if !defined(Py_LIMITED_API) || Py_LIMITED_API+0 >= 0x030b0000
#  define LZO_HAVE_BUFFER_API 1
#else
#  define LZO_HAVE_BUFFER_API 0
#  if PY_VERSION_HEX >= 0x030d0000
/* Removed from the headers in 3.13, but still part of the stable ABI. */
PyAPI_FUNC(int) PyObject_AsReadBuffer(PyObject *obj,
                                      const void **buffer,
                                      Py_ssize_t *buffer_len);
#  endif
#endif

typedef struct {
    const char *buf;
    Py_ssize_t len;
    PyObject *utf8;   /* encoded copy for str input, or NULL */
#if LZO_HAVE_BUFFER_API
    Py_buffer view;
    int have_view;
#else
    PyObject *pin;
#endif
} lzo_input_buffer;

static int
lzo_input_get(PyObject *obj, lzo_input_buffer *in)
{
    /* Zero the whole descriptor: lzo_input_release() inspects the ownership
     * fields (have_view / pin) for every input, including the str path which
     * never goes near the buffer protocol, so leaving them uninitialised has
     * it Py_CLEAR() / PyBuffer_Release() stack garbage. */
    memset(in, 0, sizeof(*in));
    if (PyUnicode_Check(obj)) {
        char *buf;
        in->utf8 = PyUnicode_AsUTF8String(obj);
        if (in->utf8 == NULL)
            return -1;
        /* PyUnicode_AsUTF8AndSize is not in the 3.8 Limited API */
        if (PyBytes_AsStringAndSize(in->utf8, &buf, &in->len) < 0) {
            Py_CLEAR(in->utf8);
            return -1;
        }
        in->buf = buf;
        return 0;
    }
#if LZO_HAVE_BUFFER_API
    in->have_view = 0;
    if (PyObject_GetBuffer(obj, &in->view, PyBUF_SIMPLE) < 0)
        return -1;
    if (!PyBuffer_IsContiguous(&in->view, 'C')) {
        PyBuffer_Release(&in->view);
        PyErr_SetString(PyExc_BufferError, "buffer is not C-contiguous");
        return -1;
    }
    in->have_view = 1;
    in->buf = in->view.buf;
    in->len = in->view.len;
    return 0;
#else
    in->pin = NULL;
    if (PyBytes_Check(obj)) {
        char *buf;
        Py_ssize_t len;
        if (PyBytes_AsStringAndSize(obj, &buf, &len) < 0)
            return -1;
        in->buf = buf;
        in->len = len;
        return 0;
    }
    if (!PyMemoryView_Check(obj)) {
        /* Exporting a memoryview keeps bytearray et al. from being resized
         * while the GIL is released. */
        in->pin = PyMemoryView_FromObject(obj);
        if (in->pin == NULL)
            return -1;
        obj = in->pin;
    }
    {
        const void *buf;
        Py_ssize_t len;
        if (PyObject_AsReadBuffer(obj, &buf, &len) < 0) {
            Py_CLEAR(in->pin);
            return -1;
        }
        in->buf = (const char *) buf;
        in->len = len;
    }
    return 0;
#endif
}

static void
lzo_input_release(lzo_input_buffer *in)
{
#if LZO_HAVE_BUFFER_API
    if (in->have_view) {
        PyBuffer_Release(&in->view);
        in->have_view = 0;
    }
#else
    Py_CLEAR(in->pin);
#endif
    Py_CLEAR(in->utf8);
}

static PyObject *lzop_decompress_bytes(const unsigned char *in, size_t in_len);

/***********************************************************************
// compress
************************************************************************/

static /* const */ char compress__doc__[] =
"compress(string[,level[,header[,algorithm]]]) -- Compress string, returning a string "
"containing compressed data.\n"
"string - Any bytes-like object (bytes, bytearray, memoryview, ...) or str.\n"
"level  - Set compression level of either 1 (default) or 9.\n"
"header - Include metadata header for decompression in the output "
"(default: True).\n"
"algorithm (keyword argument)  - can be either LZO1, LZO1A, LZO1B, LZO1C, LZO1F, LZO1X, LZO1Y, LZO1Z, LZO2A."
"(default: LZO1X).\n"
;

static PyObject *
compress(PyObject *dummy, PyObject *args, PyObject *kwds)
{
    PyObject *result_str;
    PyObject *input_obj;
    lzo_input_buffer input;
    lzo_voidp wrkmem = NULL;
    const lzo_bytep in;
    lzo_bytep out;
    lzo_bytep out_buf;
    lzo_bytep outc;
    size_t hdr_len;
    lzo_uint in_len;
    lzo_uint out_len;
    lzo_uint new_len;
    Py_ssize_t len;
    size_t out_bound;
    int level = 1;
    int header = 1;
    int err;

    static char* argnames[] = {"", "", "", "algorithm", NULL};
    char *algorithm = "LZO1X";
    lzo_compress_fn compress_1_ptr;
    lzo_compress_fn compress_999_ptr;
    lzo_uint32_t MEM_COMPRESS_1;
    lzo_uint32_t MEM_COMPRESS_999;

    /* init */
    UNUSED(dummy);
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "O|ii$s", argnames, &input_obj, &level, &header, &algorithm))
        return NULL;
    if (lzo_input_get(input_obj, &input) < 0)
        return NULL;
    in = (const lzo_bytep) input.buf;
    len = input.len;
    if (len < 0) {
        lzo_input_release(&input);
        return NULL;
    }

    if (len > LZO_UINT_MAX) {
      lzo_input_release(&input);
      PyErr_SetString(LzoError, "Input size is larger than LZO_UINT_MAX");
      return NULL;
    }

    /* lzo2a's format expands by about 1/8 (16-bit literals and longer match
     * codes) where the lzo1x family expands by 1/16, so sizing its output
     * buffer with the 1/16 formula corrupts the heap on incompressible input:
     * 4096 random bytes compress to 4597 while the old bound allowed 4419. */
    out_bound = (size_t) len +
                ((strcmp(algorithm, "LZO2A") == 0) ? (size_t) len / 8 + 256
                                                   : (size_t) len / 16 + 64 + 3);
    if (out_bound > LZO_UINT_MAX) {
      lzo_input_release(&input);
      PyErr_SetString(LzoError, "Output size is larger than LZO_UINT_MAX");
      return NULL;
    }

    /* init for different algorithms*/
    if (strcmp(algorithm, "LZO1") == 0) {
      // settings specific for lzo1
      MEM_COMPRESS_1 = LZO1_MEM_COMPRESS;
      MEM_COMPRESS_999 = LZO1_99_MEM_COMPRESS;

      compress_1_ptr = &lzo1_compress;
      compress_999_ptr = &lzo1_99_compress;
    }
    else if (strcmp(algorithm, "LZO1A") == 0){
      // settings for LZO1A
      MEM_COMPRESS_1 = LZO1A_MEM_COMPRESS;
      MEM_COMPRESS_999 = LZO1A_99_MEM_COMPRESS;

      compress_1_ptr = &lzo1a_compress;
      compress_999_ptr = &lzo1a_99_compress;
    }
    else if (strcmp(algorithm, "LZO1B") == 0){
      // settings for LZO1B
      MEM_COMPRESS_1 = LZO1B_MEM_COMPRESS;
      MEM_COMPRESS_999 = LZO1B_999_MEM_COMPRESS;

      compress_1_ptr = &lzo1b_1_compress;
      compress_999_ptr = &lzo1b_999_compress;
    }
    else if (strcmp(algorithm, "LZO1C") == 0){
      // settings for LZO1C
      MEM_COMPRESS_1 = LZO1C_MEM_COMPRESS;
      MEM_COMPRESS_999 = LZO1C_999_MEM_COMPRESS;

      compress_1_ptr = &lzo1c_1_compress;
      compress_999_ptr = &lzo1c_999_compress;
    }
    else if (strcmp(algorithm, "LZO1F") == 0){
      // settings for LZO1F
      MEM_COMPRESS_1 = LZO1F_MEM_COMPRESS;
      MEM_COMPRESS_999 = LZO1F_999_MEM_COMPRESS;

      compress_1_ptr = &lzo1f_1_compress;
      compress_999_ptr = &lzo1f_999_compress;
    }
    else if (strcmp(algorithm, "LZO1Y") == 0){
      // settings for LZO1Y
      MEM_COMPRESS_1 = LZO1Y_MEM_COMPRESS;
      MEM_COMPRESS_999 = LZO1Y_999_MEM_COMPRESS;

      compress_1_ptr = &lzo1y_1_compress;
      compress_999_ptr = &lzo1y_999_compress;
    }
    else if (strcmp(algorithm, "LZO1Z") == 0){
      // settings for LZO1Z
      MEM_COMPRESS_1 = LZO1Z_999_MEM_COMPRESS;
      MEM_COMPRESS_999 = LZO1Z_999_MEM_COMPRESS;

      compress_1_ptr = &lzo1z_999_compress;
      compress_999_ptr = &lzo1z_999_compress;
    }
    else if (strcmp(algorithm, "LZO2A") == 0){
      // settings for LZO2A
      MEM_COMPRESS_1 = LZO2A_999_MEM_COMPRESS;
      MEM_COMPRESS_999 = LZO2A_999_MEM_COMPRESS;

      compress_1_ptr = &lzo2a_999_compress;
      compress_999_ptr = &lzo2a_999_compress;
    }
    else {
      // settings for LZO1X
      MEM_COMPRESS_1 = LZO1X_1_MEM_COMPRESS;
      MEM_COMPRESS_999 = LZO1X_999_MEM_COMPRESS;

      compress_1_ptr = &lzo1x_1_compress;
      compress_999_ptr = &lzo1x_999_compress;
    }

    in_len = len;
    out_len = (lzo_uint) out_bound;

    /* alloc buffers
     * The compressed data is produced in a plain PyMem buffer: bytes objects
     * are immutable, so we must not write into one, and _PyBytes_Resize is
     * private API as well.  The result string is created once, at its final
     * size, after compression.
     */
    hdr_len = header ? 5 : 0;
    out_buf = (lzo_bytep) PyMem_Malloc(hdr_len + (size_t) out_len);
    if (out_buf == NULL) {
        lzo_input_release(&input);
        return PyErr_NoMemory();
    }
    if (level == 1)
        wrkmem = (lzo_voidp) PyMem_Malloc(MEM_COMPRESS_1);
    else
        wrkmem = (lzo_voidp) PyMem_Malloc(MEM_COMPRESS_999);
    if (wrkmem == NULL)
    {
        PyMem_Free(out_buf);
        lzo_input_release(&input);
        return PyErr_NoMemory();
    }

    /* compress */
    out = out_buf;

    Py_BEGIN_ALLOW_THREADS
    outc = header ? out+5 : out; // leave space for header if needed
    new_len = out_len;
    if (level == 1)
    {
        if (header)
            out[0] = 0xf0;
        err = (*compress_1_ptr)(in, in_len, outc, &new_len, wrkmem);
    }
    else
    {
        if (header)
            out[0] = 0xf1;
        err = (*compress_999_ptr)(in, in_len, outc, &new_len, wrkmem);
    }
    Py_END_ALLOW_THREADS
    lzo_input_release(&input);

    PyMem_Free(wrkmem);
    if (err != LZO_E_OK || new_len > out_len)
    {
        /* this should NEVER happen */
        PyMem_Free(out_buf);
        PyErr_Format(LzoError, "Error %i while compressing data", err);
        return NULL;
    }

    if (header) {
        /* save uncompressed length */
        out[1] = (unsigned char) ((in_len >> 24) & 0xff);
        out[2] = (unsigned char) ((in_len >> 16) & 0xff);
        out[3] = (unsigned char) ((in_len >>  8) & 0xff);
        out[4] = (unsigned char) ((in_len >>  0) & 0xff);
    }

    /* return */
    result_str = PyBytes_FromStringAndSize((const char *) out_buf,
                                           (Py_ssize_t) (hdr_len + new_len));
    PyMem_Free(out_buf);

    return result_str;
}


/***********************************************************************
// bounds-checked LZO1 / LZO1A decompression
//
// liblzo 2.10 only ships the fast, unchecked lzo1_decompress() and
// lzo1a_decompress(): unlike every other LZO variant these two have no
// *_decompress_safe() counterpart, and their only validation is an
// ip == ip_end test applied after the data has already been decoded.  On
// input that was not produced by the matching compressor they read and
// write however far the stream tells them to, which corrupts the heap
// (issue #87).  The routines below are ports of lzo-2.10/src/lzo1.c and
// lzo-2.10/src/lzo1a.c -- same token formats, same arithmetic -- with the
// missing bounds checks added, so they can be used on untrusted input.
// They return the usual LZO_E_* codes.
************************************************************************/

/* token layout, from src/lzo1.c and src/lzo1a_de.h; RBITS == 5 for both */
#define LZO1_OBITS      5
#define LZO1_OMASK      31u                    /* (1 << OBITS) - 1 */
#define LZO1_MSIZE      8                      /* 1 << (8 - OBITS) */
#define LZO1_R0MIN      32                     /* RSIZE == 1 << RBITS */
#define LZO1_R0MAX      (LZO1_R0MIN + 255)
#define LZO1_R0FAST     (LZO1_R0MAX & ~7u)     /* 280 */
#define LZO1_MIN_OFFSET 1
/* length of a long match, minus the two bytes the decoder copies itself */
#define LZO1_LONG_LEN   7                      /* MIN_MATCH_LONG - THRESHOLD */

/* decode one match token; *ip_ptr has consumed the marker byte already */
static int
lzo1_match(lzo_uint t, const lzo_bytep *ip_ptr, const lzo_bytep ip_end,
           lzo_bytep *op_ptr, const lzo_bytep out, const lzo_bytep op_end)
{
    const lzo_bytep ip = *ip_ptr;
    lzo_bytep op = *op_ptr;
    const lzo_bytep m_pos = op - LZO1_MIN_OFFSET;
    lzo_uint tt;
    lzo_uint i;

    if (ip >= ip_end)
        return LZO_E_INPUT_OVERRUN;
    m_pos -= (lzo_uint) (t & LZO1_OMASK) |
             ((lzo_uint) *ip++ << LZO1_OBITS);

    if (t >= (lzo_uint) ((LZO1_MSIZE - 1) << LZO1_OBITS))
    {
        if (ip >= ip_end)
            return LZO_E_INPUT_OVERRUN;
        tt = LZO1_LONG_LEN + *ip++;
    }
    else
    {
        tt = t >> LZO1_OBITS;
    }

    /* m_pos has to point into what has already been decompressed */
    if (m_pos < out || m_pos >= op)
        return LZO_E_LOOKBEHIND_OVERRUN;
    if (2 + tt > (lzo_uint) (op_end - op))
        return LZO_E_OUTPUT_OVERRUN;

    /* matches may overlap the bytes they produce, so copy one at a time */
    for (i = 0; i < 2 + tt; i++)
        *op++ = m_pos[i];

    *ip_ptr = ip;
    *op_ptr = op;
    return LZO_E_OK;
}

static int
lzo1_decompress_checked(const lzo_bytep in, lzo_uint in_len,
                        lzo_bytep out, lzo_uintp out_len,
                        lzo_voidp wrkmem)
{
    const lzo_bytep ip = in;
    const lzo_bytep const ip_end = in + in_len;
    lzo_bytep op = out;
    lzo_bytep const op_end = out + *out_len;

    UNUSED(wrkmem);

    while (ip < ip_end)
    {
        lzo_uint t = *ip++;

        if (t >= LZO1_R0MIN)
        {
            int err = lzo1_match(t, &ip, ip_end, &op, out, op_end);
            if (err != LZO_E_OK)
                return err;
            continue;
        }

        /* a run of literals */
        if (t == 0)                            /* an R0 run */
        {
            lzo_uint run;

            if (ip >= ip_end)
                return LZO_E_INPUT_OVERRUN;
            t = *ip++;
            if (t >= LZO1_R0FAST - LZO1_R0MIN)  /* a long R0 run */
            {
                t -= LZO1_R0FAST - LZO1_R0MIN;
                if (t == 0)
                {
                    run = LZO1_R0FAST;
                }
                else
                {
                    /* liblzo shifts at least once (its do/while), so a
                     * count of 1 means 512 bytes, not 256 */
                    run = 256;
                    do
                    {
                        /* give up before the run length can overflow */
                        if (run > (lzo_uint) (op_end - op))
                            return LZO_E_OUTPUT_OVERRUN;
                        run <<= 1;
                    } while (--t > 0);
                }
                if (run > (lzo_uint) (ip_end - ip))
                    return LZO_E_INPUT_OVERRUN;
                if (run > (lzo_uint) (op_end - op))
                    return LZO_E_OUTPUT_OVERRUN;
                memcpy(op, ip, (size_t) run);
                op += run;
                ip += run;
                continue;
            }
            t += LZO1_R0MIN;
        }

        if (t > (lzo_uint) (ip_end - ip))
            return LZO_E_INPUT_OVERRUN;
        if (t > (lzo_uint) (op_end - op))
            return LZO_E_OUTPUT_OVERRUN;
        memcpy(op, ip, (size_t) t);
        op += t;
        ip += t;
    }

    *out_len = (lzo_uint) (op - out);
    return LZO_E_OK;
}

static int
lzo1a_decompress_checked(const lzo_bytep in, lzo_uint in_len,
                         lzo_bytep out, lzo_uintp out_len,
                         lzo_voidp wrkmem)
{
    const lzo_bytep ip = in;
    const lzo_bytep const ip_end = in + in_len;
    lzo_bytep op = out;
    lzo_bytep const op_end = out + *out_len;

    UNUSED(wrkmem);

    while (ip < ip_end)
    {
        lzo_uint t = *ip++;

        if (t >= LZO1_R0MIN)
        {
            int err = lzo1_match(t, &ip, ip_end, &op, out, op_end);
            if (err != LZO_E_OK)
                return err;
            continue;
        }

        /* a run of literals */
        if (t == 0)                            /* an R0 run */
        {
            lzo_uint run;

            if (ip >= ip_end)
                return LZO_E_INPUT_OVERRUN;
            t = *ip++;
            if (t >= LZO1_R0FAST - LZO1_R0MIN)  /* a long R0 run */
            {
                t -= LZO1_R0FAST - LZO1_R0MIN;
                if (t == 0)
                {
                    run = LZO1_R0FAST;
                }
                else
                {
                    /* liblzo shifts at least once (its do/while), so a
                     * count of 1 means 512 bytes, not 256 */
                    run = 256;
                    do
                    {
                        /* give up before the run length can overflow */
                        if (run > (lzo_uint) (op_end - op))
                            return LZO_E_OUTPUT_OVERRUN;
                        run <<= 1;
                    } while (--t > 0);
                }
                if (run > (lzo_uint) (ip_end - ip))
                    return LZO_E_INPUT_OVERRUN;
                if (run > (lzo_uint) (op_end - op))
                    return LZO_E_OUTPUT_OVERRUN;
                memcpy(op, ip, (size_t) run);
                op += run;
                ip += run;
                continue;
            }
            t += LZO1_R0MIN;
        }

        if (t > (lzo_uint) (ip_end - ip))
            return LZO_E_INPUT_OVERRUN;
        if (t > (lzo_uint) (op_end - op))
            return LZO_E_OUTPUT_OVERRUN;
        memcpy(op, ip, (size_t) t);
        op += t;
        ip += t;

        /* LZO1A puts a match after every literal run, and that match may be
         * followed by any number of R1 matches (3 bytes + 1 literal). */
        while (ip < ip_end)
        {
            const lzo_bytep m_pos;
            lzo_uint off;
            int err;

            t = *ip++;
            if (t >= LZO1_R0MIN)
            {
                err = lzo1_match(t, &ip, ip_end, &op, out, op_end);
                if (err != LZO_E_OK)
                    return err;
                break;
            }

            if (ip >= ip_end)
                return LZO_E_INPUT_OVERRUN;
            off = (lzo_uint) t | ((lzo_uint) *ip++ << LZO1_OBITS);
            m_pos = op - LZO1_MIN_OFFSET - off;
            if (m_pos < out || m_pos >= op)
                return LZO_E_LOOKBEHIND_OVERRUN;
            if (ip >= ip_end)
                return LZO_E_INPUT_OVERRUN;
            if (4 > (lzo_uint) (op_end - op))
                return LZO_E_OUTPUT_OVERRUN;
            op[0] = m_pos[0];
            op[1] = m_pos[1];
            op[2] = m_pos[2];
            op += 3;
            *op++ = *ip++;
        }
    }

    *out_len = (lzo_uint) (op - out);
    return LZO_E_OK;
}


/***********************************************************************
// decompress
************************************************************************/

static /* const */ char decompress__doc__[] =
"decompress(string[,header[,buflen[,algorithm]]]) -- Decompress the data in string, returning a string containing the decompressed data.\n"
"string - Any bytes-like object (bytes, bytearray, memoryview, ...) or str.\n"
"header - Metadata header is included in input (default: True).  LZOP container\n"
"files are also accepted when header is True.\n"
"buflen - If header is False, a buffer length in bytes must be given that "
"will fit the output.\n"
"algorithm (keyword argument) - can be either LZO1, LZO1A, LZO1B, LZO1C, LZO1F, LZO1X, LZO1Y, LZO1Z, LZO2A."
"(default: LZO1X).\n"
;

static PyObject *
decompress(PyObject *dummy, PyObject *args, PyObject *kwds)
{
    PyObject *result_str;
    PyObject *input_obj;
    lzo_input_buffer input;
    const lzo_bytep in;
    lzo_bytep out_buf;
    lzo_uint in_len;
    lzo_uint out_len;
    lzo_uint new_len;
    Py_ssize_t len;
    int buflen = -1;
    int header = 1;
    int err;

    static char* argnames[] = {"", "", "", "algorithm", NULL};
    char *algorithm = "LZO1X";
    lzo_decompress_fn decompress_ptr;

    /* init */
    UNUSED(dummy);
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "O|ii$s", argnames, &input_obj, &header, &buflen, &algorithm))
        return NULL;
    if (lzo_input_get(input_obj, &input) < 0)
        return NULL;
    in = (const lzo_bytep) input.buf;
    len = input.len;
    /* Accept lzop container files transparently when the python-lzo header
     * is expected; no valid python-lzo stream can start with the lzop magic. */
    if (header && len >= LZOP_MAGIC_SIZE &&
        memcmp(in, lzop_magic, LZOP_MAGIC_SIZE) == 0) {
        PyObject *result = lzop_decompress_bytes((const unsigned char *) in,
                                                 (size_t) len);
        lzo_input_release(&input);
        return result;
    }
    if (header) {
        if (len < 5 + 3 || in[0] < 0xf0 || in[0] > 0xf1)
            goto header_error;
        out_len = ((lzo_uint)in[1] << 24) | (in[2] << 16) | (in[3] << 8) | in[4];
        in_len = len - 5;
        in += 5;
        /* A compressed block can be larger than the data it holds.  Allow
         * for the worst expanding format (lzo2a needs ~1/8; the lzo1x family
         * needs 1/16 + 67), written so the sum cannot overflow lzo_uint. */
        if (in_len > out_len && in_len - out_len > out_len / 8 + 256)
            goto header_error;
        if (out_len / LZO_MAX_EXPANSION > in_len + LZO_EXPANSION_SLACK / LZO_MAX_EXPANSION)
            goto header_error;
    }
    else {
        if (buflen < 0) {
            lzo_input_release(&input);
            return PyErr_Format(LzoError, "Argument buflen required for headerless decompression");
        }
        out_len = buflen;
        in_len = len;
    }

    /* init for different algorithms*/
    if (strcmp(algorithm, "LZO1") == 0) {
      // liblzo's lzo1_decompress() has no bounds checks at all, so use our
      // checked port of it (see the note at the top of that section)
      decompress_ptr = &lzo1_decompress_checked;
    }
    else if (strcmp(algorithm, "LZO1A") == 0){
      // likewise for LZO1A
      decompress_ptr = &lzo1a_decompress_checked;
    }
    else if (strcmp(algorithm, "LZO1B") == 0){
      // settings for LZO1B
      decompress_ptr = &lzo1b_decompress_safe;
    }
    else if (strcmp(algorithm, "LZO1C") == 0){
      // settings for LZO1C
      decompress_ptr = &lzo1c_decompress_safe;
    }
    else if (strcmp(algorithm, "LZO1F") == 0){
      // settings for LZO1F
      decompress_ptr = &lzo1f_decompress_safe;
    }
    else if (strcmp(algorithm, "LZO1Y") == 0){
      // settings for LZO1Y
      decompress_ptr = &lzo1y_decompress_safe;
    }
    else if (strcmp(algorithm, "LZO1Z") == 0){
      // settings for LZO1Z
      decompress_ptr = &lzo1z_decompress_safe;
    }
    else if (strcmp(algorithm, "LZO2A") == 0){
      // settings for LZO2A
      decompress_ptr = &lzo2a_decompress_safe;
    }
    else {
      // settings for LZO1X
      decompress_ptr = &lzo1x_decompress_safe;
    }

    /* alloc buffers */
    out_buf = (lzo_bytep) PyMem_Malloc(out_len > 0 ? (size_t) out_len : 1);
    if (out_buf == NULL) {
        lzo_input_release(&input);
        return PyErr_NoMemory();
    }

    /* decompress */
    Py_BEGIN_ALLOW_THREADS
    new_len = out_len;
    err = (*decompress_ptr)(in, in_len, out_buf, &new_len, NULL);
    Py_END_ALLOW_THREADS
    lzo_input_release(&input);

    if (err != LZO_E_OK || (header && new_len != out_len) )
    {
        PyMem_Free(out_buf);
        PyErr_Format(LzoError, "Compressed data violation %i", err);
        return NULL;
    }

    /* success: build the result at its final size and drop the scratch buffer */
    result_str = PyBytes_FromStringAndSize((const char *) out_buf,
                                           (Py_ssize_t) new_len);
    PyMem_Free(out_buf);

    return result_str;

header_error:
    lzo_input_release(&input);
    PyErr_SetString(LzoError, "Header error - invalid compressed data");
    return NULL;
}


/***********************************************************************
// optimize
************************************************************************/

static /* const */ char optimize__doc__[] =
"optimize(string[,header[,buflen]]) -- Optimize the representation of the "
"compressed data, returning a string containing the compressed data.\n"
"string - Any bytes-like object (bytes, bytearray, memoryview, ...) or str.\n"
"header - Metadata header is included in input (default: True).\n"
"buflen - If header is False, a buffer length in bytes must be given that "
"will fit the input/output.\n"
;

static PyObject *
optimize(PyObject *dummy, PyObject *args)
{
    PyObject *result_str;
    PyObject *input_obj;
    lzo_input_buffer input;
    const lzo_bytep in;
    lzo_bytep in_buf;
    lzo_bytep out;
    lzo_uint in_len;
    lzo_uint out_len;
    lzo_uint new_len;
    Py_ssize_t len;
    int err;
    int header = 1;
    int buflen = -1;

    /* init */
    UNUSED(dummy);
    if (!PyArg_ParseTuple(args, "O|ii", &input_obj, &header, &buflen))
        return NULL;
    if (lzo_input_get(input_obj, &input) < 0)
        return NULL;
    in = (const lzo_bytep) input.buf;
    len = input.len;
    if (header) {
        if (len < 5 + 3 || in[0] < 0xf0 || in[0] > 0xf1)
            goto header_error;
        in_len = len - 5;
        out_len = ((lzo_uint) in[1] << 24) | ((lzo_uint) in[2] << 16) |
                  ((lzo_uint) in[3] << 8) | (lzo_uint) in[4];
        if (in_len > out_len && in_len - out_len > out_len / 16 + 64 + 3)
            goto header_error;
        if (out_len / LZO_MAX_EXPANSION > in_len + LZO_EXPANSION_SLACK / LZO_MAX_EXPANSION)
            goto header_error;
    }
    else {
        if (buflen < 0) {
            lzo_input_release(&input);
            return PyErr_Format(LzoError, "Argument buflen required for headerless optimization");
        }
        out_len = buflen;
        in_len = len;
    }

    /* alloc buffers
     * lzo1x_optimize() back-patches match codes while it walks the stream, so
     * it needs a writable buffer: work on a private copy of the input, since
     * bytes objects are immutable and must never be written to.  The result
     * is copied into a bytes object once its final size is known.
     *
     * lzo1x_optimize() has no bounds checks of its own -- only asserts, which
     * are compiled out -- so a malformed stream can run off either buffer
     * (issue #87).  It reads and writes a few bytes past the token it is
     * looking at, hence the slack on both allocations, and the stream is
     * validated with lzo1x_decompress_safe() before the optimizer sees it.
     */
    in_buf = (lzo_bytep) PyMem_Malloc((size_t) len + LZO_OPTIMIZE_SLACK);
    if (in_buf == NULL) {
        lzo_input_release(&input);
        return PyErr_NoMemory();
    }
    if (len > 0)
        memcpy(in_buf, in, (size_t) len);
    lzo_input_release(&input);
    memset(in_buf + len, 0, LZO_OPTIMIZE_SLACK);
    out = (lzo_bytep) PyMem_Malloc((size_t) out_len + LZO_OPTIMIZE_SLACK);
    if (out == NULL)
    {
        PyMem_Free(in_buf);
        return PyErr_NoMemory();
    }

    /* refuse anything that is not a well formed LZO1X stream of the size the
     * caller (or the header) claims, so lzo1x_optimize() only ever sees data
     * its assumptions hold for */
    Py_BEGIN_ALLOW_THREADS
    new_len = out_len;
    err = lzo1x_decompress_safe( header ? in_buf+5 : in_buf, in_len, out, &new_len, NULL);
    Py_END_ALLOW_THREADS

    if (err != LZO_E_OK || (header && new_len != out_len))
    {
        PyMem_Free(out);
        PyMem_Free(in_buf);
        PyErr_Format(LzoError, "Compressed data violation %i", err);
        return NULL;
    }

    /* optimize */
    Py_BEGIN_ALLOW_THREADS
    new_len = out_len;
    err = lzo1x_optimize( header ? in_buf+5 : in_buf, in_len, out, &new_len, NULL);
    Py_END_ALLOW_THREADS

    PyMem_Free(out);
    if (err != LZO_E_OK || (header && new_len != out_len))
    {
        PyMem_Free(in_buf);
        PyErr_Format(LzoError, "Compressed data violation %i", err);
        return NULL;
    }

    /* success */
    result_str = PyBytes_FromStringAndSize((const char *) in_buf, len);
    PyMem_Free(in_buf);

    return result_str;

header_error:
    lzo_input_release(&input);
    PyErr_SetString(LzoError, "Header error - invalid compressed data");
    return NULL;
}


/***********************************************************************
// LZOP container format (issue #67)
//
// lzop wraps LZO1X streams in a container: a 9-byte magic, a header with
// metadata and a checksum, then 256 KiB blocks ending with a zero-length
// block.  Every block records its uncompressed and stored size and may
// carry Adler-32 or CRC-32 checksums.  The format is documented by the
// lzop sources (lzop.c, p_lzo.c) and is unrelated to the 5-byte header
// used by compress()/decompress().
************************************************************************/

static unsigned
lzop_get_be16(const unsigned char *p)
{
    return ((unsigned) p[0] << 8) | (unsigned) p[1];
}

static lzo_uint32_t
lzop_get_be32(const unsigned char *p)
{
    return ((lzo_uint32_t) p[0] << 24) |
           ((lzo_uint32_t) p[1] << 16) |
           ((lzo_uint32_t) p[2] << 8) |
           (lzo_uint32_t) p[3];
}

static void
lzop_set_be16(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char) ((v >> 8) & 0xff);
    p[1] = (unsigned char) (v & 0xff);
}

static void
lzop_set_be32(unsigned char *p, lzo_uint32_t v)
{
    p[0] = (unsigned char) ((v >> 24) & 0xff);
    p[1] = (unsigned char) ((v >> 16) & 0xff);
    p[2] = (unsigned char) ((v >> 8) & 0xff);
    p[3] = (unsigned char) (v & 0xff);
}

static lzo_uint32_t
lzop_checksum(int use_crc, const unsigned char *buf, size_t len)
{
    if (use_crc)
        return (lzo_uint32_t) lzo_crc32(0, (const lzo_bytep) buf, (lzo_uint) len);
    return (lzo_uint32_t) lzo_adler32(1, (const lzo_bytep) buf, (lzo_uint) len);
}

static int
lzop_read_u32(const unsigned char *in, size_t in_len, size_t *pos,
              lzo_uint32_t *out)
{
    if (*pos > in_len || in_len - *pos < 4) {
        PyErr_SetString(LzoError, "LZOP error - truncated input");
        return 0;
    }
    *out = lzop_get_be32(in + *pos);
    *pos += 4;
    return 1;
}

static int
lzop_parse_header(const unsigned char *in, size_t in_len, size_t *pos,
                  lzo_uint32_t *flags_out)
{
    size_t p = *pos;
    size_t header_start;
    size_t name_len;
    lzo_uint32_t version, version_needed, flags, header_checksum, expected;
    lzo_uint32_t filter;
    unsigned method, level;
    int use_crc;

    if (in_len - p < LZOP_MAGIC_SIZE ||
        memcmp(in + p, lzop_magic, LZOP_MAGIC_SIZE) != 0) {
        PyErr_SetString(LzoError, "LZOP error - not an lzop file");
        return -1;
    }
    p += LZOP_MAGIC_SIZE;
    header_start = p;

    if (in_len - p < 12) {
        PyErr_SetString(LzoError, "LZOP error - truncated header");
        return -1;
    }
    version = lzop_get_be16(in + p); p += 2;
    if (version < 0x0940) {
        PyErr_SetString(LzoError, "LZOP error - unsupported old lzop version");
        return -1;
    }
    p += 2; /* lib_version */
    version_needed = lzop_get_be16(in + p); p += 2;
    method = in[p++];
    level = in[p++];
    flags = lzop_get_be32(in + p); p += 4;

    if (version_needed > LZOP_VERSION) {
        PyErr_SetString(LzoError, "LZOP error - file requires a newer lzop version");
        return -1;
    }
    if (method < LZOP_METHOD_LZO1X_1 || method > LZOP_METHOD_LZO1X_999) {
        PyErr_SetString(LzoError, "LZOP error - unsupported compression method");
        return -1;
    }
    if (level < 1 || level > 9) {
        PyErr_SetString(LzoError, "LZOP error - invalid compression level");
        return -1;
    }

    if (flags & LZOP_F_H_FILTER) {
        if (in_len - p < 4) {
            PyErr_SetString(LzoError, "LZOP error - truncated header");
            return -1;
        }
        filter = lzop_get_be32(in + p); p += 4;
        if (filter != 0) {
            PyErr_SetString(LzoError, "LZOP error - filters are not supported");
            return -1;
        }
    }

    /* mode, mtime_low, mtime_high */
    if (in_len - p < 12) {
        PyErr_SetString(LzoError, "LZOP error - truncated header");
        return -1;
    }
    p += 12;
    if (in_len - p < 1) {
        PyErr_SetString(LzoError, "LZOP error - truncated header");
        return -1;
    }
    name_len = in[p++];
    if (in_len - p < name_len) {
        PyErr_SetString(LzoError, "LZOP error - truncated header");
        return -1;
    }
    p += name_len;
    if (in_len - p < 4) {
        PyErr_SetString(LzoError, "LZOP error - truncated header");
        return -1;
    }
    header_checksum = lzop_get_be32(in + p);
    use_crc = (flags & LZOP_F_H_CRC32) != 0;
    expected = lzop_checksum(use_crc, in + header_start, p - header_start);
    if (header_checksum != expected) {
        PyErr_SetString(LzoError, "LZOP error - header checksum mismatch");
        return -1;
    }
    p += 4;

    if (flags & LZOP_F_RESERVED) {
        PyErr_SetString(LzoError, "LZOP error - unknown header flags");
        return -1;
    }
    if (((flags & LZOP_F_ADLER32_C) && !(flags & LZOP_F_ADLER32_D)) ||
        ((flags & LZOP_F_CRC32_C) && !(flags & LZOP_F_CRC32_D))) {
        PyErr_SetString(LzoError, "LZOP error - invalid checksum flags");
        return -1;
    }

    if (flags & LZOP_F_H_EXTRA_FIELD) {
        size_t extra_start;
        lzo_uint32_t extra_len, extra_checksum;
        if (in_len - p < 4) {
            PyErr_SetString(LzoError, "LZOP error - truncated extra field");
            return -1;
        }
        extra_start = p;
        extra_len = lzop_get_be32(in + p); p += 4;
        if ((size_t) extra_len > in_len - p) {
            PyErr_SetString(LzoError, "LZOP error - truncated extra field");
            return -1;
        }
        p += (size_t) extra_len;
        if (in_len - p < 4) {
            PyErr_SetString(LzoError, "LZOP error - truncated extra field");
            return -1;
        }
        extra_checksum = lzop_get_be32(in + p);
        expected = lzop_checksum(use_crc, in + extra_start, p - extra_start);
        if (extra_checksum != expected) {
            PyErr_SetString(LzoError, "LZOP error - extra field checksum mismatch");
            return -1;
        }
        p += 4;
    }

    *pos = p;
    *flags_out = flags;
    return 0;
}

static PyObject *
lzop_decompress_bytes(const unsigned char *in, size_t in_len)
{
    unsigned char *out = NULL;
    size_t out_len = 0;
    size_t out_cap = 0;
    size_t pos = 0;
    int members = 0;

    if (in_len == 0) {
        PyErr_SetString(LzoError, "LZOP error - empty input");
        return NULL;
    }

    while (pos < in_len) {
        lzo_uint32_t flags;

        if (members > 0) {
            size_t remaining = in_len - pos;
            if (remaining < LZOP_MAGIC_SIZE ||
                memcmp(in + pos, lzop_magic, LZOP_MAGIC_SIZE) != 0) {
                /* lzop tolerates trailing zero padding, but not garbage. */
                size_t i;
                int all_zero = 1;
                for (i = pos; i < in_len; i++) {
                    if (in[i] != 0) {
                        all_zero = 0;
                        break;
                    }
                }
                if (all_zero)
                    break;
                PyErr_SetString(LzoError, "LZOP error - trailing garbage");
                goto error;
            }
        }
        if (lzop_parse_header(in, in_len, &pos, &flags) < 0)
            goto error;
        members++;

        for (;;) {
            lzo_uint32_t dst_len, src_len;
            lzo_uint32_t d_adler = 1, d_crc = 0;
            lzo_uint32_t c_adler = 1, c_crc = 0;
            const unsigned char *src;
            const unsigned char *dst;
            unsigned char *decomp = NULL;
            int src_is_compressed;
            int err;
            lzo_uint new_len;

            if (!lzop_read_u32(in, in_len, &pos, &dst_len))
                goto error;
            if (dst_len == 0)
                break;
            if (dst_len == 0xffffffffu || dst_len > LZOP_MAX_BLOCK_SIZE) {
                PyErr_SetString(LzoError, "LZOP error - invalid block size");
                goto error;
            }
            if (!lzop_read_u32(in, in_len, &pos, &src_len))
                goto error;
            if (src_len == 0 || src_len > dst_len) {
                PyErr_SetString(LzoError, "LZOP error - invalid compressed block size");
                goto error;
            }
            src_is_compressed = src_len < dst_len;
            if (src_is_compressed &&
                (size_t) dst_len / LZO_MAX_EXPANSION >
                    (size_t) src_len + LZO_EXPANSION_SLACK / LZO_MAX_EXPANSION) {
                PyErr_SetString(LzoError, "LZOP error - invalid block size");
                goto error;
            }

            if (flags & LZOP_F_ADLER32_D) {
                if (!lzop_read_u32(in, in_len, &pos, &d_adler))
                    goto error;
            }
            if (flags & LZOP_F_CRC32_D) {
                if (!lzop_read_u32(in, in_len, &pos, &d_crc))
                    goto error;
            }
            if (flags & LZOP_F_ADLER32_C) {
                if (src_is_compressed) {
                    if (!lzop_read_u32(in, in_len, &pos, &c_adler))
                        goto error;
                } else {
                    c_adler = d_adler;
                }
            }
            if (flags & LZOP_F_CRC32_C) {
                if (src_is_compressed) {
                    if (!lzop_read_u32(in, in_len, &pos, &c_crc))
                        goto error;
                } else {
                    c_crc = d_crc;
                }
            }

            if (pos > in_len || (size_t) src_len > in_len - pos) {
                PyErr_SetString(LzoError, "LZOP error - truncated block");
                goto error;
            }
            src = in + pos;
            pos += (size_t) src_len;

            if (src_is_compressed) {
                if ((flags & LZOP_F_ADLER32_C) &&
                    lzop_checksum(0, src, src_len) != c_adler) {
                    PyErr_SetString(LzoError, "LZOP error - compressed block checksum mismatch");
                    goto error;
                }
                if ((flags & LZOP_F_CRC32_C) &&
                    lzop_checksum(1, src, src_len) != c_crc) {
                    PyErr_SetString(LzoError, "LZOP error - compressed block checksum mismatch");
                    goto error;
                }
                decomp = (unsigned char *) PyMem_Malloc((size_t) dst_len);
                if (decomp == NULL) {
                    PyErr_NoMemory();
                    goto error;
                }
                Py_BEGIN_ALLOW_THREADS
                new_len = (lzo_uint) dst_len;
                err = lzo1x_decompress_safe((const lzo_bytep) src, (lzo_uint) src_len,
                                            (lzo_bytep) decomp, &new_len, NULL);
                Py_END_ALLOW_THREADS
                if (err != LZO_E_OK || new_len != (lzo_uint) dst_len) {
                    PyMem_Free(decomp);
                    PyErr_Format(LzoError, "LZOP error - compressed data violation %i", err);
                    goto error;
                }
                dst = decomp;
            } else {
                dst = src;
            }

            if ((flags & LZOP_F_ADLER32_D) &&
                lzop_checksum(0, dst, dst_len) != d_adler) {
                PyMem_Free(decomp);
                PyErr_SetString(LzoError, "LZOP error - block checksum mismatch");
                goto error;
            }
            if ((flags & LZOP_F_CRC32_D) &&
                lzop_checksum(1, dst, dst_len) != d_crc) {
                PyMem_Free(decomp);
                PyErr_SetString(LzoError, "LZOP error - block checksum mismatch");
                goto error;
            }

            if (dst_len > 0) {
                size_t need = out_len + (size_t) dst_len;
                if (need < out_len || need > (size_t) PY_SSIZE_T_MAX) {
                    PyMem_Free(decomp);
                    PyErr_SetString(LzoError, "LZOP error - output too large");
                    goto error;
                }
                if (need > out_cap) {
                    size_t new_cap = out_cap ? out_cap : 65536;
                    unsigned char *new_out;
                    while (new_cap < need) {
                        if (new_cap > (size_t) PY_SSIZE_T_MAX / 2) {
                            new_cap = need;
                            break;
                        }
                        new_cap *= 2;
                    }
                    new_out = out == NULL
                        ? (unsigned char *) PyMem_Malloc(new_cap)
                        : (unsigned char *) PyMem_Realloc(out, new_cap);
                    if (new_out == NULL) {
                        PyMem_Free(decomp);
                        PyErr_NoMemory();
                        goto error;
                    }
                    out = new_out;
                    out_cap = new_cap;
                }
                memcpy(out + out_len, dst, (size_t) dst_len);
                out_len = need;
            }
            PyMem_Free(decomp);
        }
    }

    if (members == 0) {
        PyErr_SetString(LzoError, "LZOP error - not an lzop file");
        goto error;
    }
    {
        PyObject *result = PyBytes_FromStringAndSize((const char *) out,
                                                     (Py_ssize_t) out_len);
        PyMem_Free(out);
        return result;
    }

error:
    PyMem_Free(out);
    return NULL;
}

static /* const */ char lzop_compress__doc__[] =
"lzop_compress(string[,level]) -- Compress string into a complete LZOP file,\n"
"including the lzop magic, header and block checksums.\n"
"string - Any bytes-like object (bytes, bytearray, memoryview, ...) or str.\n"
"level - Compression level from 1 (fastest, default) to 9 (best), using\n"
"the same method mapping as the lzop utility.\n"
;

static PyObject *
lzop_compress(PyObject *dummy, PyObject *args)
{
    PyObject *input_obj;
    lzo_input_buffer input;
    const unsigned char *in;
    Py_ssize_t py_len;
    size_t len, block_count, out_cap, comp_buf_len, wrk_size;
    size_t offset;
    unsigned char *out_buf = NULL;
    unsigned char *comp_buf = NULL;
    unsigned char *op;
    lzo_voidp wrkmem = NULL;
    lzo_compress_fn compress_fn;
    lzo_uint32_t flags = LZOP_F_OS_UNIX | LZOP_F_ADLER32_D;
    unsigned method, header_level;
    int level = 1;
    int err;
    PyObject *result = NULL;

    UNUSED(dummy);
    if (!PyArg_ParseTuple(args, "O|i", &input_obj, &level))
        return NULL;
    if (lzo_input_get(input_obj, &input) < 0)
        return NULL;
    py_len = input.len;
    if (py_len < 0) {
        lzo_input_release(&input);
        return NULL;
    }
    if (level < 1 || level > 9) {
        lzo_input_release(&input);
        PyErr_SetString(LzoError, "LZOP error - compression level must be between 1 and 9");
        return NULL;
    }
    in = (const unsigned char *) input.buf;
    len = (size_t) py_len;

    if (level == 1) {
        method = LZOP_METHOD_LZO1X_1_15;
        header_level = 1;
        compress_fn = &lzo1x_1_15_compress;
        wrk_size = LZO1X_1_15_MEM_COMPRESS;
    } else if (level <= 6) {
        method = LZOP_METHOD_LZO1X_1;
        header_level = 5;
        compress_fn = &lzo1x_1_compress;
        wrk_size = LZO1X_1_MEM_COMPRESS;
    } else {
        method = LZOP_METHOD_LZO1X_999;
        header_level = (unsigned) level;
        compress_fn = &lzo1x_999_compress;
        wrk_size = LZO1X_999_MEM_COMPRESS;
    }

    block_count = (len + LZOP_BLOCK_SIZE - 1) / LZOP_BLOCK_SIZE;
    if (len > (size_t) PY_SSIZE_T_MAX - LZOP_HEADER_SIZE - 4 ||
        block_count > ((size_t) PY_SSIZE_T_MAX - LZOP_HEADER_SIZE - 4 - len) / 12) {
        lzo_input_release(&input);
        PyErr_SetString(LzoError, "LZOP error - input too large");
        return NULL;
    }
    out_cap = LZOP_HEADER_SIZE + len + block_count * 12 + 4;
    comp_buf_len = LZOP_MAX_COMPRESSED(LZOP_BLOCK_SIZE);

    out_buf = (unsigned char *) PyMem_Malloc(out_cap);
    if (out_buf == NULL) {
        PyErr_NoMemory();
        goto cleanup;
    }
    comp_buf = (unsigned char *) PyMem_Malloc(comp_buf_len);
    if (comp_buf == NULL) {
        PyErr_NoMemory();
        goto cleanup;
    }
    wrkmem = (lzo_voidp) PyMem_Malloc(wrk_size);
    if (wrkmem == NULL) {
        PyErr_NoMemory();
        goto cleanup;
    }

    memcpy(out_buf, lzop_magic, LZOP_MAGIC_SIZE);
    op = out_buf + LZOP_MAGIC_SIZE;
    lzop_set_be16(op, LZOP_VERSION); op += 2;
    lzop_set_be16(op, (unsigned) (lzo_version() & 0xffff)); op += 2;
    lzop_set_be16(op, LZOP_VERSION_NEEDED); op += 2;
    *op++ = (unsigned char) method;
    *op++ = (unsigned char) header_level;
    lzop_set_be32(op, flags); op += 4;
    lzop_set_be32(op, 0100644u); op += 4; /* regular file, mode 0644 */
    lzop_set_be32(op, 0); op += 4; /* mtime low */
    lzop_set_be32(op, 0); op += 4; /* mtime high / gmtdiff */
    *op++ = 0; /* empty file name */
    lzop_set_be32(op, lzop_checksum(0, out_buf + LZOP_MAGIC_SIZE,
                                    (size_t) (op - (out_buf + LZOP_MAGIC_SIZE))));
    op += 4;

    for (offset = 0; offset < len; offset += LZOP_BLOCK_SIZE) {
        size_t chunk_len = len - offset;
        lzo_uint new_len = (lzo_uint) comp_buf_len;
        lzo_uint32_t stored_len, adler;
        const unsigned char *stored;

        if (chunk_len > LZOP_BLOCK_SIZE)
            chunk_len = LZOP_BLOCK_SIZE;
        adler = lzop_checksum(0, in + offset, chunk_len);
        Py_BEGIN_ALLOW_THREADS
        err = (*compress_fn)((const lzo_bytep) (in + offset),
                             (lzo_uint) chunk_len,
                             (lzo_bytep) comp_buf, &new_len, wrkmem);
        Py_END_ALLOW_THREADS
        if (err != LZO_E_OK || (size_t) new_len > comp_buf_len) {
            PyErr_Format(LzoError, "LZOP error - compression failed %i", err);
            goto cleanup;
        }
        if ((size_t) new_len < chunk_len) {
            stored = comp_buf;
            stored_len = (lzo_uint32_t) new_len;
        } else {
            stored = in + offset;
            stored_len = (lzo_uint32_t) chunk_len;
        }
        if ((size_t) (op - out_buf) + 12 + (size_t) stored_len > out_cap) {
            PyErr_SetString(LzoError, "LZOP error - internal output size overflow");
            goto cleanup;
        }
        lzop_set_be32(op, (lzo_uint32_t) chunk_len); op += 4;
        lzop_set_be32(op, stored_len); op += 4;
        lzop_set_be32(op, adler); op += 4;
        memcpy(op, stored, (size_t) stored_len);
        op += stored_len;
    }
    if ((size_t) (op - out_buf) + 4 > out_cap) {
        PyErr_SetString(LzoError, "LZOP error - internal output size overflow");
        goto cleanup;
    }
    lzop_set_be32(op, 0); op += 4;

    result = PyBytes_FromStringAndSize((const char *) out_buf,
                                       (Py_ssize_t) (op - out_buf));

cleanup:
    lzo_input_release(&input);
    PyMem_Free(wrkmem);
    PyMem_Free(comp_buf);
    PyMem_Free(out_buf);
    return result;
}

static /* const */ char lzop_decompress__doc__[] =
"lzop_decompress(string) -- Decompress a complete LZOP file (or a sequence\n"
"of concatenated LZOP members), returning the uncompressed data.\n"
"string - Any bytes-like object (bytes, bytearray, memoryview, ...) or str.\n"
;

static PyObject *
lzop_decompress(PyObject *dummy, PyObject *args)
{
    PyObject *input_obj;
    lzo_input_buffer input;
    PyObject *result;

    UNUSED(dummy);
    if (!PyArg_ParseTuple(args, "O", &input_obj))
        return NULL;
    if (lzo_input_get(input_obj, &input) < 0)
        return NULL;
    if (input.len < 0) {
        lzo_input_release(&input);
        return NULL;
    }
    result = lzop_decompress_bytes((const unsigned char *) input.buf,
                                    (size_t) input.len);
    lzo_input_release(&input);
    return result;
}


/***********************************************************************
// adler32
************************************************************************/

static /* const */ char adler32__doc__[] =
"adler32(string) -- Compute an Adler-32 checksum of string, using "
"a default starting value, and returning an integer value.\n"
"string - Any bytes-like object (bytes, bytearray, memoryview, ...) or str.\n"
"adler32(string, value) -- Compute an Adler-32 checksum of string, using "
"the starting value provided, and returning an integer value\n"
;

static PyObject *
adler32(PyObject *dummy, PyObject *args)
{
    PyObject *input_obj;
    lzo_input_buffer input;
    PyObject *result;
    unsigned long val = 1; /* == lzo_adler32(0, NULL, 0); */

    UNUSED(dummy);
    if (!PyArg_ParseTuple(args, "O|l", &input_obj, &val))
        return NULL;
    if (lzo_input_get(input_obj, &input) < 0)
        return NULL;
    if (input.len > 0)
    {
        Py_BEGIN_ALLOW_THREADS
        val = lzo_adler32((lzo_uint32)val, (const lzo_bytep)input.buf, input.len);
        Py_END_ALLOW_THREADS
    }
    lzo_input_release(&input);

    result = PyLong_FromLong(val);
    return result;
}


/***********************************************************************
// crc32
************************************************************************/

static /* const */ char crc32__doc__[] =
"crc32(string) -- Compute a CRC-32 checksum of string, using "
"a default starting value, and returning an integer value.\n"
"string - Any bytes-like object (bytes, bytearray, memoryview, ...) or str.\n"
"crc32(string, value) -- Compute a CRC-32 checksum of string, using "
"the starting value provided, and returning an integer value.\n"
;

static PyObject *
crc32(PyObject *dummy, PyObject *args)
{
    PyObject *input_obj;
    lzo_input_buffer input;
    PyObject *result;
    unsigned long val = 0; /* == lzo_crc32(0, NULL, 0); */

    UNUSED(dummy);
    if (!PyArg_ParseTuple(args, "O|l", &input_obj, &val))
        return NULL;
    if (lzo_input_get(input_obj, &input) < 0)
        return NULL;
    if (input.len > 0)
        val = lzo_crc32((lzo_uint32)val, (const lzo_bytep)input.buf, input.len);
    lzo_input_release(&input);
    result = PyLong_FromLong(val);
    return result;
}


/***********************************************************************
// main
************************************************************************/

static /* const */ PyMethodDef methods[] =
{
    {"adler32",    (PyCFunction)adler32,    METH_VARARGS, adler32__doc__},
    {"compress",   (PyCFunction)compress,   METH_VARARGS | METH_KEYWORDS, compress__doc__},
    {"crc32",      (PyCFunction)crc32,      METH_VARARGS, crc32__doc__},
    {"decompress", (PyCFunction)decompress, METH_VARARGS | METH_KEYWORDS, decompress__doc__},
    {"lzop_compress",   (PyCFunction)lzop_compress,   METH_VARARGS, lzop_compress__doc__},
    {"lzop_decompress", (PyCFunction)lzop_decompress, METH_VARARGS, lzop_decompress__doc__},
    {"optimize",   (PyCFunction)optimize,   METH_VARARGS, optimize__doc__},
    {NULL, NULL, 0, NULL}
};


static /* const */ char module_documentation[]=
"The functions in this module allow compression and decompression "
"using the LZO library.\n\n"
"adler32(string)         -- Compute an Adler-32 checksum.\n"
"adler32(string, start)  -- Compute an Adler-32 checksum using a given starting value.\n"
"compress(string)        -- Compress a string.\n"
"compress(string, ...)   -- See help(lzo.compress) for more options.\n"
"crc32(string)           -- Compute a CRC-32 checksum.\n"
"crc32(string, start)    -- Compute a CRC-32 checksum using a given starting value.\n"
"decompress(string)      -- Decompresses a compressed string.\n"
"decompress(string, ...) -- See help(lzo.decompress) for more options.\n"
"lzop_compress(string)   -- Compress a string into the LZOP file format.\n"
"lzop_decompress(string) -- Decompress an LZOP file.\n"
"optimize(string)        -- Optimize a compressed string.\n"
"optimize(string, ...)   -- See help(lzo.optimize) for more options.\n"
;

static PyModuleDef module = {
    PyModuleDef_HEAD_INIT,
    "lzo", /* name */
    "Python bindings for the LZO data compression library", /* doc */
    -1, /* size */
    methods, /* methods */
    NULL, /* reload */
    NULL, /* traverse */
    NULL, /* clear */
    NULL, /* free */
};

#ifdef _MSC_VER
_declspec(dllexport)
#endif
PyMODINIT_FUNC PyInit_lzo(void)
{
    PyObject *m, *d, *v;

    if (lzo_init() != LZO_E_OK)
        return NULL;

    m = PyModule_Create(&module);
    d = PyModule_GetDict(m);

    LzoError = PyErr_NewException("lzo.error", NULL, NULL);
    PyDict_SetItemString(d, "error", LzoError);

    v = PyUnicode_FromString("Markus F.X.J. Oberhumer <markus@oberhumer.com>");

    PyDict_SetItemString(d, "__author__", v);
    Py_DECREF(v);
    v = PyUnicode_FromString(MODULE_VERSION);
    PyDict_SetItemString(d, "__version__", v);
    Py_DECREF(v);
    v = PyLong_FromLong((long)lzo_version());
    PyDict_SetItemString(d, "LZO_VERSION", v);
    Py_DECREF(v);
    v = PyUnicode_FromString(lzo_version_string());
    PyDict_SetItemString(d, "LZO_VERSION_STRING", v);
    Py_DECREF(v);
    v = PyUnicode_FromString(lzo_version_date());
    PyDict_SetItemString(d, "LZO_VERSION_DATE", v);
    Py_DECREF(v);

    return m;
}


/*
vi:ts=4:et
*/
