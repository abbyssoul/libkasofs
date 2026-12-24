/*
*  Copyright (C) Ivan Ryabov - All Rights Reserved
*
*  Unauthorized copying of this file, via any medium is strictly prohibited.
*  Proprietary and confidential.
*
*  Written by Ivan Ryabov <abbyssoul@gmail.com>
*/
/*******************************************************************************
 * KasoFS: News about changes of files
 *	@file		change.hpp
 ******************************************************************************/
#pragma once
#ifndef KASOFS_CHANGE_HPP
#define KASOFS_CHANGE_HPP

#include "vinode.hpp"

#include <solace/stringView.hpp>

#include <functional>


namespace kasofs {

/// What somebody who remembers something about files has to forget.
enum class ChangeKind : Solace::byte {
	Attributes,  //!< Permissions, times or the number of links
	Content,  //!< Data was written or truncated, or a writer closed the file. This changes the attributes too
	Name,  //!< In a directory, a name was added or removed, or leads to another file. This changes the attributes too
	Everything,  //!< Some changes were lost, so any file can have changed
};


/// A change of a node that is watched, @see Vfs::watch.
struct Change {
	ChangeKind			kind;
	INode::Id			node;  //!< It means nothing for Everything
	Solace::StringView	name{};  //!< For Name only. It is valid during the call that reports the change
};


/// Gets changes as they are made or found. It must not use the VFS: it is called in the middle of its operations.
using ChangeObserver = std::function<void(Change const&)>;


}  // namespace kasofs
#endif  // KASOFS_CHANGE_HPP
