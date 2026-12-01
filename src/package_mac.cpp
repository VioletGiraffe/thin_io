#include "fs.hpp"

#include <CoreFoundation/CoreFoundation.h>

#include <errno.h>
#include <stdlib.h> // free, realpath
#include <sys/stat.h>

#include <memory>
#include <string_view>
#include <type_traits>

namespace thin_io {

namespace {

struct free_deleter {
	void operator()(char* const memory) const noexcept { ::free(memory); }
};

struct cf_releaser {
	void operator()(const CFTypeRef object) const noexcept { ::CFRelease(object); }
};

template <class Ref>
using cf_handle = std::unique_ptr<std::remove_pointer_t<Ref>, cf_releaser>;

} // namespace

filesystem_result<bool> is_package(const char* const path, const link_behavior linkBehavior) noexcept
{
	if (path == nullptr || *path == '\0') [[unlikely]]
		return std::unexpected{filesystem_error{ .native_code = EINVAL }};

	std::unique_ptr<char, free_deleter> resolvedPath;
	switch (linkBehavior)
	{
	case link_behavior::follow:
		resolvedPath.reset(::realpath(path, nullptr));
		if (!resolvedPath) [[unlikely]]
			return std::unexpected{capture_last_filesystem_error()};
		break;
	case link_behavior::do_not_follow:
		break;
	default:
		return std::unexpected{filesystem_error{ .native_code = EINVAL }};
	}

	const char* const inspectedPath = resolvedPath ? resolvedPath.get() : path;
	// A trailing separator would make the query follow a link.
	std::string_view pathView{inspectedPath};
	while (pathView.size() > 1 && pathView.back() == '/')
		pathView.remove_suffix(1);

	const cf_handle<CFURLRef> url{::CFURLCreateFromFileSystemRepresentation(nullptr, reinterpret_cast<const UInt8*>(pathView.data()),
		static_cast<CFIndex>(pathView.size()), false)};
	if (!url) [[unlikely]]
		return std::unexpected{filesystem_error{ .native_code = EINVAL }};

	CFBooleanRef value = nullptr;
	if (!::CFURLCopyResourcePropertyForKey(url.get(), kCFURLIsPackageKey, &value, nullptr) || value == nullptr) [[unlikely]]
	{
		// A CFError need not carry an errno
		struct stat info;
		if (::lstat(inspectedPath, &info) != 0)
			return std::unexpected{capture_last_filesystem_error()};
		return std::unexpected{filesystem_error{ .native_code = EIO }};
	}

	const cf_handle<CFBooleanRef> valueHandle{value};
	return ::CFBooleanGetValue(value) != 0;
}

} // namespace thin_io
