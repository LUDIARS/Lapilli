@echo off
rem Revisor verification for Lapilli native (C++): build Lapilli::core and run its ctest.
rem Crypto (OpenSSL), net (Boost) and one-shot are off: this host has neither library installed.
rem The pnpm packages are not built here (no pnpm on the review host); cpp/ needs a system SQLite.
rem Usage: scripts\verify.cmd   (builds into build-native\ at the repository root)
setlocal
set "ROOT=%~dp0.."
set "BUILD=%ROOT%\build-native"

cmake -S "%ROOT%\native" -B "%BUILD%" -DLAPILLI_NATIVE_TESTS=ON -DLAPILLI_NATIVE_CRYPTO=OFF -DLAPILLI_NATIVE_NET=OFF -DLAPILLI_NATIVE_ONE_SHOT=OFF || exit /b 1
cmake --build "%BUILD%" --config Release --parallel 4 || exit /b 1
ctest --test-dir "%BUILD%" -C Release --timeout 600 --output-on-failure || exit /b 1
