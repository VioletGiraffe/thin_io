#include "catch_thin_io.hpp"
#include "test_reparse_win.hpp"
#include "test_volume.hpp"

#include "file.hpp"
#include "fs.hpp"
#include "uncached_io.hpp"
#include "windows_path_win.hpp"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace thin_io;

namespace {

template <class Character>
static void exerciseFileOperationsThroughPath(const Character* path)
{
	static constexpr char initialContents[] = "file API native-path test";
	static constexpr uint64_t allocatedSize = 4096;

	file::delete_file(path);

	file created;
	REQUIRE(created.open(path, file::access_mode::ReadWrite, file::open_disposition::CreateOrTruncate));
	REQUIRE(created.write(initialContents, sizeof(initialContents)) == sizeof(initialContents));
	REQUIRE(created.resize(allocatedSize));
	REQUIRE(created.preallocate(allocatedSize));

	void* const mapping = created.mmap(file::mmap_access_mode::ReadWrite, 0, allocatedSize);
	REQUIRE(mapping != nullptr);
	static_cast<char*>(mapping)[0] = 'F';
	REQUIRE(created.unmap(mapping));
	REQUIRE(created.close());

	file openedWithDefaults;
	REQUIRE(openedWithDefaults.open(path, file::access_mode::Read));
	char firstByte = 0;
	REQUIRE(openedWithDefaults.read(&firstByte, 1) == 1);
	CHECK(firstByte == 'F');
	REQUIRE(openedWithDefaults.close());

	auto openedWithStaticDefaults = file::open_file(path, file::access_mode::Read);
	REQUIRE(openedWithStaticDefaults);
	REQUIRE(openedWithStaticDefaults.size() == allocatedSize);
	REQUIRE(openedWithStaticDefaults.close());

	auto openedWithStaticDisposition = file::open_file(path, file::access_mode::ReadWrite, file::open_disposition::OpenExisting);
	REQUIRE(openedWithStaticDisposition);
	REQUIRE(openedWithStaticDisposition.close());

	REQUIRE(file::delete_file(path));
}

[[nodiscard]] static bool createDirectory(const wchar_t* path)
{
	windows_path_buffer preparedPath{path};
	if (!preparedPath)
	{
		::SetLastError(preparedPath.error_code());
		return false;
	}

	return ::CreateDirectoryW(preparedPath.c_str(), nullptr) != 0;
}

static void removeDirectory(const wchar_t* path) noexcept
{
	windows_path_buffer preparedPath{path};
	if (preparedPath)
		::RemoveDirectoryW(preparedPath.c_str());
}

static void deleteFile(const wchar_t* path) noexcept
{
	windows_path_buffer preparedPath{path};
	if (preparedPath)
		::DeleteFileW(preparedPath.c_str());
}

[[nodiscard]] static std::optional<std::string> toUtf8(const std::wstring_view nativePath)
{
	if (nativePath.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
		return std::nullopt;

	const int sourceLength = static_cast<int>(nativePath.size());
	const int utf8Length = ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, nativePath.data(), sourceLength,
											  nullptr, 0, nullptr, nullptr);
	if (utf8Length == 0)
		return std::nullopt;

	std::string utf8Path(static_cast<size_t>(utf8Length), '\0');
	if (::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, nativePath.data(), sourceLength,
							  utf8Path.data(), utf8Length, nullptr, nullptr) != utf8Length)
		return std::nullopt;

	return utf8Path;
}

class longPathFixture final {
public:
	~longPathFixture() noexcept
	{
		if (!filePath.empty())
			deleteFile(filePath.c_str());

		for (auto directory = directories.rbegin(); directory != directories.rend(); ++directory)
			removeDirectory(directory->c_str());
	}

	std::wstring filePath;
	std::vector<std::wstring> directories;
};

// path is a file's, or "file:stream"
static void writeStream(const std::wstring& path, const std::string_view contents)
{
	file f;
	REQUIRE(f.open(path.c_str(), file::access_mode::Write));
	REQUIRE(f.write(contents.data(), contents.size()) == contents.size());
	REQUIRE(f.close());
}

[[nodiscard]] static std::string readStream(const file& mainFile, const std::wstring& name,
	const file::sys_cache_mode cacheMode = file::sys_cache_mode::CachingEnabled)
{
	file stream;
	REQUIRE(stream.open_alternate_stream(mainFile, name, cacheMode));
	const auto size = stream.size();
	REQUIRE(size);

	const uint64_t requestSize = uncached_io_size(*size);
	const auto buffer = make_uncached_io_buffer(static_cast<size_t>(requestSize));
	REQUIRE(stream.pread(buffer.get(), requestSize, 0) == *size);
	REQUIRE(stream.close());
	return std::string{ reinterpret_cast<const char*>(buffer.get()), static_cast<size_t>(*size) };
}

} // namespace

TEST_CASE("Windows file APIs perform the same operations through UTF-8 and native-wide paths", "[file][windows]")
{
	SECTION("UTF-8 relative Unicode path")
	{
		static constexpr auto path = u8"thin_io_\u0444\u0430\u0439\u043B_utf8.tmp";
		exerciseFileOperationsThroughPath(reinterpret_cast<const char*>(path));
	}

	SECTION("native-wide relative Unicode path")
	{
		exerciseFileOperationsThroughPath(L"thin_io_\u0444\u0430\u0439\u043B_wide.tmp");
	}
}

TEST_CASE("Windows UTF-8 and native-wide file APIs address the same Unicode file", "[file][windows]")
{
	static constexpr auto utf8Path = u8"thin_io_\u0441\u043F\u0456\u043B\u044C\u043D\u0438\u0439.tmp";
	static constexpr wchar_t nativePath[] = L"thin_io_\u0441\u043F\u0456\u043B\u044C\u043D\u0438\u0439.tmp";
	static constexpr char contents[] = "shared path";
	const char* const charPath = reinterpret_cast<const char*>(utf8Path);

	file::delete_file(nativePath);
	auto created = file::open_file(nativePath, file::access_mode::Write, file::open_disposition::CreateNew);
	REQUIRE(created);
	REQUIRE(created.write(contents, sizeof(contents)) == sizeof(contents));
	REQUIRE(created.close());

	file opened;
	REQUIRE(opened.open(charPath, file::access_mode::Read, file::open_disposition::OpenExisting));
	std::array<char, sizeof(contents)> readContents{};
	REQUIRE(opened.read(readContents.data(), readContents.size()) == readContents.size());
	CHECK(readContents == std::to_array(contents));
	REQUIRE(opened.close());
	REQUIRE(file::delete_file(charPath));
}

TEST_CASE("Windows explicit sharing mode is honored exactly", "[file][windows]")
{
	static constexpr const char testFilePath[] = "thin_io_sharing.tmp";
	file::delete_file(testFilePath);

	file writer;
	REQUIRE(writer.open(testFilePath, file::access_mode::Write)); // sharing_mode::Default: concurrent readers allowed

	file reader;
	CHECK_FALSE(reader.open(testFilePath, file::access_mode::Read, file::sys_cache_mode::CachingEnabled, file::sharing_mode::NoSharing));
	CHECK(file::error_code() == ERROR_SHARING_VIOLATION);

	CHECK(reader.open(testFilePath, file::access_mode::Read, file::sys_cache_mode::CachingEnabled,
					  file::sharing_mode::ShareRead | file::sharing_mode::ShareWrite));
	REQUIRE(reader.close());

	CHECK(reader.open(testFilePath, file::access_mode::Read)); // sharing_mode::Default tolerates the concurrent writer
	REQUIRE(reader.close());

	REQUIRE(writer.close());
	REQUIRE(file::delete_file(testFilePath));
}

TEST_CASE("Windows set_hidden toggles the hidden attribute", "[file][windows]")
{
	static constexpr const char testFilePath[] = "thin_io_hidden.tmp";
	file::delete_file(testFilePath);

	file f;
	REQUIRE(f.open(testFilePath, file::access_mode::Write, file::open_disposition::CreateNew));

	REQUIRE(f.set_hidden(true));
	CHECK((::GetFileAttributesA(testFilePath) & FILE_ATTRIBUTE_HIDDEN) != 0);

	REQUIRE(f.set_hidden(false));
	CHECK((::GetFileAttributesA(testFilePath) & FILE_ATTRIBUTE_HIDDEN) == 0);

	REQUIRE(f.close());
	REQUIRE(file::delete_file(testFilePath));
}

TEST_CASE("Windows handle-based set_times rejects an unrepresentable time", "[file][windows]")
{
	static constexpr const char testFilePath[] = "thin_io_times.tmp";
	file::delete_file(testFilePath);

	file f;
	REQUIRE(f.open(testFilePath, file::access_mode::ReadWrite, file::open_disposition::CreateNew));
	const auto before = f.times();
	REQUIRE(before);

	entry_times requested;
	requested.last_write = timestamp{ .seconds = -12'000'000'000, .nanoseconds = 0 }; // Before the FILETIME epoch
	CHECK_FALSE(f.set_times(requested));
	CHECK(file::error_code() == ERROR_INVALID_PARAMETER);
	CHECK(f.times()->last_write == before->last_write);

	REQUIRE(f.close());
	REQUIRE(file::delete_file(testFilePath));
}

TEST_CASE("Windows attribute updates preserve the flags outside their scope", "[file][windows]")
{
	static constexpr const char testFilePath[] = "thin_io_attrs.tmp";
	file::delete_file(testFilePath);

	file f;
	REQUIRE(f.open(testFilePath, file::access_mode::ReadWrite, file::open_disposition::CreateNew));
	REQUIRE(::SetFileAttributesA(testFilePath, FILE_ATTRIBUTE_ARCHIVE) != 0); // A known flag outside the permission set

	REQUIRE(f.set_permissions(file_permissions{ .read_only = true }));
	REQUIRE(f.set_hidden(true)); // Must not clobber the read-only flag
	CHECK(f.permissions()->read_only);
	CHECK(f.permissions()->hidden);

	// set_permissions owns all three of its flags: hidden was requested false here, so it must be cleared
	REQUIRE(f.set_permissions(file_permissions{ .system = true }));
	const auto afterRewrite = f.permissions();
	REQUIRE(afterRewrite);
	CHECK(*afterRewrite == file_permissions{ .system = true });

	CHECK((::GetFileAttributesA(testFilePath) & FILE_ATTRIBUTE_ARCHIVE) != 0); // Untouched throughout

	REQUIRE(f.set_permissions(file_permissions{}));
	REQUIRE(f.close());
	REQUIRE(file::delete_file(testFilePath));
}

TEST_CASE("Windows clearing the last remaining attribute flag works", "[file][windows]")
{
	// A file whose only attribute is HIDDEN: clearing it computes an attribute value of 0, which
	// SetFileInformationByHandle would treat as "leave unchanged" without the FILE_ATTRIBUTE_NORMAL substitution.
	static constexpr const char testFilePath[] = "thin_io_attrs.tmp";
	file::delete_file(testFilePath);

	file f;
	REQUIRE(f.open(testFilePath, file::access_mode::ReadWrite, file::open_disposition::CreateNew));
	REQUIRE(::SetFileAttributesA(testFilePath, FILE_ATTRIBUTE_HIDDEN) != 0);

	REQUIRE(f.set_hidden(false));
	CHECK((::GetFileAttributesA(testFilePath) & FILE_ATTRIBUTE_HIDDEN) == 0);

	REQUIRE(f.close());
	REQUIRE(file::delete_file(testFilePath));
}

TEST_CASE("Windows delete_file fails on a read-only file", "[file][windows]")
{
	static constexpr const char testFilePath[] = "thin_io_ro_delete.tmp";
	file::delete_file(testFilePath);

	file f;
	REQUIRE(f.open(testFilePath, file::access_mode::Write, file::open_disposition::CreateNew));
	REQUIRE(f.set_permissions(file_permissions{ .read_only = true }));
	REQUIRE(f.close());

	CHECK_FALSE(file::delete_file(testFilePath));
	CHECK(file::error_code() == ERROR_ACCESS_DENIED);

	REQUIRE(::SetFileAttributesA(testFilePath, FILE_ATTRIBUTE_NORMAL) != 0);
	REQUIRE(file::delete_file(testFilePath));
}

TEST_CASE("Windows file APIs support long paths independently of process policy", "[file][windows]")
{
	std::array<wchar_t, windows_path_buffer::max_length + 1> currentDirectory{};
	const DWORD currentDirectoryLength = ::GetCurrentDirectoryW(static_cast<DWORD>(currentDirectory.size()), currentDirectory.data());
	REQUIRE(currentDirectoryLength > 0);
	REQUIRE(currentDirectoryLength < currentDirectory.size());

	longPathFixture fixture;
	std::wstring directory{currentDirectory.data(), currentDirectoryLength};
	directory += L"\\thin_io_long_path_" + std::to_wstring(::GetCurrentProcessId()) + L"_" + std::to_wstring(::GetTickCount64());
	REQUIRE(createDirectory(directory.c_str()));
	fixture.directories.push_back(directory);

	for (size_t segment = 0; directory.size() < static_cast<size_t>(MAX_PATH) + 64; ++segment)
	{
		directory += L"\\segment_" + std::to_wstring(segment) + L"_abcdefghijklmnopqrstuvwxyz";
		REQUIRE(createDirectory(directory.c_str()));
		fixture.directories.push_back(directory);
	}

	fixture.filePath = directory + L"\\\u0444\u0430\u0439\u043B.tmp";
	REQUIRE(fixture.filePath.size() > static_cast<size_t>(MAX_PATH));
	const auto utf8Path = toUtf8(fixture.filePath);
	REQUIRE(utf8Path);

	static constexpr char contents[] = "long path";
	auto created = file::open_file(fixture.filePath.c_str(), file::access_mode::Write, file::open_disposition::CreateNew);
	REQUIRE(created);
	REQUIRE(created.write(contents, sizeof(contents)) == sizeof(contents));
	REQUIRE(created.close());

	file opened;
	REQUIRE(opened.open(utf8Path->c_str(), file::access_mode::Read, file::open_disposition::OpenExisting));
	std::array<char, sizeof(contents)> readContents{};
	REQUIRE(opened.read(readContents.data(), readContents.size()) == readContents.size());
	CHECK(readContents == std::to_array(contents));
	if (opened.volume_has_alternate_streams() == true)
	{
		writeStream(fixture.filePath + L":extra", "stream");
		CHECK(readStream(opened, L"extra") == "stream");
	}
	REQUIRE(opened.close());
	REQUIRE(file::delete_file(utf8Path->c_str()));
	fixture.filePath.clear();
}

TEST_CASE("Windows alternate_streams lists the streams without the contents", "[file][windows]")
{
	static constexpr wchar_t path[] = L"thin_io_streams.tmp";
	file::delete_file(path);
	writeStream(path, "contents");

	file opened;
	REQUIRE(opened.open(path, file::access_mode::Read));
	const auto supported = opened.volume_has_alternate_streams();
	REQUIRE(supported);
	REQUIRE(supported == !test_volume::isFatFamily());

	REQUIRE(opened.alternate_streams() == std::vector<alternate_stream>{});

	if (*supported)
	{
		// Enough of them to outgrow the first buffer of the query
		static constexpr size_t streamCount = 100;
		std::vector<alternate_stream> expected;
		for (size_t i = 0; i < streamCount; ++i)
		{
			const alternate_stream stream{ .name = L"a stream with a long enough name " + std::to_wstring(i), .size = i };
			writeStream(std::wstring{ path } + L':' + stream.name, std::string(i, 'x'));
			expected.push_back(stream);
		}

		auto streams = opened.alternate_streams();
		REQUIRE(streams);
		for (auto* list : { &*streams, &expected })
			std::ranges::sort(*list, {}, &alternate_stream::name);
		CHECK(*streams == expected);
	}
	else
		WARN("This filesystem has no alternate data streams: listing them skipped");

	REQUIRE(opened.close());
	REQUIRE(file::delete_file(path));
}

TEST_CASE("Windows open_alternate_stream opens a stream of the open file", "[file][windows]")
{
	static constexpr wchar_t path[] = L"thin_io_open_stream.tmp";
	file::delete_file(path);
	writeStream(path, "contents");

	file opened;
	REQUIRE(opened.open(path, file::access_mode::Read));
	if (opened.volume_has_alternate_streams() != true)
	{
		WARN("This filesystem has no alternate data streams: test skipped");
		REQUIRE(opened.close());
		REQUIRE(file::delete_file(path));
		return;
	}
	writeStream(std::wstring{ path } + L":extra", "stream");

	SECTION("by its name, in any letter case")
	{
		CHECK(readStream(opened, L"extra") == "stream");
		CHECK(readStream(opened, L"EXTRA") == "stream");
	}

	SECTION("uncached")
	{
		CHECK(readStream(opened, L"extra", file::sys_cache_mode::NoOsCaching) == "stream");
	}

	SECTION("after the file was renamed")
	{
		static constexpr wchar_t renamedPath[] = L"thin_io_open_stream_renamed.tmp";
		file::delete_file(renamedPath);
		REQUIRE(rename_entry(path, renamedPath, existing_destination::fail));
		CHECK(readStream(opened, L"extra") == "stream");
		REQUIRE(rename_entry(renamedPath, path, existing_destination::fail));
	}

	SECTION("not one that does not exist, nor one of a file that is not open")
	{
		file stream;
		CHECK_FALSE(stream.open_alternate_stream(opened, L"missing"));
		CHECK(file::error_code() == ERROR_FILE_NOT_FOUND);
		CHECK_FALSE(stream.open_alternate_stream(file{}, L"extra"));
	}

	REQUIRE(opened.close());
	REQUIRE(file::delete_file(path));
}

TEST_CASE("Windows open_alternate_stream opens the target's stream for a file opened through a link", "[file][windows][link]")
{
	if (test_volume::linksUnsupported())
		return;

	static constexpr wchar_t directoryPath[] = L"thin_io_stream_target";
	static constexpr wchar_t targetPath[] = L"thin_io_stream_target\\file.tmp";
	static constexpr wchar_t linkPath[] = L"thin_io_stream_link";
	(void)remove_entry(linkPath);
	(void)remove_entry(targetPath);
	(void)remove_entry(directoryPath);
	REQUIRE(create_directory(directoryPath));
	writeStream(targetPath, "contents");

	file target;
	REQUIRE(target.open(targetPath, file::access_mode::Read));
	const bool supported = target.volume_has_alternate_streams() == true;
	REQUIRE(target.close());

	const auto checkThrough = [](const wchar_t* const pathThroughLink) {
		file opened;
		REQUIRE(opened.open(pathThroughLink, file::access_mode::Read));
		CHECK(readStream(opened, L"extra") == "stream");
		REQUIRE(opened.close());
	};

	if (!supported)
		WARN("This filesystem has no alternate data streams: test skipped");
	else
	{
		writeStream(std::wstring{ targetPath } + L":extra", "stream");

		SECTION("a junction to its folder")
		{
			REQUIRE(createJunction(linkPath, directoryPath));
			checkThrough(L"thin_io_stream_link\\file.tmp");
			REQUIRE(remove_entry(linkPath));
		}

		SECTION("a symbolic link to it")
		{
			const auto created = create_link(linkPath, link_definition{ .type = link_type::symbolic_link, .target = targetPath });
			if (!created && created.error().native_code == ERROR_PRIVILEGE_NOT_HELD)
				WARN("Symbolic-link creation is unavailable: test skipped");
			else
			{
				REQUIRE(created);
				checkThrough(linkPath);
				REQUIRE(remove_entry(linkPath));
			}
		}
	}

	REQUIRE(remove_entry(targetPath));
	REQUIRE(remove_entry(directoryPath));
}
