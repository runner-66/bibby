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

// The demo page: loads a file, talks to the worklet and draws the waveforms.

import { compileBibby, createBibbyNode } from "./bibby.js";

const $ = (id) => document.getElementById(id);
const ZOOM_MIN = 0.05; // seconds across the close-up view
const ZOOM_MAX = 60;
const PEAK_BUCKET = 64; // samples per stored waveform peak

const sliders = ["speed", "pitch", "formant", "crisp", "gain"];
const switches = ["pitchLock", "formantHold", "loop"];
const HEARD_COLOR = "#ffb454"; // the marker of where the sound is, against the playhead's white
const format = {
  speed: (v) => `${v.toFixed(2)}x`,
  pitch: (v) => `${v > 0 ? "+" : ""}${v.toFixed(1)} st`,
  formant: (v) => `${v > 0 ? "+" : ""}${v.toFixed(1)} st`,
  crisp: (v) => `${Math.round(v * 100)}%`,
  gain: (v) => `${v.toFixed(1)} dB`,
};

// The pitch heard, in semitones, which the pitch slider shows. With the pitch lock off it is coupled to the speed like a
// record's: it moves with the speed from where both were when the lock went off (or the pitch was last set), and when
// the lock goes back on it stays where it went. Kept here, not in the slider, which would round and clamp a glide.
let pitch = 0;
let coupled = null; // while the pitch lock is off: { pitch, speed } where the coupling starts from
// Octaves a speed moves the pitch by with the lock off. Bibby keeps the pitch within 3 octaves, and a speed near 0
// (a stopped or turning platter) must not send the pitch to minus infinity.
const octaves = (speed) => Math.log2(Math.max(Math.abs(speed), 1 / 8));

let context = null;
let node = null;
let wasm = null; // the compiled engine, kept for a new audio context
let track = null; // the decoded file, kept so that a new audio context can be given it again
let audioTask = Promise.resolve();
let peaks = null;
let length = 0;
let position = 0; // where the engine is, as last reported
let shown = 0; // where the output is right now, which is what the waveforms centre on
let zoomSeconds = 4;
let channels = []; // the decoded samples, for drawing a close-up from the real samples
const reports = []; // recent {time, position, heard} from the worklet, oldest first
let playing = false;
let dragging = false;
let loads = 0;
let overviewImage = null;
let loadedName = "Choose an audio file or drop one here";

// Everything that creates, loads or replaces the audio context takes its turn here
function queueAudio(task) {
  audioTask = audioTask.then(task).catch((error) => showStatus(error.message));
}

// A bigger buffer gives a slow block more time, and makes every change take that much longer to be heard
function latencyHint() {
  const value = $("buffer").value;
  return value === "interactive" ? value : Number(value);
}

async function startAudio(sampleRate) {
  if (context) return;
  if (!wasm) {
    const response = await fetch("bibby_worklet.wasm");
    if (!response.ok) throw new Error("bibby_worklet.wasm is missing. Build it first, see README.md.");
    wasm = await compileBibby(response);
  }
  const created = new AudioContext({ latencyHint: latencyHint(), sampleRate });
  node = await createBibbyNode(created, { module: wasm, processorUrl: "bibby-processor.js" });
  node.addEventListener("state", onState);
  node.addEventListener("error", (event) => showStatus(event.detail.message));
  node.onprocessorerror = () => showStatus("The audio engine stopped. Reload the page.");
  node.connect(created.destination);
  context = created;
  // The reported size settles once the context runs
  $("bufferTime").textContent = "";
}

function sendTrack(start = 0) {
  const copies = [];
  for (let c = 0; c < Math.min(track.numberOfChannels, 2); c++) copies.push(track.getChannelData(c).slice());
  const loading = node;
  node
    .load(copies, { rate: track.sampleRate, position: start })
    .then((loaded) => {
      if (node === loading) $("fft").textContent = loaded.fftSize;
    })
    .catch((error) => showStatus(error.message));
  updateControls();
}

// The buffer size is fixed when a context is made, so changing it takes a new one
async function replaceAudio() {
  if (!context && !track) return;
  const resume = { position, playing, sampleRate: track?.sampleRate ?? context.sampleRate };
  node?.removeEventListener("state", onState);
  reports.length = 0;
  await context?.close();
  context = node = null;
  await startAudio(resume.sampleRate);
  if (!track) return;
  sendTrack(resume.position);
  if (resume.playing) send({ type: "play" });
  context.resume();
}

function send(message, transfer) {
  node?.port.postMessage(message, transfer);
}

function showStatus(text) {
  $("status").textContent = text;
}

function readSettings() {
  const settings = {};
  for (const id of sliders) settings[id] = Number($(id).value);
  for (const id of switches) settings[id] = $(id).checked;
  settings.fftSize = Number($("fftSize").value);
  // Unlocked, Bibby moves the pitch by the speed itself: it is sent without that part, so what is heard is `pitch`
  settings.pitch = settings.pitchLock ? pitch : pitch - 12 * octaves(settings.speed);
  settings.gain = 10 ** (settings.gain / 20);
  return settings;
}

function updateControls() {
  $("formant").disabled = !$("formantHold").checked;
  for (const id of sliders) {
    const value = id === "pitch" ? pitch : Number($(id).value);
    document.querySelector(`output[for="${id}"]`).textContent = format[id](value);
  }
  send({ type: "settings", settings: readSettings() });
}

async function loadFile(file, load) {
  if (load !== loads) return; // a newer file was picked meanwhile
  showStatus("");
  $("filename").textContent = `Loading ${file.name}`;
  try {
    await startAudio();
    // Decoding resamples to the context's rate, so Bibby runs with equal input and output rates
    const audio = await context.decodeAudioData(await file.arrayBuffer());
    if (load !== loads) return;
    track = audio;
    channels = [];
    for (let c = 0; c < Math.min(audio.numberOfChannels, 2); c++) channels.push(audio.getChannelData(c));
    reports.length = 0;
    length = audio.length;
    position = 0;
    playing = false;
    sendTrack();
    peaks = findPeaks(audio);
    $("deck").hidden = false;
    loadedName = file.name;
    $("filename").textContent = loadedName;
    resize();
  } catch (error) {
    if (load !== loads) return;
    $("filename").textContent = loadedName;
    showStatus(error.name === "EncodingError" ? `Your browser cannot decode ${file.name}.` : error.message);
  }
}

function openFile(file) {
  const load = ++loads;
  queueAudio(() => loadFile(file, load));
}

function onState({ detail: state }) {
  position = state.position;
  playing = state.playing;
  reports.push({ time: state.time, position: state.position, heard: state.heard });
  if (reports.length > 64) reports.shift();
  showMeters(state);
}

let peakHeld = 0;
let peakAt = 0;

function showMeters(state) {
  const now = performance.now();
  if (state.peak >= peakHeld || now - peakAt > 1000) {
    peakHeld = state.peak;
    peakAt = now;
  }
  const db = 20 * Math.log10(peakHeld);
  $("peak").textContent = peakHeld > 0 ? `${db.toFixed(1)} dBFS${db > 0 ? " (clipping)" : ""}` : "silent";
  $("peak").classList.toggle("over", db > 0);
  $("fft").textContent = state.fftSize;
  // Half a frame: how long after a change of speed it is heard
  $("fftTime").textContent = `${((500 * state.fftSize) / track.sampleRate).toFixed(0)} ms`;
  $("latency").textContent = `${((1000 * state.latency) / context.sampleRate).toFixed(1)} ms`;
  $("heard").textContent = `${((1000 * (state.heard - state.position)) / track.sampleRate).toFixed(1)} ms`;
  $("resyncs").textContent = state.resyncs;
  $("turns").textContent = state.turns;
  $("stalls").textContent = state.stalls;
  if (context.baseLatency) $("bufferTime").textContent = `${Math.round(1000 * context.baseLatency)} ms`;
}

function findPeaks(audio) {
  const result = new Float32Array(Math.ceil(audio.length / PEAK_BUCKET));
  for (let c = 0; c < Math.min(audio.numberOfChannels, 2); c++) {
    const data = audio.getChannelData(c);
    for (let i = 0; i < data.length; i++) {
      const bucket = (i / PEAK_BUCKET) | 0;
      const value = Math.abs(data[i]);
      if (value > result[bucket]) result[bucket] = value;
    }
  }
  return result;
}

// The largest sample in [from, to). Whole stretches come from the stored peaks, short ones from the samples.
function columnPeak(from, to) {
  const first = Math.max(Math.floor(from), 0);
  const last = Math.min(Math.max(Math.ceil(to), first + 1), length);
  let value = 0;
  if (last - first < PEAK_BUCKET) {
    for (const data of channels) for (let i = first; i < last; i++) value = Math.max(value, Math.abs(data[i]));
  } else {
    const end = Math.min(Math.ceil(last / PEAK_BUCKET), peaks.length);
    for (let i = Math.floor(first / PEAK_BUCKET); i < end; i++) value = Math.max(value, peaks[i]);
  }
  return value;
}

// One column per device pixel, covering the samples from `from` to `to`
function drawWave(g, width, height, from, to, color) {
  g.fillStyle = color;
  const perPixel = (to - from) / width;
  for (let x = 0; x < width; x++) {
    const start = from + x * perPixel;
    const h = Math.min(columnPeak(start, start + perPixel), 1) * (height - 8);
    if (h > 0) g.fillRect(x, (height - h) / 2, 1, Math.max(h, 1));
  }
}

function resize() {
  if (!peaks) return;
  for (const id of ["zoom", "overview"]) {
    const canvas = $(id);
    canvas.width = Math.round(canvas.clientWidth * devicePixelRatio);
    canvas.height = Math.round(canvas.clientHeight * devicePixelRatio);
  }
  overviewImage = new OffscreenCanvas($("overview").width, $("overview").height);
  drawWave(overviewImage.getContext("2d"), overviewImage.width, overviewImage.height, 0, length, "#6b7682");
}

function formatTime(samples) {
  const seconds = Math.max(samples, 0) / track.sampleRate;
  const minutes = Math.floor(seconds / 60);
  return `${minutes}:${(seconds % 60).toFixed(1).padStart(4, "0")}`;
}

// The playhead (key "position") or where the sound is (key "heard") for the output coming out of the speakers now.
// The worklet reports in bursts when the audio buffer is big, so each report carries the audio time it is for, and
// the page looks up where the output is on that clock.
function displayed(key) {
  const latest = reports.at(-1);
  // Paused, the worklet sends no reports, and a seek moves only the position here: the sound is where it is
  if (!latest || context?.state !== "running") return position;
  const stamp = context.getOutputTimestamp();
  if (!stamp.contextTime) return latest[key];
  const now = stamp.contextTime + (performance.now() - stamp.performanceTime) / 1000;
  if (now >= latest.time) return latest[key];
  for (let i = reports.length - 2; i >= 0; i--) {
    const before = reports[i];
    if (before.time > now) continue;
    const after = reports[i + 1];
    const jump = Math.abs(after[key] - before[key]) > 12 * (after.time - before.time) * context.sampleRate;
    if (jump) return before[key]; // a seek or a loop: no sweeping across the track
    return before[key] + ((after[key] - before[key]) * (now - before.time)) / (after.time - before.time);
  }
  return reports[0][key];
}

function draw() {
  requestAnimationFrame(draw);
  if (!peaks) return;
  shown = displayed("position");
  const heard = displayed("heard");

  const zoom = $("zoom");
  zoom.dataset.position = Math.round(shown);
  const z = zoom.getContext("2d");
  const span = zoomSeconds * track.sampleRate;
  z.clearRect(0, 0, zoom.width, zoom.height);
  drawWave(z, zoom.width, zoom.height, shown - span / 2, shown + span / 2, "#5ec8a8");
  z.fillStyle = "#fff";
  z.fillRect(zoom.width / 2 - 1, 0, 2, zoom.height);
  // Where the sound is: the engine trails the playhead by its latency while it moves, and meets it where it stops
  const heardX = zoom.width / 2 + ((heard - shown) / span) * zoom.width;
  z.fillStyle = HEARD_COLOR;
  z.fillRect(Math.round(heardX) - 1, 0, 2, zoom.height);

  const overview = $("overview");
  const o = overview.getContext("2d");
  o.clearRect(0, 0, overview.width, overview.height);
  o.drawImage(overviewImage, 0, 0);
  o.fillStyle = HEARD_COLOR;
  o.fillRect(Math.min(heard / length, 1) * overview.width - 1, 0, 2, overview.height);
  o.fillStyle = "#fff";
  o.fillRect(Math.min(shown / length, 1) * overview.width - 1, 0, 2, overview.height);

  $("play").textContent = playing ? "Pause" : "Play";
  $("time").textContent = `${formatTime(Math.min(shown, length))} / ${formatTime(length)}`;
}

function togglePlay() {
  if (!peaks || !context) return;
  context.resume();
  playing = !playing;
  send({ type: playing ? "play" : "pause" });
}

// `target` maps a pointer event to an input position. A drag scrubs towards it, and `slack` is how many samples
// one pixel of the canvas is worth, which the pointer has to move before the engine follows.
function scrubOn(canvas, begin, target, slack, click) {
  canvas.addEventListener("pointerdown", (down) => {
    if (dragging || down.button !== 0) return;
    dragging = true;
    context?.resume();
    canvas.setPointerCapture(down.pointerId);
    const origin = begin(down);
    let moved = false;
    const scrub = (event) => send({ type: "scrub", position: target(event, origin), slack: slack(origin) });
    if (!click) scrub(down);
    const move = (event) => {
      if (!moved && click && Math.abs(event.clientX - down.clientX) < 4) return;
      moved = true;
      scrub(event);
    };
    const end = (event) => {
      canvas.removeEventListener("pointermove", move);
      canvas.removeEventListener("pointerup", end);
      canvas.removeEventListener("pointercancel", end);
      dragging = false;
      if (click && !moved && event.type === "pointerup") send({ type: "seek", position: target(event, origin) });
      else send({ type: "scrub", position: null });
    };
    canvas.addEventListener("pointermove", move);
    canvas.addEventListener("pointerup", end);
    canvas.addEventListener("pointercancel", end);
  });
}

// Close-up: the record moves with the pointer, so dragging right goes back in time
scrubOn(
  $("zoom"),
  (down) => ({ x: down.clientX, position, span: zoomSeconds }), // the span at the start, so a zoom mid-drag does not jump
  (event, origin) =>
    origin.position - ((event.clientX - origin.x) / $("zoom").clientWidth) * origin.span * track.sampleRate,
  (origin) => (origin.span * track.sampleRate) / $("zoom").clientWidth,
  false,
);

// Whole track: the playhead chases the pointer
scrubOn(
  $("overview"),
  () => null,
  (event) => {
    const box = $("overview").getBoundingClientRect();
    return Math.min(Math.max((event.clientX - box.left) / box.width, 0), 1) * length;
  },
  () => length / $("overview").clientWidth,
  true,
);

function setZoom(seconds) {
  zoomSeconds = Math.min(Math.max(seconds, ZOOM_MIN), ZOOM_MAX);
  $("zoomSpan").textContent =
    zoomSeconds < 1 ? `${Math.round(zoomSeconds * 1000)} ms` : `${zoomSeconds.toFixed(zoomSeconds < 10 ? 1 : 0)} s`;
  $("zoomIn").disabled = zoomSeconds <= ZOOM_MIN;
  $("zoomOut").disabled = zoomSeconds >= ZOOM_MAX;
}

// Ctrl and scroll over the close-up zooms it. A trackpad pinch arrives the same way.
$("zoom").addEventListener(
  "wheel",
  (event) => {
    if (!event.ctrlKey) return;
    event.preventDefault();
    const unit = event.deltaMode === 1 ? 16 : event.deltaMode === 2 ? 400 : 1;
    setZoom(zoomSeconds * Math.exp(event.deltaY * unit * 0.002));
  },
  { passive: false },
);
$("zoomIn").addEventListener("click", () => setZoom(zoomSeconds / 1.5));
$("zoomOut").addEventListener("click", () => setZoom(zoomSeconds * 1.5));
setZoom(zoomSeconds);

// The pitch was set by hand: with the lock off, the coupling starts over from here
function setPitch(value) {
  pitch = value;
  $("pitch").value = value;
  coupled = $("pitchLock").checked ? null : { pitch, speed: Number($("speed").value) };
}

// With the lock off the pitch follows the speed
function followSpeed() {
  if (!coupled) return;
  pitch = coupled.pitch + 12 * (octaves(Number($("speed").value)) - octaves(coupled.speed));
  $("pitch").value = pitch;
}

for (const id of [...sliders, ...switches]) $(id).addEventListener("input", updateControls);
$("pitch").addEventListener("input", () => setPitch(Number($("pitch").value)), { capture: true });
$("speed").addEventListener("input", followSpeed, { capture: true });
// Lock off: the coupling starts where the pitch and speed are. Lock on: the pitch stays where the speed took it.
$("pitchLock").addEventListener("input", () => setPitch(pitch), { capture: true });
for (const id of sliders) {
  $(id).addEventListener("dblclick", () => {
    $(id).value = $(id).defaultValue;
    if (id === "pitch") setPitch(Number($(id).defaultValue));
    else if (id === "speed") followSpeed();
    updateControls();
  });
}
$("reset").addEventListener("click", () => {
  for (const id of sliders) $(id).value = $(id).defaultValue;
  for (const id of switches) $(id).checked = $(id).defaultChecked;
  setPitch(Number($("pitch").defaultValue));
  updateControls();
});
$("play").addEventListener("click", togglePlay);
$("buffer").addEventListener("change", () => queueAudio(replaceAudio));
$("fftSize").addEventListener("change", updateControls);
document.addEventListener("keydown", (event) => {
  if (event.code !== "Space" || event.repeat || event.target.matches("button, select, input[type=checkbox], input[type=file]"))
    return;
  event.preventDefault();
  togglePlay();
});

$("file").addEventListener("change", () => {
  if ($("file").files[0]) openFile($("file").files[0]);
  $("file").value = "";
});
// Accept a drop anywhere, so a near miss does not make the browser open the file
document.addEventListener("dragover", (event) => {
  event.preventDefault();
  $("drop").classList.add("over");
});
document.addEventListener("dragleave", (event) => {
  if (!event.relatedTarget) $("drop").classList.remove("over");
});
document.addEventListener("drop", (event) => {
  event.preventDefault();
  $("drop").classList.remove("over");
  if (event.dataTransfer.files[0]) openFile(event.dataTransfer.files[0]);
});

addEventListener("resize", resize);
updateControls();
requestAnimationFrame(draw);
