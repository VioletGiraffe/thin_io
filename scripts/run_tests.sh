#!/bin/sh

# Builds the tests with CMake and runs them, the same commands as CI. Exit code: non-zero on invalid arguments or a
# build or test failure.
# Arguments, in any order:
#   debug - optional: the debug configuration; the default is release;
#   build | nobuild - optional: build without running, or run what is already built;
#   directories to run the tests in as well, such as one on a FAT32 or an exFAT volume. The tests create their
#   entries in the current directory.

set -eu

ROOT="$(cd "$(dirname "$0")/.." && pwd)"

configuration=Release
mode=all
# Leaves only the directories in "$@": each argument is taken off the front, and a directory is put back at the end
for argument in "$@"; do
	shift
	case "$argument" in
		debug)
			configuration=Debug
			;;
		build | nobuild)
			if [ "$mode" != all ]; then
				echo "Only one build or nobuild is accepted." >&2
				exit 2
			fi
			mode=$argument
			;;
		*)
			if [ ! -d "$argument" ]; then
				printf 'Neither an option nor a directory: "%s"\n' "$argument" >&2
				exit 2
			fi
			set -- "$@" "$argument"
			;;
	esac
done
if [ "$mode" = build ] && [ $# -ne 0 ]; then
	echo "Directories are for running the tests, and build does not run them." >&2
	exit 2
fi
BUILD_DIRECTORY="$ROOT/build/$configuration"

# CMAKE_BUILD_TYPE for single-config generators, --config / -C for multi-config ones
# -Wno-unused-cli: a multi-config generator warns that CMAKE_BUILD_TYPE is unused

if [ "$mode" != nobuild ]; then
	cmake -S "$ROOT/tests" -B "$BUILD_DIRECTORY" -Wno-unused-cli "-DCMAKE_BUILD_TYPE=$configuration" "-DOUTPUT_DIR=$BUILD_DIRECTORY/bin"
	cmake --build "$BUILD_DIRECTORY" --config "$configuration" --parallel
fi
if [ "$mode" = build ]; then
	exit 0
fi

ctest --test-dir "$BUILD_DIRECTORY" -C "$configuration" --output-on-failure --no-tests=error

failed=0
for directory in "$@"; do
	printf '\n===== tests in %s\n' "$directory"
	(cd "$directory" && "$BUILD_DIRECTORY/bin/tests") || failed=1
done
exit $failed
