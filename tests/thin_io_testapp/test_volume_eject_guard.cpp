#include "catch_thin_io.hpp"

#include "volume_eject_guard.hpp"

#include <utility>

using namespace thin_io;

// Only the accesses outside an eject: ejects and locks need removable hardware, see test_removable_win.cpp
TEST_CASE("volume_eject_guard: accesses begin while no eject is under way", "[volume_eject_guard]")
{
	native_string path;
	SECTION("the working directory")
	{
#ifdef _WIN32
		path = L".";
#else
		path = ".";
#endif
	}
	SECTION("a path that cannot be opened")
	{
#ifdef _WIN32
		path = L"volume-eject-guard-missing";
#else
		path = "volume-eject-guard-missing";
#endif
	}

	volume_eject_guard guard = volume_eject_guard::watch(path.c_str());
	auto first = guard.begin_access();
	REQUIRE(first.has_value());
	auto second = guard.begin_access();
	CHECK(second.has_value());

	first.reset();
	second.reset();
	volume_eject_guard moved{ std::move(guard) };
	CHECK(moved.begin_access().has_value());
}
