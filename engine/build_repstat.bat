call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d C:\Users\YalishannaZhou\Downloads\R-Slice-Main\engine
cl /std:c++20 /O2 /EHsc /nologo /I src tests\repstat.cpp build-msvc\Release\gh_core.lib build-msvc\Release\gh_miniz.lib build-msvc\Release\gh_lua.lib /Fe:build-msvc\Release\repstat.exe
