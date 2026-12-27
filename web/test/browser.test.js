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

// Drives the real page in headless Chromium, served by serve.py.
// BIBBY_BUILD overrides the wasm build directory.

import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { after, before, test } from "node:test";
import { fileURLToPath } from "node:url";
import { chromium } from "playwright";

const near = (actual, expected, tolerance) =>
  assert.ok(Math.abs(actual - expected) <= tolerance, `${actual} is not within ${tolerance} of ${expected}`);

const RATE = 44100;
let server;
let browser;
let page;
const errors = [];

// A 16-bit mono WAV file holding a 12 second tone
function wav() {
  const frames = 12 * RATE;
  const file = Buffer.alloc(44 + 2 * frames);
  file.write("RIFF", 0);
  file.writeUInt32LE(36 + 2 * frames, 4);
  file.write("WAVEfmt ", 8);
  file.writeUInt32LE(16, 16);
  file.writeUInt16LE(1, 20); // PCM
  file.writeUInt16LE(1, 22); // channels
  file.writeUInt32LE(RATE, 24);
  file.writeUInt32LE(2 * RATE, 28);
  file.writeUInt16LE(2, 32);
  file.writeUInt16LE(16, 34);
  file.write("data", 36);
  file.writeUInt32LE(2 * frames, 40);
  for (let i = 0; i < frames; i++) {
    file.writeInt16LE(Math.round(16000 * Math.sin((2 * Math.PI * 440 * i) / RATE)), 44 + 2 * i);
  }
  return file;
}

const text = (id) => page.textContent(`#${id}`);
const seconds = async () => {
  const [minutes, rest] = (await text("time")).split(" / ")[0].split(":");
  return 60 * Number(minutes) + Number(rest);
};
const until = (predicate, arg) => page.waitForFunction(predicate, arg, { timeout: 10000 });

before(async () => {
  const args = [fileURLToPath(new URL("../serve.py", import.meta.url)), "--port", "0"];
  if (process.env.BIBBY_BUILD) args.push("--build", process.env.BIBBY_BUILD);
  server = spawn("python3", args, { stdio: ["ignore", "pipe", "inherit"] });
  const [line] = await Promise.race([
    once(server.stdout, "data"),
    once(server, "exit").then(() => Promise.reject(new Error("serve.py did not start"))),
  ]);
  browser = await chromium.launch({ args: ["--autoplay-policy=no-user-gesture-required"] });
  page = await browser.newPage();
  page.on("pageerror", (error) => errors.push(error.message));
  page.on("console", (message) => message.type() === "error" && errors.push(message.text()));
  await page.goto(String(line).match(/http:\/\/localhost:\d+/)[0]);
});

after(async () => {
  await browser?.close();
  server?.kill();
});

test("loads a file and plays it", async () => {
  await page.setInputFiles("#file", { name: "tone.wav", mimeType: "audio/wav", buffer: wav() });
  await page.waitForSelector("#deck:not([hidden])");
  await page.click("#play");
  await until(() => document.getElementById("peak").textContent.includes("dBFS"));
  await until(() => document.getElementById("time").textContent >= "0:00.5");
});

test("applies settings while playing", async () => {
  for (const id of ["formantHold", "limiter"]) await page.check(`#${id}`);
  for (const [id, value] of [["speed", "-1"], ["pitch", "7"], ["formant", "3"], ["crisp", "1"]]) {
    await page.fill(`#${id}`, value);
  }
  assert.equal(await page.textContent('output[for="pitch"]'), "+7.0 st");
  await page.click("#reset");
  assert.equal(await page.inputValue("#speed"), "1");
  assert.equal(await page.isChecked("#limiter"), false);
});

test("with the pitch lock off the pitch follows the speed, and stays where it went when the lock goes on", async () => {
  await page.click("#reset");
  await page.fill("#pitch", "2");
  await page.uncheck("#pitchLock");
  assert.equal(await page.textContent('output[for="pitch"]'), "+2.0 st");
  await page.fill("#speed", "0.5");
  assert.equal(await page.textContent('output[for="pitch"]'), "-10.0 st");
  await page.check("#pitchLock");
  await page.fill("#speed", "1");
  assert.equal(await page.textContent('output[for="pitch"]'), "-10.0 st");
  await page.click("#reset");
  assert.equal(await page.textContent('output[for="pitch"]'), "0.0 st");
});

test("jumps and scrubs", async () => {
  await page.click("#play"); // pause
  await until(() => document.getElementById("play").textContent === "Play");
  const overview = await page.locator("#overview").boundingBox();
  const y = overview.y + overview.height / 2;
  await page.mouse.click(overview.x + overview.width / 2, y);
  await until(() => document.getElementById("time").textContent.startsWith("0:06.0"));

  await page.mouse.move(overview.x + overview.width / 4, y);
  await page.mouse.down();
  await page.mouse.move(overview.x + (overview.width * 3) / 4, y, { steps: 20 });
  await until(() => document.getElementById("time").textContent.startsWith("0:09.0"));
  await page.mouse.up();

  // Dragging the close-up right by a quarter of its width goes back one second
  const zoom = await page.locator("#zoom").boundingBox();
  await page.mouse.move(zoom.x + zoom.width / 2, zoom.y + zoom.height / 2);
  await page.mouse.down();
  await page.mouse.move(zoom.x + (zoom.width * 3) / 4, zoom.y + zoom.height / 2, { steps: 20 });
  await until(() => document.getElementById("time").textContent.startsWith("0:08.0"));
  await page.mouse.up();
  assert.ok(Math.abs((await seconds()) - 8) < 0.2);
  assert.equal(await text("stalls"), "0");
});

test("changes the audio buffer without losing the place", async () => {
  const before = await seconds();
  await page.selectOption("#buffer", "0.2");
  await until(() => parseInt(document.getElementById("bufferTime").textContent, 10) > 100);
  const after = await seconds();
  assert.ok(Math.abs(after - before) < 0.2, `was ${before} s, now ${after} s`);
  assert.equal(await text("play"), "Play");

  await page.click("#play");
  await page.selectOption("#buffer", "interactive");
  await until(() => parseInt(document.getElementById("bufferTime").textContent, 10) < 50);
  await until(() => document.getElementById("play").textContent === "Pause");
  await until((from) => document.getElementById("time").textContent !== from, await text("time"));
  await page.click("#play");
});

// How many animation frames in a second showed a playhead that had moved
const movingFrames = () =>
  page.evaluate(
    () =>
      new Promise((resolve) => {
        const canvas = document.getElementById("zoom");
        const seen = [];
        const start = performance.now();
        const frame = () => {
          seen.push(canvas.dataset.position);
          if (performance.now() - start < 1000) requestAnimationFrame(frame);
          else resolve({ frames: seen.length, moved: seen.filter((v, i) => i > 0 && v !== seen[i - 1]).length });
        };
        frame();
      }),
  );

test("the playhead moves smoothly with the largest buffer", async () => {
  await page.selectOption("#buffer", "0.2");
  await until(() => parseInt(document.getElementById("bufferTime").textContent, 10) > 100);
  await page.click("#play");
  await until(() => document.getElementById("play").textContent === "Pause");
  await page.waitForTimeout(500);
  const { frames, moved } = await movingFrames();
  assert.ok(moved >= 0.8 * frames, `${moved} of ${frames} frames moved`);
  await page.click("#play");
  await page.selectOption("#buffer", "interactive");
  await until(() => parseInt(document.getElementById("bufferTime").textContent, 10) < 50);
});

test("zooms the close-up with ctrl and scroll, and with the buttons", async () => {
  const span = async () => await text("zoomSpan");
  assert.equal(await span(), "4.0 s");
  const zoom = await page.locator("#zoom").boundingBox();
  await page.mouse.move(zoom.x + zoom.width / 2, zoom.y + zoom.height / 2);
  await page.keyboard.down("Control");
  await page.mouse.wheel(0, -200); // up zooms in
  await page.keyboard.up("Control");
  await until(() => document.getElementById("zoomSpan").textContent !== "4.0 s");
  const closer = parseFloat(await span());
  assert.ok(closer < 4 && closer > 1, await span());

  await page.mouse.wheel(0, 200); // no ctrl: the page does not zoom
  assert.equal(parseFloat(await span()), closer);

  await page.click("#zoomOut");
  assert.ok(parseFloat(await span()) > closer);
  while (!(await page.isDisabled("#zoomIn"))) await page.click("#zoomIn");
  assert.equal(await span(), "50 ms");
  while (!(await page.isDisabled("#zoomOut"))) await page.click("#zoomOut");
  assert.equal(await span(), "60 s");
  for (let i = 0; i < 20 && !(await page.isDisabled("#zoomIn")) && parseFloat(await span()) > 4; i++) {
    await page.click("#zoomIn");
  }
});

test("a drag moves the position by the visible span", async () => {
  const visible = parseFloat(await text("zoomSpan")); // wherever the zoom test left it, a few seconds
  assert.ok(visible > 1 && visible < 10, `${visible} s`);
  const overview = await page.locator("#overview").boundingBox();
  await page.mouse.click(overview.x + overview.width * 0.5, overview.y + overview.height / 2);
  await until(() => document.getElementById("time").textContent.startsWith("0:06.0"));
  const zoom = await page.locator("#zoom").boundingBox();
  const y = zoom.y + zoom.height / 2;
  await page.mouse.move(zoom.x + zoom.width / 2, y);
  await page.mouse.down();
  await page.mouse.move(zoom.x + zoom.width * 0.75, y, { steps: 20 });
  await page.waitForTimeout(600);
  await page.mouse.up();
  near((await seconds()), 6 - visible / 4, 0.2);
});

test("reports a file it cannot decode", async () => {
  await page.setInputFiles("#file", { name: "bad.wav", mimeType: "audio/wav", buffer: Buffer.from("nope") });
  await until(() => document.getElementById("status").textContent !== "");
  assert.equal(await text("filename"), "tone.wav");
});

test("logs no errors", () => assert.deepEqual(errors, []));
