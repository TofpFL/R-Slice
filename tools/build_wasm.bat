@echo off
REM Build the raid_engine WASM module for the raidtool-web site.
REM Requires emsdk activated (emsdk_env.bat) or emcc on PATH.
setlocal
cd /d "%~dp0.."

where emcc >nul 2>nul
if errorlevel 1 (
    if exist "%USERPROFILE%\emsdk\emsdk_env.bat" call "%USERPROFILE%\emsdk\emsdk_env.bat" >nul
)
where emcc >nul 2>nul
if errorlevel 1 ( echo emcc not found - install/activate emsdk first & exit /b 1 )

if not exist site\wasm\obj mkdir site\wasm\obj
for %%f in (miniz miniz_tinfl miniz_tdef) do (
    emcc -O2 -I engine\build\_deps\miniz-src -I engine\cmake -c engine\build\_deps\miniz-src\%%f.c -o site\wasm\obj\%%f.o || exit /b 1
)

em++ -O2 -std=c++17 ^
    -I engine\src -I engine\build\_deps\miniz-src -I engine\cmake ^
    -sWASM=1 -sALLOW_MEMORY_GROWTH=1 ^
    -sEXPORTED_FUNCTIONS=_raid_cmd,_malloc,_free ^
    -sEXPORTED_RUNTIME_METHODS=ccall,cwrap ^
    -sMODULARIZE=1 ^
    -o site\wasm\raid_engine.js ^
    engine\src\raid_wasm.cpp engine\src\raid.cpp engine\src\raid_chart.cpp ^
    engine\src\chart.cpp engine\src\chart_stream.cpp engine\src\modchart.cpp ^
    engine\src\psych.cpp engine\src\visuals.cpp engine\src\json.cpp ^
    site\wasm\obj\miniz.o site\wasm\obj\miniz_tinfl.o site\wasm\obj\miniz_tdef.o || exit /b 1

echo built site\wasm\raid_engine.js + raid_engine.wasm
