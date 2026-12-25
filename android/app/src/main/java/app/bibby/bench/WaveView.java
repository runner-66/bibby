/*
 * Copyright 2026 runner-66.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

package app.bibby.bench;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.view.View;

/** A waveform with one peak per pixel column and a playhead. */
final class WaveView extends View {
    private final Paint wave = new Paint();
    private final Paint head = new Paint();
    private final Paint beat = new Paint();
    private final Paint bar = new Paint();
    private float[] ticks = new float[0];
    private int tickCount;
    private float[] peaks = new float[0];
    private float[] lines = new float[0];
    private float marker = -1; // playhead as a fraction of the width, or -1 for none

    WaveView(Context context, int waveColor) {
        super(context);
        wave.setColor(waveColor);
        wave.setStrokeWidth(1f);
        head.setColor(0xffffffff);
        head.setStrokeWidth(2f * context.getResources().getDisplayMetrics().density);
        beat.setColor(0x40ffffff);
        bar.setColor(0xc0ffb74d);
        bar.setStrokeWidth(2f);
        setBackgroundColor(0xff12161b);
    }

    /**
     * Beat lines, as fractions of the width. A negative value is a bar line at minus that fraction. Only the
     * first count are drawn.
     */
    float[] ticks(int capacity) {
        if (ticks.length < capacity) ticks = new float[capacity];
        return ticks;
    }

    void setTickCount(int count) {
        tickCount = count;
    }

    /** One column per pixel of width, so a caller can fill it from the engine. */
    float[] columns() {
        if (peaks.length != getWidth()) {
            peaks = new float[Math.max(getWidth(), 0)];
            lines = new float[peaks.length * 4];
        }
        return peaks;
    }

    void setMarker(float fraction) {
        marker = fraction;
    }

    @Override
    protected void onDraw(Canvas canvas) {
        final int w = Math.min(peaks.length, getWidth()), h = getHeight();
        final float mid = h / 2f, room = h - 8f;
        int n = 0;
        for (int x = 0; x < w; x++) {
            float half = Math.max(Math.min(peaks[x], 1f) * room, peaks[x] > 0 ? 1f : 0f) / 2f;
            if (half <= 0) continue;
            lines[n++] = x + 0.5f;
            lines[n++] = mid - half;
            lines[n++] = x + 0.5f;
            lines[n++] = mid + half;
        }
        canvas.drawLines(lines, 0, n, wave);
        for (int i = 0; i < tickCount; i++) {
            final boolean isBar = ticks[i] < 0;
            final float x = Math.abs(ticks[i]) * getWidth();
            canvas.drawLine(x, 0, x, h, isBar ? bar : beat);
        }
        if (marker >= 0) {
            float x = Math.min(marker, 1f) * getWidth();
            canvas.drawLine(x, 0, x, h, head);
        }
    }
}
