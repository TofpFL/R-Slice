# raidtool-web

Online version of `raidtool.exe` — the same `raid_engine` commands compiled to
WebAssembly, running entirely in the browser. Drop a `.raid` file (or several,
for batch) and pick an action; output streams into the log pane exactly like
the desktop tool.

## Deploy

Static site — publish the contents of this directory to GitHub Pages:

```sh
# from repo root, copy into docs/ or a gh-pages branch, then push
cp -r site/* docs/
```

No build step is needed at runtime; `wasm/raid_engine.js` +
`wasm/raid_engine.wasm` are checked in.

## Rebuild the engine

Requires [emsdk](https://emsdk.github.io) activated in your shell:

```sh
tools/build_wasm.sh    # or tools\build_wasm.bat on Windows
```

This compiles `engine/src/raid_wasm.cpp` (the `raid_cmd` dispatch) plus the
reader/decode sources into `site/wasm/`. `raid_wasm.cpp` is wrapped in
`#ifdef __EMSCRIPTEN__` so native builds are unaffected.

## Commands

| Button    | raid_engine cmd | Notes                                  |
|-----------|-----------------|----------------------------------------|
| VERIFY    | `verify`        | full decode integrity check            |
| INFO      | `info`          | version, events, chunks, patterns      |
| META      | `meta`          | chart metadata JSON                    |
| STACKSUMS | `stacksums`     | stack-weighted player/opponent totals  |
| WINDOW    | `window`        | needs EXTRA ARGS: `startMs endMs`      |
| PATTERNS  | `patterns`      | optional EXTRA ARGS range in ms        |

Desktop-only actions (CONVERT, UPGRADE, STREAMTEST, DISCREPANCY, FLP import)
are not in the WASM build — they need filesystem write access or extra deps.

## Files

- `index.html` / `app.js` — raidtool-style UI (drag-drop, batch, log pane, save log)
- `worker.js` — hosts the emscripten module off the UI thread (like the
  desktop tool's background job)
- `wasm/` — generated emscripten output (~160 KB wasm, ~60 KB js glue)
- `test_wasm.py` — dev harness that runs the wasm under Python wasmtime
  (useful for headless verification: `python test_wasm.py <file.raid> info`)
