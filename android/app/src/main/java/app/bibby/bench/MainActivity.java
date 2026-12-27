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

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.BatteryManager;
import android.os.Build;
import android.os.Bundle;
import android.os.PowerManager;
import android.text.Editable;
import android.text.InputType;
import android.text.TextWatcher;
import android.view.Choreographer;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowInsets;
import android.widget.AdapterView;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Spinner;
import android.widget.TextView;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.TreeMap;

/**
 * A crude DJ deck and a bench for the engine. Up to four decks, each loaded with the system file picker, play
 * through the native engine. The controls act on the selected deck. With a track tempo and a target tempo a deck
 * plays at the target, and the downbeat buttons line decks up. The bench runs the engine variants offline and
 * keeps a log that can be shared or saved, so results from many phones can be compared.
 */
public class MainActivity extends Activity implements Choreographer.FrameCallback {
    private static final int PICK = 1, SAVE = 2;
    private static final double ZOOM_SECONDS = 4;
    private static final int[] BURSTS = {1, 2, 4, 8, 16, 32};
    private static final int[] COPIES = {1, 2, 3, 6};
    private static final String[] SCENARIOS = {"unity", "tempo 0.66", "heavy"};
    private static final String[] LAYOUTS = {"1 x 2 ch", "4 x 2 ch", "12 x 2 ch", "4 x 6 ch"};
    private static final double[] SECONDS = {5, 10, 30};
    private static final int[] MINUTES = {1, 5, 10, 20};
    private static final int BLOCK = 96; // frames per offline block, a Pixel's burst at 48 kHz

    /** What the UI keeps for each deck. */
    private static final class DeckUi {
        double speed = 1, pitch, formant, crisp, gain = -3, bpm, downbeat;
        boolean lock = true, hold, limiter;
        // With the pitch lock off the pitch is coupled to the speed like a record's: it moves with the speed from
        // where both were when the lock went off (or the pitch was last set), and when the lock goes back on it stays
        // where it went. `pitch` is the pitch heard, which the slider shows.
        double coupledPitch, coupledSpeed;
        String name = "Empty";
        volatile long length;
        int rate = 44100;
        boolean playing;
    }

    private final DeckUi[] decks = new DeckUi[Native.DECKS];
    private int sel;
    private double targetBpm;
    private final double[] state = new double[Native.STATE_SIZE];
    private TextView file, time, stats, benchOut;
    private Button play;
    private WaveView zoom, overview;
    private SeekBar speed, pitch, formant, crisp, gain;
    private TextView speedLabel, pitchLabel;
    private CheckBox pitchLock, formantHold, limiter, hint;
    private EditText trackBpm, targetBpmField;
    private Spinner deckPick, variant, copies, buffer;
    private Spinner scenario, layout, cores, seconds, minutes;
    private final List<CheckBox> variantBoxes = new ArrayList<>();
    private final List<Button> benchButtons = new ArrayList<>();
    private String[] variantNames;
    private long[] coreMasks;
    private String[] coreNames;
    private double peakHeld, shown;
    private long peakAt, statsAt;
    private boolean overviewDirty, updatingUi;
    private volatile boolean benchBusy, stopSustained;
    private File logFile;

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        for (int i = 0; i < decks.length; i++) decks[i] = new DeckUi();
        variantNames = Native.variants();
        logFile = new File(getFilesDir(), "bench-log.txt");
        readClusters();

        LinearLayout column = new LinearLayout(this);
        column.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(16);
        column.setPadding(pad, pad, pad, pad);

        // ---- deck ----
        LinearLayout top = row(column);
        deckPick = spinner(top, new String[] {"Deck 1", "Deck 2", "Deck 3", "Deck 4"}, 0, this::selectDeck);
        Button open = button(top, "Choose file", v -> startActivityForResult(
                new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("audio/*"), PICK));
        open.setAllCaps(false);
        file = new TextView(this);
        column.addView(file);

        zoom = new WaveView(this, 0xff5ec8a8);
        overview = new WaveView(this, 0xff6b7682);
        column.addView(zoom, new LinearLayout.LayoutParams(-1, dp(150)));
        column.addView(overview, new LinearLayout.LayoutParams(-1, dp(56)));
        scrub(zoom, false);
        scrub(overview, true);

        LinearLayout transport = row(column);
        play = button(transport, "Play", v -> {
            DeckUi d = decks[sel];
            d.playing = !d.playing;
            Native.play(sel, d.playing);
        });
        button(transport, "Cue", v -> Native.seek(sel, decks[sel].downbeat));
        button(transport, "Set downbeat", v -> {
            DeckUi d = decks[sel];
            d.downbeat = heardPosition();
            Native.grid(sel, d.downbeat, d.bpm);
        });
        time = new TextView(this);
        column.addView(time);

        LinearLayout tempo = row(column);
        trackBpm = number(tempo, "Track BPM", text -> {
            decks[sel].bpm = parse(text);
            Native.grid(sel, decks[sel].downbeat, decks[sel].bpm);
            pushAll();
        });
        targetBpmField = number(tempo, "Target BPM", text -> {
            targetBpm = parse(text);
            pushAll();
        });
        LinearLayout beats = row(column);
        button(beats, "Sync to deck 1", v -> Native.sync(sel));
        button(beats, "Play all", v -> {
            for (DeckUi d : decks) d.playing = d.length > 0;
            Native.playAll();
        });

        speed = slider(column, "Speed", -2, 2, 0.01, 1);
        speedLabel = (TextView) column.getChildAt(column.getChildCount() - 2);
        pitch = slider(column, "Pitch", -12, 12, 0.1, 0);
        pitchLabel = (TextView) column.getChildAt(column.getChildCount() - 2);
        formant = slider(column, "Formant", -12, 12, 0.1, 0);
        crisp = slider(column, "Crisp highs", 0, 1, 0.01, 0);
        gain = slider(column, "Gain", -24, 0, 0.5, -3);
        pitchLock = check(column, "Pitch lock (speed changes tempo only)", true);
        formantHold = check(column, "Formant hold", false);
        limiter = check(column, "Limiter", false);
        hint = check(column, "Performance hint", true);

        String[] variantLabels = new String[variantNames.length];
        for (int i = 0; i < variantNames.length; i++) variantLabels[i] = "Engine: " + variantNames[i];
        variant = spinner(column, variantLabels, 0, this::reopen);
        copies = spinner(column, new String[] {"1 engine per deck", "2 engines per deck", "3 engines per deck",
            "6 engines per deck"}, 0, this::reopen);
        buffer = spinner(column, new String[] {"Buffer: 1 burst", "Buffer: 2 bursts", "Buffer: 4 bursts",
            "Buffer: 8 bursts", "Buffer: 16 bursts", "Buffer: 32 bursts"}, 1, this::reopen);

        stats = new TextView(this);
        stats.setTypeface(Typeface.MONOSPACE);
        stats.setOnClickListener(v -> Native.resetStats());
        column.addView(stats);

        // ---- bench ----
        TextView heading = new TextView(this);
        heading.setText("\nBench");
        heading.setTextSize(20);
        column.addView(heading);
        for (int i = 0; i < variantNames.length; i++) {
            CheckBox box = new CheckBox(this);
            box.setText(variantNames[i]);
            box.setChecked(!variantNames[i].startsWith("profile"));
            column.addView(box);
            variantBoxes.add(box);
        }
        scenario = spinner(column, withAll(SCENARIOS, "All scenarios"), 0, null);
        layout = spinner(column, withAll(LAYOUTS, "All layouts"), 1, null);
        cores = spinner(column, coreNames, 0, null);
        seconds = spinner(column, new String[] {"5 s per run", "10 s per run", "30 s per run"}, 1, null);
        LinearLayout runs = row(column);
        benchButtons.add(button(runs, "Run", v -> startBench(this::runBench)));
        benchButtons.add(button(runs, "FFT", v -> startBench(this::runFft)));
        LinearLayout sustain = row(column);
        minutes = spinner(sustain, new String[] {"1 min", "5 min", "10 min", "20 min"}, 1, null);
        benchButtons.add(button(sustain, "Sustained", v -> startBench(this::runSustained)));
        button(sustain, "Stop", v -> stopSustained = true);
        LinearLayout share = row(column);
        button(share, "Share log", v -> shareLog());
        button(share, "Save log", v -> startActivityForResult(new Intent(Intent.ACTION_CREATE_DOCUMENT)
                .addCategory(Intent.CATEGORY_OPENABLE).setType("text/plain")
                .putExtra(Intent.EXTRA_TITLE, "bibby-" + Build.MODEL.replace(' ', '-') + "-" + stamp("yyyyMMdd-HHmm") + ".txt"), SAVE));
        button(share, "Clear log", v -> {
            if (!logFile.delete()) benchOut.setText("Couldn't clear the log");
            else benchOut.setText("Log cleared");
        });
        benchOut = new TextView(this);
        benchOut.setTypeface(Typeface.MONOSPACE);
        benchOut.setTextSize(11);
        column.addView(benchOut);

        ScrollView scroll = new ScrollView(this);
        scroll.setClipToPadding(false);
        scroll.addView(column);
        scroll.setOnApplyWindowInsetsListener((view, insets) -> {
            if (Build.VERSION.SDK_INT >= 30) {
                android.graphics.Insets bars = insets.getInsets(WindowInsets.Type.systemBars());
                view.setPadding(0, bars.top, 0, bars.bottom);
            } else {
                view.setPadding(0, insets.getSystemWindowInsetTop(), 0, insets.getSystemWindowInsetBottom());
            }
            return insets;
        });
        setContentView(scroll);
        overview.addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or, ob) -> overviewDirty = true);
        showDeck();
        pushAll();
        onNewIntent(getIntent());
    }

    /** A VIEW intent loads its file, into the deck in the "deck" extra (1 to 4) or deck 1. */
    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        if (intent.getData() == null) return;
        int deck = Math.min(Math.max(intent.getIntExtra("deck", 1) - 1, 0), Native.DECKS - 1);
        load(intent.getData(), deck);
    }

    @Override
    protected void onStart() {
        super.onStart();
        if (anyTrack() && !benchBusy) openStream();
        Choreographer.getInstance().postFrameCallback(this);
    }

    @Override
    protected void onStop() {
        Choreographer.getInstance().removeFrameCallback(this);
        if (anyTrack() && !benchBusy) {
            for (int i = 0; i < decks.length; i++) {
                decks[i].playing = false;
                Native.play(i, false);
            }
            Native.close();
        }
        super.onStop();
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        if (result != RESULT_OK || data == null) return;
        if (request == PICK) load(data.getData(), sel);
        if (request == SAVE) saveLog(data.getData());
    }

    private boolean anyTrack() {
        for (DeckUi d : decks) if (d.length > 0) return true;
        return false;
    }

    private void load(Uri uri, int deck) {
        DeckUi d = decks[deck];
        d.name = "Loading";
        showDeck();
        for (int i = 0; i < decks.length; i++) {
            decks[i].playing = false;
            Native.play(i, false);
        }
        d.length = 0;
        new Thread(() -> {
            String message;
            try {
                d.rate = Decoder.decode(this, uri, deck);
                d.length = Native.loadEnd(deck);
                d.downbeat = 0;
                Native.grid(deck, 0, d.bpm);
                message = uri.getLastPathSegment();
            } catch (IOException e) {
                message = e.getMessage();
            }
            final String shownMessage = message;
            runOnUiThread(() -> {
                d.name = shownMessage;
                overviewDirty = true;
                showDeck();
                if (anyTrack()) openStream();
            });
        }).start();
    }

    private void openStream() {
        String problem = Native.open(BURSTS[buffer.getSelectedItemPosition()], variant.getSelectedItemPosition(),
                COPIES[copies.getSelectedItemPosition()]);
        if (!problem.isEmpty()) file.setText(problem);
        pushAll();
        for (int i = 0; i < decks.length; i++) Native.play(i, decks[i].playing);
    }

    private void reopen(int position) {
        if (anyTrack() && !benchBusy) openStream();
    }

    private void selectDeck(int deck) {
        sel = deck;
        overviewDirty = true;
        showDeck();
    }

    /** Moves the selected deck's settings into the controls. */
    private void showDeck() {
        DeckUi d = decks[sel];
        updatingUi = true;
        file.setText(d.name);
        setValue(speed, d.speed);
        setValue(pitch, d.pitch);
        setValue(formant, d.formant);
        setValue(crisp, d.crisp);
        setValue(gain, d.gain);
        pitchLock.setChecked(d.lock);
        formantHold.setChecked(d.hold);
        limiter.setChecked(d.limiter);
        trackBpm.setText(d.bpm > 0 ? fmt("%.2f", d.bpm) : "");
        updatingUi = false;
        pushAll();
    }

    /** Reads the controls into the selected deck, then sends every deck's settings. */
    private void pushAll() {
        if (speed == null || updatingUi) return;
        DeckUi d = decks[sel];
        d.speed = value(speed);
        d.formant = value(formant);
        d.crisp = value(crisp);
        d.gain = value(gain);
        // Lock off: the coupling starts where the pitch and speed are. Lock on: the pitch stays where it went.
        if (d.lock != pitchLock.isChecked()) couple(d);
        d.lock = pitchLock.isChecked();
        d.hold = formantHold.isChecked();
        d.limiter = limiter.isChecked();
        formant.setEnabled(d.hold);
        boolean byTempo = d.bpm > 0 && targetBpm > 0;
        speed.setEnabled(!byTempo);
        speedLabel.setText(byTempo ? fmt("Speed  %.3f from tempo", targetBpm / d.bpm) : fmt("Speed  %.2f", d.speed));
        for (int i = 0; i < decks.length; i++) {
            DeckUi x = decks[i];
            double s = deckSpeed(x);
            // With the lock off the pitch follows the speed, the tempo target's included. Bibby moves the pitch by
            // the speed itself there, so it is sent without that part.
            if (!x.lock) x.pitch = x.coupledPitch + 12 * (octaves(s) - octaves(x.coupledSpeed));
            Native.set(i, s, x.lock, x.lock ? x.pitch : x.pitch - 12 * octaves(s), x.hold, x.formant, x.crisp,
                    x.limiter, x.gain);
        }
        if (!d.lock) {
            updatingUi = true;
            setValue(pitch, d.pitch);
            updatingUi = false;
            pitchLabel.setText(fmt("Pitch  %.2f", d.pitch));
        }
        Native.tune(hint.isChecked());
    }

    private double deckSpeed(DeckUi d) {
        return d.bpm > 0 && targetBpm > 0 ? targetBpm / d.bpm : d.speed;
    }

    /** Octaves a speed moves the pitch by with the lock off; a speed near 0 must not send it to minus infinity. */
    private static double octaves(double speed) {
        return Math.log(Math.max(Math.abs(speed), 1.0 / 8)) / Math.log(2);
    }

    /** Starts the selected deck's coupling of pitch to speed over from where both are now. */
    private void couple(DeckUi d) {
        d.coupledPitch = d.pitch;
        d.coupledSpeed = deckSpeed(d);
    }

    /** Where the selected deck is as heard: the engine runs ahead of the speaker by its latency. */
    private double heardPosition() {
        DeckUi d = decks[sel];
        double outRate = Math.max(state[Native.RATE], 1);
        double s = d.bpm > 0 && targetBpm > 0 ? targetBpm / d.bpm : d.speed;
        double behind = d.playing ? state[Native.LATENCY] * s * d.rate / outRate : 0;
        return Math.max(0, state[Native.POSITION] - behind);
    }

    // ---- touch: the close-up is a record, the overview a track to jump around in ----

    private void scrub(WaveView view, boolean whole) {
        final double[] origin = new double[2]; // x and position at the touch
        final double[] span = new double[1];
        final boolean[] moved = new boolean[1];
        view.setOnTouchListener((v, event) -> {
            DeckUi d = decks[sel];
            if (d.length == 0) return true;
            final double x = event.getX(), width = v.getWidth();
            final double slack = whole ? d.length / width : span[0] / width;
            // The record moves with the finger, so dragging right goes back in time. The overview jumps to the finger.
            final double target = whole ? Math.min(Math.max(x / width, 0), 1) * d.length
                    : origin[1] - (x - origin[0]) / width * span[0];
            switch (event.getActionMasked()) {
                case MotionEvent.ACTION_DOWN:
                    v.getParent().requestDisallowInterceptTouchEvent(true);
                    origin[0] = x;
                    origin[1] = state[Native.POSITION];
                    span[0] = ZOOM_SECONDS * d.rate;
                    moved[0] = false;
                    if (!whole) Native.scrubBegin(sel, origin[1]);
                    break;
                case MotionEvent.ACTION_MOVE:
                    if (whole && !moved[0]) {
                        if (Math.abs(x - origin[0]) < dp(4)) break;
                        moved[0] = true;
                        Native.scrubBegin(sel, target);
                    }
                    Native.scrubMove(sel, target, slack);
                    break;
                case MotionEvent.ACTION_UP:
                    if (whole && !moved[0]) Native.seek(sel, target);
                    else Native.scrubEnd(sel);
                    break;
                case MotionEvent.ACTION_CANCEL:
                    Native.scrubEnd(sel);
                    break;
                default:
                    break;
            }
            return true;
        });
    }

    // ---- controls ----

    private interface Choice {
        void chosen(int position);
    }

    private interface TextChange {
        void changed(String text);
    }

    private LinearLayout row(LinearLayout parent) {
        LinearLayout row = new LinearLayout(this);
        parent.addView(row);
        return row;
    }

    private Button button(LinearLayout parent, String name, View.OnClickListener click) {
        Button b = new Button(this);
        b.setText(name);
        b.setAllCaps(false);
        b.setOnClickListener(click);
        parent.addView(b);
        return b;
    }

    private Spinner spinner(LinearLayout parent, String[] items, int start, Choice choice) {
        Spinner s = new Spinner(this);
        s.setAdapter(new ArrayAdapter<>(this, android.R.layout.simple_spinner_dropdown_item, items));
        s.setSelection(start);
        if (choice != null) {
            s.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
                private boolean first = true;

                @Override
                public void onItemSelected(AdapterView<?> p, View view, int position, long id) {
                    if (first) { // the spinner reports its starting item once
                        first = false;
                        return;
                    }
                    choice.chosen(position);
                }

                @Override
                public void onNothingSelected(AdapterView<?> p) {}
            });
        }
        parent.addView(s);
        return s;
    }

    private EditText number(LinearLayout parent, String hint, TextChange change) {
        EditText field = new EditText(this);
        field.setHint(hint);
        field.setInputType(InputType.TYPE_CLASS_NUMBER | InputType.TYPE_NUMBER_FLAG_DECIMAL);
        field.setEms(6);
        field.addTextChangedListener(new TextWatcher() {
            @Override
            public void beforeTextChanged(CharSequence s, int a, int b, int c) {}

            @Override
            public void onTextChanged(CharSequence s, int a, int b, int c) {}

            @Override
            public void afterTextChanged(Editable s) {
                if (!updatingUi) change.changed(s.toString());
            }
        });
        parent.addView(field);
        return field;
    }

    private static double parse(String text) {
        try {
            double v = Double.parseDouble(text.trim());
            return v >= 20 && v <= 400 ? v : 0;
        } catch (NumberFormatException e) {
            return 0;
        }
    }

    private SeekBar slider(LinearLayout parent, String name, double min, double max, double step, double start) {
        TextView label = new TextView(this);
        SeekBar bar = new SeekBar(this);
        bar.setMax((int) Math.round((max - min) / step));
        bar.setProgress((int) Math.round((start - min) / step));
        bar.setTag(new double[] {min, step});
        bar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar b, int progress, boolean fromUser) {
                label.setText(fmt("%s  %.2f", name, value(b)));
                // The pitch set by hand: with the lock off, the coupling starts over from here
                if (b == pitch && !updatingUi) {
                    decks[sel].pitch = value(b);
                    couple(decks[sel]);
                }
                pushAll();
            }

            @Override
            public void onStartTrackingTouch(SeekBar b) {}

            @Override
            public void onStopTrackingTouch(SeekBar b) {}
        });
        parent.addView(label);
        parent.addView(bar);
        label.setText(fmt("%s  %.2f", name, start));
        return bar;
    }

    private static double value(SeekBar bar) {
        double[] scale = (double[]) bar.getTag();
        return scale[0] + bar.getProgress() * scale[1];
    }

    private static void setValue(SeekBar bar, double v) {
        double[] scale = (double[]) bar.getTag();
        bar.setProgress((int) Math.round((v - scale[0]) / scale[1]));
    }

    private CheckBox check(LinearLayout parent, String name, boolean on) {
        CheckBox box = new CheckBox(this);
        box.setText(name);
        box.setChecked(on);
        box.setOnCheckedChangeListener((b, checked) -> pushAll());
        parent.addView(box);
        return box;
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }

    private static String fmt(String format, Object... args) {
        return String.format(Locale.US, format, args);
    }

    private static String[] withAll(String[] items, String all) {
        String[] out = new String[items.length + 1];
        System.arraycopy(items, 0, out, 0, items.length);
        out[items.length] = all;
        return out;
    }

    // ---- once per frame ----

    @Override
    public void doFrame(long nanos) {
        Choreographer.getInstance().postFrameCallback(this);
        DeckUi d = decks[sel];
        if (d.length == 0) return;
        Native.state(sel, state);
        shown = state[Native.POSITION];
        d.playing = state[Native.PLAYING] != 0;
        play.setText(d.playing ? "Pause" : "Play");
        time.setText(fmt("%s / %s%s", clock(shown, d.rate), clock(d.length, d.rate),
                d.bpm > 0 ? fmt(", bar %.2f", 1 + (shown - d.downbeat) / (4 * 60.0 / d.bpm * d.rate)) : ""));

        final double span = ZOOM_SECONDS * d.rate, from = shown - span / 2;
        Native.waveform(sel, from, shown + span / 2, zoom.columns());
        zoom.setMarker(0.5f);
        int n = 0;
        if (d.bpm > 0) {
            final double beatLen = 60.0 / d.bpm * d.rate;
            float[] ticks = zoom.ticks(64);
            long first = (long) Math.ceil((from - d.downbeat) / beatLen);
            for (long b = first; n < 64; b++) {
                double at = d.downbeat + b * beatLen;
                if (at > from + span) break;
                float f = (float) ((at - from) / span);
                ticks[n++] = b % 4 == 0 ? -(f + 1e-6f) : f;
            }
        }
        zoom.setTickCount(n);
        zoom.invalidate();
        if (overviewDirty && overview.getWidth() > 0) {
            Native.waveform(sel, 0, d.length, overview.columns());
            overviewDirty = false;
        }
        overview.setMarker((float) (shown / d.length));
        overview.invalidate();

        final long now = nanos / 1_000_000;
        if (state[Native.PEAK] >= peakHeld || now - peakAt > 1000) {
            peakHeld = state[Native.PEAK];
            peakAt = now;
        }
        if (now - statsAt > 250) {
            statsAt = now;
            stats.setText(statsText());
        }
    }

    private static String clock(double samples, int rate) {
        double seconds = Math.max(samples, 0) / rate;
        return fmt("%d:%04.1f", (int) (seconds / 60), seconds % 60);
    }

    private String statsText() {
        final double r = state[Native.RATE], burst = state[Native.BURST_US];
        final double db = 20 * Math.log10(peakHeld);
        final double callbacks = Math.max(state[Native.CALLBACKS], 1);
        StringBuilder coreText = new StringBuilder();
        for (int c = 0; c < 16; c++) {
            double share = 100 * state[Native.CORES + c] / callbacks;
            if (share >= 1) coreText.append(fmt(" %d:%.0f%%", c, share));
        }
        return fmt("Peak %s\nFFT %d, latency %.1f ms\nEngines %d, resyncs %d, stalls %d\n\n"
                        + "Stream %d Hz, burst %d (%.1f ms), buffer %d of %d\n%s, %s%s\n"
                        + "Load %.1f%% wall, %.1f%% cpu\nWorst callback %.0f us wall, %.0f cpu\n"
                        + "Over a quarter, half, whole burst: %d, %d, %d of %d\n"
                        + "With a resync: %d, worst %.0f us\nWith a seek: %d, worst %.0f us\nCores:%s\nUnderruns %d",
                peakHeld > 0 ? fmt("%.1f dBFS", db) : "silent", (int) state[Native.FFT],
                r > 0 ? 1000 * state[Native.LATENCY] / r : 0, (int) state[Native.ENGINES], (long) state[Native.RESYNCS],
                (long) state[Native.STALLS], (int) r, (int) state[Native.BURST], burst / 1000, (int) state[Native.BUFFER],
                (int) state[Native.CAPACITY], state[Native.EXCLUSIVE] != 0 ? "exclusive" : "shared",
                state[Native.LOW_LATENCY] != 0 ? "low latency" : "normal", state[Native.HINT] != 0 ? ", hint on" : "",
                state[Native.LOAD], state[Native.CPU_LOAD], state[Native.WORST], state[Native.WORST_CPU],
                (long) state[Native.OVER25], (long) state[Native.OVER50], (long) state[Native.OVER100], (long) callbacks,
                (long) state[Native.RESYNC_CALLBACKS], state[Native.WORST_RESYNC], (long) state[Native.SEEK_CALLBACKS],
                state[Native.WORST_SEEK], coreText, (long) state[Native.XRUNS]);
    }

    // ---- bench ----

    /** Groups cpus by their top clock: on a phone that is the little, middle and big cores. */
    private void readClusters() {
        TreeMap<Long, Long> byClock = new TreeMap<>();
        for (String part : Native.cpus().split(" ")) {
            String[] kv = part.split(":");
            if (kv.length != 2) continue;
            try {
                int cpu = Integer.parseInt(kv[0]);
                long khz = Long.parseLong(kv[1]);
                if (cpu < 64) byClock.merge(khz, 1L << cpu, (a, b) -> a | b);
            } catch (NumberFormatException ignored) {
                // skip it
            }
        }
        List<String> names = new ArrayList<>();
        List<Long> masks = new ArrayList<>();
        names.add("Any cpu");
        masks.add(0L);
        if (byClock.size() > 1) {
            for (java.util.Map.Entry<Long, Long> e : byClock.entrySet()) {
                names.add(fmt("cpus %s, %.2f GHz", cpuList(e.getValue()), e.getKey() / 1e6));
                masks.add(e.getValue());
            }
        }
        coreNames = names.toArray(new String[0]);
        coreMasks = new long[masks.size()];
        for (int i = 0; i < coreMasks.length; i++) coreMasks[i] = masks.get(i);
    }

    private static String cpuList(long mask) {
        StringBuilder s = new StringBuilder();
        for (int c = 0; c < 64; c++)
            if ((mask >> c & 1) != 0) s.append(s.length() > 0 ? "," : "").append(c);
        return s.toString();
    }

    private void startBench(Runnable work) {
        if (benchBusy) return;
        benchBusy = true;
        stopSustained = false;
        for (Button b : benchButtons) b.setEnabled(false);
        // The live stream would compete for the cpu
        for (int i = 0; i < decks.length; i++) {
            decks[i].playing = false;
            Native.play(i, false);
        }
        Native.close();
        Thread t = new Thread(() -> {
            try {
                work.run();
            } finally {
                runOnUiThread(() -> {
                    benchBusy = false;
                    for (Button b : benchButtons) b.setEnabled(true);
                    if (anyTrack()) openStream();
                });
            }
        }, "bench");
        t.start();
    }

    private List<Integer> chosenVariants() {
        List<Integer> out = new ArrayList<>();
        for (int i = 0; i < variantBoxes.size(); i++) if (variantBoxes.get(i).isChecked()) out.add(i);
        return out;
    }

    private static int[] range(int chosen, int count) {
        if (chosen < count) return new int[] {chosen};
        int[] all = new int[count];
        for (int i = 0; i < count; i++) all[i] = i;
        return all;
    }

    private void runBench() {
        final int[] scenarios = range(scenario.getSelectedItemPosition(), SCENARIOS.length);
        final int[] layouts = range(layout.getSelectedItemPosition(), LAYOUTS.length);
        final int core = cores.getSelectedItemPosition();
        final double secs = SECONDS[seconds.getSelectedItemPosition()];
        final String track = benchTrackName();
        StringBuilder text = new StringBuilder();
        text.append(fmt("== Run %s, %s, %.0f s per run, %d-frame blocks at 48 kHz, track %s\n", stamp("HH:mm:ss"),
                coreNames[core], secs, BLOCK, track));
        text.append(fmt("%-8s %-10s %-9s %7s %7s %7s %7s %7s %8s %8s %8s\n", "variant", "scenario", "layout", "wall%",
                "cpu%", "p50", "p99", "p99.9", "worst", "prime", "primeMax"));
        show(text);
        StringBuilder json = new StringBuilder();
        double[] res = new double[Native.B_SIZE];
        for (int v : chosenVariants()) {
            for (int sc : scenarios) {
                for (int la : layouts) {
                    boolean ok = Native.bench(v, sc, la, coreMasks[core], secs, BLOCK, res);
                    if (!ok) {
                        text.append(fmt("%-8s %-10s %-9s failed\n", variantNames[v], SCENARIOS[sc], LAYOUTS[la]));
                        continue;
                    }
                    text.append(fmt("%-8s %-10s %-9s %7.2f %7.2f %5.0fus %5.0fus %5.0fus %6.0fus %6.0fus %6.0fus\n",
                            variantNames[v], SCENARIOS[sc], LAYOUTS[la], res[Native.B_LOAD], res[Native.B_CPU],
                            res[Native.B_P50], res[Native.B_P99], res[Native.B_P999], res[Native.B_WORST],
                            res[Native.B_PRIME_MEAN], res[Native.B_PRIME_WORST]));
                    if (res[Native.B_OUTSIDE] > 0)
                        text.append(fmt("  ran outside the chosen cpus in %.0f%% of blocks\n", res[Native.B_OUTSIDE]));
                    StringBuilder stages = new StringBuilder();
                    boolean any = false;
                    for (int s = 0; s < Native.STAGE_NAMES.length; s++) {
                        double share = res[Native.B_STAGES + s];
                        any |= share > 0;
                        stages.append(fmt("%s\"%s\":%.4f", s > 0 ? "," : "", Native.STAGE_NAMES[s], share));
                    }
                    if (any) {
                        text.append("  stages, % of a core:");
                        for (int s = 0; s < Native.STAGE_NAMES.length; s++)
                            text.append(fmt(" %s %.2f", Native.STAGE_NAMES[s], res[Native.B_STAGES + s]));
                        text.append('\n');
                        text.append("  scheduler units, mean/slowest us:");
                        final int nu = Native.UNIT_NAMES.length;
                        for (int u = 0; u < nu; u++)
                            text.append(fmt(" %s %.0f/%.0f", Native.UNIT_NAMES[u], res[Native.B_UNITS + u],
                                    res[Native.B_UNITS + nu + u]));
                        text.append('\n');
                    }
                    json.append(fmt("json {\"kind\":\"bench\",\"variant\":\"%s\",\"scenario\":\"%s\",\"layout\":\"%s\","
                                    + "\"cpus\":\"%s\",\"seconds\":%.0f,\"block\":%d,\"track\":\"%s\",\"wall\":%.3f,"
                                    + "\"cpu\":%.3f,\"p50_us\":%.0f,\"p99_us\":%.0f,\"p999_us\":%.0f,\"worst_us\":%.0f,"
                                    + "\"prime_us\":%.0f,\"prime_max_us\":%.0f,\"last_cpu\":%d,\"outside_pct\":%.1f,\"fft\":%d%s}\n",
                            variantNames[v], SCENARIOS[sc], LAYOUTS[la], coreNames[core], secs, BLOCK, track,
                            res[Native.B_LOAD], res[Native.B_CPU], res[Native.B_P50], res[Native.B_P99], res[Native.B_P999],
                            res[Native.B_WORST], res[Native.B_PRIME_MEAN], res[Native.B_PRIME_WORST],
                            (int) res[Native.B_LAST_CPU], res[Native.B_OUTSIDE],
                            (int) res[Native.B_FFT],
                            any ? ",\"stages\":{" + stages + "}" : ""));
                    show(text);
                }
            }
        }
        log(text + json.toString());
    }

    private void runFft() {
        final int core = cores.getSelectedItemPosition();
        StringBuilder text = new StringBuilder();
        text.append(fmt("== FFT %s, %s, forward + inverse real FFT\n", stamp("HH:mm:ss"), coreNames[core]));
        StringBuilder json = new StringBuilder();
        for (int v : chosenVariants()) {
            for (int n : new int[] {1024, 4096}) {
                double ns = Native.fftNs(v, n, coreMasks[core]);
                text.append(fmt("%-8s %5d points %9.0f ns\n", variantNames[v], n, ns));
                json.append(fmt("json {\"kind\":\"fft\",\"variant\":\"%s\",\"n\":%d,\"cpus\":\"%s\",\"ns\":%.0f}\n",
                        variantNames[v], n, coreNames[core], ns));
                show(text);
            }
        }
        log(text + json.toString());
    }

    private void runSustained() {
        List<Integer> chosen = chosenVariants();
        if (chosen.isEmpty()) return;
        final int v = chosen.get(0);
        final int sc = Math.min(scenario.getSelectedItemPosition(), SCENARIOS.length - 1);
        final int la = Math.min(layout.getSelectedItemPosition(), LAYOUTS.length - 1);
        final int mins = MINUTES[minutes.getSelectedItemPosition()];
        StringBuilder text = new StringBuilder();
        text.append(fmt("== Sustained %s, %s, %s, %s, %d min paced like a %d-frame callback, track %s\n",
                stamp("HH:mm:ss"), variantNames[v], SCENARIOS[sc], LAYOUTS[la], mins, BLOCK, benchTrackName()));
        text.append(fmt("%5s %6s %6s %7s %5s %6s %7s %6s %6s %4s %3s  %s\n", "s", "wall%", "cpu%", "worst", "slow",
                "missed", "mA", "mW", "temp", "thrm", "on", "clocks MHz"));
        show(text);
        if (!Native.pacedBegin(v, sc, la, BLOCK)) {
            text.append("couldn't start\n");
            log(text.toString());
            return;
        }
        BatteryManager battery = (BatteryManager) getSystemService(Context.BATTERY_SERVICE);
        PowerManager power = (PowerManager) getSystemService(Context.POWER_SERVICE);
        int cpuCount = Runtime.getRuntime().availableProcessors();
        int[] clocks = new int[Math.max(cpuCount, 1)];
        double[] step = new double[6];
        StringBuilder json = new StringBuilder();
        double sumLoad = 0, sumPower = 0, worst = 0;
        long slow = 0, missed = 0;
        int samples = 0, powerSamples = 0;
        double temp0 = Double.NaN, temp = Double.NaN;
        for (int s = 1; s <= mins * 60 && !stopSustained; s++) {
            Native.pacedStep(1.0, step);
            Intent b = registerReceiver(null, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
            int mv = b != null ? b.getIntExtra(BatteryManager.EXTRA_VOLTAGE, 0) : 0;
            temp = b != null ? b.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 0) / 10.0 : Double.NaN;
            if (Double.isNaN(temp0)) temp0 = temp;
            // Its sign differs between phones, so the size is what counts. Microamps by the docs, milliamps on Samsung and some others. A running phone draws well over 20 mA.
            double ma = battery != null ? Math.abs(battery.getIntProperty(BatteryManager.BATTERY_PROPERTY_CURRENT_NOW)) : 0;
            if (ma >= 20000) ma /= 1000;
            double mw = ma * mv / 1000.0;
            int thermal = Build.VERSION.SDK_INT >= 29 && power != null ? power.getCurrentThermalStatus() : -1;
            Native.clocks(clocks);
            StringBuilder clockText = new StringBuilder();
            for (int c = 0; c < clocks.length; c++) clockText.append(c > 0 ? "," : "").append(clocks[c] / 1000);
            sumLoad += step[0];
            worst = Math.max(worst, step[2]);
            slow += (long) step[3];
            missed += (long) step[4];
            samples++;
            if (mw > 0) {
                sumPower += mw;
                powerSamples++;
            }
            json.append(fmt("json {\"kind\":\"sustained\",\"t\":%d,\"wall\":%.3f,\"cpu\":%.3f,\"worst_us\":%.0f,"
                            + "\"slow\":%d,\"missed\":%d,\"ma\":%.0f,\"mv\":%d,\"temp_c\":%.1f,\"thermal\":%d,"
                            + "\"on_cpu\":%d,\"clocks_mhz\":[%s]}\n",
                    s, step[0], step[1], step[2], (long) step[3], (long) step[4], ma, mv, temp, thermal, (int) step[5],
                    clockText));
            if (s % 10 == 0 || s == 1) {
                text.append(fmt("%5d %6.2f %6.2f %5.0fus %5d %6d %7.0f %6.0f %6.1f %4d %3d  %s\n", s, step[0], step[1],
                        step[2], (long) step[3], (long) step[4], ma, mw, temp, thermal, (int) step[5], clockText));
                show(text);
            }
        }
        Native.pacedEnd();
        text.append(fmt("mean load %.2f%%, worst block %.0f us, slow blocks %d, missed deadlines %d, "
                        + "mean %.0f mW (whole phone, screen included), battery %.1f to %.1f C%s\n",
                sumLoad / Math.max(samples, 1), worst, slow, missed, sumPower / Math.max(powerSamples, 1), temp0, temp,
                stopSustained ? ", stopped early" : ""));
        log(text + json.toString());
    }

    private String benchTrackName() {
        for (DeckUi d : decks) if (d.length > 0) return d.name.replace('"', '\'');
        return "synthetic";
    }

    private void show(CharSequence text) {
        final String copy = text.toString();
        runOnUiThread(() -> benchOut.setText(copy));
    }

    // ---- log ----

    private static String stamp(String pattern) {
        return new SimpleDateFormat(pattern, Locale.US).format(new Date());
    }

    private String deviceText() {
        StringBuilder s = new StringBuilder();
        s.append("Bibby bench log\n");
        s.append(fmt("app %s (%s)\n", BuildConfig.VERSION_NAME, BuildConfig.GIT));
        s.append(fmt("device %s %s", Build.MANUFACTURER, Build.MODEL));
        if (Build.VERSION.SDK_INT >= 31) s.append(fmt(", SoC %s %s", Build.SOC_MANUFACTURER, Build.SOC_MODEL));
        s.append(fmt("\nAndroid %s (API %d), %s, app running as %s\n", Build.VERSION.RELEASE, Build.VERSION.SDK_INT,
                String.join(",", Build.SUPPORTED_ABIS), System.getProperty("os.arch")));
        s.append("cpus (max kHz) ").append(Native.cpus()).append('\n');
        s.append("variants ").append(String.join(", ", variantNames)).append("\n\n");
        return s.toString();
    }

    private synchronized void log(String entry) {
        try {
            boolean fresh = !logFile.exists() || logFile.length() == 0;
            try (OutputStream out = new FileOutputStream(logFile, true)) {
                if (fresh) out.write(deviceText().getBytes(StandardCharsets.UTF_8));
                out.write((entry + "\n").getBytes(StandardCharsets.UTF_8));
            }
        } catch (IOException e) {
            show("Couldn't write the log: " + e.getMessage());
        }
    }

    private String readLog() {
        try {
            if (!logFile.exists()) return deviceText();
            return new String(Files.readAllBytes(logFile.toPath()), StandardCharsets.UTF_8);
        } catch (IOException e) {
            return deviceText();
        }
    }

    private void shareLog() {
        Intent send = new Intent(Intent.ACTION_SEND).setType("text/plain")
                .putExtra(Intent.EXTRA_SUBJECT, "Bibby bench, " + Build.MODEL)
                .putExtra(Intent.EXTRA_TEXT, readLog());
        startActivity(Intent.createChooser(send, "Share log"));
    }

    private void saveLog(Uri uri) {
        try (OutputStream out = getContentResolver().openOutputStream(uri)) {
            if (out == null) throw new IOException("no file");
            out.write(readLog().getBytes(StandardCharsets.UTF_8));
            benchOut.setText("Log saved");
        } catch (IOException e) {
            benchOut.setText("Couldn't save the log: " + e.getMessage());
        }
    }
}
