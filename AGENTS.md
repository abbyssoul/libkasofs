# Working on libkasofs

libkasofs is the virtual file system served by libapsio, the reference 9P file server. It knows nothing about the protocol or I/O.

Read [the C++ coding conventions](docs/coding_convention.md) before writing or reviewing C++ in this repository.
They are [libsolace](https://github.com/abbyssoul/libsolace)'s conventions with this project's specifics.
Apply them to library code, examples and tests. Keep changes local and keep the code buildable as C++17 through C++23.

- Never allocate implicitly. Resource-owning types are move-only and are created by `make*` factories that take a
  `MemoryManager&` and return `Result<T, Error>`. Containers have a fixed capacity and never grow.
- Return expected failures as `Result` (`Ok`, `makeError`), and absence as `Optional` (`none`). Exceptions are
  only for contract violations, raised through the `assert*` helpers.
- Return outputs by value. Use an output parameter only for caller-owned storage, as a writable view or `T& dest`,
  and never as a pointer. New constants are `PascalCase`.
- Use east const and default to `auto const` for initialised locals. Use `mv`/`fwd` rather than
  `std::move`/`std::forward`. Use libsolace views and containers rather than STL ones. Views are trivially
  copyable: pass them by value.
- Format with `.clang-format`: tabs, 120 columns, and the return type on its own line in top-level definitions.
- Dependencies that are not released yet (libsolace) must be exported to the Conan cache first:
  `bash ci/export-deps.sh` (or `DEPS_SOURCE=.. bash ci/export-deps.sh` to use sibling checkouts).
- `make test` runs `conan install` only when `build/<type>/CMakeCache.txt` is missing. After changing a sibling
  dependency, export it again (`conan export .` in its checkout) and delete that file, or the build keeps the old
  package: this hid a libkasofs fix from libapsio's tests more than once. A new `CPPSTD` needs the same. Passing
  `-DCMAKE_CXX_STANDARD` to CMake does nothing, as Conan's toolchain file sets it: a "C++23" run was C++17. Check with
  `-std=` in the output of a verbose build.
- `noexcept` functions must not allocate, not even a `std::string` for a lookup: a failure ends the server for all its
  clients. `HostFS::unwatch` did, when a client disconnected. `test/test_hostfsAllocation.cpp` fails all allocations
  while a watch is released: extend it for other functions of this kind. Run such tests on tmpfs (`/dev/shm`): file
  handles of ext4 are so short that `std::string` holds them without allocating, which hides the mistake.
- Node ids are an index slot and a generation. Slots are never erased or shifted: that once broke every later node id.
  The slot of a destroyed node is used again with a new generation, so ids are never reused. Compare whole ids, not the
  index alone. libapsio builds `qid.path` from them, and fids keep only ids: see docs/desing.md.
- Closing a file can wait for the disk: the last descriptor of a removed file frees its blocks, and that is often the
  `O_PATH` one of the node. It stalled a server with a slow disk even when all other calls were on threads. Close
  through `closeWith`, see `HostFS::Closer`, and do not add a plain `close` to code of the server's thread.
- Follow [CONTRIBUTING.md](CONTRIBUTING.md) for tests and checks: register new test files in `test/CMakeLists.txt`
  and run `make test` and `make codecheck`.
