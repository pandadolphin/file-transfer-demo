#!/usr/bin/env python3
"""
Integration test suite for fservd/fget file transfer system.

Covers 17 end-to-end scenarios with structured subprocess management,
temporary file handling, protocol-level validation, and concurrent workload
checks.

Usage:
    python3 test/test_integration.py               # from project root (formatted output)
    python3 -m unittest test.test_integration -v   # with unittest runner
    python3 -m pytest test/test_integration.py -v  # with pytest
"""

import sys

if sys.version_info < (3, 9):
    sys.exit("Python 3.9+ required (current: {}.{})".format(*sys.version_info[:2]))

import filecmp
import os
import random
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from typing import List, Optional, Tuple, Union

PROJECT_ROOT = Path(__file__).resolve().parent.parent
# CMake-driven runs set FSERVD_BIN / FGET_BIN to the freshly built executables.
# Falling back to PROJECT_ROOT preserves the original test invocation pattern.
FSERVD = Path(os.environ.get("FSERVD_BIN") or (PROJECT_ROOT / "fservd"))
FGET = Path(os.environ.get("FGET_BIN") or (PROJECT_ROOT / "fget"))


def random_port() -> int:
    return random.randint(10000, 59999)


class FservdProcess:
    """Context manager that starts fservd and ensures cleanup on exit."""

    def __init__(self, serve_dir: str, port: int):
        self.serve_dir = serve_dir
        self.port = port
        self.proc: Optional[subprocess.Popen] = None

    def __enter__(self) -> "FservdProcess":
        self.proc = subprocess.Popen(
            [str(FSERVD), "-d", self.serve_dir, "-p", str(self.port)],
            stdout=subprocess.DEVNULL,
            stderr=sys.stderr,
        )
        # Wait briefly for the server to bind its listening socket
        time.sleep(0.5)
        if self.proc.poll() is not None:
            raise RuntimeError(f"fservd exited immediately (code {self.proc.returncode})")
        return self

    def __exit__(self, *exc):
        if self.proc and self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()


def run_fget(*args: str) -> subprocess.CompletedProcess:
    """Run fget with the given arguments, capturing output."""
    return subprocess.run(
        [str(FGET), *args],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


# ---------------------------------------------------------------------------
# Custom test runner for readable sectioned CLI output
# ---------------------------------------------------------------------------

class SectionResult(unittest.TestResult):
    """Prints sectioned PASS/FAIL output for each test."""

    _PASS = "  PASS"
    _FAIL = "  FAIL"

    def __init__(self, stream=None, descriptions=True, verbosity=1):
        super().__init__(stream, descriptions, verbosity)
        self._current_header: str = ""

    def startTest(self, test: unittest.TestCase):
        super().startTest(test)
        # Extract the test number and a short label from the method name
        # e.g. "test_07_concurrent_clients" → "7" and "concurrent clients"
        name = test._testMethodName  # e.g. test_07_concurrent_clients
        parts = name.split("_", 2)   # ['test', '07', 'concurrent_clients']
        num = parts[1].lstrip("0") if len(parts) > 1 else "?"
        label = parts[2].replace("_", " ") if len(parts) > 2 else name
        doc = (test._testMethodDoc or "").strip().splitlines()[0] if test._testMethodDoc else label

        self._current_header = f"Test {num}: {doc}"
        print(f"\n=== {self._current_header} ===", flush=True)

    def addSuccess(self, test: unittest.TestCase):
        super().addSuccess(test)
        print(f"{self._PASS}: {self._current_header}", flush=True)

    def addFailure(self, test: unittest.TestCase, err):
        super().addFailure(test, err)
        msg = str(err[1]).splitlines()[0]
        print(f"{self._FAIL}: {self._current_header} — {msg}", flush=True)

    def addError(self, test: unittest.TestCase, err):
        super().addError(test, err)
        msg = str(err[1]).splitlines()[0]
        print(f"{self._FAIL}: {self._current_header} — ERROR: {msg}", flush=True)

    def printErrors(self):
        # Full tracebacks are printed after the summary, not inline
        if self.failures or self.errors:
            print("\n--- Failures & Errors ---")
        for _, tb in self.failures + self.errors:
            print(tb)


class SectionRunner(unittest.TextTestRunner):
    """TextTestRunner wired to SectionResult."""

    resultclass = SectionResult

    def _makeResult(self):
        return SectionResult(self.stream, self.descriptions, self.verbosity)

    def run(self, test: Union[unittest.TestSuite, unittest.TestCase]):
        result = self._makeResult()
        test(result)

        passed = result.testsRun - len(result.failures) - len(result.errors)
        failed = len(result.failures) + len(result.errors)

        result.printErrors()
        print(f"\n{'=' * 32}")
        print(f"Results: {passed} passed, {failed} failed")
        print(f"{'=' * 32}")
        return result


# ---------------------------------------------------------------------------
# Test cases
# ---------------------------------------------------------------------------

class TestFileTransfer(unittest.TestCase):
    """End-to-end integration tests for fservd/fget."""

    serve_dir: str
    out_dir: str
    port: int
    server: FservdProcess

    @classmethod
    def setUpClass(cls):
        for binary in (FSERVD, FGET):
            if not binary.exists():
                raise FileNotFoundError(
                    f"{binary.name} not found — run 'make' first"
                )

        cls.serve_dir = tempfile.mkdtemp(prefix="fservd_test_serve_")
        cls.out_dir = tempfile.mkdtemp(prefix="fservd_test_out_")
        cls.port = random_port()

        # Create test fixtures
        (Path(cls.serve_dir) / "small.txt").write_text("Hello, Virscient!\n")

        large_path = Path(cls.serve_dir) / "large.bin"
        large_path.write_bytes(os.urandom(2 * 1024 * 1024))  # 2 MB

        (Path(cls.serve_dir) / "empty.dat").write_bytes(b"")
        (Path(cls.serve_dir) / "onebyte.dat").write_bytes(b"A")

        print(f"\nSetting up test files...")
        print(f"Starting fservd on port {cls.port}...")
        cls.server = FservdProcess(cls.serve_dir, cls.port)
        cls.server.__enter__()

    @classmethod
    def tearDownClass(cls):
        cls.server.__exit__(None, None, None)
        shutil.rmtree(cls.serve_dir, ignore_errors=True)
        shutil.rmtree(cls.out_dir, ignore_errors=True)

    # -- Helpers --

    def fget(self, *extra_args: str) -> subprocess.CompletedProcess:
        return run_fget("-h", "localhost", "-p", str(self.port), *extra_args)

    def serve_path(self, name: str) -> Path:
        return Path(self.serve_dir) / name

    def out_path(self, name: str) -> Path:
        return Path(self.out_dir) / name

    def download_and_compare(self, remote: str, local_name: str) -> None:
        """Download `remote` and assert it matches the served copy."""
        out = self.out_path(local_name)
        result = self.fget("-f", remote, "-o", str(out))
        self.assertEqual(result.returncode, 0, f"fget failed for {remote}")
        self.assertTrue(
            filecmp.cmp(str(self.serve_path(remote)), str(out), shallow=False),
            f"Downloaded {local_name} differs from server copy",
        )

    # -- Tests --

    def test_01_small_file(self):
        """Small file transfer"""
        self.download_and_compare("small.txt", "small.txt")

    def test_02_large_file(self):
        """Large file transfer (2MB)"""
        self.download_and_compare("large.bin", "large.bin")

    def test_03_empty_file(self):
        """Empty file transfer"""
        self.download_and_compare("empty.dat", "empty.dat")

    def test_04_single_byte_file(self):
        """Single byte file transfer"""
        self.download_and_compare("onebyte.dat", "onebyte.dat")

    def test_05_nonexistent_file(self):
        """Nonexistent file"""
        result = self.fget("-f", "nope.bin", "-o", str(self.out_path("nope.bin")))
        self.assertNotEqual(result.returncode, 0)

    def test_06_path_traversal(self):
        """Path traversal"""
        result = self.fget("-f", "../../etc/passwd", "-o", str(self.out_path("traversal")))
        self.assertNotEqual(result.returncode, 0)

    def test_07_concurrent_clients(self):
        """Multiple concurrent clients (10 parallel downloads)"""
        procs: List[Tuple[int, subprocess.Popen]] = []
        for i in range(1, 11):
            out = str(self.out_path(f"concurrent_{i}.bin"))
            p = subprocess.Popen(
                [str(FGET), "-h", "localhost", "-p", str(self.port),
                 "-f", "large.bin", "-o", out],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            procs.append((i, p))

        for i, p in procs:
            p.wait(timeout=30)
            self.assertEqual(p.returncode, 0, f"Concurrent client {i} failed")

        served = str(self.serve_path("large.bin"))
        for i in range(1, 11):
            downloaded = str(self.out_path(f"concurrent_{i}.bin"))
            self.assertTrue(
                filecmp.cmp(served, downloaded, shallow=False),
                f"Concurrent download {i} differs from server copy",
            )

    def test_08_delta_transfer(self):
        """Delta transfer"""
        served_large = self.serve_path("large.bin")
        delta_out = self.out_path("delta_base.bin")

        # Copy original as the client's "old version"
        shutil.copy2(str(served_large), str(delta_out))
        original = served_large.read_bytes()

        # Patch a few bytes on the server copy to simulate a firmware revision
        patched = bytearray(original)
        patched[100_000:100_003] = b"\xff\xff\xff"
        patched[1_000_000:1_000_002] = b"\xaa\xbb"
        served_large.write_bytes(bytes(patched))

        try:
            result = self.fget("-f", "large.bin", "-o", str(delta_out), "-d")
            self.assertEqual(result.returncode, 0, "Delta fget failed")
            self.assertEqual(
                delta_out.read_bytes(), bytes(patched),
                "Delta-reconstructed file does not match patched server file",
            )
        finally:
            # Restore original so later tests are unaffected
            served_large.write_bytes(original)

    def test_09_delta_without_local_file(self):
        """Delta mode without local file"""
        result = self.fget(
            "-f", "large.bin",
            "-o", str(self.out_path("no_such_file.bin")),
            "-d",
        )
        self.assertNotEqual(result.returncode, 0)

    def test_10_atomic_write_no_part_file(self):
        """Atomic write (no .part file left on error)"""
        out = self.out_path("atomic_test.bin")
        self.fget("-f", "nope.bin", "-o", str(out))
        part_file = Path(f"{out}.part")
        self.assertFalse(
            part_file.exists(),
            f"Stale .part file left behind: {part_file}",
        )


    def test_11_malformed_delta_block_size(self):
        """Malformed delta block_size (server rejects, no crash)"""
        import socket as sock
        import struct

        s = sock.socket(sock.AF_INET, sock.SOCK_STREAM)
        s.settimeout(5)
        s.connect(("localhost", self.port))

        # Build a delta request with block_size=65536 (should be rejected)
        name = b"large.bin"
        payload = struct.pack("!H", len(name)) + name + struct.pack("!II", 65536, 0)
        wire_len = 1 + len(payload)
        s.sendall(struct.pack("!I", wire_len) + bytes([0x10]) + payload)

        data = s.recv(4096)
        s.close()

        # Expect MSG_ERROR (type 0x05)
        self.assertGreaterEqual(len(data), 5, "no response from server")
        resp_type = data[4]
        self.assertEqual(resp_type, 0x05, f"expected MSG_ERROR (0x05), got 0x{resp_type:02x}")

        # Verify server is still alive
        result = self.fget("-f", "small.txt", "-o", str(self.out_path("post_malformed.txt")))
        self.assertEqual(result.returncode, 0, "server crashed after malformed delta")

    def test_12_server_busy_retry(self):
        """Server busy retry (client retries on connection limit)"""
        import select
        import socket as sock
        import struct
        import threading

        proxy_port = random_port()
        reject_remaining = [2]  # Reject first 2 connections with "server busy"

        def send_busy_error(conn):
            """Send a framed MSG_ERROR with 'server busy' text."""
            text = b"server busy, try again later"
            payload = struct.pack("!H", len(text)) + text
            frame = struct.pack("!I", 1 + len(payload)) + bytes([0x05]) + payload
            try:
                conn.sendall(frame)
            except Exception:
                pass

        def proxy_to_server(client_conn):
            """Bidirectional TCP proxy to the real fservd."""
            server_conn = sock.socket(sock.AF_INET, sock.SOCK_STREAM)
            try:
                server_conn.connect(("localhost", self.port))
                pairs = {client_conn: server_conn, server_conn: client_conn}
                sockets = list(pairs.keys())
                while sockets:
                    readable, _, _ = select.select(sockets, [], [], 10)
                    if not readable:
                        break
                    for s in readable:
                        data = s.recv(65536)
                        if not data:
                            sockets = []
                            break
                        pairs[s].sendall(data)
            except Exception:
                pass
            finally:
                server_conn.close()

        def accept_loop(listen_sock):
            while True:
                try:
                    conn, _ = listen_sock.accept()
                except (sock.timeout, OSError):
                    break
                if reject_remaining[0] > 0:
                    reject_remaining[0] -= 1
                    send_busy_error(conn)
                    conn.close()
                else:
                    proxy_to_server(conn)
                    conn.close()
                    break  # Done after one successful transfer

        listen_sock = sock.socket(sock.AF_INET, sock.SOCK_STREAM)
        listen_sock.setsockopt(sock.SOL_SOCKET, sock.SO_REUSEADDR, 1)
        listen_sock.bind(("localhost", proxy_port))
        listen_sock.listen(5)
        listen_sock.settimeout(30)

        proxy_thread = threading.Thread(target=accept_loop,
                                        args=(listen_sock,), daemon=True)
        proxy_thread.start()

        # fget connects to the proxy; first 2 attempts get "server busy",
        # 3rd attempt is forwarded to fservd and succeeds.
        out = self.out_path("busy_retry.txt")
        result = subprocess.run(
            [str(FGET), "-h", "localhost", "-p", str(proxy_port),
             "-f", "small.txt", "-o", str(out)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=30,
        )

        proxy_thread.join(timeout=5)
        listen_sock.close()

        self.assertEqual(result.returncode, 0,
                         "fget should succeed after retrying on server busy")
        self.assertTrue(
            filecmp.cmp(str(self.serve_path("small.txt")), str(out),
                        shallow=False),
            "Downloaded file differs from server copy after retry",
        )

    def test_13_idle_client_timeout(self):
        """Idle client timeout (~5s wait)"""
        import select
        import socket as sock

        s = sock.socket(sock.AF_INET, sock.SOCK_STREAM)
        s.connect(("localhost", self.port))

        # Send nothing — server should close after CLIENT_TIMEOUT_SEC (5s)
        ready = select.select([s], [], [], 10)
        self.assertTrue(ready[0], "server did not close idle connection within 10s")

        data = s.recv(1)
        s.close()
        self.assertEqual(data, b"", "expected server to close connection, got data instead")

        # Verify server is still alive
        result = self.fget("-f", "small.txt", "-o", str(self.out_path("post_timeout.txt")))
        self.assertEqual(result.returncode, 0, "server crashed after idle timeout")

    def test_14_malformed_file_request_trailing_payload(self):
        """Malformed file request with trailing payload"""
        import socket as sock
        import struct

        s = sock.socket(sock.AF_INET, sock.SOCK_STREAM)
        s.settimeout(5)
        s.connect(("localhost", self.port))

        name = b"small.txt"
        payload = struct.pack("!H", len(name)) + name + b"extra"
        frame = struct.pack("!I", 1 + len(payload)) + bytes([0x01]) + payload
        s.sendall(frame)

        data = s.recv(4096)
        s.close()

        self.assertGreaterEqual(len(data), 5, "no response from server")
        self.assertEqual(data[4], 0x05, f"expected MSG_ERROR, got 0x{data[4]:02x}")

        result = self.fget("-f", "small.txt", "-o", str(self.out_path("post_trailing.txt")))
        self.assertEqual(result.returncode, 0, "server crashed after malformed file request")

    def test_15_rejects_full_file_over_32bit_offset_limit(self):
        """Full transfer rejects files beyond 32-bit offsets"""
        sparse = self.serve_path("too_large.bin")
        out = self.out_path("too_large.bin")
        with open(sparse, "wb") as fp:
            fp.truncate((1 << 32) + 1)

        try:
            result = self.fget("-f", "too_large.bin", "-o", str(out))
            self.assertNotEqual(result.returncode, 0)
            self.assertFalse(out.exists(), "oversize transfer should not create output")
            self.assertFalse(Path(f"{out}.part").exists(), "stale .part left behind")
        finally:
            sparse.unlink(missing_ok=True)

    def test_16_client_rejects_bad_file_data_offset(self):
        """Client rejects out-of-order FILE_DATA offset"""
        import binascii
        import socket as sock
        import struct
        import threading

        proxy_port = random_port()
        listen_sock = sock.socket(sock.AF_INET, sock.SOCK_STREAM)
        listen_sock.setsockopt(sock.SOL_SOCKET, sock.SO_REUSEADDR, 1)
        listen_sock.bind(("localhost", proxy_port))
        listen_sock.listen(1)
        listen_sock.settimeout(10)

        def send_frame(conn, msg_type, payload):
            frame = struct.pack("!I", 1 + len(payload)) + bytes([msg_type]) + payload
            conn.sendall(frame)

        def fake_server():
            try:
                conn, _ = listen_sock.accept()
            except OSError:
                return
            with conn:
                try:
                    conn.recv(4096)
                    body = b"A"
                    crc = binascii.crc32(body) & 0xFFFFFFFF
                    send_frame(conn, 0x02, struct.pack("!QI", len(body), crc))
                    send_frame(conn, 0x03, struct.pack("!IH", 1, len(body)) + body)
                    send_frame(conn, 0x04, struct.pack("!I", crc))
                except OSError:
                    pass

        thread = threading.Thread(target=fake_server, daemon=True)
        thread.start()

        out = self.out_path("bad_offset.bin")
        result = subprocess.run(
            [str(FGET), "-h", "localhost", "-p", str(proxy_port),
             "-f", "small.txt", "-o", str(out)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=10,
        )

        thread.join(timeout=5)
        listen_sock.close()

        self.assertNotEqual(result.returncode, 0, "fget accepted a bad offset")
        self.assertFalse(out.exists(), "bad offset should not create output")
        self.assertFalse(Path(f"{out}.part").exists(), "stale .part left behind")

    def test_17_rejects_partial_port_parse(self):
        """CLI rejects partially parsed port values"""
        client_result = run_fget(
            "-h", "localhost",
            "-p", "123abc",
            "-f", "small.txt",
            "-o", str(self.out_path("bad_port.txt")),
        )
        self.assertNotEqual(client_result.returncode, 0)

        server_result = subprocess.run(
            [str(FSERVD), "-d", self.serve_dir, "-p", "123abc"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=5,
        )
        self.assertNotEqual(server_result.returncode, 0)


if __name__ == "__main__":
    suite = unittest.TestLoader().loadTestsFromTestCase(TestFileTransfer)
    result = SectionRunner(verbosity=0).run(suite)
    sys.exit(0 if result.wasSuccessful() else 1)
