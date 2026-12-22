/*
*  Copyright (C) Ivan Ryabov - All Rights Reserved
*
*  Unauthorized copying of this file, via any medium is strictly prohibited.
*  Proprietary and confidential.
*
*  Written by Ivan Ryabov <abbyssoul@gmail.com>
*/
#include "kasofs/vfs.hpp"

#include <solace/posixErrorDomain.hpp>

#include <algorithm>
#include <limits>


using namespace kasofs;
using namespace Solace;


StringLiteral const Vfs::kThisDir{"."};
StringLiteral const Vfs::kParentDir("..");



Filesystem::~Filesystem() = default;


kasofs::Result<void>
Filesystem::truncate(OpenFID, INode& node, size_type) {
	return makeError(isDirectory(node) ? GenericError::ISDIR : GenericError::PERM, "truncate");
}


kasofs::Result<void>
Filesystem::sync(OpenFID, INode&) {
	return makeError(SystemErrors::OPNOTSUPP, "sync");
}


EntriesEnumerator::~EntriesEnumerator() {
	if (_vfs) {  // Not moved from
		_vfs->unpinNode(_dirId);
	}
}


EntriesEnumerator::EntriesEnumerator(Vfs& vfs, INode::Id dirId, Entries const& entries) noexcept
	: _vfs{&vfs}
	, _dirId{dirId}
	, _entries{&entries}
{
	_vfs->pinNode(_dirId);  // The directory must outlive the enumeration of its entries
}




namespace {

/// Check a name for a new link: it must be possible to walk to it, and to it only.
kasofs::Result<void>
checkLinkName(StringView name, StringLiteral tag) noexcept {
	if (name.empty() || Vfs::kThisDir.equals(name) || Vfs::kParentDir.equals(name) ||
		name.contains('/') || name.contains('\0')) {
		return makeError(GenericError::INVAL, tag);
	}

	return Ok();
}

}  // namespace


Vfs::Vfs(User owner, FilePermissions rootPerms, size_type maxNodes)
	: _directories{std::make_unique<DirFs>()}
	, _maxNodes{std::min<size_type>(maxNodes, MaxNodes)}
{
	createUnlinkedNode(DirFs::kTypeId, DirFs::kNodeType, owner, rootPerms, kPublicSharedPermissions)
			.then([this](INode::Id rootId) {
				addNodeLink(rootId);
				if (auto const entry = liveEntry(rootId)) {  // The root is its own parent
					entry->hasParent = true;
					entry->parent = rootId;
				}
			});
}


kasofs::Result<void>
Vfs::unregisterFileSystem(VfsId fsId) {
	if (fsId == DirFs::kTypeId) {
		return makeError(GenericError::PERM, "unregisterFileSystem: built-in");
	}

	auto const driver = _vfs.find(fsId);
	if (driver == _vfs.end()) {
		return makeError(GenericError::BADF, "unregisterFileSystem");
	}

	// An open file keeps its node alive, so this finds the files in use too
	auto const isInUse = std::any_of(_index.begin(), _index.end(), [fsId](INodeEntry const& entry) {
		return entry.isLive && entry.inode.fsTypeId == fsId;
	});
	if (isInUse) {
		return makeError(GenericError::BUSY, "unregisterFileSystem");
	}

	_vfs.erase(driver);
	return Ok();
}

/*
kasofs::Result<void>
Vfs::mount(User user, INode::Id mountingPoint, VfsId fs) {
    auto maybeMountingPoint = nodeById(mountingPoint);
    if (!maybeMountingPoint) {
		return makeError(GenericError::BADF, "mount");
    }

	auto& dir = *maybeMountingPoint;
    if (!dir.userCan(user, Permissions::WRITE)) {
		return makeError(GenericError::PERM, "mount");
    }

    mounts.emplace_back(fs, mountingPoint);

    return Ok();
}


kasofs::Result<void>
Vfs::umount(User user, INode::Id mountingPoint) {
    auto maybeMountingPoint = nodeById(mountingPoint);
    if (!maybeMountingPoint) {
		return makeError(GenericError::BADF, "mount");
    }

	auto& dir = *maybeMountingPoint;
    if (!dir.userCan(user, Permissions::WRITE)) {
		return makeError(GenericError::PERM, "mount");
    }

    auto mntEntriesId = std::remove_if(mounts.begin(), mounts.end(), [mountingPoint](auto const& n) { return (mountingPoint == n.mountingPoint); });
    for (auto i = mntEntriesId; i != mounts.end(); ++i) {
        vfs.erase(vfs.end());
    }
    mounts.erase(mntEntriesId, mounts.end());

    return Ok();
}
*/



kasofs::Result<void>
Vfs::link(User user, StringView linkName, INode::Id from, INode::Id to) {
    if (from == to) {
		return makeError(GenericError::BADF, "link:from::to");
    }

    auto maybeNode = nodeById(from);
    if (!maybeNode) {
		return makeError(GenericError::NOENT, "link:from");
    }

	auto& dirNode = *maybeNode;
	if (!isDirectory(dirNode)) {
		return makeError(GenericError::NOTDIR, "link");
    }

	if (!dirNode.userCan(user, Permissions::WRITE)) {
		return makeError(GenericError::PERM, "link");
    }

	if (auto nameCheck = checkLinkName(linkName, "link:name"); !nameCheck) {
		return nameCheck.moveError();
	}

	auto const target = liveEntry(to);  // A new node is not linked yet
	if (!target) {
		return makeError(GenericError::NOENT, "link:to");
    }

	// A directory is linked into one directory only, which '..' leads to. One without a parent is empty: it is new, or
	// was unlinked, which needs it to be empty. So no link can close a cycle.
	auto const targetIsDir = isDirectory(target->inode);
	if (targetIsDir && target->hasParent) {
		return makeError(GenericError::PERM, "link: directory");
	}
	if (target->inode.nLinks == std::numeric_limits<decltype(target->inode.nLinks)>::max()) {
		return makeError(GenericError::MLINK, "link");
	}

	auto result = _directories->addEntry(dirNode, Entry{linkName, to});
	if (!result) {
		return result;
	}

	addNodeLink(to);
	if (targetIsDir) {
		target->hasParent = true;
		target->parent = from;
	}

	return Ok();
}


kasofs::Result<void>
Vfs::rename(User user, INode::Id dir, StringView from, StringView to, RenameMode mode) {
	auto maybeDirNode = nodeById(dir);
	if (!maybeDirNode) {
		return makeError(GenericError::BADF, "rename");
	}

	auto& dirNode = *maybeDirNode;
	if (!isDirectory(dirNode)) {
		return makeError(GenericError::NOTDIR, "rename");
	}

	if (!dirNode.userCan(user, Permissions::WRITE)) {
		return makeError(GenericError::PERM, "rename");
	}

	if (auto nameCheck = checkLinkName(to, "rename:to"); !nameCheck) {
		return nameCheck.moveError();
	}

	auto const maybeEntry = _directories->lookup(dirNode, from);
	if (!maybeEntry) {
		return makeError(GenericError::NOENT, "rename");
	}

	if (from == to) {
		return Ok();
	}

	auto const maybeTarget = _directories->lookup(dirNode, to);
	if (maybeTarget) {
		if (mode == RenameMode::KeepExisting) {
			return makeError(GenericError::EXIST, "rename");
		}

		auto const sourceId = (*maybeEntry).nodeId;
		auto const targetId = (*maybeTarget).nodeId;
		if (sourceId == targetId) {  // Two links to one node: rename(2) leaves both
			return Ok();
		}

		auto const maybeSourceNode = nodeById(sourceId);
		auto const maybeTargetNode = nodeById(targetId);
		if (!maybeSourceNode || !maybeTargetNode) {
			return makeError(GenericError::NXIO, "rename");
		}

		auto const sourceIsDir = isDirectory(*maybeSourceNode);
		auto const targetIsDir = isDirectory(*maybeTargetNode);
		if (targetIsDir && !sourceIsDir) {
			return makeError(GenericError::ISDIR, "rename");
		}
		if (!targetIsDir && sourceIsDir) {
			return makeError(GenericError::NOTDIR, "rename");
		}
		if (targetIsDir && _directories->countEntries(*maybeTargetNode) > 0) {
			return makeError(SystemErrors::NOTEMPTY, "rename");
		}
	}

	// The renamed node keeps its link count: one link was renamed, none was added or removed.
	auto maybeReplaced = _directories->renameEntry(dirNode, from, to);
	if (!maybeReplaced) {
		return maybeReplaced.moveError();
	}

	if (auto const& replacedId = *maybeReplaced) {
		removedLink(dir, *replacedId);
	}

	return Ok();
}


kasofs::Result<void>
Vfs::unlink(User user, INode::Id fromDir, StringView name) {
	auto maybeDirNode = nodeById(fromDir);
	if (!maybeDirNode) {
		return makeError(GenericError::BADF, "unlink");
    }

	auto& dirNode = *maybeDirNode;
	if (!isDirectory(dirNode)) {
		return makeError(GenericError::NOTDIR, "unlink");
    }

	if (!dirNode.userCan(user, Permissions::WRITE)) {
		return makeError(GenericError::PERM, "unlink");
    }

	auto maybeEntry = _directories->lookup(dirNode, name);
	if (!maybeEntry)  // No entry - no-op.
		return Ok();

	auto& entry = *maybeEntry;
	auto maybeTargetNode = nodeById(entry.nodeId);
	if (maybeTargetNode) {
		auto& targetNode = *maybeTargetNode;
		if (isDirectory(targetNode) && _directories->countEntries(targetNode) > 0) {
			return makeError(SystemErrors::NOTEMPTY, "unlink");
		}
	}

	auto maybeUnlinked = _directories->removeEntry(dirNode, name);
	if (!maybeUnlinked) {
		return maybeUnlinked.moveError();
	}

	auto const& maybeNodeId = *maybeUnlinked;
	if (!maybeNodeId)
		return Ok();

	removedLink(fromDir, *maybeNodeId);
	return Ok();
}


void
Vfs::removedLink(INode::Id dir, INode::Id nodeId) noexcept {
	auto const slot = liveEntry(nodeId);
	if (slot && slot->hasParent && slot->parent == dir) {  // Unlinked from its parent
		slot->hasParent = false;
	}

	releaseNode(nodeId);
}


Optional<Entry>
Vfs::lookup(INode::Id dirNodeId, StringView name) const noexcept {
    auto const maybeNode = nodeById(dirNodeId);
    if (!maybeNode) {
        return none;
    }

	auto const& dirNode = *maybeNode;
	if (!isDirectory(dirNode)) {
        return none;
    }

	return _directories->lookup(dirNode, name);
}


Optional<INode::Id>
Vfs::parentOf(INode::Id dirNodeId) const noexcept {
	auto const entry = liveEntry(dirNodeId);
	if (!entry || !entry->hasParent || entry->inode.nLinks == 0) {
		return none;
	}

	return entry->parent;
}


Optional<Entry>
Vfs::entryOf(INode::Id dirNodeId, INode::Id nodeId) const noexcept {
	auto const maybeNode = nodeById(dirNodeId);
	if (!maybeNode) {
		return none;
	}

	return _directories->findEntry(*maybeNode, nodeId);
}


Optional<Entry>
Vfs::entryByLink(INode::Id dirNodeId, LinkId linkId) const noexcept {
	auto const maybeNode = nodeById(dirNodeId);
	if (!maybeNode) {
		return none;
	}

	return _directories->findLink(*maybeNode, linkId);
}


Optional<INode>
Vfs::nodeById(INode::Id id) const noexcept {
	auto const entry = liveEntry(id);
	if (!entry || entry->inode.nLinks == 0) {  // An unlinked node is not part of the tree
		return none;
	}

	return entry->inode;
}


Optional<INode>
Vfs::liveNode(INode::Id id) const noexcept {
	auto const entry = liveEntry(id);
	if (!entry) {
		return none;
	}

	return entry->inode;
}


Vfs::INodeEntry*
Vfs::liveEntry(INode::Id id) noexcept {
	if (id.index >= _index.size()) {
		return nullptr;
	}

	auto& entry = _index[id.index];
	return (entry.isLive && entry.gen == id.gen) ? &entry : nullptr;
}


Vfs::INodeEntry const*
Vfs::liveEntry(INode::Id id) const noexcept {
	if (id.index >= _index.size()) {
		return nullptr;
	}

	auto const& entry = _index[id.index];
	return (entry.isLive && entry.gen == id.gen) ? &entry : nullptr;
}


Optional<Filesystem*>
Vfs::findFsOf(INode const& vnode) const noexcept {
	return findFs(vnode.fsTypeId);
}


kasofs::Result<void>
Vfs::updateNode(INode::Id id, INode inode) {
	auto const entry = liveEntry(id);
	if (!entry) {
		return makeError(GenericError::BADF, "updateNode");
	}

	auto& existingNode = *entry;
	if (existingNode.inode.fsTypeId != inode.fsTypeId || existingNode.inode.nodeTypeId != inode.nodeTypeId)
		return makeError(GenericError::BADF, "updateNode");

	// Links are managed by the VFS: a copy of a node taken before a link changed must not restore its count.
	inode.nLinks = existingNode.inode.nLinks;
	existingNode.inode.swap(inode);
	return Ok();
}


kasofs::Result<File>
Vfs::open(User user, INode::Id fid, Permissions op) {
	auto maybeNode = nodeById(fid);
	if (!maybeNode) {
		return makeError(GenericError::BADF, "open");
	}

	auto& vnode = *maybeNode;
	if (!vnode.userCan(user, op)) {
		return makeError(GenericError::PERM, "open");
	}

	auto maybeFs = findFsOf(vnode);
	if (!maybeFs) {
		return makeError(GenericError::NXIO, "open");
	}

	auto* fs = *maybeFs;
	auto maybeOpenedFiledId = fs->open(vnode, op);
	if (!maybeOpenedFiledId) {
		return maybeOpenedFiledId.moveError();
	}

	updateNode(fid, vnode);  // The driver may update the node, such as its access time
	pinNode(fid);  // An open file keeps its node alive, even if the node is unlinked

	return kasofs::Result<File>{types::okTag, in_place, this, fid, *maybeOpenedFiledId, op};
}



kasofs::Result<EntriesEnumerator>
Vfs::enumerateDirectory(User user, INode::Id dirNodeId) {
    auto maybeNode = nodeById(dirNodeId);
    if (!maybeNode) {
		return makeError(GenericError::BADF, "enumerateDirectory");
    }

	auto& dirNode = *maybeNode;
	if (!isDirectory(dirNode)) {
		return makeError(GenericError::NOTDIR, "enumerateDirectory");
    }

	if (!dirNode.userCan(user, Permissions::READ)) {
		return makeError(GenericError::PERM, "enumerateDirectory");
    }

	// Enumerate content of a directory node
	return _directories->enumerateEntries(*this, dirNodeId, dirNode);
}


Optional<Filesystem*>
Vfs::findFs(VfsId id) const noexcept {
	if (id == DirFs::kTypeId) {
		return Optional<Filesystem*>{_directories.get()};
	}

	auto it = _vfs.find(id);
	if (it == _vfs.end())
		return none;

	return it->second.get();
}


kasofs::Result<INode::Id>
Vfs::createDirectory(INode::Id where, StringView name, User user, FilePermissions perms) {
	return mknode(where, name, DirFs::kTypeId, DirFs::kNodeType, user, perms);
}


kasofs::Result<INode::Id>
Vfs::mknode(INode::Id where, StringView name, VfsId type, VfsNodeType nodeType, User owner, FilePermissions perms) {
	auto const maybeRoot = nodeById(where);
	if (!maybeRoot) {
		return makeError(GenericError::NOENT , "mkNode");
	}

	auto const& dir = *maybeRoot;
	if (!isDirectory(dir)) {
		return makeError(GenericError::NOTDIR, "mkNode");
	}

	if (!dir.userCan(owner, Permissions::WRITE)) {
		return makeError(GenericError::PERM, "mkNode");
	}

	// Check all that can be checked before a node is made
	if (auto nameCheck = checkLinkName(name, "mkNode:name"); !nameCheck) {
		return nameCheck.moveError();
	}
	if (_directories->lookup(dir, name)) {
		return makeError(GenericError::EXIST, "mkNode");
	}

	auto maybeNewNodeID = createUnlinkedNode(type, nodeType, owner, perms, dir.permissions);
	if (!maybeNewNodeID) {
		return maybeNewNodeID.moveError();
	}

	// A node that does not get its link, even if that is for lack of memory, is not used by anything
	struct Guard {
		~Guard() { vfs.destroyIfUnused(id); }

		Vfs&		vfs;
		INode::Id	id;
	} const guard{*this, *maybeNewNodeID};

	auto linkResult = link(owner, name, where, *maybeNewNodeID);
	if (!linkResult) {
		return linkResult.moveError();
	}

	return maybeNewNodeID;
}


kasofs::Result<INode::Id>
Vfs::createUnlinkedNode(VfsId type, VfsNodeType nodeType, User owner, FilePermissions perms, FilePermissions baseP) {
	auto maybeVfs = findFs(type);
	if (!maybeVfs) {  // Unsupported VFS specified
		return makeError(SystemErrors::PROTONOSUPPORT, "mknode");
	}

	// Take a slot before the node is made: after that nothing can fail
	if (_genCount == std::numeric_limits<decltype(_genCount)>::max()) {
		return makeError(GenericError::NOSPC, "mknode: out of ids");
	}
	if (_firstFreeSlot == NoSlot) {
		if (_index.size() >= _maxNodes) {
			return makeError(GenericError::NOSPC, "mknode: too many nodes");
		}
		if (_index.size() == _index.capacity()) {
			_index.reserve(std::max<size_type>(16, 2 * _index.size()));
		}
	}

	auto& vfs = *maybeVfs;
	auto const dirPerms = baseP.value;
	auto const permBase = vfs->defaultFilePermissions(nodeType).value;
	auto const effectivePermissions = FilePermissions{perms.value & (~permBase | (dirPerms & permBase))};

	auto maybeNewNode = vfs->createNode(nodeType, owner, effectivePermissions);
	if (!maybeNewNode) {
		return maybeNewNode.moveError();
	}

	auto& newNode = *maybeNewNode;
	newNode.fsTypeId = type;

	// The slot of a destroyed node is used again, but its id is not, as every node gets a generation of its own.
	auto const gen = _genCount++;
	if (_firstFreeSlot == NoSlot) {
		_index.emplace_back(gen, maybeNewNode.moveResult());
		return Ok(INode::Id{static_cast<uint32>(_index.size() - 1), gen});
	}

	auto const index = _firstFreeSlot;
	auto& slot = _index[index];
	_firstFreeSlot = slot.nextFree;
	slot = INodeEntry{gen, maybeNewNode.moveResult()};

	return Ok(INode::Id{index, gen});
}


void
Vfs::addNodeLink(INode::Id id) noexcept {
	auto const entry = liveEntry(id);
	if (!entry) {
		return;
	}

	if (entry->inode.nLinks == 0) {  // The node becomes part of the tree
		_nodeCount += 1;
	}
	entry->inode.nLinks += 1;
}


void
Vfs::releaseNode(INode::Id id) noexcept {
	auto const entry = liveEntry(id);
	if (!entry || entry->inode.nLinks == 0) {
		return;
	}

	entry->inode.nLinks -= 1;
	if (entry->inode.nLinks == 0) {
		_nodeCount -= 1;
	}

	destroyIfUnused(id);
}


void
Vfs::pinNode(INode::Id id) noexcept {
	if (auto const entry = liveEntry(id)) {
		entry->pins += 1;
	}
}


void
Vfs::unpinNode(INode::Id id) noexcept {
	auto const entry = liveEntry(id);
	if (!entry || entry->pins == 0) {
		return;
	}

	entry->pins -= 1;
	destroyIfUnused(id);
}


void
Vfs::destroyIfUnused(INode::Id id) noexcept {
	auto const entry = liveEntry(id);
	if (!entry || entry->inode.nLinks > 0 || entry->pins > 0) {
		return;
	}

	if (auto maybeFs = findFsOf(entry->inode)) {
		(*maybeFs)->destroyNode(entry->inode);  // Nothing is left to report a driver error to
	}

	// The slot stays in the index, as other node ids refer to their slots by position. The next node made can use it.
	entry->isLive = false;
	entry->nextFree = _firstFreeSlot;
	_firstFreeSlot = id.index;
}
