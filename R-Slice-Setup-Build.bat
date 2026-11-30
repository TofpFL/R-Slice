@echo off
setlocal EnableDelayedExpansion
title R-Slice Setup and Build
cd /d "%~dp0"

rem ============================================================
rem  R-Slice Setup & Build
rem  One-shot pipeline: preflight -> submodules -> haxelibs ->
rem  hxcpp C++20 patch -> lime setup -> RAID engine libs ->
rem  asset check -> lime build windows -release
rem
rem  Full output is mirrored to setup-build.log in the repo root.
rem ============================================================

set "LOG=%~dp0setup-build.log"

if not exist "project.hxp" (
    echo [FAIL] project.hxp not found - run this script from the repo root.
    exit /b 1
)

rem ---- truncate log, write header ----
> "%LOG%" echo ============================================================
>>"%LOG%" echo  R-Slice Setup ^& Build
>>"%LOG%" echo  %DATE% %TIME%
>>"%LOG%" echo  Root: %CD%
>>"%LOG%" echo ============================================================

echo ============================================================
echo  R-Slice Setup ^& Build
echo  Log: %LOG%
echo ============================================================
echo.

rem ============================================================
rem  Step 0 - Preflight tool checks
rem ============================================================
call :step "Step 0/7 - Checking required tools"

set "MISSING="
where git     >nul 2>nul || set "MISSING=!MISSING! git"
where haxe    >nul 2>nul || set "MISSING=!MISSING! haxe"
where haxelib >nul 2>nul || set "MISSING=!MISSING! haxelib"
where cmake   >nul 2>nul || set "MISSING=!MISSING! cmake"

if defined MISSING (
    call :fail "Missing tools:%MISSING%"
    echo        Install them and re-run:
    echo          git:   https://git-scm.com
    echo          haxe:  https://haxe.org  ^(haxelib ships with it^)
    echo          cmake: https://cmake.org  ^(version 3.20 or newer^)
    exit /b 1
)
echo [OK] git / haxe / haxelib / cmake found

rem Visual Studio 2022 C++ workload (MSVC v143 + Windows SDK)
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    call :fail "Visual Studio Installer (vswhere) not found - cannot locate MSVC."
    echo        Install Visual Studio 2022 Build Tools with the C++ workload:
    echo        https://aka.ms/vs/17/release/vs_BuildTools.exe
    exit /b 1
)
set "VSINSTALL="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
if not defined VSINSTALL (
    call :fail "Visual Studio C++ workload not found."
    echo        Install 'MSVC v143 - VS 2022 C++ x64/x86 build tools' and the
    echo        Windows 10/11 SDK via https://aka.ms/vs/17/release/vs_BuildTools.exe
    exit /b 1
)
echo [OK] MSVC found: !VSINSTALL!

rem HAXE_STD_PATH sanity - a stale value silently breaks the hxcpp build
set "HAXEDIR="
for /f "usebackq delims=" %%h in (`where haxe`) do if not defined HAXEDIR set "HAXEDIR=%%~dph"
if defined HAXEDIR if exist "!HAXEDIR!std" (
    if defined HAXE_STD_PATH if not exist "%HAXE_STD_PATH%" (
        call :warn "HAXE_STD_PATH=%HAXE_STD_PATH% does not exist - overriding for this build"
    )
    if not "%HAXE_STD_PATH%"=="!HAXEDIR!std" set "HAXE_STD_PATH=!HAXEDIR!std"
)
if defined HAXE_STD_PATH echo [OK] HAXE_STD_PATH=!HAXE_STD_PATH!
echo.

rem ============================================================
rem  Step 1 - Git submodules
rem ============================================================
call :step "Step 1/7 - Git submodules"

echo [*] git submodule update --init --recursive
call :run "git submodule update --init --recursive"
if errorlevel 1 exit /b 1
echo [OK] submodules updated ^(or none configured - assets may come from the release zip^)

rem ============================================================
rem  Step 2 - HMM / haxelib dependencies
rem ============================================================
call :step "Step 2/7 - Haxe dependencies (hmm install)"

rem Funkin's patched haxelib/hmm are recommended by the project docs -
rem install them up front so git-based haxelibs resolve correctly.
echo [*] Ensuring FunkinCrew haxelib/hmm...
call :run "haxelib --global git haxelib https://github.com/FunkinCrew/haxelib.git"
if errorlevel 1 exit /b 1
call :run "haxelib --global git hmm https://github.com/FunkinCrew/hmm.git"
if errorlevel 1 exit /b 1

rem Pick the hmm invocation: standalone binary if on PATH, else via haxelib
set "HMMCMD=hmm"
where hmm >nul 2>nul
if errorlevel 1 set "HMMCMD=haxelib run hmm"

echo [*] !HMMCMD! install   (reads hmm.json - first run downloads a lot)
echo     First run downloads every haxelib - can take 10+ min.
echo     Output is in setup-build.log; stdin is closed so haxelib
echo     overwrite prompts cannot block the script.
call :run "!HMMCMD! install < nul"
if errorlevel 1 exit /b 1
echo [OK] haxelibs installed

rem ============================================================
rem  Step 3 - hxcpp C++20 patch
rem ============================================================
call :step "Step 3/7 - hxcpp C++20 compatibility patch"

rem raid_bridge.cpp compiles as C++20 and includes hxcpp.h; under MSVC
rem C++20 the min/max macros break std::numeric_limits^<T^>::max() etc.
rem The patch #undefs them and fixes a Sys.cpp ternary type error.
set "PATCH=%~dp0tools\patches\hxcpp-cxx20.patch"
if not exist "%PATCH%" (
    call :fail "Patch file missing: %PATCH%"
    exit /b 1
)

set "HXCPP_DIR="
if exist ".haxelib\hxcpp\git\include\hxcpp.h" set "HXCPP_DIR=.haxelib\hxcpp\git"
if not defined HXCPP_DIR (
    for /d %%d in (".haxelib\hxcpp\*") do (
        if exist "%%d\include\hxcpp.h" set "HXCPP_DIR=%%d"
    )
)
if not defined HXCPP_DIR (
    call :warn "hxcpp not found under .haxelib\hxcpp - skipping patch."
    call :warn "If the C++ build later fails with min/max or numeric_limits errors, re-run after 'hmm install'."
    goto :patch_done
)

echo [*] hxcpp located at: !HXCPP_DIR!
findstr /C:"#undef min" "!HXCPP_DIR!\include\hxcpp.h" >nul 2>nul
if not errorlevel 1 (
    echo [OK] patch already applied
    goto :patch_done
)

echo [*] Applying %PATCH%
pushd "%HXCPP_DIR%"
git apply --whitespace=nowarn "%PATCH%" >>"%LOG%" 2>&1
set "RC=%ERRORLEVEL%"
popd
if not "%RC%"=="0" (
    call :fail "Could not apply hxcpp C++20 patch to !HXCPP_DIR!."
    echo        Apply %PATCH% manually, or check whether your hxcpp
    echo        version has drifted from the patch context.
    exit /b 1
)
echo [OK] hxcpp patched for C++20
:patch_done
echo.

rem ============================================================
rem  Step 4 - Lime setup + hxcpp build tool
rem ============================================================
call :step "Step 4/7 - Lime setup and hxcpp build tool"

echo [*] haxelib run lime setup   (first run downloads lime's tools)
call :runlive "haxelib run lime setup"
if errorlevel 1 exit /b 1

rem Compile the hxcpp codegen tool (same step CI performs).
set "HXCPP_TOOLS="
if exist ".haxelib\hxcpp\git\tools\hxcpp\compile.hxml" set "HXCPP_TOOLS=.haxelib\hxcpp\git\tools\hxcpp"
if not defined HXCPP_TOOLS (
    for /d %%d in (".haxelib\hxcpp\*") do (
        if exist "%%d\tools\hxcpp\compile.hxml" set "HXCPP_TOOLS=%%d\tools\hxcpp"
    )
)
if not defined HXCPP_TOOLS goto :no_hxcpp_tools
echo [*] Compiling hxcpp build tool (!HXCPP_TOOLS!)
pushd "%HXCPP_TOOLS%"
haxe compile.hxml >>"%LOG%" 2>&1
set "RC=%ERRORLEVEL%"
popd
if not "%RC%"=="0" goto :hxcpp_tools_warn
echo [OK] hxcpp build tool ready
goto :hxcpp_tools_done
:hxcpp_tools_warn
call :warn "hxcpp tool compile reported errors - lime build will retry via buildHxCppTools()."
goto :hxcpp_tools_done
:no_hxcpp_tools
call :warn "hxcpp compile.hxml not found - skipping (lime build handles it)."
:hxcpp_tools_done
echo.

rem ============================================================
rem  Step 5 - RAID engine libraries
rem ============================================================
call :step "Step 5/7 - RAID engine libraries (cmake/MSVC)"

call :runlive "cmd /c tools\build_engine.bat windows"
if errorlevel 1 exit /b 1

set "LIBFAIL="
if not exist "engine\build-msvc\Release\gh_core.lib"  set "LIBFAIL=!LIBFAIL! gh_core.lib"
if not exist "engine\build-msvc\Release\gh_lua.lib"   set "LIBFAIL=!LIBFAIL! gh_lua.lib"
if not exist "engine\build-msvc\Release\gh_miniz.lib" set "LIBFAIL=!LIBFAIL! gh_miniz.lib"
if defined LIBFAIL (
    call :fail "Engine libs missing after build:%LIBFAIL%"
    echo        The game links these from engine\build-msvc\Release\ -
    echo        see engine\README.md and setup-build.log.
    exit /b 1
)
echo [OK] gh_core.lib / gh_lua.lib / gh_miniz.lib present
echo.

rem ============================================================
rem  Step 6 - Asset pack verification
rem ============================================================
call :step "Step 6/7 - Asset pack verification"

set "ASSETFAIL="
if not exist "assets\songs" set "ASSETFAIL=!ASSETFAIL! assets\songs"
if not exist "assets\videos" set "ASSETFAIL=!ASSETFAIL! assets\videos"
if not exist "art" set "ASSETFAIL=!ASSETFAIL! art"

rem assets\songs should contain chart folders
set "SONGCOUNT=0"
if exist "assets\songs" (
    for /d %%s in ("assets\songs\*") do set /a SONGCOUNT+=1
)
if "%SONGCOUNT%"=="0" set "ASSETFAIL=!ASSETFAIL! assets\songs(empty)"

if defined ASSETFAIL (
    call :fail "Asset pack incomplete - missing:%ASSETFAIL%"
    echo        The V-Slice asset set is NOT in git. Download
    echo        'assets-vslice.zip' from the repo's Releases page and
    echo        extract it into the repository root so assets\ and art\
    echo        appear at the top level. See README.md - 'Installing the assets'.
    exit /b 1
)
echo [OK] assets\songs (%SONGCOUNT% songs), assets\videos, art\ verified
echo.

rem ============================================================
rem  Step 7 - Final game build
rem ============================================================
call :step "Step 7/7 - Building R-Slice.exe  (lime build windows -release)"

call :runlive "haxelib run lime build windows -release"
if errorlevel 1 exit /b 1

if not exist "export\release\windows\bin\R-Slice.exe" (
    call :fail "lime build reported success but R-Slice.exe was not produced."
    echo        Check export\release\windows\ for errors; full log: %LOG%
    exit /b 1
)

echo.
echo ============================================================
echo  [SUCCESS] R-Slice built successfully!
echo  Output: %CD%\export\release\windows\bin\R-Slice.exe
echo  Log:    %LOG%
echo ============================================================
echo.
exit /b 0


rem ============================================================
rem  Helpers  (call :name "args" - every caller MUST check
rem  errorlevel afterwards; helpers return 1 on failure)
rem ============================================================

rem :step "title" - banner on console + log
:step
set "STEPTITLE=%~1"
echo.
echo ------------------------------------------------------------
echo  %STEPTITLE%
echo ------------------------------------------------------------
>>"%LOG%" echo.
>>"%LOG%" echo ------------------------------------------------------------
>>"%LOG%" echo  %STEPTITLE%
>>"%LOG%" echo ------------------------------------------------------------
exit /b 0

rem :run "command" - run quietly, output appended to log only
:run
set "RCMD=%~1"
echo(>>"%LOG%" echo [CMD] %RCMD%
echo [*] %RCMD%   (output in setup-build.log)
%RCMD% >>"%LOG%" 2>&1
set "RC=%ERRORLEVEL%"
if not "%RC%"=="0" (
    echo.
    echo [FAIL] Command failed ^(exit %RC%^) : %RCMD%
    echo        See setup-build.log for details.
    exit /b 1
)
echo [OK]
exit /b 0

rem :runlive "command" - live console output AND log capture.
rem   The command runs inside PowerShell so its real exit code
rem   propagates back to cmd's ERRORLEVEL.
:runlive
set "LCMD=%~1"
echo(>>"%LOG%" echo [CMD] %LCMD%
echo.
echo [*] %LCMD%
echo     (live output - also saved to setup-build.log)
powershell -NoProfile -Command "& { %LCMD% } 2>&1 | ForEach-Object { Write-Output $_; Add-Content -LiteralPath '%LOG%' -Value $_ -Encoding UTF8 }; exit $LASTEXITCODE"
set "RC=%ERRORLEVEL%"
if not "%RC%"=="0" (
    echo.
    echo [FAIL] Command failed ^(exit %RC%^) : %LCMD%
    echo        See setup-build.log for details.
    exit /b 1
)
echo.
echo [OK]
exit /b 0

rem :warn "message" - non-fatal warning
:warn
echo [WARN] %~1
echo [WARN] %~1>>"%LOG%"
exit /b 0

rem :fail "message" - fatal error; prints guidance, returns 1
rem   Caller must follow with: exit /b 1
:fail
echo.
echo ============================================================
echo  [FAIL] %~1
echo ============================================================
echo        Details: %LOG%
echo ============================================================
echo.
exit /b 1