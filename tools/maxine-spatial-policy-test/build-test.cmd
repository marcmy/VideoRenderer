@echo off
setlocal
cd /d %~dp0

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%A in (`"%VSWHERE%" -latest -products * -property installationPath -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64`) do set "VS_PATH=%%A"
if not defined VS_PATH (
  echo Visual Studio not found.
  exit /b 1
)

call "%VS_PATH%\Common7\Tools\VsDevCmd.bat" -arch=amd64 >nul
if errorlevel 1 exit /b %errorlevel%

if exist MaxineSpatialPolicyTest.exe del /q MaxineSpatialPolicyTest.exe

cl /nologo /std:c++20 /EHsc /W4 /WX MaxineSpatialPolicyTest.cpp /Fe:MaxineSpatialPolicyTest.exe
if errorlevel 1 exit /b %errorlevel%

rem A failed assert exits with a negative code, which "if errorlevel 1" does not catch.
MaxineSpatialPolicyTest.exe
if %errorlevel% neq 0 exit /b 1

if exist CudaLifecycleLockTest.exe del /q CudaLifecycleLockTest.exe
cl /nologo /std:c++20 /EHsc /W4 /WX CudaLifecycleLockTest.cpp /Fe:CudaLifecycleLockTest.exe
if errorlevel 1 exit /b %errorlevel%
CudaLifecycleLockTest.exe
if %errorlevel% neq 0 exit /b 1

if exist SourceBitrateTest.exe del /q SourceBitrateTest.exe
cl /nologo /std:c++20 /EHsc /W4 /WX /DUNICODE /D_UNICODE SourceBitrateTest.cpp /Fe:SourceBitrateTest.exe /link strmiids.lib ole32.lib
if errorlevel 1 exit /b %errorlevel%
SourceBitrateTest.exe
if %errorlevel% neq 0 exit /b 1

set "FIXTURE=%~dp0..\..\_test-validation\maxine-spatial-policy"
if not exist "%FIXTURE%" mkdir "%FIXTURE%"
call py -3 prepare-path-test.py --output "%FIXTURE%\MaxineTargetTest.cpp"
if errorlevel 1 exit /b %errorlevel%
cl /nologo /std:c++20 /EHsc /W4 /WX /D_WIN64 "%FIXTURE%\MaxineTargetTest.cpp" /Fo:"%FIXTURE%\MaxineTargetTest.obj" /Fe:"%FIXTURE%\MaxineTargetTest.exe"
if errorlevel 1 exit /b %errorlevel%
"%FIXTURE%\MaxineTargetTest.exe"
if %errorlevel% neq 0 exit /b 1
call py -3 test_maxine_interop_contract.py
exit /b %errorlevel%
