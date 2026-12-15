#include "file_linux.hpp"
#include "timestamp_linux.hpp"

#include <assert.h>
#include <errno.h>
#include <string.h> // strerror

#include <fcntl.h>
 #include <sys/mman.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <limits>

#ifdef __APPLE__
#include <sys/attr.h> // fsetattrlist, ATTR_CMN_CRTIME

#define O_LARGEFILE 0 // Not needed
#define pread64 pread
#define pwrite64 pwrite
#define ftruncate64 ftruncate
#define lseek64 lseek
#define fstat64 fstat
#define stat64 stat
#define mmap64 mmap
using off64_t = off_t;
#endif

using namespace thin_io;

// macOS fails a transfer of more than INT_MAX bytes with EINVAL; an oversized request is clamped and completes as a partial
// transfer, which callers must handle anyway. The clamp is 64 KiB-aligned so aligned O_DIRECT I/O stays aligned.
[[nodiscard]] static inline constexpr size_t requestableIoSize(const uint64_t size) noexcept
{
	constexpr size_t maxRequestSize = 0x7FFF'0000u;
	return size < maxRequestSize ? static_cast<size_t>(size) : maxRequestSize;
}

bool file_impl::open(const char* path, const access_mode accessMode, const open_disposition disposition,
					 sys_cache_mode cacheMode, sharing_mode /*sharingMode*/) noexcept
{
	if (is_open() && !close())
		return false;

	if (accessMode == access_mode::Read && disposition == open_disposition::CreateOrTruncate) [[unlikely]]
	{
		errno = EINVAL;
		return false;
	}

	int flags = O_LARGEFILE | O_CLOEXEC; // Not inherited by child processes, as on Windows
	switch (accessMode) {
	case access_mode::Read:
		flags |= O_RDONLY | O_NONBLOCK;
		break;
	case access_mode::Write:
		flags |= O_WRONLY;
		break;
	case access_mode::ReadWrite:
		flags |= O_RDWR;
		break;
	}

	switch (disposition)
	{
	case open_disposition::OpenExisting:
		break;
	case open_disposition::OpenOrCreate:
		flags |= O_CREAT;
		break;
	case open_disposition::CreateNew:
		flags |= O_CREAT | O_EXCL;
		break;
	case open_disposition::CreateOrTruncate:
		flags |= O_CREAT | O_TRUNC;
		break;
	}

#ifdef __linux__
	if (cacheMode == sys_cache_mode::NoOsCaching) [[unlikely]]
		flags |= O_DIRECT;
#endif

	// The meaning of sharingMode is not the same as the POSIX access mode. Ignore sharing flags.
	int permissions = 0;
	if ((flags & O_CREAT) != 0) // The permissions argument is ignored unless O_CREAT is specified
	{
		permissions |= (S_IRUSR | S_IRGRP | S_IROTH);
		permissions |= (S_IWUSR | S_IWGRP | S_IWOTH);
	}

	_fd = ::open(path, flags, permissions);

#ifdef __linux__
	// The results are ignored: a failed hint leaves an ordinary cached open
	if (cacheMode == sys_cache_mode::SequentialCaching && is_open())
		(void)::posix_fadvise(_fd, 0, 0, POSIX_FADV_SEQUENTIAL);
	else if (cacheMode == sys_cache_mode::RandomAccessCaching && is_open())
		(void)::posix_fadvise(_fd, 0, 0, POSIX_FADV_RANDOM);
#endif

#ifdef __APPLE__
	if (cacheMode == sys_cache_mode::NoOsCaching && is_open()) [[unlikely]]
	{
		fcntl(_fd, F_NOCACHE, 1);
		fcntl(_fd, F_RDAHEAD, 0);
	}
	else if (cacheMode == sys_cache_mode::RandomAccessCaching && is_open())
		fcntl(_fd, F_RDAHEAD, 0);
#endif

	return is_open();
}

bool file_impl::close() noexcept
{
	for (const auto& mapping: _memoryMappings)
		::munmap(mapping.addr, mapping.length);
	_memoryMappings.clear();

	if (!is_open())
		return false;

	const int fd = _fd;
	_fd = -1; // A failed close is not safely retryable because the descriptor number may already have been reused.
	return ::close(fd) == 0;
}

std::optional<uint64_t> file_impl::read(void *dest, uint64_t size) noexcept
{
	ssize_t bytesRead = ::read(_fd, dest, requestableIoSize(size));
	return bytesRead >= 0 ? static_cast<uint64_t>(bytesRead) : std::optional<uint64_t>{};
}

std::optional<uint64_t> file_impl::write(const void *src, uint64_t size) noexcept
{
	const ssize_t bytesWritten = ::write(_fd, src, requestableIoSize(size));
	return bytesWritten >= 0 ? static_cast<uint64_t>(bytesWritten) : std::optional<uint64_t>{};
}

std::optional<uint64_t> file_impl::pread(void *dest, uint64_t size, uint64_t pos) noexcept
{
	// Past any file's end; as off64_t it would be negative and fail with EINVAL
	if (pos > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) [[unlikely]]
		return 0;

	const ssize_t bytesRead = ::pread64(_fd, dest, requestableIoSize(size), static_cast<off64_t>(pos));
	return bytesRead >= 0 ? static_cast<uint64_t>(bytesRead) : std::optional<uint64_t>{};
}

std::optional<uint64_t> file_impl::pwrite(const void *src, uint64_t size, uint64_t pos) noexcept
{
	const ssize_t bytesWritten = ::pwrite64(_fd, src, requestableIoSize(size), static_cast<off64_t>(pos));
	return bytesWritten >= 0 ? static_cast<uint64_t>(bytesWritten) : std::optional<uint64_t>{};
}

std::optional<uint64_t> file_impl::size() const noexcept
{
	struct stat64 s;
	if (::fstat64(_fd, &s) == 0)
		return static_cast<uint64_t>(s.st_size);
	return {};
}

std::optional<bool> file_impl::is_regular_file() const noexcept
{
	struct stat64 info;
	if (::fstat64(_fd, &info) == 0)
		return S_ISREG(info.st_mode);
	return {};
}

bool file_impl::enable_caching() noexcept
{
#ifdef __linux__
	const int flags = ::fcntl(_fd, F_GETFL);
	return flags != -1 && ::fcntl(_fd, F_SETFL, flags & ~O_DIRECT) != -1;
#elif defined(__APPLE__)
	return ::fcntl(_fd, F_NOCACHE, 0) != -1 && ::fcntl(_fd, F_RDAHEAD, 1) != -1;
#else
	return true;
#endif
}

std::optional<entry_times> file_impl::times() const noexcept
{
	struct stat64 info;
	if (::fstat64(_fd, &info) != 0) [[unlikely]]
		return {};

	entry_times times;
#ifdef __APPLE__
	times.creation = fromTimespec(info.st_birthtimespec);
	times.last_access = fromTimespec(info.st_atimespec);
	times.last_write = fromTimespec(info.st_mtimespec);
#else
	times.last_access = fromTimespec(info.st_atim);
	times.last_write = fromTimespec(info.st_mtim);
#ifdef STATX_BTIME
	times.creation = statxBirthTime(_fd, "", AT_EMPTY_PATH);
#endif
#endif

	return times;
}

bool file_impl::set_times(const entry_times& times) noexcept
{
	if (times.last_access.is_set() || times.last_write.is_set())
	{
		const timespec ts[2] { toTimespecOrOmit(times.last_access), toTimespecOrOmit(times.last_write) };
		if (::futimens(_fd, ts) != 0)
			return false;
	}

#ifdef __APPLE__
	// Applied after futimens() so that an explicitly requested birth time cannot be clobbered by a side effect of
	// setting the modification time.
	if (times.creation.is_set())
	{
		attrlist attributes{};
		attributes.bitmapcount = ATTR_BIT_MAP_COUNT;
		attributes.commonattr = ATTR_CMN_CRTIME;

		timespec creation = toTimespec(times.creation);
		if (::fsetattrlist(_fd, &attributes, &creation, sizeof(creation), 0) != 0)
			return false;
	}
#endif

	return true;
}

std::optional<file_permissions> file_impl::permissions() const noexcept
{
	struct stat64 info;
	if (::fstat64(_fd, &info) != 0) [[unlikely]]
		return {};

	return file_permissions{ .mode = static_cast<uint32_t>(info.st_mode) & 07777u };
}

bool file_impl::set_permissions(const file_permissions permissions) noexcept
{
	// The mask guards against a caller passing a raw st_mode with file-type bits
	return ::fchmod(_fd, static_cast<mode_t>(permissions.mode & 07777u)) == 0;
}

std::optional<uint64_t> file_impl::pos() const noexcept
{
	const off64_t pos = ::lseek64(_fd, 0, SEEK_CUR);
	return pos >= 0 ? static_cast<uint64_t>(pos) : std::optional<uint64_t>{};
}

bool file_impl::set_pos(uint64_t newPos) noexcept
{
	const off64_t pos = ::lseek64(_fd, static_cast<off64_t>(newPos), SEEK_SET);
	return pos == static_cast<off64_t>(newPos);
}

bool file_impl::resize(const uint64_t newFileSize) noexcept
{
	if (newFileSize > static_cast<uint64_t>(std::numeric_limits<off64_t>::max())) [[unlikely]]
	{
		errno = EFBIG;
		return false;
	}

	return ::ftruncate64(_fd, static_cast<off64_t>(newFileSize)) == 0;
}

bool file_impl::preallocate(const uint64_t requestedSize) noexcept
{
	struct stat64 fileInfo;
	if (::fstat64(_fd, &fileInfo) != 0) [[unlikely]]
		return false;

	if (requestedSize > static_cast<uint64_t>(fileInfo.st_size) || requestedSize > static_cast<uint64_t>(std::numeric_limits<off64_t>::max())) [[unlikely]]
	{
		errno = requestedSize > static_cast<uint64_t>(std::numeric_limits<off64_t>::max()) ? EFBIG : EINVAL;
		return false;
	}

	if (requestedSize == 0)
		return true;

#ifdef __APPLE__
	const uint64_t allocatedBlocks = static_cast<uint64_t>(fileInfo.st_blocks);
	const uint64_t requestedBlocks = requestedSize / 512 + (requestedSize % 512 != 0);
	if (allocatedBlocks >= requestedBlocks)
		return true;

	// st_blocks reports the file's existing backing store. F_PREALLOCATE adds the missing amount at the physical EOF
	// without changing the logical size.
	uint64_t bytesToAllocate = requestedSize - allocatedBlocks * 512;
	fstore_t fst{};
	fst.fst_flags = F_ALLOCATECONTIG; // Prefer a single contiguous extent
	fst.fst_posmode = F_PEOFPOSMODE;
	fst.fst_offset = 0;
	fst.fst_length = static_cast<off_t>(bytesToAllocate);
	const bool contiguousAllocationSucceeded = ::fcntl(_fd, F_PREALLOCATE, &fst) != -1;
	if (contiguousAllocationSucceeded && fst.fst_bytesalloc >= fst.fst_length)
		return true;

	if (contiguousAllocationSucceeded && fst.fst_bytesalloc > 0)
		bytesToAllocate -= static_cast<uint64_t>(fst.fst_bytesalloc);

	fst.fst_flags = F_ALLOCATEALL; // Fall back to a possibly fragmented allocation
	fst.fst_length = static_cast<off_t>(bytesToAllocate);
	fst.fst_bytesalloc = 0;
	if (::fcntl(_fd, F_PREALLOCATE, &fst) == -1) [[unlikely]]
		return false;

	if (fst.fst_bytesalloc < fst.fst_length) [[unlikely]]
	{
		errno = ENOSPC;
		return false;
	}

	return true;
#elif defined(__linux__)
	// Not posix_fallocate: where the filesystem has no preallocation, such as exFAT, glibc emulates it by reading
	// and rewriting the range. That reserves nothing a write would not, and fails on a write-only descriptor.
	return ::fallocate64(_fd, 0, 0, static_cast<off64_t>(requestedSize)) == 0;
#else
	// The requested range is already within the logical file size, so posix_fallocate does not extend the file.
	// It reports errors through its return value rather than errno.
	const int err = ::posix_fallocate64(_fd, 0, static_cast<off64_t>(requestedSize));
	if (err != 0) [[unlikely]]
	{
		errno = err;
		return false;
	}

	return true;
#endif
}

bool file_impl::fsync() noexcept
{
#ifndef __APPLE__
	return ::fsync(_fd) == 0;
#else
	return ::fcntl(_fd, F_FULLFSYNC, 0) != -1;
#endif
}

bool file_impl::fdatasync() noexcept
{
#ifndef __APPLE__
	return ::fdatasync(_fd) == 0;
#else
	return fsync();
#endif
}

void* file_impl::mmap(mmap_access_mode mode, const uint64_t offset, const uint64_t length) noexcept
{
	assert(is_open()); // Not required for correctness here (::mmap fails on a bad descriptor), but loud in debug like the Windows version

	// The range check turns what would be a deferred SIGBUS on first access past EOF into an immediate failure
	const auto fileSize = size();
	if (!fileSize) [[unlikely]]
		return nullptr; // fstat has set errno
	if (length == 0 || offset > *fileSize || length > *fileSize - offset) [[unlikely]]
	{
		errno = EINVAL;
		return nullptr;
	}

	// Offset must be a multiple of page size!
	auto actualOffset = offset;
	if (offset != 0) [[unlikely]]
	{
		// Query only once
		static const uint64_t pageSize = (uint64_t)::sysconf(_SC_PAGE_SIZE);
		const auto nPages = offset / pageSize;
		actualOffset = nPages * pageSize; // Find the closest suitable lower offset
	}

	const auto offsetDiff = offset - actualOffset;
	const int protectFlag = mode == mmap_access_mode::ReadOnly ? PROT_READ : (PROT_READ | PROT_WRITE);
	void* addr = ::mmap64(nullptr, length + offsetDiff, protectFlag, MAP_SHARED, _fd, static_cast<off64_t>(actualOffset));
	if (addr == MAP_FAILED) [[unlikely]]
		return nullptr;

	auto* userAddress = reinterpret_cast<std::byte*>(addr) + offsetDiff;
	_memoryMappings.push_back(Mapping{.addr = addr, .userAddr = userAddress, .length = length + offsetDiff});

	return userAddress;
}

bool file_impl::unmap(void* mapAddress) noexcept
{
	auto it = std::find_if(_memoryMappings.begin(), _memoryMappings.end(), [mapAddress](const Mapping& m) {
		return m.userAddr == mapAddress;
	});

	if (it == _memoryMappings.end()) [[unlikely]]
		return false;

	if (::munmap(it->addr, it->length) == 0) [[likely]]
	{
		_memoryMappings.erase(it);
		return true;
	}

	return false;
}

int file_impl::error_code() noexcept
{
	return errno;
}

std::string file_impl::text_for_error(int ec) noexcept
{
	return ::strerror(ec);
}

bool file_impl::delete_file(const char *filePath) noexcept
{
	return ::unlink(filePath) == 0;
}
