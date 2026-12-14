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

static PyObject *LzoError;

// custom function type definitions to allow compatibility of various algorithms
typedef int (*lzo_compress_fn)(const lzo_bytep, lzo_uint, lzo_bytep, lzo_uintp, lzo_voidp);
typedef int (*lzo_decompress_fn)(const lzo_bytep, lzo_uint, lzo_bytep, lzo_uintp, lzo_voidp /* NOT USED */);

/***********************************************************************
// compress
************************************************************************/

static /* const */ char compress__doc__[] =
"compress(string[,level[,header[,algorithm]]]) -- Compress string, returning a string "
"containing compressed data.\n"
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
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "s#|ii$s", argnames, &in, &len, &level, &header, &algorithm))
        return NULL;
    if (len < 0)
        return NULL;

    if (len > LZO_UINT_MAX) {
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
    if (out_buf == NULL)
        return PyErr_NoMemory();
    if (level == 1)
        wrkmem = (lzo_voidp) PyMem_Malloc(MEM_COMPRESS_1);
    else
        wrkmem = (lzo_voidp) PyMem_Malloc(MEM_COMPRESS_999);
    if (wrkmem == NULL)
    {
        PyMem_Free(out_buf);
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
"header - Metadata header is included in input (default: True).\n"
"buflen - If header is False, a buffer length in bytes must be given that "
"will fit the output.\n"
"algorithm (keyword argument) - can be either LZO1, LZO1A, LZO1B, LZO1C, LZO1F, LZO1X, LZO1Y, LZO1Z, LZO2A."
"(default: LZO1X).\n"
;

static PyObject *
decompress(PyObject *dummy, PyObject *args, PyObject *kwds)
{
    PyObject *result_str;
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
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "s#|ii$s", argnames, &in, &len, &header, &buflen, &algorithm))
        return NULL;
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
        if (buflen < 0) return PyErr_Format(LzoError, "Argument buflen required for headerless decompression");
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
    if (out_buf == NULL)
        return PyErr_NoMemory();

    /* decompress */
    Py_BEGIN_ALLOW_THREADS
    new_len = out_len;
    err = (*decompress_ptr)(in, in_len, out_buf, &new_len, NULL);
    Py_END_ALLOW_THREADS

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
    PyErr_SetString(LzoError, "Header error - invalid compressed data");
    return NULL;
}


/***********************************************************************
// optimize
************************************************************************/

static /* const */ char optimize__doc__[] =
"optimize(string[,header[,buflen]]) -- Optimize the representation of the "
"compressed data, returning a string containing the compressed data.\n"
"header - Metadata header is included in input (default: True).\n"
"buflen - If header is False, a buffer length in bytes must be given that "
"will fit the input/output.\n"
;

static PyObject *
optimize(PyObject *dummy, PyObject *args)
{
    PyObject *result_str;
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
    if (!PyArg_ParseTuple(args, "s#|ii", &in, &len, &header, &buflen))
        return NULL;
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
        if (buflen < 0) return PyErr_Format(LzoError, "Argument buflen required for headerless optimization");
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
    if (in_buf == NULL)
        return PyErr_NoMemory();
    if (len > 0)
        memcpy(in_buf, in, (size_t) len);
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
    PyErr_SetString(LzoError, "Header error - invalid compressed data");
    return NULL;
}


/***********************************************************************
// adler32
************************************************************************/

static /* const */ char adler32__doc__[] =
"adler32(string) -- Compute an Adler-32 checksum of string, using "
"a default starting value, and returning an integer value.\n"
"adler32(string, value) -- Compute an Adler-32 checksum of string, using "
"the starting value provided, and returning an integer value\n"
;

static PyObject *
adler32(PyObject *dummy, PyObject *args)
{
    char *buf;
    Py_ssize_t len;
    unsigned long val = 1; /* == lzo_adler32(0, NULL, 0); */

    UNUSED(dummy);
    if (!PyArg_ParseTuple(args, "s#|l", &buf, &len, &val))
        return NULL;
    if (len > 0)
    {
        Py_BEGIN_ALLOW_THREADS
        val = lzo_adler32((lzo_uint32)val, (const lzo_bytep)buf, len);
        Py_END_ALLOW_THREADS
    }

    return PyLong_FromLong(val);
}


/***********************************************************************
// crc32
************************************************************************/

static /* const */ char crc32__doc__[] =
"crc32(string) -- Compute a CRC-32 checksum of string, using "
"a default starting value, and returning an integer value.\n"
"crc32(string, value) -- Compute a CRC-32 checksum of string, using "
"the starting value provided, and returning an integer value.\n"
;

static PyObject *
crc32(PyObject *dummy, PyObject *args)
{
    char *buf;
    Py_ssize_t len;
    unsigned long val = 0; /* == lzo_crc32(0, NULL, 0); */

    UNUSED(dummy);
    if (!PyArg_ParseTuple(args, "s#|l", &buf, &len, &val))
        return NULL;
    if (len > 0)
        val = lzo_crc32((lzo_uint32)val, (const lzo_bytep)buf, len);
    return PyLong_FromLong(val);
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
