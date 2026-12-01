#!/usr/bin/env python3
"""End-to-end throughput benchmark and compaction reclamation test for bitcask_cli."""

import argparse
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import time


def assert_true(cond: bool, msg: str) -> None:
    if not cond:
        raise AssertionError(msg)


class BatchSession:
    """Manages a persistent bitcask_cli batch subprocess over stdin/stdout pipes."""

    def __init__(
        self, cli_path: Path, db_dir: Path, max_file_size: int, sync: bool = False
    ) -> None:
        cmd = [
            str(cli_path),
            str(db_dir),
            "batch",
            "--max-file-size",
            str(max_file_size),
        ]
        if sync:
            cmd.append("--sync")
        self.proc = subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
        )
        self._closed = False

    def send(self, line: str) -> str:
        assert self.proc.stdin is not None and self.proc.stdout is not None
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        resp = self.proc.stdout.readline()
        if resp == "":
            stderr_text = ""
            if self.proc.stderr is not None:
                stderr_text = self.proc.stderr.read()
            rc = self.proc.poll()
            raise AssertionError(
                f"batch process exited unexpectedly on {line!r} (rc={rc}, stderr={stderr_text!r})"
            )
        return resp.rstrip("\r\n")

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        try:
            if self.proc.stdin is not None and not self.proc.stdin.closed:
                self.proc.stdin.write("quit\n")
                self.proc.stdin.flush()
                self.proc.stdin.close()
        except BrokenPipeError:
            pass
        stdout_rest = self.proc.stdout.read() if self.proc.stdout is not None else ""
        stderr_rest = self.proc.stderr.read() if self.proc.stderr is not None else ""
        rc = self.proc.wait(timeout=15)
        assert_true(
            rc == 0,
            f"batch process exited with rc={rc}, stdout={stdout_rest!r}, stderr={stderr_rest!r}",
        )

    def __enter__(self) -> "BatchSession":
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        if exc_type is not None:
            if not self._closed:
                self._closed = True
                self.proc.kill()
                self.proc.wait()
            return
        self.close()


def collect_data_stats(db_dir: Path) -> tuple[list[Path], int]:
    files = sorted(db_dir.glob("*.data"))
    total_bytes = sum(p.stat().st_size for p in files)
    return files, total_bytes


def run_sync_write_bench(
    cli_path: Path, db_dir: Path, max_file_size: int, num_writes: int, sync: bool
) -> tuple[float, float]:
    expected_vals: list[tuple[str, str]] = []
    with BatchSession(cli_path, db_dir, max_file_size, sync=sync) as session:
        t0 = time.perf_counter()
        for i in range(num_writes):
            key = f"sync_cmp_{i:04d}"
            val = f"sync_val_{i:04d}_" + ("z" * 48)
            resp = session.send(f"put {key} {val}")
            assert_true(resp == "OK", f"sync bench put failed for {key} (sync={sync}): {resp!r}")
            expected_vals.append((key, val))
        elapsed = time.perf_counter() - t0

    with BatchSession(cli_path, db_dir, max_file_size, sync=False) as verify_session:
        for key, val in expected_vals:
            resp = verify_session.send(f"get {key}")
            assert_true(
                resp == val,
                f"sync bench verify mismatch for {key} (sync={sync}): expected {val!r}, got {resp!r}",
            )

    ops_per_sec = num_writes / elapsed if elapsed > 0 else 0.0
    return elapsed, ops_per_sec


def run_sync_group_commit_bench(
    cli_path: Path, db_dir: Path, max_file_size: int, num_writes: int, batch_size: int
) -> tuple[float, float]:
    assert_true(
        batch_size > 0 and num_writes % batch_size == 0,
        f"num_writes ({num_writes}) must be divisible by batch_size ({batch_size})",
    )
    expected_vals: list[tuple[str, str]] = []
    with BatchSession(cli_path, db_dir, max_file_size, sync=True) as session:
        t0 = time.perf_counter()
        for start in range(0, num_writes, batch_size):
            resp = session.send("begin")
            assert_true(resp == "OK", f"group bench begin failed: {resp!r}")
            for i in range(start, start + batch_size):
                key = f"grp_cmp_{i:04d}"
                val = f"grp_val_{i:04d}_" + ("g" * 48)
                resp = session.send(f"put {key} {val}")
                assert_true(resp == "OK", f"group bench put failed for {key}: {resp!r}")
                expected_vals.append((key, val))
            resp = session.send("commit")
            assert_true(resp == "OK", f"group bench commit failed: {resp!r}")
        elapsed = time.perf_counter() - t0

    with BatchSession(cli_path, db_dir, max_file_size, sync=False) as verify_session:
        for key, val in expected_vals:
            resp = verify_session.send(f"get {key}")
            assert_true(
                resp == val,
                f"group bench verify mismatch for {key}: expected {val!r}, got {resp!r}",
            )

    ops_per_sec = num_writes / elapsed if elapsed > 0 else 0.0
    return elapsed, ops_per_sec


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Benchmark bitcask_cli batch mode and verify compaction space reclamation."
    )
    parser.add_argument("--cli", required=True, help="Path to bitcask_cli executable")
    args = parser.parse_args()

    cli_path = Path(args.cli)
    if not cli_path.is_file():
        print(f"[FAIL] CLI executable not found: {cli_path}", file=sys.stderr)
        return 1

    max_file_size = 4096
    num_keys = 1000
    num_overwrites = 2000
    num_deletes = 300
    rng = random.Random(20261201)

    all_keys = [f"key_{i:04d}" for i in range(num_keys)]
    expected: dict[str, str] = {}

    with tempfile.TemporaryDirectory(prefix="bitcask_bench_") as tmp:
        db_dir = Path(tmp) / "db"

        # Phase 1: Write 1,000 keys, overwrite 2,000 times, delete 300 keys, then compact.
        with BatchSession(cli_path, db_dir, max_file_size) as session:
            t_write_start = time.perf_counter()

            for i, key in enumerate(all_keys):
                val = f"v0_{i:04d}_" + ("a" * 48)
                resp = session.send(f"put {key} {val}")
                assert_true(resp == "OK", f"initial put failed for {key}: {resp!r}")
                expected[key] = val

            for step in range(num_overwrites):
                key = all_keys[rng.randrange(num_keys)]
                val = f"ow_{step:04d}_" + ("b" * 48)
                resp = session.send(f"put {key} {val}")
                assert_true(resp == "OK", f"overwrite put failed for {key}: {resp!r}")
                expected[key] = val

            deleted_keys = rng.sample(all_keys, num_deletes)
            for key in deleted_keys:
                resp = session.send(f"del {key}")
                assert_true(resp == "OK", f"del failed for {key}: {resp!r}")
                del expected[key]

            write_elapsed = time.perf_counter() - t_write_start
            write_ops = num_keys + num_overwrites + num_deletes
            write_ops_per_sec = write_ops / write_elapsed if write_elapsed > 0 else 0.0

            before_files, before_bytes = collect_data_stats(db_dir)
            before_names = {p.name for p in before_files}
            assert_true(
                len(before_files) > 1,
                f"expected rotation to produce >1 files, got {len(before_files)}",
            )

            t_compact_start = time.perf_counter()
            compact_resp = session.send("compact")
            compact_elapsed = time.perf_counter() - t_compact_start
            assert_true(compact_resp == "OK", f"compact failed: {compact_resp!r}")

            tmp_files = list(db_dir.glob("*.data.tmp"))
            assert_true(len(tmp_files) == 0, f"stale .data.tmp files remain: {tmp_files}")

            after_files, after_bytes = collect_data_stats(db_dir)
            after_names = {p.name for p in after_files}
            assert_true(
                before_names.isdisjoint(after_names),
                f"old files were not removed: {before_names & after_names}",
            )
            assert_true(
                0 < after_bytes < before_bytes,
                f"expected 0 < after_bytes < before_bytes, got {after_bytes} vs {before_bytes}",
            )

            reclaimed_bytes = before_bytes - after_bytes
            reclaimed_pct = (reclaimed_bytes / before_bytes) * 100.0
            assert_true(
                reclaimed_pct >= 50.0,
                f"expected >= 50% space reclamation, got {reclaimed_pct:.2f}%",
            )

        # Phase 2: Reopen a fresh batch process and randomly verify all 700 live + 300 deleted keys.
        verify_keys = list(all_keys)
        rng.shuffle(verify_keys)

        with BatchSession(cli_path, db_dir, max_file_size) as session:
            t_read_start = time.perf_counter()
            for key in verify_keys:
                resp = session.send(f"get {key}")
                if key in expected:
                    assert_true(
                        resp == expected[key],
                        f"value mismatch for {key}: expected {expected[key]!r}, got {resp!r}",
                    )
                else:
                    assert_true(
                        resp == "NOT_FOUND",
                        f"deleted key {key} should be NOT_FOUND, got {resp!r}",
                    )
            read_elapsed = time.perf_counter() - t_read_start
            read_ops = len(verify_keys)
            read_ops_per_sec = read_ops / read_elapsed if read_elapsed > 0 else 0.0

        # Phase 3: Small-scale --sync OFF vs --sync ON (single put vs group commit) comparison.
        sync_num_writes = 200
        group_batch_size = 20
        sync_off_dir = Path(tmp) / "sync_off_db"
        sync_on_dir = Path(tmp) / "sync_on_db"
        sync_group_dir = Path(tmp) / "sync_group_db"
        sync_off_elapsed, sync_off_ops = run_sync_write_bench(
            cli_path, sync_off_dir, max_file_size, sync_num_writes, sync=False
        )
        sync_on_elapsed, sync_on_ops = run_sync_write_bench(
            cli_path, sync_on_dir, max_file_size, sync_num_writes, sync=True
        )
        group_elapsed, group_ops = run_sync_group_commit_bench(
            cli_path, sync_group_dir, max_file_size, sync_num_writes, group_batch_size
        )

    sync_off_ms_per_op = (sync_off_elapsed * 1000.0) / sync_num_writes
    sync_on_ms_per_op = (sync_on_elapsed * 1000.0) / sync_num_writes
    group_ms_per_op = (group_elapsed * 1000.0) / sync_num_writes
    sync_slowdown = sync_off_ops / sync_on_ops if sync_on_ops > 0 else 0.0
    group_speedup = group_ops / sync_on_ops if sync_on_ops > 0 else 0.0
    num_batches = sync_num_writes // group_batch_size

    print("=== Mini-Bitcask Benchmark & Compaction Summary ===")
    print(f"CLI executable          : {cli_path}")
    print(f"Max file size           : {max_file_size} bytes")
    print(f"Write workload          : {num_keys} puts + {num_overwrites} overwrites + {num_deletes} dels = {write_ops} ops")
    print(f"Write time / throughput : {write_elapsed:.4f} s | {write_ops_per_sec:,.1f} ops/sec")
    print(f"Before compaction       : {len(before_files)} files | {before_bytes:,} bytes")
    print(f"Compaction time         : {compact_elapsed:.4f} s")
    print(f"After compaction        : {len(after_files)} files | {after_bytes:,} bytes")
    print(f"Space reclaimed         : {reclaimed_bytes:,} bytes ({reclaimed_pct:.2f}%)")
    print(f"Restart read check      : {len(expected)} live + {len(deleted_keys)} deleted = {read_ops} ops")
    print(f"Read time / throughput  : {read_elapsed:.4f} s | {read_ops_per_sec:,.1f} ops/sec")
    print(f"--- Sync-on-Write & Group Commit Comparison ({sync_num_writes} puts) ---")
    print(
        f"--sync OFF (fflush)     : {sync_off_elapsed:.4f} s | "
        f"{sync_off_ops:,.1f} ops/sec ({sync_off_ms_per_op:.3f} ms/op)"
    )
    print(
        f"--sync ON  (single put) : {sync_on_elapsed:.4f} s | "
        f"{sync_on_ops:,.1f} ops/sec ({sync_on_ms_per_op:.3f} ms/op)"
    )
    print(
        f"--sync ON  (group x{group_batch_size})  : {group_elapsed:.4f} s | "
        f"{group_ops:,.1f} ops/sec ({group_ms_per_op:.3f} ms/op, {num_batches} commits)"
    )
    print(f"Sync overhead ratio     : {sync_slowdown:.2f}x slower with --sync ON (single put)")
    print(f"Group commit speedup    : {group_speedup:.2f}x faster vs single-put --sync ON")
    print("All benchmark and compaction assertions passed.")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as exc:
        print(f"[FAIL] {exc}", file=sys.stderr)
        sys.exit(1)
