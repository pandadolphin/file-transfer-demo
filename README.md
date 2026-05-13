# Firmware Distribution Server — fservd / fget (C++20)

A small file-transfer client and server in modern C++20, designed for
distributing firmware images and configuration files to devices on a
production line. This is the `development/modern-cplusplus` branch: a ground-up
rewrite of the original C11 implementation, preserving wire-protocol
compatibility byte-for-byte while exercising the C++20 toolbox.

## Scenario & Motivation

The target use case is a **factory test environment** where wireless audio
devices are programmed on a production line. A central server holds firmware
images and configuration files; multiple test stations download what they
need concurrently.

Between production batches, firmware images receive minor revisions — only a
few kilobytes change in a multi-megabyte binary. The **delta transfer**
feature exploits this: instead of resending the entire file, only the
changed 4 KB blocks travel the wire. A 1 MB image with 10 changed bytes
becomes ~8 KB on the network — a 99% bandwidth reduction.

## Building

Requirements: a C++20 toolchain (GCC 10+, Clang 12+, Apple Clang 14+), CMake
3.20+, Ninja, `{fmt}`, and Python 3.9+ for the integration tests. GoogleTest is
fetched via CMake `FetchContent` only when tests are built.

On WSL2 Ubuntu 22.04, the distro GCC 11 standard library does not provide
`std::format`, so this project uses the packaged `{fmt}` library instead:

```bash
sudo apt update
sudo apt install -y build-essential cmake ninja-build libfmt-dev python3
```

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
ctest --test-dir build --output-on-failure
```

This produces `build/fservd`, `build/fget`, and runs the full test suite —
16 GoogleTest unit cases plus the 17-scenario Python integration suite.

### Sanitizer build

Address and Undefined-Behaviour sanitizers are wired up behind a CMake option
so they are easy to enable for review or CI:

```bash
cmake -B build-san -G Ninja -DCMAKE_BUILD_TYPE=Debug -DFTD_SANITIZE=ON
cmake --build build-san
ctest --test-dir build-san --output-on-failure
```

## Usage

### Server (fservd)

```bash
fservd -d <directory> [-p <port>] [-v]
  -d DIR   Directory to serve files from (required)
  -p PORT  Listen port (default: 8080)
  -v       Verbose/debug logging
```

### Client (fget)

```bash
fget -f <filename> [-h <host>] [-p <port>] [-o <output>] [-d] [-v]
  -f FILE   Remote filename to download (required)
  -h HOST   Server hostname/IP (default: localhost)
  -p PORT   Server port (default: 8080)
  -o PATH   Local output path (default: same as -f)
  -d        Delta mode — only transfer changed blocks
  -v        Verbose/debug logging
```

```bash
# Full download
./build/fget -h 192.168.1.100 -p 8080 -f firmware_v2.3.bin

# Delta download — requires an existing local copy at the output path
./build/fget -h 192.168.1.100 -p 8080 -f firmware_v2.4.bin -o firmware.bin -d
```

## Design Notes

The rewrite is deliberately compact (~2300 LoC across `include/` and `src/`)
and leans on five modern-C++ choices that are visible at a glance:

### 1. `std::jthread` + `std::stop_token` + `std::counting_semaphore`

The server runs one `std::jthread` per connection, owned by the `Server`
object. There are no detached threads: each worker is tracked with a
completion flag, finished workers are joined and removed under connection
churn, and shutdown requests stop on remaining `jthread`s before RAII joins
them. A `std::counting_semaphore<32>` meters connection capacity — over-cap
clients receive an explicit `MSG_ERROR("server busy, try again later")`
frame and the socket is closed, which the client retry loop honours
(integration test 12).

Signal delivery to the acceptor uses the self-pipe trick: the SIGINT/SIGTERM
handler writes one byte to a pipe; the accept loop `poll()`s on the listen
socket and the pipe read end, so a signal cleanly wakes the loop without
relying on `EINTR` semantics. SIGPIPE is ignored so peer disconnects surface
through `errno` from `write(2)` instead of killing the process. Accepted
sockets have receive and send timeouts, and handlers check their stop token
between transfer chunks.

See [src/server/server.cpp](src/server/server.cpp) and
[src/server/handler.cpp](src/server/handler.cpp).

### 2. `Result<T, ErrorCode>` for fallible operations

A 70-line `Result<T, ErrorCode>` at [include/ftd/result.hpp](include/ftd/result.hpp)
replaces the C original's `int -1 / -2 / 0` conventions. Every error path
carries an `ErrorCode` enum with a stable wire-string mapping, so server
handlers can serialise their failures into `MSG_ERROR` payloads without
duplicating "what does -2 mean" logic. Exceptions are reserved for
unrecoverable startup failures (bind, listen) at the lifecycle boundary.

`recv_message` returns `Result<std::optional<Message>>` so a clean peer
disconnect (the inner `std::nullopt`) stays distinguishable from an I/O
error — this is what lets the idle-timeout test (test 13) pass without
heuristics.

When this codebase moves to C++23, the entire type can be replaced by
`std::expected` with no other changes.

### 3. `std::span<std::byte>` and explicit byte-order encoding

All wire I/O accepts `std::span<const std::byte>` and produces
`std::vector<std::byte>`. The `ByteReader`/`ByteWriter` helpers at
[include/ftd/byte_io.hpp](include/ftd/byte_io.hpp) handle big-endian encoding
via explicit byte shifts — never `std::byteswap`, never `htonl()`. This is
intentional: the Python integration suite serialises frames with
`struct.pack(">IB", …)` byte-for-byte, and the C++ implementation has to be
binary-compatible without relying on host endianness assumptions.

The CRC32 is reimplemented from scratch with the ISO-HDLC polynomial
`0xEDB88320`. The unit test pins it against the canonical
`"123456789" → 0xCBF43926` vector. That single test is the wire format's
contract anchor.

### 4. RAII resource lifecycles

Every owned OS resource is wrapped:

- `ScopedFd` ([include/ftd/socket.hpp](include/ftd/socket.hpp)) for socket
  and pipe file descriptors.
- `PartFile` ([src/client/client.cpp](src/client/client.cpp)) for the
  `<output>.part` download file. Its destructor unlinks the partial unless
  `commit()` has been called, which makes "no stale .part on failure"
  (integration test 10) the default behaviour rather than the exception
  path.
- `std::unique_ptr<addrinfo, AddrInfoDeleter>` for `getaddrinfo` results.

### 5. Wire-frozen integration tests as the contract

The Python `test_integration.py` started from the C original and is registered
as a CMake test alongside the GoogleTest unit suite. It packs and parses raw
frames (`MSG_ERROR`, `MSG_DELTA_REQUEST`, `MSG_FILE_DATA`), runs a TCP proxy
that injects "server busy" responses (test 12), detects idle-timeout
disconnects via `select()` (test 13), and now includes malformed-frame,
oversize-file, and strict CLI parsing coverage. Passing the original scenarios
byte-for-byte was the primary acceptance criterion of the rewrite; the added
scenarios document the stricter C++ validation.

## Project Structure

```
file-transfer-demo/
├── CMakeLists.txt                  # cxx_std_20, -Werror, sanitizer option
├── .clang-format / .clang-tidy     # style + lint configs
├── include/ftd/                    # public headers
│   ├── protocol.hpp                # constants, MessageType, Message
│   ├── result.hpp                  # Result<T, ErrorCode>
│   ├── byte_io.hpp                 # big-endian ByteReader / ByteWriter
│   ├── crc32.hpp                   # ISO-HDLC CRC32 (no zlib)
│   ├── socket.hpp                  # ScopedFd, EINTR-safe read/write
│   ├── filename.hpp                # path-traversal validator
│   └── log.hpp                     # fmt-based logger
├── src/
│   ├── common/                     # protocol, crc32, socket, filename
│   ├── server/                     # main + Server + Handler
│   └── client/                     # main + Client (file + delta)
└── tests/
    ├── unit/                       # GoogleTest unit tests
    └── integration/                # 17-scenario Python integration suite
```

## Wire Protocol (frozen)

Outer frame, network byte order:
```
[4 B length][1 B type][payload …]   length == 1 + payload_bytes
```

| Type   | Direction | Payload                                                           |
|--------|-----------|-------------------------------------------------------------------|
| `0x01` | C → S     | `[2 B name_len][name]`                                            |
| `0x02` | S → C     | `[8 B size][4 B crc32]`                                           |
| `0x03` | S → C     | `[4 B offset][2 B chunk_len][data]`                               |
| `0x04` | S → C     | `[4 B final_crc32]`                                               |
| `0x05` | S → C     | `[2 B err_len][error string]`                                     |
| `0x10` | C → S     | `[2 B name_len][name][4 B blk_sz][4 B nblks][crc32 × N]`          |
| `0x11` | S → C     | `[4 B n_instr][instructions...]`                                  |

Delta instructions (32 KB transfer chunks, 4 KB delta blocks):

- `COPY`: `[1 B 0x00][4 B block_idx]` — reuse the block from the client's
  existing local file.
- `DATA`: `[1 B 0x01][4 B len][bytes]` — server-supplied bytes.

## Security & Limitations

- **Path traversal**: filenames containing `..`, `/`, `\`, or control chars
  are rejected at the server boundary.
- **Bounded message size**: 8 MB cap on a single frame; server rejects with
  `MSG_ERROR` instead of allocating.
- **Bounded connections**: 32-cap via `std::counting_semaphore`; clients
  retry with exponential backoff.
- **Protocol limits enforced**: full transfers above the 32-bit `FILE_DATA`
  offset range are rejected instead of wrapping offsets.
- **CRC32 ≠ authentication**: the integrity check guards against
  truncation/bit-flips on a trusted factory LAN, not adversarial tampering.
  TLS and signing would be appropriate before any deployment over an
  untrusted network.
- **No resumable transfers**: a dropped connection means a full restart.
- **Fixed-block delta**: insertions/deletions are not handled efficiently;
  a rolling hash (rsync) would be the natural next step.

## What's Different From The C Original

For valid requests, behaviour and wire protocol remain compatible. The C++
rewrite changes representation and tightens malformed-input handling:

| Concern              | C original                              | C++20 rewrite                                          |
|----------------------|------------------------------------------|---------------------------------------------------------|
| Thread lifecycle     | `pthread_create` + detach + atomic count | tracked `std::jthread` workers; semaphore cap          |
| Signal handling      | `volatile sig_atomic_t` polled by `poll` | nonblocking self-pipe + `poll` on listen/pipe fds      |
| Error returns        | `int -1 / -2 / 0`                        | `Result<T, ErrorCode>` with wire-string mapping        |
| Buffers              | `malloc` / `free` payload pointer        | `std::vector<std::byte>`, `std::span` at boundaries     |
| File descriptors     | bare `int` + manual close                | `ScopedFd` RAII                                         |
| Atomic write         | `rename(2)` after CRC                    | `PartFile` RAII unlinks on scope-exit unless committed |
| Logging              | macros + `printf`                        | `{fmt}` + level enum                                    |
| Build                | hand-rolled Makefile                     | target-based CMake with sanitizer option               |
