#include "volume_eject_guard.hpp"

#include <utility>

namespace thin_io {

// Linux sends no notice before an unmount; macOS would need DiskArbitration's unmount approval
struct volume_eject_guard::impl {};

volume_eject_guard::access::access(access&& other) noexcept :
	_guard{ std::exchange(other._guard, nullptr) }
{
}

volume_eject_guard::access::~access() = default;

volume_eject_guard volume_eject_guard::watch(const native_char*)
{
	return volume_eject_guard{ nullptr };
}

volume_eject_guard::volume_eject_guard(std::unique_ptr<impl> guardImpl) noexcept :
	_impl{ std::move(guardImpl) }
{
}

volume_eject_guard::volume_eject_guard(volume_eject_guard&&) noexcept = default;
volume_eject_guard& volume_eject_guard::operator=(volume_eject_guard&&) noexcept = default;
volume_eject_guard::~volume_eject_guard() = default;

std::optional<volume_eject_guard::access> volume_eject_guard::begin_access()
{
	return access{ nullptr };
}

} // namespace thin_io
