#pragma once

#include <cstddef>
#include <memory>
#include <new>
#include <stdint.h>

namespace thin_io {

// sys_cache_mode::NoOsCaching requires the buffer address, the file position and the transfer size to be multiples of the
// storage's sector size. 4 KiB is a multiple of every common one.
inline constexpr uint64_t uncached_io_alignment = 4096;

// The transfer size for this many bytes: rounded up to uncached_io_alignment
[[nodiscard]] constexpr uint64_t uncached_io_size(const uint64_t bytes) noexcept
{
	return (bytes + uncached_io_alignment - 1) / uncached_io_alignment * uncached_io_alignment;
}

struct uncached_io_buffer_deleter {
	void operator()(std::byte* buffer) const noexcept { ::operator delete[](buffer, std::align_val_t{ uncached_io_alignment }); }
};

using uncached_io_buffer = std::unique_ptr<std::byte[], uncached_io_buffer_deleter>;

// Uninitialized. May throw std::bad_alloc.
[[nodiscard]] inline uncached_io_buffer make_uncached_io_buffer(const size_t size)
{
	return uncached_io_buffer{ static_cast<std::byte*>(::operator new[](size, std::align_val_t{ uncached_io_alignment })) };
}

} // namespace thin_io
