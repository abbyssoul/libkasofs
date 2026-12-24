/*
*  Copyright (C) Ivan Ryabov - All Rights Reserved
*
*  Unauthorized copying of this file, via any medium is strictly prohibited.
*  Proprietary and confidential.
*
*  Written by Ivan Ryabov <abbyssoul@gmail.com>
*/
/*******************************************************************************
 * KasoFS Unit Test Suit
 *	@file test/test_hostfs.cpp
 *	@brief		Test suit for KasoFS::HostFS, and for trees mounted in a VFS, which need a driver that keeps one
 ******************************************************************************/
#include "kasofs/extras/hostDriver.hpp"  // Class being tested.
#include "kasofs/extras/ramfsDriver.hpp"

#include "kasofs/vfs.hpp"

#include <solace/output_utils.hpp>
#include <solace/posixErrorDomain.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>  // posix_fadvise
#include <linux/magic.h>  // TMPFS_MAGIC
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <unistd.h>


using namespace kasofs;
using namespace Solace;

namespace fs = std::filesystem;


namespace  {

constexpr auto ReadWrite = Permissions{Permissions::READ | Permissions::WRITE};


struct HostFsTest : public ::testing::Test {

	void SetUp() override {
		auto pattern = (fs::temp_directory_path() / "kasofs-test-XXXXXX").string();
		ASSERT_NE(nullptr, mkdtemp(pattern.data()));
		base = pattern;
		disk = base / "served";
		fs::create_directory(disk);
		mountDisk();
	}

	void TearDown() override {
		vfs.reset();
		std::error_code ignored;
		fs::remove_all(base, ignored);
	}

	void mountDisk() {
		auto maybeDriver = HostFS::make(view(disk.string()));
		ASSERT_TRUE(maybeDriver.isOk());
		auto const maybeId = vfs->registerFilesystem(maybeDriver.moveResult());
		ASSERT_TRUE(maybeId.isOk());
		driverId = *maybeId;

		auto const maybeRoot = vfs->mount(vfs->rootId(), "disk", driverId);
		ASSERT_TRUE(maybeRoot.isOk());
		root = *maybeRoot;
	}

	static StringView view(std::string const& text) {
		return {text.data(), static_cast<StringView::size_type>(text.size())};
	}

	void put(char const* name, std::string const& content) const { std::ofstream{disk / name} << content; }

	std::string get(char const* name) const {
		std::ostringstream content;
		content << std::ifstream{disk / name}.rdbuf();
		return content.str();
	}

	INode::Id idOf(StringView name, INode::Id dir) {
		auto const maybeEntry = vfs->find(dir, name);
		EXPECT_TRUE(maybeEntry.isOk()) << name;
		return maybeEntry ? (*maybeEntry).nodeId : vfs->rootId();
	}

	INode::Id idOf(StringView name) { return idOf(name, root); }

	static std::string read(File& file) {
		byte buffer[256];
		file.seekRead(0, Filesystem::SeekDirection::FromStart);
		auto const count = file.read(wrapMemory(buffer));
		return count ? std::string{reinterpret_cast<char const*>(buffer), static_cast<size_t>(*count)} : "<error>";
	}

	static kasofs::Result<File::size_type> write(File& file, std::string const& data) {
		return file.write(wrapMemory(data.data(), data.size()));
	}

	/// Names in a directory, from an offset on.
	std::vector<std::string> list(INode::Id dir) {
		std::vector<std::string> names;
		EXPECT_TRUE(vfs->readDirectory(me, dir, 0, [&](Entry const& entry, INode const&, uint64) {
			names.emplace_back(entry.name.data(), entry.name.size());
			return true;
		}).isOk());
		std::sort(names.begin(), names.end());
		return names;
	}

	static size_t openDescriptors() {
		return static_cast<size_t>(std::distance(fs::directory_iterator{"/proc/self/fd"}, fs::directory_iterator{}));
	}

	User const				me{getuid(), getgid()};
	User const				other{getuid() + 1, getgid()};
	fs::path				base;
	fs::path				disk;
	std::unique_ptr<Vfs>	vfs{std::make_unique<Vfs>(me)};
	VfsId					driverId{0};
	INode::Id				root{0, 0};
};

}  // anonymous namespace


//----------------------------------------------------------------------------------------------------------------------
// Files
//----------------------------------------------------------------------------------------------------------------------

TEST_F(HostFsTest, readsAndWritesFilesOfTheHost) {
	put("notes", "hello");

	auto maybeFile = vfs->open(me, idOf("notes"), ReadWrite);
	ASSERT_TRUE(maybeFile.isOk());
	auto file = maybeFile.moveResult();
	EXPECT_EQ("hello", read(file));

	file.seekWrite(5, Filesystem::SeekDirection::FromStart);
	ASSERT_TRUE(write(file, " world").isOk());
	EXPECT_EQ("hello world", get("notes"));
	EXPECT_EQ(11U, *file.size());
	EXPECT_TRUE(file.sync().isOk());

	ASSERT_TRUE(file.truncate(2).isOk());
	EXPECT_EQ("he", get("notes"));
	ASSERT_TRUE(file.truncate(4).isOk());
	EXPECT_EQ(std::string("he\0\0", 4), get("notes"));

	put("notes", "changed by others");
	EXPECT_EQ("changed by others", read(file));
	EXPECT_EQ(17U, *file.size());
}

TEST_F(HostFsTest, sharedContentOutlivesTheFile) {
	put("notes", "hello");
	auto maybeFile = vfs->open(me, idOf("notes"), ReadWrite);
	ASSERT_TRUE(maybeFile.isOk());
	auto maybeContent = maybeFile.unwrap().share(Permissions::WRITE);
	ASSERT_TRUE(maybeContent.isOk());
	auto content = maybeContent.moveResult();
	ASSERT_TRUE(content != nullptr);

	{ auto const closed = maybeFile.moveResult(); }
	vfs.reset();
	fs::remove(disk / "notes");
	auto const descriptors = openDescriptors();

	std::thread{[&]() {
		EXPECT_EQ(3U, *content->write(4, StringView{"p!!"}.view()));
		EXPECT_TRUE(content->sync().isOk());
		byte buffer[16];
		EXPECT_EQ(7U, *content->read(0, wrapMemory(buffer)));
		EXPECT_EQ("hellp!!", std::string(reinterpret_cast<char const*>(buffer), 7));
		EXPECT_EQ(0U, *content->read(7, wrapMemory(buffer)));
		EXPECT_TRUE(content->read(~uint64{0}, wrapMemory(buffer)).isError());
		EXPECT_TRUE(content->write(~uint64{0}, StringView{"x"}.view()).isError());
	}}.join();

	content.reset();
	EXPECT_EQ(descriptors - 1, openDescriptors());
}

TEST_F(HostFsTest, sharingNeedsTheModeOfTheFile) {
	put("notes", "hello");
	auto reader = vfs->open(me, idOf("notes"), Permissions::READ);
	ASSERT_TRUE(reader.isOk());
	EXPECT_TRUE((*reader).share(Permissions::READ).isOk());
	EXPECT_TRUE((*reader).share(Permissions::WRITE).isError());

	auto writer = vfs->open(me, idOf("notes"), Permissions::WRITE);
	ASSERT_TRUE(writer.isOk());
	EXPECT_TRUE((*writer).share(Permissions::WRITE).isOk());
	EXPECT_TRUE((*writer).share(Permissions::READ).isError());
	byte buffer[4];
	EXPECT_TRUE((*writer).readAtOnce(0, wrapMemory(buffer)).isError());
}

/// How many pages of a part of a file still have to be put on the disk, and nobody has begun to. None if not known.
static std::optional<uint64>
countDirtyPages(fs::path const& path, uint64 offset, uint64 size) {
	struct { uint64 offset, size; } const range{offset, size};
	struct { uint64 cached, dirty, inWriteback, evicted, recentlyEvicted; } pages{};
	constexpr int CacheStat = 451;  // Since Linux 6.5, and not in every C library
	struct statfs system{};
	auto const fd = ::open(path.c_str(), O_RDONLY);
	auto const isKnown = fstatfs(fd, &system) == 0 && system.f_type != TMPFS_MAGIC
			&& syscall(CacheStat, fd, &range, &pages, 0) == 0;
	::close(fd);
	return isKnown ? std::optional<uint64>{pages.dirty} : std::nullopt;
}

TEST_F(HostFsTest, largeWritesGoToTheDiskSoon) {
	constexpr size_t Block = 1024 * 1024;
	put("large", "");
	auto maybeFile = vfs->open(me, idOf("large"), Permissions::WRITE);
	ASSERT_TRUE(maybeFile.isOk());
	auto maybeContent = (*maybeFile).share(Permissions::WRITE);
	ASSERT_TRUE(maybeContent.isOk());

	auto const text = std::string(Block, 'x');
	for (size_t i = 0; i < 24; ++i) {
		auto const written = (**maybeContent).write(i * Block, wrapMemory(text.data(), text.size()));
		ASSERT_TRUE(written.isOk());
		EXPECT_EQ(Block, *written);
	}
	// Small ones are not worth it: the kernel does better with many of them together
	auto const small = (**maybeContent).write(30 * Block, wrapMemory(text.data(), 5000));
	ASSERT_TRUE(small.isOk());

	auto const later = countDirtyPages(disk / "large", 8 * Block, 16 * Block);
	if (!later) {
		GTEST_SKIP() << "The files are not on a disk, or the kernel does not tell";
	}
	EXPECT_EQ(0U, *later);
	EXPECT_LT(0U, *countDirtyPages(disk / "large", 0, 8 * Block));
	EXPECT_LT(0U, *countDirtyPages(disk / "large", 30 * Block, 5000));
	EXPECT_TRUE((**maybeContent).sync().isOk());
	EXPECT_EQ(0U, *countDirtyPages(disk / "large", 0, 31 * Block));
	EXPECT_EQ(24 * Block, get("large").find('\0'));
}

TEST_F(HostFsTest, readsAtOnceWhatIsInMemory) {
	put("notes", "hello");  // Just written, so in the cache of the kernel
	auto file = vfs->open(me, idOf("notes"), Permissions::READ);
	ASSERT_TRUE(file.isOk());

	byte buffer[16];
	auto const all = (*file).readAtOnce(1, wrapMemory(buffer));
	ASSERT_TRUE(all.isOk());
	if ((*all).isNone()) {
		GTEST_SKIP() << "Not supported by the C library or the file system";
	}
	EXPECT_EQ(4U, **all);
	EXPECT_EQ("ello", std::string(reinterpret_cast<char const*>(buffer), 4));
	EXPECT_EQ("hello", read(*file));  // The read offset has not moved

	auto const atEnd = (*file).readAtOnce(5, wrapMemory(buffer));
	ASSERT_TRUE(atEnd.isOk());
	EXPECT_EQ(0U, **atEnd);
	EXPECT_TRUE((*file).readAtOnce(~uint64{0}, wrapMemory(buffer)).isError());
}

TEST_F(HostFsTest, readsAtOnceAllOrNothing) {
	constexpr size_t Half = 4 * 1024 * 1024;
	put("big", std::string(2 * Half, 'x'));
	auto const path = (disk / "big").string();
	auto const fd = ::open(path.c_str(), O_RDONLY);
	ASSERT_LE(0, fd);
	EXPECT_EQ(0, fsync(fd));
	EXPECT_EQ(0, posix_fadvise(fd, Half, Half, POSIX_FADV_DONTNEED));  // Only the first half stays in memory
	::close(fd);

	auto file = vfs->open(me, idOf("big"), Permissions::READ);
	ASSERT_TRUE(file.isOk());
	auto buffer = std::vector<byte>(2 * Half);
	auto const all = (*file).readAtOnce(0, wrapMemory(buffer.data(), buffer.size()));
	ASSERT_TRUE(all.isOk());
	EXPECT_TRUE((*all).isNone() || **all == buffer.size());  // Less would look like the end of the file
}

/// A pipe that holds as much as asked for, or a bit more.
struct Pipe {
	explicit Pipe(int capacity) {
		EXPECT_EQ(0, pipe2(ends, O_CLOEXEC));
		EXPECT_LE(capacity, fcntl(ends[1], F_SETPIPE_SZ, capacity));
	}

	~Pipe() {
		::close(ends[0]);
		::close(ends[1]);
	}

	std::string take(size_t size) const {
		auto text = std::string(size, '\0');
		auto const count = ::read(ends[0], text.data(), text.size());
		return text.substr(0, static_cast<size_t>(std::max<ssize_t>(0, count)));
	}

	int ends[2]{-1, -1};
};


TEST_F(HostFsTest, splicesIntoAPipe) {
	put("notes", "hello");
	auto file = vfs->open(me, idOf("notes"), Permissions::READ);
	ASSERT_TRUE(file.isOk());
	auto maybeContent = (*file).share(Permissions::READ);
	ASSERT_TRUE(maybeContent.isOk());
	auto& content = **maybeContent;

	auto const pipe = Pipe{64 * 1024};
	auto const some = content.splice(1, 3, pipe.ends[1]);
	ASSERT_TRUE(some.isOk());
	ASSERT_TRUE((*some).isSome());
	EXPECT_EQ(3U, **some);
	EXPECT_EQ("ell", pipe.take(16));

	auto const rest = content.splice(3, 1024 * 1024, pipe.ends[1]);  // More than there is
	ASSERT_TRUE(rest.isOk());
	EXPECT_EQ(2U, **rest);
	EXPECT_EQ("lo", pipe.take(16));

	auto const past = content.splice(100, 5, pipe.ends[1]);
	ASSERT_TRUE(past.isOk());
	EXPECT_EQ(0U, **past);
	EXPECT_TRUE(content.splice(~uint64{0}, 1, pipe.ends[1]).isError());
}

TEST_F(HostFsTest, splicesNoMoreThanThePipeHolds) {
	constexpr size_t Capacity = 64 * 1024;
	auto text = std::string(4 * Capacity, '\0');
	for (size_t i = 0; i < text.size(); ++i) {
		text[i] = static_cast<char>('a' + (i / 7) % 26);
	}
	put("big", text);
	auto file = vfs->open(me, idOf("big"), Permissions::READ);
	ASSERT_TRUE(file.isOk());
	auto maybeContent = (*file).share(Permissions::READ);
	ASSERT_TRUE(maybeContent.isOk());

	auto const pipe = Pipe{Capacity};
	constexpr size_t Offset = 1001;  // A page that is used in part takes as much space as a whole one
	auto const moved = (**maybeContent).splice(Offset, text.size() - Offset, pipe.ends[1]);
	ASSERT_TRUE(moved.isOk());
	auto const size = **moved;
	EXPECT_LT(0U, size);
	EXPECT_GE(Capacity, size);

	auto const more = (**maybeContent).splice(0, 1, pipe.ends[1]);  // Full: must not wait
	ASSERT_TRUE(more.isOk());
	EXPECT_TRUE((*more).isNone());

	std::string taken;
	while (taken.size() < size) {
		auto const part = pipe.take(size - taken.size());
		ASSERT_FALSE(part.empty());
		taken += part;
	}
	EXPECT_EQ(text.substr(Offset, size), taken);
}

TEST_F(HostFsTest, splicedDataKeepsItsSizeWhenTheFileIsTruncated) {
	put("notes", std::string(10000, 'x'));
	auto file = vfs->open(me, idOf("notes"), ReadWrite);
	ASSERT_TRUE(file.isOk());
	auto maybeContent = (*file).share(Permissions::READ);
	ASSERT_TRUE(maybeContent.isOk());

	auto const pipe = Pipe{64 * 1024};
	ASSERT_EQ(10000U, **(**maybeContent).splice(0, 10000, pipe.ends[1]));
	ASSERT_TRUE((*file).truncate(0).isOk());
	EXPECT_EQ(10000U, pipe.take(20000).size());
}

TEST_F(HostFsTest, otherFileSystemsAreHidden) {
	auto maybeDriver = HostFS::make("/");
	ASSERT_TRUE(maybeDriver.isOk());
	auto const id = vfs->registerFilesystem(maybeDriver.moveResult());
	ASSERT_TRUE(id.isOk());
	auto const top = vfs->mount(vfs->rootId(), "top", *id);
	ASSERT_TRUE(top.isOk());

	auto const names = list(*top);
	EXPECT_EQ(1, std::count(names.begin(), names.end(), "etc"));
	EXPECT_EQ(0, std::count(names.begin(), names.end(), "proc"));  // Always mounted: the driver needs it
	EXPECT_TRUE(vfs->lookup(*top, "etc").isSome());
	EXPECT_TRUE(vfs->lookup(*top, "proc").isNone());
}

TEST_F(HostFsTest, versionChangesWithTheContent) {
	put("notes", "one");
	auto const id = idOf("notes");
	auto const before = (*vfs->nodeById(id)).version;
	EXPECT_EQ(before, (*vfs->nodeById(id)).version);

	put("notes", "other");
	EXPECT_NE(before, (*vfs->nodeById(id)).version);
}

TEST_F(HostFsTest, openChecksTheMode) {
	put("notes", "text");
	auto maybeFile = vfs->open(me, idOf("notes"), Permissions::READ);
	ASSERT_TRUE(maybeFile.isOk());
	EXPECT_TRUE(write(*maybeFile, "x").isError());
	EXPECT_EQ("text", get("notes"));

	// The kernel has the last word
	if (getuid() != 0) {
		ASSERT_EQ(0, chmod((disk / "notes").c_str(), 0));
		EXPECT_TRUE(vfs->open(me, idOf("notes"), Permissions::READ).isError());
	}
}

TEST_F(HostFsTest, createsFiles) {
	auto maybeFile = vfs->createFile(root, "new", me, FilePermissions{0400}, ReadWrite);  // As git makes its objects
	ASSERT_TRUE(maybeFile.isOk());
	EXPECT_TRUE(write(*maybeFile, "data").isOk());
	EXPECT_EQ("data", get("new"));
	EXPECT_EQ(0400U, fs::status(disk / "new").permissions() == fs::perms::owner_read ? 0400U : 0U);
	EXPECT_EQ(idOf("new"), (*maybeFile).nodeId());

	EXPECT_EQ(makeError(GenericError::EXIST, ""), vfs->createFile(root, "new", me, {0600}, ReadWrite).getError());
	EXPECT_EQ("data", get("new"));
}

TEST_F(HostFsTest, aRemovedFileStaysUsableWhileOpen) {
	put("notes", "text");
	auto const id = idOf("notes");
	auto maybeFile = vfs->open(me, id, ReadWrite);
	ASSERT_TRUE(maybeFile.isOk());

	ASSERT_TRUE(vfs->unlink(me, root, "notes").isOk());
	EXPECT_FALSE(fs::exists(disk / "notes"));
	EXPECT_TRUE(vfs->nodeById(id).isNone());
	EXPECT_EQ("text", read(*maybeFile));
	EXPECT_EQ(0U, (*(*maybeFile).stat()).nLinks);

	put("notes", "another");
	EXPECT_FALSE(id == idOf("notes"));
	EXPECT_EQ("text", read(*maybeFile));
}

TEST_F(HostFsTest, hugeOffsetsAreRefused) {
	put("notes", "text");
	auto maybeFile = vfs->open(me, idOf("notes"), ReadWrite);
	ASSERT_TRUE(maybeFile.isOk());
	EXPECT_TRUE((*maybeFile).seekRead(uint64{1} << 63, Filesystem::SeekDirection::FromStart).isError());
	EXPECT_TRUE((*maybeFile).truncate(uint64{1} << 63).isError());
	EXPECT_EQ("text", get("notes"));
}

TEST_F(HostFsTest, changesPermissionsAndTimes) {
	put("notes", "text");
	auto const id = idOf("notes");
	auto wanted = *vfs->nodeById(id);
	wanted.permissions = FilePermissions{0640};
	wanted.mtime = 1000000000;
	wanted.mtimeNsec = 123456789;
	ASSERT_TRUE(vfs->updateNode(id, wanted).isOk());

	struct stat stats;
	ASSERT_EQ(0, stat((disk / "notes").c_str(), &stats));
	EXPECT_EQ(0640U, stats.st_mode & 07777);
	EXPECT_EQ(1000000000, stats.st_mtim.tv_sec);
	EXPECT_EQ(123456789, stats.st_mtim.tv_nsec);

	wanted.owner.uid += 1;
	EXPECT_TRUE(vfs->updateNode(id, wanted).isError());
}


//----------------------------------------------------------------------------------------------------------------------
// Directories
//----------------------------------------------------------------------------------------------------------------------

TEST_F(HostFsTest, walksDirectories) {
	fs::create_directories(disk / "a" / "b");
	put("a/b/c", "deep");

	StringView const down[] = {"disk", "a", "b", "c"};
	auto const maybeEntry = vfs->walk(me, vfs->rootId(), down, [](Entry const&, INode const&) {});
	ASSERT_TRUE(maybeEntry.isOk());
	EXPECT_EQ(4U, (*vfs->nodeById((*maybeEntry).nodeId)).dataSize);

	auto const b = idOf("b", idOf("a"));
	StringView const up[] = {"..", "..", "..", ".."};
	auto const maybeTop = vfs->walk(me, b, up, [](Entry const&, INode const&) {});
	ASSERT_TRUE(maybeTop.isOk());
	EXPECT_EQ(vfs->rootId(), (*maybeTop).nodeId);

	StringView const missing[] = {"nothing"};
	EXPECT_TRUE(vfs->walk(me, root, missing, [](Entry const&, INode const&) {}).isError());
}

TEST_F(HostFsTest, changesDirectories) {
	auto const maybeDir = vfs->createDirectory(root, "dir", me, FilePermissions{0750});
	ASSERT_TRUE(maybeDir.isOk());
	EXPECT_TRUE(isDirectory(*vfs->nodeById(*maybeDir)));
	EXPECT_TRUE(fs::is_directory(disk / "dir"));
	EXPECT_TRUE(vfs->createDirectory(root, "dir", me).isError());

	ASSERT_TRUE(vfs->createFile(*maybeDir, "file", me, {0600}, ReadWrite).isOk());
	EXPECT_EQ(std::vector<std::string>{"file"}, list(*maybeDir));
	EXPECT_EQ(makeError(SystemErrors::NOTEMPTY, ""), vfs->unlink(me, root, "dir").getError());

	ASSERT_TRUE(vfs->unlink(me, *maybeDir, "file").isOk());
	ASSERT_TRUE(vfs->unlink(me, root, "dir").isOk());
	EXPECT_FALSE(fs::exists(disk / "dir"));
	EXPECT_TRUE(list(root).empty());
}

TEST_F(HostFsTest, aListingCanBeResumedWhileEntriesAreRemoved) {
	constexpr size_t Count = 1000;
	for (size_t i = 0; i < Count; ++i) {
		put(("file" + std::to_string(i)).c_str(), "");
	}

	// As 'rm -r' does it, with a small buffer
	size_t removed = 0;
	for (uint64 offset = 0, last = 1; last != offset; ) {
		last = offset;
		std::vector<std::string> names;
		ASSERT_TRUE(vfs->readDirectory(me, root, offset, [&](Entry const& entry, INode const&, uint64 next) {
			names.emplace_back(entry.name.data(), entry.name.size());
			offset = next;
			return names.size() < 10;
		}).isOk());
		for (auto const& name : names) {
			ASSERT_TRUE(vfs->unlink(me, root, view(name)).isOk());
			removed += 1;
		}
	}
	EXPECT_EQ(Count, removed);
	EXPECT_TRUE(fs::is_empty(disk));
}

TEST_F(HostFsTest, renamesAndMoves) {
	fs::create_directory(disk / "dir");
	put("one", "1");
	put("two", "2");
	auto const dir = idOf("dir");
	auto const hold = vfs->hold(dir);
	auto const link = *vfs->find(root, "one");

	EXPECT_EQ(makeError(GenericError::EXIST, ""), vfs->rename(me, root, "one", "two").getError());
	ASSERT_TRUE(vfs->rename(me, root, "one", "three").isOk());
	EXPECT_EQ("1", get("three"));
	EXPECT_TRUE((*vfs->entryByLink(root, link.linkId)).name.equals("three"));

	ASSERT_TRUE(vfs->rename(me, root, "three", "two", Vfs::RenameMode::Replace).isOk());
	EXPECT_EQ("1", get("two"));

	ASSERT_TRUE(vfs->move(me, root, "two", dir, "moved").isOk());
	EXPECT_EQ("1", get("dir/moved"));
	EXPECT_EQ(link.nodeId, idOf("moved", dir));

	ASSERT_TRUE(vfs->createDirectory(root, "sub", me).isOk());
	ASSERT_TRUE(vfs->move(me, root, "sub", dir, "sub").isOk());
	EXPECT_EQ(dir, *vfs->parentOf(idOf("sub", dir)));
	EXPECT_TRUE(vfs->move(me, root, "dir", idOf("sub", dir), "loop").isError());

	EXPECT_EQ(makeError(GenericError::XDEV, ""), vfs->move(me, dir, "moved", vfs->rootId(), "moved").getError());
}

TEST_F(HostFsTest, hardLinksAreOneNode) {
	put("one", "1");
	ASSERT_TRUE(vfs->link(me, "two", root, idOf("one")).isOk());
	EXPECT_EQ(idOf("one"), idOf("two"));
	EXPECT_EQ(2U, (*vfs->nodeById(idOf("one"))).nLinks);
	EXPECT_NE((*vfs->find(root, "one")).linkId, (*vfs->find(root, "two")).linkId);

	fs::create_directory(disk / "dir");
	EXPECT_TRUE(vfs->link(me, "dir2", root, idOf("dir")).isError());
}


//----------------------------------------------------------------------------------------------------------------------
// What can be reached
//----------------------------------------------------------------------------------------------------------------------

TEST_F(HostFsTest, symbolicLinksAreNotFollowed) {
	fs::create_directory(base / "secret");
	std::ofstream{base / "secret" / "key"} << "secret";
	fs::create_symlink(base / "secret", disk / "toDir");
	fs::create_symlink(base / "secret" / "key", disk / "toFile");

	auto const id = idOf("toFile");
	EXPECT_EQ(NodeKind::Symlink, (*vfs->nodeById(id)).kind);
	EXPECT_TRUE(vfs->open(me, id, Permissions::READ).isError());
	EXPECT_TRUE(vfs->find(idOf("toDir"), "key").isError());
	EXPECT_TRUE(vfs->createFile(idOf("toDir"), "new", me, {0600}, ReadWrite).isError());
	EXPECT_TRUE(vfs->createFile(root, "toFile", me, {0600}, ReadWrite).isError());

	auto wanted = *vfs->nodeById(id);
	wanted.permissions = FilePermissions{0};
	EXPECT_TRUE(vfs->updateNode(id, wanted).isError());
	EXPECT_NE(fs::perms::none, fs::status(base / "secret" / "key").permissions());

	byte target[256];
	auto const length = vfs->readSymlink(id, wrapMemory(target));
	ASSERT_TRUE(length.isOk());
	EXPECT_EQ((base / "secret" / "key").string(), std::string(reinterpret_cast<char const*>(target), *length));
	EXPECT_TRUE(vfs->readSymlink(id, wrapMemory(target).slice(0, 4)).isError());

	ASSERT_TRUE(vfs->createSymlink(root, "mine", "../anywhere", me).isOk());
	EXPECT_EQ("../anywhere", fs::read_symlink(disk / "mine"));
	ASSERT_TRUE(vfs->unlink(me, root, "toDir").isOk());
	EXPECT_TRUE(fs::exists(base / "secret" / "key"));
}

TEST_F(HostFsTest, namesAreSingleElements) {
	std::ofstream{base / "outside"} << "secret";
	fs::create_directory(disk / "dir");
	for (auto const* name : {"", ".", "..", "../outside", "dir/x", "/etc"}) {
		EXPECT_TRUE(vfs->find(root, name).isError()) << name;
		EXPECT_TRUE(vfs->createFile(root, name, me, {0600}, ReadWrite).isError()) << name;
		EXPECT_TRUE(vfs->createDirectory(root, name, me).isError()) << name;
		EXPECT_TRUE(vfs->createSymlink(root, name, "x", me).isError()) << name;
		EXPECT_TRUE(vfs->unlink(me, root, name).isError()) << name;
		EXPECT_TRUE(vfs->rename(me, root, "dir", name).isError()) << name;
		EXPECT_TRUE(vfs->rename(me, root, name, "new").isError()) << name;
	}
	EXPECT_TRUE(fs::exists(base / "outside"));
	EXPECT_TRUE(vfs->find(root, StringView{"dir\0x", 5}).isError());
}

TEST_F(HostFsTest, onlyTheOwnUserHasAccess) {
	put("notes", "text");
	ASSERT_EQ(0, chmod((disk / "notes").c_str(), 0666));
	ASSERT_EQ(0, chmod(disk.c_str(), 0777));

	StringView const path[] = {"notes"};
	EXPECT_TRUE(vfs->walk(other, root, path, [](Entry const&, INode const&) {}).isError());
	EXPECT_TRUE(vfs->open(other, idOf("notes"), Permissions::READ).isError());
	EXPECT_TRUE(vfs->readDirectory(other, root, 0, [](Entry const&, INode const&, uint64) { return true; }).isError());
	EXPECT_TRUE(vfs->createFile(root, "new", other, {0600}, ReadWrite).isError());
	EXPECT_TRUE(vfs->createDirectory(root, "new", other).isError());
	EXPECT_TRUE(vfs->createSymlink(root, "new", "x", other).isError());
	EXPECT_TRUE(vfs->link(other, "new", root, idOf("notes")).isError());
	EXPECT_TRUE(vfs->rename(other, root, "notes", "new").isError());
	EXPECT_TRUE(vfs->unlink(other, root, "notes").isError());
	EXPECT_EQ(std::vector<std::string>{"notes"}, list(root));
}

TEST_F(HostFsTest, specialFilesCanNotBeOpened) {
	ASSERT_EQ(0, mkfifo((disk / "pipe").c_str(), 0600));
	EXPECT_EQ(std::vector<std::string>{"pipe"}, list(root));
	EXPECT_EQ(NodeKind::Special, (*vfs->nodeById(idOf("pipe"))).kind);
	EXPECT_TRUE(vfs->open(me, idOf("pipe"), Permissions::READ).isError());
	EXPECT_TRUE(vfs->unlink(me, root, "pipe").isOk());
}


//----------------------------------------------------------------------------------------------------------------------
// Changes by others
//----------------------------------------------------------------------------------------------------------------------

TEST_F(HostFsTest, aNodeStaysTheSameFile) {
	put("notes", "text");
	auto const link = *vfs->find(root, "notes");
	auto const hold = vfs->hold(link.nodeId);

	fs::rename(disk / "notes", disk / "renamed");
	put("notes", "an impostor");
	EXPECT_EQ(4U, (*vfs->nodeById(link.nodeId)).dataSize);
	EXPECT_TRUE(vfs->entryByLink(root, link.linkId).isNone());  // So that not the other file is removed
	EXPECT_FALSE(link.nodeId == idOf("notes"));
	EXPECT_EQ(link.nodeId, idOf("renamed"));
}

TEST_F(HostFsTest, directoriesThatOthersSwapMakeNoCycle) {
	fs::create_directories(disk / "a" / "b");
	auto const a = idOf("a");
	auto const b = idOf("b", a);
	auto const holdA = vfs->hold(a);
	auto const holdB = vfs->hold(b);

	fs::rename(disk / "a" / "b", disk / "b");
	fs::rename(disk / "a", disk / "b" / "a");
	EXPECT_EQ(a, idOf("a", b));  // Looked up from b, which was last seen in a
	EXPECT_EQ(b, *vfs->parentOf(a));
	EXPECT_TRUE(vfs->parentOf(b).isNone());

	EXPECT_EQ(b, idOf("b"));
	EXPECT_EQ(root, *vfs->parentOf(b));
}


//----------------------------------------------------------------------------------------------------------------------
// Resources
//----------------------------------------------------------------------------------------------------------------------

TEST_F(HostFsTest, nodesThatNothingUsesAreClosed) {
	constexpr size_t Count = 2000;
	for (size_t i = 0; i < Count; ++i) {
		put(("file" + std::to_string(i)).c_str(), "");
	}
	fs::create_directory(disk / "dir");
	put("dir/kept", "text");

	auto const before = openDescriptors();
	{
		auto const kept = idOf("kept", idOf("dir"));
		auto const hold = vfs->hold(kept);
		auto const forgotten = idOf("file0");
		for (int round = 0; round < 2; ++round) {
			for (size_t i = 0; i < Count; ++i) {
				idOf(view("file" + std::to_string(i)));
			}
		}
		EXPECT_LT(openDescriptors(), before + 200);
		EXPECT_EQ(4U, (*vfs->nodeById(kept)).dataSize);
		EXPECT_TRUE(vfs->nodeById(forgotten).isNone());  // And its id does not come to mean another file
	}

	vfs.reset();
	EXPECT_LT(openDescriptors(), before);
}

TEST_F(HostFsTest, attributesHaveACapacity) {
	EXPECT_LT(0U, (*vfs->space(root)).blocks);
	EXPECT_TRUE(vfs->space(vfs->rootId()).isError());
}


//----------------------------------------------------------------------------------------------------------------------
// Mounting
//----------------------------------------------------------------------------------------------------------------------

TEST_F(HostFsTest, aMountedTreeStays) {
	EXPECT_EQ(std::vector<std::string>{"disk"}, list(vfs->rootId()));
	EXPECT_EQ(makeError(GenericError::BUSY, ""), vfs->unlink(me, vfs->rootId(), "disk").getError());
	EXPECT_EQ(makeError(GenericError::BUSY, ""), vfs->unregisterFileSystem(driverId).getError());
	ASSERT_TRUE(vfs->createDirectory(vfs->rootId(), "empty", me).isOk());
	EXPECT_TRUE(vfs->rename(me, vfs->rootId(), "empty", "disk", Vfs::RenameMode::Replace).isError());
	EXPECT_TRUE(vfs->mount(vfs->rootId(), "again", driverId).isError());

	ASSERT_TRUE(vfs->rename(me, vfs->rootId(), "disk", "renamed").isOk());
	EXPECT_EQ(root, idOf("renamed", vfs->rootId()));
}

TEST_F(HostFsTest, onlyTreesCanBeMounted) {
	auto const ramFs = vfs->registerFilesystem<RamFS>(100);
	EXPECT_TRUE(vfs->mount(vfs->rootId(), "ram", *ramFs).isError());
	EXPECT_TRUE(vfs->mount(vfs->rootId(), "ram", 100).isError());
	EXPECT_TRUE(vfs->mknode(root, "file", *ramFs, RamFS::kNodeType, me).isError());
	EXPECT_TRUE(vfs->createFile(vfs->rootId(), "file", me, {0600}, ReadWrite).isError());
}

TEST_F(HostFsTest, needsADirectory) {
	put("notes", "text");
	EXPECT_TRUE(HostFS::make(view((disk / "notes").string())).isError());
	EXPECT_TRUE(HostFS::make(view((disk / "missing").string())).isError());
}

TEST_F(HostFsTest, theVfsCanBeMoved) {
	put("notes", "text");
	auto moved = Vfs{mv(*vfs)};
	EXPECT_TRUE(moved.find(root, "notes").isOk());
}
