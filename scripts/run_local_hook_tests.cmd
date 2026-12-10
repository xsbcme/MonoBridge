@echo off
setlocal
set "ROOT=%~dp0.."
set "BUILD=%ROOT%\build\vs2022-x64"

echo [1/3] configure
cmake --preset vs2022-x64
if errorlevel 1 exit /b 1

echo [2/3] build local hook tests
cmake --build "%BUILD%" --config Debug --target monobridge_hook_local_tests monobridge_native_hook_tests --parallel 8
if errorlevel 1 exit /b 1

echo [3/3] run hook tests
ctest --test-dir "%BUILD%" -C Debug -R "monobridge.hook_local|monobridge.native_hooks" --output-on-failure
if errorlevel 1 exit /b 1

echo LOCAL HOOK TESTS PASSED
endlocal
