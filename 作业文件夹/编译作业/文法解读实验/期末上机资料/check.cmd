@echo off
setlocal EnableExtensions DisableDelayedExpansion
rem Run from the source directory. A fresh directory keeps all old files intact.
for %%F in (parser.c testfile.txt mars-2026-BUAA.jar) do if not exist "%%F" (
    echo Missing %%F in "%CD%"
    exit /b 1
)
set "run=exam-run-%RANDOM%-%RANDOM%"
mkdir "%run%" || exit /b 1
echo Results: "%CD%\%run%"
gcc -Wall -Wextra -std=c11 parser.c token.c syntax_tree.c error_list.c symbol.c semantic.c ir.c ir_gen.c optimize.c mips.c -o "%run%\compiler.exe"
if errorlevel 1 exit /b 1
for %%M in (no-opt opt) do (
    call :test %%M
    if errorlevel 1 exit /b 1
)
fc.exe /b "%run%\no-opt\mars.txt" "%run%\opt\mars.txt" >nul
if errorlevel 1 (
    echo Outputs differ. Compare both mars.txt files.
    exit /b 1
)
echo Both MARS outputs match. Check the printed result against the expected answer.
exit /b 0

:test
echo ==== %1 ====
mkdir "%run%\%1" || exit /b 1
copy /y "testfile.txt" "%run%\%1\testfile.txt" >nul || exit /b 1
if exist input.txt (
    copy /y "input.txt" "%run%\%1\input.txt" >nul || exit /b 1
) else (
    type nul > "%run%\%1\input.txt"
)
pushd "%run%\%1" || exit /b 1
..\compiler.exe --%1
set "rc=%errorlevel%"
if not exist error.txt goto fail
for %%F in (error.txt) do if %%~zF GTR 0 (
    type error.txt
    echo Front-end errors. MARS skipped.
    popd
    exit /b 1
)
if not "%rc%"=="0" goto fail
if not exist mips.txt goto fail
for %%F in (mips.txt) do if %%~zF EQU 0 goto fail
java -jar ..\..\mars-2026-BUAA.jar mips.txt < input.txt > mars.txt
set "rc=%errorlevel%"
type mars.txt
if not "%rc%"=="0" goto fail
if not exist instruction_statistics.json goto fail
powershell.exe -NoProfile -Command "$s=Get-Content -Raw instruction_statistics.json | ConvertFrom-Json; if ($null -eq $s.finalCycles) {exit 1}; Write-Host ('finalCycles = ' + $s.finalCycles)"
if errorlevel 1 goto fail
popd
exit /b 0
:fail
echo Check compiler, input, MARS diagnostics and generated files in "%CD%".
popd
exit /b 1
