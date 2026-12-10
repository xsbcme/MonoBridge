@echo off
setlocal
rem The framework compiler needs no native library search paths. Do not inherit
rem incomplete Visual Studio LIB entries into this child compiler process.
set "LIB="
rem Compiles and runs the managed ObjectTable tests with the Windows .NET Framework 4
rem compiler. This is the repeatable counterpart to the native CTest targets.
set "ROOT=%~dp0.."
pushd "%ROOT%\managed" || exit /b 1

set "CSC=C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe"
if not exist "%CSC%" set "CSC=C:\Windows\Microsoft.NET\Framework\v4.0.30319\csc.exe"
if not exist "%CSC%" (
    echo csc.exe not found under Windows .NET Framework 4
    exit /b 2
)

"%CSC%" /nologo /target:exe /out:managed_bridge_tests.exe MonoBridge.Managed\*.cs MonoBridge.Managed.Tests\ObjectTableTests.cs
if errorlevel 1 (
    echo managed bridge compilation failed
    exit /b 3
)

managed_bridge_tests.exe
set "RESULT=%ERRORLEVEL%"
popd
exit /b %RESULT%
