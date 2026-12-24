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
 *	@file test/test_vfs.cpp
 *	@brief		Test suit for KasoFS::Vfs
 ******************************************************************************/
#include "kasofs/vfs.hpp"    // Class being tested.

#include "kasofs/extras/ramfsDriver.hpp"

#include <gtest/gtest.h>
#include <solace/output_utils.hpp>

#include <algorithm>  // std::max
#include <type_traits>
#include <vector>


using namespace kasofs;
using namespace Solace;


namespace  {

struct MockFs : public Filesystem {
	static uint32 dataType() noexcept {
		return 312;
	}

	MockFs(const char* str)
		: buffer{str}
	{}

	FilePermissions defaultFilePermissions(NodeType) const noexcept override {
		return FilePermissions{0777};
	}

	kasofs::Result<INode>
	createNode(NodeType type, User owner, FilePermissions perms) override {
		INode node{type, owner, perms};
		node.dataSize = buffer.size();

		_nCreated += 1;
		return Ok(mv(node));
	}

	kasofs::Result<void> destroyNode(INode&) override {
		_nDestroyed += 1;
		return Ok();
	}


	auto open(INode&, Permissions) -> kasofs::Result<OpenFID> override {
		_nOpened += 1;
		return Ok<OpenFID>(0);
	}

	kasofs::Result<size_type> read(OpenFID, INode&, size_type offset, MutableMemoryView dest) override {
		if (offset >= buffer.size())
			return makeError(BasicError::Overflow, "MockFs::read");

		auto data = wrapMemory(buffer.data() + offset, buffer.size() - offset).slice(0, dest.size());
		auto isOk = dest.write(data);
		if (!isOk) {
			return isOk.moveError();
		}

		return Ok(data.size());
	}

	kasofs::Result<size_type> write(OpenFID, INode& node, size_type offset, MemoryView src) override {
		auto const newSize = offset + src.size();
		buffer.reserve(newSize);
		if (buffer.size() < newSize) {
			buffer.resize(newSize);
		}

		auto writeResult = wrapMemory(buffer.data(), buffer.size())
				.slice(offset, buffer.size())
				.write(src);

		if (!writeResult)
			return writeResult.moveError();

		node.dataSize = buffer.length();

		return Ok(src.size());
	}

	auto seek(OpenFID, INode&, size_type, SeekDirection) -> kasofs::Result<size_type> override {
		return makeError(GenericError::ISDIR, "MockFs::seek");
	}

	kasofs::Result<void> close(OpenFID, INode&) override {
		_nClosed += 1;
		return Ok();
	}

	auto filesOpen() const noexcept { return _nOpened; }
	auto filesClosed() const noexcept { return _nClosed; }
	auto nodesCreated() const noexcept { return _nCreated; }
	auto nodesDestroyed() const noexcept { return _nDestroyed; }

private:
	std::string buffer;

	uint32 _nCreated{0};
	uint32 _nDestroyed{0};

	uint32 _nOpened{0};
	uint32 _nClosed{0};
};


struct SynthFs: public MockFs {

	// Hides MockFs::dataType() on purpose: each driver type registers under its own id.
	// cppcheck-suppress duplInheritedMember
	static uint32 dataType() noexcept {
		return 91228;
	}

	SynthFs(const char* str)
		: MockFs{str}
	{}


	FilePermissions defaultFilePermissions(NodeType) const noexcept {
		return FilePermissions{0777};
	}

};

}  // namespace



TEST(TestVfs, testContructor) {
	auto vfs = Vfs{User{0, 0}, FilePermissions{0666}};

	auto root = vfs.nodeById(vfs.rootId());
	ASSERT_TRUE(root.isSome());
	EXPECT_EQ(0U, (*root).fsTypeId);
	EXPECT_EQ(1U, vfs.size());
}


struct MockFsTest : public ::testing::Test {

	void SetUp() override {
		auto maybeFsId = vfs.registerFilesystem<MockFs>("hello");
		ASSERT_TRUE(maybeFsId.isOk());
		fsId = *maybeFsId;

		auto fs = vfs.findFs(fsId);
		ASSERT_TRUE(fs.isSome());

		_mockFs = static_cast<MockFs*>(*fs);
	}

	void TearDown() override {
		EXPECT_EQ(_mockFs->filesOpen(), _mockFs->filesClosed());
		// Nodes still linked into the VFS are alive until the VFS is destroyed, after TearDown.
		EXPECT_LE(_mockFs->nodesDestroyed(), _mockFs->nodesCreated());
	}

protected:
	User	owner{0, 0};
	Vfs		vfs{owner, FilePermissions{0640}};
	VfsId	fsId{0};

	MockFs*	_mockFs;
};

// FIXME: Test adding and removing linked direcories does not screews dir listing


/*
TEST(TestVfs, testMountingRO_FS) {
    auto user = User{0,0};
    auto vfs = Vfs{user, FilePermissions{0666}};

//            .lookup = [](INode const& node, StringView name) -> Optional<Entry> {
//                if (dirId == 0 && name == "file")
//                    return Optional<Entry>{in_place, "file", VNodeId{dirId.fsId, 1}};
//                return none;
//            },

//            .listEntries = [](INode const& node) -> EntriesIterator {
//                static Entry rootEntries[] = {
//                    {"file", {0,0}},
//                    {"other", {0,1}},
//                    {"more", {0,2}}
//                };

//                static Entry dirEntries[] = {
//                    {"0", {0, 3}},
//                    {"1", {0, 4}},
//                    {"2", {0, 1}}
//                };

//                if (id == 0)
//                    return {std::begin(rootEntries), std::end(rootEntries)};

//                if (id == 1)
//                    return {std::begin(dirEntries), std::end(dirEntries)};

//                return {nullptr, nullptr};
//            }
//    };

	auto rego = vfs.registerFileSystem<SynthFs>("Synch");
    ASSERT_TRUE(rego);
    ASSERT_TRUE(vfs.mount(user, vfs.rootId(), *rego));

    uint32 count = 0;
    auto maybeEnum = vfs.enumerateDirectory(vfs.rootId(), user);
    ASSERT_TRUE(maybeEnum);

    static Entry expectedEntries[] = {
        {"file", 0},
        {"other", 1},
        {"more", 2}
    };

    for (auto const& e : *maybeEnum) {
        EXPECT_EQ(expectedEntries[count].nodeId, e.nodeId);
        EXPECT_EQ(expectedEntries[count].name, e.name);
        count += 1;
    }

    EXPECT_EQ(0, count);
}
*/


TEST_F(MockFsTest, linkingNodesToDirecotryIsOk) {
	auto maybeId = vfs.mknode(vfs.rootId(), "id", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeId.isOk());

	EXPECT_TRUE(vfs.link(owner, "id2", vfs.rootId(), *maybeId).isOk());
	EXPECT_TRUE(vfs.link(owner, "id-other", vfs.rootId(), *maybeId).isOk());

	// There are only 2 nodes in vfs but 3 entries in the root directory pointing to the same node
	EXPECT_EQ(2U, vfs.size());

	auto enumerator = vfs.enumerateDirectory(owner, vfs.rootId());
	ASSERT_TRUE(enumerator.isOk());

	uint32 count = 0;
	for (auto e : *enumerator) {
		EXPECT_EQ(*maybeId, e.nodeId);
		EXPECT_EQ("id", e.name.substring(0, 2));
		count += 1;
	}
	EXPECT_EQ(3U, count);

	auto maybeNode = vfs.nodeById(*maybeId);
	ASSERT_TRUE(maybeNode.isSome());

	// Make sure there are 3 in-bound links to this node
	EXPECT_EQ(3U, (*maybeNode).nLinks);
}


TEST_F(MockFsTest, linkingNodesToNodesIsNotOk) {
	auto maybeId1 = vfs.mknode(vfs.rootId(), "node-1", fsId, MockFs::dataType(), owner);
	auto maybeId2 = vfs.mknode(vfs.rootId(), "node-2", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeId1.isOk());
	ASSERT_TRUE(maybeId2.isOk());
	ASSERT_EQ(3U, vfs.size());

	EXPECT_TRUE(vfs.link(owner, "something-else", *maybeId1, *maybeId2).isError());
	EXPECT_TRUE(vfs.link(owner, "id-other", *maybeId1, *maybeId2).isError());

	// Linking to self is never a good idea
	EXPECT_TRUE(vfs.link(owner, "id-other", *maybeId1, *maybeId1).isError());
}

TEST_F(MockFsTest, linkingRequiresWritePermissions) {
	auto maybeDirId = vfs.createDirectory(vfs.rootId(), "dir", owner, 0600);
	ASSERT_TRUE(maybeDirId.isOk());

	auto maybeId1 = vfs.mknode(vfs.rootId(), "node-1", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeId1.isOk());
	ASSERT_EQ(3U, vfs.size());

	EXPECT_TRUE(vfs.link(User{1, 2}, "something-else", *maybeDirId, *maybeId1).isError());
}

TEST_F(MockFsTest, linkingToSelfIsNotOk) {
	EXPECT_TRUE(vfs.link(owner, "something-else", vfs.rootId(), vfs.rootId()).isError());
}


TEST_F(MockFsTest, doubleLinkingIsNotOk) {
	auto maybeId1 = vfs.mknode(vfs.rootId(), "node-1", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeId1.isOk());

	EXPECT_TRUE(vfs.link(owner, "link-1", vfs.rootId(), *maybeId1).isOk());
	EXPECT_TRUE(vfs.link(owner, "link-1", vfs.rootId(), *maybeId1).isError());
}


TEST_F(MockFsTest, linkingNonExisingNodesFails) {
    // Self Linking: exising node to itself
	EXPECT_TRUE(vfs.link(owner, "idx", {0, 0}, {0, 0}).isError());

    // Self Linking: non exising node to itself
	EXPECT_TRUE(vfs.link(owner, "id", {747, 0}, {747, 0}).isError());

    // Linking non-existing node to a different non-existing one
	EXPECT_TRUE(vfs.link(owner, "id", {87, 21}, {12, 87}).isError());

    // Linking existing node to to a non-exingsting target
	EXPECT_TRUE(vfs.link(owner, "id", vfs.rootId(), {17, 321}).isError());

    // Linking non-existing node to an existing one
	EXPECT_TRUE(vfs.link(owner, "id", {21, 0}, vfs.rootId()).isError());
}


TEST_F(MockFsTest, unlinkingNodeRemovesNodeWithNoRefTo) {
	auto maybeId = vfs.mknode(vfs.rootId(), "id", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeId.isOk());

	EXPECT_EQ(2U, vfs.size());
	EXPECT_TRUE(vfs.unlink(owner, vfs.rootId(), "id").isOk());
	EXPECT_EQ(1U, vfs.size());

	auto enumerator = vfs.enumerateDirectory(owner, vfs.rootId());
	ASSERT_TRUE(enumerator.isOk());

	uint32 count = 0;
	for (auto e : *enumerator) {
		EXPECT_EQ(*maybeId, e.nodeId);
		EXPECT_EQ("id", e.name.substring(0, 2));
		count += 1;
	}
	EXPECT_EQ(0U, count);
}


TEST_F(MockFsTest, unlinkingNonExistingNameIsNoop) {
	auto maybeId = vfs.mknode(vfs.rootId(), "id", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeId.isOk());

	EXPECT_TRUE(vfs.unlink(owner, vfs.rootId(), "id-some").isOk());

	auto enumerator = vfs.enumerateDirectory(owner, vfs.rootId());
	ASSERT_TRUE(enumerator.isOk());
	uint32 count = 0;
	for (auto e : *enumerator) {
		EXPECT_EQ(*maybeId, e.nodeId);
		EXPECT_EQ("id", e.name.substring(0, 2));
		count += 1;
	}
	EXPECT_EQ(1U, count);
}


TEST_F(MockFsTest, unlinkingOneOfMultimpleLinksIsOk) {
	auto maybeId = vfs.mknode(vfs.rootId(), "id", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeId.isOk());

	auto const nodeId = *maybeId;
	EXPECT_TRUE(vfs.link(owner, "id-2", vfs.rootId(), nodeId).isOk());
	EXPECT_TRUE(vfs.link(owner, "id-3", vfs.rootId(), nodeId).isOk());

	EXPECT_EQ(2U, vfs.size());
	EXPECT_TRUE(vfs.unlink(owner, vfs.rootId(), "id").isOk());
	EXPECT_EQ(2U, vfs.size());

	auto enumerator = vfs.enumerateDirectory(owner, vfs.rootId());
	ASSERT_TRUE(enumerator.isOk());

	uint32 count = 0;
	for (auto e : *enumerator) {
		EXPECT_EQ(nodeId, e.nodeId);
		EXPECT_EQ("id-", e.name.substring(0, 3));
		count += 1;
	}
	EXPECT_EQ(2U, count);
}


TEST_F(MockFsTest, unlinkingFromNonExistingNodeFails) {
	EXPECT_TRUE(vfs.unlink(owner, {61253, 0}, "id-some").isError());
}


TEST_F(MockFsTest, unlinkingEmptyEnumeratedDirectoryIsOK) {
	auto maybeDirId = vfs.createDirectory(vfs.rootId(), "dir", owner);
	ASSERT_TRUE(maybeDirId.isOk());

	auto const dirId = *maybeDirId;
	{
		auto enumerator = vfs.enumerateDirectory(owner, dirId);
		ASSERT_TRUE(enumerator.isOk());

		ASSERT_TRUE(vfs.unlink(owner, vfs.rootId(), "dir").isOk());

		uint32 count = 0;
		for (auto e : *enumerator) {
			EXPECT_EQ("id-", e.name.substring(0, 3));
			count += 1;
		}
		EXPECT_EQ(0U, count);

		// The unlinked directory is not in the tree, but stays alive while it is enumerated
		EXPECT_EQ(1U, vfs.size());
		EXPECT_TRUE(vfs.nodeById(dirId).isNone());
		EXPECT_EQ(0U, _mockFs->nodesDestroyed());
	}

	EXPECT_EQ(1U, vfs.size());
}



TEST_F(MockFsTest, unlinkingNoneEmptyDirectoryIsNotOK) {
	auto maybeDirId = vfs.createDirectory(vfs.rootId(), "dir", owner);
	ASSERT_TRUE(maybeDirId.isOk());

	auto const dirId = *maybeDirId;
	kasofs::Result<INode::Id> maybeId[] = {
		vfs.mknode(dirId, "id-0", fsId, MockFs::dataType(), owner),
		vfs.mknode(dirId, "id-1", fsId, MockFs::dataType(), owner),
		vfs.mknode(dirId, "id-2", fsId, MockFs::dataType(), owner)
	};

	ASSERT_TRUE(maybeId[0].isOk());
	ASSERT_TRUE(maybeId[1].isOk());
	ASSERT_TRUE(maybeId[2].isOk());

	ASSERT_TRUE(vfs.unlink(owner, vfs.rootId(), "dir").isError());
}


TEST_F(MockFsTest, unlinkingOpenFileRemovesNodeFromIndex) {
	auto maybeId = vfs.mknode(vfs.rootId(), "id", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeId.isOk());

	auto maybeOpenedFile = vfs.open(owner, *maybeId, Permissions::WRITE);
	ASSERT_TRUE(maybeOpenedFile.isOk());

	// Test case - unlink file, while it is open, and make sure it is not discoverable
	EXPECT_TRUE(vfs.unlink(owner, vfs.rootId(), "id").isOk());
	EXPECT_TRUE(vfs.nodeById(maybeId).isNone());

	char msg[] = "other-message";
	auto& file = *maybeOpenedFile;
	EXPECT_TRUE(file.write(wrapMemory(msg)));
	EXPECT_EQ(sizeof(msg), file.size().unwrap());
}


TEST_F(MockFsTest, linkingOwnsName) {
	char linkName[16];
	strncpy(linkName, "name1", sizeof(linkName));

	auto maybeId = vfs.mknode(vfs.rootId(), linkName, fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeId.isOk());

	strncpy(linkName, "eman3", sizeof(linkName));

	EXPECT_EQ(2U, vfs.size());

	auto enumerator = vfs.enumerateDirectory(owner, vfs.rootId());
	ASSERT_TRUE(enumerator.isOk());
	uint32 count = 0;
	for (auto e : *enumerator) {
		EXPECT_EQ(*maybeId, e.nodeId);
		EXPECT_EQ("name1", e.name);
		count += 1;
	}
	EXPECT_EQ(1U, count);
}


TEST_F(MockFsTest, makingMockNodes) {
    // Make a regular data node
	auto maybeId = vfs.mknode(vfs.rootId(), "id", fsId, MockFs::dataType(), owner);
	EXPECT_TRUE(maybeId.isOk());

//    EXPECT_EQ(2U, vfs.size());
//    EXPECT_EQ(1, *vfs.countEntries(User{0,0}, vfs.rootId()));

    // Make a regular data node
//    auto maybeGen = vfs.mknode(INode::Type::Data, owner, FilePermissions{0777}, vfs.rootId(), "generation");
//    EXPECT_TRUE(maybeGen.isOk());
//    EXPECT_EQ(3U, vfs.size());
//    EXPECT_EQ(2, *vfs.countEntries(User{0,0}, vfs.rootId()));

    // Make a regular Directory node
//    auto maybeDir = vfs.mknode(INode::Type::Directory, owner, FilePermissions{0777}, vfs.rootId(), "dir");
//    EXPECT_TRUE(maybeDir.isOk());
//    EXPECT_EQ(4U, vfs.size());
//    EXPECT_EQ(3, *vfs.countEntries(User{0,0}, vfs.rootId()));

    // Make a regular Data node in a directory
//    auto maybeDataInDir = vfs.mknode(INode::Type::Data, owner, FilePermissions{0777}, *maybeDir, "data");
//    EXPECT_TRUE(maybeDataInDir.isOk());
//    EXPECT_EQ(5U, vfs.size());
//    EXPECT_EQ(3, *vfs.countEntries(User{0,0}, vfs.rootId()));

    // Make a Synth node in a directory
//    auto maybeSynthInDir = vfs.mknode(User{0,0}, *maybeDir, "synth", FilePermissions{0777},
//                                        []() { return ByteReader{}; },
//                                        []() { return ByteWriter{}; });
//    EXPECT_TRUE(maybeSynthInDir.isOk());
//    EXPECT_EQ(6U, vfs.size());


//    EXPECT_TRUE(vfs.findEntry(vfs.rootId(), "id").isSome());
//    EXPECT_TRUE(vfs.findEntry(vfs.rootId(), "generation").isSome());
//    EXPECT_TRUE(vfs.findEntry(vfs.rootId(), "dir").isSome());

//    EXPECT_TRUE(vfs.findEntry(vfs.rootId(), "data").isNone());
//    EXPECT_TRUE(vfs.findEntry(vfs.rootId(), "synth").isNone());

//    auto dirNode = vfs.nodeById(*maybeDir);
//    ASSERT_TRUE(dirNode.isSome());
//    EXPECT_TRUE(vfs.findEntry(*maybeDir, "data").isSome());
//    EXPECT_TRUE(vfs.findEntry(*maybeDir, "synth").isSome());
}


TEST_F(MockFsTest, makingNodeInNonExistingDirFails) {
	EXPECT_TRUE(vfs.mknode({321, 0}, "id", fsId, MockFs::dataType(), owner).isError());
}


TEST_F(MockFsTest, makingNodeWithoutDirectoryWritePermissionFails) {
	EXPECT_TRUE(vfs.mknode(vfs.rootId(), "id", fsId, MockFs::dataType(), User{31, 0}).isError());
}


TEST_F(MockFsTest, enumeratingNonDirectoryFails) {
	// Make a regular data node
	auto maybeId = vfs.mknode(vfs.rootId(), "id", fsId, MockFs::dataType(), owner);
	EXPECT_TRUE(maybeId.isOk());

	ASSERT_TRUE(vfs.enumerateDirectory(owner, *maybeId).isError());
}


/*
TEST(TestVfs, testDataNodesRelocatable) {
    auto owner = User{0,0};
    auto vfs = Vfs{owner, FilePermissions{0666}};
//    ASSERT_EQ(1U, vfs.size());

    auto maybeId = vfs.mknode(INode::Type::Data, owner, FilePermissions{0777}, vfs.rootId(), "data0");
    ASSERT_TRUE(maybeId.isOk());
//    ASSERT_EQ(2U, vfs.size());

    {
        auto maybeNode = vfs.nodeById(*maybeId);
        ASSERT_TRUE(maybeNode);

        auto* node = *maybeNode;
        EXPECT_EQ(0, node->length());
        char msg[] = "hello";
        node->writer(owner).then([msg](auto&& writer) { writer.write(wrapMemory(msg).slice(0, strlen(msg))); });

        EXPECT_EQ(strlen(msg), node->length());
    }

    auto maybeId2 = vfs.mknode(INode::Type::Data, owner, FilePermissions{0777}, vfs.rootId(), "data1");
    ASSERT_TRUE(maybeId2.isOk());
//    ASSERT_EQ(3U, vfs.size());

    {
        auto maybeNode = vfs.nodeById(*maybeId2);
        ASSERT_TRUE(maybeNode);

        auto* node = *maybeNode;
        EXPECT_EQ(0, node->length());
        char msg[] = "some other message";
        node->writer(owner).then([msg](auto&& writer) { writer.write(wrapMemory(msg)); });
        EXPECT_EQ(strlen(msg), node->length());
    }

    auto maybeNode0 = vfs.nodeById(*maybeId);
    ASSERT_TRUE(maybeNode0);

    auto* node0 = *maybeNode0;
    EXPECT_EQ(5, node0->length());

    char buffer[512];
    auto bufferView = wrapMemory(buffer);
    node0->reader(owner).then([bufferView, node0](auto&& reader) { reader.read(bufferView, node0->length()); });

    buffer[node0->length()] = 0;
    EXPECT_STREQ("hello", buffer);

    strcpy(buffer, "Completely different");
    node0->writer(owner).then([buffer](auto&& writer) { writer.write(wrapMemory(buffer)); });

    EXPECT_EQ(strlen(buffer), node0->length());

    char msg2[] = "some other message";
    auto maybeNode2 = vfs.nodeById(*maybeId2);
    ASSERT_TRUE(maybeNode2);
    auto* node2 = *maybeNode2;
//    node2->writer().write(wrapMemory(msg2));
    EXPECT_EQ(strlen(msg2), node2->length());
}
*/

TEST_F(MockFsTest, testWalkEmptyDir) {
	int count = 0;
	Entry resultEntry{"", {0, 0}};
	INode resultNode = *vfs.nodeById(vfs.rootId());

	EXPECT_TRUE(vfs.walk(owner, vfs.rootId(), Path{},
						 [&](Entry e, INode node) { resultEntry = e; resultNode = node; count += 1; }));
	EXPECT_EQ(0, count);
	EXPECT_EQ(vfs.rootId(), resultEntry.nodeId);
	EXPECT_EQ("", resultEntry.name);
}


TEST_F(MockFsTest, testWalkNonExistentEntry) {
	int count = 0;
	Entry resultEntry{"", {0, 0}};
	INode resultNode = *vfs.nodeById(vfs.rootId());

	EXPECT_FALSE(vfs.walk(owner, vfs.rootId(), *makePath("dir0"),
						 [&](Entry e, INode node) { resultEntry = e; resultNode = node; count += 1; }));
	EXPECT_EQ(0, count);
	EXPECT_EQ(vfs.rootId(), resultEntry.nodeId);
	EXPECT_EQ("", resultEntry.name);
}

TEST_F(MockFsTest, testWalk) {
	auto maybeDirId0 = vfs.createDirectory(vfs.rootId(), "dir0", owner, FilePermissions{0777});
	auto maybeDirId1 = vfs.createDirectory(vfs.rootId(), "dir1", owner, FilePermissions{0700});
    ASSERT_TRUE(maybeDirId0.isOk());
    ASSERT_TRUE(maybeDirId1.isOk());

	auto maybeDir0Id1 =  vfs.createDirectory(*maybeDirId0, "dir0", owner, FilePermissions{0777});
	ASSERT_TRUE(maybeDir0Id1.isOk());

	auto maybeData0Id0 = vfs.mknode(*maybeDirId0, "data0", fsId, MockFs::dataType(), owner);
	auto maybeData0Id1 = vfs.mknode(*maybeDirId0, "data1", fsId, MockFs::dataType(), owner);
	auto maybeData1Id0 = vfs.mknode(*maybeDirId1, "data0", fsId, MockFs::dataType(), owner);
	auto maybeData1Id1 = vfs.mknode(*maybeDirId1, "data1", fsId, MockFs::dataType(), owner);

    ASSERT_TRUE(maybeData0Id0.isOk());
    ASSERT_TRUE(maybeData0Id1.isOk());
    ASSERT_TRUE(maybeData1Id0.isOk());
    ASSERT_TRUE(maybeData1Id1.isOk());
	ASSERT_EQ(8U, vfs.size());

	{
		Entry resultEntry{".", vfs.rootId()};
		int count = 0;
		EXPECT_TRUE(vfs.walk(owner, vfs.rootId(), *makePath("dir0"),
							 [&count, &resultEntry](Entry e, auto const&) { resultEntry = e; count += 1; }));
		EXPECT_EQ(1, count);
		EXPECT_EQ(*maybeDirId0, resultEntry.nodeId);
	}

	{
		Entry resultEntry{".", vfs.rootId()};
		int count = 0;
		EXPECT_TRUE(vfs.walk(owner, vfs.rootId(), *makePath("dir0", "data0"),
							 [&count, &resultEntry](Entry e, auto const&) { resultEntry = e; count += 1; }));
		EXPECT_EQ(2, count);
		EXPECT_EQ(*maybeData0Id0, resultEntry.nodeId);
	}

	{
		Entry resultEntry{".", vfs.rootId()};
		int count = 0;
		EXPECT_TRUE(vfs.walk(owner, vfs.rootId(), *makePath("dir0", "dir0"),
							 [&count, &resultEntry](Entry e, auto const&) { resultEntry = e; count += 1; }));
		EXPECT_EQ(2, count);
		EXPECT_EQ(*maybeDir0Id1, resultEntry.nodeId);
	}

	{
		Entry resultEntry{".", vfs.rootId()};
		int count = 0;
		EXPECT_TRUE(vfs.walk(owner, vfs.rootId(), *makePath("dir1", "data0"),
							 [&count, &resultEntry](Entry e, auto const&) { resultEntry = e; count += 1; }));
		EXPECT_EQ(2, count);
		EXPECT_EQ(*maybeData1Id0, resultEntry.nodeId);
	}

	{
		Entry resultEntry{".", vfs.rootId()};
		int count = 0;
		EXPECT_TRUE(vfs.walk(owner, vfs.rootId(), *makePath("dir1", "data0"),
							 [&count, &resultEntry](Entry e, auto const&) { resultEntry = e; count += 1; }));
		EXPECT_EQ(2, count);
		EXPECT_EQ(*maybeData1Id0, resultEntry.nodeId);
	}

	{
		Entry resultEntry{".", vfs.rootId()};
		int count = 0;
		EXPECT_FALSE(vfs.walk(owner, vfs.rootId(), *makePath("dir1", "data7"),
							 [&count, &resultEntry](Entry e, auto const&) { resultEntry = e; count += 1; }));
		EXPECT_EQ(1, count);
		EXPECT_EQ(*maybeDirId1, resultEntry.nodeId);
	}

	{
		Entry resultEntry{".", vfs.rootId()};
		int count = -3;
		EXPECT_FALSE(vfs.walk(User{9, 1}, vfs.rootId(), *makePath("dir1", "data0"),
							  [&count, &resultEntry](Entry e, auto const&) { resultEntry = e; count += 1; }));
		EXPECT_EQ(-3, count);
		EXPECT_EQ(vfs.rootId(), resultEntry.nodeId);
	}
}


TEST_F(MockFsTest, testPremissionsInheritence) {
	auto maybeNodeId = vfs.mknode(vfs.rootId(), "data", fsId, MockFs::dataType(), owner, FilePermissions{0777});
	auto maybeNode = vfs.nodeById(maybeNodeId);
	ASSERT_TRUE(maybeNode);

	auto const& node = *maybeNode;
	EXPECT_EQ(0640, node.permissions);
}


TEST_F(MockFsTest, testFileWriteUpdatesSize) {
	auto maybeNodeId = vfs.mknode(vfs.rootId(), "str1", fsId, MockFs::dataType(), owner);
    ASSERT_TRUE(maybeNodeId);

	auto const nodeId = *maybeNodeId;
    {
		auto maybeNode = vfs.nodeById(maybeNodeId);
        ASSERT_TRUE(maybeNode);

		auto const& node = *maybeNode;
		EXPECT_EQ(5U, node.dataSize);
		EXPECT_EQ(0640, node.permissions);
    }

	char msg[] = "other-message";
	auto buf = wrapMemory(msg);
	{
		auto maybeFile = vfs.open(owner, nodeId, Permissions::READ | Permissions::WRITE);
		ASSERT_TRUE(maybeFile.isOk());
		ASSERT_TRUE((*maybeFile).write(buf).isOk());

		// Note: file is closed after this point
	}

    {
		auto maybeNode = vfs.nodeById(nodeId);
        ASSERT_TRUE(maybeNode);
		auto& node = *maybeNode;
		EXPECT_EQ(buf.size(), node.dataSize);

		auto maybeReadFile = vfs.open(owner, nodeId, Permissions::READ);
		ASSERT_TRUE(maybeReadFile.isOk());

		char readBuf[32];
		auto wrappedReadBuf = wrapMemory(readBuf);
		wrappedReadBuf.fill(0);
		ASSERT_TRUE((*maybeReadFile).read(wrappedReadBuf).isOk());
		EXPECT_STREQ(msg, readBuf);
    }

	// TODO(abbyssoul): Write few more bytes to test writeOffset works
}



TEST_F(MockFsTest, stringFs) {
	auto maybeNodeId = vfs.mknode(vfs.rootId(), "str1", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeNodeId);

	char destBuffer[32];
	auto dest = wrapMemory(destBuffer);
	dest.fill(0);

	auto maybeFile = vfs.open(owner, *maybeNodeId, Permissions::READ);
	ASSERT_TRUE(maybeFile);
	ASSERT_TRUE((*maybeFile).read(dest));

	// TODO(abbyssoul): Read few more bytes to test readOffset works

	destBuffer[31] = 0;
	EXPECT_STREQ("hello", destBuffer);
}


TEST_F(MockFsTest, movingOpenFilesOk) {
	auto maybeNodeId = vfs.mknode(vfs.rootId(), "str1", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeNodeId);

	{
		EXPECT_EQ(_mockFs->filesOpen(), 0U);
		std::vector<File> openFiles;

		auto const nodeId = *maybeNodeId;
		{
			auto maybeFile = vfs.open(owner, nodeId, Permissions::READ);
			ASSERT_TRUE(maybeFile.isOk());
			EXPECT_EQ(_mockFs->filesOpen(), 1U);
			EXPECT_EQ(_mockFs->filesClosed(), 0U);

			openFiles.emplace_back(maybeFile.moveResult());
			EXPECT_EQ(_mockFs->filesOpen(), 1U);
			EXPECT_EQ(_mockFs->filesClosed(), 0U);
		}

		EXPECT_EQ(_mockFs->filesOpen(), 1U);
		EXPECT_EQ(_mockFs->filesClosed(), 0U);
	}

	EXPECT_EQ(_mockFs->filesOpen(), 1U);
	EXPECT_EQ(_mockFs->filesClosed(), 1U);
}



TEST_F(MockFsTest, creatingDirectoryIsOK) {
	auto maybeDirId = vfs.createDirectory(vfs.rootId(), "dir", owner);
	ASSERT_TRUE(maybeDirId.isOk());
	EXPECT_EQ(2U, vfs.size());

	auto const dirId = *maybeDirId;
	kasofs::Result<INode::Id> maybeId[] = {
		vfs.mknode(dirId, "id-0", fsId, MockFs::dataType(), owner),
		vfs.mknode(dirId, "id-1", fsId, MockFs::dataType(), owner),
		vfs.mknode(dirId, "id-2", fsId, MockFs::dataType(), owner)
	};

	ASSERT_TRUE(maybeId[0].isOk());
	ASSERT_TRUE(maybeId[1].isOk());
	ASSERT_TRUE(maybeId[2].isOk());
	EXPECT_EQ(5U, vfs.size());

	auto enumerator = vfs.enumerateDirectory(owner, dirId);
	ASSERT_TRUE(enumerator.isOk());

	uint32 count = 0;
	for (auto e : *enumerator) {
		EXPECT_EQ("id-", e.name.substring(0, 3));
		count += 1;
	}
	EXPECT_EQ(3U, count);
}


TEST_F(MockFsTest, renamingKeepsTheNode) {
	auto maybeId = vfs.mknode(vfs.rootId(), "old", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeId.isOk());

	ASSERT_TRUE(vfs.rename(owner, vfs.rootId(), "old", "new").isOk());
	EXPECT_TRUE(vfs.lookup(vfs.rootId(), "old").isNone());

	auto const maybeEntry = vfs.lookup(vfs.rootId(), "new");
	ASSERT_TRUE(maybeEntry.isSome());
	EXPECT_EQ(*maybeId, (*maybeEntry).nodeId);
	EXPECT_EQ(StringView{"new"}, (*maybeEntry).name);

	auto const maybeNode = vfs.nodeById(*maybeId);
	ASSERT_TRUE(maybeNode.isSome());
	EXPECT_EQ(1U, (*maybeNode).nLinks);
	EXPECT_EQ(2U, vfs.size());
}

TEST_F(MockFsTest, renamingNonEmptyDirectoryIsOk) {
	auto maybeDirId = vfs.createDirectory(vfs.rootId(), "dir", owner);
	ASSERT_TRUE(maybeDirId.isOk());
	ASSERT_TRUE(vfs.mknode(*maybeDirId, "file", fsId, MockFs::dataType(), owner).isOk());

	ASSERT_TRUE(vfs.rename(owner, vfs.rootId(), "dir", "renamed").isOk());

	auto const maybeEntry = vfs.lookup(vfs.rootId(), "renamed");
	ASSERT_TRUE(maybeEntry.isSome());
	EXPECT_TRUE(vfs.lookup((*maybeEntry).nodeId, "file").isSome());
}

TEST_F(MockFsTest, renamingOntoExistingNameFails) {
	ASSERT_TRUE(vfs.mknode(vfs.rootId(), "a", fsId, MockFs::dataType(), owner).isOk());
	ASSERT_TRUE(vfs.mknode(vfs.rootId(), "b", fsId, MockFs::dataType(), owner).isOk());

	EXPECT_TRUE(vfs.rename(owner, vfs.rootId(), "a", "b").isError());
	EXPECT_TRUE(vfs.lookup(vfs.rootId(), "a").isSome());
	EXPECT_TRUE(vfs.lookup(vfs.rootId(), "b").isSome());
}

TEST_F(MockFsTest, renamingCanReplaceFile) {
	auto const maybeA = vfs.mknode(vfs.rootId(), "a", fsId, MockFs::dataType(), owner);
	auto const maybeB = vfs.mknode(vfs.rootId(), "b", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeA.isOk() && maybeB.isOk());

	ASSERT_TRUE(vfs.rename(owner, vfs.rootId(), "a", "b", Vfs::RenameMode::Replace).isOk());
	EXPECT_TRUE(vfs.lookup(vfs.rootId(), "a").isNone());
	EXPECT_EQ(*maybeA, (*vfs.lookup(vfs.rootId(), "b")).nodeId);
	EXPECT_EQ(1U, (*vfs.nodeById(*maybeA)).nLinks);
	EXPECT_TRUE(vfs.nodeById(*maybeB).isNone());  // The replaced file is gone
	EXPECT_EQ(2U, vfs.size());
}

TEST_F(MockFsTest, renamingOntoLinkToSameNodeKeepsBoth) {
	auto const maybeId = vfs.mknode(vfs.rootId(), "a", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeId.isOk());
	ASSERT_TRUE(vfs.link(owner, "b", vfs.rootId(), *maybeId).isOk());

	ASSERT_TRUE(vfs.rename(owner, vfs.rootId(), "a", "b", Vfs::RenameMode::Replace).isOk());
	EXPECT_TRUE(vfs.lookup(vfs.rootId(), "a").isSome());
	EXPECT_TRUE(vfs.lookup(vfs.rootId(), "b").isSome());
	EXPECT_EQ(2U, (*vfs.nodeById(*maybeId)).nLinks);
}

TEST_F(MockFsTest, renamingThatCanNotReplaceChangesNothing) {
	auto const maybeDir = vfs.createDirectory(vfs.rootId(), "dir", owner);
	auto const maybeFull = vfs.createDirectory(vfs.rootId(), "full", owner);
	ASSERT_TRUE(maybeDir.isOk() && maybeFull.isOk());
	ASSERT_TRUE(vfs.mknode(vfs.rootId(), "file", fsId, MockFs::dataType(), owner).isOk());
	ASSERT_TRUE(vfs.mknode(*maybeFull, "inner", fsId, MockFs::dataType(), owner).isOk());

	auto const replace = [this](StringView from, StringView to) {
		return vfs.rename(owner, vfs.rootId(), from, to, Vfs::RenameMode::Replace);
	};
	EXPECT_TRUE(replace("file", "dir").isError());
	EXPECT_TRUE(replace("dir", "file").isError());
	EXPECT_TRUE(replace("dir", "full").isError());
	EXPECT_TRUE(replace("missing", "file").isError());
	for (auto const name : {"dir", "full", "file"}) {
		EXPECT_TRUE(vfs.lookup(vfs.rootId(), name).isSome()) << name;
	}

	// An empty directory can be replaced
	EXPECT_TRUE(replace("full", "dir").isOk());
	EXPECT_TRUE(vfs.nodeById(*maybeDir).isNone());
	EXPECT_EQ(*maybeFull, (*vfs.lookup(vfs.rootId(), "dir")).nodeId);
}

TEST_F(MockFsTest, linksHaveTheirOwnIdentity) {
	auto const maybeId = vfs.mknode(vfs.rootId(), "a", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeId.isOk());
	ASSERT_TRUE(vfs.link(owner, "b", vfs.rootId(), *maybeId).isOk());

	auto const linkA = (*vfs.lookup(vfs.rootId(), "a")).linkId;
	auto const linkB = (*vfs.lookup(vfs.rootId(), "b")).linkId;
	EXPECT_NE(NoLink, linkA);
	EXPECT_NE(linkA, linkB);

	// A renamed link is the same link
	ASSERT_TRUE(vfs.rename(owner, vfs.rootId(), "a", "c").isOk());
	EXPECT_EQ(StringView{"c"}, (*vfs.entryByLink(vfs.rootId(), linkA)).name);
	EXPECT_EQ(StringView{"b"}, (*vfs.entryByLink(vfs.rootId(), linkB)).name);

	// A link made anew is not
	ASSERT_TRUE(vfs.unlink(owner, vfs.rootId(), "c").isOk());
	ASSERT_TRUE(vfs.link(owner, "c", vfs.rootId(), *maybeId).isOk());
	EXPECT_TRUE(vfs.entryByLink(vfs.rootId(), linkA).isNone());
	EXPECT_TRUE(vfs.entryByLink(vfs.rootId(), NoLink).isNone());
}

TEST_F(MockFsTest, syncNeedsDriverSupport) {
	auto const maybeMock = vfs.mknode(vfs.rootId(), "mock", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeMock.isOk());
	auto maybeMockFile = vfs.open(owner, *maybeMock, Permissions::WRITE);
	ASSERT_TRUE(maybeMockFile.isOk());
	EXPECT_TRUE((*maybeMockFile).sync().isError());

	auto const maybeRamFs = vfs.registerFilesystem<RamFS>(4096);
	ASSERT_TRUE(maybeRamFs.isOk());
	auto const maybeRam = vfs.mknode(vfs.rootId(), "ram", *maybeRamFs, RamFS::kNodeType, owner);
	ASSERT_TRUE(maybeRam.isOk());
	auto maybeRamFile = vfs.open(owner, *maybeRam, Permissions::WRITE);
	ASSERT_TRUE(maybeRamFile.isOk());
	EXPECT_TRUE((*maybeRamFile).sync().isOk());
}

TEST_F(MockFsTest, renamingMissingNameFails) {
	EXPECT_TRUE(vfs.rename(owner, vfs.rootId(), "missing", "new").isError());
}

TEST_F(MockFsTest, renamingRequiresWritePermissions) {
	auto maybeDirId = vfs.createDirectory(vfs.rootId(), "dir", owner, 0755);
	ASSERT_TRUE(maybeDirId.isOk());
	ASSERT_TRUE(vfs.mknode(*maybeDirId, "file", fsId, MockFs::dataType(), owner).isOk());

	EXPECT_TRUE(vfs.rename(User{1, 2}, *maybeDirId, "file", "other").isError());
	EXPECT_TRUE(vfs.lookup(*maybeDirId, "file").isSome());
}

TEST_F(MockFsTest, entryOfFindsCurrentNameOfNode) {
	auto maybeId = vfs.mknode(vfs.rootId(), "old", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeId.isOk());

	auto maybeEntry = vfs.entryOf(vfs.rootId(), *maybeId);
	ASSERT_TRUE(maybeEntry.isSome());
	EXPECT_EQ(StringView{"old"}, (*maybeEntry).name);

	ASSERT_TRUE(vfs.rename(owner, vfs.rootId(), "old", "new").isOk());
	maybeEntry = vfs.entryOf(vfs.rootId(), *maybeId);
	ASSERT_TRUE(maybeEntry.isSome());
	EXPECT_EQ(StringView{"new"}, (*maybeEntry).name);

	ASSERT_TRUE(vfs.unlink(owner, vfs.rootId(), "new").isOk());
	EXPECT_TRUE(vfs.entryOf(vfs.rootId(), *maybeId).isNone());
}


TEST_F(MockFsTest, fileOpenForReadingCanNotBeWritten) {
	auto maybeNodeId = vfs.mknode(vfs.rootId(), "str1", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeNodeId);

	auto maybeFile = vfs.open(owner, *maybeNodeId, Permissions::READ);
	ASSERT_TRUE(maybeFile.isOk());

	char msg[] = "other-message";
	EXPECT_TRUE((*maybeFile).write(wrapMemory(msg)).isError());
	EXPECT_TRUE((*maybeFile).truncate(0).isError());
}

TEST_F(MockFsTest, removingNodeKeepsOtherNodesReachable) {
	// Removing a node used to shift every later node in the index, so their ids stopped resolving
	auto maybeFirst = vfs.mknode(vfs.rootId(), "first", fsId, MockFs::dataType(), owner);
	auto maybeSecond = vfs.mknode(vfs.rootId(), "second", fsId, MockFs::dataType(), owner);
	auto maybeThird = vfs.mknode(vfs.rootId(), "third", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeFirst.isOk());
	ASSERT_TRUE(maybeSecond.isOk());
	ASSERT_TRUE(maybeThird.isOk());

	ASSERT_TRUE(vfs.unlink(owner, vfs.rootId(), "first").isOk());
	EXPECT_TRUE(vfs.nodeById(*maybeFirst).isNone());
	EXPECT_TRUE(vfs.nodeById(*maybeSecond).isSome());
	EXPECT_TRUE(vfs.nodeById(*maybeThird).isSome());
	EXPECT_TRUE(vfs.walk(owner, vfs.rootId(), *makePath("third")).isOk());
	EXPECT_EQ(3U, vfs.size());

	// A removed node is destroyed by its driver
	EXPECT_EQ(1U, _mockFs->nodesDestroyed());
}

TEST_F(MockFsTest, unlinkedOpenFileIsDestroyedWhenClosed) {
	auto maybeId = vfs.mknode(vfs.rootId(), "id", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeId.isOk());
	{
		auto maybeFile = vfs.open(owner, *maybeId, Permissions::WRITE);
		ASSERT_TRUE(maybeFile.isOk());
		ASSERT_TRUE(vfs.unlink(owner, vfs.rootId(), "id").isOk());

		// Still alive while open
		EXPECT_EQ(0U, _mockFs->nodesDestroyed());
		char msg[] = "data";
		EXPECT_TRUE((*maybeFile).write(wrapMemory(msg)).isOk());
	}

	EXPECT_EQ(1U, _mockFs->nodesDestroyed());
}

TEST_F(MockFsTest, makingNodeWithExistingNameCreatesNothing) {
	ASSERT_TRUE(vfs.mknode(vfs.rootId(), "id", fsId, MockFs::dataType(), owner).isOk());
	EXPECT_TRUE(vfs.mknode(vfs.rootId(), "id", fsId, MockFs::dataType(), owner).isError());

	EXPECT_EQ(1U, _mockFs->nodesCreated());
	EXPECT_EQ(0U, _mockFs->nodesDestroyed());
	EXPECT_EQ(2U, vfs.size());
}

TEST_F(MockFsTest, openFileSeesChangesMadeThroughVfs) {
	auto maybeId = vfs.mknode(vfs.rootId(), "id", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeId.isOk());

	{
		auto maybeFile = vfs.open(owner, *maybeId, Permissions::READ);
		ASSERT_TRUE(maybeFile.isOk());

		auto node = *vfs.nodeById(*maybeId);
		node.permissions = FilePermissions{0600};
		ASSERT_TRUE(vfs.updateNode(*maybeId, node).isOk());

		auto const stat = (*maybeFile).stat();
		ASSERT_TRUE(stat.isOk());
		EXPECT_EQ(FilePermissions{0600}, (*stat).permissions);
	}

	// Closing the file does not restore what it saw when it was opened
	EXPECT_EQ(FilePermissions{0600}, (*vfs.nodeById(*maybeId)).permissions);
}

TEST(TestVfs, ramFsTruncate) {
	auto vfs = Vfs{User{0, 0}, FilePermissions{0777}};
	auto maybeRamFs = vfs.registerFilesystem<RamFS>(4096);
	ASSERT_TRUE(maybeRamFs.isOk());
	auto maybeId = vfs.mknode(vfs.rootId(), "ram", *maybeRamFs, RamFS::kNodeType, User{0, 0});
	ASSERT_TRUE(maybeId.isOk());

	auto maybeFile = vfs.open(User{0, 0}, *maybeId, Permissions::READ | Permissions::WRITE);
	ASSERT_TRUE(maybeFile.isOk());
	auto& file = *maybeFile;

	char msg[] = "hello";
	ASSERT_TRUE(file.write(wrapMemory(msg, 5)).isOk());
	auto const versionAfterWrite = (*file.stat()).version;

	ASSERT_TRUE(file.truncate(2).isOk());
	EXPECT_EQ(2U, (*file.stat()).dataSize);
	EXPECT_EQ(2U, (*vfs.nodeById(*maybeId)).dataSize);
	EXPECT_LT(versionAfterWrite, (*file.stat()).version);

	ASSERT_TRUE(file.truncate(4).isOk());  // Extends with zeros
	char readBuffer[8] = {};
	ASSERT_TRUE(file.read(wrapMemory(readBuffer)).isOk());
	EXPECT_EQ('h', readBuffer[0]);
	EXPECT_EQ('e', readBuffer[1]);
	EXPECT_EQ(0, readBuffer[2]);
}


TEST_F(MockFsTest, walkFollowsDotAndDotDot) {
	auto maybeDir = vfs.createDirectory(vfs.rootId(), "dir", owner);
	ASSERT_TRUE(maybeDir.isOk());
	auto maybeSub = vfs.createDirectory(*maybeDir, "sub", owner);
	ASSERT_TRUE(maybeSub.isOk());
	ASSERT_TRUE(vfs.mknode(*maybeDir, "file", fsId, MockFs::dataType(), owner).isOk());

	ASSERT_TRUE(vfs.parentOf(*maybeSub).isSome());
	EXPECT_EQ(*maybeDir, *vfs.parentOf(*maybeSub));
	EXPECT_EQ(vfs.rootId(), *vfs.parentOf(*maybeDir));
	EXPECT_EQ(vfs.rootId(), *vfs.parentOf(vfs.rootId()));

	auto walked = vfs.walk(owner, vfs.rootId(), *makePath("dir", "sub", "..", ".", "file"));
	ASSERT_TRUE(walked.isOk());
	EXPECT_EQ(StringView{"file"}, (*walked).name);

	// '..' of the root is the root
	auto atRoot = vfs.walk(owner, vfs.rootId(), *makePath("..", ".."));
	ASSERT_TRUE(atRoot.isOk());
	EXPECT_EQ(vfs.rootId(), (*atRoot).nodeId);
}

TEST_F(MockFsTest, unlinkedDirectoryHasNoParent) {
	auto maybeDir = vfs.createDirectory(vfs.rootId(), "dir", owner);
	ASSERT_TRUE(maybeDir.isOk());
	ASSERT_TRUE(vfs.unlink(owner, vfs.rootId(), "dir").isOk());

	EXPECT_TRUE(vfs.parentOf(*maybeDir).isNone());
}


static_assert(!std::is_copy_constructible_v<EntriesEnumerator>, "A copy would release a pin it does not hold");
static_assert(!std::is_copy_assignable_v<EntriesEnumerator>);
static_assert(std::is_nothrow_move_constructible_v<EntriesEnumerator>);
static_assert(std::is_nothrow_move_assignable_v<EntriesEnumerator>);


TEST_F(MockFsTest, movedEnumeratorKeepsItsDirectory) {
	auto maybeDir = vfs.createDirectory(vfs.rootId(), "dir", owner);
	ASSERT_TRUE(maybeDir.isOk());
	auto const nEntries = [](EntriesEnumerator const& entries) {
		uint32 count = 0;
		for (auto e : entries) {
			count += e.name.empty() ? 0 : 1;
		}
		return count;
	};

	{
		auto maybeEntries = vfs.enumerateDirectory(owner, *maybeDir);
		ASSERT_TRUE(maybeEntries.isOk());
		auto survivor = EntriesEnumerator{maybeEntries.moveResult()};
		{
			auto other = vfs.enumerateDirectory(owner, *maybeDir);
			ASSERT_TRUE(other.isOk());
			auto const shorterLived = EntriesEnumerator{other.moveResult()};
			ASSERT_TRUE(vfs.unlink(owner, vfs.rootId(), "dir").isOk());
			EXPECT_EQ(0U, nEntries(shorterLived));
		}

		// Neither the handle that is gone nor the ones moved from released the pin of the one that is left
		EXPECT_EQ(0U, nEntries(survivor));
		ASSERT_TRUE(vfs.link(owner, "again", vfs.rootId(), *maybeDir).isOk());
		ASSERT_TRUE(vfs.unlink(owner, vfs.rootId(), "again").isOk());

		// Assigned over, it keeps the other directory
		ASSERT_TRUE(vfs.mknode(vfs.rootId(), "file", fsId, MockFs::dataType(), owner).isOk());
		auto maybeRoot = vfs.enumerateDirectory(owner, vfs.rootId());
		ASSERT_TRUE(maybeRoot.isOk());
		survivor = maybeRoot.moveResult();
		EXPECT_EQ(1U, nEntries(survivor));
	}

	// With the last handle the directory is gone for good
	EXPECT_TRUE(vfs.link(owner, "again", vfs.rootId(), *maybeDir).isError());
}


TEST_F(MockFsTest, driverInUseCanNotBeUnregistered) {
	auto const isBusy = [this]() {
		auto const result = vfs.unregisterFileSystem(fsId);
		return result.isError() && result.getError() == makeError(GenericError::BUSY, "test");
	};

	{
		auto maybeId = vfs.mknode(vfs.rootId(), "id", fsId, MockFs::dataType(), owner);
		ASSERT_TRUE(maybeId.isOk());
		ASSERT_TRUE(isBusy());  // A linked node

		auto maybeFile = vfs.open(owner, *maybeId, Permissions::READ);
		ASSERT_TRUE(maybeFile.isOk());
		ASSERT_TRUE(vfs.unlink(owner, vfs.rootId(), "id").isOk());
		ASSERT_TRUE(isBusy());  // An open file

		char buffer[8];
		EXPECT_TRUE((*maybeFile).read(wrapMemory(buffer)).isOk());
	}
	EXPECT_EQ(_mockFs->filesOpen(), _mockFs->filesClosed());
	EXPECT_EQ(_mockFs->nodesCreated(), _mockFs->nodesDestroyed());

	EXPECT_TRUE(vfs.unregisterFileSystem(fsId).isOk());
	EXPECT_TRUE(vfs.findFs(fsId).isNone());
	EXPECT_TRUE(vfs.unregisterFileSystem(fsId).isError());
	EXPECT_TRUE(vfs.mknode(vfs.rootId(), "id", fsId, MockFs::dataType(), owner).isError());

	SetUp();  // TearDown looks at the driver
}

TEST_F(MockFsTest, directoryDriverIsTheOneInUse) {
	EXPECT_TRUE(vfs.unregisterFileSystem(DirFs::kTypeId).isError());

	// The driver that can be found is the one that has the directories
	ASSERT_TRUE(vfs.createDirectory(vfs.rootId(), "dir", owner).isOk());
	auto const maybeDriver = vfs.findFs(DirFs::kTypeId);
	ASSERT_TRUE(maybeDriver.isSome());
	auto const& driver = *static_cast<DirFs*>(*maybeDriver);
	EXPECT_EQ(1U, driver.countEntries(*vfs.nodeById(vfs.rootId())));

	// It stays the same one when the VFS is moved
	auto const other = Vfs{mv(vfs)};
	EXPECT_EQ(*maybeDriver, *other.findFs(DirFs::kTypeId));
	EXPECT_TRUE(other.lookup(other.rootId(), "dir").isSome());
	_mockFs = static_cast<MockFs*>(*other.findFs(fsId));
	EXPECT_EQ(0U, _mockFs->nodesCreated());

	vfs = Vfs{owner};
	SetUp();  // TearDown looks at the driver
}


TEST_F(MockFsTest, namesThatCanNotBeWalkedToAreRefused) {
	auto maybeId = vfs.mknode(vfs.rootId(), "id", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeId.isOk());

	char const withNul[] = {'a', 0, 'b'};
	for (auto const name : {StringView{""}, StringView{"."}, StringView{".."}, StringView{"/"}, StringView{"a/b"},
							StringView{withNul, 3}}) {
		EXPECT_TRUE(vfs.mknode(vfs.rootId(), name, fsId, MockFs::dataType(), owner).isError()) << name;
		EXPECT_TRUE(vfs.createDirectory(vfs.rootId(), name, owner).isError()) << name;
		EXPECT_TRUE(vfs.link(owner, name, vfs.rootId(), *maybeId).isError()) << name;
		EXPECT_TRUE(vfs.rename(owner, vfs.rootId(), "id", name).isError()) << name;
		EXPECT_TRUE(vfs.rename(owner, vfs.rootId(), "id", name, Vfs::RenameMode::Replace).isError()) << name;
	}

	EXPECT_EQ(2U, vfs.size());
	EXPECT_EQ(1U, _mockFs->nodesCreated());
	EXPECT_TRUE(vfs.lookup(vfs.rootId(), "id").isSome());
	for (auto const name : {StringView{"..."}, StringView{".a"}, StringView{"a b"}, StringView{"\xd1\x84"}}) {
		EXPECT_TRUE(vfs.link(owner, name, vfs.rootId(), *maybeId).isOk()) << name;
	}
}

TEST_F(MockFsTest, directoryHasOneParent) {
	auto maybeA = vfs.createDirectory(vfs.rootId(), "a", owner);
	ASSERT_TRUE(maybeA.isOk());
	auto maybeB = vfs.createDirectory(*maybeA, "b", owner);
	auto maybeOther = vfs.createDirectory(vfs.rootId(), "other", owner);
	ASSERT_TRUE(maybeB.isOk());
	ASSERT_TRUE(maybeOther.isOk());

	EXPECT_TRUE(vfs.link(owner, "alias", vfs.rootId(), *maybeA).isError());  // In the same directory
	EXPECT_TRUE(vfs.link(owner, "alias", *maybeOther, *maybeB).isError());  // In another one
	EXPECT_TRUE(vfs.link(owner, "loop", *maybeB, *maybeA).isError());  // A cycle
	EXPECT_TRUE(vfs.link(owner, "loop", *maybeB, vfs.rootId()).isError());  // A cycle through the root

	EXPECT_EQ(1U, (*vfs.nodeById(*maybeB)).nLinks);
	EXPECT_EQ(*maybeA, *vfs.parentOf(*maybeB));
	EXPECT_TRUE(vfs.unlink(owner, *maybeA, "b").isOk());
	EXPECT_TRUE(vfs.nodeById(*maybeB).isNone());
}


TEST_F(MockFsTest, churnDoesNotGrowTheIndexOrReuseIds) {
	auto maybeKept = vfs.mknode(vfs.rootId(), "kept", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeKept.isOk());

	std::vector<INode::Id> old;
	uint32 highestIndex = 0;
	for (int i = 0; i < 1000; ++i) {
		auto maybeId = vfs.mknode(vfs.rootId(), "id", fsId, MockFs::dataType(), owner);
		ASSERT_TRUE(maybeId.isOk());
		ASSERT_TRUE(vfs.mknode(vfs.rootId(), "id", fsId, MockFs::dataType(), owner).isError());
		highestIndex = std::max(highestIndex, (*maybeId).index);
		old.push_back(*maybeId);
		ASSERT_TRUE(vfs.unlink(owner, vfs.rootId(), "id").isOk());
	}
	EXPECT_EQ(2U, highestIndex);

	auto maybeLast = vfs.mknode(vfs.rootId(), "id", fsId, MockFs::dataType(), owner);
	ASSERT_TRUE(maybeLast.isOk());
	for (size_t i = 0; i < old.size(); ++i) {
		EXPECT_TRUE(vfs.nodeById(old[i]).isNone());
		EXPECT_FALSE(old[i] == *maybeLast);
		EXPECT_TRUE(i == 0 || !(old[i] == old[i - 1]));
	}
	EXPECT_EQ(*maybeKept, (*vfs.lookup(vfs.rootId(), "kept")).nodeId);
}

TEST(TestVfs, numberOfNodesIsLimited) {
	auto const owner = User{0, 0};
	auto vfs = Vfs{owner, FilePermissions{0777}, 3};  // The root is one of them
	auto const maybeRamFs = vfs.registerFilesystem<RamFS>(16U);
	ASSERT_TRUE(maybeRamFs.isOk());
	auto const make = [&](StringView name) {
		return vfs.mknode(vfs.rootId(), name, *maybeRamFs, RamFS::kNodeType, owner);
	};
	auto const isFull = [&]() {
		auto const result = make("one-more");
		return result.isError() && result.getError() == makeError(GenericError::NOSPC, "test");
	};

	auto maybeId = make("a");
	ASSERT_TRUE(maybeId.isOk());
	ASSERT_TRUE(vfs.createDirectory(vfs.rootId(), "b", owner).isOk());
	EXPECT_TRUE(isFull());
	EXPECT_TRUE(vfs.link(owner, "c", vfs.rootId(), *maybeId).isOk());  // A link is not a node
	ASSERT_TRUE(vfs.unlink(owner, vfs.rootId(), "c").isOk());
	{
		auto maybeFile = vfs.open(owner, *maybeId, Permissions::READ);
		ASSERT_TRUE(maybeFile.isOk());
		ASSERT_TRUE(vfs.unlink(owner, vfs.rootId(), "a").isOk());
		EXPECT_TRUE(isFull());  // The open file still needs its node
	}
	EXPECT_TRUE(make("d").isOk());
	EXPECT_TRUE(isFull());
}

TEST(TestVfs, observersAreToldOfWatchedNodesInMemory) {
	auto const owner = User{0, 0};
	auto vfs = Vfs{owner, FilePermissions{0777}};
	auto const maybeRamFs = vfs.registerFilesystem<RamFS>(16U);
	ASSERT_TRUE(maybeRamFs.isOk());
	auto const root = vfs.rootId();
	auto news = std::vector<std::pair<INode::Id, ChangeKind>>{};
	auto const observer = vfs.addObserver([&news](Change const& change) { news.emplace_back(change.node, change.kind); });
	using News = decltype(news);

	auto maybeId = vfs.mknode(root, "a", *maybeRamFs, RamFS::kNodeType, owner);
	ASSERT_TRUE(maybeId.isOk());
	auto const id = *maybeId;
	EXPECT_TRUE(news.empty());  // Nobody watches

	auto maybeRootWatch = vfs.watch(root);
	auto maybeWatch = vfs.watch(id);
	ASSERT_TRUE(maybeRootWatch.isOk());
	ASSERT_TRUE(maybeWatch.isOk());
	EXPECT_EQ(-1, (*maybeWatch).descriptor());
	EXPECT_EQ(id, (*maybeWatch).nodeId());

	{
		auto maybeFile = vfs.open(owner, id, Permissions::WRITE);
		ASSERT_TRUE(maybeFile.isOk());
		ASSERT_TRUE((*maybeFile).write(wrapMemory("data", 4)).isOk());
	}
	EXPECT_EQ((News{{id, ChangeKind::Content}}), Solace::exchange(news, {}));
	ASSERT_TRUE(vfs.link(owner, "b", root, id).isOk());
	EXPECT_EQ((News{{root, ChangeKind::Name}, {id, ChangeKind::Attributes}}), Solace::exchange(news, {}));
	ASSERT_TRUE(vfs.rename(owner, root, "b", "c").isOk());
	EXPECT_EQ((News{{root, ChangeKind::Name}, {root, ChangeKind::Name}}), Solace::exchange(news, {}));
	ASSERT_TRUE(vfs.unlink(owner, root, "c").isOk());
	EXPECT_EQ((News{{id, ChangeKind::Attributes}, {root, ChangeKind::Name}}), Solace::exchange(news, {}));

	// It does not keep the node, and does not mean the node that gets its slot
	ASSERT_TRUE(vfs.unlink(owner, root, "a").isOk());
	EXPECT_EQ((News{{id, ChangeKind::Attributes}, {root, ChangeKind::Name}}), Solace::exchange(news, {}));
	EXPECT_TRUE(vfs.watch(id).isError());
	*maybeRootWatch = Vfs::Watch{};
	auto maybeOther = vfs.mknode(root, "d", *maybeRamFs, RamFS::kNodeType, owner);
	ASSERT_TRUE(maybeOther.isOk());
	EXPECT_EQ(id.index, (*maybeOther).index);
	ASSERT_TRUE(vfs.updateNode(*maybeOther, *vfs.nodeById(*maybeOther)).isOk());
	EXPECT_TRUE(news.empty());

	auto maybeLast = vfs.watch(*maybeOther);
	ASSERT_TRUE(maybeLast.isOk());
	vfs.removeObserver(observer);
	ASSERT_TRUE(vfs.updateNode(*maybeOther, *vfs.nodeById(*maybeOther)).isOk());
	EXPECT_TRUE(news.empty());
}
