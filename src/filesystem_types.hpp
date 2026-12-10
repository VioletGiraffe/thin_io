#pragma once

#include "utility/heap_optional.hpp" // cpp-template-utils

#include <array>
#include <optional>
#include <stdint.h>
#include <string>

namespace thin_io {

#ifdef _WIN32
using native_char = wchar_t;
using native_string = std::wstring;
#else
using native_char = char;
using native_string = std::string; // Native POSIX names are byte strings and need not contain valid UTF-8.
#endif

// A point in time relative to the Unix epoch, mirroring struct timespec: nanoseconds is always a positive offset from
// seconds, including for pre-1970 times, where seconds is negative.
struct timestamp {
	int64_t seconds = 0;
	uint32_t nanoseconds = 0; // [0, 999'999'999]

	// The epoch itself is the unset value: no real timestamp is exactly zero.
	[[nodiscard]] bool is_set() const noexcept { return seconds != 0 || nanoseconds != 0; }

	[[nodiscard]] bool operator==(const timestamp&) const noexcept = default;
};

// What an unset member means depends on the direction: set_times() leaves that timestamp untouched, get_times()
// reports that the platform or the filesystem does not provide it.
struct entry_times {
	timestamp creation;
	timestamp last_access;
	timestamp last_write;

	[[nodiscard]] bool operator==(const entry_times&) const noexcept = default;
};

// False on Linux, where the birth time is assigned by the kernel at inode creation and no API can change it -
// entry_times::creation is silently ignored there. Windows and Darwin can both set it.
inline constexpr bool creation_time_settable =
#if defined(_WIN32) || defined(__APPLE__)
	true;
#else
	false;
#endif

// Round-trip value like entry_times: captured from one file and applied to another.
struct file_permissions {
#ifdef _WIN32
	bool read_only = false; // The only permission a Windows file itself carries; ACLs come from the destination directory
	bool hidden = false;    // Identity-relevant attributes preserved by mainstream copiers, so captured and
	bool system = false;    // applied together with the permission bit
#else
	uint32_t mode = 0; // st_mode permission bits (07777): rwx + setuid/setgid/sticky
#endif

	[[nodiscard]] bool operator==(const file_permissions&) const noexcept = default;
};

#ifdef _WIN32
struct alternate_stream {
	native_string name; // Without the leading ':' and the ":$DATA" type
	uint64_t size = 0;

	[[nodiscard]] bool operator==(const alternate_stream&) const noexcept = default;
};
#endif

enum class entry_kind : uint8_t {
	unknown,
	regular_file,
	directory,
	other
};

struct entry_attributes {
	// When is_link is set and links were not followed, kind describes the link entry itself, and the
	// platforms differ: Windows reports the link's own directory bit (a junction or directory symlink
	// is `directory`), while a POSIX symlink is always `other`.
	entry_kind kind = entry_kind::unknown;
	// Bit-fields: the flags share one byte, so the struct stays 8 bytes.
	bool is_link : 1 = false; // POSIX symbolic link or Windows name-surrogate reparse point (symbolic link, junction).
	bool sparse : 1 = false;
	bool compressed : 1 = false;
	bool hidden : 1 = false; // Windows FILE_ATTRIBUTE_HIDDEN, or UF_HIDDEN where the platform has it; never inferred from the name.
	// A cloud file whose contents are not on this machine: reading them downloads them.
	// Windows FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS; macOS SF_DATALESS.
	bool contents_not_local : 1 = false;
	uint32_t reparse_tag = 0; // Any Windows reparse point, link or not, such as a cloud placeholder; zero otherwise.

	[[nodiscard]] bool operator==(const entry_attributes&) const noexcept = default;
};

// What one query reports about one entry: the entry itself, or the target of a link.
struct entry_status {
	entry_attributes attributes;
	std::optional<uint64_t> logical_size; // Regular files only.
	entry_times times;
	std::optional<file_permissions> permissions;

	[[nodiscard]] bool operator==(const entry_status&) const noexcept = default;
};

// basic is what the enumeration itself returns:
//   Windows - every entry_status member;
//   POSIX - the kind, and a stat only for an entry the directory reports no type for.
// full adds one stat per entry on POSIX, and a target query per link on every platform.
enum class listing_detail : uint8_t {
	basic,
	full
};

struct directory_entry : entry_status {
	native_string name; // Relative entry name, never a rebuilt absolute path.
	// listing_detail::full, links only: what the link resolves to. Absent when the target cannot be reached.
	// On the heap: most entries are not links, so an inline entry_status would be mostly wasted space.
	heap_optional<entry_status> link_target;

	[[nodiscard]] bool operator==(const directory_entry&) const noexcept = default;
};

using filesystem_identity = uint64_t;
using mount_identity = uint64_t;

// Windows uses the complete FILE_ID_128 value, or the zero-padded 64-bit file index where the filesystem has no FILE_ID_128.
// POSIX stores the inode in the same zero-padded representation.
// Not a persistent key: FAT and exFAT derive the file index from the directory entry's location, so a rename or move changes it.
struct entry_identity {
	filesystem_identity filesystem = 0; // Windows volume serial number or POSIX device ID.
	std::array<uint8_t, 16> entry{};

	[[nodiscard]] bool operator==(const entry_identity&) const noexcept = default;
};

struct entry_metadata {
	entry_attributes attributes;
	file_permissions permissions;
	uint64_t logical_size = 0;
	uint64_t allocated_size = 0; // Native allocation size, including sparse/compression accounting; st_blocks * 512 on POSIX.
	uint64_t hard_link_count = 0;
	std::optional<entry_identity> identity; // Absent when a Windows filesystem exposes neither FILE_ID_128 nor a non-zero file index.
	// Identifies a mounted view during traversal. Linux uses statx mount IDs so bind mounts differ despite sharing st_dev;
	// other platforms use the available filesystem/volume identity. Do not persist this as a cross-scan identity.
	std::optional<mount_identity> mount_id;

	[[nodiscard]] bool operator==(const entry_metadata&) const noexcept = default;
};

struct filesystem_space {
	uint64_t capacity = 0; // Total capacity visible to the caller; Windows quotas may reduce it.
	uint64_t free = 0; // Total free space, including space unavailable to the caller.
	uint64_t available = 0; // Free space available to the caller after quotas and reservations.
	std::optional<filesystem_identity> identity; // Absent when a Windows filesystem exposes no volume serial number.

	[[nodiscard]] bool operator==(const filesystem_space&) const noexcept = default;
};

enum class link_behavior : uint8_t {
	follow,
	do_not_follow
};

// What rename_entry() does when its destination already exists.
enum class existing_destination : uint8_t {
	fail,
	replace
};

enum class link_type : uint8_t {
	symbolic_link,           // Every POSIX symbolic link; on Windows, one without the directory attribute
	directory_symbolic_link, // Windows only: a symbolic link with the directory attribute
	junction                 // Windows only: a mount point that names a directory path, not a volume
};

// What a link stores, as read_link() reports it and create_link() recreates it.
struct link_definition {
	link_type type = link_type::symbolic_link;
	// The target exactly as stored, never resolved: a relative target stays relative.
	// Windows: the form a user types, such as C:\data or \\server\share: the print name, or the substitute name where none is stored.
	native_string target;

	[[nodiscard]] bool operator==(const link_definition&) const noexcept = default;
};

} // namespace thin_io
