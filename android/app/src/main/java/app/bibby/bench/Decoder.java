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

import android.content.Context;
import android.media.AudioFormat;
import android.media.MediaCodec;
import android.media.MediaExtractor;
import android.media.MediaFormat;
import android.net.Uri;

import java.io.IOException;
import java.nio.ByteBuffer;

/** Decodes an audio file with the phone's own decoders, straight into the native track. */
final class Decoder {
    private Decoder() {}

    /** Returns the sample rate. Throws if the phone cannot decode the file. */
    static int decode(Context context, Uri uri, int deck) throws IOException {
        MediaExtractor extractor = new MediaExtractor();
        MediaCodec codec = null;
        try {
            extractor.setDataSource(context, uri, null);
            MediaFormat format = null;
            for (int i = 0; i < extractor.getTrackCount() && format == null; i++) {
                MediaFormat candidate = extractor.getTrackFormat(i);
                String mime = candidate.getString(MediaFormat.KEY_MIME);
                if (mime != null && mime.startsWith("audio/")) {
                    extractor.selectTrack(i);
                    format = candidate;
                }
            }
            if (format == null) throw new IOException("There is no audio in this file");
            codec = MediaCodec.createDecoderByType(format.getString(MediaFormat.KEY_MIME));
            codec.configure(format, null, null, 0);
            codec.start();

            MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
            boolean inputDone = false, outputDone = false, begun = false;
            int rate = 0, encoding = AudioFormat.ENCODING_PCM_16BIT;
            ByteBuffer copy = null;
            while (!outputDone) {
                if (!inputDone) {
                    int in = codec.dequeueInputBuffer(10_000);
                    if (in >= 0) {
                        int size = extractor.readSampleData(codec.getInputBuffer(in), 0);
                        if (size < 0) {
                            codec.queueInputBuffer(in, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                            inputDone = true;
                        } else {
                            codec.queueInputBuffer(in, 0, size, extractor.getSampleTime(), 0);
                            extractor.advance();
                        }
                    }
                }
                int out = codec.dequeueOutputBuffer(info, 10_000);
                if (out < 0) continue;
                if (!begun) {
                    MediaFormat decoded = codec.getOutputFormat();
                    rate = decoded.getInteger(MediaFormat.KEY_SAMPLE_RATE);
                    if (decoded.containsKey(MediaFormat.KEY_PCM_ENCODING)) encoding = decoded.getInteger(MediaFormat.KEY_PCM_ENCODING);
                    Native.loadBegin(deck, rate, decoded.getInteger(MediaFormat.KEY_CHANNEL_COUNT));
                    begun = true;
                }
                if (info.size > 0) {
                    ByteBuffer buffer = codec.getOutputBuffer(out);
                    int offset = info.offset;
                    if (!buffer.isDirect()) {
                        if (copy == null || copy.capacity() < info.size) copy = ByteBuffer.allocateDirect(info.size);
                        copy.clear();
                        buffer.position(info.offset).limit(info.offset + info.size);
                        copy.put(buffer).flip();
                        buffer = copy;
                        offset = 0;
                    }
                    Native.loadChunk(deck, buffer, offset, info.size, encoding);
                }
                outputDone = (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
                codec.releaseOutputBuffer(out, false);
            }
            if (!begun || Native.loadEnd(deck) < 2) throw new IOException("There is no sound in this file");
            return rate;
        } catch (IllegalArgumentException | IllegalStateException e) {
            throw new IOException("This phone cannot decode that file", e);
        } finally {
            if (codec != null) {
                try {
                    codec.stop();
                } catch (IllegalStateException ignored) {
                    // already stopped
                }
                codec.release();
            }
            extractor.release();
        }
    }
}
