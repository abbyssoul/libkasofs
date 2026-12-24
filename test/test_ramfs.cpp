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
 *	@file test/test_ramfs.cpp
 *	@brief		Test suit for KasoFS::RamFS, and for file positions, which need a driver with real content
 ******************************************************************************/
#include "kasofs/extras/ramfsDriver.hpp"  // Class being tested.

#include "kasofs/vfs.hpp"

#include <gtest/gtest.h>

#include <limits>
#include <string>


using namespace kasofs;
using namespace Solace;


namespace  {

using Seek = Filesystem::SeekDirection;

constexpr auto ReadWrite = Permissions{Permissions::READ | Permissions::WRITE};


struct RamFsTest : public ::testing::Test {

	template <typename... Args>
	void
	mount(Args&&... args) {
		auto const maybeFsId = vfs.registerFilesystem<RamFS>(fwd<Args>(args)...);
		ASSERT_TRUE(maybeFsId.isOk());
		fsId = *maybeFsId;
	}

	/// Open a file, which is created if it does not exist.
	kasofs::Result<File>
	open(StringView name) {
		auto const existing = vfs.lookup(vfs.rootId(), name);
		if (existing) {
			return vfs.open(owner, (*existing).nodeId, ReadWrite);
		}

		return vfs.mknode(vfs.rootId(), name, fsId, RamFS::kNodeType, owner)
				.then([this](INode::Id id) { return vfs.open(owner, id, ReadWrite); });
	}

	static kasofs::Result<File::size_type>
	write(File& file, std::string const& data) {
		return file.write(wrapMemory(data.data(), data.size()));
	}

	/// Whole content of a file.
	static std::string
	content(File& file) {
		auto data = std::string(static_cast<size_t>(*file.size()), '?');
		EXPECT_TRUE(file.seekRead(0, Seek::FromStart).isOk());
		if (!data.empty()) {
			auto const bytesRead = file.read(wrapMemory(data.data(), data.size()));
			EXPECT_TRUE(bytesRead.isOk());
			EXPECT_EQ(data.size(), *bytesRead);
		}

		return data;
	}

	template <typename T, typename E>
	static bool
	failsWith(kasofs::Result<T> const& result, E error) {
		return result.isError() && result.getError() == makeError(error, "test");
	}

	User	owner{0, 0};
	Vfs		vfs{owner, FilePermissions{0777}};
	VfsId	fsId{0};
};

}  // namespace


TEST_F(RamFsTest, relativeSeekStartsFromItsOwnCursor) {
	mount(64U);
	auto maybeFile = open("file");
	ASSERT_TRUE(maybeFile.isOk());
	auto& file = *maybeFile;
	ASSERT_TRUE(write(file, "01234567").isOk());

	// The write cursor is at 8, the read cursor still at 0
	auto const writeAt = file.seekWrite(1, Seek::Relative);
	ASSERT_TRUE(writeAt.isOk());
	EXPECT_EQ(9U, *writeAt);
	auto const readAt = file.seekRead(1, Seek::Relative);
	ASSERT_TRUE(readAt.isOk());
	EXPECT_EQ(1U, *readAt);
	EXPECT_EQ(3U, *file.seekRead(2, Seek::Relative));

	char next = 0;
	ASSERT_TRUE(file.read(wrapMemory(&next, 1)).isOk());
	EXPECT_EQ('3', next);
	EXPECT_EQ(4U, *file.seekRead(0, Seek::Relative));  // Reading moved the cursor
	EXPECT_EQ(9U, *file.seekWrite(0, Seek::Relative));  // But not the other one
}

TEST_F(RamFsTest, relativeSeekThatOverflowsKeepsThePosition) {
	mount(64U);
	auto maybeFile = open("file");
	ASSERT_TRUE(maybeFile.isOk());
	auto& file = *maybeFile;

	auto const farthest = std::numeric_limits<File::size_type>::max();
	ASSERT_TRUE(write(file, "ab").isOk());
	EXPECT_TRUE(failsWith(file.seekWrite(farthest, Seek::Relative), SystemErrors::Overflow));
	EXPECT_EQ(2U, *file.seekWrite(0, Seek::Relative));

	// The last position is valid, but nothing can be written there
	EXPECT_EQ(farthest, *file.seekWrite(farthest - 2, Seek::Relative));
	EXPECT_TRUE(failsWith(write(file, "x"), GenericError::FBIG));
	EXPECT_EQ("ab", content(file));
}

TEST_F(RamFsTest, readingAtOrPastTheEndReturnsNothing) {
	mount(64U);
	auto maybeFile = open("file");
	ASSERT_TRUE(maybeFile.isOk());
	auto& file = *maybeFile;
	ASSERT_TRUE(write(file, "0123").isOk());

	char buffer[4];
	for (auto const position : {4U, 5U, 1000U}) {
		ASSERT_TRUE(file.seekRead(position, Seek::FromStart).isOk());
		auto const bytesRead = file.read(wrapMemory(buffer));
		ASSERT_TRUE(bytesRead.isOk()) << position;
		EXPECT_EQ(0U, *bytesRead);
	}
}

TEST_F(RamFsTest, writingPastTheEndLeavesHoleOfZeros) {
	mount(64U);
	auto maybeFile = open("file");
	ASSERT_TRUE(maybeFile.isOk());
	auto& file = *maybeFile;
	ASSERT_TRUE(write(file, "0123").isOk());

	// Truncation does not move the cursors: both are past the end now
	ASSERT_TRUE(file.seekRead(4, Seek::FromStart).isOk());
	ASSERT_TRUE(file.truncate(1).isOk());
	char next = '?';
	auto const bytesRead = file.read(wrapMemory(&next, 1));
	ASSERT_TRUE(bytesRead.isOk());
	EXPECT_EQ(0U, *bytesRead);

	// Writing nothing does not extend the file
	ASSERT_TRUE(write(file, "").isOk());
	EXPECT_EQ(1U, *file.size());

	ASSERT_TRUE(write(file, "ab").isOk());
	EXPECT_EQ((std::string{"0\0\0\0ab", 6}), content(file));
}

TEST_F(RamFsTest, fileDoesNotOutgrowItsLimit) {
	mount(4U);
	auto maybeFile = open("file");
	ASSERT_TRUE(maybeFile.isOk());
	auto& file = *maybeFile;

	EXPECT_TRUE(failsWith(write(file, "01234567"), GenericError::FBIG));
	EXPECT_EQ(0U, *file.size());

	EXPECT_TRUE(failsWith(file.truncate(5), GenericError::FBIG));
	ASSERT_TRUE(file.truncate(0).isOk());
	ASSERT_TRUE(file.seekWrite(0, Seek::FromStart).isOk());
	ASSERT_TRUE(write(file, "0123").isOk());  // An exact fit
	EXPECT_TRUE(failsWith(write(file, "4"), GenericError::FBIG));
	EXPECT_EQ("0123", content(file));
}

TEST_F(RamFsTest, filesShareTheTotalBudget) {
	mount(8U);
	auto maybeFirst = open("first");
	auto maybeSecond = open("second");
	ASSERT_TRUE(maybeFirst.isOk());
	ASSERT_TRUE(maybeSecond.isOk());
	auto& first = *maybeFirst;
	auto& second = *maybeSecond;

	ASSERT_TRUE(write(first, "01234").isOk());
	EXPECT_TRUE(failsWith(write(second, "0123"), GenericError::NOSPC));
	EXPECT_TRUE(failsWith(second.truncate(4), GenericError::NOSPC));
	EXPECT_EQ(0U, *second.size());
	ASSERT_TRUE(second.seekWrite(0, Seek::FromStart).isOk());
	ASSERT_TRUE(write(second, "012").isOk());

	// Overwriting needs no new space
	ASSERT_TRUE(first.seekWrite(0, Seek::FromStart).isOk());
	EXPECT_TRUE(write(first, "abcde").isOk());

	// Shrinking a file gives its space back
	ASSERT_TRUE(first.truncate(1).isOk());
	EXPECT_TRUE(write(second, "3456").isOk());
	EXPECT_EQ("0123456", content(second));
	EXPECT_EQ("a", content(first));
}

TEST_F(RamFsTest, removedFileGivesItsSpaceBack) {
	mount(4U);
	{
		auto maybeFile = open("old");
		ASSERT_TRUE(maybeFile.isOk());
		ASSERT_TRUE(write(*maybeFile, "0123").isOk());
		ASSERT_TRUE(vfs.unlink(owner, vfs.rootId(), "old").isOk());

		auto maybeNew = open("new");
		ASSERT_TRUE(maybeNew.isOk());
		EXPECT_TRUE(failsWith(write(*maybeNew, "4567"), GenericError::NOSPC));  // The old file is still open
	}

	auto maybeNew = open("new");
	ASSERT_TRUE(maybeNew.isOk());
	EXPECT_TRUE(write(*maybeNew, "4567").isOk());
}


TEST_F(RamFsTest, filesLargerThanABlockAreWhole) {
	mount(RamFS::size_type{1024 * 1024});
	auto maybeFile = open("large");
	ASSERT_TRUE(maybeFile.isOk());
	auto& file = *maybeFile;

	// Compare with the same done to a string: at all kinds of offsets, over the ends of blocks, with gaps and truncation
	auto expected = std::string{};
	auto const put = [&](size_t offset, size_t size, char fill) {
		auto const data = std::string(size, fill);
		ASSERT_TRUE(file.seekWrite(offset, Seek::FromStart).isOk());
		auto const written = write(file, data);
		ASSERT_TRUE(written.isOk());
		EXPECT_EQ(size, *written);
		expected.resize(std::max(expected.size(), offset + size), '\0');
		expected.replace(offset, size, data);
		EXPECT_EQ(expected.size(), *file.size());
		EXPECT_TRUE(expected == content(file)) << offset << " " << size;
	};
	auto const cut = [&](size_t size) {
		ASSERT_TRUE(file.truncate(size).isOk());
		expected.resize(size, '\0');
		EXPECT_TRUE(expected == content(file)) << size;
	};

	constexpr size_t Block = 64 * 1024;
	put(0, 100, 'a');
	put(50, 100, 'b');
	put(1000, 10, 'c');
	put(Block - 5, 10, 'd');
	put(3 * Block + 7, 2 * Block, 'e');  // Two blocks are not stored
	put(Block + 100, 2 * Block, 'f');
	cut(4 * Block);
	cut(3 * Block + 10);
	cut(5 * Block + 1);  // What was cut off does not come back
	put(4 * Block, Block, 'g');
	cut(Block + 1);
	cut(0);
	put(Block, 1, 'h');

	// Parts of it
	auto part = std::string(20, '?');
	ASSERT_TRUE(file.seekRead(Block - 10, Seek::FromStart).isOk());
	auto const count = file.read(wrapMemory(part.data(), part.size()));
	ASSERT_TRUE(count.isOk());
	EXPECT_EQ(11U, *count);
	EXPECT_EQ(std::string(10, '\0') + "h", part.substr(0, 11));
	EXPECT_EQ('?', part[11]);
}
