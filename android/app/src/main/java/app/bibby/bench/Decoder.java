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
