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

// Native side of the Bibby test app.
//
// Live: up to kDecks decks, each with its own decoded track, mixed in one AAudio callback. Each deck does what
// web/bibby-processor.js does for the browser demo (scrub, loop, gate). A deck can also run hidden copies of its engine,
// so a phone can be loaded the way a DJ app with stems would load it.
//
// Bench: the same engines offline on the calling thread, as fast as they go or paced like an audio callback, on
// any engine variant. Variants are separate libraries (libbibby_<name>.so, see CMakeLists.txt) loaded with dlopen.

#include <aaudio/AAudio.h>
#include <android/performance_hint.h>
#include <dlfcn.h>
#include <jni.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "bibby.h"

namespace {

constexpr int kQuantum = 128;    // frames per engine call, as in the browser demo
constexpr int kBucket = 64;      // samples per stored waveform peak
constexpr int kDecks = 4;        // decks in the live mix
constexpr int kMaxCopies = 6;    // engines per deck, the audible one included
constexpr double kMaxSpeed = 8;  // fastest scrub
// The scrub follower, the same as web/bibby-processor.js (see there for why each is what it is)
constexpr double kScrubTime = 0.04;    // seconds the playhead takes to close most of the gap to the finger
constexpr double kHoldTime = 0.001;    // closer than this to the finger the platter counts as held still
constexpr double kFollowTime = 0.05;   // seconds the finger's speed is followed after its last move
constexpr double kCrawlSpeed = 0.1;    // a moving finger slower than this holds the playhead
constexpr double kFollowAim = 0.5;     // pitch lock on: finger-move intervals a moving playhead aims behind the finger
constexpr double kStopTime = 0.1;      // seconds with no move after which a finger has stopped
constexpr double kFitTime = 0.06;      // seconds of moves the finger's speed is fitted to
constexpr int kFitMoves = 16;          // at most this many of them
constexpr double kPlatterTime = 0.03;  // with the pitch lock off, the platter's speed eases to the follower's
constexpr double kPlatterStop = 0.02;  // slower than this, the platter counts as stopped
constexpr double kPlatterFade = 1.5;   // times the slowest speed a record is run at, below which it fades out
constexpr int kMoveRing = 256;         // finger moves on their way from the UI to the callback
constexpr int kUnits = 14;             // scheduler units in a profile build (bibby::Profile::kUnits)
constexpr int kSlots = 20;             // stages in a profile build (bibby::ProfSlot)

// ---- engine variants ----

struct Api {
    const char *name = nullptr;
    void *lib = nullptr;
    decltype(&bibby_create) create = nullptr;
    decltype(&bibby_destroy) destroy = nullptr;
    decltype(&bibby_process) process = nullptr;
    decltype(&bibby_seek) seek = nullptr;
    decltype(&bibby_set_deck) setDeck = nullptr;
    decltype(&bibby_set_crisp) setCrisp = nullptr;
    decltype(&bibby_get_stats) getStats = nullptr;
    decltype(&bibby_latency) latency = nullptr;
    decltype(&bibby_fft_size) fftSize = nullptr;
    int (*profile)(bibby_source *, double *, int, int) = nullptr;       // profile builds only
    int (*profileUnits)(bibby_source *, double *, int, int) = nullptr;  // profile builds only
    double (*fftNs)(int, int, int) = nullptr;
};

// Keep in step with the bibby_variant() lines in CMakeLists.txt. "before" is only in test builds, and the
// list shown leaves it out when it's missing.
const char *const kVariants[] = {"fine", "profile", "before"};
constexpr int kVariantCount = (int)(sizeof kVariants / sizeof kVariants[0]);
Api gApis[kVariantCount];

template <class T> bool bind(void *lib, const char *symbol, T &to)
{
    to = reinterpret_cast<T>(dlsym(lib, symbol));
    return to != nullptr;
}

const Api *api(int index)
{
    if (index < 0 || index >= kVariantCount) return nullptr;
    Api &a = gApis[index];
    if (a.lib) return &a;
    const std::string file = std::string("libbibby_") + kVariants[index] + ".so";
    void *lib = dlopen(file.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!lib) return nullptr;
    bool ok = bind(lib, "bibby_create", a.create) && bind(lib, "bibby_destroy", a.destroy) &&
              bind(lib, "bibby_process", a.process) && bind(lib, "bibby_seek", a.seek) &&
              bind(lib, "bibby_set_deck", a.setDeck) && bind(lib, "bibby_set_crisp", a.setCrisp) &&
              bind(lib, "bibby_get_stats", a.getStats) && bind(lib, "bibby_latency", a.latency) &&
              bind(lib, "bibby_fft_size", a.fftSize) && bind(lib, "bibby_x_fft_ns", a.fftNs);
    if (!ok) {
        dlclose(lib);
        return nullptr;
    }
    bind(lib, "bibby_profile_read", a.profile);
    bind(lib, "bibby_profile_units", a.profileUnits);
    a.name = kVariants[index];
    a.lib = lib;
    return &a;
}

// ---- tracks ----

struct Track {
    int rate = 0;
    int channels = 0;
    std::vector<float> l, r;
    std::vector<float> peaks;  // largest absolute sample of each kBucket samples, both channels
    int64_t length() const { return (int64_t)l.size(); }
};

// What a fill callback reads: a track, from an offset, wrapping around at the end (hidden copies and the bench),
// or silent outside it (the audible engine, which loops by seeking)
struct Reader {
    const Track *track = nullptr;
    int64_t offset = 0;
    bool wrap = false;
};

void fill(void *user, int64_t pos, int frames, float **ch)
{
    const Reader &rd = *static_cast<const Reader *>(user);
    const Track &t = *rd.track;
    const int n = frames < 0 ? -frames : frames, step = frames < 0 ? -1 : 1;
    const int64_t size = t.length();
    pos += rd.offset;
    if (!rd.wrap && pos >= 0 && pos + (int64_t)step * (n - 1) >= 0 && pos < size &&
        pos + (int64_t)step * (n - 1) < size) {
        if (step > 0) {
            std::memcpy(ch[0], &t.l[(size_t)pos], sizeof(float) * (size_t)n);
            std::memcpy(ch[1], &t.r[(size_t)pos], sizeof(float) * (size_t)n);
            return;
        }
    }
    for (int i = 0; i < n; i++) {
        int64_t p = pos + (int64_t)i * step;
        if (rd.wrap && size > 0) p = ((p % size) + size) % size;
        const bool ok = p >= 0 && p < size;
        ch[0][i] = ok ? t.l[(size_t)p] : 0.f;
        ch[1][i] = ok ? t.r[(size_t)p] : 0.f;
    }
}

double threadCpuUs()
{
    timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (double)t.tv_sec * 1e6 + (double)t.tv_nsec / 1e3;
}

double nowUs()
{ return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// ---- live decks ----

struct Deck {
    Track track;
    Reader readers[kMaxCopies];
    bibby_source *sources[kMaxCopies] = {};
    int copies = 0;  // engines running, 0 when the deck has no track

    // From the UI
    std::atomic<double> speed{1}, pitch{0}, formant{0}, crisp{0}, gain{0.7};
    std::atomic<bool> pitchLock{true}, formantHold{false}, playing{false};
    std::atomic<double> seekRequest{-1};  // input position, or -1
    // Finger moves with the time they happened (seconds, steady clock), the UI writing and the callback reading
    struct Move {
        double position = 0, slack = 0, at = 0;
        bool end = false;  // the finger let go
    };
    Move moves[kMoveRing];
    std::atomic<uint32_t> movesWritten{0}, movesRead{0};
    std::atomic<double> downbeat{0}, bpm{0};  // bpm 0: not known

    // Owned by the callback
    double position = 0;
    float gate = 0;
    int way = 1;  // the direction last played
    // The scrub follower, as in web/bibby-processor.js
    bool scrubbing = false;
    double scrubTarget = 0, scrubPointer = 0, scrubVelocity = 0, scrubMovedAt = 0, scrubInterval = 1.0 / 60,
           scrubDelay = 0, scrubStillSince = 0, platter = 0;
    int scrubWay = 0;
    bool scrubSettled = true;
    double fitTimes[kFitMoves] = {}, fitTargets[kFitMoves] = {};
    int fitCount = 0, fitNext = 0;

    // For the UI
    std::atomic<double> positionOut{0}, peakOut{0};
    std::atomic<int> latency{0}, fftSize{0};
};

struct Engine {
    Deck decks[kDecks];
    const Api *api = nullptr;
    AAudioStream *stream = nullptr;
    int outRate = 0, burst = 0, capacity = 0;
    bool exclusive = false, lowLatency = false;
    std::vector<float> planar[2], scratch[2];

    std::atomic<bool> startAll{false};  // every deck with a track plays from its downbeat, in the same callback
    std::atomic<int> syncDeck{-1};      // this deck jumps to the bar phase of deck 0

    // For the UI. cpuUs is the callback thread's own CPU time, busyUs the wall time of the same callbacks, so the
    // difference is time spent descheduled or waiting.
    std::atomic<double> busyUs{0}, worstUs{0}, audioUs{0}, cpuUs{0}, worstCpuUs{0}, worstResyncUs{0}, worstSeekUs{0};
    std::atomic<int64_t> callbacks{0}, late{0}, resyncs{0}, stalls{0};
    std::atomic<int64_t> resyncCallbacks{0}, seekCallbacks{0}, over25{0}, over50{0}, over100{0};
    bool seeked = false;  // the callback seeked: a loop, a tap on the overview, a cue
    std::atomic<int64_t> cores[16]{};
    std::atomic<bool> hint{false};
    std::atomic<int> callbackTid{0};
    APerformanceHintSession *session = nullptr;
};

Engine gEngine;

double clampPosition(const Deck &d, double p)
{ return std::min(std::max(p, 0.0), std::max((double)d.track.length() - 1, 0.0)); }

void seekDeck(Engine &e, Deck &d, double p)
{
    e.seeked = true;
    d.position = clampPosition(d, p);
    for (int k = 0; k < d.copies; k++) e.api->seek(d.sources[k], d.position);
}

// The finger's speed: least squares over its moves in the fit time before `now`
void fitLine(Deck &d, double now)
{
    int n = 0;
    double sumT = 0, sumX = 0;
    for (int k = 0; k < d.fitCount; k++) {
        const int i = (d.fitNext - 1 - k + kFitMoves) % kFitMoves;
        if (now - d.fitTimes[i] > kFitTime) break;
        n++;
        sumT += d.fitTimes[i];
        sumX += d.fitTargets[i];
    }
    if (n == 0) {
        d.scrubVelocity = 0;
        return;
    }
    const double meanT = sumT / n, meanX = sumX / n;
    double tt = 0, tx = 0;
    for (int k = 0; k < n; k++) {
        const int i = (d.fitNext - 1 - k + kFitMoves) % kFitMoves;
        tt += (d.fitTimes[i] - meanT) * (d.fitTimes[i] - meanT);
        tx += (d.fitTimes[i] - meanT) * (d.fitTargets[i] - meanX);
    }
    const double limit = kMaxSpeed * d.track.rate;
    // Moves less than a millisecond apart give no speed
    d.scrubVelocity = tt > 1e-6 * n ? std::min(std::max(tx / tt, -limit), limit) : 0.0;
}

// One finger move, or the end of the scrub, taken by the callback at `now`
void scrubTo(Deck &d, const Deck::Move &m, double now)
{
    if (m.end) {
        d.scrubbing = false;
        d.scrubVelocity = 0;
        d.scrubWay = 0;
        d.fitCount = 0;
        return;
    }
    const double at = std::min(m.at, now);
    d.scrubDelay = (d.scrubDelay + (now - at)) / 2;
    const bool begins = !d.scrubbing;
    if (begins) d.platter = 0;
    const double target = clampPosition(d, m.position);
    if (target != d.scrubPointer || begins) {
        d.scrubStillSince = at;
        d.scrubSettled = begins;
    }
    d.scrubPointer = target;
    const double before = d.scrubTarget;
    if (begins) d.scrubTarget = target;
    else if (target > d.scrubTarget + m.slack) d.scrubTarget = target - m.slack;
    else if (target < d.scrubTarget - m.slack) d.scrubTarget = target + m.slack;
    if (!begins && d.scrubTarget != before) d.scrubWay = d.scrubTarget > before ? 1 : -1;
    // A move long after the last one starts over from rest
    if (begins || at - d.scrubMovedAt > kFollowTime) d.fitCount = 0;
    if (d.fitCount > 0) d.scrubInterval = (d.scrubInterval + std::max(at - d.scrubMovedAt, 0.0)) / 2;
    d.scrubMovedAt = at;
    d.fitTimes[d.fitNext] = at;
    d.fitTargets[d.fitNext] = d.scrubTarget;
    d.fitNext = (d.fitNext + 1) % kFitMoves;
    d.fitCount = std::min(d.fitCount + 1, kFitMoves);
    d.scrubbing = true;
    fitLine(d, at);
}

// One engine call of up to kQuantum frames for one deck, added to the interleaved mix
void renderDeck(Engine &e, Deck &d, float *mix, int n)
{
    if (d.copies == 0) return;
    const Api &a = *e.api;
    const double length = (double)d.track.length();
    const double inRate = d.track.rate;

    const double requested = d.seekRequest.exchange(-1);
    if (requested >= 0) seekDeck(e, d, requested);

    // The finger has to move more than `slack` samples (about a pixel) before the target follows, so a wobble of
    // the hand cannot flip the direction.
    const double now = nowUs() / 1e6;
    for (uint32_t r = d.movesRead.load(std::memory_order_relaxed), w = d.movesWritten.load(std::memory_order_acquire);
         r != w; r++) {
        scrubTo(d, d.moves[r % kMoveRing], now);
        d.movesRead.store(r + 1, std::memory_order_release);
    }
    const bool scrubbing = d.scrubbing;
    const bool running = d.playing.load() || scrubbing;
    if (!running && d.gate <= 0) return;

    double speed = d.speed.load();
    bool pitchLock = d.pitchLock.load();
    float level = running ? 1.f : 0.f;
    bool waiting = false;  // a record too slow to run: the engine waits and the output is silent
    if (scrubbing) {
        // The finger's own speed carries the playhead while it moves, and the gap closes in kScrubTime. The
        // playhead aims at where the finger is, never ahead of it.
        const double late = d.scrubInterval + d.scrubDelay + (double)n / e.outRate;
        const double since = now - d.scrubMovedAt;
        const bool following =
            !d.scrubSettled && d.scrubVelocity != 0 && since <= std::min(late, kFollowTime + d.scrubDelay);
        if (!following) d.scrubVelocity = 0;
        // A finger still for kStopTime has stopped, and the playhead goes to exactly where it is
        const bool stopped = !following && now - d.scrubStillSince >= kStopTime;
        // With the pitch lock on the sound replays the playhead's path a latency late (Bibby's follow mode), so the
        // playhead never passes the finger's last position, and aims a little behind a moving finger so that it
        // rarely reaches it between moves and stops and goes
        const double lag = pitchLock && following ? d.scrubVelocity * late * kFollowAim : 0;
        const double gap = clampPosition(d, stopped ? d.scrubPointer : d.scrubTarget - lag) - d.position;
        const double time = std::max(kScrubTime, (double)n / e.outRate);
        double pulled = std::min(std::max(d.scrubVelocity / inRate + gap / (inRate * time), -kMaxSpeed), kMaxSpeed);
        if (pitchLock) {
            // No faster than lands exactly on the finger within this block
            const double last = clampPosition(d, stopped ? d.scrubPointer : d.scrubTarget);
            const double room = (last - d.position) / (inRate * n / e.outRate);
            pulled = pulled > 0 ? std::min(pulled, std::max(room, 0.0)) : std::max(pulled, std::min(room, 0.0));
        }
        // Past the finger in the way it moves, the playhead slows down to a hold rather than turn back
        const bool passed = !stopped && d.scrubWay != 0 && (pulled > 0 ? 1 : pulled < 0 ? -1 : 0) == -d.scrubWay;
        // Once the finger stops after moving, the playhead has to end up exactly there. With the pitch lock on it
        // glides the rest of the way, to the last half sample, and the sound follows it there. A record restarts there
        // if it stopped off the finger: one fade, where the record is silent anyway.
        const bool near = std::fabs(gap) < (pitchLock && stopped ? 0.5 : kHoldTime * inRate);
        if (stopped && !d.scrubSettled) {
            if (!pitchLock && !near) seekDeck(e, d, d.scrubPointer);
            d.scrubTarget = d.scrubPointer;
            d.scrubSettled = true;
            d.fitCount = 0;
            speed = pitchLock && !near ? pulled : 0;
        } else if ((following ? std::fabs(pulled) < kCrawlSpeed : near) || passed) {
            // Held still. With the pitch lock on, the engine freezes and keeps sounding the slice under the
            // playhead. With it off the deck is a record, and a held record is silent.
            speed = 0;
        } else {
            speed = pulled;
        }
        level = 1.f;
        if (!pitchLock) {
            // A record: its speed is heard as pitch, so the platter has weight and eases to the follower's speed.
            // Below the slowest speed Bibby plays a record at without stretching it, it fades out and then waits.
            if (d.scrubSettled && speed == 0) d.platter = 0;
            d.platter += (speed - d.platter) * (1 - std::exp(-(double)n / e.outRate / kPlatterTime));
            const double slowest =
                std::max(kPlatterStop, 1 / (8 * std::pow(2.0, d.pitch.load() / 12) * (inRate / e.outRate)));
            const bool slow = std::fabs(d.platter) < slowest;
            const int sign = d.platter > 0 ? 1 : d.platter < 0 ? -1 : d.way;
            speed = slow ? sign * slowest : d.platter;
            level = std::fabs(d.platter) < slowest * kPlatterFade ? 0.f : 1.f;
            waiting = slow && d.gate == 0;
        }
    }
    if (waiting) return;
    if (speed != 0) d.way = speed > 0 ? 1 : -1;
    for (int k = 0; k < d.copies; k++) {
        a.setDeck(d.sources[k], speed, pitchLock, d.pitch.load(), d.formantHold.load(), d.formant.load());
        a.setCrisp(d.sources[k], d.crisp.load());
    }
    float *out[2] = {e.planar[0].data(), e.planar[1].data()};
    d.position = a.process(d.sources[0], out, n);
    float *spare[2] = {e.scratch[0].data(), e.scratch[1].data()};
    for (int k = 1; k < d.copies; k++) a.process(d.sources[k], spare, n);  // load only, not heard

    const float step = 1.f / (0.005f * (float)e.outRate);  // 5 ms fades for play, pause and a held platter
    const float gain = (float)d.gain.load();
    float gate = d.gate, peak = 0;
    for (int i = 0; i < n; i++) {
        gate += std::min(std::max(level - gate, -step), step);
        const float l = out[0][i] * gate * gain, r = out[1][i] * gate * gain;
        mix[2 * i] += l;
        mix[2 * i + 1] += r;
        peak = std::max(peak, std::max(std::fabs(l), std::fabs(r)));
    }
    d.gate = gate;
    if (peak > d.peakOut.load()) d.peakOut = peak;

    if (!scrubbing && d.playing.load()) {
        // The end is where the sound reaches it: the playhead gets there a latency earlier with the pitch lock on
        bibby_stats stats{};
        stats.struct_size = (int)sizeof stats;
        a.getStats(d.sources[0], &stats);
        const double heard = d.position + stats.heard;
        const bool past = speed > 0 ? heard >= length : speed < 0 && heard <= 0;
        if (past) seekDeck(e, d, speed > 0 ? 0 : length - 1);  // loops
    }
}

// Samples per bar (four beats) of a deck, or 0 when its tempo is not known
double barLength(const Deck &d)
{
    const double bpm = d.bpm.load();
    return bpm > 0 ? 4 * 60.0 / bpm * d.track.rate : 0.0;
}

void beatControls(Engine &e)
{
    if (e.startAll.exchange(false)) {
        for (Deck &d : e.decks)
            if (d.copies > 0) {
                seekDeck(e, d, d.downbeat.load());
                d.playing = true;
            }
    }
    const int s = e.syncDeck.exchange(-1);
    if (s > 0 && s < kDecks) {
        // The synced deck takes deck 0's place in its bar, counted from each deck's own downbeat
        Deck &lead = e.decks[0], &d = e.decks[s];
        const double barLead = barLength(lead), barD = barLength(d);
        if (lead.copies > 0 && d.copies > 0 && barLead > 0 && barD > 0) {
            double phase = std::fmod((lead.position - lead.downbeat.load()) / barLead, 1.0);
            if (phase < 0) phase += 1;
            const double db = d.downbeat.load();
            double bars = std::floor((d.position - db) / barD);
            seekDeck(e, d, db + (bars + phase) * barD);
        }
    }
}

aaudio_data_callback_result_t onAudio(AAudioStream *, void *user, void *audio, int32_t frames)
{
    Engine &e = *static_cast<Engine *>(user);
    const double t0 = nowUs(), c0 = threadCpuUs();
    e.callbackTid = gettid();
    float *dst = static_cast<float *>(audio);
    std::memset(dst, 0, sizeof(float) * 2 * (size_t)frames);
    beatControls(e);
    for (int done = 0; done < frames; done += kQuantum)
        for (Deck &d : e.decks) renderDeck(e, d, dst + 2 * done, std::min<int>(kQuantum, frames - done));

    int64_t resyncs = 0, stalls = 0;
    for (Deck &d : e.decks) {
        d.positionOut = d.position;
        for (int k = 0; k < d.copies; k++) {
            bibby_stats stats;
            stats.struct_size = (int)sizeof stats;
            e.api->getStats(d.sources[k], &stats);
            resyncs += stats.resyncs;
            stalls += stats.stalls;
        }
        if (d.copies > 0) d.latency = e.api->latency(d.sources[0]);
    }
    const bool resynced = resyncs != e.resyncs.load();
    e.resyncs = resyncs;
    e.stalls = stalls;

    const double us = nowUs() - t0, cpu = threadCpuUs() - c0, burstUs = 1e6 * frames / e.outRate;
    e.callbacks++;
    e.busyUs = e.busyUs.load() + us;
    e.cpuUs = e.cpuUs.load() + cpu;
    e.audioUs = e.audioUs.load() + burstUs;
    if (us > e.worstUs.load()) e.worstUs = us;
    if (cpu > e.worstCpuUs.load()) e.worstCpuUs = cpu;
    if (us > burstUs) e.late++;
    e.over25 += us > 0.25 * burstUs;
    e.over50 += us > 0.5 * burstUs;
    e.over100 += us > burstUs;
    if (e.seeked) {
        e.seeked = false;
        e.seekCallbacks++;
        if (us > e.worstSeekUs.load()) e.worstSeekUs = us;
    }
    if (resynced) {
        e.resyncCallbacks++;
        if (us > e.worstResyncUs.load()) e.worstResyncUs = us;
    }
    const int cpuId = sched_getcpu();
    if (cpuId >= 0 && cpuId < 16) e.cores[cpuId]++;
    if (e.hint.load() && e.session) {
        if (__builtin_available(android 33, *))
            APerformanceHint_reportActualWorkDuration(e.session, (int64_t)(us * 1000));
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void resetStats(Engine &e)
{
    e.busyUs = 0;
    e.audioUs = 0;
    e.worstUs = 0;
    e.callbacks = 0;
    e.late = 0;
    e.cpuUs = 0;
    e.worstCpuUs = 0;
    e.worstResyncUs = 0;
    e.worstSeekUs = 0;
    e.seekCallbacks = 0;
    e.resyncCallbacks = 0;
    e.over25 = e.over50 = e.over100 = 0;
    for (auto &c : e.cores) c = 0;
}

void closeEngine(Engine &e)
{
    if (e.stream) {
        AAudioStream_requestStop(e.stream);
        AAudioStream_close(e.stream);  // the callback has returned once this does
        e.stream = nullptr;
    }
    if (e.session) {
        if (__builtin_available(android 33, *)) APerformanceHint_closeSession(e.session);
        e.session = nullptr;
    }
    for (Deck &d : e.decks) {
        for (int k = 0; k < d.copies; k++) e.api->destroy(d.sources[k]);
        d.copies = 0;
    }
}

std::string openEngine(Engine &e, int bursts, int variant, int copies)
{
    closeEngine(e);
    const Api *a = api(variant);
    if (!a)
        return std::string("Couldn't load the ") +
               (variant >= 0 && variant < kVariantCount ? kVariants[variant] : "?") + " engine";
    bool any = false;
    for (const Deck &d : e.decks) any = any || d.track.length() >= 2;
    if (!any) return "no track";
    e.api = a;
    AAudioStreamBuilder *builder = nullptr;
    if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK) return "AAudio isn't available";
    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setChannelCount(builder, 2);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_EXCLUSIVE);
    // The buffer can only grow up to the capacity, which by default is little more than two bursts
    AAudioStreamBuilder_setBufferCapacityInFrames(builder, 16384);
    AAudioStreamBuilder_setDataCallback(builder, onAudio, &e);
    const aaudio_result_t opened = AAudioStreamBuilder_openStream(builder, &e.stream);
    AAudioStreamBuilder_delete(builder);
    if (opened != AAUDIO_OK) {
        e.stream = nullptr;
        return std::string("Couldn't open the audio stream: ") + AAudio_convertResultToText(opened);
    }
    e.outRate = AAudioStream_getSampleRate(e.stream);
    e.burst = AAudioStream_getFramesPerBurst(e.stream);
    e.exclusive = AAudioStream_getSharingMode(e.stream) == AAUDIO_SHARING_MODE_EXCLUSIVE;
    e.lowLatency = AAudioStream_getPerformanceMode(e.stream) == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY;
    AAudioStream_setBufferSizeInFrames(e.stream, std::max(bursts, 1) * e.burst);
    e.capacity = AAudioStream_getBufferCapacityInFrames(e.stream);

    copies = std::min(std::max(copies, 1), kMaxCopies);
    for (Deck &d : e.decks) {
        if (d.track.length() < 2) continue;
        for (int k = 0; k < copies; k++) {
            // Copies read the track from other places, so they don't all do the same work. The engine
            // resamples if the device runs at another rate than the track.
            d.readers[k] = Reader{&d.track, k == 0 ? 0 : (int64_t)(k * 1.7 * d.track.rate) % d.track.length(), k > 0};
            d.sources[k] = a->create(fill, &d.readers[k], 2, d.track.rate, e.outRate, 0.1f, 0, 512);
            if (!d.sources[k]) {
                closeEngine(e);
                return "Couldn't create the engine";
            }
            d.copies = k + 1;
        }
        d.gate = 0;
        d.scrubbing = false;
        d.movesRead = d.movesWritten.load();
        d.seekRequest = -1;
        d.fftSize = a->fftSize(d.sources[0]);
        seekDeck(e, d, d.positionOut.load());
        d.positionOut = d.position;
    }
    // The callback may be asked for more than a burst, and renders at most kQuantum frames at a time
    for (int c = 0; c < 2; c++) {
        e.planar[c].assign(kQuantum, 0.f);
        e.scratch[c].assign(kQuantum, 0.f);
    }
    e.callbackTid = 0;
    e.startAll = false;
    e.syncDeck = -1;
    resetStats(e);
    const aaudio_result_t started = AAudioStream_requestStart(e.stream);
    if (started != AAUDIO_OK) {
        const std::string why = std::string("Couldn't start the audio stream: ") + AAudio_convertResultToText(started);
        closeEngine(e);
        return why;
    }
    return "";
}

Deck *deckAt(int i) { return i >= 0 && i < kDecks ? &gEngine.decks[i] : nullptr; }

// ---- bench ----

struct Scenario {
    double speed, pitch;
    int hold;
    double formant, crisp;
};
const Scenario kScenarios[] = {
    {1, 0, 0, 0, 0},        // unity
    {0.66, 0, 0, 0, 0},     // tempo 0.66
    {0.66, 3, 1, -7, 0.5},  // heavy
};
struct Layout {
    int engines, channels;
};
const Layout kLayouts[] = {{1, 2}, {4, 2}, {12, 2}, {4, 6}};

// Signal for the bench when no track is loaded: kicks, hats and a held chord, 20 s at 44.1 kHz
const Track &synthetic()
{
    static Track t;
    if (t.length() > 0) return t;
    const int sr = 44100, n = sr * 20;
    t.rate = sr;
    t.channels = 2;
    t.l.assign((size_t)n, 0.f);
    t.r.assign((size_t)n, 0.f);
    uint32_t seed = 1;
    float prevNoise = 0;
    const double notes[] = {110, 138.6, 164.8};
    for (int i = 0; i < n; i++) {
        const double s = (double)i / sr;
        const double kt = std::fmod(s, 0.5), ht = std::fmod(s, 0.125);
        const double kick =
            std::sin(2 * M_PI * (50 * kt + 100 * 0.04 * (1 - std::exp(-kt / 0.04)))) * std::exp(-kt / 0.15);
        seed = seed * 1664525u + 1013904223u;
        const float noise = (float)((seed >> 9) / 4194304.0 - 1.0);
        const double hat = (noise - prevNoise) * 0.5 * std::exp(-ht / 0.03);
        prevNoise = noise;
        double chord = 0;
        for (double f : notes)
            for (int h = 1; h <= 8; h++) chord += std::sin(2 * M_PI * f * h * s + 0.3 * std::sin(2 * M_PI * 5 * s)) / h;
        t.l[(size_t)i] = (float)(0.5 * kick + 0.25 * hat + 0.05 * chord);
        t.r[(size_t)i] = (float)(0.5 * kick + 0.2 * hat + 0.06 * chord);
    }
    return t;
}

const Track &benchTrack()
{
    for (const Deck &d : gEngine.decks)
        if (d.track.length() > 0 && !d.track.l.empty()) return d.track;
    return synthetic();
}

// Channels 3 and up are mixes and delays of the stereo track, so a 6-channel engine sees six different signals
struct BenchReader {
    const Track *track = nullptr;
    int channels = 2;
    int64_t offset = 0;
};

void benchFill(void *user, int64_t pos, int frames, float **ch)
{
    const BenchReader &rd = *static_cast<const BenchReader *>(user);
    const Track &t = *rd.track;
    const int64_t size = t.length();
    const int n = frames < 0 ? -frames : frames, step = frames < 0 ? -1 : 1;
    for (int c = 0; c < rd.channels; c++) {
        const int64_t delay = c / 2 * 97;
        const float own = 1.0f - 0.04f * (float)c, cross = c < 2 ? 0.f : 0.2f;
        const std::vector<float> &a = c % 2 ? t.r : t.l, &b = c % 2 ? t.l : t.r;
        for (int i = 0; i < n; i++) {
            int64_t p = pos + rd.offset - delay + (int64_t)i * step;
            p = ((p % size) + size) % size;
            ch[c][i] = a[(size_t)p] * own + b[(size_t)p] * cross;
        }
    }
}

struct BenchSet {
    const Api *a = nullptr;
    std::vector<bibby_source *> s;
    std::vector<BenchReader> readers;
    std::vector<std::vector<float>> buf;
    std::vector<float *> out;
    int channels = 2;
    double outRate = 48000;

    bool open(const Api *api, int scenario, int layout, double rate)
    {
        a = api;
        outRate = rate;
        const Layout &l = kLayouts[std::min(std::max(layout, 0), 3)];
        const Scenario &sc = kScenarios[std::min(std::max(scenario, 0), 2)];
        const Track &t = benchTrack();
        channels = l.channels;
        readers.assign((size_t)l.engines, BenchReader{});
        for (int k = 0; k < l.engines; k++) {
            readers[(size_t)k] = BenchReader{&t, l.channels, (int64_t)(k * 1.37 * t.rate)};
            bibby_source *src = a->create(benchFill, &readers[(size_t)k], l.channels, t.rate, rate, 0.1f, 0, 512);
            if (!src) return false;
            s.push_back(src);
            a->setCrisp(src, sc.crisp);
            a->setDeck(src, sc.speed, 1, sc.pitch, sc.hold, sc.formant);
            a->seek(src, 2.0 * t.rate);
        }
        buf.assign((size_t)l.channels, std::vector<float>(4096));
        out.resize((size_t)l.channels);
        for (int c = 0; c < l.channels; c++) out[(size_t)c] = buf[(size_t)c].data();
        return true;
    }
    void block(int n)
    {
        for (bibby_source *src : s) a->process(src, out.data(), n);
    }
    void profile(double *slots, bool reset)
    {
        std::fill(slots, slots + kSlots, 0.0);
        if (!a->profile) return;
        for (bibby_source *src : s) {
            double one[kSlots] = {};
            a->profile(src, one, kSlots, reset);
            for (int i = 0; i < kSlots; i++) slots[i] += one[i];
        }
    }
    // Per scheduler unit over all engines: mean and slowest run, in us
    void profileUnits(double *mean, double *worst, bool reset)
    {
        std::fill(mean, mean + kUnits, 0.0);
        std::fill(worst, worst + kUnits, 0.0);
        if (!a->profileUnits) return;
        double count[kUnits] = {}, sum[kUnits] = {};
        for (bibby_source *src : s) {
            double one[3 * kUnits] = {};
            a->profileUnits(src, one, 3 * kUnits, reset);
            for (int i = 0; i < kUnits; i++) {
                count[i] += one[3 * i];
                sum[i] += one[3 * i + 1];
                worst[i] = std::max(worst[i], one[3 * i + 2] / 1e3);
            }
        }
        for (int i = 0; i < kUnits; i++) mean[i] = count[i] > 0 ? sum[i] / count[i] / 1e3 : 0.0;
    }
    ~BenchSet()
    {
        for (bibby_source *src : s) a->destroy(src);
    }
};

// Pins the calling thread to the cpus in mask (bit per cpu), 0 for all of them. Returns the old mask.
cpu_set_t pin(int64_t mask)
{
    cpu_set_t old;
    CPU_ZERO(&old);
    sched_getaffinity(0, sizeof old, &old);
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int c = 0; c < 64; c++)
        if (mask == 0 ? c < (int)sysconf(_SC_NPROCESSORS_CONF) : (mask >> c) & 1) CPU_SET(c, &set);
    sched_setaffinity(0, sizeof set, &set);
    return old;
}

// Results of an offline run, in this order
enum BenchOut {
    B_LOAD,         // percent of one core, wall time
    B_CPU,          // percent of one core, thread CPU time
    B_WORST,        // slowest block, us
    B_BLOCK_US,     // one block of audio, us
    B_PRIME_MEAN,   // first block after a seek, mean us
    B_PRIME_WORST,  // and the slowest
    B_LAST_CPU,     // cpu the run ended on
    B_FFT,          // FFT size
    B_OUTSIDE,      // percent of blocks that ran on a cpu outside the chosen ones (the system can move the thread)
    B_STAGES,       // kSlots stage shares, percent of one core (profile builds only, else 0)
    B_P50 = B_STAGES + kSlots,  // block time percentiles over the run, us
    B_P99,
    B_P999,
    B_UNITS,  // kUnits mean run times, us, then kUnits slowest run times (profile builds only)
    B_SIZE = B_UNITS + 2 * kUnits
};

bool benchRun(int variant, int scenario, int layout, int64_t mask, double seconds, int blockFrames, double *res)
{
    std::fill(res, res + B_SIZE, 0.0);
    const Api *a = api(variant);
    if (!a) return false;
    const cpu_set_t old = pin(mask);
    bool ok = false;
    {
        BenchSet set;
        if (set.open(a, scenario, layout, 48000)) {
            const int warm = (int)(48000 / blockFrames);  // one second
            for (int i = 0; i < warm; i++) set.block(blockFrames);
            double ignore[kSlots];
            set.profile(ignore, true);
            double unitMean[kUnits], unitWorst[kUnits];
            set.profileUnits(unitMean, unitWorst, true);
            const int blocks = std::max(1, (int)(seconds * 48000 / blockFrames));
            double worst = 0;
            int outside = 0;
            std::vector<double> times((size_t)blocks);
            const double t0 = nowUs(), c0 = threadCpuUs();
            for (int i = 0; i < blocks; i++) {
                const double b0 = nowUs();
                set.block(blockFrames);
                times[(size_t)i] = nowUs() - b0;
                worst = std::max(worst, times[(size_t)i]);
                if (mask != 0 && !((mask >> sched_getcpu()) & 1)) outside++;
            }
            const double wall = nowUs() - t0, cpu = threadCpuUs() - c0;
            const double audioUs = blocks * 1e6 * blockFrames / 48000.0;
            double stages[kSlots];
            set.profile(stages, true);
            set.profileUnits(unitMean, unitWorst, true);
            for (int i = 0; i < kUnits; i++) {
                res[B_UNITS + i] = unitMean[i];
                res[B_UNITS + kUnits + i] = unitWorst[i];
            }
            // Seeks: the first block after one primes the engine, which is the spike a cue or a loop causes
            const Track &t = benchTrack();
            double primeSum = 0, primeWorst = 0;
            const int seeks = 8;
            for (int j = 0; j < seeks; j++) {
                const double to = std::fmod((j * 2.3 + 1) * t.rate, (double)t.length());
                for (bibby_source *src : set.s) a->seek(src, to);
                const double b0 = nowUs();
                set.block(blockFrames);
                const double us = nowUs() - b0;
                primeSum += us;
                primeWorst = std::max(primeWorst, us);
                for (int i = 0; i < 20; i++) set.block(blockFrames);
            }
            res[B_LOAD] = 100 * wall / audioUs;
            res[B_CPU] = 100 * cpu / audioUs;
            res[B_WORST] = worst;
            std::sort(times.begin(), times.end());
            auto pct = [&](double p) { return times[std::min(times.size() - 1, (size_t)(p * (double)times.size()))]; };
            res[B_P50] = pct(0.5);
            res[B_P99] = pct(0.99);
            res[B_P999] = pct(0.999);
            res[B_BLOCK_US] = 1e6 * blockFrames / 48000.0;
            res[B_PRIME_MEAN] = primeSum / seeks;
            res[B_PRIME_WORST] = primeWorst;
            res[B_LAST_CPU] = sched_getcpu();
            res[B_FFT] = a->fftSize(set.s[0]);
            res[B_OUTSIDE] = 100.0 * outside / blocks;
            for (int i = 0; i < kSlots; i++) res[B_STAGES + i] = 100 * stages[i] / 1e3 / audioUs;
            ok = true;
        }
    }
    sched_setaffinity(0, sizeof old, &old);
    return ok;
}

// A run paced like an audio callback: a block every blockFrames / 48 kHz, with a performance hint session, on the
// calling thread. The Java side calls pacedStep once a second and reads the sensors in between.
struct Paced {
    BenchSet *set = nullptr;
    int blockFrames = 96;
    timespec next{};
    APerformanceHintSession *session = nullptr;
};
Paced gPaced;

void pacedEnd()
{
    if (gPaced.session) {
        if (__builtin_available(android 33, *)) APerformanceHint_closeSession(gPaced.session);
        gPaced.session = nullptr;
    }
    delete gPaced.set;
    gPaced.set = nullptr;
}

std::string cpuText()
{
    std::string out;
    const int n = (int)sysconf(_SC_NPROCESSORS_CONF);
    for (int c = 0; c < n; c++) {
        char path[96];
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", c);
        FILE *f = std::fopen(path, "r");
        long khz = -1;
        if (f) {
            if (std::fscanf(f, "%ld", &khz) != 1) khz = -1;
            std::fclose(f);
        }
        out += std::to_string(c) + ":" + std::to_string(khz) + (c + 1 < n ? " " : "");
    }
    return out;
}

}  // namespace

extern "C" {

// ---- variants ----

JNIEXPORT jobjectArray JNICALL Java_app_bibby_bench_Native_variants(JNIEnv *env, jclass)
{
    int count = kVariantCount;
    if (!api(count - 1)) count--;
    jobjectArray names = env->NewObjectArray(count, env->FindClass("java/lang/String"), nullptr);
    for (int i = 0; i < count; i++) {
        const std::string name = std::string(kVariants[i]) + (api(i) ? "" : " (missing)");
        env->SetObjectArrayElement(names, i, env->NewStringUTF(name.c_str()));
    }
    return names;
}

// "cpu:max kHz" for every cpu, from sysfs
JNIEXPORT jstring JNICALL Java_app_bibby_bench_Native_cpus(JNIEnv *env, jclass)
{ return env->NewStringUTF(cpuText().c_str()); }

// Current clock of every cpu in kHz, -1 where it can't be read
JNIEXPORT void JNICALL Java_app_bibby_bench_Native_clocks(JNIEnv *env, jclass, jintArray out)
{
    const jsize n = env->GetArrayLength(out);
    std::vector<jint> v((size_t)n, -1);
    for (jsize c = 0; c < n; c++) {
        char path[96];
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", (int)c);
        FILE *f = std::fopen(path, "r");
        if (!f) continue;
        long khz = -1;
        if (std::fscanf(f, "%ld", &khz) == 1) v[(size_t)c] = (jint)khz;
        std::fclose(f);
    }
    env->SetIntArrayRegion(out, 0, n, v.data());
}

// ---- tracks ----

JNIEXPORT void JNICALL Java_app_bibby_bench_Native_loadBegin(JNIEnv *, jclass, jint deck, jint rate, jint channels)
{
    Deck *d = deckAt(deck);
    if (!d) return;
    closeEngine(gEngine);
    d->track = Track();
    d->track.rate = rate;
    d->track.channels = channels;
    d->positionOut = 0;
    d->downbeat = 0;
    d->playing = false;
}

// PCM straight from the decoder's buffer. encoding is android.media.AudioFormat's: 2 for 16 bit, 4 for float.
JNIEXPORT void JNICALL Java_app_bibby_bench_Native_loadChunk(JNIEnv *env, jclass, jint deck, jobject buffer,
                                                             jint offset, jint bytes, jint encoding)
{
    Deck *d = deckAt(deck);
    if (!d) return;
    Track &t = d->track;
    const auto *base = static_cast<const uint8_t *>(env->GetDirectBufferAddress(buffer));
    if (!base || t.channels < 1) return;
    const int width = encoding == 4 ? 4 : 2;
    const int64_t frames = bytes / (width * t.channels);
    const uint8_t *p = base + offset;
    const size_t at = t.l.size();
    t.l.resize(at + (size_t)frames);
    t.r.resize(at + (size_t)frames);
    for (int64_t i = 0; i < frames; i++) {
        float v[2];
        for (int c = 0; c < 2; c++) {
            const uint8_t *s =
                p + ((size_t)i * (size_t)t.channels + (size_t)std::min(c, t.channels - 1)) * (size_t)width;
            if (width == 4) {
                std::memcpy(&v[c], s, 4);
            } else {
                int16_t x;
                std::memcpy(&x, s, 2);
                v[c] = (float)x * (1.f / 32768.f);
            }
        }
        t.l[at + (size_t)i] = v[0];
        t.r[at + (size_t)i] = v[1];
    }
}

JNIEXPORT jlong JNICALL Java_app_bibby_bench_Native_loadEnd(JNIEnv *, jclass, jint deck)
{
    Deck *d = deckAt(deck);
    if (!d) return 0;
    Track &t = d->track;
    t.peaks.assign((size_t)((t.length() + kBucket - 1) / kBucket), 0.f);
    for (int64_t i = 0; i < t.length(); i++) {
        const float v = std::max(std::fabs(t.l[(size_t)i]), std::fabs(t.r[(size_t)i]));
        float &slot = t.peaks[(size_t)(i / kBucket)];
        slot = std::max(slot, v);
    }
    return t.length();
}

// ---- live ----

JNIEXPORT jstring JNICALL Java_app_bibby_bench_Native_open(JNIEnv *env, jclass, jint bursts, jint variant, jint copies)
{ return env->NewStringUTF(openEngine(gEngine, bursts, variant, copies).c_str()); }

JNIEXPORT void JNICALL Java_app_bibby_bench_Native_close(JNIEnv *, jclass) { closeEngine(gEngine); }

JNIEXPORT void JNICALL Java_app_bibby_bench_Native_set(JNIEnv *, jclass, jint deck, jdouble speed, jboolean pitchLock,
                                                       jdouble pitch, jboolean formantHold, jdouble formant,
                                                       jdouble crisp, jdouble gainDb)
{
    Deck *d = deckAt(deck);
    if (!d) return;
    d->speed = speed;
    d->pitchLock = pitchLock;
    d->pitch = pitch;
    d->formantHold = formantHold;
    d->formant = formant;
    d->crisp = crisp;
    d->gain = std::pow(10.0, gainDb / 20.0);
}

JNIEXPORT void JNICALL Java_app_bibby_bench_Native_play(JNIEnv *, jclass, jint deck, jboolean play)
{
    Deck *d = deckAt(deck);
    if (!d) return;
    if (play) {
        const double length = (double)d->track.length(), position = d->positionOut.load();
        const bool atEnd = d->speed.load() < 0 ? position <= 0 : position >= length - 1;
        if (atEnd) d->seekRequest = d->speed.load() < 0 ? length - 1 : 0;
    }
    d->playing = play;
}

JNIEXPORT void JNICALL Java_app_bibby_bench_Native_seek(JNIEnv *, jclass, jint deck, jdouble position)
{
    if (Deck *d = deckAt(deck)) d->seekRequest = position;
}

// A finger move for the callback, stamped with when it came. A full ring drops the move, never the end.
void sendMove(Deck &d, Deck::Move m)
{
    m.at = nowUs() / 1e6;
    const uint32_t w = d.movesWritten.load(std::memory_order_relaxed);
    if (w - d.movesRead.load(std::memory_order_acquire) >= (uint32_t)kMoveRing - (m.end ? 0u : 1u)) return;
    d.moves[w % kMoveRing] = m;
    d.movesWritten.store(w + 1, std::memory_order_release);
}

JNIEXPORT void JNICALL Java_app_bibby_bench_Native_scrubBegin(JNIEnv *, jclass, jint deck, jdouble position)
{
    if (Deck *d = deckAt(deck)) sendMove(*d, {position, 0, 0, false});
}

JNIEXPORT void JNICALL Java_app_bibby_bench_Native_scrubMove(JNIEnv *, jclass, jint deck, jdouble position,
                                                             jdouble slack)
{
    if (Deck *d = deckAt(deck)) sendMove(*d, {position, slack, 0, false});
}

JNIEXPORT void JNICALL Java_app_bibby_bench_Native_scrubEnd(JNIEnv *, jclass, jint deck)
{
    if (Deck *d = deckAt(deck)) sendMove(*d, {0, 0, 0, true});
}

// Beat grid of a deck: where its first downbeat is, in samples, and its tempo (0 when not known)
JNIEXPORT void JNICALL Java_app_bibby_bench_Native_grid(JNIEnv *, jclass, jint deck, jdouble downbeat, jdouble bpm)
{
    if (Deck *d = deckAt(deck)) {
        d->downbeat = downbeat;
        d->bpm = bpm;
    }
}

// Every deck with a track starts from its downbeat in the same callback
JNIEXPORT void JNICALL Java_app_bibby_bench_Native_playAll(JNIEnv *, jclass) { gEngine.startAll = true; }

// The deck jumps to deck 0's place in the bar
JNIEXPORT void JNICALL Java_app_bibby_bench_Native_sync(JNIEnv *, jclass, jint deck) { gEngine.syncDeck = deck; }

// A performance hint session for the callback thread (Android 13 and up)
JNIEXPORT void JNICALL Java_app_bibby_bench_Native_tune(JNIEnv *, jclass, jboolean hint) { gEngine.hint = hint; }

JNIEXPORT void JNICALL Java_app_bibby_bench_Native_resetStats(JNIEnv *, jclass) { resetStats(gEngine); }

// See the index constants in Native.java. The first three and latency and fft size are the deck's, the rest the
// stream's.
JNIEXPORT void JNICALL Java_app_bibby_bench_Native_state(JNIEnv *env, jclass, jint deck, jdoubleArray result)
{
    Engine &e = gEngine;
    Deck *d = deckAt(deck);
    if (!d) return;
    const bool open = e.stream != nullptr;
    // The session needs the callback's thread id, and creating it takes a binder call, so it happens here
    if (open && e.hint.load() && !e.session && e.callbackTid.load() != 0) {
        if (__builtin_available(android 33, *)) {
            APerformanceHintManager *manager = APerformanceHint_getManager();
            const int32_t tid = e.callbackTid.load();
            if (manager)
                e.session = APerformanceHint_createSession(manager, &tid, 1, (int64_t)(1e9 * e.burst / e.outRate));
        }
    }
    int engines = 0;
    for (const Deck &x : e.decks) engines += x.copies;
    const double audio = e.audioUs.load();
    const double values[] = {
        d->positionOut.load(),
        d->playing.load() ? 1.0 : 0.0,
        d->peakOut.exchange(0),
        (double)d->latency.load(),
        (double)e.resyncs.load(),
        (double)e.stalls.load(),
        (double)d->fftSize.load(),
        audio > 0 ? 100.0 * e.busyUs.load() / audio : 0.0,
        e.worstUs.load(),
        e.outRate > 0 ? 1e6 * e.burst / e.outRate : 0.0,
        (double)e.late.load(),
        (double)e.callbacks.load(),
        open ? (double)AAudioStream_getXRunCount(e.stream) : 0.0,
        (double)e.outRate,
        (double)e.burst,
        open ? (double)AAudioStream_getBufferSizeInFrames(e.stream) : 0.0,
        e.exclusive ? 1.0 : 0.0,
        e.lowLatency ? 1.0 : 0.0,
        audio > 0 ? 100.0 * e.cpuUs.load() / audio : 0.0,
        e.worstCpuUs.load(),
        (double)e.resyncCallbacks.load(),
        e.worstResyncUs.load(),
        (double)e.over25.load(),
        (double)e.over50.load(),
        (double)e.over100.load(),
        e.session ? 1.0 : 0.0,
        (double)e.seekCallbacks.load(),
        e.worstSeekUs.load(),
        (double)e.capacity,
        (double)engines,
        (double)e.cores[0].load(),
        (double)e.cores[1].load(),
        (double)e.cores[2].load(),
        (double)e.cores[3].load(),
        (double)e.cores[4].load(),
        (double)e.cores[5].load(),
        (double)e.cores[6].load(),
        (double)e.cores[7].load(),
        (double)e.cores[8].load(),
        (double)e.cores[9].load(),
        (double)e.cores[10].load(),
        (double)e.cores[11].load(),
        (double)e.cores[12].load(),
        (double)e.cores[13].load(),
        (double)e.cores[14].load(),
        (double)e.cores[15].load(),
    };
    env->SetDoubleArrayRegion(result, 0, (jsize)(sizeof values / sizeof values[0]), values);
}

// The largest sample of each of out.length columns that together cover [from, to), from the stored peaks for
// stretches of a bucket or more and from the samples below that
JNIEXPORT void JNICALL Java_app_bibby_bench_Native_waveform(JNIEnv *env, jclass, jint deck, jdouble from, jdouble to,
                                                            jfloatArray out)
{
    Deck *d = deckAt(deck);
    if (!d) return;
    const Track &t = d->track;
    const jsize columns = env->GetArrayLength(out);
    std::vector<float> result((size_t)columns, 0.f);
    const double perColumn = (to - from) / std::max<jsize>(columns, 1);
    const int64_t length = t.length();
    for (jsize x = 0; x < columns; x++) {
        if (from + (x + 1) * perColumn <= 0 || from + x * perColumn >= (double)length) continue;  // outside the track
        const int64_t first = std::max<int64_t>((int64_t)std::floor(from + x * perColumn), 0);
        const int64_t last =
            std::min<int64_t>(std::max<int64_t>((int64_t)std::ceil(from + (x + 1) * perColumn), first + 1), length);
        float value = 0;
        if (last - first < kBucket) {
            for (int64_t i = first; i < last; i++)
                value = std::max(value, std::max(std::fabs(t.l[(size_t)i]), std::fabs(t.r[(size_t)i])));
        } else {
            const int64_t end = std::min<int64_t>((last + kBucket - 1) / kBucket, (int64_t)t.peaks.size());
            for (int64_t i = first / kBucket; i < end; i++) value = std::max(value, t.peaks[(size_t)i]);
        }
        result[(size_t)x] = value;
    }
    env->SetFloatArrayRegion(out, 0, columns, result.data());
}

// ---- bench ----

// One offline run as fast as the engines go. Fills result (see BenchOut) and returns false if the variant or the
// engines couldn't be made.
JNIEXPORT jboolean JNICALL Java_app_bibby_bench_Native_bench(JNIEnv *env, jclass, jint variant, jint scenario,
                                                             jint layout, jlong mask, jdouble seconds, jint block,
                                                             jdoubleArray result)
{
    double res[B_SIZE];
    const bool ok = benchRun(variant, scenario, layout, mask, seconds, std::max(16, (int)block), res);
    env->SetDoubleArrayRegion(result, 0, B_SIZE, res);
    return ok;
}

// Nanoseconds for a forward and an inverse real FFT of n points in a variant, on the given cpus
JNIEXPORT jdouble JNICALL Java_app_bibby_bench_Native_fftNs(JNIEnv *, jclass, jint variant, jint n, jlong mask)
{
    const Api *a = api(variant);
    if (!a) return -1;
    const cpu_set_t old = pin(mask);
    const double ns = a->fftNs(n, std::max(20, 4000000 / n), 7);
    sched_setaffinity(0, sizeof old, &old);
    return ns;
}

JNIEXPORT jboolean JNICALL Java_app_bibby_bench_Native_pacedBegin(JNIEnv *, jclass, jint variant, jint scenario,
                                                                  jint layout, jint block)
{
    pacedEnd();
    const Api *a = api(variant);
    if (!a) return false;
    gPaced.set = new BenchSet;
    if (!gPaced.set->open(a, scenario, layout, 48000)) {
        pacedEnd();
        return false;
    }
    gPaced.blockFrames = std::max(16, (int)block);
    clock_gettime(CLOCK_MONOTONIC, &gPaced.next);
    if (__builtin_available(android 33, *)) {
        APerformanceHintManager *manager = APerformanceHint_getManager();
        const int32_t tid = gettid();
        if (manager)
            gPaced.session =
                APerformanceHint_createSession(manager, &tid, 1, (int64_t)(1e9 * gPaced.blockFrames / 48000));
    }
    return true;
}

// Runs for `seconds` of paced blocks. Fills out with: load in percent of a core (wall), the same as thread CPU
// time, slowest block in us, blocks that took longer than their own length, blocks whose deadline had passed
// before they started, the cpu it ended on.
JNIEXPORT void JNICALL Java_app_bibby_bench_Native_pacedStep(JNIEnv *env, jclass, jdouble seconds, jdoubleArray out)
{
    double res[6] = {};
    if (gPaced.set) {
        const int n = gPaced.blockFrames;
        const long periodNs = (long)(1e9 * n / 48000);
        const int blocks = std::max(1, (int)(seconds * 48000 / n));
        double busy = 0, worst = 0, slow = 0, missed = 0;
        const double c0 = threadCpuUs();
        for (int i = 0; i < blocks; i++) {
            gPaced.next.tv_nsec += periodNs;
            while (gPaced.next.tv_nsec >= 1000000000L) {
                gPaced.next.tv_nsec -= 1000000000L;
                gPaced.next.tv_sec++;
            }
            timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            const bool behind = now.tv_sec > gPaced.next.tv_sec ||
                                (now.tv_sec == gPaced.next.tv_sec && now.tv_nsec > gPaced.next.tv_nsec);
            if (behind) {
                missed++;
                gPaced.next = now;  // start again from here rather than run blocks back to back
            } else {
                clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &gPaced.next, nullptr);
            }
            const double b0 = nowUs();
            gPaced.set->block(n);
            const double us = nowUs() - b0;
            busy += us;
            worst = std::max(worst, us);
            if (us > 1e6 * n / 48000) slow++;
            if (gPaced.session) {
                if (__builtin_available(android 33, *))
                    APerformanceHint_reportActualWorkDuration(gPaced.session, (int64_t)(us * 1000));
            }
        }
        const double audioUs = blocks * 1e6 * n / 48000;
        res[0] = 100 * busy / audioUs;
        res[1] = 100 * (threadCpuUs() - c0) / audioUs;
        res[2] = worst;
        res[3] = slow;
        res[4] = missed;
        res[5] = sched_getcpu();
    }
    env->SetDoubleArrayRegion(out, 0, 6, res);
}

JNIEXPORT void JNICALL Java_app_bibby_bench_Native_pacedEnd(JNIEnv *, jclass) { pacedEnd(); }

}  // extern "C"
