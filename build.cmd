@echo off
if "%1"=="" set "1=x64"

set PLT=%1
set CFG=Release

:: Detect Visual Studio installation using vswhere if available
set VSWhere=vswhere.exe
for %%I in (C:\Program Files*\Microsoft Visual Studio\Contributions\VsWhere\VsWhere*) do set VSWhere=%%I
for %%I in (C:\Program Files\Microsoft Visual Studio\*\Contributions\VsWhere\VsWhere*) do set VSWhere=%%I
for %%I in (C:\Program Files (x86)*\Microsoft Visual Studio\*\Contributions\VsWhere\VsWhere*) do set VSWhere=%%I
if not exist "%VSWhere%" (
    echo VSWhere not found. Falling back to hardcoded path.
    set VSWhere=C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\Tools\VsWhere\vswhere.exe
)

if exist "%VSWhere%" (
    for /f "tokens=*" %%a in ('"%VSWhere%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Clang.clang-toolchain Microsoft.VisualStudio.VC.CMake.AuxiliaryTargets -property installationPath') do set VSINSTALLPATH=%%a
    if not "%VSINSTALLPATH%"=="" (
        set CommonTools=%VSINSTALLPATH%\Common7\Tools
    )
)

if not defined CommonTools (
    echo VS installation not found.
    exit /b 1
)

:: Set up Visual Studio environment
if "%PLT%"=="x64" (
    call "%CommonTools%\Auxiliary\Build\vcvars64.bat" >nul
)
if "%PLT%"=="x86" (
    call "%CommonTools%\Auxiliary\Build\vcvarsx86_amd64.bat" >nul
)

:: Run build
MSBuild StereovisionHacks.sln /p:Configuration=%CFG% /p:Platform=%PLT% /p:PlatformToolset=v145 /m /v:minimal 2>&1 | findstr /I "error warning Build succeeded failed"