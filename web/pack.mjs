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

// Stages the npm package: node web/pack.mjs [out-dir] [wasm]
// Defaults: build-npm/ and build-wasm/bibby_worklet.wasm at the top of the repository. The version comes from
// CMakeLists.txt, or from BIBBY_NPM_VERSION, which may only add a pre-release suffix to it (0.4.0-rc1 for 0.4.0): a
// release tag with a suffix must not take the plain version, which npm never lets be used again.
// `npm pack build-npm` or `npm stage publish build-npm` takes it from there.

import { copyFileSync, mkdirSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { fileURLToPath } from "node:url";

const root = new URL("../", import.meta.url);
const out = new URL(`${process.argv[2] ?? "build-npm"}/`, new URL(`file://${process.cwd()}/`));
const wasm = process.argv[3] ? new URL(process.argv[3], new URL(`file://${process.cwd()}/`)) : new URL("build-wasm/bibby_worklet.wasm", root);

const project = readFileSync(new URL("CMakeLists.txt", root), "utf8").match(/project\(bibby VERSION (\S+)/)?.[1];
if (!project) throw new Error("No project version in CMakeLists.txt");
const version = process.env.BIBBY_NPM_VERSION || project;
if (version !== project && !version.startsWith(`${project}-`)) {
  throw new Error(`BIBBY_NPM_VERSION ${version} is not ${project} or ${project} with a pre-release suffix`);
}

rmSync(out, { recursive: true, force: true });
mkdirSync(out, { recursive: true });
const manifest = JSON.parse(readFileSync(new URL("web/package/package.json", root), "utf8"));
manifest.version = version;
writeFileSync(new URL("package.json", out), `${JSON.stringify(manifest, null, 2)}\n`);
copyFileSync(new URL("web/package/README.md", root), new URL("README.md", out));
for (const name of ["bibby.js", "bibby.d.ts", "bibby-processor.js"]) {
  copyFileSync(new URL(`web/${name}`, root), new URL(name, out));
}
copyFileSync(new URL("LICENSE.txt", root), new URL("LICENSE.txt", out));
copyFileSync(wasm, new URL("bibby_worklet.wasm", out));
console.log(`${manifest.name}@${version} staged in ${fileURLToPath(out)}`);
