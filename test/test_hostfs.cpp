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
#include <cstdlib>  // system
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>  // posix_fadvise
#include <linux/magic.h>  // TMPFS_MAGIC
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <sys/wait.h>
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

	void mountDisk(HostFS::Closer closer = {}) {
		auto maybeDriver = HostFS::make(view(disk.string()), mv(closer));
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

/// A tree of the host that counts what it is asked, and lets a test do something meanwhile.
struct WatchedTree final : public TreeFilesystem {
	struct Calls {
		int						stats{0};
		int						lookups{0};
		std::function<void()>	afterStat{};
	};

	WatchedTree(std::unique_ptr<HostFS> tree, Calls& count)
		: host{mv(tree)}
		, calls{count}
	{}

	auto stat(INode const& node) noexcept -> kasofs::Result<INode> override {
		calls.stats += 1;
		auto result = host->stat(node);
		if (calls.afterStat) {
			calls.afterStat();
		}
		return result;
	}

	auto lookup(INode const& dir, StringView name) -> kasofs::Result<INode> override {
		calls.lookups += 1;
		return host->lookup(dir, name);
	}

	auto describe(INode const& dir, StringView name) -> kasofs::Result<INode> override {
		return host->describe(dir, name);
	}
	auto root() -> kasofs::Result<INode> override { return host->root(); }
	bool userCan(User user, INode const& node, Permissions op) const noexcept override {
		return host->userCan(user, node, op);
	}
	auto createFile(INode const& dir, StringView name, FilePermissions perms, Permissions op)
		-> kasofs::Result<NewFile> override { return host->createFile(dir, name, perms, op); }
	auto createDirectory(INode const& dir, StringView name, FilePermissions perms) -> kasofs::Result<INode> override {
		return host->createDirectory(dir, name, perms);
	}
	auto createSymlink(INode const& dir, StringView name, StringView target) -> kasofs::Result<INode> override {
		return host->createSymlink(dir, name, target);
	}
	auto readSymlink(INode const& node, MutableMemoryView dest) -> kasofs::Result<size_type> override {
		return host->readSymlink(node, dest);
	}
	auto link(INode const& dir, StringView name, INode const& target) -> kasofs::Result<void> override {
		return host->link(dir, name, target);
	}
	auto remove(INode const& dir, StringView name) -> kasofs::Result<void> override { return host->remove(dir, name); }
	auto rename(INode const& fromDir, StringView from, INode const& toDir, StringView to, bool replaces)
		-> kasofs::Result<void> override { return host->rename(fromDir, from, toDir, to, replaces); }
	auto setAttributes(INode const& node, INode const& wanted) -> kasofs::Result<void> override {
		return host->setAttributes(node, wanted);
	}
	auto readDirectory(INode const& dir, uint64 offset, EntryDetail detail, EntryVisitor const& visitor)
		-> kasofs::Result<void> override { return host->readDirectory(dir, offset, detail, visitor); }
	auto space(INode const& node) -> kasofs::Result<Space> override { return host->space(node); }

	FilePermissions defaultFilePermissions(NodeType type) const noexcept override {
		return host->defaultFilePermissions(type);
	}
	auto createNode(NodeType type, User owner, FilePermissions perms) -> kasofs::Result<INode> override {
		return host->createNode(type, owner, perms);
	}
	auto destroyNode(INode& node) -> kasofs::Result<void> override { return host->destroyNode(node); }
	auto open(INode& node, Permissions op) -> kasofs::Result<OpenFID> override { return host->open(node, op); }
	auto read(OpenFID fid, INode& node, size_type offset, MutableMemoryView dest) -> kasofs::Result<size_type> override {
		return host->read(fid, node, offset, dest);
	}
	auto write(OpenFID fid, INode& node, size_type offset, MemoryView src) -> kasofs::Result<size_type> override {
		return host->write(fid, node, offset, src);
	}
	auto seek(OpenFID fid, INode& node, size_type offset, SeekDirection direction)
		-> kasofs::Result<size_type> override {
		return host->seek(fid, node, offset, direction);
	}
	auto close(OpenFID fid, INode& node) -> kasofs::Result<void> override { return host->close(fid, node); }

	std::unique_ptr<HostFS>	host;
	Calls&					calls;
};


struct WatchedTreeTest : public HostFsTest {

	void SetUp() override {
		HostFsTest::SetUp();
		auto maybeDriver = HostFS::make(view(disk.string()));
		ASSERT_TRUE(maybeDriver.isOk());
		auto const id = vfs->registerFilesystem(std::make_unique<WatchedTree>(maybeDriver.moveResult(), calls));
		ASSERT_TRUE(id.isOk());
		auto const mounted = vfs->mount(vfs->rootId(), "watched", *id);
		ASSERT_TRUE(mounted.isOk());
		root = *mounted;
	}

	WatchedTree::Calls	calls;
};


TEST_F(WatchedTreeTest, aDirectoryCanVanishDuringAnyOperation) {
	put("file", "text");
	auto const file = idOf("file");
	auto const hold = vfs->hold(file);
	auto const inVanishing = [&](auto&& operation) {
		calls.afterStat = {};
		fs::create_directory(disk / "dir");
		auto const dir = idOf("dir");
		// Others remove it right after it was looked at
		calls.afterStat = [this]() { fs::remove_all(disk / "dir"); };
		EXPECT_FALSE(operation(dir));
		EXPECT_FALSE(fs::exists(disk / "dir"));
	};

	inVanishing([&](INode::Id dir) { return vfs->link(me, "other", dir, file).isOk(); });
	inVanishing([&](INode::Id dir) { return vfs->unlink(me, dir, "file").isOk(); });
	inVanishing([&](INode::Id dir) { return vfs->createDirectory(dir, "new", me).isOk(); });
	inVanishing([&](INode::Id dir) {
		return vfs->createFile(dir, "new", me, FilePermissions{0600}, Permissions::WRITE).isOk();
	});
	inVanishing([&](INode::Id dir) { return vfs->createSymlink(dir, "new", "target", me).isOk(); });
	inVanishing([&](INode::Id dir) { return vfs->move(me, dir, "a", root, "b").isOk(); });
	inVanishing([&](INode::Id dir) {
		auto count = 0;
		(void)vfs->readDirectory(me, dir, 0, [&](Entry const&, INode const&, uint64) noexcept { return ++count > 0; });
		return count > 0;
	});
}

TEST_F(WatchedTreeTest, theDriverIsAskedNoMoreThanNeeded) {
	put("file", "text");
	auto const file = idOf("file");
	auto const hold = vfs->hold(file);

	calls = {};
	StringView const path[] = {"file"};
	auto walked = 0;
	auto const step = vfs->walk(me, root, path, [&](Entry const& entry, INode const& node) {
		walked += 1;
		EXPECT_EQ(file, entry.nodeId);
		EXPECT_EQ(4U, node.dataSize);
	});
	EXPECT_TRUE(step.isOk());
	EXPECT_EQ(1, walked);
	EXPECT_EQ(1, calls.stats);  // Of the directory that the walk starts from
	EXPECT_EQ(0, calls.lookups);  // The file has a node

	{
		auto maybeFile = vfs->open(me, file, ReadWrite);
		ASSERT_TRUE(maybeFile.isOk());
		calls = {};
		EXPECT_EQ("text", read(*maybeFile));
		EXPECT_TRUE((*maybeFile).write(StringView{"more"}.view()).isOk());
		EXPECT_EQ(0, calls.stats);

		// But attributes are always those of now
		put("file", "longer text");
		EXPECT_EQ(11U, (*(*maybeFile).stat()).dataSize);
	}
	EXPECT_EQ(1, calls.stats);
}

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

TEST_F(HostFsTest, sharedContentTellsItsDescriptor) {
	put("notes", "hello");
	auto maybeFile = vfs->open(me, idOf("notes"), Permissions::READ);
	ASSERT_TRUE(maybeFile.isOk());
	auto const content = (*maybeFile).share(Permissions::READ);
	ASSERT_TRUE(content.isOk());

	char buffer[3];
	ASSERT_EQ(3, ::pread((*content)->descriptor(), buffer, sizeof(buffer), 2));
	EXPECT_EQ("llo", std::string(buffer, sizeof(buffer)));
}

TEST_F(HostFsTest, contentOfOtherDriversHasNoDescriptor) {
	struct Content final : public SharedContent {
		kasofs::Result<size_type> read(size_type, MutableMemoryView) override { return Ok(size_type{0}); }
		kasofs::Result<size_type> write(size_type, MemoryView) override { return Ok(size_type{0}); }
		kasofs::Result<void> sync() override { return Ok(); }
	};
	EXPECT_EQ(-1, Content{}.descriptor());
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

TEST_F(HostFsTest, usingOneFileOftenForgetsNoOthers) {
	put("often", "");
	put("once", "");
	auto const once = idOf("once");
	for (int i = 0; i < 1000; ++i) {
		idOf("often");
	}
	EXPECT_TRUE(vfs->nodeById(once).isSome());
	EXPECT_EQ(once, idOf("once"));
}

TEST_F(HostFsTest, theOldestUnusedNodeIsForgottenFirst) {
	constexpr size_t Kept = 128;
	for (size_t i = 0; i <= Kept; ++i) {
		put(("file" + std::to_string(i)).c_str(), "");
	}
	std::vector<INode::Id> ids;
	for (size_t i = 0; i < Kept; ++i) {
		ids.push_back(idOf(view("file" + std::to_string(i))));
	}
	idOf("file0");  // Now file1 is the oldest
	{
		auto const hold = vfs->hold(ids[1]);  // Leaves the list, and comes back as the newest
		auto const another = vfs->hold(ids[5]);
	}
	idOf(view("file" + std::to_string(Kept)));

	EXPECT_TRUE(vfs->nodeById(ids[0]).isSome());
	EXPECT_TRUE(vfs->nodeById(ids[1]).isSome());
	EXPECT_TRUE(vfs->nodeById(ids[2]).isNone());
	EXPECT_TRUE(vfs->nodeById(ids[3]).isSome());
	EXPECT_TRUE(vfs->nodeById(ids[5]).isSome());
}

TEST_F(HostFsTest, listsKindsOnly) {
	put("file", "text");
	fs::create_directory(disk / "dir");
	fs::create_symlink("file", disk / "link");
	ASSERT_EQ(0, mkfifo((disk / "pipe").c_str(), 0600));

	std::set<std::pair<std::string, NodeKind>> found;
	EXPECT_TRUE(vfs->readDirectory(me, root, 0, [&](Entry const& entry, INode const& node, uint64) {
		auto const name = std::string{entry.name.data(), entry.name.size()};
		struct stat stats;
		EXPECT_EQ(0, lstat((disk / name).c_str(), &stats));
		EXPECT_EQ(stats.st_ino, node.fileId);
		found.emplace(name, node.kind);
		return true;
	}, EntryDetail::Kind).isOk());

	auto const expected = std::set<std::pair<std::string, NodeKind>>{
			{"file", NodeKind::File}, {"dir", NodeKind::Directory}, {"link", NodeKind::Symlink}, {"pipe", NodeKind::Special}};
	EXPECT_EQ(expected, found);
}

TEST_F(HostFsTest, namesCanBeAsLongAsTheSystemAllows) {
	auto const longest = std::string(255, 'n');
	auto const tooLong = std::string(256, 'n');
	put(longest.c_str(), "text");
	EXPECT_TRUE(vfs->find(root, view(longest)).isOk());
	EXPECT_TRUE(vfs->find(root, view(tooLong)).isError());
	EXPECT_TRUE(vfs->createDirectory(root, view(tooLong), me).isError());
	EXPECT_TRUE(vfs->unlink(me, root, view(tooLong)).isError());
	EXPECT_TRUE(vfs->unlink(me, root, view(longest)).isOk());
	EXPECT_TRUE(fs::is_empty(disk));
}

/// Do what can take long on another thread, as a server would, and then finish it here.
template <typename T>
static kasofs::Result<T>
runElsewhere(Vfs::Operation<T>&& operation) {
	EXPECT_FALSE(operation.isDone());
	std::thread{[&operation]() noexcept { operation.run(); }}.join();
	return mv(operation).finish();
}

TEST_F(HostFsTest, operationsCanRunOnOtherThreads) {
	auto maybeFile = runElsewhere(vfs->beginCreateFile(root, "file", me, FilePermissions{0640}, ReadWrite));
	ASSERT_TRUE(maybeFile.isOk());
	ASSERT_TRUE(write(*maybeFile, "text").isOk());
	EXPECT_EQ("text", get("file"));
	EXPECT_EQ(idOf("file"), (*maybeFile).nodeId());

	auto const maybeDir = runElsewhere(vfs->beginCreateDirectory(root, "dir", me, FilePermissions{0750}));
	ASSERT_TRUE(maybeDir.isOk());
	EXPECT_EQ(idOf("dir"), *maybeDir);
	EXPECT_EQ(root, *vfs->parentOf(*maybeDir));

	auto const maybeLink = runElsewhere(vfs->beginCreateSymlink(root, "symlink", "file", me));
	ASSERT_TRUE(maybeLink.isOk());
	EXPECT_EQ("file", fs::read_symlink(disk / "symlink").string());

	auto const fileId = idOf("file");
	EXPECT_TRUE(runElsewhere(vfs->beginLink(me, "second", root, fileId)).isOk());
	EXPECT_EQ(fileId, idOf("second"));

	auto const link = *vfs->lookup(root, "second");
	EXPECT_TRUE(runElsewhere(vfs->beginRename(me, root, "second", *maybeDir, "third")).isOk());
	EXPECT_EQ("text", get("dir/third"));
	auto const moved = vfs->entryByLink(*maybeDir, link.linkId);  // Others who hold on to it find its new name
	ASSERT_TRUE(moved.isSome());
	EXPECT_TRUE((*moved).name.equals("third"));

	EXPECT_TRUE(runElsewhere(vfs->beginUnlink(me, *maybeDir, "third")).isOk());
	EXPECT_FALSE(fs::exists(disk / "dir/third"));

	auto maybeSame = runElsewhere(vfs->beginOpen(me, fileId, Permissions::READ));
	ASSERT_TRUE(maybeSame.isOk());
	EXPECT_EQ("text", read(*maybeSame));
	auto maybeEmpty = runElsewhere(vfs->beginOpen(me, fileId, Permissions::READ, true));
	ASSERT_TRUE(maybeEmpty.isOk());
	EXPECT_EQ("", read(*maybeEmpty));
	EXPECT_EQ("", get("file"));
}

TEST_F(HostFsTest, operationsOnOtherThreadsReportErrors) {
	put("file", "text");
	fs::create_directory(disk / "dir");
	put("dir/inside", "");
	auto const isError = [](auto&& result, int error) { return !result && result.getError().value() == error; };

	EXPECT_TRUE(isError(runElsewhere(vfs->beginCreateFile(root, "file", me, FilePermissions{0640}, ReadWrite)), EEXIST));
	EXPECT_TRUE(isError(runElsewhere(vfs->beginCreateDirectory(root, "dir", me, FilePermissions{0750})), EEXIST));
	EXPECT_TRUE(isError(runElsewhere(vfs->beginCreateSymlink(root, "file", "target", me)), EEXIST));
	EXPECT_TRUE(isError(runElsewhere(vfs->beginLink(me, "dir", root, idOf("file"))), EEXIST));
	EXPECT_TRUE(isError(runElsewhere(vfs->beginRename(me, root, "file", root, "dir")), EEXIST));
	EXPECT_TRUE(isError(runElsewhere(vfs->beginUnlink(me, root, "missing")), ENOENT));
	EXPECT_TRUE(isError(runElsewhere(vfs->beginUnlink(me, root, "dir")), ENOTEMPTY));
	EXPECT_TRUE(isError(runElsewhere(vfs->beginOpen(me, idOf("dir"), ReadWrite)), EISDIR));

	// What can be checked needs no other thread
	for (auto const name : {StringView{""}, StringView{".."}, StringView{"a/b"}}) {
		auto operation = vfs->beginCreateFile(root, name, me, FilePermissions{0640}, ReadWrite);
		EXPECT_TRUE(operation.isDone());
		EXPECT_TRUE(isError(mv(operation).finish(), EINVAL));
	}
	auto notMine = vfs->beginUnlink(other, root, "file");
	EXPECT_TRUE(notMine.isDone());
	EXPECT_TRUE(isError(mv(notMine).finish(), EPERM));
	auto missing = vfs->beginRename(me, root, "missing", root, "new");
	EXPECT_TRUE(missing.isDone());
	EXPECT_TRUE(isError(mv(missing).finish(), ENOENT));
	EXPECT_EQ("text", get("file"));
}

TEST_F(HostFsTest, nothingHappensBeforeAnOperationRuns) {
	{
		auto operation = vfs->beginCreateFile(root, "file", me, FilePermissions{0640}, ReadWrite);
		EXPECT_FALSE(operation.isDone());
	}
	EXPECT_FALSE(fs::exists(disk / "file"));
}

TEST_F(HostFsTest, unfinishedOperationsGiveBackWhatTheyMade) {
	auto const before = openDescriptors();
	{
		auto file = vfs->beginCreateFile(root, "file", me, FilePermissions{0640}, ReadWrite);
		auto directory = vfs->beginCreateDirectory(root, "dir", me, FilePermissions{0750});
		file.run();
		directory.run();
		EXPECT_LT(before, openDescriptors());
		EXPECT_TRUE(fs::exists(disk / "file"));
	}
	EXPECT_EQ(before, openDescriptors());

	auto late = vfs->beginUnlink(me, root, "file");
	vfs = std::make_unique<Vfs>(me);  // An operation does not need it to run, or to go away
	late.run();
	EXPECT_FALSE(fs::exists(disk / "file"));
}

TEST_F(HostFsTest, nodesCanGoWhileAnOperationRuns) {
	fs::create_directory(disk / "dir");
	put("dir/file", "text");
	auto const dir = idOf("dir");
	auto const file = idOf("file", dir);
	auto creation = vfs->beginCreateFile(dir, "new", me, FilePermissions{0640}, ReadWrite);
	auto renaming = vfs->beginRename(me, dir, "file", dir, "renamed");
	auto opening = vfs->beginOpen(me, file, Permissions::READ);
	for (auto i = 0; i < 200; ++i) {  // More than are kept while nothing uses them
		auto const name = std::to_string(i);
		put(name.c_str(), "");
		idOf(view(name));
	}
	ASSERT_FALSE(vfs->nodeById(dir).isSome());

	opening.run();
	EXPECT_TRUE(mv(opening).finish().isError());
	renaming.run();
	EXPECT_TRUE(mv(renaming).finish().isOk());
	EXPECT_EQ("text", get("dir/renamed"));
	auto const before = openDescriptors();
	creation.run();
	EXPECT_TRUE(mv(creation).finish().isError());
	EXPECT_EQ(before - 1, openDescriptors());  // It had one of the directory
}

TEST_F(HostFsTest, operationsInMemoryAreDoneAtOnce) {
	auto directory = vfs->beginCreateDirectory(vfs->rootId(), "dir", me, FilePermissions{0750});
	EXPECT_TRUE(directory.isDone());
	EXPECT_TRUE(mv(directory).finish().isOk());

	auto renaming = vfs->beginRename(me, vfs->rootId(), "dir", vfs->rootId(), "new");
	EXPECT_TRUE(renaming.isDone());
	EXPECT_TRUE(mv(renaming).finish().isOk());

	auto opening = vfs->beginOpen(me, idOf("new", vfs->rootId()), Permissions::READ);
	EXPECT_TRUE(opening.isDone());
	EXPECT_TRUE(mv(opening).finish().isOk());

	auto removal = vfs->beginUnlink(me, vfs->rootId(), "new");
	EXPECT_TRUE(removal.isDone());
	EXPECT_TRUE(mv(removal).finish().isOk());
	EXPECT_FALSE(vfs->lookup(vfs->rootId(), "new").isSome());
}

TEST_F(HostFsTest, contentIsSharedOnce) {
	put("notes", "text");
	auto const before = openDescriptors();
	{
		auto maybeFile = vfs->open(me, idOf("notes"), ReadWrite);
		ASSERT_TRUE(maybeFile.isOk());
		auto const open = openDescriptors();
		auto const first = (*maybeFile).share(Permissions::READ);
		auto const second = (*maybeFile).share(Permissions::WRITE);
		ASSERT_TRUE(first.isOk() && second.isOk());
		EXPECT_EQ((*first).get(), (*second).get());
		EXPECT_EQ(open, openDescriptors());
		EXPECT_EQ("text", read(*maybeFile));  // The file itself is as usable as before
	}
	EXPECT_EQ(before + 1, openDescriptors());  // That of the node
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

/// To close them can wait for the disk, which the thread of the VFS should not do
TEST_F(HostFsTest, theCloserGetsFilesThatAreGoneOrWereWritten) {
	auto closing = std::vector<ino_t>{};
	auto const closer = [&closing](int file) {
		struct stat stats;
		EXPECT_EQ(0, fstat(file, &stats));
		closing.push_back(stats.st_ino);
		::close(file);
	};
	vfs = std::make_unique<Vfs>(me);
	mountDisk(closer);
	auto const before = openDescriptors();
	for (auto const* name : {"kept", "written", "gone", "shared"}) {
		put(name, "text");
	}
	auto const inodeOf = [&](char const* name) {
		struct stat stats;
		EXPECT_EQ(0, stat((disk / name).c_str(), &stats));
		return stats.st_ino;
	};
	auto const written = inodeOf("written");
	auto const gone = inodeOf("gone");
	auto const shared = inodeOf("shared");

	ASSERT_TRUE(vfs->open(me, idOf("kept"), Permissions::READ).isOk());  // And closed
	EXPECT_TRUE(closing.empty());
	ASSERT_TRUE(vfs->open(me, idOf("written"), Permissions::WRITE).isOk());
	EXPECT_EQ(std::vector<ino_t>{written}, closing);

	closing.clear();
	{
		auto const file = vfs->open(me, idOf("gone"), Permissions::READ);
		ASSERT_TRUE(file.isOk());
		ASSERT_TRUE(vfs->unlink(me, root, "gone").isOk());
		EXPECT_TRUE(closing.empty());
	}
	EXPECT_EQ(std::vector<ino_t>{gone}, closing);

	auto content = std::shared_ptr<SharedContent>{};
	{
		auto file = vfs->open(me, idOf("shared"), Permissions::READ);
		ASSERT_TRUE(file.isOk());
		content = (*file).share(Permissions::READ).moveResult();
		ASSERT_TRUE(vfs->unlink(me, root, "shared").isOk());
	}
	EXPECT_EQ(0, std::count(closing.begin(), closing.end(), shared));  // It is still in use
	vfs.reset();
	EXPECT_EQ(2, std::count(closing.begin(), closing.end(), gone));  // The file, and its node, which is kept for a while
	EXPECT_EQ(1, std::count(closing.begin(), closing.end(), shared));
	content.reset();  // It can outlive the driver
	EXPECT_EQ(2, std::count(closing.begin(), closing.end(), shared));
	EXPECT_EQ(4U, closing.size());
	EXPECT_GE(before, openDescriptors());
}


TEST_F(HostFsTest, theVfsCanBeMoved) {
	put("notes", "text");
	auto moved = Vfs{mv(*vfs)};
	EXPECT_TRUE(moved.find(root, "notes").isOk());
}


//----------------------------------------------------------------------------------------------------------------------
// News about changes
//----------------------------------------------------------------------------------------------------------------------

namespace {

/// Keeps what the VFS reports, as text.
struct HostFsChangesTest : public HostFsTest {

	void SetUp() override {
		HostFsTest::SetUp();
		vfs->addObserver([this](Change const& change) {
			auto const isIt = [&](auto const& name) { return name.first == change.node; };
			auto const id = std::find_if(names.begin(), names.end(), isIt);
			news.insert((change.kind == ChangeKind::Everything ? "everything" :
						 id == names.end() ? "unknown" : id->second) +
						(change.kind == ChangeKind::Attributes ? " attributes" :
						 change.kind == ChangeKind::Content ? " content" :
						 change.kind == ChangeKind::Name ? " name " : "") +
						std::string{change.name.data(), change.name.size()});
		});
	}

	void TearDown() override {
		watches.clear();
		HostFsTest::TearDown();
	}

	/// Not all systems allow it: older kernels, and sandboxes such as those of containers.
	bool canWatch() {
		auto const watch = vfs->watch(root);
		if (!watch) {
			std::cerr << "fanotify is not usable: " << watch.getError() << '\n';
		}
		return watch.isOk();
	}

	void watch(char const* text, INode::Id id) {
		auto maybeWatch = vfs->watch(id);
		ASSERT_TRUE(maybeWatch.isOk()) << maybeWatch.getError();
		watches.push_back(maybeWatch.moveResult());
		names.emplace_back(id, text);
	}

	/// Have another process do something.
	void others(std::string const& command) const {
		ASSERT_EQ(0, std::system(("cd '" + disk.string() + "' && " + command).c_str()));
	}

	/// What was reported since the last call.
	std::set<std::string> take() {
		vfs->takeChanges();
		return Solace::exchange(news, {});
	}

	using News = std::set<std::string>;

	std::vector<Vfs::Watch>							watches;
	std::vector<std::pair<INode::Id, std::string>>	names;
	News											news;
};

}  // anonymous namespace


#define SKIP_WITHOUT_FANOTIFY() if (!canWatch()) GTEST_SKIP() << "no fanotify here"


TEST_F(HostFsChangesTest, reportsWhatOthersDoToAFile) {
	SKIP_WITHOUT_FANOTIFY();
	put("file", "one");
	watch("file", idOf("file"));
	EXPECT_EQ(News{}, take());

	others("echo two > file");
	EXPECT_EQ(News{"file content"}, take());
	EXPECT_EQ(News{}, take());

	others("chmod 600 file");
	EXPECT_EQ(News{"file attributes"}, take());
	others("touch -d 2001-01-01 file");
	EXPECT_EQ(1U, take().size());  // touch opens it to write
	others("cat file > /dev/null");
	EXPECT_EQ(News{}, take());
}


TEST_F(HostFsChangesTest, reportsWhatOthersDoToADirectory) {
	SKIP_WITHOUT_FANOTIFY();
	fs::create_directory(disk / "dir");
	watch("root", root);
	watch("dir", idOf("dir"));

	others("echo one > dir/new");
	EXPECT_EQ(News{"dir name new"}, take());
	others("mkdir sub");
	EXPECT_EQ(News{"root name sub"}, take());
	others("mv dir/new moved");
	EXPECT_EQ((News{"dir name new", "root name moved"}), take());
	others("echo two > moved");  // Not watched, and that of a directory says nothing about the content of files
	EXPECT_EQ(News{}, take());
	others("rm moved && rmdir sub");
	EXPECT_EQ((News{"root name moved", "root name sub"}), take());
	others("chmod 700 dir");
	EXPECT_EQ(News{"dir attributes"}, take());
}


TEST_F(HostFsChangesTest, aFileIsWatchedUnderAllItsNames) {
	SKIP_WITHOUT_FANOTIFY();
	put("file", "one");
	others("mkdir dir");
	watch("file", idOf("file"));

	others("ln file dir/other");
	EXPECT_EQ(News{"file attributes"}, take());
	others("echo two > dir/other");
	EXPECT_EQ(News{"file content"}, take());
	others("echo new > dir/new && mv dir/new file");  // The name leads to another file, and this one lost a link
	EXPECT_EQ(News{"file attributes"}, take());
	others("echo three > file");
	EXPECT_EQ(News{}, take());
}


TEST_F(HostFsChangesTest, reportsOwnChangesOnceAndAtOnce) {
	SKIP_WITHOUT_FANOTIFY();
	watch("root", root);
	auto maybeFile = vfs->createFile(root, "file", me, FilePermissions{0644}, ReadWrite);
	ASSERT_TRUE(maybeFile.isOk());
	auto const id = (*maybeFile).nodeId();
	EXPECT_EQ(News{"root name file"}, Solace::exchange(news, {}));
	watch("file", id);

	ASSERT_TRUE(write(*maybeFile, "data").isOk());
	EXPECT_EQ(News{"file content"}, Solace::exchange(news, {}));
	ASSERT_TRUE((*maybeFile).truncate(1).isOk());
	EXPECT_EQ(News{"file content"}, Solace::exchange(news, {}));

	auto node = *vfs->nodeById(id);
	node.permissions = FilePermissions{0600};
	ASSERT_TRUE(vfs->updateNode(id, node).isOk());
	EXPECT_EQ(News{"file attributes"}, Solace::exchange(news, {}));
	ASSERT_TRUE(vfs->link(me, "second", root, id).isOk());
	EXPECT_EQ((News{"file attributes", "root name second"}), Solace::exchange(news, {}));
	ASSERT_TRUE(vfs->createDirectory(root, "dir", me).isOk());
	EXPECT_EQ(News{"root name dir"}, Solace::exchange(news, {}));
	ASSERT_TRUE(vfs->createSymlink(root, "symlink", "file", me).isOk());
	EXPECT_EQ(News{"root name symlink"}, Solace::exchange(news, {}));
	ASSERT_TRUE(vfs->rename(me, root, "symlink", "second", Vfs::RenameMode::Replace).isOk());
	EXPECT_EQ((News{"file attributes", "root name second", "root name symlink"}), Solace::exchange(news, {}));
	ASSERT_TRUE(vfs->unlink(me, root, "file").isOk());
	EXPECT_EQ((News{"file attributes", "root name file"}), Solace::exchange(news, {}));

	EXPECT_EQ(News{}, take());  // The kernel has reported all of it too
}


TEST_F(HostFsChangesTest, reportsOperationsOfOtherThreadsWhenTheyFinish) {
	SKIP_WITHOUT_FANOTIFY();
	watch("root", root);
	auto creation = vfs->beginCreateFile(root, "file", me, FilePermissions{0644}, ReadWrite);
	creation.run();
	EXPECT_EQ(News{}, take());
	auto maybeFile = mv(creation).finish();
	ASSERT_TRUE(maybeFile.isOk());
	EXPECT_EQ(News{"root name file"}, Solace::exchange(news, {}));
	watch("file", (*maybeFile).nodeId());

	auto opening = vfs->beginOpen(me, (*maybeFile).nodeId(), Permissions::READ, true);
	opening.run();
	ASSERT_TRUE(mv(opening).finish().isOk());
	EXPECT_EQ(News{"file content"}, Solace::exchange(news, {}));

	auto removal = vfs->beginUnlink(me, root, "file");
	removal.run();
	ASSERT_TRUE(mv(removal).finish().isOk());
	EXPECT_EQ((News{"file attributes", "root name file"}), Solace::exchange(news, {}));
	EXPECT_EQ(News{}, take());  // The process is the same, whatever the thread
}


TEST_F(HostFsChangesTest, tellsOwnChangesFromThoseOfOthers) {
	SKIP_WITHOUT_FANOTIFY();
	put("file", "one");
	watch("file", idOf("file"));
	auto maybeFile = vfs->open(me, idOf("file"), ReadWrite);
	ASSERT_TRUE(maybeFile.isOk());

	auto const shared = (*maybeFile).share(ReadWrite);  // The VFS does not see what is written to this
	ASSERT_TRUE(shared.isOk());
	std::thread{[&] { ASSERT_TRUE((*shared)->write(0, wrapMemory("two", 3)).isOk()); }}.join();
	EXPECT_EQ(News{}, take());
	vfs->changed(idOf("file"), ChangeKind::Content);
	EXPECT_EQ(News{"file content"}, take());

	ASSERT_TRUE((*shared)->write(0, wrapMemory("two", 3)).isOk());
	others("echo three > file");
	ASSERT_TRUE((*shared)->write(0, wrapMemory("two", 3)).isOk());
	EXPECT_EQ(News{"file content"}, take());
}


TEST_F(HostFsChangesTest, treesThatOverlapTellEachOther) {
	SKIP_WITHOUT_FANOTIFY();
	fs::create_directory(disk / "dir");
	put("dir/file", "one");
	auto maybeDriver = HostFS::make(view((disk / "dir").string()));
	ASSERT_TRUE(maybeDriver.isOk());
	auto const inner = vfs->mount(vfs->rootId(), "inner", *vfs->registerFilesystem(maybeDriver.moveResult()));
	ASSERT_TRUE(inner.isOk());
	watch("inner", *inner);
	watch("inner file", idOf("file", *inner));

	auto maybeFile = vfs->open(me, idOf("file", idOf("dir")), ReadWrite);
	ASSERT_TRUE(maybeFile.isOk());
	ASSERT_TRUE(write(*maybeFile, "two").isOk());
	EXPECT_EQ(News{"inner file content"}, take());
	ASSERT_TRUE(vfs->unlink(me, idOf("dir"), "file").isOk());
	EXPECT_EQ(1U, take().count("inner name file"));
}


TEST_F(HostFsChangesTest, aWatchEnds) {
	SKIP_WITHOUT_FANOTIFY();
	put("file", "one");
	watch("file", idOf("file"));
	watch("file", idOf("file"));

	watches.pop_back();  // Somebody else still watches
	others("echo two > file");
	EXPECT_EQ(News{"file content"}, take());

	others("echo three > file");
	watches.clear();
	EXPECT_EQ(News{}, take());
	others("echo four > file");
	EXPECT_EQ(News{}, take());

	watch("file", idOf("file"));
	others("echo five > file");
	EXPECT_EQ(News{"file content"}, take());
}


TEST_F(HostFsChangesTest, theDescriptorIsReadableWhenThereIsNews) {
	SKIP_WITHOUT_FANOTIFY();
	put("file", "one");
	watch("file", idOf("file"));
	auto const isReadable = [this] {
		auto waiting = pollfd{watches.front().descriptor(), POLLIN, 0};
		return poll(&waiting, 1, 0) == 1;
	};

	EXPECT_FALSE(isReadable());
	others("echo two > file");
	EXPECT_TRUE(isReadable());
	take();
	EXPECT_FALSE(isReadable());
}


TEST_F(HostFsChangesTest, tellsThatChangesWereLost) {
	SKIP_WITHOUT_FANOTIFY();
	watch("root", root);
	auto limit = size_t{0};
	std::ifstream{"/proc/sys/fs/fanotify/max_queued_events"} >> limit;
	if (limit == 0 || limit > 20'000) {
		GTEST_SKIP() << "the queue is too long to fill";
	}

	others("seq " + std::to_string(limit + 10) + " | xargs touch");
	EXPECT_EQ(1U, take().count("everything"));
	others("touch 1 && rm 1");
	EXPECT_EQ(News{"root name 1"}, take());
}


TEST_F(HostFsChangesTest, symbolicLinksCanBeWatched) {
	SKIP_WITHOUT_FANOTIFY();
	others("echo one > file && ln -s file link");
	watch("link", idOf("link"));

	others("echo two > link");  // This writes to the file
	EXPECT_EQ(News{}, take());
	others("touch -h link");
	EXPECT_EQ(News{"link attributes"}, take());
}


TEST_F(HostFsChangesTest, filesThatCanNotBeReadAreNotWatched) {
	SKIP_WITHOUT_FANOTIFY();
	if (geteuid() == 0) {
		GTEST_SKIP() << "root can read everything";
	}
	others("echo one > file && chmod 200 file");

	EXPECT_TRUE(vfs->watch(idOf("file")).isError());
	EXPECT_TRUE(vfs->watch(INode::Id{0x80000000, 77}).isError());
}


TEST_F(HostFsChangesTest, writesThroughAMappingAreReportedWhenItEnds) {
	SKIP_WITHOUT_FANOTIFY();
	put("file", "one");
	watch("file", idOf("file"));
	auto const child = fork();
	if (child == 0) {
		auto const fd = ::open((disk / "file").c_str(), O_RDWR);
		auto* const mapped = static_cast<char*>(mmap(nullptr, 3, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
		::close(fd);
		mapped[0] = 'O';
		munmap(mapped, 3);
		_exit(0);
	}
	auto status = -1;
	waitpid(child, &status, 0);

	ASSERT_EQ(0, status);
	EXPECT_EQ("One", get("file"));
	EXPECT_EQ(News{"file content"}, take());
}
