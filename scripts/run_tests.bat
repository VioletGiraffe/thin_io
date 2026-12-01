@echo off
:: Builds the tests with CMake and runs them, the same commands as CI. Exit code: 1 on a build or test failure, 2 on
:: invalid arguments or when CMake is not found.
:: Visual Studio's bundled CMake is used when none is on PATH.
:: Arguments, in any order:
::   debug - optional: the debug configuration; the default is release;
::   build | nobuild - optional: build without running, or run what is already built;
::   directories to run the tests in as well, such as one on a FAT32 or an exFAT volume. The tests create their
::   entries in the current directory.
setlocal
set "root=%~dp0.."

set "configuration=Release"
set "mode=all"
set "directoryCount=0"

:read_next_argument
if [%1]==[] goto arguments_read
if /i "%~1"=="debug" set "configuration=Debug" & shift & goto read_next_argument
if /i "%~1"=="build" goto read_mode
if /i "%~1"=="nobuild" goto read_mode
:: An empty argument would be checked as \, the root of the drive
if not "%~1"=="" if exist "%~1\" goto read_directory
echo Neither an option nor a directory: "%~1" 1>&2
exit /b 2

:read_directory
set /a directoryCount+=1
set "directory%directoryCount%=%~1"
shift
goto read_next_argument

:read_mode
if not "%mode%"=="all" (
	echo Only one build or nobuild is accepted. 1>&2
	exit /b 2
)
set "mode=%~1"
shift
goto read_next_argument

:arguments_read
if /i "%mode%"=="build" if not "%directoryCount%"=="0" (
	echo Directories are for running the tests, and build does not run them. 1>&2
	exit /b 2
)
set "buildDirectory=%root%\build\%configuration%"

:: ctest comes with CMake, so a run without a build needs it too
where cmake >nul 2>nul || call :add_visual_studio_cmake_to_path || exit /b 2

if /i "%mode%"=="nobuild" goto run
:: CMAKE_BUILD_TYPE for single-config generators, --config / -C for multi-config ones
:: -Wno-unused-cli: a multi-config generator warns that CMAKE_BUILD_TYPE is unused
cmake -S "%root%\tests" -B "%buildDirectory%" -Wno-unused-cli -DCMAKE_BUILD_TYPE=%configuration% "-DOUTPUT_DIR=%buildDirectory%\bin" || exit /b 1
cmake --build "%buildDirectory%" --config %configuration% --parallel || exit /b 1
if /i "%mode%"=="build" exit /b 0

:run
ctest --test-dir "%buildDirectory%" -C %configuration% --output-on-failure --no-tests=error || exit /b 1

set "failed="
for /l %%i in (1,1,%directoryCount%) do call :run_tests_in_directory %%i || set "failed=1"
if defined failed exit /b 1
exit /b 0

:: %1 - the directory's number
:run_tests_in_directory
setlocal enabledelayedexpansion
set "directory=!directory%1!"
echo.
echo ===== tests in !directory!
pushd "!directory!" || exit /b 1
"!buildDirectory!\bin\tests.exe"
set "result=!errorlevel!"
popd
exit /b %result%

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
