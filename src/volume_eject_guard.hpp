#pragma once

#include "filesystem_types.hpp"

#include <memory>
#include <optional>

namespace thin_io {

// Keeps a program's own accesses to a removable volume out of the way of the volume's eject.
// Windows: an eject waits for the accesses in progress, and no access begins until another program blocks the eject; after a
// completed eject none ever does. The guard itself holds no handle on the volume.
// Windows: a program that locks and unlocks the volume without an eject looks like a completed one, and so does an eject
// blocked on another volume of the same disk.
// Elsewhere, and where the volume's device notifications cannot be registered, such as on a network share, every access begins.
class volume_eject_guard {
public:
	struct impl;

	// Ends the access when destroyed. Must not outlive its guard.
	class access {
	public:
		access(access&& other) noexcept;
		access& operator=(access&&) = delete;
		~access();

	private:
		friend class volume_eject_guard;
		explicit access(impl* guard) noexcept : _guard{ guard } {}

		impl* _guard; // Null where every access begins
	};

	// Any path on the volume. A path that cannot be opened gets a guard that lets every access begin.
	[[nodiscard]] static volume_eject_guard watch(const native_char* path);
#ifdef _WIN32
	[[nodiscard]] static volume_eject_guard watch(const char* utf8Path);
#endif

	volume_eject_guard(volume_eject_guard&&) noexcept;
	volume_eject_guard& operator=(volume_eject_guard&&) noexcept;
	// Must not run on a thread holding an access: waits for a volume notification callback in progress, which waits for the accesses.
	~volume_eject_guard();

	// Empty while an eject is under way, and after one completed. Thread-safe.
	[[nodiscard]] std::optional<access> begin_access();

private:
	explicit volume_eject_guard(std::unique_ptr<impl> guardImpl) noexcept;

	std::unique_ptr<impl> _impl; // Null where every access begins
};

} // namespace thin_io
