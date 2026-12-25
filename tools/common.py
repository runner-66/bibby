# Copyright 2026 runner-66.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""
Shared helpers for the measurement tools: paths, running bibby_run, reading the result.
"""
import os
import subprocess

import numpy as np

import wavio

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
SR = 44100
EXE = os.path.join(ROOT, "build", "bibby_run")


def out_dir(name):
    return os.path.join(ROOT, "out", name)


def run(cmd, env=None):
    """Run a command (cmd[0] is bibby_run or another build of it). Exit with a readable message
    when the binary is missing or the render fails."""
    exe = cmd[0]
    if not (os.path.isfile(exe) and os.access(exe, os.X_OK)):
        raise SystemExit(f"{exe} not found. Build first: cmake -B build -G Ninja && ninja -C build")
    try:
        subprocess.run(cmd, env=env, check=True, capture_output=True)
    except subprocess.CalledProcessError as e:
        raise SystemExit(f"{' '.join(cmd)} failed with code {e.returncode}:\n{e.stderr.decode(errors='replace')}")


def render(src, dst, args, exe=None, env=None):
    """Render src to dst with bibby_run and return the first channel as float64."""
    run([exe or EXE, src, dst] + list(args), env=env)
    return wavio.read(dst)[0][:, 0].astype(np.float64)


def engine_options(engine):
    """Split 'name@crisp=A,exe=PATH,KEY=V' into (name, crisp, exe, env). crisp is None unless
    given. exe is another build of bibby_run. Any other KEY=V goes into the environment."""
    name, _, opts = engine.partition("@")
    crisp, exe, env = None, None, dict(os.environ)
    for kv in filter(None, opts.split(",")):
        k, v = kv.split("=", 1)
        if k == "crisp":
            crisp = v
        elif k == "exe":
            exe = v
        else:
            env[k] = v
    return name, crisp, exe, env


def file_tag(engine):
    """The engine string made safe for a file name."""
    return "".join(ch if ch.isalnum() or ch in "._" else "_" for ch in engine)
