@echo off
setlocal
cd /d "%~dp0"
if not exist third_party mkdir third_party
if not exist third_party\yaml-cpp (
  git clone --depth 1 --branch 0.8.0 https://github.com/jbeder/yaml-cpp.git third_party\yaml-cpp || exit /b 1
)
echo Dependencies downloaded. Build yaml-cpp as described in README.md.
