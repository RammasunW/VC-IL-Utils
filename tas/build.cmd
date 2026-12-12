@echo off
setlocal
if /i not "%VSCMD_ARG_TGT_ARCH%"=="x86" (
    echo Open an x86 Native Tools Command Prompt for Visual Studio.
    exit /b 2
)
pushd "%~dp0"
if not exist build mkdir build
cd build
cl /nologo /std:c++20 /EHsc /W4 /WX /c ..\replay.cpp
if errorlevel 1 goto fail
cl /nologo /std:c++20 /EHsc /W4 /WX ..\compare.cpp replay.obj /Fe:tas-compare.exe
if errorlevel 1 goto fail
cl /nologo /std:c++20 /EHsc /W4 /WX ..\extract_trace.cpp replay.obj /Fe:tas-extract-trace.exe
if errorlevel 1 goto fail
cl /nologo /std:c++20 /utf-8 /EHsc /W4 /WX ..\inspect_movie.cpp replay.obj user32.lib gdi32.lib comctl32.lib comdlg32.lib shell32.lib /Fe:tas-inspect.exe /link /SUBSYSTEM:WINDOWS
if errorlevel 1 goto fail
cl /nologo /std:c++20 /EHsc /W4 /WX ..\test.cpp replay.obj /Fe:tas-test.exe
if errorlevel 1 goto fail
cl /nologo /std:c++20 /EHsc /W4 /WX /LD ..\jp_probe.cpp user32.lib /Fe:tas-jp-probe.dll
if errorlevel 1 goto fail
cl /nologo /std:c++20 /utf-8 /EHsc /W4 /WX ..\probe_run.cpp ..\probe_control.cpp ..\control_hud.cpp replay.obj user32.lib gdi32.lib bcrypt.lib /Fe:tas-probe.exe /link /STACK:8388608,8388608
if errorlevel 1 goto fail
"%WINDIR%\Microsoft.NET\Framework\v4.0.30319\csc.exe" /nologo /codepage:65001 /target:winexe /warnaserror /reference:System.Windows.Forms.dll /reference:System.Drawing.dll /reference:System.Web.Extensions.dll /win32manifest:..\recording_launcher.manifest /out:tas-launcher.exe ..\recording_launcher.cs
if errorlevel 1 goto fail
copy /y ..\recording_launcher.config tas-launcher.exe.config >nul
if errorlevel 1 goto fail
tas-test.exe
if errorlevel 1 goto fail
popd
exit /b 0
:fail
popd
exit /b 1
