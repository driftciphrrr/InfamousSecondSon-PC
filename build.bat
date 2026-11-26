@echo off
rem Builds InfamousSecondSon.exe with Visual Studio's clang-cl and Ninja.
rem   build.bat            Release build in Build\release
rem   build.bat <folder>   Release build in that folder
rem   build.bat <folder> -DNAME=VALUE ...   ...with up to three more CMake settings
rem                                           (build_pgo.bat uses this)
rem The engine and app are built with ThinLTO (-DINFAMOUS_LTO=OFF turns it off for quicker
rem links while iterating); /Gw lets the linker drop unused globals as well as functions.
setlocal
set "ROOT=%~dp0"
set "BUILD=%~1"
if "%BUILD%"=="" set "BUILD=%ROOT%Build\release"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS (
    echo Visual Studio with the C++ tools and clang-cl was not found.
    exit /b 1
)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "PATH=%VS%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VS%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%"

cmake -S "%ROOT%." -B "%BUILD%" -G Ninja -DCMAKE_BUILD_TYPE=Release ^
    -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl ^
    -DINFAMOUS_LTO=ON ^
    "-DCMAKE_CXX_FLAGS_RELEASE=/O2 /Ob2 /Gw /DNDEBUG /Z7" ^
    "-DCMAKE_C_FLAGS_RELEASE=/O2 /Ob2 /Gw /DNDEBUG /Z7" ^
    "-DCMAKE_EXE_LINKER_FLAGS_RELEASE=/DEBUG:FULL /OPT:REF /OPT:ICF" %2 %3 %4 || exit /b 1
cmake --build "%BUILD%" --parallel || exit /b 1
echo.
echo Built "%BUILD%\InfamousSecondSon.exe"
