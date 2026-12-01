#include "catch_thin_io.hpp"

#include "file.hpp"
#include "fs.hpp"

#include <errno.h>

using namespace thin_io;

TEST_CASE("is_package tells an application from a plain directory and a file", "[fs][package][macos]")
{
	static constexpr char applicationPath[] = "package-test.app";
	static constexpr char directoryPath[] = "package-test.dir";
	static constexpr char filePath[] = "package-test-file.app";
	for (const char* const path : { applicationPath, directoryPath, filePath })
		(void)remove_entry(path);

	REQUIRE(create_directory(applicationPath));
	REQUIRE(create_directory(directoryPath));
	file created;
	REQUIRE(created.open(filePath, file::access_mode::Write, file::open_disposition::CreateNew));
	REQUIRE(created.close());

	for (const link_behavior linkBehavior : { link_behavior::do_not_follow, link_behavior::follow })
	{
		CHECK(is_package(applicationPath, linkBehavior) == true);
		CHECK(is_package("package-test.app/", linkBehavior) == true);
		CHECK(is_package(directoryPath, linkBehavior) == false);
		CHECK(is_package(filePath, linkBehavior) == false);
	}

	for (const char* const path : { applicationPath, directoryPath, filePath })
		REQUIRE(remove_entry(path));
}

TEST_CASE("is_package follows a link to an application only when asked to", "[fs][package][macos]")
{
	static constexpr char applicationPath[] = "package-link-target.app";
	// No extension: only the target tells a package
	static constexpr char linkPath[] = "package-link";
	(void)remove_entry(linkPath);
	(void)remove_entry(applicationPath);

	REQUIRE(create_directory(applicationPath));
	REQUIRE(create_link(linkPath, link_definition{ .type = link_type::symbolic_link, .target = applicationPath }));

	CHECK(is_package(linkPath, link_behavior::follow) == true);
	CHECK(is_package("package-link/", link_behavior::follow) == true);
	CHECK(is_package(linkPath, link_behavior::do_not_follow) == false);
	CHECK(is_package("package-link/", link_behavior::do_not_follow) == false);

	REQUIRE(remove_entry(linkPath));
	REQUIRE(remove_entry(applicationPath));
}

TEST_CASE("is_package fails on a path that cannot be inspected", "[fs][package][macos]")
{
	static constexpr char missingPath[] = "package-test-missing.app";
	(void)remove_entry(missingPath);

	for (const link_behavior linkBehavior : { link_behavior::do_not_follow, link_behavior::follow })
	{
		const auto missing = is_package(missingPath, linkBehavior);
		REQUIRE_FALSE(missing);
		CHECK(missing.error().native_code == ENOENT);

		const auto null = is_package(nullptr, linkBehavior);
		REQUIRE_FALSE(null);
		CHECK(null.error().native_code == EINVAL);
	}
}
