# Firmware Distribution Server — fservd / fget

A file transfer client and server in C, designed for distributing firmware images
and configuration files to devices on a production line.

## Scenario & Motivation

This system is designed for a specific use case: a **factory test environment**
where wireless audio devices (earbuds, headsets) are being programmed on a
production line. A central server holds firmware images and configuration files;
multiple test stations connect concurrently to download the files they need.

Between production batches, firmware images are updated with minor revisions —
only a few kilobytes change in a multi-megabyte binary. The **delta transfer**
feature (described below) exploits this pattern to dramatically reduce network
usage: instead of transferring the entire file again, only the changed blocks
are sent.

## Clarifying Questions & Assumptions

In a real client engagement, I would seek clarification on the following before
committing to a design. In the absence of client input, I have made the following
assumptions:

| Question | Assumed Answer | Impact on Design |
|---|---|---|
| Typical file sizes? | 64KB – 4MB | Chunk size (32KB), max message size (8MB) |
| Max concurrent connections? | ~20 test stations | Thread-per-connection (not epoll/thread pool) |
| Server/client platform? | POSIX (Linux/macOS) | Uses pthreads, standard socket API |
| Is file integrity critical? | Yes — corrupt firmware bricks devices | CRC32 verification on every transfer |
| How often do files change? | Minor revisions between batches | Delta transfer is the key optimization |
| Filename format? | ASCII, flat directory, no subdirectories | Simple validation, no path resolution |

## Building

Requirements: GCC (or Clang), pthreads, POSIX system. Python 3.9+ is required
to run the integration tests. No external libraries.

```bash
make        # builds fservd and fget
make test   # runs integration test suite (13 tests, Python 3.9+)
make clean  # removes binaries
```

Tested on macOS 15 (Apple Clang) and Ubuntu on WSL2 (GCC). Should work on any
POSIX system with a C11 compiler.

## Usage

### Server (fservd)

```bash
fservd -d <directory> [-p <port>] [-v]

  -d DIR   Directory containing files to serve (required)
  -p PORT  Listen port (default: 8080)
  -v       Verbose/debug logging
```

Example:
```bash
./fservd -d /opt/firmware/ -p 8080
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

Examples:
```bash
# Full download
./fget -h 192.168.1.100 -p 8080 -f firmware_v2.3.bin

# Delta download (requires existing local copy)
./fget -h 192.168.1.100 -p 8080 -f firmware_v2.4.bin -o firmware.bin -d
```

## Design Decisions

### Protocol

Binary protocol over TCP with explicit message framing:

```
[4 bytes: length (network order)][1 byte: type][payload]
```

**Why binary, not text?** This is firmware distribution tooling for an embedded
environment. Binary framing is natural, efficient, and avoids the overhead and
ambiguity of text parsing. Every embedded engineer reading this code will
recognize the pattern.

**Message framing** is critical because TCP is a byte stream, not a message
stream. The 4-byte length prefix ensures the receiver always knows exactly how
many bytes to expect, handling partial reads correctly.

### Concurrency: Thread-per-connection

Each client connection is handled by a detached thread. A global atomic counter
enforces a maximum of 32 simultaneous connections. If the limit is reached, the
server sends an explicit error message ("server busy") before closing — the
client knows what happened and can retry.

**Why not a thread pool?** For ≤20 concurrent connections, thread creation
overhead is negligible. Thread-per-connection is simpler code, fewer
synchronization primitives. Thread pool would be warranted at 100+ connections.

**Why not epoll/select?** Same reasoning — the added complexity isn't justified
for this connection count. The design documents this as a future scaling path.

### CRC32 Integrity

Every file transfer includes a CRC32 checksum computed by the server and
verified by the client after download. The CRC32 implementation is
self-contained (~20 lines) with no external dependencies — no zlib required.

**Why CRC32 and not SHA-256?** CRC32 is sufficient for detecting data
corruption (bit flips, truncation). This is integrity checking, not security.
SHA-256 would be appropriate if we needed to verify file authenticity, but the
factory automation network specifies a trusted network.

### Atomic Writes

Both full and delta downloads write to a `.part` temporary file, verify the
CRC32 checksum, and only then `rename()` to the final path. If the transfer
is interrupted or the checksum fails, the `.part` file is cleaned up and any
existing good copy at the output path is preserved.

### Delta Transfer

When a client already has a previous version of a file, the delta mode
dramatically reduces bandwidth:

1. **Client** divides its local file into 4KB blocks and computes a CRC32 for
   each block
2. **Client** sends the filename and all block checksums to the server
3. **Server** compares each block's checksum against the current file:
   - **Match** → emit a COPY instruction ("reuse your local block N")
   - **Mismatch** → emit a DATA instruction (send the new block bytes)
4. **Client** reconstructs the file from old blocks + new data, verifies CRC32

**Real-world impact:** A 1MB firmware image with 10 changed bytes results in
~8KB transferred instead of 1MB — a **99% bandwidth reduction**. On a factory
LAN with 20 stations updating simultaneously, this is the difference between
a 30-second batch update and a near-instant one.

This is a simplified version of the rsync algorithm. The key simplification is
using fixed-size aligned blocks (no rolling hash), which is appropriate because
firmware images don't typically have insertions or deletions — they have in-place
modifications at known offsets.

## Project Structure

```
├── Makefile               # Builds fservd + fget, runs tests
├── common/
│   ├── protocol.h         # Wire protocol definitions, constants
│   ├── protocol.c         # Message framing, CRC32, I/O helpers
│   └── log.h              # Logging macros (header-only)
├── server/
│   ├── server.c           # Accept loop, thread management, signals
│   └── handler.c / .h     # Per-connection request handling
├── client/
│   └── client.c           # Connect, download, delta logic
└── test/
    └── test_integration.py # 13 end-to-end integration tests
```

## Testing

The integration test suite covers:

| # | Test | What it verifies |
|---|---|---|
| 1 | Small file transfer | Basic happy path |
| 2 | Large file (2MB) | Multi-chunk streaming |
| 3 | Empty file | Edge case: zero bytes |
| 4 | Single byte file | Edge case: minimal file |
| 5 | Nonexistent file | Error handling |
| 6 | Path traversal | Security: `../../etc/passwd` rejected |
| 7 | 10 concurrent clients | Concurrency correctness |
| 8 | Delta transfer | Changed blocks only, correct reconstruction |
| 9 | Delta without local file | Error: no silent fallback |
| 10 | Atomic write | No `.part` file left on error |
| 11 | Malformed delta block size | Server rejects invalid request and stays alive |
| 12 | Server busy retry | Client retries with backoff when server is at capacity |
| 13 | Idle client timeout | Idle connection is closed and capacity is freed |

The canonical test entrypoint is **`make test`**, which runs the Python 3.9+
integration suite in `test/test_integration.py`.
The suite uses `unittest` with a custom sectioned runner for readable CLI output,
and it remains compatible with `pytest` if you want to invoke it manually.

## Security Considerations

- **Path traversal protection**: Filenames containing `..`, `/`, or `\` are rejected
- **Control character rejection**: Non-printable characters in filenames are rejected
- **Bounded message size**: 8MB maximum prevents memory exhaustion
- **Bounded connections**: 32 max prevents resource exhaustion
- **No shell injection**: Filenames are never passed to shell commands

## Limitations & Future Work

- **No TLS/encryption**: Appropriate for a trusted factory LAN, but would need
  TLS for deployment over untrusted networks
- **No resumable transfers**: If a connection drops mid-transfer, the client
  must restart. Adding offset-based resume would be straightforward
- **No file listing**: Client must know the filename. A LIST command would be
  a natural extension
- **No authentication**: Any client can connect and download. Access control
  would be needed for multi-tenant environments
- **Thread pool**: For 100+ concurrent connections, replace thread-per-connection
  with a thread pool or epoll-based event loop
- **Rolling hash for delta**: The current fixed-block approach doesn't handle
  insertions/deletions well. A rolling hash (as in rsync) would handle
  arbitrary modifications more efficiently