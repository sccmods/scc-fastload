@echo off
rem Builds tests\bench.exe and runs it on every LZX page of the installed archives: compares
rem src\lzx.h with the game's own XMemDecompress, byte for byte, and prints both throughputs.
rem   tests\run.bat [maxArchives] [repeat] [asi]
rem [asi] (e.g. out\scripts\ConvictionFastLoad.asi) tests the installed hook end to end.
rem Needs tests\data\all.idx (not in git: it is made from the game's archives) -
rem   py tools\page_index.py tests\data\all.idx "<game>\src\system\UMDS\*.umd" ...
rem and reads Conviction_game.exe from SCC_GAME_EXE (default: the usual install), read only.
setlocal
for %%I in ("%~dp0..\..\..") do set "ROOT=%%~fI"
if not defined SCC_GAME_EXE set "SCC_GAME_EXE=C:\Games\Splinter Cell Conviction\src\system\Conviction_game.exe"
if not exist "%~dp0data\all.idx" (
    echo tests\data\all.idx is missing: make it with tools\page_index.py first. 1>&2
    exit /b 2
)
call "%ROOT%\common\msvc.bat"
if errorlevel 1 exit /b 1
set "OBJ=%ROOT%\out\obj\FastLoad-tests"
if not exist "%OBJ%" mkdir "%OBJ%"
cl /nologo /std:c++17 /O2 /Oi /MT /W4 /EHs-c- /GS- /arch:SSE2 /wd4100 /wd4996 "%~dp0bench.cpp" ^
   /Fo"%OBJ%\\" /Fe"%OBJ%\bench.exe" ^
   /link /MACHINE:X86 /SAFESEH:NO /BASE:0x20000000 /DYNAMICBASE:NO /FIXED /LARGEADDRESSAWARE /INCREMENTAL:NO
if errorlevel 1 exit /b 1
"%OBJ%\bench.exe" "%SCC_GAME_EXE%" "%~dp0data\all.idx" %*
