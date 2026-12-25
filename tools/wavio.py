# Copyright 2026 runner-66.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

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
