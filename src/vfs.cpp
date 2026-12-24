/*
*  Copyright (C) Ivan Ryabov - All Rights Reserved
*
*  Unauthorized copying of this file, via any medium is strictly prohibited.
*  Proprietary and confidential.
*
*  Written by Ivan Ryabov <abbyssoul@gmail.com>
*/
#include "kasofs/vfs.hpp"

#include "treeNodes.hpp"

#include <solace/posixErrorDomain.hpp>

#include <algorithm>
#include <limits>


using namespace kasofs;
using namespace Solace;


Filesystem::~Filesystem() = default;


kasofs::Result<void>
Filesystem::truncate(OpenFID, INode& node, size_type) {
	return makeError(isDirectory(node) ? GenericError::ISDIR : GenericError::PERM, "truncate");
}


kasofs::Result<void>
Filesystem::sync(OpenFID, INode&) {
	return makeError(SystemErrors::OPNOTSUPP, "sync");
}


kasofs::Result<std::shared_ptr<SharedContent>>
Filesystem::share(OpenFID) {
	return kasofs::Result<std::shared_ptr<SharedContent>>{types::okTag, std::shared_ptr<SharedContent>{}};
}


kasofs::Result<Optional<Filesystem::size_type>>
Filesystem::readAtOnce(OpenFID, size_type, MutableMemoryView) {
	return kasofs::Result<Optional<size_type>>{types::okTag, Optional<size_type>{none}};
}


kasofs::Result<void>
TreeFilesystem::watch(INode const&) {
	return makeError(SystemErrors::OPNOTSUPP, "watch");
}


void
TreeFilesystem::unwatch(INode const&) noexcept {}


void
TreeFilesystem::takeChanges(ChangeVisitor const&) {}


kasofs::Result<INode>
TreeFilesystem::describe(INode const& dir, StringView name) {
	auto maybeNode = lookup(dir, name);
	if (maybeNode) {
		destroyNode(*maybeNode);
	}

	return maybeNode;
}


SharedContent::~SharedContent() = default;


kasofs::Result<Optional<SharedContent::size_type>>
SharedContent::splice(size_type, size_type, int) {
	return kasofs::Result<Optional<size_type>>{types::okTag, Optional<size_type>{none}};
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
	, _trees{std::make_unique<TreeNodes>()}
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


Vfs::~Vfs() = default;
Vfs::Vfs(Vfs&&) noexcept = default;
Vfs& Vfs::operator= (Vfs&&) noexcept = default;


void
Vfs::Hold::release() noexcept {
	if (_vfs) {
		_vfs->_trees->unpin(_id);
	}
}


Vfs::Hold
Vfs::hold(INode::Id id) noexcept {
	if (!isInTree(id)) {
		return {};
	}

	_trees->pin(id);
	return {*this, id};
}


void
Vfs::Watch::release() noexcept {
	if (!_vfs) {
		return;
	}

	_vfs->_watches -= 1;
	_vfs->_trees->unwatch(_id);  // Does nothing for other nodes
	auto const entry = _vfs->liveEntry(_id);
	if (entry && entry->watches > 0) {
		entry->watches -= 1;
	}
}


kasofs::Result<Vfs::Watch>
Vfs::watch(INode::Id id) {
	auto descriptor = -1;
	if (isInTree(id)) {
		if (auto watched = _trees->watch(id); !watched) {
			return watched.moveError();
		}
		descriptor = _trees->fsOf(id)->changesDescriptor();
	} else if (auto const entry = liveEntry(id)) {
		entry->watches += 1;
	} else {
		return makeError(GenericError::BADF, "watch");
	}

	_watches += 1;
	return kasofs::Result<Watch>{types::okTag, in_place, *this, id, descriptor};
}


void
Vfs::takeChanges() {
	if (_watches == 0) {
		return;
	}

	for (auto const& driver : _vfs) {
		auto* const tree = driver.second->asTree();
		if (!tree) {
			continue;
		}

		tree->takeChanges([&, fsId = driver.first](ChangeKind kind, uint64 fileId, StringView name) {
			if (kind == ChangeKind::Everything) {
				tell({kind, INode::Id{0, 0}});
			} else if (auto const id = _trees->knownFile(fsId, fileId); id && _trees->isWatched(*id)) {
				tell({kind, *id, name});
			}
		});
	}
}


void
Vfs::changed(INode::Id id, ChangeKind kind, StringView name) const {
	if (_watches == 0) {
		return;
	}

	if (!isInTree(id)) {
		auto const entry = liveEntry(id);
		if (entry && entry->watches > 0) {
			tell({kind, id, name});
		}
		return;
	}

	auto const* const fs = _trees->fsOf(id);
	if (!fs) {
		return;
	}
	if (_trees->isWatched(id)) {
		tell({kind, id, name});
	}

	// Trees can overlap. The driver of another one does not report this, as it was not made by another process.
	if (fs->volume() == 0) {
		return;
	}
	auto const fileId = _trees->fileIdOf(id);
	for (auto const& driver : _vfs) {
		auto const* const tree = driver.second->asTree();
		if (!tree || tree == fs || tree->volume() != fs->volume()) {
			continue;
		}
		if (auto const same = _trees->knownFile(driver.first, fileId); same && _trees->isWatched(*same)) {
			tell({kind, *same, name});
		}
	}
}


void
Vfs::tell(Change const& change) const {
	for (auto const& observer : _observers) {
		observer.second(change);
	}
}


Vfs::ObserverId
Vfs::addObserver(ChangeObserver observer) {
	_observers.emplace_back(_nextObserver, mv(observer));
	return _nextObserver++;
}


void
Vfs::removeObserver(ObserverId id) {
	auto const isIt = [id](auto const& observer) { return observer.first == id; };
	_observers.erase(std::remove_if(_observers.begin(), _observers.end(), isIt), _observers.end());
}


Optional<INode::Id>
Vfs::watchedIn(INode::Id dir, StringView name) const {
	return _watches > 0 ? _trees->knownAs(dir, name) : none;
}


bool
Vfs::isInTree(INode::Id id) noexcept {
	return TreeNodes::isTreeNode(id);
}


bool
Vfs::userCan(User user, INode const& node, Permissions op) const noexcept {
	auto const maybeFs = findFsOf(node);
	auto const* const tree = maybeFs ? (*maybeFs)->asTree() : nullptr;

	return tree ? tree->userCan(user, node, op) : node.userCan(user, op);
}


kasofs::Result<Vfs::TreeDirectory>
Vfs::treeOf(User user, INode::Id dir, Permissions op, StringLiteral tag) const {
	auto const maybeNode = nodeById(dir);
	if (!maybeNode) {
		return makeError(GenericError::NOENT, tag);
	}
	if (!isDirectory(*maybeNode)) {
		return makeError(GenericError::NOTDIR, tag);
	}
	if (!userCan(user, *maybeNode, op)) {
		return makeError(GenericError::PERM, tag);
	}

	return Ok(TreeDirectory{_trees->fsOf(dir), *maybeNode});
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
	if (isInUse || _trees->uses(fsId)) {
		return makeError(GenericError::BUSY, "unregisterFileSystem");
	}

	_vfs.erase(driver);
	return Ok();
}


kasofs::Result<INode::Id>
Vfs::mount(INode::Id where, StringView name, VfsId fsId) {
	auto const maybeFs = findFs(fsId);
	auto* const tree = maybeFs ? (*maybeFs)->asTree() : nullptr;
	if (!tree) {
		return makeError(GenericError::NODEV, "mount");
	}
	if (_trees->uses(fsId)) {
		return makeError(GenericError::BUSY, "mount");
	}

	auto maybeNode = nodeById(where);
	if (!maybeNode || !isDirectory(*maybeNode) || isInTree(where)) {
		return makeError(GenericError::NOTDIR, "mount");
	}
	if (auto nameCheck = checkLinkName(name, "mount:name"); !nameCheck) {
		return nameCheck.moveError();
	}
	if (_directories->lookup(*maybeNode, name)) {
		return makeError(GenericError::EXIST, "mount");
	}

	auto maybeRoot = _trees->addRoot(*tree, fsId, where);
	if (!maybeRoot) {
		return maybeRoot;
	}

	auto added = _directories->addEntry(*maybeNode, Entry{name, *maybeRoot});
	if (!added) {
		return added.moveError();
	}
	changed(where, ChangeKind::Name, name);

	return maybeRoot;
}



kasofs::Result<void>
Vfs::link(User user, StringView linkName, INode::Id from, INode::Id to) {
    if (from == to) {
		return makeError(GenericError::BADF, "link:from::to");
    }

	if (isInTree(from) || isInTree(to)) {
		auto maybeTree = treeOf(user, from, Permissions::WRITE, "link");
		if (!maybeTree) {
			return maybeTree.moveError();
		}
		if (auto nameCheck = checkLinkName(linkName, "link:name"); !nameCheck) {
			return nameCheck;
		}

		auto const target = nodeById(to);
		if (!target) {
			return makeError(GenericError::NOENT, "link:to");
		}
		if (isDirectory(*target)) {
			return makeError(GenericError::PERM, "link: directory");
		}
		if ((*maybeTree).fs != _trees->fsOf(to)) {
			return makeError(GenericError::XDEV, "link");
		}

		auto linked = (*maybeTree).fs->link((*maybeTree).node, linkName, *target);
		if (linked) {
			changed(from, ChangeKind::Name, linkName);
			changed(to, ChangeKind::Attributes);
		}
		return linked;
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

	changed(from, ChangeKind::Name, linkName);
	changed(to, ChangeKind::Attributes);
	return Ok();
}


kasofs::Result<void>
Vfs::rename(User user, INode::Id dir, StringView from, StringView to, RenameMode mode) {
	if (isInTree(dir)) {
		return move(user, dir, from, dir, to, mode);
	}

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
		if (isInTree(targetId)) {  // Something is mounted there
			return makeError(GenericError::BUSY, "rename");
		}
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

	changed(dir, ChangeKind::Name, from);
	changed(dir, ChangeKind::Name, to);
	return Ok();
}


kasofs::Result<void>
Vfs::move(User user, INode::Id fromDir, StringView from, INode::Id toDir, StringView to, RenameMode mode) {
	if (!isInTree(fromDir) || !isInTree(toDir)) {
		return makeError(GenericError::XDEV, "move");
	}
	for (auto const& dir : {fromDir, toDir}) {
		if (auto maybeTree = treeOf(user, dir, Permissions::WRITE, "rename"); !maybeTree) {
			return maybeTree.moveError();
		}
	}
	for (auto const name : {from, to}) {
		if (auto nameCheck = checkLinkName(name, "rename"); !nameCheck) {
			return nameCheck;
		}
	}

	auto const replaced = watchedIn(toDir, to);
	auto renamed = _trees->rename(fromDir, from, toDir, to, mode == RenameMode::Replace);
	if (renamed) {
		changed(fromDir, ChangeKind::Name, from);
		changed(toDir, ChangeKind::Name, to);
		if (replaced) {
			changed(*replaced, ChangeKind::Attributes);
		}
	}

	return renamed;
}


kasofs::Result<void>
Vfs::unlink(User user, INode::Id fromDir, StringView name) {
	if (isInTree(fromDir)) {
		auto maybeTree = treeOf(user, fromDir, Permissions::WRITE, "unlink");
		if (!maybeTree) {
			return maybeTree.moveError();
		}
		if (auto nameCheck = checkLinkName(name, "unlink"); !nameCheck) {
			return nameCheck;
		}

		auto const removed = watchedIn(fromDir, name);
		auto result = (*maybeTree).fs->remove((*maybeTree).node, name);
		if (result) {
			changed(fromDir, ChangeKind::Name, name);
			if (removed) {
				changed(*removed, ChangeKind::Attributes);
			}
		}
		return result;
	}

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
	if (isInTree(entry.nodeId)) {  // Something is mounted here
		return makeError(GenericError::BUSY, "unlink");
	}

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
	changed(fromDir, ChangeKind::Name, name);
	return Ok();
}


void
Vfs::removedLink(INode::Id dir, INode::Id nodeId) noexcept {
	auto const slot = liveEntry(nodeId);
	if (slot && slot->hasParent && slot->parent == dir) {  // Unlinked from its parent
		slot->hasParent = false;
	}

	changed(nodeId, ChangeKind::Attributes);  // Now, as nobody can be told when the node is gone
	releaseNode(nodeId);
}


kasofs::Result<Entry>
Vfs::find(INode::Id dirNodeId, StringView name) const {
	if (isInTree(dirNodeId)) {
		if (auto nameCheck = checkLinkName(name, "find"); !nameCheck) {
			return nameCheck.moveError();
		}
		return _trees->find(dirNodeId, name)
				.then([](TreeNodes::Found const& found) { return Entry{found.entry}; });
	}

	auto maybeEntry = lookup(dirNodeId, name);
	if (!maybeEntry) {
		return makeError(GenericError::NOENT, "find");
	}

	return kasofs::Result<Entry>{types::okTag, *maybeEntry};
}


kasofs::Result<Vfs::Found>
Vfs::step(INode::Id dir, StringView name) const {
	if (kThisDir.equals(name)) {
		return kasofs::Result<Found>{types::okTag, Found{Entry{kThisDir, dir}, nodeById(dir)}};
	}

	if (kParentDir.equals(name)) {
		auto const maybeParent = parentOf(dir);
		if (!maybeParent) {
			return makeError(GenericError::NOENT, "walk");
		}
		return kasofs::Result<Found>{types::okTag, Found{Entry{kParentDir, *maybeParent}, nodeById(*maybeParent)}};
	}

	if (isInTree(dir)) {  // The driver has just looked at the file: do not ask it again
		if (auto nameCheck = checkLinkName(name, "find"); !nameCheck) {
			return nameCheck.moveError();
		}
		return _trees->find(dir, name)
				.then([](TreeNodes::Found const& found) { return Found{found.entry, found.node}; });
	}

	return find(dir, name)
			.then([this](Entry const& entry) { return Found{entry, nodeById(entry.nodeId)}; });
}


Optional<Entry>
Vfs::lookup(INode::Id dirNodeId, StringView name) const {
	if (isInTree(dirNodeId)) {
		auto maybeFound = find(dirNodeId, name);
		return maybeFound ? Optional<Entry>{*maybeFound} : none;
	}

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
	if (isInTree(dirNodeId)) {
		return _trees->parentOf(dirNodeId);
	}

	auto const entry = liveEntry(dirNodeId);
	if (!entry || !entry->hasParent || entry->inode.nLinks == 0) {
		return none;
	}

	return entry->parent;
}


Optional<Entry>
Vfs::entryOf(INode::Id dirNodeId, INode::Id nodeId) const {
	if (isInTree(dirNodeId)) {
		return _trees->entryOf(dirNodeId, nodeId);
	}

	auto const maybeNode = nodeById(dirNodeId);
	if (!maybeNode) {
		return none;
	}

	return _directories->findEntry(*maybeNode, nodeId);
}


Optional<Entry>
Vfs::entryByLink(INode::Id dirNodeId, LinkId linkId) const {
	if (isInTree(dirNodeId)) {
		return _trees->entryByLink(dirNodeId, linkId);
	}

	auto const maybeNode = nodeById(dirNodeId);
	if (!maybeNode) {
		return none;
	}

	return _directories->findLink(*maybeNode, linkId);
}


Optional<INode>
Vfs::nodeById(INode::Id id) const noexcept {
	if (isInTree(id)) {
		auto const maybeNode = _trees->stat(id);
		return (maybeNode && (*maybeNode).nLinks > 0) ? maybeNode : none;
	}

	auto const entry = liveEntry(id);
	if (!entry || entry->inode.nLinks == 0) {  // An unlinked node is not part of the tree
		return none;
	}

	return entry->inode;
}


Optional<INode>
Vfs::liveNode(INode::Id id) const noexcept {
	if (isInTree(id)) {
		return _trees->stat(id);
	}

	auto const entry = liveEntry(id);
	if (!entry) {
		return none;
	}

	return entry->inode;
}


Optional<INode>
Vfs::usedNode(INode::Id id) const noexcept {
	return isInTree(id) ? _trees->nodeOf(id) : liveNode(id);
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
	if (!isInTree(id)) {
		auto stored = storeNode(id, mv(inode));
		changed(id, ChangeKind::Attributes);
		return stored;
	}

	auto const maybeNode = liveNode(id);
	if (!maybeNode) {
		return makeError(GenericError::BADF, "updateNode");
	}

	auto result = _trees->fsOf(id)->setAttributes(*maybeNode, inode);
	changed(id, ChangeKind::Attributes);  // If it failed, some can have changed
	return result;
}


kasofs::Result<void>
Vfs::storeNode(INode::Id id, INode inode) {
	if (isInTree(id)) {
		return Ok();
	}

	auto const entry = liveEntry(id);
	if (!entry) {
		return makeError(GenericError::BADF, "updateNode");
	}

	auto& existingNode = *entry;
	if (existingNode.inode.fsTypeId != inode.fsTypeId || existingNode.inode.nodeTypeId != inode.nodeTypeId ||
		existingNode.inode.kind != inode.kind)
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
	if (!userCan(user, vnode, op)) {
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

	storeNode(fid, vnode);  // The driver may update the node, such as its access time
	pinNode(fid);  // An open file keeps its node alive, even if the node is unlinked

	return kasofs::Result<File>{types::okTag, in_place, this, fid, *maybeOpenedFiledId, op};
}



kasofs::Result<EntriesEnumerator>
Vfs::enumerateDirectory(User user, INode::Id dirNodeId) {
	if (isInTree(dirNodeId)) {
		return makeError(SystemErrors::OPNOTSUPP, "enumerateDirectory");
	}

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


kasofs::Result<void>
Vfs::readDirectory(User user, INode::Id dirId, uint64 offset, EntryVisitor const& visitor, EntryDetail detail) {
	if (isInTree(dirId)) {
		auto maybeTree = treeOf(user, dirId, Permissions::READ, "readDirectory");
		if (!maybeTree) {
			return maybeTree.moveError();
		}

		auto const& [fs, dir] = *maybeTree;
		return fs->readDirectory(dir, offset, detail, [&, fsId = dir.fsTypeId](StringView name, INode const& node,
																			   uint64 next) {
			auto described = node;
			described.fsTypeId = fsId;
			return visitor(Entry{name, INode::Id{TreeNodes::FirstIndex, 0xFFFFFFFF}}, described, next);
		});
	}

	auto maybeEntries = enumerateDirectory(user, dirId);
	if (!maybeEntries) {
		return maybeEntries.moveError();
	}

	uint64 next = 0;
	for (auto const entry : *maybeEntries) {
		next += 1;
		if (next <= offset) {
			continue;
		}

		auto const maybeNode = nodeById(entry.nodeId);
		if (maybeNode && !visitor(entry, *maybeNode, next)) {
			break;
		}
	}

	return Ok();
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
	if (isInTree(where)) {
		auto maybeTree = treeOf(user, where, Permissions::WRITE, "createDirectory");
		if (!maybeTree) {
			return maybeTree.moveError();
		}
		if (auto nameCheck = checkLinkName(name, "createDirectory:name"); !nameCheck) {
			return nameCheck.moveError();
		}

		return (*maybeTree).fs->createDirectory((*maybeTree).node, name, perms)
				.then([&](INode&& node) {
					changed(where, ChangeKind::Name, name);
					return _trees->add(where, name, mv(node));
				})
				.then([](Entry const& entry) { return INode::Id{entry.nodeId}; });
	}

	return mknode(where, name, DirFs::kTypeId, DirFs::kNodeType, user, perms);
}


kasofs::Result<File>
Vfs::createFile(INode::Id where, StringView name, User user, FilePermissions perms, Permissions op) {
	auto maybeTree = treeOf(user, where, Permissions::WRITE, "createFile");
	if (!maybeTree) {
		return maybeTree.moveError();
	}
	if (!isInTree(where)) {
		return makeError(GenericError::PERM, "createFile");
	}
	if (auto nameCheck = checkLinkName(name, "createFile:name"); !nameCheck) {
		return nameCheck.moveError();
	}

	auto maybeFile = (*maybeTree).fs->createFile((*maybeTree).node, name, perms, op);
	if (!maybeFile) {
		return maybeFile.moveError();
	}

	changed(where, ChangeKind::Name, name);
	auto file = *maybeFile;
	auto maybeEntry = _trees->add(where, name, mv(file.node));
	if (!maybeEntry) {
		(*maybeTree).fs->close(file.fid, file.node);
		return maybeEntry.moveError();
	}

	auto const id = (*maybeEntry).nodeId;
	pinNode(id);
	return kasofs::Result<File>{types::okTag, in_place, this, id, file.fid, op};
}


kasofs::Result<INode::Id>
Vfs::createSymlink(INode::Id where, StringView name, StringView target, User user) {
	auto maybeTree = treeOf(user, where, Permissions::WRITE, "createSymlink");
	if (!maybeTree) {
		return maybeTree.moveError();
	}
	if (!isInTree(where)) {
		return makeError(SystemErrors::OPNOTSUPP, "createSymlink");
	}
	if (auto nameCheck = checkLinkName(name, "createSymlink:name"); !nameCheck) {
		return nameCheck.moveError();
	}

	return (*maybeTree).fs->createSymlink((*maybeTree).node, name, target)
			.then([&](INode&& node) {
				changed(where, ChangeKind::Name, name);
				return _trees->add(where, name, mv(node));
			})
			.then([](Entry const& entry) { return INode::Id{entry.nodeId}; });
}


kasofs::Result<Filesystem::size_type>
Vfs::readSymlink(INode::Id id, MutableMemoryView dest) {
	auto const maybeNode = liveNode(id);
	if (!maybeNode) {
		return makeError(GenericError::NOENT, "readSymlink");
	}
	if (!isInTree(id)) {
		return makeError(GenericError::INVAL, "readSymlink");
	}

	return _trees->fsOf(id)->readSymlink(*maybeNode, dest);
}


kasofs::Result<TreeFilesystem::Space>
Vfs::space(INode::Id id) {
	auto const maybeNode = liveNode(id);
	if (!maybeNode) {
		return makeError(GenericError::NOENT, "space");
	}
	if (!isInTree(id)) {
		return makeError(SystemErrors::OPNOTSUPP, "space");
	}

	return _trees->fsOf(id)->space(*maybeNode);
}


kasofs::Result<INode::Id>
Vfs::mknode(INode::Id where, StringView name, VfsId type, VfsNodeType nodeType, User owner, FilePermissions perms) {
	if (isInTree(where)) {  // It has files of its own driver only: @see createFile
		return makeError(GenericError::XDEV, "mkNode");
	}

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
	_trees->pin(id);  // Does nothing for other nodes
	if (auto const entry = liveEntry(id)) {
		entry->pins += 1;
	}
}


void
Vfs::unpinNode(INode::Id id) noexcept {
	_trees->unpin(id);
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
