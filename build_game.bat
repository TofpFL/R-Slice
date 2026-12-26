@echo off
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
set HAXE_STD_PATH=C:\haxe\haxe_20250509143529_e0b355c\std
set PATH=C:\haxe\haxe_20250509143529_e0b355c;C:\Users\YalishannaZhou\haxelib\lime\8,3,2\ndll\Windows64;%PATH%
haxelib run lime build windows -release
