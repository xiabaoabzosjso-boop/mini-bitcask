#!/usr/bin/env python3
"""Integration and concurrency tests for bitcask_server (TCP / RESP2)."""

import argparse
from pathlib import Path
import queue
import socket
import subprocess
import sys
import tempfile
import threading
import time
from typing import List, Optional, Tuple, Union


def assert_true(cond: bool, msg: str) -> None:
    if not cond:
        raise AssertionError(msg)


def encode_resp_command(*parts: Union[str, bytes]) -> bytes:
    chunks = [f"*{len(parts)}\r\n".encode("ascii")]
    for part in parts:
        raw = part.encode("utf-8") if isinstance(part, str) else part
        chunks.append(f"${len(raw)}\r\n".encode("ascii"))
        chunks.append(raw)
        chunks.append(b"\r\n")
    return b"".join(chunks)


class RespClient:
    """Minimal streaming RESP2 client over TCP using Python stdlib only."""

    def __init__(self, host: str, port: int, timeout: float = 10.0) -> None:
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.buf = bytearray()

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass

    def __enter__(self) -> "RespClient":
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()

    def _fill_until(self, min_len: int) -> None:
        while len(self.buf) < min_len:
            data = self.sock.recv(65536)
            if not data:
                raise ConnectionError("Unexpected EOF from server")
            self.buf.extend(data)

    def _read_line(self) -> bytes:
        pos = 0
        while True:
            idx = self.buf.find(b"\r\n", pos)
            if idx != -1:
                line = bytes(self.buf[:idx])
                del self.buf[: idx + 2]
                return line
            pos = max(0, len(self.buf) - 1)
            data = self.sock.recv(65536)
            if not data:
                raise ConnectionError("Unexpected EOF while reading RESP line")
            self.buf.extend(data)

    def read_response(self) -> Tuple[str, Optional[Union[str, int, bytes]]]:
        line = self._read_line()
        assert_true(len(line) >= 1, "Empty RESP response line")
        prefix = chr(line[0])
        payload = line[1:]

        if prefix in ("+", "-"):
            return (prefix, payload.decode("utf-8", errors="replace"))
        if prefix == ":":
            return (":", int(payload.decode("ascii")))
        if prefix == "$":
            length = int(payload.decode("ascii"))
            if length == -1:
                return ("$", None)
            assert_true(length >= 0, f"Invalid bulk length: {length}")
            self._fill_until(length + 2)
            body = bytes(self.buf[:length])
            crlf = bytes(self.buf[length : length + 2])
            assert_true(crlf == b"\r\n", f"Missing CRLF after bulk payload: {crlf!r}")
            del self.buf[: length + 2]
            return ("$", body)
        raise AssertionError(f"Unsupported RESP response prefix: {prefix!r} in {line!r}")

    def execute(self, *parts: Union[str, bytes]) -> Tuple[str, Optional[Union[str, int, bytes]]]:
        self.sock.sendall(encode_resp_command(*parts))
        return self.read_response()


def start_server(
    server_path: Path, db_dir: Path, extra_args: Optional[List[str]] = None
) -> Tuple[subprocess.Popen, str, int]:
    cmd = [str(server_path), str(db_dir), "--host", "127.0.0.1", "--port", "0"]
    if extra_args:
        cmd.extend(extra_args)

    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        bufsize=1,
    )

    line_queue: "queue.Queue[Optional[str]]" = queue.Queue()

    def reader() -> None:
        assert proc.stdout is not None
        line_queue.put(proc.stdout.readline())

    t = threading.Thread(target=reader, daemon=True)
    t.start()

    try:
        banner = line_queue.get(timeout=10.0)
    except queue.Empty as exc:
        proc.kill()
        stderr_out = proc.stderr.read() if proc.stderr else ""
        raise AssertionError(f"Timed out waiting for server LISTENING banner. stderr={stderr_out!r}") from exc

    if not banner or not banner.startswith("LISTENING "):
        proc.kill()
        stderr_out = proc.stderr.read() if proc.stderr else ""
        raise AssertionError(f"Unexpected startup line: {banner!r}, stderr={stderr_out!r}")

    endpoint = banner.strip().split(" ", 1)[1]
    host, port_str = endpoint.rsplit(":", 1)
    return proc, host, int(port_str)


def stop_server_process(proc: Optional[subprocess.Popen]) -> None:
    if proc is None:
        return
    try:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5.0)
    finally:
        if proc.stdout is not None:
            proc.stdout.close()
        if proc.stderr is not None:
            proc.stderr.close()


def test_basic_and_binary_commands(host: str, port: int) -> None:
    with RespClient(host, port) as client:
        assert_true(client.execute("PING") == ("+", "PONG"), "PING failed")
        assert_true(client.execute("ping", "hello") == ("$", b"hello"), "PING msg failed")
        assert_true(client.execute("SET", "alpha", "one") == ("+", "OK"), "SET alpha failed")
        assert_true(client.execute("get", "alpha") == ("$", b"one"), "GET alpha failed")
        assert_true(client.execute("GET", "missing") == ("$", None), "GET missing should be null")

        assert_true(client.execute("SET", "alpha", "one_v2") == ("+", "OK"), "overwrite alpha failed")
        assert_true(client.execute("GET", "alpha") == ("$", b"one_v2"), "GET alpha v2 failed")

        assert_true(client.execute("DEL", "alpha") == (":", 1), "DEL existing should return 1")
        assert_true(client.execute("DEL", "alpha") == (":", 0), "DEL missing should return 0")
        assert_true(client.execute("GET", "alpha") == ("$", None), "GET deleted should be null")

        assert_true(
            client.execute("MSET", "m1", "v1", "m2", "v2", "m3", "v3") == ("+", "OK"),
            "MSET failed",
        )
        assert_true(client.execute("GET", "m1") == ("$", b"v1"), "GET m1 failed")
        assert_true(client.execute("GET", "m2") == ("$", b"v2"), "GET m2 failed")
        assert_true(client.execute("GET", "m3") == ("$", b"v3"), "GET m3 failed")

        odd_res = client.execute("MSET", "bad1", "val1", "orphan")
        assert_true(odd_res[0] == "-", f"MSET odd args should error, got {odd_res!r}")
        assert_true(client.execute("GET", "bad1") == ("$", None), "odd MSET must not write")

        empty_key_mset = client.execute("MSET", "atomic_pre", "should_not_exist", "", "bad")
        assert_true(empty_key_mset[0] == "-", f"MSET empty key should error, got {empty_key_mset!r}")
        assert_true(
            client.execute("GET", "atomic_pre") == ("$", None),
            "MSET with empty key must atomically reject earlier keys",
        )

        bin_key = b"bin\x00key\r\n1"
        bin_val = bytes(range(256)) + b"\r\n\x00\r\nend"
        assert_true(client.execute("SET", bin_key, bin_val) == ("+", "OK"), "binary SET failed")
        assert_true(client.execute("GET", bin_key) == ("$", bin_val), "binary GET mismatch")

        assert_true(client.execute("COMPACT") == ("+", "OK"), "COMPACT failed")
        assert_true(client.execute("GET", bin_key) == ("$", bin_val), "binary GET post-compact mismatch")
        assert_true(client.execute("GET", "m2") == ("$", b"v2"), "GET m2 post-compact failed")

        assert_true(client.execute("QUIT") == ("+", "OK"), "QUIT should return OK")
        eof_bytes = client.sock.recv(1024)
        assert_true(eof_bytes == b"", f"Expected EOF after QUIT, got {eof_bytes!r}")


def test_half_and_sticky_packets(host: str, port: int) -> None:
    with RespClient(host, port) as client:
        # 1. Half-packet test: trickle one SET command in tiny 1-3 byte fragments.
        half_val = b"split\x00value\r\nacross\r\nchunks"
        wire_set = encode_resp_command("SET", "half_key", half_val)
        pos = 0
        step = 1
        while pos < len(wire_set):
            end = min(len(wire_set), pos + step)
            client.sock.sendall(wire_set[pos:end])
            pos = end
            step = 1 if step == 3 else step + 1
            time.sleep(0.002)
        assert_true(client.read_response() == ("+", "OK"), "half-packet SET response failed")
        assert_true(client.execute("GET", "half_key") == ("$", half_val), "half-packet GET mismatch")

        # 2. Sticky-packet / pipeline test: send two commands in a single sendall().
        wire_pipe = encode_resp_command("SET", "sticky_k", "sticky_v") + encode_resp_command(
            "GET", "sticky_k"
        )
        client.sock.sendall(wire_pipe)
        resp1 = client.read_response()
        resp2 = client.read_response()
        assert_true(resp1 == ("+", "OK"), f"sticky resp1 unexpected: {resp1!r}")
        assert_true(resp2 == ("$", b"sticky_v"), f"sticky resp2 unexpected: {resp2!r}")

        # 3. Combined sticky + half-packet boundary: 1.5 commands followed by 0.5 command.
        cmd_a = encode_resp_command("SET", "pipe_a", "val_a")
        cmd_b = encode_resp_command("GET", "pipe_a")
        split_at = len(cmd_a) + len(cmd_b) // 2
        combined = cmd_a + cmd_b
        client.sock.sendall(combined[:split_at])
        time.sleep(0.01)
        client.sock.sendall(combined[split_at:])
        assert_true(client.read_response() == ("+", "OK"), "combined sticky+half resp1 failed")
        assert_true(client.read_response() == ("$", b"val_a"), "combined sticky+half resp2 failed")


def test_concurrent_clients(host: str, port: int) -> None:
    num_threads = 4
    rounds = 40
    errors: List[str] = []
    errors_lock = threading.Lock()

    def worker(tid: int) -> None:
        try:
            with RespClient(host, port, timeout=15.0) as client:
                for i in range(rounds):
                    key = f"t{tid}:k{i}"
                    val = f"thread_{tid}_round_{i}".encode("utf-8")
                    assert_true(client.execute("PING") == ("+", "PONG"), "worker PING failed")
                    assert_true(client.execute("SET", key, val) == ("+", "OK"), "worker SET failed")
                    assert_true(client.execute("GET", key) == ("$", val), "worker GET failed")

                    if i % 3 == 0:
                        assert_true(client.execute("DEL", key) == (":", 1), "worker DEL failed")
                        assert_true(
                            client.execute("GET", key) == ("$", None),
                            "worker GET after DEL failed",
                        )
                    # Contend on a shared key as well.
                    shared_res = client.execute("SET", "shared_hot_key", f"{tid}:{i}")
                    assert_true(shared_res == ("+", "OK"), "shared SET failed")
                    got_shared = client.execute("GET", "shared_hot_key")
                    assert_true(got_shared[0] == "$" and got_shared[1] is not None, "shared GET failed")
        except Exception as exc:  # noqa: BLE001
            with errors_lock:
                errors.append(f"worker {tid}: {exc!r}")

    threads = [threading.Thread(target=worker, args=(tid,)) for tid in range(num_threads)]
    for t in threads:
        t.start()
    for t in threads:
        t.join(timeout=30.0)
        assert_true(not t.is_alive(), "concurrent client thread timed out")

    assert_true(not errors, f"Concurrent client errors: {errors}")

    with RespClient(host, port) as verifier:
        for tid in range(num_threads):
            for i in range(rounds):
                key = f"t{tid}:k{i}"
                expected = None if (i % 3 == 0) else f"thread_{tid}_round_{i}".encode("utf-8")
                assert_true(
                    verifier.execute("GET", key) == ("$", expected),
                    f"final consistency mismatch for {key}",
                )


def shutdown_and_verify_exit(host: str, port: int, proc: subprocess.Popen) -> None:
    with RespClient(host, port) as client:
        assert_true(client.execute("SHUTDOWN") == ("+", "OK"), "SHUTDOWN should reply +OK")
    rc = proc.wait(timeout=10.0)
    stderr_out = proc.stderr.read() if proc.stderr else ""
    if proc.stdout is not None:
        proc.stdout.close()
    if proc.stderr is not None:
        proc.stderr.close()
    assert_true(rc == 0, f"Server exited with non-zero code {rc}, stderr={stderr_out!r}")


def main() -> int:
    parser = argparse.ArgumentParser(description="TCP/RESP2 integration tests for bitcask_server.")
    parser.add_argument("--server", required=True, help="Path to bitcask_server executable")
    args = parser.parse_args()

    server_path = Path(args.server)
    if not server_path.is_file():
        print(f"[FAIL] Server executable not found: {server_path}", file=sys.stderr)
        return 1

    with tempfile.TemporaryDirectory(prefix="bitcask_server_test_") as tmp:
        db_dir = Path(tmp) / "db"
        proc1: Optional[subprocess.Popen] = None
        proc2: Optional[subprocess.Popen] = None
        try:
            # Phase 1: Start server on ephemeral port, run functional, half/sticky, and concurrency tests.
            proc1, host1, port1 = start_server(server_path, db_dir)
            test_basic_and_binary_commands(host1, port1)
            test_half_and_sticky_packets(host1, port1)
            test_concurrent_clients(host1, port1)
            shutdown_and_verify_exit(host1, port1, proc1)
            proc1 = None

            # Phase 2: Restart server on same db_dir with --max-file-size & --sync and verify persistence.
            proc2, host2, port2 = start_server(
                server_path, db_dir, extra_args=["--max-file-size", "4096", "--sync"]
            )
            with RespClient(host2, port2) as client:
                assert_true(client.execute("GET", "m1") == ("$", b"v1"), "persisted m1 mismatch")
                assert_true(client.execute("GET", "m2") == ("$", b"v2"), "persisted m2 mismatch")
                assert_true(client.execute("GET", "m3") == ("$", b"v3"), "persisted m3 mismatch")
                assert_true(client.execute("GET", "alpha") == ("$", None), "deleted alpha resurrected")
                assert_true(
                    client.execute("GET", b"bin\x00key\r\n1")
                    == ("$", bytes(range(256)) + b"\r\n\x00\r\nend"),
                    "persisted binary key/value mismatch",
                )
                assert_true(
                    client.execute("GET", "half_key") == ("$", b"split\x00value\r\nacross\r\nchunks"),
                    "persisted half_key mismatch",
                )
                assert_true(
                    client.execute("GET", "sticky_k") == ("$", b"sticky_v"),
                    "persisted sticky_k mismatch",
                )
                assert_true(
                    client.execute("GET", "t3:k38") == ("$", b"thread_3_round_38"),
                    "persisted concurrent key mismatch",
                )
                assert_true(
                    client.execute("GET", "t3:k0") == ("$", None),
                    "deleted concurrent key resurrected",
                )
                assert_true(client.execute("SET", "sync_k", "sync_v") == ("+", "OK"), "sync SET failed")
                assert_true(client.execute("GET", "sync_k") == ("$", b"sync_v"), "sync GET failed")
            shutdown_and_verify_exit(host2, port2, proc2)
            proc2 = None
        finally:
            stop_server_process(proc1)
            stop_server_process(proc2)

    print(f"All Python TCP/RESP2 server tests passed (server={server_path}).")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as exc:
        print(f"[FAIL] {exc}", file=sys.stderr)
        sys.exit(1)
