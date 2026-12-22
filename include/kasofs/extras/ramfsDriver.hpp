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
 *	@file		extras/ramfsDriver.hpp
 ******************************************************************************/
#pragma once
#ifndef KASOFS_RAMFS_DRIVER_HPP
#define KASOFS_RAMFS_DRIVER_HPP

#include "kasofs/fs.hpp"

#include <solace/memoryView.hpp>

#include <unordered_map>
#include <vector>


namespace kasofs {

/**
 * An example Virtual FS driver that exposes RAM as a filesystem.
 */
struct RamFS final : public kasofs::Filesystem {

	static VfsNodeType const kNodeType;

	RamFS(Solace::MemoryView::size_type SOLACE_UNUSED(bufferSize)) noexcept
	{}

	// Filesystem interface
	FilePermissions defaultFilePermissions(NodeType) const noexcept override { return { 0644 }; }

	kasofs::Result<kasofs::INode>
	createNode(NodeType type, kasofs::User owner, kasofs::FilePermissions perms) override;

	kasofs::Result<void> destroyNode(kasofs::INode& node) override;

	kasofs::Result<OpenFID>
	open(kasofs::INode&, kasofs::Permissions) override;

	kasofs::Result<size_type>
	read(OpenFID streamId, kasofs::INode& node, size_type offset, Solace::MutableMemoryView dest) override;


	kasofs::Result<size_type>
	write(OpenFID streamId, kasofs::INode& node, size_type offset, Solace::MemoryView src) override;

	kasofs::Result<size_type>
	seek(OpenFID streamId, kasofs::INode& node, size_type offset, SeekDirection direction) override;


	kasofs::Result<void>
	close(OpenFID streamId, kasofs::INode& node) override;

	kasofs::Result<void>
	truncate(OpenFID streamId, kasofs::INode& node, size_type size) override;

	/// Data is kept in memory only: there is nothing to make durable.
	kasofs::Result<void>
	sync(OpenFID, kasofs::INode&) override { return Solace::Ok(); }

	static bool isRamNode(INode const& node) noexcept {
		return (kNodeType == node.nodeTypeId);
	}

protected:
	using DataId = INode::VfsData;
	using ByteBuffer = std::vector<Solace::byte>;

	DataId nextId() noexcept { return _idBase++; }

private:
	DataId									_idBase{0};
	std::unordered_map<DataId, ByteBuffer>	_dataStore;
};


}  // namespace kasofs
#endif  // KASOFS_RAMFS_DRIVER_HPP
