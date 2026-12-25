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
Serve the browser demo on localhost: python3 web/serve.py [--port 8000] [--build build-wasm]
"""

import argparse
import http.server
import pathlib

WEB = pathlib.Path(__file__).resolve().parent

TYPES = {".html": "text/html", ".css": "text/css", ".js": "text/javascript", ".wasm": "application/wasm"}


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--port", type=int, default=8000)
    parser.add_argument(
        "--build",
        type=pathlib.Path,
        default=WEB.parent / "build-wasm",
        help="wasm build directory (default: build-wasm)",
    )
    args = parser.parse_args()

    # Only these files are served
    files = {f"/{name}": WEB / name for name in ("index.html", "app.js", "worklet.js", "style.css")}
    files["/"] = WEB / "index.html"
    files["/bibby_web.wasm"] = args.build.resolve() / "bibby_web.wasm"
    if not files["/bibby_web.wasm"].is_file():
        parser.exit(1, f"{files['/bibby_web.wasm']} not found. Build it first, see README.md.\n")

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            path = files.get(self.path.split("?")[0])
            if path is None or not path.is_file():
                self.send_error(404)
                return
            body = path.read_bytes()
            self.send_response(200)
            self.send_header("Content-Type", TYPES[path.suffix])
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *_):
            pass

    with http.server.ThreadingHTTPServer(("127.0.0.1", args.port), Handler) as server:
        print(f"Bibby demo on http://localhost:{server.server_address[1]}  (Ctrl+C to stop)", flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
