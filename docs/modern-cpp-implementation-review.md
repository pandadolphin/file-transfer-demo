# Modern C++ Implementation Review

Date: 2026-05-15
Branch reviewed: `development/modern-cplusplus`

Scope: C++ rewrite of `fservd` / `fget`, reviewed as an interview
demonstration for a role asking for modern C++11/14/17+, multithreading and
concurrency, memory management and performance optimization, and file I/O /
systems-level programming.

## Executive Summary

This branch is now a strong interview demo. The rewrite is not just a
syntax-level C-to-C++ port: it uses RAII ownership, move-only resource wrappers,
typed protocol parsing, bounded message handling, CMake tests, sanitizer support,
and a clear compatibility story against the original C wire protocol.

The strongest signal is in the systems-C++ boundaries:

- `ScopedFd` owns POSIX file descriptors with move-only RAII.
- `PartFile` makes partial-download cleanup the default path.
- `ByteReader` / `ByteWriter` make endian-aware binary parsing explicit.
- `Result<T>` keeps recoverable I/O and protocol errors out of exception paths.
- `std::jthread`, stop tokens, and `std::counting_semaphore` express server
  concurrency without detached threads or manual lifetime cleanup.

The first review pass found issues that an interviewer could reasonably probe:
worker lifecycle semantics, stalled-write shutdown behavior, loose frame
validation, 32-bit file-offset overflow, `atoi()` parsing, and release-build
`ByteWriter` bounds. Those were fixed in granular follow-up commits.

## Verification Performed

- `cmake --build build`: passed.
- `ctest --test-dir build --output-on-failure`: passed, 17/17 registered CTest
  tests. The integration CTest contains 17 end-to-end Python scenarios.
- `cmake --build build-san`: passed.
- `ctest --test-dir build-san --output-on-failure`: passed, 17/17 registered
  CTest tests under ASan/UBSan.
- Static analysis was not run because `clang-tidy`, `clang++`, and `cppcheck`
  are not installed in this environment.

## JD Alignment

| JD area | Current signal | Assessment |
|---|---|---|
| Modern C++11/14/17+ | Uses C++20 features including `std::jthread`, `std::stop_token`, `std::counting_semaphore`, `std::span`, `std::filesystem`, `std::optional`, `std::variant`, typed enums, and RAII wrappers. | Strong. Be ready to explain C++17 equivalents for `jthread` and `counting_semaphore`. |
| Multithreading and concurrency | Thread-per-connection server, semaphore admission control, tracked worker completion, cooperative stop requests, self-pipe signal wakeup, and bounded socket I/O waits. | Strong for a compact systems demo. |
| Memory management and performance | No raw `malloc` / `free` in the rewrite, move-only fd ownership, `std::vector` / `std::array` / `std::span`, bounded frame allocation, and `.part` cleanup via RAII. | Strong memory-management signal. Performance tradeoffs are clear and documented. |
| File I/O and systems-level programming | POSIX sockets, `poll`, signal handling, binary file streaming, CRC validation, atomic rename pattern, path validation, and sparse-file edge testing. | Strong. The code demonstrates practical Linux/POSIX experience. |

## Fixes Applied

### 1. Server worker lifecycle and shutdown

Commit: `9785d09` (`Fix server worker shutdown lifecycle`)

What changed:

- Workers are tracked as `std::jthread` plus a shared completion flag.
- Completed workers are joined and removed during accept-loop churn.
- Shutdown requests stop on all active workers before joining.
- Accepted sockets now get send and receive timeouts.
- Handlers check stop tokens between full and delta transfer chunks.
- The self-pipe is nonblocking on both ends and the signal handler does a
  best-effort async-signal-safe write.

Why it matters:

The original code used good primitives but had misleading lifecycle semantics:
completed `std::jthread`s remained joinable, so the worker vector was not
actually pruned, and server-level stop did not directly stop the jthreads. This
fix makes the concurrency story accurate and defensible.

### 2. Protocol validation and size limits

Commit: `33d24d3` (`Tighten file transfer protocol validation`)

What changed:

- Full transfers above the 32-bit `FILE_DATA` offset limit are rejected before
  CRC calculation or file streaming.
- Server file requests reject trailing payload bytes.
- Delta requests require the exact checksum payload length.
- Client downloads validate exact metadata and completion frame sizes.
- Client downloads validate `FILE_DATA` offsets, chunk sizes, total byte count,
  and final CRC frames.
- Delta reconstruction rejects trailing instruction bytes and checks the
  reconstructed output size.
- Integration coverage was added for trailing file requests, oversize full
  transfers, and bad `FILE_DATA` offsets.

Why it matters:

CRC catches accidental corruption, but protocol code should still reject frames
that do not match the documented contract. These checks make the "wire-frozen"
claim much stronger.

### 3. CLI parsing and include/comment hygiene

Commit: `377ba31` (`Use strict CLI port parsing`)

What changed:

- `fservd` and `fget` now parse ports with `std::from_chars`.
- Partial numeric strings such as `123abc` are rejected instead of being accepted
  as `123`.
- Integration coverage was added for strict port parsing.
- Headers now directly include the standard-library facilities they use.
- The stale CRC32 table comment was corrected.

Why it matters:

This is a small polish point, but interview code benefits from avoiding legacy C
parsing APIs when a precise modern C++ option is available.

### 4. ByteWriter release-build bounds

Commit: `a5a8b9a` (`Harden ByteWriter bounds checks`)

What changed:

- `ByteWriter` no longer relies on debug-only `assert()` for capacity checks.
- Writer overflow now terminates in all builds instead of writing past the
  destination `std::span`.

Why it matters:

All current writer call sites pre-size buffers from protocol constants, so an
overflow is a programmer error. Even so, release builds should fail closed rather
than turn an internal size bug into memory corruption.

## Remaining Tradeoffs

These are acceptable for an interview demo if explained clearly:

- Delta transfer still buffers one complete `MSG_DELTA_DATA` response. This keeps
  the protocol simple, but a production delta engine would stream instructions.
- Full transfer computes CRC by reading the file before streaming it, so static
  served files are assumed. A production server would serve immutable snapshots
  or precomputed manifests.
- The integration suite covers idle clients and malformed protocol cases, but it
  does not yet include a slow-reader SIGTERM stress test.
- CRC32 provides accidental-corruption detection, not authentication. TLS or
  signing would be needed outside a trusted factory LAN.
- The server is intentionally thread-per-connection. That is fine for a compact
  demo with a hard 32-connection cap; a high-scale service would likely move to
  an event loop or worker pool.

## Interview Narrative

A good way to present the rewrite:

- "I preserved the original wire protocol byte-for-byte and used the Python
  integration suite as the compatibility contract."
- "I replaced manual resource cleanup with RAII wrappers for descriptors and
  partial files."
- "I used `std::span<std::byte>` to make binary buffer ownership and endian
  parsing explicit."
- "I used `std::jthread` and stop tokens to avoid detached threads and make
  shutdown behavior explicit. In C++17, I would use an RAII thread wrapper plus
  an atomic/shared cancellation flag."
- "I enforce the protocol's 32-bit offset limit rather than silently wrapping."
- "I treat CRC32 as an integrity check for trusted networks, not as security."

The strongest message is not "I used modern features"; it is that each C++
feature removes a concrete class of C failure: leaked descriptors, double close,
ambiguous return codes, stale `.part` files, endian mistakes, unbounded
allocation, and detached-thread lifetime bugs.
