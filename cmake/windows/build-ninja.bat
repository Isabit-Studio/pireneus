@echo off
rem Configures and builds with Ninja, from any terminal. Ninja doesn't look for Microsoft's compiler, as Visual Studio's
rem generator does : both CMake and Ninja need its environment (PATH, INCLUDE, LIB), that this loads first.
rem
rem     cmake\windows\build-ninja.bat [Debug|Release|RelWithDebInfo|MinSizeRel] [options for CMake...]
rem
rem The build goes to build-ninja-<configuration>, at the root of the repository.
setlocal

set "config=Debug"
set "options="
if not "%~1"=="" for /f "tokens=1,*" %%a in ("%*") do (
    set "config=%%a"
    set options=%%b
)

set "known="
for %%c in (Debug Release RelWithDebInfo MinSizeRel) do if /i "%config%"=="%%c" set "known=%%c"
if not defined known (
    echo Error: unknown configuration '%config%' : Debug, Release, RelWithDebInfo or MinSizeRel. 1>&2
    exit /b 1
)

for %%i in ("%~dp0..\..") do set "source=%%~fi"
set "build=%source%\build-ninja-%known%"

rem Already loaded, for x64 ? Then it's kept as it is.
if /i "%VSCMD_ARG_TGT_ARCH%"=="x64" if defined INCLUDE goto :build

set "installer=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
set "PATH=%PATH%;%installer%"
set "vs="
if exist "%installer%\vswhere.exe" for /f "usebackq delims=" %%i in (`vswhere.exe -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "vs=%%i"
if not defined vs (
    echo Error: no Visual Studio with the "Desktop development with C++" workload. 1>&2
    exit /b 1
)

call "%vs%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

:build
cmake -S "%source%" -B "%build%" -G Ninja -DCMAKE_BUILD_TYPE=%known% %options% || exit /b 1
cmake --build "%build%"
exit /b %ERRORLEVEL%