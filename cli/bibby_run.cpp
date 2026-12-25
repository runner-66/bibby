/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 runner-66
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

// bibby_run: render a WAV file through Bibby.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "bibby.h"

namespace {

struct Audio {
    int channels = 0, rate = 0;
    int64_t frames = 0;
    std::vector<std::vector<float>> data;
};

uint32_t rd32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
uint16_t rd16(const unsigned char *p) { return (uint16_t)(p[0] | p[1] << 8); }

bool wavRead(const char *path, Audio &a)
{
    FILE *f = std::fopen(path, "rb");
    if (!f) {
        std::fprintf(stderr, "cannot open %s\n", path);
        return false;
    }
    long size = -1;
    if (std::fseek(f, 0, SEEK_END) == 0) size = std::ftell(f);
    if (size < 0 || std::fseek(f, 0, SEEK_SET) != 0) {
        std::fclose(f);
        std::fprintf(stderr, "%s: cannot get the file size\n", path);
        return false;
    }
    std::vector<unsigned char> buf(size);
    bool ok = std::fread(buf.data(), 1, size, f) == (size_t)size;
    std::fclose(f);
    if (!ok || size < 12 || std::memcmp(buf.data(), "RIFF", 4) != 0 || std::memcmp(buf.data() + 8, "WAVE", 4) != 0) {
        std::fprintf(stderr, "%s: not a RIFF/WAVE file\n", path);
        return false;
    }
    int fmt = 0, bits = 0;
    const unsigned char *pcm = nullptr;
    uint32_t pcmlen = 0;
    int64_t p = 12;
    while (p + 8 <= size) {
        uint32_t len = rd32(&buf[p + 4]);
        if (!std::memcmp(&buf[p], "fmt ", 4)) {
            if (len < 16 || p + 8 + 16 > size || (len >= 40 && p + 8 + 26 > size)) {
                std::fprintf(stderr, "%s: truncated or short fmt chunk\n", path);
                return false;
            }
            fmt = rd16(&buf[p + 8]);
            a.channels = rd16(&buf[p + 10]);
            a.rate = (int)rd32(&buf[p + 12]);
            bits = rd16(&buf[p + 22]);
            if (fmt == 0xFFFE && len >= 40 && p + 8 + 26 <= size) fmt = rd16(&buf[p + 32]);
        } else if (!std::memcmp(&buf[p], "data", 4)) {
            pcm = &buf[p + 8];
            pcmlen = len;
            if (p + 8 + (int64_t)pcmlen > size) pcmlen = (uint32_t)(size - p - 8);
        }
        p += 8 + len + (len & 1);
    }
    if (!pcm || !a.channels || !(fmt == 1 || fmt == 3)) {
        std::fprintf(stderr, "%s: unsupported format\n", path);
        return false;
    }
    if (bits != 16 && bits != 24 && bits != 32) {
        std::fprintf(stderr, "%s: unsupported bit depth %d\n", path, bits);
        return false;
    }
    if (fmt == 3 && bits != 32) {
        std::fprintf(stderr, "%s: float WAV must be 32 bit\n", path);
        return false;
    }
    int bps = bits / 8;
    a.frames = pcmlen / (bps * a.channels);
    a.data.assign(a.channels, std::vector<float>(a.frames ? a.frames : 1));
    for (int64_t i = 0; i < a.frames; i++) {
        for (int c = 0; c < a.channels; c++) {
            const unsigned char *s = pcm + (i * a.channels + c) * bps;
            float v = 0.f;
            if (fmt == 3 && bits == 32) std::memcpy(&v, s, 4);
            else if (bits == 16) v = (int16_t)rd16(s) / 32768.0f;
            else if (bits == 24)
                v = (float)((int32_t)((uint32_t)s[0] << 8 | (uint32_t)s[1] << 16 | (uint32_t)s[2] << 24) >> 8) /
                    8388608.0f;
            else if (bits == 32) v = (int32_t)rd32(s) / 2147483648.0f;
            else {
                std::fprintf(stderr, "unsupported bit depth %d\n", bits);
                return false;
            }
            a.data[c][i] = v;
        }
    }
    return true;
}

void wr32(FILE *f, uint32_t v)
{
    std::fputc(v & 255, f);
    std::fputc(v >> 8 & 255, f);
    std::fputc(v >> 16 & 255, f);
    std::fputc(v >> 24, f);
}
void wr16(FILE *f, uint16_t v)
{
    std::fputc(v & 255, f);
    std::fputc(v >> 8, f);
}

bool wavWrite(const char *path, const std::vector<std::vector<float>> &d, int channels, int rate, int64_t frames)
{
    FILE *f = std::fopen(path, "wb");
    if (!f) {
        std::fprintf(stderr, "cannot write %s\n", path);
        return false;
    }
    if ((uint64_t)frames * channels * 4 > 0xFFFFFFFFull - 36) {
        std::fprintf(stderr, "%s: output is larger than a WAV file can hold\n", path);
        std::fclose(f);
        return false;
    }
    uint32_t datalen = (uint32_t)(frames * channels * 4);
    std::fwrite("RIFF", 1, 4, f);
    wr32(f, 36 + datalen);
    std::fwrite("WAVE", 1, 4, f);
    std::fwrite("fmt ", 1, 4, f);
    wr32(f, 16);
    wr16(f, 3);
    wr16(f, (uint16_t)channels);
    wr32(f, (uint32_t)rate);
    wr32(f, (uint32_t)(rate * channels * 4));
    wr16(f, (uint16_t)(channels * 4));
    wr16(f, 32);
    std::fwrite("data", 1, 4, f);
    wr32(f, datalen);
    for (int64_t i = 0; i < frames; i++)
        for (int c = 0; c < channels; c++) std::fwrite(&d[c][i], 4, 1, f);
    const bool bad = std::ferror(f) != 0;
    if (std::fclose(f) != 0 || bad) {
        std::fprintf(stderr, "error while writing %s\n", path);
        return false;
    }
    return true;
}

struct Provider {
    Audio *in;
    int64_t calls = 0, served = 0, minPos = INT64_MAX, maxPos = INT64_MIN;
    FILE *log = nullptr;
};

void fillCb(void *user, int64_t pos, int frames, float **chans)
{
    auto *pv = (Provider *)user;
    int dir = frames < 0 ? -1 : 1;
    int n = frames < 0 ? -frames : frames;
    pv->calls++;
    pv->served += n;
    if (pos < pv->minPos) pv->minPos = pos;
    if (pos > pv->maxPos) pv->maxPos = pos;
    if (pv->log) std::fprintf(pv->log, "fill pos=%lld frames=%d\n", (long long)pos, frames);
    for (int c = 0; c < pv->in->channels; c++) {
        const float *src = pv->in->data[c].data();
        for (int i = 0; i < n; i++) {
            int64_t s = pos + (int64_t)i * dir;
            chans[c][i] = (s >= 0 && s < pv->in->frames) ? src[s] : 0.0f;
        }
    }
}

// The whole string must be a number: "--stretch abc" is an error, not 0.
bool parseNumber(const char *s, double &out)
{
    char *end = nullptr;
    out = std::strtod(s, &end);
    return end != s && *end == '\0' && std::isfinite(out);
}

void usage()
{
    std::fprintf(stderr,
                 "usage: bibby_run <in.wav> <out.wav> [options]\n"
                 "  --stretch S          output length / input length (default 1)\n"
                 "  --pitch ST           pitch shift in semitones (default 0)\n"
                 "  --formant ST         enable the formant hold and move the formants by ST semitones against the "
                 "source (0 keeps them)\n"
                 "  --formant-ratio F    pass F as the raw formant argument (envelope moves by pitch/F)\n"
                 "  --crisp A            0..1, how much of the highs is stretched as short grains (default 0)\n"
                 "  --out-rate HZ        output sample rate (default = input rate)\n"
                 "  --limit C            output ceiling, linear, 0 = off (default 0). On, it can soften drums\n"
                 "  --block N            frames per process call (default 512)\n"
                 "  --first-block N      frames in the first process call only\n"
                 "  --time-ratio R       raw time ratio (0 = freeze); --stretch then only sets the length\n"
                 "  --p6 F --p7 N --p8 N minFactor, driftTol, xfade (0.1, 0 = a quarter second, 0)\n"
                 "  --log FILE           log every fill call\n"
                 "  --positions FILE     write 'outFrame inputPos' after every block\n"
                 "  --dump-internals 1   print geometry after the first call\n");
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 3) {
        usage();
        return 2;
    }
    const int a0 = 1;
    const char *inPath = argv[a0], *outPath = argv[a0 + 1];
    bool haveTR = false;
    int dump = 0;
    double trRaw = 0, stretch = 1, pitchSt = 0, outRate = 0;
    int block = 512, firstBlock = 0, p7 = 0, p8 = 0;
    double formantSt = 0, formantRaw = 0;
    bool formantOn = false;
    double crisp = 0;
    float p6 = 0.1f;
    double ceil = 0.0;  // limiter off, like the reference. Writes float, so peaks above 1.0 are kept
    const char *logPath = nullptr, *posPath = nullptr;
    for (int i = a0 + 2; i < argc; i += 2) {  // every option takes one value
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : nullptr;
        if (!v) {
            usage();
            return 2;
        }
        const bool isPath = !std::strcmp(a, "--log") || !std::strcmp(a, "--positions");
        double x = 0;
        if (!isPath && !parseNumber(v, x)) {
            std::fprintf(stderr, "%s: not a number: %s\n", a, v);
            return 2;
        }
        if (!std::strcmp(a, "--stretch")) stretch = x;
        else if (!std::strcmp(a, "--pitch")) pitchSt = x;
        else if (!std::strcmp(a, "--formant")) {
            formantSt = x;
            formantOn = true;
        } else if (!std::strcmp(a, "--formant-ratio")) {
            formantRaw = x;
            formantOn = true;
        } else if (!std::strcmp(a, "--crisp")) crisp = x;
        else if (!std::strcmp(a, "--out-rate")) outRate = x;
        else if (!std::strcmp(a, "--limit")) ceil = x;
        else if (!std::strcmp(a, "--block")) block = (int)x;
        else if (!std::strcmp(a, "--first-block")) firstBlock = (int)x;
        else if (!std::strcmp(a, "--time-ratio")) {
            trRaw = x;
            haveTR = true;
        } else if (!std::strcmp(a, "--dump-internals")) dump = (int)x;
        else if (!std::strcmp(a, "--p6")) p6 = (float)x;
        else if (!std::strcmp(a, "--p7")) p7 = (int)x;
        else if (!std::strcmp(a, "--p8")) p8 = (int)x;
        else if (!std::strcmp(a, "--log")) logPath = v;
        else if (!std::strcmp(a, "--positions")) posPath = v;
        else {
            usage();
            return 2;
        }
    }
    if (!(stretch > 0) || !std::isfinite(stretch) || block <= 0 || stretch > 1000) {
        std::fprintf(stderr, "bad --stretch or --block\n");
        return 2;
    }
    if (firstBlock > block) {
        std::fprintf(stderr, "--first-block must not exceed --block\n");
        return 2;
    }

    Audio in;
    if (!wavRead(inPath, in)) return 1;
    if (outRate <= 0) outRate = in.rate;

    Provider prov{&in};
    if (logPath) prov.log = std::fopen(logPath, "w");
    if (logPath && !prov.log) {
        std::fprintf(stderr, "cannot write %s\n", logPath);
        return 1;
    }
    bibby_source *src = bibby_create(fillCb, &prov, in.channels, in.rate, outRate, p6, p7, p8);
    if (!src) {
        std::fprintf(stderr, "bibby_create failed\n");
        return 1;
    }

    double pitch = std::pow(2.0, pitchSt / 12.0);
    double timeRatio = haveTR ? trRaw : 1.0 / stretch;
    // A centred formant knob passes formant = pitch, which keeps the source's formants
    double formant = !formantOn ? 1.0 : formantRaw > 0 ? formantRaw : pitch * std::pow(2.0, -formantSt / 12.0);
    bibby_set_ratios(src, timeRatio, pitch, formant);
    bibby_set_crisp(src, crisp);
    bibby_set_limiter(src, ceil);
    bibby_seek(src, 0.0);

    int64_t target = (int64_t)std::ceil(in.frames * stretch * outRate / in.rate);
    int64_t cap = target + (int64_t)(outRate * 2) + block;
    std::vector<std::vector<float>> out(in.channels, std::vector<float>(cap + block));
    std::vector<float *> ptrs(in.channels);
    FILE *pos = posPath ? std::fopen(posPath, "w") : nullptr;
    if (posPath && !pos) {
        std::fprintf(stderr, "cannot write %s\n", posPath);
        return 1;
    }

    int64_t done = 0;
    while (done < cap) {
        for (int c = 0; c < in.channels; c++) ptrs[c] = out[c].data() + done;
        int n = (done == 0 && firstBlock > 0) ? firstBlock : block;
        double rp0 = bibby_process(src, ptrs.data(), n);
        double rp = bibby_get_position(src);
        if (dump && done == 0) {
            bibby_stats st;
            st.struct_size = (int)sizeof st;
            bibby_get_stats(src, &st);
            std::fprintf(stderr, "INTERNALS lat=%d N=%d Ha=%d passes=%d r=%g drift=%g\n", bibby_latency(src),
                         st.fft_size, st.analysis_hop, st.passes, st.factor, st.drift);
        }
        if (pos) std::fprintf(pos, "%lld %.3f %.3f\n", (long long)done, rp, rp0);
        done += n;
        if (rp >= in.frames + 0.5 * in.rate && done >= target) break;
    }
    bibby_stats st;
    st.struct_size = (int)sizeof st;
    bibby_get_stats(src, &st);
    bibby_destroy(src);
    if (pos) std::fclose(pos);
    if (prov.log) std::fclose(prov.log);

    if (!wavWrite(outPath, out, in.channels, (int)outRate, done)) return 1;
    std::fprintf(stderr,
                 "mode=bibby stretch=%.4f pitch=%+.2fst in=%lld frames @%d out=%lld frames @%.0f\n"
                 "provider: %lld calls, %lld frames, pos range [%lld, %lld]\n"
                 "engine: N=%d Ha=%d passes=%d r=%.4f resyncs=%lld\n",
                 stretch, pitchSt, (long long)in.frames, in.rate, (long long)done, outRate, (long long)prov.calls,
                 (long long)prov.served, (long long)prov.minPos, (long long)prov.maxPos, st.fft_size, st.analysis_hop,
                 st.passes, st.factor, (long long)st.resyncs);
    return 0;
}
