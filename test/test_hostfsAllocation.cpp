/*
 *  Copyright (C) 2026 Ivan Ryabov
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */
/*******************************************************************************
 * libkasofs Unit Test Suite: a file on a disk that is watched is released when there is no memory left.
 *	@file		test/test_hostfsAllocation.cpp
 *
 * To release a watch is noexcept: if it allocated, a failure would end the process. This replaces operator new of the
 * whole program, so it is not a part of the other tests.
 ******************************************************************************/
#include "kasofs/extras/hostDriver.hpp"
#include "kasofs/vfs.hpp"

#include <solace/output_utils.hpp>
#include <solace/posixErrorDomain.hpp>

#include <cstdlib>  // mkdtemp, std::malloc, std::system
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <new>
#include <optional>
#include <string>
#include <unistd.h>  // getuid


using namespace kasofs;
using namespace Solace;

namespace fs = std::filesystem;


namespace {

bool failsAllocations = false;

/// CTest takes this for a skipped test, see CMakeLists.txt.
constexpr int Skipped = 77;

}  // anonymous namespace


[[gnu::noinline]] void*
operator new (std::size_t size) {
	auto* const memory = failsAllocations ? nullptr : std::malloc(size ? size : 1);
	if (!memory) {
		throw std::bad_alloc{};
	}
	return memory;
}

[[gnu::noinline]] void
operator delete (void* memory) noexcept {
	std::free(memory);
}

[[gnu::noinline]] void
operator delete (void* memory, std::size_t) noexcept {
	std::free(memory);
}


namespace {

/// A directory with a file, that is removed with this.
struct TestDisk {
	explicit TestDisk(fs::path const& parent) {
		auto pattern = (parent / "kasofs-test-XXXXXX").string();
		if (mkdtemp(pattern.data())) {
			path = pattern;
			std::ofstream{path / "file"} << "text";
		}
	}

	~TestDisk() {
		std::error_code ignored;
		if (!path.empty()) {
			fs::remove_all(path, ignored);
		}
	}

	TestDisk(TestDisk const&)			  = delete;
	TestDisk& operator= (TestDisk const&) = delete;

	/// Have another process change the file, as changes by this one are not reported.
	bool change() const { return std::system(("echo more >> '" + (path / "file").string() + "'").c_str()) == 0; }

	fs::path path{};
};


void
require(bool isTrue, char const* what) {
	if (!isTrue) {
		std::cerr << "FAILED: " << what << std::endl;
		std::exit(EXIT_FAILURE);
	}
}


/// @return False if files of the directory can not be watched.
bool
checkRelease(fs::path const& parent) {
	auto const disk = TestDisk{parent};
	if (disk.path.empty()) {
		return false;
	}

	auto const user		   = User{getuid(), getgid()};
	auto	   vfs		   = Vfs{user, FilePermissions{0777}};
	auto	   maybeDriver = HostFS::make(StringView{disk.path.c_str()});
	require(maybeDriver.isOk(), "make the driver");
	auto const fsId = vfs.registerFilesystem(maybeDriver.moveResult());
	require(fsId.isOk(), "register the driver");
	auto const root = vfs.mount(vfs.rootId(), "disk", *fsId);
	require(root.isOk(), "mount");
	auto const entry = vfs.lookup(*root, "file");
	require(entry.isSome(), "look the file up");
	auto const file = (*entry).nodeId;

	auto changes = 0;
	vfs.addObserver([&changes](Change const&) noexcept { changes += 1; });

	auto maybeWatch = vfs.watch(file);
	if (!maybeWatch) {
		std::cerr << parent << ": can not watch: " << maybeWatch.getError() << '\n';
		return false;
	}
	auto watch = std::optional<Vfs::Watch>{maybeWatch.moveResult()};
	require(disk.change(), "change the file");
	vfs.takeChanges();
	require(changes > 0, "a change is reported");

	failsAllocations = true;
	watch.reset();  // The driver has to find the file, and forget it
	failsAllocations = false;

	// It is really released, and can be watched again
	changes = 0;
	require(disk.change(), "change the file");
	auto const unrelated = vfs.watch(*root);  // Without any, the VFS does not ask the driver
	require(unrelated.isOk(), "watch the directory");
	vfs.takeChanges();
	require(changes == 0, "no change is reported any more");

	auto const again = vfs.watch(file);
	require(again.isOk(), "watch the file again");
	require(disk.change(), "change the file");
	vfs.takeChanges();
	require(changes > 0, "a change is reported again");

	return true;
}

}  // anonymous namespace


int
main() {
	// The handles of files differ between file systems. Those of ext4 are so short that std::string has room for them
	// without allocating, so a mistake would not be noticed there. Those of tmpfs are longer.
	for (auto const& parent : {fs::path{"/dev/shm"}, fs::temp_directory_path()}) {
		if (checkRelease(parent)) {
			return EXIT_SUCCESS;
		}
	}

	return Skipped;
}
