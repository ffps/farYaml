@echo off
setlocal EnableExtensions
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

set "FARSDK=%ROOT%\third_party\far-sdk"
set "YAML=%ROOT%\third_party\yaml-cpp"
set "OUT=%ROOT%\bin"

if not exist "%FARSDK%\plugin.hpp" (
    echo ERROR: FAR SDK not found
    exit /b 1
)

if not exist "%YAML%\include\yaml-cpp\yaml.h" (
    echo ERROR: yaml-cpp headers not found
    exit /b 1
)

if not exist "%YAML%\build\yaml-cpp.lib" (
    echo ERROR: yaml-cpp.lib not found
    exit /b 1
)

if not exist "%OUT%" mkdir "%OUT%"

echo Compiling plugin.cpp...

cl /nologo /EHsc /std:c++17 /MD /O2 /W3 ^
 /utf-8 /DUNICODE /D_UNICODE /DYAML_CPP_STATIC_DEFINE ^
 /I"%FARSDK%" ^
 /I"%YAML%\include" ^
 /c "%ROOT%\src\plugin.cpp" ^
 /Fo"%OUT%\FarYaml.obj"

if errorlevel 1 (
    echo.
    echo COMPILATION FAILED
    exit /b 1
)

echo Compiling resources...

rc /nologo /I"%ROOT%\src" /Fo"%OUT%\far-yaml.res" "%ROOT%\src\far-yaml.rc"

if errorlevel 1 (
    echo.
    echo RESOURCE COMPILATION FAILED
    exit /b 1
)

echo Linking plugin...

link /nologo /DLL ^
 /OUT:"%OUT%\FarYaml.dll" ^
 /DEF:"%ROOT%\src\far-yaml.def" ^
 "%OUT%\FarYaml.obj" ^
 "%OUT%\far-yaml.res" ^
 "%YAML%\build\yaml-cpp.lib" ^
 kernel32.lib user32.lib

if errorlevel 1 (
    echo.
    echo LINK FAILED
    exit /b 1
)

echo Copying help files...
copy /y "%ROOT%\help\*.hlf" "%OUT%\" >nul
copy /y "%ROOT%\readme.md" "%OUT%\" >nul

del "%OUT%\*.exp"
del "%OUT%\*.lib"
del "%OUT%\*.obj"
del "%OUT%\*.res"

echo.
echo SUCCESS: %OUT%\FarYaml.dll
