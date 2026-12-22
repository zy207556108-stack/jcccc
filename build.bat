@echo off
setlocal
set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" goto :novcvars
call "%VCVARS%" >nul
if errorlevel 1 exit /b 1

set "GEN=Ninja"
where ninja >nul 2>&1
if errorlevel 1 set "GEN=NMake Makefiles"

cmake -S . -B build -G "%GEN%" -DCMAKE_BUILD_TYPE=RelWithDebInfo
if errorlevel 1 exit /b 1
cmake --build build
if errorlevel 1 exit /b 1
exit /b 0

:novcvars
echo vcvars64.bat not found: %VCVARS%
exit /b 1
