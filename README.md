# LiteBlob WebDAV plugin

[![Version](https://img.shields.io/badge/version-1.0.1-blue.svg)](https://github.com/partoska/liteblob-webdav/releases/tag/v1.0.1)
[![License](https://img.shields.io/badge/license-MIT-green.svg)](LICENSE.txt)
[![Build](https://github.com/partoska/liteblob-webdav/actions/workflows/build.yml/badge.svg)](https://github.com/partoska/liteblob-webdav/actions/workflows/build.yml)

Use the WebDAV storage you already have as a [LiteBlob](https://github.com/partoska/liteblob)
object store. Keep your data on a NAS, a cloud drive or an Apache `mod_dav`
server and use the same CLI and HTTP API for tags, byte ranges, ETags,
conditional requests and `liteblob sync`. You don't need to mount the drive.

## Quick start

[Install the plugin](#installation) and set `WEBDAV_USERNAME` and
`WEBDAV_PASSWORD` in the server's environment. Point `url` at an **existing
WebDAV folder** and choose two unused paths under it. LiteBlob creates
`blobs/store` for the bodies and `blobs/meta` for the metadata in this example.

**Run only one writer per store.** To sync into a running server, use its
HTTP URL as the destination.

```bash
liteblob serve --plugin webdav -o url=https://dav.example.com/files \
               --store blobs/store --meta blobs/meta --limit 64M
```

This accepts objects up to 64 MiB each. LiteBlob's default is 1 MiB.
In a second terminal, check that `liteblob info` reports the `webdav` plugin,
then store a tagged build log and read it back.

```bash
liteblob info
id=$(printf 'Build passed\n' | liteblob put - -t kind=log)
liteblob get "$id"    # prints Build passed
```

## Features

- **Bounded memory.** With streaming uploads, a 256 MiB upload and download
  used about 17 MiB of peak resident memory in `liteblob serve` on macOS
  with a local Apache server and `--limit 256M`.
- **Versioned writes.** LiteBlob stores each new body before publishing its
  metadata. On servers that replace files atomically with `MOVE`, readers
  get the old version or the new one. If the server keeps the old file,
  the plugin warns and uses a direct `PUT`. Atomicity then depends on the
  [server](#servers).
- **Connection reuse and retries.** Requests share connections and TLS
  sessions. The plugin retries transient failures with backoff when safe.
  If a metadata write may already have succeeded, LiteBlob checks the
  stored version before deciding which body to keep.
- **Optional sharding.** Spread objects over folders named after the last
  hex digits of their ids on servers that slow down with many files in one
  folder.

## Installation

Download the archive for your LiteBlob executable from
[GitHub Releases](https://github.com/partoska/liteblob-webdav/releases).
The release notes give the LiteBlob version used for the build.
Choose `amd64` for x64, `arm64` for ARM64 or `armhf` for 32-bit Raspberry Pi
OS (ARMv6 and newer). The universal macOS archive supports both Intel and
Apple Silicon.

Verify the archive against `SHA256SUMS`, then unpack it into your LiteBlob
installation prefix (the directory containing `bin`). The plugin will be
available as `--plugin webdav`.

On Ubuntu 24.04, Debian 13 and newer you can install the `.deb` package
instead. It needs the `liteblob` package and puts the plugin where that
package looks for it:

```bash
sudo apt install ./liteblob-webdav_<version>_linux_amd64.deb
```

| Platform | Archive suffix | Installed library |
|---|---|---|
| Linux | `linux_amd64.tar.gz`, `linux_arm64.tar.gz`, `linux_armhf.tar.gz` | `lib/libwebdav-liteblob.so` |
| macOS | `darwin_universal.tar.gz` | `lib/libwebdav-liteblob.dylib` |
| Windows | `windows_amd64.zip`, `windows_arm64.zip` | `bin/webdav-liteblob.dll` |

Linux builds target Ubuntu 24.04 (`armhf`: Raspberry Pi OS 13) and use the
system libcurl. The macOS build requires macOS 13.3 or newer. The Windows
DLL includes libcurl and uses Windows TLS (Schannel). For a standalone
`liteblob.exe`, put `webdav-liteblob.dll` next to it.

For a different location, pass `--plugin-path` with the library directory,
set `LITEBLOB_PLUGIN_PATH`, or give the full library path, e.g.
`--plugin /opt/lib/libwebdav-liteblob.so`.

### Build from source

Use a [LiteBlob installation](https://github.com/partoska/liteblob#installation)
that includes its headers and CMake package. You need CMake 3.20 or newer,
a C++20 compiler and libcurl 7.68 or newer. LiteBlob's CMake package
also looks for Boost headers 1.81 or newer.

```bash
# Ubuntu 24.04: sudo apt install cmake g++ libboost-dev libcurl4-openssl-dev
# macOS with Xcode command line tools: brew install cmake boost
git clone https://github.com/partoska/liteblob-webdav.git
cd liteblob-webdav
prefix=/usr/local    # Set this to the prefix containing bin/liteblob.
./build.sh -j 8 -- -DCMAKE_PREFIX_PATH="$prefix"
cmake --install build --prefix "$prefix"    # Use sudo if required.
```

## Usage

`--store` and `--meta` are relative paths under `url`. Their defaults are
`store` and `meta`. Give each store two folders of its own. The account
needs permission to list, read, create, move and delete files and create
folders there.

```bash
# Use the default folders under an existing WebDAV collection.
liteblob serve --plugin webdav -o url=https://dav.example.com/files --limit 64M

# Create a separate store with two levels of shard folders.
liteblob serve --plugin webdav -o url=https://dav.example.com/files \
               --store archive/store --meta archive/meta -o depth=2 --limit 64M

# Or use an INI file.
liteblob serve --config liteblob.ini
```

```ini
# liteblob.ini
[liteblob]
plugin = webdav
store = blobs/store
meta = blobs/meta
limit = 64M

[plugin.webdav]
url = https://dav.example.com/files
```

| Option | Default | Meaning |
|---|---|---|
| `url` | `WEBDAV_URL` | Existing WebDAV collection at an `http://` or `https://` URL without credentials, query or fragment. |
| `username`, `password` | `WEBDAV_USERNAME`, `WEBDAV_PASSWORD` | Credentials. Options appear in `ps`. Prefer the variables. |
| `auth` | `basic` | `basic`, `digest` or `any`. Negotiation may need an extra round trip. |
| `depth` | `0` | Shard folders. Choose `0` (none), `1` or `2` when creating a store. |
| `upload` | `auto` | `stream` sends bodies as they arrive. `spool` collects them first, in memory up to 1 MiB, then in a private temporary file, and sends them with their length. `auto` probes the server when the store opens. |
| `spool_dir` | system temp | Directory for spooled bodies. Allow disk space for each concurrent large upload. |
| `ca_file` | system | CA certificate bundle (PEM), e.g. for a self-signed server. |
| `timeout` | `10` | Connect timeout in seconds, from 1 to 3600. |
| `retries` | `3` | Retry a repeatable failed request up to 0–6 times. Delays are 0.25, 1, 4, 16, 64 and 256 seconds. |

Use `https://` unless the server is on a trusted network. With Basic
authentication, the password goes along with every request.

## Layout

```
<url>/<store>/.liteblob                layout format and depth
<url>/<store>/.store-id                <id>-store
<url>/<meta>/.store-id                 <id>-meta
<url>/<store>/<uuid>.<version>         body at depth 0
<url>/<store>/3f/a1/<uuid>.<version>   body at depth 2 for an id ending in 3fa1
<url>/<meta>/<uuid>.ini                metadata, sharded like the bodies
<url>/<meta>/.tmp/                     metadata being uploaded
<url>/<store>/.tmp/                    server probes
```

A body never changes. Its metadata names the version in use. A crash can
leave an unused body behind. `liteblob gc` removes those bodies. Bodies
stored as `<uuid>` by earlier versions keep working and get versioned names
when replaced. On startup the plugin removes its own remote temporary files
older than a day.

LiteBlob checks that the two folders belong together. After a restore,
verify both locations before using `liteblob adopt` to pair them. LiteBlob
refuses swapped folders. If a marked store loses its layout file, restore
the file before opening the store.

An incomplete WebDAV listing fails the operation. Misplaced object files
and metadata among the bodies stop `gc` and `sync --delete` so they cannot
mistake a misplaced object for a missing one.

The layout matches the built-in filesystem backend. To copy a running store
into a local directory, use `liteblob sync http://127.0.0.1:8081 ./backup`.
It checks what it copies and resumes on the next run. If you copy with a
WebDAV client instead, stop all writers first and copy both folders in full,
including hidden files.

## Servers

The plugin has been tested with Apache `mod_dav` and public cloud WebDAV
services. When opening a store for writing it tests upload and replacement
behaviour in `<store>/.tmp/`. Opening a read-only source for `liteblob sync`
creates, probes and cleans up nothing.

| Server behaviour | Plugin behaviour |
|---|---|
| Ignores `Range` and sends the whole body | Reads and skips to the offset locally. |
| Sends no `Content-Length` on `HEAD` | Requests the size with `PROPFIND`. |
| Rejects chunked uploads with HTTP 400, 411 or 501, or stores the wrong size | `upload=auto` verifies an upload with a known length and switches to spooling. |
| Keeps the target on `MOVE` with `Overwrite: T` | Warns at startup and replaces metadata with one `PUT`. A reader may see partial metadata if the server writes in place. |
| Shows new folders after a delay or throttles requests | Retries when safe. For longer pauses, try `-o retries=5`. |
| Limits how many folders can be created in a short time | Keep `depth=0` so uploads need no new shard folders. |

If startup fails during the chunked upload probe, try `-o upload=spool`.
A failed listing requires readable `resourcetype` properties on the
collection and its children. Check access to both folders and their shards.

## Development

```bash
prefix=/usr/local
# Offline tests with sanitizers.
./test.sh -DCMAKE_PREFIX_PATH="$prefix"
# Apache in Docker, both modes, depths 0–2.
./test.sh -l -DCMAKE_PREFIX_PATH="$prefix"
```

The tests run LiteBlob's conformance kit and plugin-specific checks in a
fresh folder per test under `WEBDAV_TEST_URL`. Each run deletes its own
test folders at the end. For another server, set the credentials in the
environment and use a dedicated scratch collection.

```bash
WEBDAV_TEST_URL=https://dav.example.com/scratch ./build/liteblob_webdav
```

`WEBDAV_TEST_DEPTHS` (default `0`), `WEBDAV_TEST_UPLOAD` and
`WEBDAV_TEST_RETRIES` select the settings. With `-l`, set `WEBDAV_TEST_CLI`
to an installed LiteBlob executable to test plugin discovery and an upload
to a server that requires `Content-Length`.

`test.sh` leaves a sanitizer build in `build/`. Run `./build.sh` again
before installing the plugin for use with a regular LiteBlob executable.

## Contributing

Contributions are welcome — see [CONTRIBUTING.md](CONTRIBUTING.md). To report a
security issue, follow [SECURITY.md](SECURITY.md).

## License

MIT. See [LICENSE.txt](LICENSE.txt). The plugin uses only the LiteBlob plugin
interface, which the
[LiteBlob Plugin Exception](https://github.com/partoska/liteblob/blob/main/LICENSE-EXCEPTION.txt)
allows under any license.

LiteBlob website: <https://lab.partoska.com/liteblob>.

Copyright (C) 2026 Fabrika Charvat s.r.o. Developed by the
[Partoska Laboratory](https://lab.partoska.com) team. Contact the team at
ask &lt;at&gt; partoska.com.
