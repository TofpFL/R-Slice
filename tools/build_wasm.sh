#!/usr/bin/env bash
# Build the raid_engine WASM module + raidtool-web static site into site/.
# Requires emsdk (https://emsdk.github.io) activated in this shell.
set -euo pipefail
cd "$(dirname "$0")/.."

# emsdk must be on PATH; if it lives at ~/emsdk or C:/Users/*/emsdk, source it.
if ! command -v emcc >/dev/null 2>&1; then
    for d in "$HOME/emsdk" "/c/Users/*/emsdk"; do
        [ -f "$d/emsdk_env.sh" ] && . "$d/emsdk_env.sh" >/dev/null && break
    done
fi
command -v emcc >/dev/null || { echo "emcc not found - install/activate emsdk first"; exit 1; }

mkdir -p site/wasm/obj
for f in miniz miniz_tinfl miniz_tdef; do
    emcc -O2 -I engine/build/_deps/miniz-src -I engine/cmake \
        -c "engine/build/_deps/miniz-src/$f.c" -o "site/wasm/obj/$f.o"
done

em++ -O2 -std=c++17 \
    -I engine/src -I engine/build/_deps/miniz-src -I engine/cmake \
    -sWASM=1 -sALLOW_MEMORY_GROWTH=1 \
    -sEXPORTED_FUNCTIONS=_raid_cmd,_malloc,_free \
    -sEXPORTED_RUNTIME_METHODS=ccall,cwrap \
    -sMODULARIZE=1 \
    -o site/wasm/raid_engine.js \
    engine/src/raid_wasm.cpp engine/src/raid.cpp engine/src/raid_chart.cpp \
    engine/src/chart.cpp engine/src/chart_stream.cpp engine/src/modchart.cpp \
    engine/src/psych.cpp engine/src/visuals.cpp engine/src/json.cpp \
    site/wasm/obj/miniz.o site/wasm/obj/miniz_tinfl.o site/wasm/obj/miniz_tdef.o

echo "built site/wasm/raid_engine.{js,wasm}"
