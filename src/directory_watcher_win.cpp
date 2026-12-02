#include "directory_watcher.hpp"
#include "fs.hpp"
#include "handle_win.hpp"
#include "windows_path_win.hpp"

#include <Windows.h>
#include <cfgmgr32.h>
#include <initguid.h> // Before ioevent.h, so that its GUIDs are defined here
#include <ioevent.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#pragma comment(lib, "cfgmgr32.lib") // CM_Register_Notification

namespace thin_io {

namespace {

// Larger reads fail on network shares.
constexpr DWORD rootBufferSize = 64 * 1024;
// The parent's records are never read: any completion, an overflow included, is the signal.
constexpr DWORD parentBufferSize = 1024;

constexpr DWORD rootFilter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_SIZE
	| FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_CREATION | FILE_NOTIFY_CHANGE_ATTRIBUTES;

[[nodiscard]] bool isUnsupported(const DWORD error) noexcept
{
	return error == ERROR_INVALID_PARAMETER || error == ERROR_INVALID_FUNCTION || error == ERROR_NOT_SUPPORTED;
}

[[nodiscard]] DWORD waitMilliseconds(const std::chrono::milliseconds timeout) noexcept
{
	if (timeout.count() < 0)
		return INFINITE;
	return static_cast<DWORD>(std::min<std::chrono::milliseconds::rep>(timeout.count(), INFINITE - 1));
}

[[nodiscard]] HANDLE openDirectoryForWatching(const std::wstring& path) noexcept
{
	// FILE_READ_ATTRIBUTES: for GetFileInformationByHandle
	return ::CreateFileW(path.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
		OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
}

// A zero file index identifies nothing: the exFAT root reports one.
[[nodiscard]] std::optional<entry_identity> knownIdentity(const HANDLE handle) noexcept
{
	auto identity = identityForHandle(handle);
	if (identity && identity->entry == decltype(identity->entry){})
		return {};
	return identity;
}

// A prepared path that is not a root
[[nodiscard]] std::wstring parentPathOf(const std::wstring& path)
{
	std::wstring parent = path.substr(0, path.find_last_of(L'\\'));
	if (isRootPath(parent + L'\\'))
		parent += L'\\';
	return parent;
}

[[nodiscard]] filesystem_result<std::wstring> preparedAbsolutePath(const wchar_t* const nativePath)
{
	std::wstring absolute;
	{
		const windows_path_buffer prepared{ nativePath };
		if (!prepared) [[unlikely]]
			return std::unexpected{ filesystem_error{ .native_code = prepared.error_code() } };

		// Relative input stays unprefixed.
		if (std::wstring_view{ prepared.c_str(), prepared.length() }.starts_with(LR"(\\?\)"))
			absolute.assign(prepared.c_str(), prepared.length());
		else
		{
			const DWORD required = ::GetFullPathNameW(prepared.c_str(), 0, nullptr, nullptr);
			if (required == 0) [[unlikely]]
				return std::unexpected{ capture_last_filesystem_error() };

			absolute.resize(required);
			const DWORD written = ::GetFullPathNameW(prepared.c_str(), required, absolute.data(), nullptr);
			if (written == 0 || written >= required) [[unlikely]]
				return std::unexpected{ capture_last_filesystem_error() };
			absolute.resize(written);
		}
	}

	const windows_path_buffer prefixed{ absolute.c_str() };
	if (!prefixed) [[unlikely]]
		return std::unexpected{ filesystem_error{ .native_code = prefixed.error_code() } };

	std::wstring path{ prefixed.c_str(), prefixed.length() };
	if (!isRootPath(path) && path.ends_with(L'\\'))
		path.pop_back();
	return path;
}

[[nodiscard]] std::vector<native_string> normalizedRelativeDirectories(std::vector<native_string> directories)
{
	for (native_string& directory : directories)
	{
		std::replace(directory.begin(), directory.end(), L'/', L'\\');
		while (directory.ends_with(L'\\'))
			directory.pop_back();
	}
	return directories;
}

// NTFS and FAT names compare case-insensitively.
[[nodiscard]] bool hasPrefixIgnoringCase(const std::wstring_view path, const std::wstring_view prefix) noexcept
{
	return path.size() >= prefix.size()
		&& ::CompareStringOrdinal(path.data(), static_cast<int>(prefix.size()), prefix.data(), static_cast<int>(prefix.size()), TRUE) == CSTR_EQUAL;
}

[[nodiscard]] bool isUnder(const std::wstring_view path, const std::wstring_view directory) noexcept
{
	return !directory.empty() && path.size() > directory.size() && path[directory.size()] == L'\\' && hasPrefixIgnoringCase(path, directory);
}

[[nodiscard]] bool isSameDirectory(const std::wstring_view path, const std::wstring_view directory) noexcept
{
	return !directory.empty() && path.size() == directory.size() && hasPrefixIgnoringCase(path, directory);
}

[[nodiscard]] bool isSameOrUnder(const std::wstring_view path, const std::wstring_view directory) noexcept
{
	return isSameDirectory(path, directory) || isUnder(path, directory);
}

[[nodiscard]] native_string joinedRelativePath(const std::wstring_view directory, const std::wstring_view name)
{
	if (directory.empty())
		return native_string{ name };
	native_string path{ directory };
	path += L'\\';
	path += name;
	return path;
}

DWORD CALLBACK onVolumeEvent(HCMNOTIFICATION, PVOID context, CM_NOTIFY_ACTION action, PCM_NOTIFY_EVENT_DATA eventData, DWORD) noexcept;
DWORD CALLBACK onLinkVolumeEvent(HCMNOTIFICATION, PVOID context, CM_NOTIFY_ACTION action, PCM_NOTIFY_EVENT_DATA eventData, DWORD) noexcept;

} // namespace

// The callback registered with CM_Register_Notification runs on an OS thread; everything else runs on the caller's.
struct directory_watcher::impl {
	// One ReadDirectoryChanges(Ex)W on one directory handle
	struct read_slot {
		HANDLE directory = INVALID_HANDLE_VALUE;
		OVERLAPPED overlapped{};
		std::unique_ptr<uint64_t[]> buffer; // 8-byte alignment for FILE_NOTIFY_EXTENDED_INFORMATION
		DWORD bufferSize = 0;
		bool readPending = false;
		bool extendedInformation = false; // How the pending read was issued
		bool extendedInformationSupported = true; // Cleared for good when the directory's filesystem rejects it
		HCMNOTIFICATION volumeNotification = nullptr;

		[[nodiscard]] bool completed() const noexcept { return readPending && HasOverlappedIoCompleted(&overlapped); }
	};

	impl() = default;
	~impl();

	impl(const impl&) = delete;
	impl& operator=(const impl&) = delete;

	[[nodiscard]] filesystem_result<void> arm(watch_options options);
	// Requires the mutex, and releases it at times: see admitVolumeCallbacksAndMayWalkOn()
	[[nodiscard]] std::optional<watch_event> drain(std::vector<watch_event>* events, bool& any);
	// Requires the mutex. Sets the event if anything is pending: closing a slot and issuing a read both reset it.
	void signalIfPending() noexcept;

	// Where an eject of a watched volume stands
	enum class volume_state : uint8_t {
		open,          // No eject under way
		paused,        // An eject or a dismount started: the handles on the volume are closed until the volume stays or goes
		resumePending, // The volume stays: the next drain() opens the handles again
		released       // The eject completed: closed for good. Links only: the root's watch stops instead.
	};

	// A followed directory link: its target's subtree, read through its own handle and reported under the link's path
	struct link_watch {
		impl* watcher = nullptr; // For the volume callback
		native_string path; // Relative to the root
		entry_identity targetId;
		read_slot slot;
		volume_state targetVolume = volume_state::open;
	};

	[[nodiscard]] DWORD issueRead(read_slot& slot, DWORD filter, bool subtree, bool extendedInformation) noexcept;
	// A recursive read of every change, with the extended records where the filesystem supports them
	[[nodiscard]] DWORD issueTreeRead(read_slot& slot, bool subtree) noexcept;
	void processRootCompletion(std::vector<watch_event>* events, bool& any);
	void processParentCompletion(bool& any) noexcept;
	// False when the link's target is gone: the caller unfollows it
	[[nodiscard]] bool processLinkCompletion(link_watch& link, std::vector<watch_event>* events, bool& any);
	// False when the root's own rename goes unreported
	[[nodiscard]] bool watchRootParent();
	// Requires the mutex. Closes every handle until the eject of the root's volume fails or completes.
	void pauseForRootVolumeEject() noexcept;
	// Once the paused root's volume stays: watches as arm() does, and reports an overflow for the whole tree
	void resumeRoot(std::vector<watch_event>* events, bool& any);
	// Once the paused link's target volume stays. False when the target is gone: the caller unfollows the link.
	[[nodiscard]] bool resumeLink(link_watch& link, std::vector<watch_event>* events, bool& any);
	void appendRecords(const read_slot& slot, std::wstring_view prefix, std::vector<watch_event>& events) const;
	void appendUnlessExcluded(watch_event event, std::vector<watch_event>& events) const;
	[[nodiscard]] bool isExcluded(std::wstring_view relativePath) const noexcept;
	[[nodiscard]] native_string absolutePath(std::wstring_view relativePath) const;
	// Mirrors the directory scans' cycle rule: see watch_options::follow_directory_links
	[[nodiscard]] bool isFollowableDirectoryLink(const native_string& relativePath) const;
	// Whether watch_options::abort_walks is set. The walk that this ends leaves the coverage partial.
	[[nodiscard]] bool walksAborted() noexcept;
	// Requires the mutex, and releases it while volume callbacks wait for it.
	// False when a walk must touch nothing more: the watch has stopped, a watched volume is being ejected, or the walks are aborted.
	[[nodiscard]] bool admitVolumeCallbacksAndMayWalkOn();
	// Follows the links under relativeDirectory, which is watched already.
	// Requires the mutex, and releases it at times: see admitVolumeCallbacksAndMayWalkOn(). So do the functions below that follow links.
	void followLinksUnder(const native_string& relativeDirectory);
	void followLink(const native_string& relativePath);
	// relativePath and what is under it, or only what is under it. An empty path is the root.
	void unfollowLinks(std::wstring_view relativePath, bool includingItself) noexcept;
	// Follows the links that the events show appearing, and drops those leaving
	void updateFollowedLinks(const std::vector<watch_event>& events);
	// Drops the links under the excluded directories, and follows those under the directories that left the list
	void updateFollowedLinksForExclusions(const std::vector<native_string>& previouslyExcluded);
	// Requires the mutex, and releases it while registering
	void registerLinkVolumeNotification(link_watch& link) noexcept;
	[[nodiscard]] std::optional<stop_reason> rootLossReason() const noexcept;
	void failRoot(DWORD error) noexcept;
	void stopWatch(stop_reason reason, filesystem_error error) noexcept;
	void closeSlot(read_slot& slot) noexcept;
	void registerVolumeNotification(read_slot& slot, HANDLE directory) noexcept;
	// Never called under the mutex, or from the callback: unregistering waits for a running callback.
	void unregisterVolumeNotifications() noexcept;
	// Unregisters and destroys the links unfollowed under the mutex. Same restriction as unregisterVolumeNotifications().
	void destroyUnfollowedLinks() noexcept;

	// Shared with the volume callbacks. Held during every disk access after arm() registers them:
	// when a volume's callbacks have returned, the watcher holds nothing open on it.
	std::mutex mutex;
	std::atomic<int> volumeCallbacksWaiting = 0; // For the mutex
	std::wstring root; // Prepared and absolute; a trailing separator only on a root
	HANDLE waitEvent = nullptr; // Manual-reset; both slots' OVERLAPPED signal it
	watch_coverage coverage = watch_coverage::complete;
	bool recursive = true;
	bool followDirectoryLinks = false;
	std::vector<native_string> excludedDirectories;
	const std::atomic<bool>* abortWalks = nullptr;
	std::optional<entry_identity> rootId; // Of the directory rootSlot watches
	read_slot rootSlot;
	read_slot parentSlot; // Directory renames in the parent: the root's own handle never reports the root moving
	volume_state rootVolume = volume_state::open; // Never released: the watch stops instead
	// The root's handle never reports changes through a link. Stable addresses: the OVERLAPPED and the volume callback refer to them.
	std::vector<std::unique_ptr<link_watch>> linkWatches;
	std::vector<std::unique_ptr<link_watch>> unfollowedLinks; // Closed; their volume notification is still registered
	bool linkVolumeEjecting = false; // An eject of some link's target volume started or completed since the last drain()
	std::optional<watch_event> pendingStop;
	bool stopDelivered = false;
};

namespace {

enum class eject_step : uint8_t {
	none,
	started,     // The handles on the volume must close before the callback returns
	volumeStays, // Another program kept the volume, or a dismounted volume was mounted again
	completed
};

// Safely Remove of removable media locks the volume, sends no query-remove, and unlocks it once the media is ejected.
// A program that locks and unlocks the volume without an eject looks the same, and so does an eject blocked on another volume of the disk.
// A dismount alone has no completion event: the volume is mounted again on its next access.
[[nodiscard]] eject_step ejectStepOf(const CM_NOTIFY_ACTION action, const PCM_NOTIFY_EVENT_DATA eventData) noexcept
{
	switch (action)
	{
	case CM_NOTIFY_ACTION_DEVICEQUERYREMOVE:
		return eject_step::started;
	case CM_NOTIFY_ACTION_DEVICEQUERYREMOVEFAILED:
		return eject_step::volumeStays;
	case CM_NOTIFY_ACTION_DEVICEREMOVEPENDING:
	case CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE:
		return eject_step::completed;
	case CM_NOTIFY_ACTION_DEVICECUSTOMEVENT:
	{
		if (eventData == nullptr)
			return eject_step::none;

		const GUID& event = eventData->u.DeviceHandle.EventGuid;
		if (::IsEqualGUID(event, GUID_IO_VOLUME_LOCK) || ::IsEqualGUID(event, GUID_IO_VOLUME_DISMOUNT))
			return eject_step::started;
		if (::IsEqualGUID(event, GUID_IO_VOLUME_LOCK_FAILED) || ::IsEqualGUID(event, GUID_IO_VOLUME_DISMOUNT_FAILED) || ::IsEqualGUID(event, GUID_IO_VOLUME_MOUNT))
			return eject_step::volumeStays;
		if (::IsEqualGUID(event, GUID_IO_VOLUME_UNLOCK))
			return eject_step::completed;
		return eject_step::none;
	}
	default:
		return eject_step::none;
	}
}

// A volume callback's lock: a walk holding the mutex lets the callbacks counted here in
class volume_callback_lock {
public:
	explicit volume_callback_lock(directory_watcher::impl& watcher) noexcept : _watcher{ watcher }
	{
		++_watcher.volumeCallbacksWaiting;
		_watcher.mutex.lock();
		--_watcher.volumeCallbacksWaiting;
		_watcher.volumeCallbacksWaiting.notify_all();
	}

	~volume_callback_lock() { _watcher.mutex.unlock(); }

	volume_callback_lock(const volume_callback_lock&) = delete;
	volume_callback_lock& operator=(const volume_callback_lock&) = delete;

private:
	directory_watcher::impl& _watcher;
};

// Registered for the root and for its parent
DWORD CALLBACK onVolumeEvent(HCMNOTIFICATION, PVOID context, CM_NOTIFY_ACTION action, PCM_NOTIFY_EVENT_DATA eventData, DWORD) noexcept
{
	using enum directory_watcher::impl::volume_state;

	const eject_step step = ejectStepOf(action, eventData);
	if (step == eject_step::none)
		return ERROR_SUCCESS;

	auto& watcher = *static_cast<directory_watcher::impl*>(context);
	const volume_callback_lock lock{ watcher };
	switch (step)
	{
	case eject_step::started:
		watcher.pauseForRootVolumeEject();
		break;
	case eject_step::volumeStays:
		if (watcher.rootVolume == paused)
		{
			watcher.rootVolume = resumePending;
			::SetEvent(watcher.waitEvent);
		}
		break;
	default:
		watcher.stopWatch(stop_reason::volume_released, {});
		break;
	}

	return ERROR_SUCCESS; // Never vetoes the removal
}

// An eject of a followed link's target volume closes the links to that volume alone: the root's volume stays
DWORD CALLBACK onLinkVolumeEvent(HCMNOTIFICATION, PVOID context, CM_NOTIFY_ACTION action, PCM_NOTIFY_EVENT_DATA eventData, DWORD) noexcept
{
	using enum directory_watcher::impl::volume_state;

	const eject_step step = ejectStepOf(action, eventData);
	if (step == eject_step::none)
		return ERROR_SUCCESS;

	auto& link = *static_cast<directory_watcher::impl::link_watch*>(context);
	auto& watcher = *link.watcher;
	const volume_callback_lock lock{ watcher };
	// All of them here: a link whose registration has not completed may get no callback for this event
	for (const auto& followed : watcher.linkWatches)
	{
		if (followed->targetId.filesystem != link.targetId.filesystem || followed->targetVolume == released)
			continue;

		if (step == eject_step::volumeStays)
		{
			if (followed->targetVolume == paused)
				followed->targetVolume = resumePending;
			continue;
		}

		watcher.closeSlot(followed->slot);
		followed->targetVolume = step == eject_step::started ? paused : released;
	}
	if (step != eject_step::volumeStays)
		watcher.linkVolumeEjecting = true;
	watcher.signalIfPending();

	return ERROR_SUCCESS; // Never vetoes the removal
}

} // namespace

directory_watcher::impl::~impl()
{
	{
		std::lock_guard lock{ mutex };
		closeSlot(rootSlot);
		closeSlot(parentSlot);
		unfollowLinks({}, true);
	}

	unregisterVolumeNotifications();
	destroyUnfollowedLinks();
	if (waitEvent != nullptr)
		::CloseHandle(waitEvent);
}

filesystem_result<void> directory_watcher::impl::arm(watch_options options)
{
	recursive = options.recursive;
	followDirectoryLinks = options.recursive && options.follow_directory_links;
	excludedDirectories = normalizedRelativeDirectories(std::move(options.excluded_directories));
	abortWalks = options.abort_walks;

	waitEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (waitEvent == nullptr) [[unlikely]]
		return std::unexpected{ capture_last_filesystem_error() };

	for (read_slot* slot : { &rootSlot, &parentSlot })
		slot->overlapped.hEvent = waitEvent;
	rootSlot.bufferSize = rootBufferSize;
	parentSlot.bufferSize = parentBufferSize;
	rootSlot.buffer = std::make_unique<uint64_t[]>(rootBufferSize / sizeof(uint64_t));
	parentSlot.buffer = std::make_unique<uint64_t[]>(parentBufferSize / sizeof(uint64_t));

	// The parent is watched first, so a replacement of the root after its handle opens still signals.
	const bool rootTracked = watchRootParent();

	rootSlot.directory = openDirectoryForWatching(root);
	if (rootSlot.directory == INVALID_HANDLE_VALUE) [[unlikely]]
		return std::unexpected{ capture_last_filesystem_error() };

	BY_HANDLE_FILE_INFORMATION information;
	if (::GetFileInformationByHandle(rootSlot.directory, &information) == 0) [[unlikely]]
		return std::unexpected{ capture_last_filesystem_error() };
	if ((information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) [[unlikely]]
		return std::unexpected{ filesystem_error{ .native_code = ERROR_DIRECTORY } };

	// From the handle itself, so the identity is exactly that of the watched directory.
	rootId = knownIdentity(rootSlot.directory);
	if (const DWORD error = issueTreeRead(rootSlot, recursive); error != ERROR_SUCCESS) [[unlikely]]
		return std::unexpected{ filesystem_error{ .native_code = error } };

	// A network share's notifications come from its server and include every client's changes.
	coverage = rootTracked ? watch_coverage::complete : watch_coverage::partial;

	// The callback may run as soon as one registration exists, and close both handles: both are read first.
	// Registering a handle it already closed fails, or reaches a watch already paused or stopped.
	const HANDLE rootDirectory = rootSlot.directory;
	const HANDLE parentDirectory = parentSlot.directory;
	registerVolumeNotification(rootSlot, rootDirectory);
	registerVolumeNotification(parentSlot, parentDirectory);

	std::lock_guard lock{ mutex };
	// After the root's read is issued, so a link made during the walk is reported, or found by it
	if (followDirectoryLinks)
		followLinksUnder({});
	signalIfPending();
	return {};
}

bool directory_watcher::impl::watchRootParent()
{
	// A root without a parent directory cannot move
	if (isRootPath(root))
		return true;

	parentSlot.directory = openDirectoryForWatching(parentPathOf(root));
	if (parentSlot.directory == INVALID_HANDLE_VALUE)
		return false;
	if (issueRead(parentSlot, FILE_NOTIFY_CHANGE_DIR_NAME, false, false) == ERROR_SUCCESS)
		return true;

	closeSlot(parentSlot);
	return false;
}

DWORD directory_watcher::impl::issueRead(read_slot& slot, const DWORD filter, const bool subtree, const bool extendedInformation) noexcept
{
	DWORD bytesReturned = 0; // Undefined for an overlapped read, but not documented as optional
	const BOOL issued = extendedInformation
		? ::ReadDirectoryChangesExW(slot.directory, slot.buffer.get(), slot.bufferSize, subtree, filter, &bytesReturned, &slot.overlapped,
			nullptr, ReadDirectoryNotifyExtendedInformation)
		: ::ReadDirectoryChangesW(slot.directory, slot.buffer.get(), slot.bufferSize, subtree, filter, &bytesReturned, &slot.overlapped, nullptr);
	if (issued == 0)
		return ::GetLastError();

	slot.readPending = true;
	slot.extendedInformation = extendedInformation;
	return ERROR_SUCCESS;
}

DWORD directory_watcher::impl::issueTreeRead(read_slot& slot, const bool subtree) noexcept
{
	if (slot.extendedInformationSupported)
	{
		const DWORD error = issueRead(slot, rootFilter, subtree, true);
		if (!isUnsupported(error))
			return error;
		slot.extendedInformationSupported = false;
	}

	return issueRead(slot, rootFilter, subtree, false);
}

std::optional<watch_event> directory_watcher::impl::drain(std::vector<watch_event>* const events, bool& any)
{
	linkVolumeEjecting = false;
	if (!stopDelivered && !pendingStop)
	{
		// Following links needs the events even when the caller discards them
		std::vector<watch_event> received;
		std::vector<watch_event>* const target = events != nullptr || followDirectoryLinks ? &received : nullptr;
		if (rootVolume == volume_state::resumePending)
			resumeRoot(target, any);
		if (!pendingStop && rootSlot.completed())
			processRootCompletion(target, any);
		if (!pendingStop && parentSlot.completed())
			processParentCompletion(any);

		// A target lost with its volume reports nothing: a listing through the link would touch the volume during an eject
		std::vector<native_string> lostTargets;
		for (const auto& link : linkWatches)
		{
			if (pendingStop)
				break;
			if (link->targetVolume == volume_state::released
				|| (link->targetVolume == volume_state::resumePending && !resumeLink(*link, target, any))
				|| (link->slot.completed() && !processLinkCompletion(*link, target, any)))
				lostTargets.push_back(link->path);
		}

		if (!pendingStop)
		{
			for (const native_string& path : lostTargets)
				unfollowLinks(path, true);
			if (!lostTargets.empty())
				coverage = watch_coverage::partial; // Nothing follows the links again if their targets come back
			if (followDirectoryLinks)
				updateFollowedLinks(received);
		}

		// Paused during a walk: a refresh now would touch the volume. The resume reports an overflow, or the completed eject stops the watch.
		if (rootVolume != volume_state::open)
		{
			received.clear();
			any = false;
		}
		if (events != nullptr)
			std::ranges::move(received, std::back_inserter(*events));
	}

	// Reset before the re-check: a read completing after it signals again.
	::ResetEvent(waitEvent);
	if (pendingStop)
	{
		any = true;
		stopDelivered = true;
		return std::exchange(pendingStop, std::nullopt);
	}

	signalIfPending();
	return {};
}

void directory_watcher::impl::signalIfPending() noexcept
{
	if (pendingStop || linkVolumeEjecting || rootVolume == volume_state::resumePending || rootSlot.completed() || parentSlot.completed()
		|| std::ranges::any_of(linkWatches, [](const auto& link) { return link->targetVolume == volume_state::resumePending || link->slot.completed(); }))
		::SetEvent(waitEvent);
}

void directory_watcher::impl::processRootCompletion(std::vector<watch_event>* const events, bool& any)
{
	DWORD bytes = 0;
	const bool succeeded = ::GetOverlappedResult(rootSlot.directory, &rootSlot.overlapped, &bytes, FALSE) != 0;
	const DWORD error = succeeded ? ERROR_SUCCESS : ::GetLastError();
	rootSlot.readPending = false;

	if (succeeded || error == ERROR_NOTIFY_ENUM_DIR)
	{
		any = true;
		// A completion with no bytes is an overflow too.
		if (events != nullptr && (!succeeded || bytes == 0))
			events->push_back(watch_event{ .kind = watch_event_kind::overflow });
		else if (events != nullptr)
			appendRecords(rootSlot, {}, *events);
	}
	else if (rootSlot.extendedInformation && isUnsupported(error))
		rootSlot.extendedInformationSupported = false;
	// ERROR_OPERATION_ABORTED: the thread that issued the read exited. A release never gets here: closeSlot() waits out its own cancel.
	// The handle keeps the changes between reads, so re-issuing loses nothing.
	else if (error != ERROR_OPERATION_ABORTED)
	{
		failRoot(error);
		return;
	}

	if (const DWORD issueError = issueTreeRead(rootSlot, recursive); issueError != ERROR_SUCCESS)
		failRoot(issueError);
}

bool directory_watcher::impl::processLinkCompletion(link_watch& link, std::vector<watch_event>* const events, bool& any)
{
	DWORD bytes = 0;
	const bool succeeded = ::GetOverlappedResult(link.slot.directory, &link.slot.overlapped, &bytes, FALSE) != 0;
	const DWORD error = succeeded ? ERROR_SUCCESS : ::GetLastError();
	link.slot.readPending = false;

	// The same as the root's, except that a failure means the target is gone or unreadable: the link alone is lost
	bool targetLost = false;
	if (succeeded || error == ERROR_NOTIFY_ENUM_DIR)
	{
		any = true;
		if (events != nullptr && (!succeeded || bytes == 0))
			events->push_back(watch_event{ .kind = watch_event_kind::overflow, .path = link.path });
		else if (events != nullptr)
			appendRecords(link.slot, link.path, *events);
	}
	else if (link.slot.extendedInformation && isUnsupported(error))
		link.slot.extendedInformationSupported = false;
	else if (error != ERROR_OPERATION_ABORTED)
		targetLost = true;

	if (!targetLost && issueTreeRead(link.slot, true) == ERROR_SUCCESS)
		return true;

	any = true;
	if (events != nullptr)
		events->push_back(watch_event{ .kind = watch_event_kind::overflow, .path = link.path });
	return false;
}

void directory_watcher::impl::processParentCompletion(bool& any) noexcept
{
	DWORD bytes = 0;
	::GetOverlappedResult(parentSlot.directory, &parentSlot.overlapped, &bytes, FALSE);
	parentSlot.readPending = false;

	// Re-armed before the identity check, so a replacement after the check signals again.
	const DWORD issueError = issueRead(parentSlot, FILE_NOTIFY_CHANGE_DIR_NAME, false, false);
	if (const auto reason = rootLossReason())
	{
		any = true;
		stopWatch(*reason, {});
	}
	else if (issueError != ERROR_SUCCESS)
	{
		any = true;
		stopWatch(stop_reason::failed, filesystem_error{ .native_code = issueError });
	}
}

void directory_watcher::impl::appendRecords(const read_slot& slot, const std::wstring_view prefix, std::vector<watch_event>& events) const
{
	const auto* const records = reinterpret_cast<const std::byte*>(slot.buffer.get());
	std::optional<watch_event> renameSource; // An old name waiting for its new name

	const auto flushRenameSource = [&] {
		if (renameSource)
			appendUnlessExcluded(watch_event{ .kind = watch_event_kind::removed, .entry = renameSource->entry, .path = std::move(renameSource->old_path) }, events);
		renameSource.reset();
	};

	for (DWORD offset = 0;;)
	{
		DWORD nextOffset = 0;
		DWORD action = 0;
		std::wstring_view name;
		entry_kind kind = entry_kind::unknown;
		if (slot.extendedInformation)
		{
			const auto& record = *reinterpret_cast<const FILE_NOTIFY_EXTENDED_INFORMATION*>(records + offset);
			nextOffset = record.NextEntryOffset;
			action = record.Action;
			name = { record.FileName, record.FileNameLength / sizeof(WCHAR) };
			kind = (record.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ? entry_kind::directory : entry_kind::regular_file;
		}
		else
		{
			const auto& record = *reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(records + offset);
			nextOffset = record.NextEntryOffset;
			action = record.Action;
			name = { record.FileName, record.FileNameLength / sizeof(WCHAR) };
		}

		if (action != FILE_ACTION_RENAMED_NEW_NAME)
			flushRenameSource();

		switch (action)
		{
		case FILE_ACTION_ADDED:
			appendUnlessExcluded(watch_event{ .kind = watch_event_kind::created, .entry = kind, .path = joinedRelativePath(prefix, name) }, events);
			break;
		case FILE_ACTION_REMOVED:
			appendUnlessExcluded(watch_event{ .kind = watch_event_kind::removed, .entry = kind, .path = joinedRelativePath(prefix, name) }, events);
			break;
		case FILE_ACTION_MODIFIED:
			appendUnlessExcluded(watch_event{ .kind = watch_event_kind::modified, .entry = kind, .path = joinedRelativePath(prefix, name) }, events);
			break;
		case FILE_ACTION_RENAMED_OLD_NAME:
			renameSource = watch_event{ .kind = watch_event_kind::renamed, .entry = kind, .old_path = joinedRelativePath(prefix, name) };
			break;
		case FILE_ACTION_RENAMED_NEW_NAME:
			if (renameSource)
			{
				renameSource->entry = kind;
				renameSource->path = joinedRelativePath(prefix, name);
				appendUnlessExcluded(std::move(*renameSource), events);
				renameSource.reset();
			}
			else
				appendUnlessExcluded(watch_event{ .kind = watch_event_kind::created, .entry = kind, .path = joinedRelativePath(prefix, name) }, events);
			break;
		default:
			break;
		}

		if (nextOffset == 0)
			break;
		offset += nextOffset;
	}

	flushRenameSource();
}

// A rename across an excluded directory's boundary is a creation or a removal.
// An excluded directory's own modification is dropped: Windows reports one for each entry deleted inside it.
void directory_watcher::impl::appendUnlessExcluded(watch_event event, std::vector<watch_event>& events) const
{
	const auto excluded = [this](const std::wstring_view path) {
		return std::ranges::any_of(excludedDirectories, [path](const native_string& directory) { return isUnder(path, directory); });
	};

	if (event.kind == watch_event_kind::modified && std::ranges::any_of(excludedDirectories,
		[&event](const native_string& directory) { return isSameDirectory(event.path, directory); }))
		return;

	const bool pathExcluded = excluded(event.path);
	if (event.kind == watch_event_kind::renamed)
	{
		const bool oldPathExcluded = excluded(event.old_path);
		if (pathExcluded && oldPathExcluded)
			return;
		if (oldPathExcluded)
		{
			event.kind = watch_event_kind::created;
			event.old_path.clear();
		}
		else if (pathExcluded)
		{
			event.kind = watch_event_kind::removed;
			event.path = std::move(event.old_path);
			event.old_path.clear();
		}
	}
	else if (pathExcluded)
		return;

	events.push_back(std::move(event));
}

// Empty while the root path still resolves to the watched directory. An unknown identity never matches.
std::optional<stop_reason> directory_watcher::impl::rootLossReason() const noexcept
{
	const HANDLE nativeHandle = ::CreateFileW(root.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (nativeHandle == INVALID_HANDLE_VALUE)
		return stop_reason::root_lost;
	file_handle handle{ nativeHandle };

	const auto currentId = knownIdentity(nativeHandle);
	if (!rootId || !currentId || *currentId != *rootId)
		return stop_reason::root_replaced;
	return {};
}

// A deleted root fails its read too, so the failure is reported as the loss when it is one.
void directory_watcher::impl::failRoot(const DWORD error) noexcept
{
	const auto reason = rootLossReason();
	stopWatch(reason.value_or(stop_reason::failed), reason ? filesystem_error{} : filesystem_error{ .native_code = error });
}

// Requires the mutex
void directory_watcher::impl::stopWatch(const stop_reason reason, const filesystem_error error) noexcept
{
	if (pendingStop || stopDelivered)
		return;

	closeSlot(rootSlot);
	closeSlot(parentSlot);
	unfollowLinks({}, true);
	pendingStop = watch_event{ .kind = watch_event_kind::stopped, .reason = reason, .error = error };
	::SetEvent(waitEvent);
}

void directory_watcher::impl::pauseForRootVolumeEject() noexcept
{
	if (pendingStop || stopDelivered)
		return;

	closeSlot(rootSlot);
	closeSlot(parentSlot);
	unfollowLinks({}, true); // The resume follows them again
	rootVolume = volume_state::paused;
	signalIfPending();
}

// The volume notifications that arm() registered stay registered while the handles are closed
void directory_watcher::impl::resumeRoot(std::vector<watch_event>* const events, bool& any)
{
	rootVolume = volume_state::open;
	any = true;

	if (!watchRootParent())
		coverage = watch_coverage::partial;

	rootSlot.directory = openDirectoryForWatching(root);
	if (rootSlot.directory == INVALID_HANDLE_VALUE)
	{
		failRoot(::GetLastError());
		return;
	}
	// The same rule as rootLossReason()
	if (const auto currentId = knownIdentity(rootSlot.directory); !rootId || !currentId || *currentId != *rootId)
	{
		stopWatch(stop_reason::root_replaced, {});
		return;
	}
	if (const DWORD error = issueTreeRead(rootSlot, recursive); error != ERROR_SUCCESS)
	{
		failRoot(error);
		return;
	}

	// Changes made while the handles were closed went unreported
	if (events != nullptr)
		events->push_back(watch_event{ .kind = watch_event_kind::overflow });
}

bool directory_watcher::impl::resumeLink(link_watch& link, std::vector<watch_event>* const events, bool& any)
{
	link.targetVolume = volume_state::open;
	any = true;
	// Changes made while the handle was closed went unreported
	if (events != nullptr)
		events->push_back(watch_event{ .kind = watch_event_kind::overflow, .path = link.path });

	// Opened through the link, as followLink() does
	link.slot.directory = openDirectoryForWatching(absolutePath(link.path));
	return link.slot.directory != INVALID_HANDLE_VALUE && knownIdentity(link.slot.directory) == link.targetId
		&& issueTreeRead(link.slot, true) == ERROR_SUCCESS;
}

bool directory_watcher::impl::isExcluded(const std::wstring_view relativePath) const noexcept
{
	return std::ranges::any_of(excludedDirectories, [relativePath](const native_string& directory) { return isSameOrUnder(relativePath, directory); });
}

native_string directory_watcher::impl::absolutePath(const std::wstring_view relativePath) const
{
	if (relativePath.empty())
		return root;
	return root.ends_with(L'\\') ? root + native_string{ relativePath } : root + L'\\' + native_string{ relativePath };
}

bool directory_watcher::impl::isFollowableDirectoryLink(const native_string& relativePath) const
{
	const native_string linkPath = absolutePath(relativePath);
	const auto link = get_entry_status(linkPath.c_str(), link_behavior::do_not_follow);
	if (!link || !link->attributes.is_link)
		return false;

	const auto target = get_entry_metadata(linkPath.c_str(), link_behavior::follow);
	if (!target || target->attributes.kind != entry_kind::directory || !target->identity)
		return false;

	// From the link's parent up to the root
	for (std::wstring_view directory = relativePath; !directory.empty();)
	{
		const size_t separator = directory.find_last_of(L'\\');
		directory = separator == std::wstring_view::npos ? std::wstring_view{} : directory.substr(0, separator);
		const auto onPath = get_entry_metadata(absolutePath(directory).c_str(), link_behavior::follow);
		if (onPath && onPath->identity == target->identity)
			return false;
	}

	return true;
}

bool directory_watcher::impl::walksAborted() noexcept
{
	if (abortWalks == nullptr || !*abortWalks)
		return false;

	coverage = watch_coverage::partial;
	return true;
}

bool directory_watcher::impl::admitVolumeCallbacksAndMayWalkOn()
{
	if (volumeCallbacksWaiting != 0)
	{
		mutex.unlock();
		while (const int waiting = volumeCallbacksWaiting)
			volumeCallbacksWaiting.wait(waiting);
		mutex.lock();
	}

	// A paused watch stops, or its resume walks the whole tree again
	if (pendingStop || rootVolume != volume_state::open)
		return false;
	// A path not walked yet may lead to that volume too: the whole walk ends
	if (linkVolumeEjecting)
	{
		coverage = watch_coverage::partial;
		return false;
	}
	return !walksAborted();
}

void directory_watcher::impl::followLinksUnder(const native_string& relativeDirectory)
{
	if (!admitVolumeCallbacksAndMayWalkOn())
		return;

	const auto entries = list_directory(absolutePath(relativeDirectory).c_str(), listing_detail::basic);
	if (!entries)
		return;

	for (const directory_entry& entry : *entries)
	{
		// A Windows directory link reports its own directory bit
		if (entry.attributes.kind != entry_kind::directory)
			continue;

		const native_string path = joinedRelativePath(relativeDirectory, entry.name);
		if (isExcluded(path))
			continue;

		if (!entry.attributes.is_link)
			followLinksUnder(path);
		else if (admitVolumeCallbacksAndMayWalkOn() && isFollowableDirectoryLink(path))
			followLink(path);
	}
}

void directory_watcher::impl::followLink(const native_string& relativePath)
{
	if (isExcluded(relativePath))
		return;

	// Events and walks can both reach one link: one already followed to the same target keeps its handle and what it holds.
	// A link replaced in place has another target.
	const auto target = get_entry_metadata(absolutePath(relativePath).c_str(), link_behavior::follow);
	if (target && target->identity && std::ranges::any_of(linkWatches, [&](const auto& link) {
		return isSameDirectory(link->path, relativePath) && link->targetId == target->identity;
	}))
		return;
	unfollowLinks(relativePath, true);

	auto link = std::make_unique<link_watch>();
	link->watcher = this;
	link->path = relativePath;
	link->slot.overlapped.hEvent = waitEvent;
	link->slot.bufferSize = rootBufferSize;
	link->slot.buffer = std::make_unique<uint64_t[]>(rootBufferSize / sizeof(uint64_t));
	// Opened through the link: the handle is the target directory's
	link->slot.directory = openDirectoryForWatching(absolutePath(relativePath));
	const auto targetId = link->slot.directory != INVALID_HANDLE_VALUE ? knownIdentity(link->slot.directory) : std::nullopt;
	if (!targetId || issueTreeRead(link->slot, true) != ERROR_SUCCESS)
	{
		closeSlot(link->slot);
		coverage = watch_coverage::partial;
		return;
	}
	link->targetId = *targetId;

	link_watch& followed = *linkWatches.emplace_back(std::move(link));
	registerLinkVolumeNotification(followed);
	// Closed while registering: its registration may have failed, and a resume would hold a handle that no eject notification closes
	if (followed.targetVolume != volume_state::open)
		followed.targetVolume = volume_state::released;
	followLinksUnder(relativePath);
}

void directory_watcher::impl::unfollowLinks(const std::wstring_view relativePath, const bool includingItself) noexcept
{
	const auto unfollowed = std::partition(linkWatches.begin(), linkWatches.end(), [&](const auto& link) {
		return !relativePath.empty() && !isUnder(link->path, relativePath) && !(includingItself && isSameDirectory(link->path, relativePath));
	});

	for (auto link = unfollowed; link != linkWatches.end(); ++link)
	{
		closeSlot((*link)->slot);
		unfollowedLinks.push_back(std::move(*link));
	}
	linkWatches.erase(unfollowed, linkWatches.end());
}

void directory_watcher::impl::updateFollowedLinks(const std::vector<watch_event>& events)
{
	// A directory that appears may be a link, or hold some
	const auto appeared = [this](const native_string& path) {
		if (!admitVolumeCallbacksAndMayWalkOn())
			return;

		if (isFollowableDirectoryLink(path))
		{
			followLink(path);
			return;
		}

		unfollowLinks(path, true); // What appeared may have replaced a followed link
		if (const auto status = get_entry_status(absolutePath(path).c_str(), link_behavior::do_not_follow); status && status->attributes.kind == entry_kind::directory && !status->attributes.is_link)
			followLinksUnder(path);
	};

	for (const watch_event& event : events)
	{
		switch (event.kind)
		{
		case watch_event_kind::created:
			if (event.entry != entry_kind::regular_file)
				appeared(event.path);
			break;
		case watch_event_kind::removed:
			unfollowLinks(event.path, true);
			break;
		case watch_event_kind::renamed:
			unfollowLinks(event.old_path, true);
			if (event.entry != entry_kind::regular_file)
				appeared(event.path);
			break;
		case watch_event_kind::overflow: // Links may have come and gone unreported; a lost link's target is not walked
			unfollowLinks(event.path, false);
			if (event.path.empty() || std::ranges::any_of(linkWatches, [&event](const auto& link) { return isSameDirectory(link->path, event.path); }))
				followLinksUnder(event.path);
			break;
		default:
			break;
		}
	}
}

void directory_watcher::impl::updateFollowedLinksForExclusions(const std::vector<native_string>& previouslyExcluded)
{
	for (const native_string& directory : excludedDirectories)
		unfollowLinks(directory, true);

	for (const native_string& directory : previouslyExcluded)
	{
		if (directory.empty() || isExcluded(directory) || !admitVolumeCallbacksAndMayWalkOn())
			continue;
		if (isFollowableDirectoryLink(directory))
			followLink(directory);
		else
			followLinksUnder(directory);
	}
}

// Fails, as registerVolumeNotification() does, for a target with no removable device behind it
void directory_watcher::impl::registerLinkVolumeNotification(link_watch& link) noexcept
{
	CM_NOTIFY_FILTER filter{};
	filter.cbSize = sizeof(filter);
	filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE;
	filter.u.DeviceHandle.hTarget = link.slot.directory;

	// Meanwhile a callback may close the handle, and the root's callback may unfollow the link: only destroyUnfollowedLinks() destroys it.
	// A handle closed by then fails to register, or reaches a link that followLink() then releases.
	mutex.unlock();
	if (::CM_Register_Notification(&filter, &link, onLinkVolumeEvent, &link.slot.volumeNotification) != CR_SUCCESS)
		link.slot.volumeNotification = nullptr;
	mutex.lock();
}

void directory_watcher::impl::destroyUnfollowedLinks() noexcept
{
	std::vector<std::unique_ptr<link_watch>> unfollowed;
	{
		std::lock_guard lock{ mutex };
		unfollowed = std::move(unfollowedLinks);
		unfollowedLinks.clear();
	}

	for (const auto& link : unfollowed)
	{
		if (link->slot.volumeNotification != nullptr)
			::CM_Unregister_Notification(link->slot.volumeNotification);
	}
}

// Requires the mutex
void directory_watcher::impl::closeSlot(read_slot& slot) noexcept
{
	if (slot.directory == INVALID_HANDLE_VALUE)
		return;

	if (slot.readPending)
	{
		// The kernel writes into the buffer and the OVERLAPPED until the read completes, even after a cancel.
		// The slots share the event, so it is reset and the completion re-checked before each wait.
		::CancelIoEx(slot.directory, &slot.overlapped);
		for (;;)
		{
			::ResetEvent(waitEvent);
			if (HasOverlappedIoCompleted(&slot.overlapped))
				break;
			::WaitForSingleObject(waitEvent, INFINITE);
		}
		slot.readPending = false;
	}

	::CloseHandle(slot.directory);
	slot.directory = INVALID_HANDLE_VALUE;
}

// Fails for a handle with no removable device behind it, such as one on a network share: nothing to release there.
void directory_watcher::impl::registerVolumeNotification(read_slot& slot, const HANDLE directory) noexcept
{
	if (directory == INVALID_HANDLE_VALUE)
		return;

	CM_NOTIFY_FILTER filter{};
	filter.cbSize = sizeof(filter);
	filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE;
	filter.u.DeviceHandle.hTarget = directory;
	if (::CM_Register_Notification(&filter, this, onVolumeEvent, &slot.volumeNotification) != CR_SUCCESS)
		slot.volumeNotification = nullptr;
}

void directory_watcher::impl::unregisterVolumeNotifications() noexcept
{
	for (read_slot* slot : { &rootSlot, &parentSlot })
	{
		if (slot->volumeNotification != nullptr)
			::CM_Unregister_Notification(std::exchange(slot->volumeNotification, nullptr));
	}
}

template <class Character>
[[nodiscard]] static filesystem_result<std::unique_ptr<directory_watcher::impl>> armWatcher(const Character* root, watch_options options)
{
	auto watcher = std::make_unique<directory_watcher::impl>();
	if constexpr (std::is_same_v<Character, wchar_t>)
	{
		auto path = preparedAbsolutePath(root);
		if (!path) [[unlikely]]
			return std::unexpected{ path.error() };
		watcher->root = std::move(*path);
	}
	else
	{
		const windows_path_buffer widened{ root };
		if (!widened) [[unlikely]]
			return std::unexpected{ filesystem_error{ .native_code = widened.error_code() } };
		auto path = preparedAbsolutePath(widened.c_str());
		if (!path) [[unlikely]]
			return std::unexpected{ path.error() };
		watcher->root = std::move(*path);
	}

	if (auto armed = watcher->arm(std::move(options)); !armed) [[unlikely]]
		return std::unexpected{ armed.error() };
	return watcher;
}

filesystem_result<directory_watcher> directory_watcher::watch(const wchar_t* root, watch_options options)
{
	auto watcherImpl = armWatcher(root, std::move(options));
	if (!watcherImpl) [[unlikely]]
		return std::unexpected{ watcherImpl.error() };
	return directory_watcher{ std::move(*watcherImpl) };
}

filesystem_result<directory_watcher> directory_watcher::watch(const char* utf8Root, watch_options options)
{
	auto watcherImpl = armWatcher(utf8Root, std::move(options));
	if (!watcherImpl) [[unlikely]]
		return std::unexpected{ watcherImpl.error() };
	return directory_watcher{ std::move(*watcherImpl) };
}

directory_watcher::directory_watcher(std::unique_ptr<impl> watcherImpl) noexcept : _impl{ std::move(watcherImpl) } {}
directory_watcher::directory_watcher(directory_watcher&&) noexcept = default;
directory_watcher& directory_watcher::operator=(directory_watcher&&) noexcept = default;
directory_watcher::~directory_watcher() = default;

native_wait_handle directory_watcher::wait_handle() const noexcept
{
	return _impl ? _impl->waitEvent : nullptr;
}

filesystem_result<std::vector<watch_event>> directory_watcher::read_events()
{
	if (!_impl) [[unlikely]]
		return std::unexpected{ filesystem_error{ .native_code = ERROR_INVALID_HANDLE } };

	std::vector<watch_event> events;
	bool any = false;
	{
		std::lock_guard lock{ _impl->mutex };
		if (auto stop = _impl->drain(&events, any))
			events.push_back(std::move(*stop));
	}
	_impl->destroyUnfollowedLinks();
	return events;
}

filesystem_result<discarded_events> directory_watcher::discard_events()
{
	if (!_impl) [[unlikely]]
		return std::unexpected{ filesystem_error{ .native_code = ERROR_INVALID_HANDLE } };

	discarded_events discarded;
	{
		std::lock_guard lock{ _impl->mutex };
		discarded.stop = _impl->drain(nullptr, discarded.any);
	}
	_impl->destroyUnfollowedLinks();
	return discarded;
}

filesystem_result<bool> directory_watcher::wait_for_events(const std::chrono::milliseconds timeout)
{
	if (!_impl) [[unlikely]]
		return std::unexpected{ filesystem_error{ .native_code = ERROR_INVALID_HANDLE } };

	switch (::WaitForSingleObject(_impl->waitEvent, waitMilliseconds(timeout)))
	{
	case WAIT_OBJECT_0:
		return true;
	case WAIT_TIMEOUT:
		return false;
	default:
		return std::unexpected{ capture_last_filesystem_error() };
	}
}

watch_coverage directory_watcher::coverage() const noexcept
{
	return _impl ? _impl->coverage : watch_coverage::partial;
}

void directory_watcher::set_excluded_directories(std::vector<native_string> directories)
{
	if (!_impl) [[unlikely]]
		return;

	auto normalized = normalizedRelativeDirectories(std::move(directories));
	{
		std::lock_guard lock{ _impl->mutex };
		const std::vector<native_string> previous = std::exchange(_impl->excludedDirectories, std::move(normalized));
		if (_impl->followDirectoryLinks && !_impl->pendingStop && !_impl->stopDelivered)
		{
			_impl->updateFollowedLinksForExclusions(previous);
			_impl->signalIfPending();
		}
	}
	_impl->destroyUnfollowedLinks();
}

void directory_watcher::release() noexcept
{
	if (!_impl)
		return;

	{
		std::lock_guard lock{ _impl->mutex };
		_impl->stopWatch(stop_reason::volume_released, {});
	}
	_impl->unregisterVolumeNotifications();
	_impl->destroyUnfollowedLinks();
}

filesystem_result<waker> waker::create()
{
	const HANDLE event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (event == nullptr) [[unlikely]]
		return std::unexpected{ capture_last_filesystem_error() };
	return waker{ event };
}

waker::waker(const native_wait_handle handle) noexcept : _handle{ handle } {}

waker::waker(waker&& other) noexcept : _handle{ std::exchange(other._handle, nullptr) } {}

waker& waker::operator=(waker&& other) noexcept
{
	if (this != &other)
	{
		if (_handle != nullptr)
			::CloseHandle(_handle);
		_handle = std::exchange(other._handle, nullptr);
	}
	return *this;
}

waker::~waker()
{
	if (_handle != nullptr)
		::CloseHandle(_handle);
}

void waker::signal() noexcept
{
	if (_handle != nullptr)
		::SetEvent(_handle);
}

filesystem_result<wait_result> wait_for_any(const std::span<directory_watcher* const> watchers, waker* const wakeUp,
	const std::chrono::milliseconds timeout)
{
	std::vector<HANDLE> handles;
	handles.reserve(watchers.size() + 1);
	// First: the wait then consumes the waker's signal whenever it is set.
	if (wakeUp != nullptr)
		handles.push_back(wakeUp->_handle);
	for (directory_watcher* const watcher : watchers)
		handles.push_back(watcher != nullptr ? watcher->wait_handle() : nullptr);

	if (handles.empty() || handles.size() > MAXIMUM_WAIT_OBJECTS || std::ranges::find(handles, nullptr) != handles.end()) [[unlikely]]
		return std::unexpected{ filesystem_error{ .native_code = ERROR_INVALID_PARAMETER } };

	const DWORD signalled = ::WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), FALSE, waitMilliseconds(timeout));
	if (signalled == WAIT_TIMEOUT)
		return wait_result{};
	if (signalled >= WAIT_OBJECT_0 + handles.size()) [[unlikely]]
		return std::unexpected{ capture_last_filesystem_error() };

	wait_result result;
	result.woken = wakeUp != nullptr && (signalled == WAIT_OBJECT_0 || ::WaitForSingleObject(wakeUp->_handle, 0) == WAIT_OBJECT_0);
	for (directory_watcher* const watcher : watchers)
	{
		if (::WaitForSingleObject(watcher->wait_handle(), 0) == WAIT_OBJECT_0)
			result.ready.push_back(watcher);
	}
	return result;
}

} // namespace thin_io
