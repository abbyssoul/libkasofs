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
end leaves a gap that reads as zeros and counts as data, but takes no memory. Data is kept in blocks of 64 KiB, so that
a file that grows is never copied as a whole, which would hold up everybody else. The memory allocated can be up to
twice the size of the data, as the blocks of small files get room to grow further.

A read or a write can take long. A driver that implements `share` lets other threads do it: a `SharedContent` refers to
nothing but the content, so it stays usable when the file is closed or the VFS is gone. Its `splice` puts data into a
pipe without copying it, if the driver supports that, so that a server can send it on. `HostFS` does. `readAtOnce` reads
what needs no waiting, so a caller can avoid the other thread for it. `descriptor` is the file of the host with the
data, if there is one, for a caller that hands reads and writes to the kernel itself, as with io_uring.

To open, create, rename or remove a file can take long too, for example when the disk is busy with its journal. These
come in parts, see [below](#operations-in-parts). Everything else belongs to the thread of the VFS.

## Mounted trees

A driver that keeps directories itself implements `TreeFilesystem`. `Vfs::mount` links its root to a name in a directory
in memory. The mount stays as long as the VFS: there is no unmount, and the name can not be removed or renamed.

The driver alone knows what the tree contains, and it can change at any time without the VFS being told. So the VFS asks
each time: every lookup, listing and `nodeById` goes to the driver, and nothing is cached. But it asks once for each
step: something it has checked can be gone when it asks again. What the VFS does keep is a table of the nodes in use,
`TreeNodes`:

- A node is made when its file is looked up. The VFS first has the driver describe the file, which takes one system call
  instead of three, and looks it up only if it has no node. The same file has the same node as long as it is in the
  table, whatever name it was found by. The driver tells files apart by `INode::fileId`.
- A node stays while something holds it: an open file, a `Vfs::Hold`, or a directory below it. After that, the last 128
  are kept, so that a caller can use an id it has just got. To keep an id for longer, take a `Hold`.
- Ids of these nodes have an index of 0x80000000 or more. A file that is dropped from the table and found again has
  another id. Use `fileId` to recognise a file over time.
- To read and write, a driver is given the node as it once was, and needs no more. Attributes that somebody asks for
  are always those of now.
- A listing can be of names and kinds only, `EntryDetail::Kind`. It takes a third of the time, as no file is looked at.
- The parent of a directory is the one it was last found in. `..` from a directory that others have moved leads to the
  old parent until the directory is looked up at its new place.

Files can be moved between directories of one tree with `Vfs::move`. Between trees, and between directories in memory,
that is `EXDEV`.

### Operations in parts

`Vfs::beginOpen`, `beginCreateFile`, `beginRename` and the like return a `Vfs::Operation`, for what must not hold up the
thread of the VFS:

1. **Begin** checks the names, the nodes and the user, on the thread of the VFS. An error is known at once.
2. **`run`** does it, on any thread. It uses a `TreeTask`, which the driver made with `TreeFilesystem::prepare`. That
   refers to neither the driver nor the VFS: `HostFS` gives it descriptors of its own.
3. **`finish`** is for the thread of the VFS again. It adds new nodes to the table, tells watchers, and has the outcome.

- An operation can be destroyed at any time. What it made and nobody took is closed. Without `finish`, watchers are not
  told, and a link that was renamed can not be found by its `LinkId` any more.
- Others can use the tree between the parts. Everything they changed is an error of the operation, or its outcome is what
  the disk made of both. If nothing holds the directory or the file until `finish`, that fails, although the disk was
  changed: so hold them.
- The names it was begun with have to stay until `finish`. One that the VFS returned does not: copy it.
- Nodes in memory, and drivers without `prepare`, have nothing to wait for: `isDone` tells that it is done already.
- `createFile`, `rename` and so on do the same at once, without a task.
- **Closing** can wait as well: the disk frees a removed file when its last descriptor is closed. This is often that of the
  node, and nobody knows in advance which one it is. So `HostFS::make` takes a function that gets the descriptors of files
  that were removed or open for writing, to close them on another thread.

### News about changes

Somebody who remembers what a VFS said, such as a server whose clients do, can be told when it is not true any more:

- **`Vfs::watch`** begins it for one node, and **observers** are called for each change of a watched node. Watch first
  and read then: a change is in what was read, or is told.
- **What the VFS and its files change** is reported during the operation, also for nodes in memory. `SharedContent` is
  the exception, as it does not know the VFS: its user calls `Vfs::changed` after a write.
- **What others change** in a mounted tree is reported by `Vfs::takeChanges`. `Watch::descriptor` is readable when it is
  time to call that.
- **"Everything"** means that changes were lost, as there were too many. Forget all.

A change says what to forget: attributes, content, or one name in a directory. It does not say what is new, and a change
that was undone, or that changed nothing, is reported too. If a node can not be watched, `watch` fails, and nothing may
be remembered without asking.

`HostFS` uses `fanotify`, which needs Linux 5.13 or newer, no privileges, and a file that the user can read:

- **Own changes are told from others** by the process, which `inotify` could not do. So changes that the program makes
  without its VFS are not reported at all. Two trees with the same files in one VFS do tell each other.
- **Each file is watched itself.** With its directory alone, a write through a name in another directory would be
  missed.
- **Writes through a mapping** (`mmap`) are reported when it ends, not before.
- **Sandboxes can forbid it:** systemd's `SystemCallFilter=@system-service` does, unless `fanotify_init` and
  `fanotify_mark` are allowed too.

### HostFS

Each node is an `O_PATH` descriptor, which stands for the file itself and not for its name. All operations start from
such a descriptor with a single name, so no path is ever resolved and nobody can swap a directory for a link in between.

- **Never outside.** Symbolic links are shown as such and never followed. Files of another file system, such as what is
  mounted below the directory, are hidden: their inode numbers could be the same as those of other files.
  An overlay file system with layers on different devices looks like that too, and can not be served. A listing of
  kinds only looks at directories, so it does show the name of a file that something is mounted on.
- **One user.** Only the user that the process runs as is let in, and the kernel decides what they can do, access control
  lists included. To serve several users, the process would have to change its identity for each request.
- **Large writes go to the disk soon.** The kernel would keep them in memory for some seconds, and then a sync has to
  wait for all of that. So the driver has it begin at once with writes of 64 KiB or more, past the first 8 MiB of a
  file. This does not make them safe: only a sync does. On a slow disk, programs that never sync can take longer.
- **Special files.** Devices, pipes and sockets are listed without permissions and can not be opened. None can be made.
- **Set-user-id** bits are not shown, and are dropped when the permissions of a file are changed.
- **Shared content** is one object for each open file, however often it is asked for. It takes over the descriptor, and
  closes it when nobody uses it any more.
- **Limits.** Each node in use takes a descriptor and each open file another one. The umask limits the permissions of new
  files. Extended attributes are not shown. `/proc` has to be mounted.

## Permissions

A user has one uid and one gid. The owner's permissions apply if the uid is the same, otherwise the group's if the gid
is, otherwise those for others. No uid is special: 0 has no extra rights.

| Operation | Needs |
| --- | --- |
| `walk` | Read on each directory that a name is looked up in. Unix asks for execute instead |
| `open` | The permissions it is opened with. They are not checked again for the open file |
| `enumerateDirectory` | Read on the directory |
| `mknode`, `createDirectory`, `link`, `unlink`, `rename` | Write on the directory. Nothing on the file itself |

In a mounted tree the driver decides instead, with `userCan` and by refusing the operation itself.

A new node belongs to the user who makes it, and its permissions are limited by those of its directory.

Operations without a `User` check nothing: `nodeById`, `lookup`, `entryOf`, `entryByLink`, `parentOf`, `updateNode`,
`findFs`, and registering drivers. `updateNode` can change the owner and permissions of a node. They are for trusted code,
such as a server that has checked the request: do not pass a client's request on to them as it is.
