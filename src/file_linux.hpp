#pragma once
#include "file_interface.hpp"

#include <utility>
#include <vector>

namespace thin_io {

class [[nodiscard]] file_impl final : public file_constants {
public:
	file_impl() noexcept = default;
	inline file_impl(file_impl&& other) noexcept;
	inline ~file_impl() noexcept;

	inline file_impl& operator=(file_impl&& other) noexcept;

	bool open(const char* path, access_mode accessMode,
			  open_disposition disposition,
			  sys_cache_mode cacheMode,
			  sharing_mode sharingMode) noexcept;

	// Does not check if the handle was open, returns false if it wasn't
	bool close() noexcept;

	[[nodiscard]] inline bool is_open() const noexcept;

	std::optional<uint64_t> read(void* dest, uint64_t size) noexcept;
	std::optional<uint64_t> write(const void* src, uint64_t size) noexcept;

	// Note: the file position is NOT altered (unlike on Win32)
	std::optional<uint64_t> pread(void* dest, uint64_t size, uint64_t pos) noexcept;
	std::optional<uint64_t> pwrite(const void* src, uint64_t size, uint64_t pos) noexcept;

	[[nodiscard]] std::optional<uint64_t> pos() const noexcept;
	// Sets the absolute file position. Do not use this call in new code, use pread / pwrite instead.
	bool set_pos(uint64_t newPos) noexcept;

	[[nodiscard]] bool resize(uint64_t newFileSize) noexcept;
	[[nodiscard]] bool preallocate(uint64_t size) noexcept;

	[[nodiscard]] bool fsync() noexcept;
	[[nodiscard]] bool fdatasync() noexcept;

	[[nodiscard]] void* mmap(mmap_access_mode mode, uint64_t offset, uint64_t length) noexcept;
	[[nodiscard]] bool unmap(void* mapAddress) noexcept;


	[[nodiscard]] std::optional<uint64_t> size() const noexcept;
	[[nodiscard]] std::optional<bool> is_regular_file() const noexcept;
	[[nodiscard]] bool enable_caching() noexcept;

	[[nodiscard]] std::optional<entry_times> times() const noexcept;
	[[nodiscard]] bool set_times(const entry_times& times) noexcept;
	[[nodiscard]] std::optional<file_permissions> permissions() const noexcept;
	[[nodiscard]] bool set_permissions(file_permissions permissions) noexcept;

	static bool delete_file(const char* filePath) noexcept;

	[[nodiscard]] static int error_code() noexcept;
	[[nodiscard]] static std::string text_for_error(int ec) noexcept;

private:
	struct Mapping {
		void* addr = nullptr;
		void* userAddr = nullptr;
		uint64_t length = 0;
	};

	std::vector<Mapping> _memoryMappings;
	int _fd = -1;
};

inline file_impl::file_impl(file_impl &&other) noexcept
	: _memoryMappings{std::move(other._memoryMappings)}, _fd{other._fd}
{
	other._fd = -1;
}

inline file_impl::~file_impl() noexcept
{
	close();
}

inline file_impl& file_impl::operator=(file_impl&& other) noexcept
{
	close();
	_memoryMappings = std::move(other._memoryMappings);
	_fd = other._fd;
	other._fd = -1;
	return *this;
}

inline bool file_impl::is_open() const noexcept
{
	return _fd != -1;
}

}
