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

// Stages the npm package with pack.mjs and checks what a consumer gets: every export resolves to a file, the files are
// the ones in web/, and the wrapper imports and compiles the engine outside a browser.
// BIBBY_WASM overrides where the module is.

import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { existsSync, mkdtempSync, readFileSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { after, test } from "node:test";
import { fileURLToPath, pathToFileURL } from "node:url";

const web = fileURLToPath(new URL("../", import.meta.url));
const wasm = process.env.BIBBY_WASM ?? fileURLToPath(new URL("../../build-wasm/bibby_worklet.wasm", import.meta.url));
const scratch = mkdtempSync(join(tmpdir(), "bibby-package-"));
const out = join(scratch, "package");
execFileSync(process.execPath, [join(web, "pack.mjs"), out, wasm], { stdio: "ignore" });
const manifest = JSON.parse(readFileSync(join(out, "package.json"), "utf8"));

after(() => rmSync(scratch, { recursive: true, force: true }));

test("carries the project version", () => {
  const cmake = readFileSync(new URL("../../CMakeLists.txt", import.meta.url), "utf8");
  assert.equal(manifest.version, cmake.match(/project\(bibby VERSION (\S+)/)[1]);
});

test("every export and listed file is in the package", () => {
  const targets = Object.values(manifest.exports).flatMap((target) =>
    typeof target === "string" ? [target] : Object.values(target),
  );
  for (const file of [...targets, ...manifest.files.map((name) => `./${name}`)]) {
    assert.ok(existsSync(join(out, file)), `${file} is missing`);
  }
  for (const name of ["bibby.js", "bibby.d.ts", "bibby-processor.js"]) {
    assert.equal(readFileSync(join(out, name), "utf8"), readFileSync(join(web, name), "utf8"), name);
  }
});

test("the wrapper imports outside a browser and compiles the engine", async () => {
  const { compileBibby } = await import(pathToFileURL(join(out, "bibby.js")).href);
  const module = await compileBibby(readFileSync(join(out, "bibby_worklet.wasm")));
  const names = WebAssembly.Module.exports(module).map((entry) => entry.name);
  for (const name of ["web_create", "web_process", "bibby_seek_cut", "bibby_set_deck"]) assert.ok(names.includes(name), name);
});
