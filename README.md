libkasofs
==================
[![CI][ci-shield]][ci-link]
[![License][license-shield]][license-link]

[ci-shield]: https://github.com/abbyssoul/libkasofs/actions/workflows/ci.yml/badge.svg
[ci-link]: https://github.com/abbyssoul/libkasofs/actions/workflows/ci.yml
[license-shield]: https://img.shields.io/badge/License-Apache%202.0-blue.svg
[license-link]: https://opensource.org/licenses/Apache-2.0

# Virtual File System
KasoFS is the virtual file system behind [libapsio](https://github.com/abbyssoul/libapsio), the reference
[9P](http://9p.io/sys/man/5/intro) file server built on [libstyxe](https://github.com/abbyssoul/libstyxe).
It provides the file tree that a 9P server exposes; it knows nothing about the protocol or I/O, so it can be used
and tested on its own.

- **A tree of nodes.** A `Vfs` holds inodes and the directory entries that link them. Paths are walked from a
  root, checking each directory's permissions for the requesting `User`.
- **Limits.** `RamFS` is made with a size limit for a file and for all of them, and a `Vfs` with a maximum number of
  nodes. An operation that would exceed a limit fails with `EFBIG` or `ENOSPC` and changes nothing. The number of links
  and the length of names are not limited.
- **Pluggable drivers.** A node's content is served by the filesystem driver it was created with. Drivers are
  registered with `Vfs::registerFilesystem<Driver>(...)`; directories are a built-in driver and
  [`RamFS`](include/kasofs/extras/ramfsDriver.hpp) keeps file content in memory.
- **Directories of the host.** [`HostFS`](include/kasofs/extras/hostDriver.hpp) serves a directory of a Linux host with
  everything in it, for reading and writing. `Vfs::mount` makes it appear in the tree. Other drivers can do the same for
  trees of their own, see [mounted trees](docs/desing.md#mounted-trees).
- **Node lifetime.** A node lives while it is linked into the tree or in use, such as by an open `File`: a file
  that is unlinked while open stays readable until it is closed, as on Unix. Then its driver destroys it.
  Node ids are never reused, so an id that outlived its node does not resolve to another one. The memory of a
  destroyed node is, so creating and removing files does not make the VFS grow.
- **Driver lifetime.** `Vfs::unregisterFileSystem` fails with `EBUSY` while the driver has nodes, including those of
  unlinked files that are still open.
- **File positions.** A `File` has separate read and write positions, and relative seeks start from the matching one.
  Reading at or past the end returns nothing. Writing past the end of a `RamFS` file fills the gap with zeros.
- **Files see the current node.** A `File` reads its node's state on each operation, so changes made through the
  VFS or other files are seen, and closing a file does not undo them. `File::truncate` resizes a file's data when
  its driver supports it, as `RamFS` does. `File::sync` asks the driver to make the content durable, and fails with
  `EOPNOTSUPP` unless the driver implements it.
- **Links.** Each directory entry has a `LinkId` that renaming keeps, so `Vfs::entryByLink` tells several links to one
  node apart. `Vfs::rename` keeps an existing target, and replaces it in one step with `RenameMode::Replace`.
- **Paths.** `Vfs::walk` follows `.` and `..`. A directory has one link only, from its parent; the root is its own
  parent. Files can have several links. Names can not be empty, `.` or `..`, nor contain `/` or NUL.
- **Unix permissions.** Each node has an owner, a group and `rwx` permissions. See
  [the permission model](docs/desing.md#permissions) for what is checked, and by which operations.
- **Handles.** Open files and directory enumerators refer to the `Vfs`: it must outlive them, and must not be moved
  while there are any. Changing a directory invalidates iterators over it. Nothing is synchronized between threads,
  except for what `File::share` returns: the content of an open file, for I/O that would make one thread wait.
- **Errors are values.** Every operation returns `Result<T, Error>` with a POSIX error code.

Note: unlike libsolace, the `Vfs` uses standard containers for its node table and driver registry, so they
allocate as the tree grows.

# Using this library

```cpp
#include <kasofs/kasofs.hpp>
#include <kasofs/extras/ramfsDriver.hpp>

auto vfs = kasofs::Vfs{owner};
auto const ramFs = vfs.registerFilesystem<kasofs::RamFS>(1024 * 1024);  // In-memory files, up to 1 MiB
auto const dir = vfs.createDirectory(vfs.rootId(), "ram", owner);
auto const file = vfs.mknode(*dir, "notes", *ramFs, kasofs::RamFS::kNodeType, owner);
```

To serve a directory of the host as `/files`, to the user who runs the program:

```cpp
#include <kasofs/extras/hostDriver.hpp>

auto host = kasofs::HostFS::make("/srv/files");
auto const hostFs = vfs.registerFilesystem(host.moveResult());
vfs.mount(vfs.rootId(), "files", *hostFs);
```

See [examples/ram_vfs.cpp](examples/ram_vfs.cpp), and libapsio's `mock-9p` example to serve a tree over 9P.


# Building

### Build tool dependencies
In order to build this project following tools must be present in the system:
* git (to check out project and it’s external modules, see dependencies section)
* doxygen (for documentation)
* cppcheck (static code analysis, latest version from git is used as part of the 'codecheck' step)
* cpplint (for static code analysis in addition to cppcheck)
* valgrind (for runtime code quality verification)

The code builds as C++17 through C++23. [CI](.github/workflows/ci.yml) builds and tests it on Linux (x86_64 and
arm64, GCC and Clang), macOS (arm64 and x86_64) and Windows (MSVC, experimental), like libsolace.
To install build tools on Debian based Linux distribution:
```shell
sudo apt-get update -qq
sudo apt-get install cmake git doxygen python-pip valgrind ggcov
sudo pip install cpplint
```

The library has a single external dependency [libsolace](https://github.com/abbyssoul/libsolace) managed via [Conan package manager](https://conan.io/).
Make sure [conan is installed](https://docs.conan.io/2/installation.html) on your system in order to build the project.

The build uses [Conan 2](https://docs.conan.io/2/installation.html). libsolace are not on ConanCenter in their
current form, so export their recipes into the Conan cache once before the first build:
```shell
bash ci/export-deps.sh                 # clones the dependencies into build/deps
DEPS_SOURCE=.. bash ci/export-deps.sh  # or uses sibling checkouts
```
To build and test the Conan package itself: `conan create . --build=missing`.


## Building the project
```shell
# In the project check-out directory:
# To build debug version with sanitizer enabled (recommended for development)
./configure --enable-debug --enable-sanitizer

# To build the library it self
make

# To build and run unit tests:
make test

# To run valgrind on test suit:
# Note: `valgrind` doesn’t work with ./configure --enable-sanitize option
make verify

# To build API documentation using doxygen:
make doc
```

To install locally for testing:
```shell
make --prefix=/user/home/<username>/test/lib install
```
To install system wide (as root):
```shell
make install
```
To run code quality check before submission of a patch:
```shell
# Verify code quality before submission
make codecheck
```

## License
Please see LICENSE file for details


## Authors
Please see AUTHORS file for the list of contributors
