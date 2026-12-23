# Contributing to the LiteBlob WebDAV plugin

Thank you for your interest in contributing! Here's everything you need to get started.

## Getting Started

### Prerequisites

- A C++20 compiler: GCC 13+, Clang 17+ or Xcode 16+
- CMake 3.20+
- An installed [LiteBlob](https://github.com/partoska/liteblob#installation)
  with its headers and CMake package, and Boost 1.81+ headers, which that
  package looks for
- libcurl 7.68+ with its headers
- Docker, for the tests against a local WebDAV server
- Git, and bash for the scripts

### Building

```bash
git clone https://github.com/partoska/liteblob-webdav.git
cd liteblob-webdav

# Debug build with sanitizers and tests (recommended for development).
# Set the prefix to the one containing bin/liteblob.
./build.sh -d -s -t -j 8 -- -DCMAKE_PREFIX_PATH=/usr/local
```

### Build options

| Flag | Description |
|------|-------------|
| `-d` | Debug build (includes debug symbols) |
| `-s` | Enable address and undefined behavior sanitizers |
| `-t` | Build and register the tests |
| `-j N` | Use N parallel build jobs |

Arguments after `--` go to CMake.

### Running tests

```bash
# Debug + sanitizers build, then the tests that need no server
./test.sh
# All tests, against an Apache WebDAV server in Docker
./test.sh -l
# Only tests whose names contain "dav_"
./build/liteblob_webdav dav_
```

The tests run LiteBlob's plugin conformance kit against the server, and
cover requests, answers and failures of their own. See Development in the
[README](README.md#development) for running them against another server.

## Submitting Changes

1. Fork the repository and create a branch from `main`.
2. Make your changes — keep commits focused and atomic.
3. Run all tests (`./test.sh -l`) and verify they pass.
4. Format your code with `clang-format` (configuration is in `.clang-format`).
5. Open a pull request with a clear description of what you changed and why.

## Code Style

- **Standard**: C++20, no compiler extensions.
- **Formatter**: `clang-format` (GNU style with braces on every block — run it before committing).
- **Naming**: `snake_case` for types, functions and variables, `_member` for private members, `UPPER_CASE` for macros and constants.
- **Interface**: use only LiteBlob's plugin interface (`plugin.h`, `plugin.hpp`); the tests may use the rest of the library. No exception may leave the plugin.
- **Comments**: full sentences ending with a period.
- **Warnings**: all warnings are errors (`-Wall -Wextra -Werror -pedantic -Wconversion`) — fix them, don't suppress them.
- **Headers**: every source file starts with the license header of the existing files.

When adding or changing an option, also update its table in `README.md`.

## Reporting Issues

Please use the GitHub issue tracker, and [SECURITY.md](SECURITY.md) for
security problems. Bug reports are most useful when they include:

- The versions of the plugin and of LiteBlob (`liteblob --version`)
- Your operating system and architecture
- The WebDAV server you use
- The server's settings, **without credentials**
- The exact command or HTTP request, and its exit status or response
- LiteBlob's log lines around the problem

## License

By contributing, you agree that your contributions will be licensed under the [MIT License](LICENSE.txt).
