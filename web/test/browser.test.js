// Drives the real page in headless Chromium, served by serve.py.
// BIBBY_BUILD overrides the wasm build directory.

/*
/  Copyright 2026 runner-66.
/  Licensed under the Apache License, Version 2.0 (the "License");
/  you may not use this file except in compliance with the License.
/  You may obtain a copy of the License at
/  
/  http://www.apache.org/licenses/LICENSE-2.0
/  
/  Unless required by applicable law or agreed to in writing, software
/  distributed under the License is distributed on an "AS IS" BASIS,
/  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
/  See the License for the specific language governing permissions and
/  limitations under the License.
*/

import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { after, before, test } from "node:test";
import { fileURLToPath } from "node:url";
import { chromium } from "playwright";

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
  assert.ok(Math.abs((await seconds()) - before) < 0.2);
  assert.equal(await text("play"), "Play");

  await page.click("#play");
  await page.selectOption("#buffer", "interactive");
  await until(() => parseInt(document.getElementById("bufferTime").textContent, 10) < 50);
  await until(() => document.getElementById("play").textContent === "Pause");
  await until((from) => document.getElementById("time").textContent !== from, await text("time"));
  await page.click("#play");
});

test("reports a file it cannot decode", async () => {
  await page.setInputFiles("#file", { name: "bad.wav", mimeType: "audio/wav", buffer: Buffer.from("nope") });
  await until(() => document.getElementById("status").textContent !== "");
  assert.equal(await text("filename"), "tone.wav");
});

test("logs no errors", () => assert.deepEqual(errors, []));
