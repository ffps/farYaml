@echo off
setlocal EnableExtensions EnableDelayedExpansion
set "ROOT=%~dp0"
set "ROOT=%ROOT:~0,-1%"

set "VS=C:\Program Files (x86)\Microsoft Visual Studio\2017\BuildTools"
set "MSVC=%VS%\VC\Tools\MSVC\14.16.27023"
set "SDK=C:\Program Files (x86)\Windows Kits\10"
set "SDKVER=10.0.17763.0"

set "PATH=%MSVC%\bin\Hostx64\x64;%SDK%\bin\%SDKVER%\x64;%PATH%"
set "INCLUDE=%MSVC%\include;%SDK%\Include\%SDKVER%\shared;%SDK%\Include\%SDKVER%\ucrt;%SDK%\Include\%SDKVER%\um;%SDK%\Include\%SDKVER%\winrt"
set "LIB=%MSVC%\lib\x64;%SDK%\Lib\%SDKVER%\ucrt\x64;%SDK%\Lib\%SDKVER%\um\x64"
set "LIBPATH=%MSVC%\lib\x64;%MSVC%\lib\onecore\x64;%SDK%\References"

set "YAML=%ROOT%\third_party\yaml-cpp"
set "SRC=%YAML%\src"
set "OBJ=%YAML%\build-obj"
set "OUT=%YAML%\build"

if not exist "%YAML%\include\yaml-cpp\yaml.h" (
  echo ERROR: yaml-cpp sources not found. Run get-deps.cmd first.
  exit /b 1
)
if not exist "%OBJ%" mkdir "%OBJ%"
if not exist "%OUT%" mkdir "%OUT%"

echo Building yaml-cpp with MSVC 14.16...
for %%F in ("%SRC%\*.cpp") do (
  echo   %%~nxF
  cl /nologo /c /EHsc /MD /O2 /W3 /std:c++14 /DYAML_CPP_STATIC_DEFINE ^
    /I"%YAML%\include" /Fo"%OBJ%\%%~nF.obj" "%%~fF"
  if errorlevel 1 exit /b 1
)

echo Creating static library...
lib /nologo /OUT:"%OUT%\yaml-cpp.lib" "%OBJ%\*.obj"
if errorlevel 1 exit /b 1

echo.
echo SUCCESS: %OUT%\yaml-cpp.lib
