@echo off
:: Builds the tests with CMake and runs them, the same commands as CI. Exit code: 1 on a build or test failure, 2 when
:: CMake is not found.
:: Visual Studio's bundled CMake is used when none is on PATH.
:: Arguments, in this order:
::   debug - optional: the debug configuration; the default is release;
::   build | nobuild - optional: build without running, or run what is already built;
::   directories to run the tests in as well, such as one on a FAT32 or an exFAT volume. The tests create their
::   entries in the current directory.
setlocal
set "root=%~dp0.."

set "configuration=Release"
if /i "%~1"=="debug" set "configuration=Debug"
if "%configuration%"=="Debug" shift
set "buildDirectory=%root%\build\%configuration%"

set "mode=all"
if /i "%~1"=="build" set "mode=build"
if /i "%~1"=="nobuild" set "mode=nobuild"
if not "%mode%"=="all" shift

:: ctest comes with CMake, so a run without a build needs it too
where cmake >nul 2>nul || call :add_visual_studio_cmake_to_path || exit /b 2

if "%mode%"=="nobuild" goto run
:: CMAKE_BUILD_TYPE for single-config generators, --config / -C for multi-config ones
:: -Wno-unused-cli: a multi-config generator warns that CMAKE_BUILD_TYPE is unused
cmake -S "%root%\tests" -B "%buildDirectory%" -Wno-unused-cli -DCMAKE_BUILD_TYPE=%configuration% "-DOUTPUT_DIR=%buildDirectory%\bin" || exit /b 1
cmake --build "%buildDirectory%" --config %configuration% --parallel || exit /b 1
if "%mode%"=="build" exit /b 0

:run
ctest --test-dir "%buildDirectory%" -C %configuration% --output-on-failure --no-tests=error || exit /b 1

set "failed="
:run_in_next_directory
if "%~1"=="" goto finished
echo.
echo ===== tests in %~1
pushd "%~1" || exit /b 1
"%buildDirectory%\bin\tests.exe" || set "failed=1"
popd
shift
goto run_in_next_directory

:finished
if defined failed exit /b 1
exit /b 0

:add_visual_studio_cmake_to_path
set "vswhere=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%vswhere%" (
	echo No cmake on PATH, and vswhere.exe was not found to locate Visual Studio's. 1>&2
	exit /b 1
)
for /f "usebackq delims=" %%d in (`"%vswhere%" -latest -products * -find Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin`) do set "cmakeDirectory=%%d"
if not defined cmakeDirectory (
	echo No cmake on PATH, and no Visual Studio with the C++ CMake tools. 1>&2
	exit /b 1
)
set "PATH=%cmakeDirectory%;%PATH%"
exit /b 0
