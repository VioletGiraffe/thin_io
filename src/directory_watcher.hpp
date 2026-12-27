#pragma once

#include "filesystem_error.hpp"
#include "filesystem_types.hpp"

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <span>
#include <stdint.h>
#include <vector>

namespace thin_io {

#ifdef _WIN32
using native_wait_handle = void*; // HANDLE
#else
using native_wait_handle = int; // fd
#endif

enum class watch_event_kind : uint8_t {
	created,
	removed,
	modified,         // Content or size; also metadata where the platform cannot tell them apart (Windows).
	metadata_changed, // Attributes, permissions, timestamps alone.
	renamed,          // old_path to path, both under the root.
	overflow,         // Events under path were lost; the watch goes on.
	stopped           // The watch has ended; no events follow.
};

enum class stop_reason : uint8_t {
	root_lost,       // The root path no longer resolves to the watched directory: the root was deleted, or the root or an ancestor moved.
	root_replaced,   // The root path resolves to a different directory.
	volume_released, // release() was called, or the volume was ejected, unmounted or removed. Windows: a completed eject reports root_lost instead.
	failed           // Placing a watch or reading events failed; see error.
};

struct watch_event {
	watch_event_kind kind{};
	entry_kind entry = entry_kind::unknown; // Where the platform reports it.
	native_string path;                     // Relative to the root, with native separators; empty for the root itself.
	native_string old_path;                 // renamed only.
	stop_reason reason{};                   // stopped only.
	filesystem_error error{};               // stopped with failed only.
};

// Whether the notifications report every change. A caller that must not miss changes polls where they may not.
// partial:
// - Linux, macOS: a network or virtual volume, whose notifications report only the changes this machine makes;
// - Linux: a directory under the root, or an ancestor of it, that cannot be watched;
// - Windows: a root whose parent cannot be watched, so the root's own rename goes unreported;
// - a lost link target, or an aborted walk: see watch_options.
// Windows: a network share counts as complete, its server reporting every client's changes; a server that accepts the
// watch and never notifies is not detected.
enum class watch_coverage : uint8_t {
	complete,
	partial
};

struct watch_options {
	bool recursive = true;
	// Recursive watches only. The subtree a directory link under the root points to is watched too, and a change in it is
	// reported at every path through which the root reaches it. A link whose target is the root, or a directory on the
	// link's own path, is not followed: directory scans break cycles the same way. Links made after the watch are followed.
	// A followed link whose target is lost is followed no more, and the coverage turns partial:
	// - a deleted or moved target reports an overflow at the link's path;
	// - a target whose volume goes away reports nothing, so that nothing touches the volume during an eject.
	// Windows: an eject of the target's volume reports an overflow at the link's path instead, once the eject fails or completes.
	// Windows does not notice a target moving, nor does Linux a target moving with one of its ancestors.
	bool follow_directory_links = false;
	// Relative to the root. Nothing under them is reported or, on Linux, watched; nor is their own modification.
	// Linux: when a directory above an excluded one is renamed, the excluded one stays unwatched at its new path, which is not on the list.
	// Changes in it go unreported: a caller that needs them makes a new watch.
	std::vector<native_string> excluded_directories;
	double coalescing_latency_seconds = 0.05; // FSEvents only.
	// Must outlive the watcher. Setting it, from any thread, ends a walk at the next directory or link, and the coverage turns partial.
	// For a watcher no longer needed: what a walk skipped stays unwatched.
	const std::atomic<bool>* abort_walks = nullptr;
};

// What discard_events() drained.
struct discarded_events {
	bool any = false;                // Something was pending, the stop included. Exclusions are not applied.
	std::optional<watch_event> stop; // The stopped event, when the watch ended.
};

// Watches one directory, or the subtree under it, for changes.
// Not thread-safe: every call on one watcher comes from one thread at a time. It may be created on one thread and
// used from another; it holds no thread-local state.
// wait_handle() is level-triggered: signalled while notifications are pending. read_events() and discard_events()
// drain them all and leave it non-signalled.
// A notification may produce no event, such as a change in an excluded directory, or on Windows a directory added, removed or renamed beside the root.
// A change made before watch() returns may go unreported: a caller that needs the root's contents lists it after the watch is made.
// Windows network share: so may a change made elsewhere just after watch() returns, which can be before the server has the request.
// macOS: a change made shortly before watch() may be reported too: FSEvents can deliver it after the stream starts.
// After the stopped event, no further events arrive and the watcher never re-arms itself: the caller re-arms by path.
// Windows: the watch closes its handles while its volume's eject or dismount is under way. Once the eject fails or completes,
// or the dismounted volume is mounted again, the watch reports an overflow at the root, or ends when the root cannot be watched again:
// with root_lost after a completed eject, and with root_replaced also for a root that has no file identity to compare, such as an exFAT drive's root.
// Windows: the volume's unlock ends both a failed and a completed eject, and may come before the device's removal is done.
// Windows: a lock of the watched volume from a thread that created the watch or read its events is refused after about 60 s.
// A directory that appears is reported as created. Its entries may be reported too, one made as the directory appears
// possibly twice: a caller that needs them lists the directory.
// Windows: the root's parent and every further ancestor cannot be renamed while the watch is held, nor can a followed
// link target's ancestors.
class directory_watcher {
public:
	// A relative root is resolved against the current directory once, here.
	[[nodiscard]] static filesystem_result<directory_watcher> watch(const native_char* root, watch_options options);
#ifdef _WIN32
	[[nodiscard]] static filesystem_result<directory_watcher> watch(const char* utf8Root, watch_options options);
#endif

	directory_watcher(directory_watcher&&) noexcept;
	directory_watcher& operator=(directory_watcher&&) noexcept;
	~directory_watcher();

	// Signalled while notifications are pending: an event HANDLE on Windows, a readable fd on POSIX.
	[[nodiscard]] native_wait_handle wait_handle() const noexcept;
	// Never waits for a notification; empty when nothing is pending.
	// This and discard_events() walk the directories that appeared, and the whole tree after an overflow, when the watch follows links
	// or, on Linux, is recursive.
	[[nodiscard]] filesystem_result<std::vector<watch_event>> read_events();
	// Drains the pending notifications without building events, and re-arms.
	[[nodiscard]] filesystem_result<discarded_events> discard_events();
	// Blocks until notifications are pending or the timeout passes; a negative timeout waits indefinitely.
	[[nodiscard]] filesystem_result<bool> wait_for_events(std::chrono::milliseconds timeout);
	[[nodiscard]] watch_coverage coverage() const noexcept;
	// Takes effect for later changes; a directory leaving the list reports nothing for what it already holds.
	void set_excluded_directories(std::vector<native_string> directories);

	// Closes every handle; the watch then reports stopped with volume_released.
	void release() noexcept;

	struct impl;

private:
	explicit directory_watcher(std::unique_ptr<impl> watcherImpl) noexcept;

	std::unique_ptr<impl> _impl;
};

struct wait_result {
	bool woken = false;                    // The waker was signalled.
	std::vector<directory_watcher*> ready; // Every watcher with notifications pending when the wait returned.
};

class waker;

// Blocks until a watcher has notifications pending, the waker is signalled, or the timeout passes (an empty result).
// wakeUp may be null. A negative timeout waits indefinitely.
// The watchers belong to the waiting thread for the duration of the wait.
// Windows: at most 64 handles, so 63 watchers with a waker, 64 without.
[[nodiscard]] filesystem_result<wait_result> wait_for_any(std::span<directory_watcher* const> watchers, waker* wakeUp,
	std::chrono::milliseconds timeout);

// Wakes a thread blocked in wait_for_any(). signal() is safe from any thread.
class waker {
public:
	[[nodiscard]] static filesystem_result<waker> create();

	waker(waker&& other) noexcept;
	waker& operator=(waker&& other) noexcept;
	~waker();

	// Wakes the next wait_for_any() given this waker, which consumes the signal; signals before it coalesce.
	void signal() noexcept;

private:
#ifdef _WIN32
	explicit waker(native_wait_handle handle) noexcept;
#else
	waker(native_wait_handle readEnd, int writeEnd) noexcept;
#endif

	native_wait_handle _handle; // What wait_for_any() waits on: on POSIX, the read end of a pipe
#ifndef _WIN32
	int _writeEnd = -1;
#endif

	friend filesystem_result<wait_result> wait_for_any(std::span<directory_watcher* const> watchers, waker* wakeUp,
		std::chrono::milliseconds timeout);
};

} // namespace thin_io
