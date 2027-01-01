# Thin IO

A lightweight cross-platform C++ file library built directly on native system APIs, without `<stdio>`, `<fstream>`,
or Qt. It provides synchronous binary file I/O, buffered reading, mapping, resizing, preallocation, deletion, file
or directory timestamps, and directory change watching.

| Header | Facility |
|---|---|
| [`src/file_interface.hpp`](src/file_interface.hpp) | The main file interface |
| [`src/buffered_reader.hpp`](src/buffered_reader.hpp) | Read-only access for many small reads at scattered positions: two windows keep the bytes already read, so seeks within them cost no I/O |
| [`src/uncached_io.hpp`](src/uncached_io.hpp) | Buffers and transfer sizes for files opened with `sys_cache_mode::NoOsCaching` |
| [`src/fs.hpp`](src/fs.hpp) | Timestamp operations, and synchronous single-directory discovery and accounting |
| [`src/directory_watcher.hpp`](src/directory_watcher.hpp) | Change notifications for one directory or a subtree |
| [`src/directory_snapshot.hpp`](src/directory_snapshot.hpp) | Polling one directory for changes where notifications may never arrive |
| [`src/volume_eject_guard.hpp`](src/volume_eject_guard.hpp) | Keeping a program's own accesses to a removable volume out of its eject's way |
| [`src/qt_paths.hpp`](src/qt_paths.hpp) | Header-only conversion between `QString` and native paths, for callers that use Qt; the library itself does not |

## Native path contract

Path-taking operations preserve the platform's native representation and expose only the conversion conveniences
documented below.

### Windows

Each public path-taking API has a native `const wchar_t*` overload and a `const char*` convenience overload. The wide
overload accepts UTF-16 directly. The narrow overload requires UTF-8, converts it once, and then uses the same native
wide operation. Native-wide callers therefore do not make a UTF-8 round trip.

Except for opaque extended input described below, forward slashes are converted to backslashes.

Ordinary absolute drive and UNC paths are prepared for Win32 extended-length operation, independently of the
process-wide long-path policy:

- `C:\data\file.bin` becomes `\\?\C:\data\file.bin`.
- `\\server\share\file.bin` becomes `\\?\UNC\server\share\file.bin`.
- Repeated separators are collapsed, `.` and `..` components are resolved without moving above the drive or share
  root, and one trailing separator is retained. Every other component is taken verbatim: unlike Win32, trailing
  spaces and periods are not stripped, so entries carrying them stay addressable.

Relative paths, drive-relative paths such as `C:file.bin`, and rooted paths without a drive remain unprefixed so
Win32 resolves them in their normal context. These non-absolute paths do not otherwise receive lexical normalization.

Input already beginning with `\\?\` is an opaque extended Win32 path: it is neither normalized nor prefixed again.
Device and raw NT namespaces (`\\.\`, `\??\`, and `\Device\`) are not accepted as filesystem paths and fail with
`ERROR_NOT_SUPPORTED`.

Both the incoming UTF-16 path, including UTF-8 input after decoding, and the prepared path may contain at most 32,767
UTF-16 code units excluding the terminating NUL. Input beyond that limit is rejected before lexical normalization.
Path-preparation failures retain their Win32 error code. File operations expose it through the existing native error
mechanism, for example `thin_io::file::error_code()`; discovery and accounting operations return it in
`filesystem_error`.

```cpp
thin_io::file nativeFile;
nativeFile.open(L"C:\\data\\\u0444\u0430\u0439\u043B.bin", thin_io::file::access_mode::Read);

thin_io::file utf8File;
utf8File.open("relative/report.bin", thin_io::file::access_mode::ReadWrite);
```

### POSIX

`const char*` is the native byte path. Paths are passed to the operating system without transcoding, and a native
path or returned filename is not assumed to be valid UTF-8. POSIX builds do not expose artificial wide-path
overloads.

## Filesystem discovery and accounting

Each call performs one synchronous filesystem operation. These APIs do not recurse, schedule work, apply traversal
policy, or depend on Qt.

### Results and errors

`list_directory()`, `get_entry_metadata()`, and `get_filesystem_space()` return
`filesystem_result<T>`, an alias for `std::expected<T, filesystem_error>`. `filesystem_error::native_code` is the
captured Win32 error code or POSIX `errno` value. Failures are captured before cleanup or another native call can
overwrite the thread-local error state.

`format_filesystem_error()` formats the numeric code followed by the platform description when one is available. The
numeric code remains the value callers should branch on. The older timestamp and file APIs retain their existing
bool/optional results and native last-error access for compatibility.

### Directory enumeration

`list_directory()` lists exactly the immediate children of one directory. It excludes `.` and `..`, returns names
relative to the listed directory in `native_string`, and never returns a partial vector as a successful result. On
Windows the names are UTF-16; on POSIX they preserve the bytes supplied by the filesystem.

`can_list_directory()` reports whether that enumeration could start, without reading any entry.

Each `directory_entry` contains its basic kind and the cheaply available sparse, compressed, hidden, and link/reparse
attributes. `is_link` is true for POSIX symbolic links and Windows name-surrogate reparse points (symbolic links,
junctions). Other reparse points, such as cloud placeholders, are not links. `reparse_tag` retains the exact tag of any
Windows reparse point and is zero otherwise. `hidden` is the operating system's flag (`FILE_ATTRIBUTE_HIDDEN`,
`UF_HIDDEN`), never a naming convention. `contents_not_local` marks a cloud file whose contents a read would download
(Windows `FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS`, macOS `SF_DATALESS`): a locally available OneDrive file keeps its cloud reparse tag, so the
tag alone does not tell.

Size and permissions are optional, and times unset, where the enumeration does not provide them: that differs by
platform.
`listing_detail` selects how much is filled:

| | Windows | POSIX |
|---|---|---|
| `basic` | everything the find data holds | the kind; a stat only for entries with no reported type |
| `full` | also resolves links | one stat per entry, and resolves links |

Resolving a link costs one extra query for that link only. It fills `link_target`, which is absent for a broken link.

`get_directory_entry()` reports one path the way a `full` listing reports an entry, without opening it. On Windows
it reads the find data, so it also works for entries that cannot be opened, such as the paging file. Where the parent
directory cannot be listed, it reads the entry's own attributes instead.

`is_package()`, macOS only, reports whether the system presents a directory as a single file, as it does an
application. Consumers that call it link `-framework CoreFoundation`.

### Detailed entry metadata

`get_entry_metadata()` requires an explicit `link_behavior`: `follow` describes the target, while `do_not_follow`
describes the symbolic link or reparse entry itself. The result includes logical size, allocated size, hard-link
count, attributes, permissions, an optional stable entry identity, and an optional scan-local mount identity. Linux obtains the
mount identity from `statx`, which distinguishes bind mounts even though they retain the target's device ID. Other
platforms use the available filesystem or volume identity. Mount identity is for traversal boundaries within the
current mount namespace; it is not a persistent cross-scan identifier.

Allocated size follows the native accounting definition:

- Windows uses the allocation size reported by `FILE_STANDARD_INFO`; sparse and compressed regular files use
  `FILE_COMPRESSION_INFO::CompressedFileSize` so unallocated ranges and compression are reflected.
- POSIX uses `st_blocks * 512`, as specified for `stat` rather than assuming the filesystem block size.

`entry_identity` combines a filesystem identity with a 16-byte entry identity. Windows stores the volume serial number
and the full `FILE_ID_128`, or the zero-padded 64-bit file index on a filesystem without `FILE_ID_128`, such as FAT and
exFAT. That index is derived from the directory entry's location: it identifies an entry at one moment, not across a
rename or move. An entry with a zero index, such as the exFAT root, has no identity. POSIX stores the device ID and a
zero-padded inode value.
`thin_io` reports hard links and their identity but deliberately does not decide how a caller should count them.

`get_entry_status()` reports the same `entry_status` a listing does, for one path and with an explicit
`link_behavior`. It reads the entry's own record, so it is current where a listing's copy may lag, such as another
name of a hard-linked file on Windows. It is the cheap query: use `get_entry_metadata()` for identity, allocation
and hard-link count.

`create_directory()` creates one directory, and `rename_entry()` renames one entry within a filesystem, never copying.
`rename_entry()` takes an explicit `existing_destination`: `fail` is the platform's atomic exclusive rename, and
`replace` atomically replaces a file or a link. On Windows, `replace` also replaces an open file, where the filesystem
supports that and every handle to the file allows deletion, as `file` does for reading. Where a platform or filesystem
has no exclusive rename, `fail` reports that as an error and leaves the fallback to the caller.

`copy_file()` is Windows-only: `CopyFileEx` to a new file, cached or uncached, with a progress callback that can cancel it.
So are the alternate data streams: `file` lists the open file's, and opens one for reading.

`remove_entry()` removes whatever the path names: a file, an empty directory, or a link of any kind. A link's
target is never removed. On Windows it uses POSIX delete semantics where the filesystem supports them, so the name
disappears at once even while another process holds the entry open.

`set_permissions()` applies a `file_permissions` value by path, with the same explicit `link_behavior`. With
`do_not_follow` a link's target is never changed. On Windows only the read-only, hidden and system attributes change.

### Links

`read_link()` reports what a link stores as a `link_definition`, and `create_link()` creates a new link from one, so a
link can be copied as itself. The target is kept exactly as stored, never resolved: a relative target stays relative.
`set_times()` with `do_not_follow` sets the link's own timestamps.

- Windows definitions are file symbolic links, directory symbolic links, and junctions to a directory path. The target
  is the print name. Volume mount points and other name-surrogate reparse points cannot be read as a definition.
- Creating a Windows symbolic link needs Developer Mode or the symbolic-link privilege. A junction needs neither, but
  holds only an absolute local path.
- FAT32 and exFAT hold no links, so `create_link()` fails there. macOS is the exception: it emulates symbolic links on
  them, storing each as a regular file in the XSym format.

### Filesystem space

`get_filesystem_space()` accepts a directory path, follows symbolic links and reparse points, and reports the space
and identity of the containing filesystem:

- `capacity` is the total capacity visible to the caller; a Windows quota may reduce it.
- `free` is total filesystem/volume free space, including space unavailable to the caller.
- `available` is the space available to the caller after quotas and filesystem reservations.

`available` cannot exceed `free` or caller-visible `capacity`. On Windows, volume-wide `free` can exceed
quota-reduced `capacity`; callers must not assume `free <= capacity` there. Filesystem identity is absent when a
Windows filesystem exposes no volume serial number.

## Directory change watching

`directory_watcher` watches one directory, or the subtree under it, and reports entries created, removed, modified,
changed in metadata alone, and renamed, with paths relative to the root. Implemented on Windows, Linux and macOS.

- thin_io starts no threads. The caller waits on `wait_handle()` (an event handle on Windows, an fd on POSIX) in its
  own event loop, or blocks in `wait_for_events()` or `wait_for_any()`.
- The operating system runs thin_io code on its own thread in two places: the Windows volume notification callbacks, of
  watchers and of `volume_eject_guard`, and the macOS FSEvents queue. A mutex in each object guards its state against them.
- A deleted, moved or replaced root ends the watch with a `stopped` event and its reason. The watcher never re-arms
  itself: the caller watches the path again.
- An open watch never blocks an eject: it closes its handles when the eject starts, and reports `stopped` once the volume
  is ejected, unmounted or removed. On Windows the volume's unlock ends a failed and a completed eject alike: the watch
  then watches the root again, and reports an overflow, or `stopped` when the volume is gone.
- `coverage()` is `partial` where notifications may miss changes, such as a Linux or macOS network volume, which
  reports only this machine's changes; `directory_watcher.hpp` lists every case. A Windows network share is `complete`:
  its server reports every client's changes. A caller that must not miss changes polls a `partial` watch with
  `directory_snapshot`
  ([`src/directory_snapshot.hpp`](src/directory_snapshot.hpp)): two snapshots of a directory compare unequal when an
  entry was added, removed or renamed, or changed in size, modification time, attributes or permissions.
- A poll's listing can block an eject on Windows when the eject's lock lands during it. A listing under a
  `volume_eject_guard` access keeps out of the eject's way: the eject waits for the access, and no access begins until
  the eject fails or completes, nor ever after the device's removal. Where the guard cannot register for the volume's
  device notifications, every access begins.
- `watch_options::follow_directory_links` watches the subtrees that directory links under the root point to, with the
  cycle rule of a directory scan. No notification API follows links, so each followed link costs what a root does:
  a directory handle and a read on Windows, a stream on macOS. Arming walks the whole tree to find them, as Linux
  always does. Setting `watch_options::abort_walks` ends such a walk early.

Limits:

- Windows: the root's parent and every further ancestor cannot be renamed while the watch is held, nor can a followed
  link target's.
- A followed link's target that moves is not noticed on Windows, nor on Linux when it moves with one of its
  ancestors: its changes go on being reported under the link's path.
- Windows: one `wait_for_any()` call takes at most 64 handles: 63 watchers with a waker, 64 without.
- Linux: every watched directory and every ancestor of a root takes a watch out of `fs.inotify.max_user_watches`, and
  each watcher takes an inotify instance out of `fs.inotify.max_user_instances` (128 by default). Both limits are
  shared by every process of the user.
- macOS: FSEvents has no non-recursive mode, so a non-recursive watch still receives the events below the root's
  children and drops them. Consumers link `-framework CoreServices`.
- macOS: a change made shortly before `watch()` may still be reported: FSEvents can deliver it after the stream starts.
- FAT and exFAT identify an entry by its position in its directory, so a root replaced under the same name may go
  unrecognized there.

## Building the library

- The supplied builds use `qmake` or CMake; another build system only needs the common headers and the implementation
  files for its target platform.
- `scripts/run_tests.bat` and `scripts/run_tests.sh` build the tests with CMake and run them, as CI does. Arguments, in
  any order: `debug` selects the debug configuration instead of release; `build` or `nobuild` does only one of the two;
  any other argument is a directory to run them in as well. The tests create their entries in the current directory and
  skip what its filesystem cannot store, such as hard links and exact timestamps on FAT32 and exFAT.
- Depends on the header-only [cpp-template-utils](https://github.com/VioletGiraffe/cpp-template-utils), checked out
  beside thin_io as `../cpp-template-utils`. Its Catch2 copy is used by the tests.
