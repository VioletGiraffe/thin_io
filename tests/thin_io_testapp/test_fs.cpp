#include "catch_thin_io.hpp"
#include "test_volume.hpp"
#ifdef _WIN32
#include "test_reparse_win.hpp"
#endif

#include "file.hpp" // file::error_code
#include "fs.hpp"

#include <stdint.h>
#include <time.h>

#include <stdexcept>
#include <string>
#include <string_view>

using namespace thin_io;

#ifdef _WIN32

#include <Windows.h>

static bool createDirectory(const char* path) { return ::CreateDirectoryA(path, nullptr) != 0; }
static bool removeDirectory(const char* path) { return ::RemoveDirectoryA(path) != 0; }
static bool createDirectory(const wchar_t* path) { return ::CreateDirectoryW(path, nullptr) != 0; }
static bool removeDirectory(const wchar_t* path) { return ::RemoveDirectoryW(path) != 0; }

// Deliberately bypasses set_times(), so that get_times() can be checked against a value the platform itself produced
static bool setLastWriteNatively(const char* path, const SYSTEMTIME& utc)
{
	FILETIME fileTime;
	if (::SystemTimeToFileTime(&utc, &fileTime) == 0)
		return false;

	const HANDLE h = ::CreateFileA(path, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return false;

	const bool success = ::SetFileTime(h, nullptr, nullptr, &fileTime) != 0;
	::CloseHandle(h);
	return success;
}

#else

#include <errno.h>
#include <fcntl.h>    // AT_FDCWD
#include <sys/stat.h> // utimensat, UTIME_OMIT
#include <unistd.h>

static bool createDirectory(const char* path) { return ::mkdir(path, 0755) == 0; }
static bool removeDirectory(const char* path) { return ::rmdir(path) == 0; }

// Deliberately bypasses set_times(), so that get_times() can be checked against a value written by a bare syscall
static bool setLastWriteNatively(const char* path, const int64_t unixSeconds)
{
	timespec ts[2];
	ts[0].tv_sec = 0;
	ts[0].tv_nsec = UTIME_OMIT;
	ts[1].tv_sec = static_cast<time_t>(unixSeconds);
	ts[1].tv_nsec = 0;
	return ::utimensat(AT_FDCWD, path, ts, 0) == 0;
}

#endif

template <class Character>
static bool createEmptyFile(const Character* path)
{
	file f;
	return f.open(path, file::access_mode::Write, file::open_disposition::CreateOrTruncate) && f.close();
}

// get_times() converts out of the platform's own representation, so one test has to pin it against a value the platform
// itself produced: an epoch constant that is wrong but applied consistently in both directions would round-trip
// perfectly and go unnoticed. This is that test. Every test below verifies through get_times() on the strength of it -
// which is sound, because pinning the read direction and then round-tripping through it pins the write direction too.
TEST_CASE("get_times reads a known absolute instant", "[fs]")
{
	static constexpr char testFilePath[] = "get-times-epoch.file";
	file::delete_file(testFilePath);
	REQUIRE(createEmptyFile(testFilePath));

#ifdef _WIN32
	SYSTEMTIME utc{};
	utc.wYear = 2001;
	utc.wMonth = 9;
	utc.wDay = 9;
	utc.wHour = 1;
	utc.wMinute = 46;
	utc.wSecond = 40;
	REQUIRE(setLastWriteNatively(testFilePath, utc));
#else
	REQUIRE(setLastWriteNatively(testFilePath, 1'000'000'000));
#endif

	const auto times = get_times(testFilePath);
	REQUIRE(times);
	CHECK(times->last_write == timestamp{ .seconds = 1'000'000'000 }); // 2001-09-09 01:46:40 UTC

	REQUIRE(file::delete_file(testFilePath));
}

TEST_CASE("get_times reports a newly created file and directory", "[fs]")
{
	static constexpr char testFilePath[] = "get-times-fresh.file";
	static constexpr char testDirectoryPath[] = "get-times-fresh-dir";
	file::delete_file(testFilePath);
	removeDirectory(testDirectoryPath);

	const auto createdNoEarlierThan = static_cast<int64_t>(::time(nullptr));
	REQUIRE(createEmptyFile(testFilePath));
	REQUIRE(createDirectory(testDirectoryPath));
	const auto createdNoLaterThan = static_cast<int64_t>(::time(nullptr));

	const char* const paths[] { testFilePath, testDirectoryPath };
	for (const char* path : paths)
	{
		INFO("path: " << path);

		const auto times = get_times(path);
		REQUIRE(times);
		REQUIRE(times->last_access.is_set());
		REQUIRE(times->last_write.is_set());
#if defined(_WIN32) || defined(__APPLE__)
		REQUIRE(times->creation.is_set()); // Linux reports it only where the filesystem keeps one, so it cannot be required
#endif

		// Loose on purpose: the window is here to catch a timestamp landing in the wrong century, not to time the disk
		CHECK(times->last_write.seconds >= createdNoEarlierThan - 5);
		CHECK(times->last_write.seconds <= createdNoLaterThan + 5);
	}

	REQUIRE(file::delete_file(testFilePath));
	REQUIRE(removeDirectory(testDirectoryPath));
}

TEST_CASE("get_times follows a directory link to its target", "[fs][link]")
{
	if (test_volume::linksUnsupported())
		return;

	static constexpr char targetPath[] = "get-times-link-target.dir";
	static constexpr char linkPath[] = "get-times-link.dir";
#ifdef _WIN32
	removeDirectory(linkPath); // A directory symbolic link is a directory entry
#else
	::unlink(linkPath);
#endif
	removeDirectory(targetPath);

	REQUIRE(createDirectory(targetPath));
	entry_times targetTimes;
	targetTimes.last_write = timestamp{ .seconds = 1'234'567'890 };
	REQUIRE(set_times(targetPath, targetTimes));

#ifdef _WIN32
	static constexpr DWORD directoryUnprivilegedCreate = 0x1 /*SYMBOLIC_LINK_FLAG_DIRECTORY*/ | 0x2 /*SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE*/;
	if (::CreateSymbolicLinkA(linkPath, targetPath, directoryUnprivilegedCreate) == 0)
	{
		WARN("Symbolic-link creation is unavailable; link-following times assertion skipped");
		REQUIRE(removeDirectory(targetPath));
		return;
	}
#else
	REQUIRE(::symlink(targetPath, linkPath) == 0);
#endif

	const auto times = get_times(linkPath);
	REQUIRE(times);
	CHECK(times->last_write == timestamp{ .seconds = 1'234'567'890 }); // The target's time, not the link entry's own

#ifdef _WIN32
	REQUIRE(removeDirectory(linkPath));
#else
	REQUIRE(::unlink(linkPath) == 0);
#endif
	REQUIRE(removeDirectory(targetPath));
}

TEST_CASE("get_times fails for a path that does not exist", "[fs]")
{
	static constexpr char missingPath[] = "get-times-no-such-entry.file";
	file::delete_file(missingPath);

	REQUIRE(!get_times(missingPath));

	const auto error = file::error_code();
#ifdef _WIN32
	CHECK(error == ERROR_FILE_NOT_FOUND);
#else
	CHECK(error == ENOENT);
#endif
}

template <class Character>
[[nodiscard]] static entry_times readTimes(const Character* path)
{
	const auto times = get_times(path);
	REQUIRE(times);
	return *times;
}

// Distinct values throughout, so that mixing two of the three up is a failure rather than a coincidence. The
// nanoseconds are whole multiples of 100 to survive the round trip through NTFS, whose resolution is 100 ns.
static constexpr timestamp testCreation { .seconds = 1'100'000'000, .nanoseconds = 500'000'000 };
static constexpr timestamp testLastAccess { .seconds = 1'234'567'890, .nanoseconds = 123'456'700 };
static constexpr timestamp testLastWrite { .seconds = 1'400'000'000, .nanoseconds = 987'654'300 };

[[nodiscard]] static entry_times allTestTimes()
{
	entry_times times;
	if constexpr (creation_time_settable)
		times.creation = testCreation;

	times.last_access = testLastAccess;
	times.last_write = testLastWrite;
	return times;
}

TEST_CASE("set_times round-trips every supported timestamp of a file", "[fs]")
{
	static constexpr char testFilePath[] = "set-times.file";
	file::delete_file(testFilePath);
	REQUIRE(createEmptyFile(testFilePath));

	REQUIRE(set_times(testFilePath, allTestTimes()));

	test_volume::checkStoredTimes(readTimes(testFilePath), allTestTimes());

	REQUIRE(file::delete_file(testFilePath));
}

// The reason set_times() exists: QFile::setFileTime() cannot reach a directory, because Qt never opens one.
TEST_CASE("set_times sets the timestamps of a directory", "[fs]")
{
	static constexpr char testDirectoryPath[] = "set-times-dir";
	removeDirectory(testDirectoryPath);
	REQUIRE(createDirectory(testDirectoryPath));

	REQUIRE(set_times(testDirectoryPath, allTestTimes()));

	test_volume::checkStoredTimes(readTimes(testDirectoryPath), allTestTimes());

	REQUIRE(removeDirectory(testDirectoryPath));
}

#ifdef _WIN32
TEST_CASE("native-wide timestamp APIs round-trip a Unicode file and directory", "[fs][windows]")
{
	static constexpr wchar_t testFilePath[] = L"set-times-\u0444\u0430\u0439\u043B.file";
	static constexpr wchar_t testDirectoryPath[] = L"set-times-\u043A\u0430\u0442\u0430\u043B\u043E\u0433";
	file::delete_file(testFilePath);
	removeDirectory(testDirectoryPath);
	REQUIRE(createEmptyFile(testFilePath));
	REQUIRE(createDirectory(testDirectoryPath));

	const wchar_t* const paths[] { testFilePath, testDirectoryPath };
	for (const wchar_t* path : paths)
	{
		REQUIRE(set_times(path, allTestTimes()));

		test_volume::checkStoredTimes(readTimes(path), allTestTimes());
	}

	REQUIRE(file::delete_file(testFilePath));
	REQUIRE(removeDirectory(testDirectoryPath));
}
#endif

TEST_CASE("set_times leaves omitted timestamps untouched", "[fs]")
{
	static constexpr char testFilePath[] = "set-times-omit.file";
	file::delete_file(testFilePath);
	REQUIRE(createEmptyFile(testFilePath));
	REQUIRE(set_times(testFilePath, allTestTimes()));

	static constexpr timestamp newLastWrite { .seconds = 1'500'000'000, .nanoseconds = 111'111'100 };
	entry_times onlyLastWrite;
	onlyLastWrite.last_write = newLastWrite;
	REQUIRE(set_times(testFilePath, onlyLastWrite));

	entry_times expected = allTestTimes();
	expected.last_write = newLastWrite;
	test_volume::checkStoredTimes(readTimes(testFilePath), expected);

	REQUIRE(file::delete_file(testFilePath));
}

TEST_CASE("set_times with nothing requested succeeds and changes nothing", "[fs]")
{
	static constexpr char testFilePath[] = "set-times-empty.file";
	file::delete_file(testFilePath);
	REQUIRE(createEmptyFile(testFilePath));
	REQUIRE(set_times(testFilePath, allTestTimes()));

	REQUIRE(set_times(testFilePath, entry_times{}));

	test_volume::checkStoredTimes(readTimes(testFilePath), allTestTimes());

	REQUIRE(file::delete_file(testFilePath));
}

TEST_CASE("set_times accepts pre-1970 timestamps", "[fs]")
{
	if (!test_volume::storesTimesBefore1980())
	{
		WARN("This filesystem has no timestamps before 1980: test skipped");
		return;
	}

	static constexpr char testFilePath[] = "set-times-negative.file";
	file::delete_file(testFilePath);
	REQUIRE(createEmptyFile(testFilePath));

	// A positive nanosecond offset from a negative second is the case that a truncating division gets wrong
	static constexpr timestamp beforeTheEpoch { .seconds = -100'000'000, .nanoseconds = 500'000'000 }; // 1966-11-24 17:33:20 UTC
	entry_times requested;
	requested.last_write = beforeTheEpoch;
	REQUIRE(set_times(testFilePath, requested));

	CHECK(readTimes(testFilePath).last_write == beforeTheEpoch);

	REQUIRE(file::delete_file(testFilePath));
}

TEST_CASE("set_times fails for a path that does not exist", "[fs]")
{
	static constexpr char missingPath[] = "set-times-no-such-entry.file";
	file::delete_file(missingPath);

	entry_times requested;
	requested.last_write = testLastWrite;
	REQUIRE(!set_times(missingPath, requested));

	const auto error = file::error_code();
#ifdef _WIN32
	CHECK(error == ERROR_FILE_NOT_FOUND);
#else
	CHECK(error == ENOENT);
#endif
}

#ifdef _WIN32
TEST_CASE("set_times rejects times outside the representable FILETIME range", "[fs]")
{
	static constexpr char testFilePath[] = "set-times-out-of-range.file";
	file::delete_file(testFilePath);
	REQUIRE(createEmptyFile(testFilePath));
	REQUIRE(set_times(testFilePath, allTestTimes()));

	entry_times requested;

	SECTION("before the FILETIME epoch of 1601") {
		requested.last_write = timestamp{ .seconds = -12'000'000'000 };
	}

	SECTION("too far in the future for the tick arithmetic") {
		requested.last_write = timestamp{ .seconds = INT64_MAX };
	}

	REQUIRE(!set_times(testFilePath, requested));
	CHECK(file::error_code() == ERROR_INVALID_PARAMETER);

	// The range check precedes the SetFileTime call, so nothing can have been written
	test_volume::checkStoredTimes(readTimes(testFilePath), allTestTimes());

	REQUIRE(file::delete_file(testFilePath));
}
#endif

#if !defined(_WIN32) && !defined(__APPLE__)
TEST_CASE("set_times ignores a creation time the platform cannot write", "[fs]")
{
	static_assert(!creation_time_settable);

	static constexpr char testFilePath[] = "set-times-ignored-creation.file";
	file::delete_file(testFilePath);
	REQUIRE(createEmptyFile(testFilePath));

	// Requesting the impossible is not an error, and must not stop the other two from being applied
	entry_times requested;
	requested.creation = testCreation;
	requested.last_access = testLastAccess;
	requested.last_write = testLastWrite;
	REQUIRE(set_times(testFilePath, requested));

	test_volume::checkStoredTimes(readTimes(testFilePath), allTestTimes());

	REQUIRE(file::delete_file(testFilePath));
}
#endif

#ifdef _WIN32
static constexpr char copySourcePath[] = "copy-file-source.bin";
static constexpr char copyDestinationPath[] = "copy-file-destination.bin";

static void removeCopyFiles()
{
	for (const char* path : { copySourcePath, copyDestinationPath })
	{
		(void)set_permissions(path, {}, link_behavior::do_not_follow);
		file::delete_file(path);
	}
}

static std::string patternedText(const size_t size)
{
	std::string text(size, '\0');
	for (size_t i = 0; i < size; ++i)
		text[i] = static_cast<char>(i * 37 + i / 251);
	return text;
}

static void writeWholeFile(const char* path, const std::string& contents)
{
	file f;
	REQUIRE(f.open(path, file::access_mode::Write));
	REQUIRE(f.write(contents.data(), contents.size()) == contents.size());
	REQUIRE(f.close());
}

static std::string readWholeFile(const char* path)
{
	file f;
	REQUIRE(f.open(path, file::access_mode::Read));
	const auto size = f.size();
	REQUIRE(size);
	std::string contents(static_cast<size_t>(*size), '\0');
	REQUIRE(f.read(contents.data(), contents.size()) == contents.size());
	REQUIRE(f.close());
	return contents;
}

TEST_CASE("copy_file copies the contents / the attributes / the alternate streams and reports the progress", "[fs][copy]")
{
	removeCopyFiles();
	const copy_caching caching = GENERATE(copy_caching::cached, copy_caching::uncached);
	const size_t size = GENERATE(size_t{ 0 }, size_t{ 1 }, size_t{ 4097 }, (size_t{ 3 } << 20) + 1000);
	CAPTURE(size);

	const std::string contents = patternedText(size);
	writeWholeFile(copySourcePath, contents);
	REQUIRE(set_permissions(copySourcePath, { .read_only = true, .hidden = true, .system = false }, link_behavior::do_not_follow));

	uint64_t previous = 0;
	bool first = true, increasing = true;
	REQUIRE(copy_file(copySourcePath, copyDestinationPath, caching, [&](const uint64_t bytesCopied) {
		increasing &= first ? bytesCopied == 0 : bytesCopied >= previous;
		first = false;
		previous = bytesCopied;
		return true;
	}));
	CHECK(increasing);
	CHECK(previous == size);
	CHECK(readWholeFile(copyDestinationPath) == contents);
	const auto status = get_entry_status(copyDestinationPath, link_behavior::do_not_follow);
	REQUIRE(status);
	REQUIRE(status->permissions);
	CHECK(status->permissions->read_only);
	CHECK(status->permissions->hidden);

	removeCopyFiles();
}

TEST_CASE("copy_file copies alternate data streams where the filesystem has them", "[fs][copy]")
{
	removeCopyFiles();
	writeWholeFile(copySourcePath, "contents");
	static constexpr char streamPath[] = "copy-file-source.bin:extra";
	const HANDLE stream = ::CreateFileA(streamPath, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (stream == INVALID_HANDLE_VALUE)
	{
		WARN("The test filesystem has no alternate data streams");
		removeCopyFiles();
		return;
	}
	DWORD written = 0;
	REQUIRE(::WriteFile(stream, "stream", 6, &written, nullptr) != 0);
	REQUIRE(::CloseHandle(stream) != 0);

	uint64_t reported = 0;
	REQUIRE(copy_file(copySourcePath, copyDestinationPath, copy_caching::uncached, [&](const uint64_t bytesCopied) {
		reported = bytesCopied;
		return true;
	}));
	CHECK(reported == 8); // The stream's bytes are not counted
	CHECK(readWholeFile("copy-file-destination.bin:extra") == "stream");

	removeCopyFiles();
}

TEST_CASE("copy_file fails on an existing destination; removes the destination of a cancelled copy", "[fs][copy]")
{
	removeCopyFiles();
	writeWholeFile(copySourcePath, patternedText(size_t{ 5 } << 20));

	SECTION("existing destination")
	{
		writeWholeFile(copyDestinationPath, "old");
		const auto copied = copy_file(copySourcePath, copyDestinationPath, copy_caching::uncached, [](uint64_t) { return true; });
		REQUIRE_FALSE(copied);
		CHECK(copied.error().native_code == ERROR_FILE_EXISTS);
		CHECK(readWholeFile(copyDestinationPath) == "old");
	}

	SECTION("missing source")
	{
		REQUIRE(file::delete_file(copySourcePath));
		const auto copied = copy_file(copySourcePath, copyDestinationPath, copy_caching::uncached, [](uint64_t) { return true; });
		REQUIRE_FALSE(copied);
		CHECK(copied.error().native_code == ERROR_FILE_NOT_FOUND);
	}

	SECTION("cancelled before any contents, or after some")
	{
		const uint64_t cancelFrom = GENERATE(uint64_t{ 0 }, uint64_t{ 1 });
		const auto copied = copy_file(copySourcePath, copyDestinationPath, copy_caching::uncached,
			[&](const uint64_t bytesCopied) { return bytesCopied < cancelFrom; });
		REQUIRE_FALSE(copied);
		CHECK(copied.error().native_code == ERROR_REQUEST_ABORTED);
		CHECK_FALSE(get_entry_status(copyDestinationPath, link_behavior::do_not_follow));
	}

	SECTION("an exception")
	{
		CHECK_THROWS_AS(copy_file(copySourcePath, copyDestinationPath, copy_caching::uncached,
			[](uint64_t) -> bool { throw std::runtime_error{ "from onProgress" }; }), std::runtime_error);
		CHECK_FALSE(get_entry_status(copyDestinationPath, link_behavior::do_not_follow));
	}

	removeCopyFiles();
}
#else
TEST_CASE("enable_caching lets unaligned I/O through on a file opened uncached", "[fs]")
{
	static constexpr char testFilePath[] = "enable-caching.file";
	file::delete_file(testFilePath);
	file f;
	REQUIRE(f.open(testFilePath, file::access_mode::Write));
	REQUIRE(f.write("0123456789", 10) == 10);
	REQUIRE(f.close());

	if (!f.open(testFilePath, file::access_mode::Read, file::sys_cache_mode::NoOsCaching))
	{
		REQUIRE(file::delete_file(testFilePath));
		WARN("The test filesystem does not support unbuffered I/O; enable_caching assertions skipped");
		return;
	}

	REQUIRE(f.enable_caching());
	char buffer[4]{};
	REQUIRE(f.pread(buffer + 1, 3, 5) == 3); // Address, size and position are all unaligned
	CHECK(std::string_view{ buffer + 1, 3 } == "567");
	REQUIRE(f.close());
	REQUIRE(file::delete_file(testFilePath));
}
#endif

TEST_CASE("remove_entry removes a file and an empty directory; refuses a non-empty one", "[fs][remove]")
{
	static constexpr char directoryPath[] = "remove-entry";
	static constexpr char filePath[] = "remove-entry/file.bin";
	file::delete_file(filePath);
	removeDirectory(directoryPath);
	REQUIRE(createDirectory(directoryPath));
	REQUIRE(createEmptyFile(filePath));

	const auto nonEmpty = remove_entry(directoryPath);
	REQUIRE_FALSE(nonEmpty);
#ifdef _WIN32
	CHECK(nonEmpty.error().native_code == ERROR_DIR_NOT_EMPTY);

	REQUIRE(set_permissions(filePath, file_permissions{ .read_only = true }, link_behavior::do_not_follow));
	const auto readOnly = remove_entry(filePath);
	REQUIRE_FALSE(readOnly);
	CHECK(readOnly.error().native_code == ERROR_ACCESS_DENIED);
	REQUIRE(set_permissions(filePath, file_permissions{}, link_behavior::do_not_follow));
#else
	CHECK((nonEmpty.error().native_code == ENOTEMPTY || nonEmpty.error().native_code == EEXIST));
#endif

	REQUIRE(remove_entry(filePath));
	const auto missing = remove_entry(filePath);
	REQUIRE_FALSE(missing);
#ifdef _WIN32
	CHECK(missing.error().native_code == ERROR_FILE_NOT_FOUND);
#else
	CHECK(missing.error().native_code == ENOENT);
#endif

	REQUIRE(remove_entry(directoryPath));
	CHECK_FALSE(get_entry_status(directoryPath, link_behavior::do_not_follow));

	CHECK_FALSE(remove_entry(static_cast<const char*>(nullptr)));
}

#ifndef _WIN32
TEST_CASE("POSIX remove_entry removes a symbolic link and leaves its target", "[fs][remove][link]")
{
	if (test_volume::linksUnsupported())
		return;

	static constexpr char targetPath[] = "remove-entry-target.dir";
	static constexpr char linkPath[] = "remove-entry-link";
	::unlink(linkPath);
	removeDirectory(targetPath);
	REQUIRE(createDirectory(targetPath));
	REQUIRE(::symlink(targetPath, linkPath) == 0);

	REQUIRE(remove_entry(linkPath));
	CHECK_FALSE(get_entry_status(linkPath, link_behavior::do_not_follow));
	const auto target = get_entry_status(targetPath, link_behavior::do_not_follow);
	REQUIRE(target);
	CHECK(target->attributes.kind == entry_kind::directory);

	REQUIRE(removeDirectory(targetPath));
}
#endif

TEST_CASE("create_directory creates one directory and fails on an existing path or a missing parent", "[fs][create]")
{
	static constexpr char directoryPath[] = "create-directory";
	static constexpr char orphanPath[] = "create-directory-missing-parent/child";
	removeDirectory(directoryPath);

	REQUIRE(create_directory(directoryPath));
	const auto created = get_entry_status(directoryPath, link_behavior::do_not_follow);
	REQUIRE(created);
	CHECK(created->attributes.kind == entry_kind::directory);

	const auto existing = create_directory(directoryPath);
	const auto orphan = create_directory(orphanPath);
	REQUIRE_FALSE(existing);
	REQUIRE_FALSE(orphan);
#ifdef _WIN32
	CHECK(existing.error().native_code == ERROR_ALREADY_EXISTS);
	CHECK(orphan.error().native_code == ERROR_PATH_NOT_FOUND);
#else
	CHECK(existing.error().native_code == EEXIST);
	CHECK(orphan.error().native_code == ENOENT);
#endif
	CHECK_FALSE(create_directory(static_cast<const char*>(nullptr)));

	REQUIRE(removeDirectory(directoryPath));
}

TEST_CASE("rename_entry fails on or replaces an existing destination as requested", "[fs][rename]")
{
	static constexpr char sourcePath[] = "rename-entry-source.file";
	static constexpr char destinationPath[] = "rename-entry-destination.file";
	static constexpr char directoryPath[] = "rename-entry-destination.dir";
	file::delete_file(sourcePath);
	file::delete_file(destinationPath);
	removeDirectory(directoryPath);
	REQUIRE(createEmptyFile(sourcePath));

	const auto renamed = rename_entry(sourcePath, destinationPath, existing_destination::fail);
#ifndef _WIN32
	if (!renamed && (renamed.error().native_code == EINVAL || renamed.error().native_code == ENOSYS || renamed.error().native_code == ENOTSUP))
	{
		WARN("The test filesystem has no exclusive rename; rename_entry assertions skipped");
		REQUIRE(file::delete_file(sourcePath));
		return;
	}
#endif
	REQUIRE(renamed);
	CHECK_FALSE(get_entry_status(sourcePath, link_behavior::do_not_follow));
	CHECK(get_entry_status(destinationPath, link_behavior::do_not_follow));

	file source;
	REQUIRE(source.open(sourcePath, file::access_mode::Write, file::open_disposition::CreateNew));
	REQUIRE(source.write("new", 3) == 3);
	REQUIRE(source.close());

	const auto occupied = rename_entry(sourcePath, destinationPath, existing_destination::fail);
	REQUIRE_FALSE(occupied);
#ifdef _WIN32
	CHECK(occupied.error().native_code == ERROR_ALREADY_EXISTS);
#else
	CHECK(occupied.error().native_code == EEXIST);
#endif
	CHECK(get_entry_status(sourcePath, link_behavior::do_not_follow));

	REQUIRE(rename_entry(sourcePath, destinationPath, existing_destination::replace));
	CHECK_FALSE(get_entry_status(sourcePath, link_behavior::do_not_follow));
	const auto replaced = get_entry_status(destinationPath, link_behavior::do_not_follow);
	REQUIRE(replaced);
	CHECK(replaced->logical_size == 3);

	REQUIRE(createDirectory(directoryPath));
	const auto ontoDirectory = rename_entry(destinationPath, directoryPath, existing_destination::replace);
	REQUIRE_FALSE(ontoDirectory);
#ifdef _WIN32
	if (test_volume::isFatFamily())
		CHECK(ontoDirectory.error().native_code == ERROR_ALREADY_EXISTS);
	else
		CHECK(ontoDirectory.error().native_code == ERROR_ACCESS_DENIED);
#else
	CHECK(ontoDirectory.error().native_code == EISDIR);
#endif

	CHECK_FALSE(rename_entry(static_cast<const char*>(nullptr), destinationPath, existing_destination::replace));
	CHECK_FALSE(rename_entry(destinationPath, sourcePath, static_cast<existing_destination>(255)));
	CHECK(get_entry_status(destinationPath, link_behavior::do_not_follow));

	REQUIRE(file::delete_file(destinationPath));
	REQUIRE(removeDirectory(directoryPath));
}

#ifndef _WIN32
TEST_CASE("POSIX rename_entry renames a symbolic link and leaves its target", "[fs][rename][link]")
{
	if (test_volume::linksUnsupported())
		return;

	static constexpr char targetPath[] = "rename-entry-target.dir";
	static constexpr char linkPath[] = "rename-entry-link";
	static constexpr char renamedLinkPath[] = "rename-entry-link-renamed";
	::unlink(linkPath);
	::unlink(renamedLinkPath);
	removeDirectory(targetPath);
	REQUIRE(createDirectory(targetPath));
	REQUIRE(::symlink(targetPath, linkPath) == 0);

	REQUIRE(rename_entry(linkPath, renamedLinkPath, existing_destination::replace));
	const auto renamedLink = get_entry_status(renamedLinkPath, link_behavior::do_not_follow);
	REQUIRE(renamedLink);
	CHECK(renamedLink->attributes.is_link);
	CHECK(get_entry_status(targetPath, link_behavior::do_not_follow));

	REQUIRE(::unlink(renamedLinkPath) == 0);
	REQUIRE(removeDirectory(targetPath));
}
#else
static void writeFile(const wchar_t* const path, const std::string_view contents)
{
	file written;
	REQUIRE(written.open(path, file::access_mode::Write));
	REQUIRE(written.write(contents.data(), contents.size()) == contents.size());
	REQUIRE(written.close());
}

static std::string readOpenFile(file& opened)
{
	char buffer[32];
	const auto size = opened.pread(buffer, sizeof(buffer), 0);
	REQUIRE(size);
	return { buffer, static_cast<size_t>(*size) };
}

static std::string readFile(const wchar_t* const path)
{
	file opened;
	REQUIRE(opened.open(path, file::access_mode::Read));
	return readOpenFile(opened);
}

TEST_CASE("Windows rename_entry replaces an open file whose handles allow deletion", "[fs][rename][windows]")
{
	static constexpr wchar_t sourcePath[] = L"rename-entry-source.file";
	static constexpr wchar_t destinationPath[] = L"rename-entry-open.file";
	(void)remove_entry(sourcePath);
	(void)remove_entry(destinationPath);
	writeFile(sourcePath, "new");
	writeFile(destinationPath, "old");

	using sharing = file::sharing_mode;
	const bool allowsDeletion = GENERATE(true, false);
	const bool readOnly = GENERATE(false, true);
	file holder;
	REQUIRE(holder.open(destinationPath, file::access_mode::Read, file::sys_cache_mode::CachingEnabled, allowsDeletion ? sharing::Default : sharing::ShareRead | sharing::ShareWrite));
	REQUIRE(set_permissions(destinationPath, { .read_only = readOnly }, link_behavior::do_not_follow));

	const auto replaced = rename_entry(sourcePath, destinationPath, existing_destination::replace);
	if (allowsDeletion && !readOnly && !test_volume::isFatFamily())
	{
		REQUIRE(replaced);
		CHECK(readFile(destinationPath) == "new");
		CHECK_FALSE(get_entry_status(sourcePath, link_behavior::do_not_follow));
	}
	else
	{
		REQUIRE_FALSE(replaced);
		if (!test_volume::isFatFamily())
			CHECK(replaced.error().native_code == ERROR_ACCESS_DENIED);
		CHECK(readFile(destinationPath) == "old");
		CHECK(readFile(sourcePath) == "new");
	}
	CHECK(readOpenFile(holder) == "old");

	REQUIRE(holder.close());
	REQUIRE(set_permissions(destinationPath, { .read_only = false }, link_behavior::do_not_follow));
	REQUIRE(remove_entry(destinationPath));
	(void)remove_entry(sourcePath);
}

TEST_CASE("Windows rename_entry replaces neither a directory nor a link to one", "[fs][rename][windows]")
{
	static constexpr wchar_t filePath[] = L"rename-entry-source.file";
	static constexpr wchar_t directoryPath[] = L"rename-entry-source.dir";
	static constexpr wchar_t occupiedPath[] = L"rename-entry-occupied.dir";
	static constexpr wchar_t targetPath[] = L"rename-entry-target.dir";
	const bool occupiedIsLink = GENERATE(false, true);
	if (occupiedIsLink && test_volume::linksUnsupported())
		return;

	for (const wchar_t* const path : { filePath, directoryPath, occupiedPath, targetPath })
		(void)remove_entry(path);
	writeFile(filePath, "contents");
	REQUIRE(createDirectory(directoryPath));

	if (occupiedIsLink)
	{
		REQUIRE(createDirectory(targetPath));
		REQUIRE(createJunction(occupiedPath, targetPath));
	}
	else
		REQUIRE(createDirectory(occupiedPath));

	CHECK_FALSE(rename_entry(filePath, occupiedPath, existing_destination::replace));
	CHECK_FALSE(rename_entry(directoryPath, occupiedPath, existing_destination::replace));
	const auto occupied = get_entry_status(occupiedPath, link_behavior::do_not_follow);
	REQUIRE(occupied);
	CHECK(occupied->attributes.kind == entry_kind::directory);
	CHECK(occupied->attributes.is_link == occupiedIsLink);
	CHECK(readFile(filePath) == "contents");
	CHECK(get_entry_status(directoryPath, link_behavior::do_not_follow));

	REQUIRE(remove_entry(filePath));
	REQUIRE(remove_entry(directoryPath));
	REQUIRE(remove_entry(occupiedPath));
	(void)remove_entry(targetPath);
}
#endif
