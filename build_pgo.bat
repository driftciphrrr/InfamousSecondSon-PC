@echo off
rem Profile-guided optimisation of InfamousSecondSon.exe, in two steps:
rem   build_pgo.bat gen   Builds Build\pgo-gen\InfamousSecondSon.exe, which counts what runs.
rem                       Play it for a few minutes (busy streets, views from up high), then quit;
rem                       it writes Build\pgo-gen\infamous.profraw.
rem   build_pgo.bat use   Turns that into Build\pgo\infamous.profdata and builds the optimised
rem                       game in Build\hybrid-prof.
setlocal
set "ROOT=%~dp0"
if /i "%~1"=="gen" (
    call "%ROOT%build.bat" "%ROOT%Build\pgo-gen" "-DINFAMOUS_PGO=gen" || exit /b 1
    exit /b 0
)
if /i not "%~1"=="use" (
    echo Usage: build_pgo.bat gen ^| use
    exit /b 1
)
if not exist "%ROOT%Build\pgo-gen\infamous.profraw" (
    echo No profile yet: run Build\pgo-gen\InfamousSecondSon.exe and play first.
    exit /b 1
)
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -prerelease -products * -property installationPath`) do set "VS=%%i"
if not exist "%ROOT%Build\pgo" mkdir "%ROOT%Build\pgo"
"%VS%\VC\Tools\Llvm\x64\bin\llvm-profdata.exe" merge -o "%ROOT%Build\pgo\infamous.profdata" "%ROOT%Build\pgo-gen\infamous.profraw" || exit /b 1
call "%ROOT%build.bat" "%ROOT%Build\hybrid-prof" "-DINFAMOUS_PGO=%ROOT%Build\pgo\infamous.profdata" || exit /b 1
