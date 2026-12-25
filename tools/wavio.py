# SPDX-License-Identifier: MIT
#
# Copyright (c) 2026 runner-66
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in all
# copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.

"""
Minimal WAV read/write on numpy (PCM 16/24/32 and float32). Arrays are (frames, channels) float32.
"""
import struct
import numpy as np


def read(path):
    with open(path, "rb") as f:
        data = f.read()
    if data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        raise ValueError(f"{path}: not RIFF/WAVE")
    p, fmt, ch, rate, bits, pcm = 12, None, 0, 0, 0, None
    while p + 8 <= len(data):
        cid, ln = data[p:p + 4], struct.unpack_from("<I", data, p + 4)[0]
        if cid == b"fmt ":
            fmt, ch, rate = struct.unpack_from("<HHI", data, p + 8)
            bits = struct.unpack_from("<H", data, p + 22)[0]
            if fmt == 0xFFFE and ln >= 40:
                fmt = struct.unpack_from("<H", data, p + 32)[0]
        elif cid == b"data":
            pcm = data[p + 8:p + 8 + ln]
        p += 8 + ln + (ln & 1)
    if pcm is None or fmt not in (1, 3) or ch < 1:
        raise ValueError(f"{path}: unsupported (fmt={fmt}, bits={bits})")
    # Like the C++ reader, ignore a trailing partial sample.
    width = bits // 8
    if width:
        pcm = pcm[: len(pcm) // width * width]
    if fmt == 3 and bits == 32:
        x = np.frombuffer(pcm, "<f4")
    elif bits == 16:
        x = np.frombuffer(pcm, "<i2") / 32768.0
    elif bits == 24:
        b = np.frombuffer(pcm, np.uint8)[: len(pcm) // 3 * 3].reshape(-1, 3).astype(np.int32)
        x = ((b[:, 0] << 8 | b[:, 1] << 16 | b[:, 2] << 24) >> 8) / 8388608.0
    elif bits == 32:
        x = np.frombuffer(pcm, "<i4") / 2147483648.0
    else:
        raise ValueError(f"{path}: {bits}-bit unsupported")
    n = len(x) // ch
    return np.asarray(x[: n * ch], np.float32).reshape(n, ch), rate


def write(path, x, rate):
    x = np.asarray(x, np.float32)
    if x.ndim == 1:
        x = x[:, None]
    ch = x.shape[1]
    raw = x.astype("<f4").tobytes()
    hdr = b"RIFF" + struct.pack("<I", 36 + len(raw)) + b"WAVE"
    hdr += b"fmt " + struct.pack("<IHHIIHH", 16, 3, ch, rate, rate * ch * 4, ch * 4, 32)
    hdr += b"data" + struct.pack("<I", len(raw))
    with open(path, "wb") as f:
        f.write(hdr + raw)
