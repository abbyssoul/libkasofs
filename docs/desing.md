# Design of KasoFS - virtual filesystem library

## The tree

A `Vfs` is a table of nodes, and directories that link names to them. Directories are kept by a built-in driver, `DirFs`.
All other nodes belong to the driver that made them.

- A directory has exactly one link, from its parent. The root is its own parent. So `..` has one meaning, and there are
  no cycles.
- A file can have any number of links, in any directories. Each link has a `LinkId`, which it keeps when renamed.
- A name is one path element: it can not be empty, `.` or `..`, nor contain `/` or NUL. Creating, linking and renaming
  share this check, and it is made before anything changes.

## Nodes and their ids

A node exists while it has links or pins. An open `File` and an `EntriesEnumerator` hold one pin each, and release it
once: they can be moved, not copied. When the last link and pin are gone, the driver destroys the node.

An `INode::Id` is the index of a slot in the table and a generation. A slot is used again after its node was destroyed,
but each node gets a new generation, so an id never comes to mean another node. Creating a node fails with `ENOSPC` when
the VFS has its maximum number of nodes, or after 2^32 - 1 nodes were made in its lifetime.

## Drivers

A driver implements `Filesystem`. It can be unregistered only when it has no nodes. The directory driver can not be
unregistered.

Drivers do not keep file positions. A `File` has one for reading and one for writing, and gives each operation its
offset. A read at or past the end returns nothing.

`RamFS` limits the size of a file and of all files together, and checks both before it changes anything. A write past the
end leaves a gap that reads as zeros and counts as data. The memory allocated can be up to twice the size of the data,
as growing files get room to grow further.

## Permissions

A user has one uid and one gid. The owner's permissions apply if the uid is the same, otherwise the group's if the gid
is, otherwise those for others. No uid is special: 0 has no extra rights.

| Operation | Needs |
| --- | --- |
| `walk` | Read on each directory that a name is looked up in. Unix asks for execute instead |
| `open` | The permissions it is opened with. They are not checked again for the open file |
| `enumerateDirectory` | Read on the directory |
| `mknode`, `createDirectory`, `link`, `unlink`, `rename` | Write on the directory. Nothing on the file itself |

A new node belongs to the user who makes it, and its permissions are limited by those of its directory.

Operations without a `User` check nothing: `nodeById`, `lookup`, `entryOf`, `entryByLink`, `parentOf`, `updateNode`,
`findFs`, and registering drivers. `updateNode` can change the owner and permissions of a node. They are for trusted code,
such as a server that has checked the request: do not pass a client's request on to them as it is.
