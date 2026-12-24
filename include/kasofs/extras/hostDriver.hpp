/*
*  Copyright (C) Ivan Ryabov - All Rights Reserved
*
*  Unauthorized copying of this file, via any medium is strictly prohibited.
*  Proprietary and confidential.
*
*  Written by Ivan Ryabov <abbyssoul@gmail.com>
*/
/*******************************************************************************
 * KasoFS: Virtual filesystem
 *	@file		extras/hostDriver.hpp
 ******************************************************************************/
#pragma once
#ifndef KASOFS_HOSTDRIVER_HPP
#define KASOFS_HOSTDRIVER_HPP

#include "kasofs/treeFilesystem.hpp"

#include <memory>
#include <unordered_map>


namespace kasofs {

/**
 * A directory of the host with everything in it, for reading and writing. Linux only.
 *
 * Who: only the user that the process runs as. All files are accessed and made as that user, so the host's kernel
 * decides what is allowed, access control lists included. Others are refused everything.
 *
 * What: nothing outside of the directory can be reached. Symbolic links are shown, read and made, but never followed.
 * What is mounted below the directory can not be reached. It is not shown either, but for a file that something is
 * mounted on: a listing without attributes has its name. Devices, pipes and sockets are listed as files that can not be
 * opened.
 *
 * Every node in use takes a file descriptor of the process, and every open file one more.
 *
 * The umask of the process limits the permissions of new files and directories.
 */
struct HostFS final : public TreeFilesystem {

	/// Serve an existing directory. If the path is a symbolic link, it is followed once, now.
	static Result<std::unique_ptr<HostFS>>
	make(Solace::StringView path);

	~HostFS() override;

	HostFS(HostFS const&) = delete;
	HostFS& operator= (HostFS const&) = delete;

	// TreeFilesystem interface
	Result<INode> root() override;
	bool userCan(User user, INode const& node, Permissions op) const noexcept override;
	Result<INode> stat(INode const& node) noexcept override;
	Result<INode> lookup(INode const& dir, Solace::StringView name) override;
	Result<INode> describe(INode const& dir, Solace::StringView name) override;
	Result<NewFile> createFile(INode const& dir, Solace::StringView name, FilePermissions perms, Permissions op) override;
	Result<INode> createDirectory(INode const& dir, Solace::StringView name, FilePermissions perms) override;
	Result<INode> createSymlink(INode const& dir, Solace::StringView name, Solace::StringView target) override;
	Result<size_type> readSymlink(INode const& node, Solace::MutableMemoryView dest) override;
	Result<void> link(INode const& dir, Solace::StringView name, INode const& target) override;
	Result<void> remove(INode const& dir, Solace::StringView name) override;
	Result<void> rename(INode const& fromDir, Solace::StringView from, INode const& toDir, Solace::StringView to,
						bool replaces) override;
	Result<void> setAttributes(INode const& node, INode const& wanted) override;
	Result<void> readDirectory(INode const& dir, Solace::uint64 offset, EntryDetail detail,
							   EntryVisitor const& visitor) override;
	Result<Space> space(INode const& node) override;

	/**
	 * Uses fanotify, which needs no privileges since Linux 5.13. A sandbox can forbid it, and some file systems do not
	 * support it. Not noticed are writes through a mapping (mmap) until the file is unmapped, and changes that this process
	 * makes in another way than with a VFS.
	 */
	Result<void> watch(INode const& node) override;
	void unwatch(INode const& node) noexcept override;
	void takeChanges(ChangeVisitor const& visitor) override;
	int changesDescriptor() const noexcept override;
	Solace::uint64 volume() const noexcept override { return _device; }

	// Filesystem interface
	FilePermissions defaultFilePermissions(NodeType) const noexcept override { return {0666}; }
	Result<INode> createNode(NodeType type, User owner, FilePermissions perms) override;  //!< Fails: needs a directory
	Result<void> destroyNode(INode& node) override;
	Result<OpenFID> open(INode& node, Permissions op) override;
	Result<size_type> read(OpenFID fid, INode& node, size_type offset, Solace::MutableMemoryView dest) override;
	Result<size_type> write(OpenFID fid, INode& node, size_type offset, Solace::MemoryView src) override;
	Result<size_type> seek(OpenFID fid, INode& node, size_type offset, SeekDirection direction) override;
	Result<void> close(OpenFID fid, INode& node) override;
	Result<void> truncate(OpenFID fid, INode& node, size_type size) override;
	Result<void> sync(OpenFID fid, INode& node) override;
	Result<std::shared_ptr<SharedContent>> share(OpenFID fid) override;
	Result<Solace::Optional<size_type>> readAtOnce(OpenFID fid, size_type offset, Solace::MutableMemoryView dest) override;

private:
	struct Watches;

	HostFS(int rootFd, Solace::uint64 device, Solace::uint32 uid) noexcept;

	int				_root;
	Solace::uint64	_device;  //!< Inode numbers are unique on one device only: nothing on another one is served
	Solace::uint32	_uid;
	std::unique_ptr<Watches>	_watches;  //!< Made when the first file is watched
	/// Content of the open files that were shared. It has the descriptor of the file from then on.
	std::unordered_map<OpenFID, std::shared_ptr<SharedContent>>	_shared;
};


}  // namespace kasofs
#endif  // KASOFS_HOSTDRIVER_HPP
