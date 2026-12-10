// Manual probes on removable hardware, for what no CI machine has: a device eject, a media eject, and a lock held by another program.
// Each runs alone, by name, with THIN_IO_REMOVABLE_DIRECTORY naming a directory on the drive and the working directory elsewhere.
// They print every volume notification, watch event and result with its time, for reading alongside the checks.
#include "catch_thin_io.hpp"

#include "directory_watcher.hpp"
#include "volume_eject_guard.hpp"

#include <Windows.h>
#include <cfgmgr32.h>
#include <initguid.h> // Before the headers below, so that their GUIDs and property keys are defined: selectany
#include <devpkey.h>
#include <ioevent.h>
#include <winioctl.h>

#include <algorithm>
#include <chrono>
#include <functional>
#include <future>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdlib.h>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#pragma comment(lib, "cfgmgr32.lib")

using namespace thin_io;
using namespace std::chrono_literals;

namespace {

using steady_clock = std::chrono::steady_clock;

[[nodiscard]] double msSince(const steady_clock::time_point started) noexcept
{
	return std::chrono::duration<double, std::milli>(steady_clock::now() - started).count();
}

[[nodiscard]] std::string narrow(const std::wstring_view text)
{
	std::string result;
	for (const wchar_t c : text)
		result += c < 0x80 ? static_cast<char>(c) : '?';
	return result;
}

[[nodiscard]] std::wstring removableDirectory()
{
	const wchar_t* const directory = ::_wgetenv(L"THIN_IO_REMOVABLE_DIRECTORY");
	if (directory == nullptr)
		FAIL("THIN_IO_REMOVABLE_DIRECTORY must name a directory on the removable drive");
	return directory;
}

// \\?\Volume{...} without the trailing separator, which would open the root directory instead of the volume
[[nodiscard]] std::wstring volumeDevicePath(const std::wstring& directory)
{
	wchar_t mountPoint[MAX_PATH];
	wchar_t volumeName[MAX_PATH];
	if (!::GetVolumePathNameW(directory.c_str(), mountPoint, MAX_PATH) || !::GetVolumeNameForVolumeMountPointW(mountPoint, volumeName, MAX_PATH))
	{
		const DWORD error = ::GetLastError();
		FAIL("No mounted volume holds " << narrow(directory) << ", error " << error << ": check the drive letter, and that the media is in");
	}

	std::wstring path{ volumeName };
	path.pop_back();
	return path;
}

struct handle_closer {
	void operator()(const HANDLE handle) const noexcept
	{
		if (handle != INVALID_HANDLE_VALUE)
			::CloseHandle(handle);
	}
};
using unique_handle = std::unique_ptr<void, handle_closer>;

// Opened with no access: the volume's file system is not mounted for it
[[nodiscard]] std::optional<STORAGE_DEVICE_NUMBER> storageDeviceNumber(const wchar_t* const devicePath)
{
	const unique_handle device{ ::CreateFileW(devicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr) };
	if (device.get() == INVALID_HANDLE_VALUE)
		return {};

	STORAGE_DEVICE_NUMBER number{};
	DWORD bytes = 0;
	if (!::DeviceIoControl(device.get(), IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &number, sizeof(number), &bytes, nullptr))
		return {};
	return number;
}

// The volume's disk, or its nearest removable ancestor
[[nodiscard]] DEVINST ejectableDeviceOf(const std::wstring& volumePath)
{
	const auto volumeNumber = storageDeviceNumber(volumePath.c_str());
	REQUIRE(volumeNumber);

	GUID diskInterface = GUID_DEVINTERFACE_DISK;
	ULONG length = 0;
	REQUIRE(::CM_Get_Device_Interface_List_SizeW(&length, &diskInterface, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) == CR_SUCCESS);
	std::wstring interfaces(length, L'\0');
	REQUIRE(::CM_Get_Device_Interface_ListW(&diskInterface, nullptr, interfaces.data(), length, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) == CR_SUCCESS);

	// A double-NUL-terminated list
	for (const wchar_t* disk = interfaces.c_str(); *disk != L'\0'; disk += ::wcslen(disk) + 1)
	{
		const auto diskNumber = storageDeviceNumber(disk);
		if (!diskNumber || diskNumber->DeviceType != volumeNumber->DeviceType || diskNumber->DeviceNumber != volumeNumber->DeviceNumber)
			continue;

		wchar_t instanceId[MAX_DEVICE_ID_LEN];
		ULONG size = sizeof(instanceId);
		DEVPROPTYPE type = 0;
		REQUIRE(::CM_Get_Device_Interface_PropertyW(disk, &DEVPKEY_Device_InstanceId, &type, reinterpret_cast<PBYTE>(instanceId), &size, 0) == CR_SUCCESS);
		DEVINST device = 0;
		REQUIRE(::CM_Locate_DevNodeW(&device, instanceId, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS);

		for (;;)
		{
			ULONG status = 0, problem = 0;
			REQUIRE(::CM_Get_DevNode_Status(&status, &problem, device, 0) == CR_SUCCESS);
			if ((status & DN_REMOVABLE) != 0)
				return device;

			DEVINST parent = 0;
			if (::CM_Get_Parent(&parent, device, 0) != CR_SUCCESS)
				FAIL("Neither the disk nor any of its ancestors is removable");
			device = parent;
		}
	}

	FAIL("No disk has the volume's device number");
	return 0;
}

[[nodiscard]] std::string volumeEventName(const CM_NOTIFY_ACTION action, const PCM_NOTIFY_EVENT_DATA eventData)
{
	switch (action)
	{
	case CM_NOTIFY_ACTION_DEVICEQUERYREMOVE:
		return "QUERYREMOVE";
	case CM_NOTIFY_ACTION_DEVICEQUERYREMOVEFAILED:
		return "QUERYREMOVEFAILED";
	case CM_NOTIFY_ACTION_DEVICEREMOVEPENDING:
		return "REMOVEPENDING";
	case CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE:
		return "REMOVECOMPLETE";
	case CM_NOTIFY_ACTION_DEVICECUSTOMEVENT:
		if (eventData == nullptr)
			return "custom event with no data";
		break;
	default:
		return "action " + std::to_string(action);
	}

	static constexpr std::pair<const GUID*, const char*> events[]{
		{ &GUID_IO_VOLUME_LOCK, "LOCK" },
		{ &GUID_IO_VOLUME_LOCK_FAILED, "LOCK_FAILED" },
		{ &GUID_IO_VOLUME_UNLOCK, "UNLOCK" },
		{ &GUID_IO_VOLUME_DISMOUNT, "DISMOUNT" },
		{ &GUID_IO_VOLUME_DISMOUNT_FAILED, "DISMOUNT_FAILED" },
		{ &GUID_IO_VOLUME_MOUNT, "MOUNT" },
		{ &GUID_IO_VOLUME_PHYSICAL_CONFIGURATION_CHANGE, "PHYSICAL_CONFIGURATION_CHANGE" },
		{ &GUID_IO_VOLUME_CHANGE, "VOLUME_CHANGE" },
		{ &GUID_IO_VOLUME_NAME_CHANGE, "NAME_CHANGE" },
		{ &GUID_IO_VOLUME_FORCE_CLOSED, "FORCE_CLOSED" },
		{ &GUID_IO_MEDIA_ARRIVAL, "MEDIA_ARRIVAL" },
		{ &GUID_IO_MEDIA_REMOVAL, "MEDIA_REMOVAL" },
	};
	const GUID& event = eventData->u.DeviceHandle.EventGuid;
	for (const auto& [guid, name] : events)
	{
		if (::IsEqualGUID(event, *guid))
			return name;
	}

	std::ostringstream unknown;
	unknown << "custom event " << std::hex << event.Data1;
	return unknown.str();
}

// Every volume notification of a directory's volume, registered as volume_eject_guard registers: with no handle left open
class volume_event_log {
public:
	volume_event_log(const std::wstring& directory, const steady_clock::time_point started) : _started{ started }
	{
		const unique_handle handle{ ::CreateFileW(directory.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr) };
		REQUIRE(handle.get() != INVALID_HANDLE_VALUE);

		CM_NOTIFY_FILTER filter{};
		filter.cbSize = sizeof(filter);
		filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE;
		filter.u.DeviceHandle.hTarget = handle.get();
		REQUIRE(::CM_Register_Notification(&filter, this, onVolumeEvent, &_notification) == CR_SUCCESS);
	}

	~volume_event_log() { ::CM_Unregister_Notification(_notification); }

	volume_event_log(const volume_event_log&) = delete;
	volume_event_log& operator=(const volume_event_log&) = delete;

	void print() const
	{
		const std::lock_guard lock{ _mutex };
		for (const auto& [ms, name] : _events)
			std::cerr << std::setw(9) << ms << " ms  volume " << name << '\n';
	}

private:
	static DWORD CALLBACK onVolumeEvent(HCMNOTIFICATION, PVOID context, CM_NOTIFY_ACTION action, PCM_NOTIFY_EVENT_DATA eventData, DWORD) noexcept
	{
		auto& log = *static_cast<volume_event_log*>(context);
		const double ms = msSince(log._started);
		const std::lock_guard lock{ log._mutex };
		log._events.emplace_back(ms, volumeEventName(action, eventData));
		return ERROR_SUCCESS;
	}

	const steady_clock::time_point _started;
	mutable std::mutex _mutex;
	std::vector<std::pair<double, std::string>> _events;
	HCMNOTIFICATION _notification = nullptr;
};

struct timed_event {
	double ms;
	double readMs; // How long the read_events() call that returned the event took: the app makes the call on its UI thread
	watch_event event;
};

// Reads the events as soon as they are signalled: no delay between a volume's unlock and the watch's resume
void collectEvents(directory_watcher& watcher, const steady_clock::time_point started, std::vector<timed_event>& events,
	const std::function<bool(const timed_event&)>& isLast, const std::chrono::milliseconds timeout)
{
	const auto deadline = steady_clock::now() + timeout;
	while (steady_clock::now() < deadline)
	{
		const auto pending = watcher.wait_for_events(10ms);
		REQUIRE(pending);
		if (!*pending)
			continue;

		const double readStartedMs = msSince(started);
		auto batch = watcher.read_events();
		const double ms = msSince(started);
		REQUIRE(batch);
		bool last = false;
		for (watch_event& event : *batch)
		{
			const timed_event& added = events.emplace_back(timed_event{ ms, ms - readStartedMs, std::move(event) });
			last = isLast(added) || last;
		}
		if (last)
			return;
	}
}

[[nodiscard]] const watch_event* findEvent(const std::vector<timed_event>& events, const watch_event_kind kind)
{
	for (const timed_event& timed : events)
	{
		if (timed.event.kind == kind)
			return &timed.event;
	}
	return nullptr;
}

void printEvents(const std::vector<timed_event>& events)
{
	for (const auto& [ms, readMs, event] : events)
	{
		std::cerr << std::setw(9) << ms << " ms  watch kind " << static_cast<int>(event.kind) << " '" << narrow(event.path) << "'";
		if (event.kind == watch_event_kind::stopped)
			std::cerr << " reason " << static_cast<int>(event.reason) << " error " << event.error.native_code;
		std::cerr << ", read_events() took " << readMs << " ms\n";
	}
}

[[nodiscard]] directory_watcher watchRemovableDirectory(const std::wstring& directory)
{
	auto watcher = directory_watcher::watch(directory.c_str(), { .recursive = false });
	REQUIRE(watcher);
	return std::move(*watcher);
}

// The directory on the removable drive, watched as the app watches a panel's folder, and the time base of the printout
struct probe_setup {
	const std::wstring directory = removableDirectory();
	const std::wstring volumePath = volumeDevicePath(directory);
	const steady_clock::time_point started = steady_clock::now();
	volume_event_log log{ directory, started };
	directory_watcher watcher = watchRemovableDirectory(directory);
	volume_eject_guard guard = volume_eject_guard::watch(directory.c_str());

	void print(const std::vector<timed_event>& events) const
	{
		std::cerr << std::fixed << std::setprecision(1);
		log.print();
		printEvents(events);
	}
};

// Runs the eject on another thread while this one reads the watch's events as they come, until the watch stops or the timeout.
// The future's destructor waits for the eject, also when a failed check throws.
[[nodiscard]] std::vector<timed_event> ejectWhileCollecting(probe_setup& probe, const std::function<void()>& eject, const std::chrono::milliseconds timeout)
{
	std::vector<timed_event> events;
	const auto ejection = std::async(std::launch::async, eject);
	collectEvents(probe.watcher, probe.started, events, [](const timed_event& timed) { return timed.event.kind == watch_event_kind::stopped; }, timeout);
	return events;
}

// Opened with the default error mode: where Windows shows a "no disk" message for the empty drive, this open shows it
[[nodiscard]] DWORD directoryOpenError(const std::wstring& directory)
{
	const unique_handle root{ ::CreateFileW(directory.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
		OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr) };
	return root.get() == INVALID_HANDLE_VALUE ? ::GetLastError() : DWORD{ ERROR_SUCCESS };
}

[[nodiscard]] unique_handle openVolumeForLocking(const std::wstring& volumePath)
{
	unique_handle volume{ ::CreateFileW(volumePath.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr) };
	if (volume.get() == INVALID_HANDLE_VALUE)
	{
		const DWORD openError = ::GetLastError();
		FAIL("Opening the volume failed with error " << openError << ": run elevated");
	}
	return volume;
}

} // namespace

// A device eject sends the volume a removal query. Ejects the drive: replug it before the next run.
// After a veto, the System event log's event 225 (Kernel-PnP) names the program that held the device.
TEST_CASE("Windows probe: an eject request is not vetoed by the watch and ends it", "[.][removable_probe][eject_request]")
{
	probe_setup probe;
	const DEVINST device = ejectableDeviceOf(probe.volumePath);
	std::cerr << "Ejecting the drive: the results print once Windows completes or vetoes the eject" << std::endl;

	CONFIGRET ejectResult = CR_FAILURE;
	PNP_VETO_TYPE vetoType = PNP_VetoTypeUnknown;
	wchar_t vetoName[MAX_PATH]{};
	double ejectReturnedMs = 0;
	// The request blocks until the removal is done or vetoed. A veto name buffer keeps Windows from showing its own veto message.
	const auto events = ejectWhileCollecting(probe, [&] {
		ejectResult = ::CM_Request_Device_EjectW(device, &vetoType, vetoName, MAX_PATH, 0);
		ejectReturnedMs = msSince(probe.started);
	}, 30s);
	std::this_thread::sleep_for(2s); // For the notifications that follow the removal

	const DWORD rootOpenError = directoryOpenError(probe.directory);
	probe.print(events);
	std::cerr << std::setw(9) << ejectReturnedMs << " ms  eject request returned " << ejectResult << ", veto type " << vetoType << " '" << narrow(vetoName) << "'\n"
		<< "After the eject: opening the directory gives error " << rootOpenError << ", the eject guard " << (probe.guard.begin_access() ? "lets" : "refuses")
		<< " an access" << std::endl;

	CHECK(ejectResult == CR_SUCCESS);
	CHECK(vetoType == PNP_VetoTypeUnknown);
	const watch_event* const stop = findEvent(events, watch_event_kind::stopped);
	REQUIRE(stop);
	CHECK((stop->reason == stop_reason::root_lost || stop->reason == stop_reason::volume_released));
}

namespace {

enum class locking_thread { another, watching };

// Opening the volume for locking may need an elevated prompt. The lock fails while another program holds a handle on the volume, such as an Explorer window showing it.
void runVolumeLockProbe(const locking_thread lockingThread)
{
	probe_setup probe;
	const std::wstring probeFileName = L"thin_io-volume-lock-probe.tmp";
	const std::wstring probeFile = probe.directory + (probe.directory.ends_with(L'\\') ? L"" : L"\\") + probeFileName;

	unique_handle volume = openVolumeForLocking(probe.volumePath);
	DWORD lockError = ERROR_SUCCESS;
	bool unlocked = false;
	bool guardRefusedWhileLocked = false;
	double lockReturnedMs = 0;
	double volumeClosedMs = 0;
	const auto lockAndUnlock = [&] {
		DWORD bytes = 0;
		const bool locked = ::DeviceIoControl(volume.get(), FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes, nullptr);
		lockError = locked ? DWORD{ ERROR_SUCCESS } : ::GetLastError();
		lockReturnedMs = msSince(probe.started);
		if (locked)
		{
			guardRefusedWhileLocked = !probe.guard.begin_access().has_value();
			std::this_thread::sleep_for(200ms);
			unlocked = ::DeviceIoControl(volume.get(), FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes, nullptr);
		}
		volume.reset();
		volumeClosedMs = msSince(probe.started);
	};

	std::cerr << "Locking the volume" << std::endl;
	std::vector<timed_event> events;
	const auto isOverflowOrStop = [](const timed_event& timed) {
		return timed.event.kind == watch_event_kind::overflow || timed.event.kind == watch_event_kind::stopped;
	};
	if (lockingThread == locking_thread::watching)
	{
		lockAndUnlock();
		collectEvents(probe.watcher, probe.started, events, isOverflowOrStop, 5s);
	}
	else
	{
		// Stands in for another program's lock: this thread goes on reading the watch's events meanwhile.
		// The future's destructor waits for the lock thread, also when a failed check throws.
		const auto locking = std::async(std::launch::async, lockAndUnlock);
		collectEvents(probe.watcher, probe.started, events, isOverflowOrStop, 65s);
	}

	// The guard's unlock callback is not ordered with the watcher's
	bool guardLetsAccessAfterUnlock = false;
	for (const auto deadline = steady_clock::now() + 1s; !guardLetsAccessAfterUnlock && steady_clock::now() < deadline; std::this_thread::sleep_for(10ms))
		guardLetsAccessAfterUnlock = probe.guard.begin_access().has_value();
	const unique_handle created{ ::CreateFileW(probeFile.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr) };
	REQUIRE(created.get() != INVALID_HANDLE_VALUE);
	collectEvents(probe.watcher, probe.started, events,
		[&](const timed_event& timed) { return timed.event.kind == watch_event_kind::stopped || timed.event.path == probeFileName; }, 5s);

	probe.print(events);
	std::cerr << std::setw(9) << lockReturnedMs << " ms  lock returned, error " << lockError << '\n'
		<< std::setw(9) << volumeClosedMs << " ms  volume handle closed" << std::endl;

	REQUIRE(lockError == ERROR_SUCCESS);
	CHECK(unlocked);
	CHECK(guardRefusedWhileLocked);
	CHECK(guardLetsAccessAfterUnlock);
	CHECK(findEvent(events, watch_event_kind::overflow) != nullptr);
	CHECK(findEvent(events, watch_event_kind::stopped) == nullptr);
	const bool probeFileReported = std::ranges::any_of(events, [&](const timed_event& timed) { return timed.event.path == probeFileName; });
	CHECK(probeFileReported);
}

} // namespace

TEST_CASE("Windows probe: a volume lock and unlock without an eject resumes the watch and the eject guard", "[.][removable_probe][volume_lock]")
{
	runVolumeLockProbe(locking_thread::another);
}

// Measured on a USB card reader: the lock is refused after 60 s, where the same lock from another thread succeeds at once
TEST_CASE("Windows probe: a volume lock from the thread that made the watch", "[.][removable_probe][volume_lock_same_thread]")
{
	runVolumeLockProbe(locking_thread::watching);
}

// The lock probe with no watch and no eject guard: a lock that is slow or fails here too is held up by another program
TEST_CASE("Windows probe: a volume lock and unlock with nothing watching", "[.][removable_probe][volume_lock_control]")
{
	const std::wstring directory = removableDirectory();
	const std::wstring volumePath = volumeDevicePath(directory);
	const auto started = steady_clock::now();
	volume_event_log log{ directory, started };

	const unique_handle volume{ openVolumeForLocking(volumePath) };
	std::cerr << "Locking the volume" << std::endl;
	DWORD bytes = 0;
	const bool locked = ::DeviceIoControl(volume.get(), FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes, nullptr);
	const DWORD lockError = locked ? DWORD{ ERROR_SUCCESS } : ::GetLastError();
	const double lockReturnedMs = msSince(started);
	if (locked)
		CHECK(::DeviceIoControl(volume.get(), FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes, nullptr));
	const double unlockReturnedMs = msSince(started);
	std::this_thread::sleep_for(1s); // For the notifications that follow the unlock

	std::cerr << std::fixed << std::setprecision(1);
	log.print();
	std::cerr << std::setw(9) << lockReturnedMs << " ms  lock returned, error " << lockError << '\n'
		<< std::setw(9) << unlockReturnedMs << " ms  unlock returned" << std::endl;
	CHECK(lockError == ERROR_SUCCESS);
}

// The documented eject of removable media: lock, dismount, allow removal, eject, then unlock by closing the volume handle.
// A card reader and its empty volume stay. Opens and locks the volume as the lock probe does. Reinsert the media before the next run.
TEST_CASE("Windows probe: a media eject ends the watch", "[.][removable_probe][media_eject]")
{
	probe_setup probe;
	unique_handle volume = openVolumeForLocking(probe.volumePath);
	std::cerr << "Ejecting the media. If Windows shows a 'no disk' message, note when, then dismiss it" << std::endl;

	std::vector<std::pair<double, std::string>> steps; // Written by the eject thread, read once it ended
	bool locked = false;
	bool ejected = false;
	const auto record = [&](const char* const step, const bool succeeded) {
		const DWORD error = succeeded ? DWORD{ ERROR_SUCCESS } : ::GetLastError();
		steps.emplace_back(msSince(probe.started), std::string{ step } + ", error " + std::to_string(error));
		return succeeded;
	};
	const auto events = ejectWhileCollecting(probe, [&] {
		DWORD bytes = 0;
		PREVENT_MEDIA_REMOVAL allowRemoval{ FALSE };
		locked = record("locked", ::DeviceIoControl(volume.get(), FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes, nullptr));
		ejected = locked && record("dismounted", ::DeviceIoControl(volume.get(), FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &bytes, nullptr))
			&& record("removal allowed", ::DeviceIoControl(volume.get(), IOCTL_STORAGE_MEDIA_REMOVAL, &allowRemoval, sizeof(allowRemoval), nullptr, 0, &bytes, nullptr))
			&& record("media ejected", ::DeviceIoControl(volume.get(), IOCTL_STORAGE_EJECT_MEDIA, nullptr, 0, nullptr, 0, &bytes, nullptr));
		volume.reset();
		record("volume handle closed", true);
	}, 15s);
	std::this_thread::sleep_for(2s); // For the notifications that follow the eject

	const double openStartedMs = msSince(probe.started);
	const DWORD rootOpenError = directoryOpenError(probe.directory);
	const double openMs = msSince(probe.started) - openStartedMs;
	probe.print(events);
	for (const auto& [ms, step] : steps)
		std::cerr << std::setw(9) << ms << " ms  " << step << '\n';
	std::cerr << "After the eject: opening the directory gives error " << rootOpenError << " in " << openMs << " ms, the eject guard "
		<< (probe.guard.begin_access() ? "lets" : "refuses") << " an access" << std::endl;

	REQUIRE(locked);
	CHECK(ejected);
	const watch_event* const stop = findEvent(events, watch_event_kind::stopped);
	REQUIRE(stop);
	CHECK((stop->reason == stop_reason::root_lost || stop->reason == stop_reason::volume_released));
}
