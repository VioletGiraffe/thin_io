#include "volume_eject_guard.hpp"
#include "eject_steps_win.hpp"
#include "handle_win.hpp"
#include "windows_path_win.hpp"

#include <Windows.h>
#include <cfgmgr32.h>

#include <condition_variable>
#include <memory>
#include <mutex>
#include <stdint.h>
#include <utility>

#pragma comment(lib, "cfgmgr32.lib") // CM_Register_Notification

namespace thin_io {

// The callback registered with CM_Register_Notification runs on an OS thread.
struct volume_eject_guard::impl {
	enum class volume_state : uint8_t { open, ejecting, released };

	impl() = default;
	~impl()
	{
		if (notification != nullptr)
			::CM_Unregister_Notification(notification);
	}

	impl(const impl&) = delete;
	impl& operator=(const impl&) = delete;

	std::mutex mutex;
	std::condition_variable accessEnded;
	int accesses = 0;
	volume_state volume = volume_state::open;
	HCMNOTIFICATION notification = nullptr;
};

namespace {

// Windows sends an eject's lock notification, waits for the callbacks, then locks: an access ended here is out of its way
DWORD CALLBACK onVolumeEvent(HCMNOTIFICATION, PVOID context, CM_NOTIFY_ACTION action, PCM_NOTIFY_EVENT_DATA eventData, DWORD) noexcept
{
	using enum volume_eject_guard::impl::volume_state;

	const eject_step step = ejectStepOf(action, eventData);
	if (step == eject_step::none)
		return ERROR_SUCCESS;

	auto& guard = *static_cast<volume_eject_guard::impl*>(context);
	std::unique_lock lock{ guard.mutex };
	switch (step)
	{
	case eject_step::started:
		if (guard.volume == open)
			guard.volume = ejecting;
		guard.accessEnded.wait(lock, [&guard] { return guard.accesses == 0; });
		break;
	case eject_step::volumeStays:
		if (guard.volume == ejecting)
			guard.volume = open;
		break;
	default:
		guard.volume = released;
		break;
	}

	return ERROR_SUCCESS; // Never vetoes the removal
}

// Null where the path cannot be opened or the registration fails
[[nodiscard]] std::unique_ptr<volume_eject_guard::impl> registerForEjects(const windows_path_buffer& path)
{
	if (!path)
		return nullptr;

	const HANDLE directory = ::CreateFileW(path.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (directory == INVALID_HANDLE_VALUE)
		return nullptr;
	// The registration goes on delivering once the handle is closed (measured), so the guard holds nothing open on the volume
	const file_handle handle{ directory };

	auto guard = std::make_unique<volume_eject_guard::impl>();
	CM_NOTIFY_FILTER filter{};
	filter.cbSize = sizeof(filter);
	filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE;
	filter.u.DeviceHandle.hTarget = directory;
	if (::CM_Register_Notification(&filter, guard.get(), onVolumeEvent, &guard->notification) != CR_SUCCESS)
	{
		guard->notification = nullptr;
		return nullptr;
	}

	return guard;
}

} // namespace

volume_eject_guard::access::access(access&& other) noexcept :
	_guard{ std::exchange(other._guard, nullptr) }
{
}

volume_eject_guard::access::~access()
{
	if (_guard == nullptr)
		return;

	{
		const std::lock_guard lock{ _guard->mutex };
		--_guard->accesses;
	}
	_guard->accessEnded.notify_all();
}

volume_eject_guard volume_eject_guard::watch(const native_char* const path)
{
	return volume_eject_guard{ registerForEjects(windows_path_buffer{ path }) };
}

volume_eject_guard volume_eject_guard::watch(const char* const utf8Path)
{
	return volume_eject_guard{ registerForEjects(windows_path_buffer{ utf8Path }) };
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
	if (!_impl)
		return access{ nullptr };

	const std::lock_guard lock{ _impl->mutex };
	if (_impl->volume != impl::volume_state::open)
		return {};

	++_impl->accesses;
	return access{ _impl.get() };
}

} // namespace thin_io
