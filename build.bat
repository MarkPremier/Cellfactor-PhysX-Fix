@echo off
REM Build the 32-bit PhysXLoader.dll shim for CellFactor: Revolution
REM Optional: set PHYSX284_SDK and PHYSX264_SDK to the "SDKs" folders of the PhysX
REM 2.8.4 and 2.6.4 SDKs to include the experimental 2.8.4 GPU bridge
REM (bridge284.cpp + mirror264.cpp, enabled with GpuBridgeTest=1).
cd /d %~dp0
where cl >nul 2>&1
if %ERRORLEVEL% neq 0 call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars32.bat" >nul 2>&1
cd /d %~dp0
set BRIDGE=
if not defined PHYSX284_SDK goto link
if not defined PHYSX264_SDK goto link
cl /nologo /c /O2 /MT /W3 /EHsc /DWIN32 /D_CRT_SECURE_NO_WARNINGS /I"%PHYSX284_SDK%\Physics\include" /I"%PHYSX284_SDK%\Foundation\include" /I"%PHYSX284_SDK%\PhysXLoader\include" /I"%PHYSX284_SDK%\Cooking\include" bridge284.cpp
if %ERRORLEVEL% neq 0 ( echo BUILD FAILED & exit /b 1 )
cl /nologo /c /O2 /MT /W3 /EHsc /DWIN32 /D_CRT_SECURE_NO_WARNINGS /I"%PHYSX264_SDK%\Physics\include" /I"%PHYSX264_SDK%\Foundation\include" /I"%PHYSX264_SDK%\PhysXLoader\include" mirror264.cpp
if %ERRORLEVEL% neq 0 ( echo BUILD FAILED & exit /b 1 )
set BRIDGE=bridge284.obj mirror264.obj /DHAVE_BRIDGE284
:link
cl /nologo /O2 /MT /W3 /LD /EHsc /D_CRT_SECURE_NO_WARNINGS %BRIDGE% PhysXLoader.cpp /Fe:PhysXLoader.dll /link /DEF:PhysXLoader.def /MACHINE:X86
if %ERRORLEVEL% neq 0 ( echo BUILD FAILED & exit /b 1 )
echo Build OK: PhysXLoader.dll %BRIDGE%
