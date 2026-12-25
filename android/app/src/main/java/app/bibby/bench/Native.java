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

package app.bibby.bench;

import java.nio.ByteBuffer;

/**
 * The engines, the decks and the audio stream, in src/main/cpp/bench_jni.cpp. Positions are in samples of the
 * deck's track. Variants are indices into {@link #variants()}.
 */
final class Native {
    static {
        System.loadLibrary("bibbybench");
    }

    private Native() {}

    static final int DECKS = 4;

    /** Engine variants in the APK. A name ends in " (missing)" if its library didn't load. */
    static native String[] variants();

    /** "cpu:max kHz" for every cpu. */
    static native String cpus();

    /** Current clock of every cpu in kHz, -1 where it can't be read. */
    static native void clocks(int[] out);

    /** Starts a new track on a deck. Closes the stream. */
    static native void loadBegin(int deck, int rate, int channels);

    /** Appends decoded audio. encoding is AudioFormat.ENCODING_PCM_16BIT or ENCODING_PCM_FLOAT. */
    static native void loadChunk(int deck, ByteBuffer pcm, int offset, int bytes, int encoding);

    /** Returns the length of the deck's track in samples. */
    static native long loadEnd(int deck);

    /**
     * Opens the audio stream with every deck that has a track, each where it last was. copies is the engines per
     * deck, the audible one included. Returns an empty string, or why it couldn't.
     */
    static native String open(int bursts, int variant, int copies);

    static native void close();

    static native void set(int deck, double speed, boolean pitchLock, double pitch, boolean formantHold,
            double formant, double crisp, boolean limiter, double gainDb);

    static native void play(int deck, boolean play);

    static native void seek(int deck, double position);

    static native void scrubBegin(int deck, double position);

    static native void scrubMove(int deck, double position, double slack);

    static native void scrubEnd(int deck);

    /** The deck's first downbeat in samples, and its tempo, 0 if not known. */
    static native void grid(int deck, double downbeat, double bpm);

    /** Every deck with a track starts from its downbeat. */
    static native void playAll();

    /** The deck jumps to deck 1's place in the bar. */
    static native void sync(int deck);

    /** Report the callback's work to the system's performance hint, which puts the thread on a fast core. */
    static native void tune(boolean hint);

    static native void resetStats();

    /** Indices in {@link #state}. */
    static final int POSITION = 0, PLAYING = 1, PEAK = 2, LATENCY = 3, RESYNCS = 4, STALLS = 5, FFT = 6, LOAD = 7,
            WORST = 8, BURST_US = 9, LATE = 10, CALLBACKS = 11, XRUNS = 12, RATE = 13, BURST = 14, BUFFER = 15,
            EXCLUSIVE = 16, LOW_LATENCY = 17, CPU_LOAD = 18, WORST_CPU = 19, RESYNC_CALLBACKS = 20, WORST_RESYNC = 21,
            OVER25 = 22, OVER50 = 23, OVER100 = 24, HINT = 25, SEEK_CALLBACKS = 26, WORST_SEEK = 27, CAPACITY = 28,
            ENGINES = 29, CORES = 30, STATE_SIZE = 46;

    static native void state(int deck, double[] out);

    /** The largest sample of each column of out, with the columns together covering [from, to). */
    static native void waveform(int deck, double from, double to, float[] out);

    // ---- bench ----

    /** Indices in a {@link #bench} result. STAGES is followed by one share per stage, see STAGE_NAMES. */
    static final int B_LOAD = 0, B_CPU = 1, B_WORST = 2, B_BLOCK_US = 3, B_PRIME_MEAN = 4, B_PRIME_WORST = 5,
            B_LAST_CPU = 6, B_FFT = 7, B_OUTSIDE = 8, B_STAGES = 9;

    /** The stages of a profile build, in the order of bibby::ProfSlot in src/source.h. */
    static final String[] STAGE_NAMES = {"call", "begin", "front end", "emit", "analysis", "polar", "peaks",
        "transients", "phase", "crisp highs", "rotate+ola", "low band", "render", "prime", "marks", "grain fir", "band ola", "rot ifft", "fe fft", "fe envelope"};

    /** Block time percentiles, microseconds. */
    static final int B_P50 = B_STAGES + STAGE_NAMES.length, B_P99 = B_P50 + 1, B_P999 = B_P50 + 2;

    /** Scheduler units of a profile build, in the order of Source::unitIndex: mean runs, then slowest runs, us. */
    static final String[] UNIT_NAMES = {"begin", "ana", "polar", "peaks", "trans", "phase", "band", "rot", "pull",
        "prime", "resync", "bandola", "lowsynth", "grains"};
    static final int B_UNITS = B_P50 + 3;

    static final int B_SIZE = B_UNITS + 2 * UNIT_NAMES.length;

    /**
     * One offline run as fast as the engines go, on the cpus in mask (bit per cpu, 0 for any). scenario indexes
     * unity, tempo 0.66, heavy. layout indexes 1x2, 4x2, 12x2 and 4x6 engines x channels.
     */
    static native boolean bench(int variant, int scenario, int layout, long mask, double seconds, int block,
            double[] result);

    /** Nanoseconds for one forward and one inverse real FFT of n points. */
    static native double fftNs(int variant, int n, long mask);

    /** A run paced like an audio callback, with a performance hint session, on the calling thread. */
    static native boolean pacedBegin(int variant, int scenario, int layout, int block);

    /** Load wall %, load cpu %, worst block us, slow blocks, missed deadlines, over the given seconds. */
    static native void pacedStep(double seconds, double[] out);

    static native void pacedEnd();
}
