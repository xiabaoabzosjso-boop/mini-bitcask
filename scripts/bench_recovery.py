#!/usr/bin/env python3
"""Cold-start recovery benchmark comparing Hint-accelerated vs full .data scan startup."""

import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time


def assert_true(cond: bool, msg: str) -> None:
    if not cond:
        raise AssertionError(msg)


class BatchSession:
    """Manages a persistent bitcask_cli batch subprocess over stdin/stdout pipes."""

    def __init__(self, cli_path: Path, db_dir: Path) -> None:
        cmd = [str(cli_path), str(db_dir), "batch"]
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
                f"batch process exited unexpectedly (rc={rc}, stderr={stderr_text!r})"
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
        rc = self.proc.wait(timeout=30)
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


def measure_cold_starts(
    cli_path: Path,
    db_dir: Path,
    probe_keys: list[str],
    expected: dict[str, str],
) -> list[float]:
    elapsed_ms: list[float] = []
    for key in probe_keys:
        t0 = time.perf_counter()
        res = subprocess.run(
            [str(cli_path), str(db_dir), "get", key],
            capture_output=True,
            text=True,
            check=False,
        )
        t1 = time.perf_counter()
        assert_true(
            res.returncode == 0,
            f"get {key} failed: rc={res.returncode}, out={res.stdout!r}, err={res.stderr!r}",
        )
        actual = res.stdout.rstrip("\r\n")
        assert_true(
            actual == expected[key],
            f"value mismatch for {key}: expected len={len(expected[key])}, got len={len(actual)}",
        )
        elapsed_ms.append((t1 - t0) * 1000.0)
    return elapsed_ms


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Benchmark cold-start recovery with and without .hint files."
    )
    parser.add_argument("--cli", required=True, help="Path to bitcask_cli executable")
    args = parser.parse_args()

    cli_path = Path(args.cli)
    if not cli_path.is_file():
        print(f"[FAIL] CLI executable not found: {cli_path}", file=sys.stderr)
        return 1

    num_records = 1000
    value_size = 4096
    probe_keys = [f"key_{idx:04d}" for idx in (0, 250, 500, 750, 999)]
    expected: dict[str, str] = {}

    with tempfile.TemporaryDirectory(prefix="bitcask_hint_bench_") as tmp:
        tmp_path = Path(tmp)
        db_dir = tmp_path / "db"
        hint_backup_dir = tmp_path / "hint_backup"
        hint_backup_dir.mkdir(parents=True, exist_ok=True)

        # 1. Populate 1,000 records with 4 KiB values and compact to generate .data + .hint.
        with BatchSession(cli_path, db_dir) as session:
            for i in range(num_records):
                key = f"key_{i:04d}"
                prefix = f"val_{i:04d}_"
                val = prefix + ("x" * (value_size - len(prefix)))
                assert len(val) == value_size
                resp = session.send(f"put {key} {val}")
                assert_true(resp == "OK", f"put failed for {key}: {resp!r}")
                expected[key] = val

            compact_resp = session.send("compact")
            assert_true(compact_resp == "OK", f"compact failed: {compact_resp!r}")

        data_files = sorted(db_dir.glob("*.data"))
        hint_files = sorted(db_dir.glob("*.hint"))
        tmp_files = list(db_dir.glob("*.tmp"))
        assert_true(len(hint_files) >= 1, "expected at least 1 .hint file after compact")
        assert_true(len(tmp_files) == 0, f"unexpected .tmp files remain: {tmp_files}")

        data_bytes = sum(p.stat().st_size for p in data_files)
        hint_bytes = sum(p.stat().st_size for p in hint_files)

        # 2. Measure 5 cold starts WITH .hint files.
        with_hint_ms = measure_cold_starts(cli_path, db_dir, probe_keys, expected)

        # 3. Move .hint files away and measure 5 cold starts WITHOUT .hint (full .data scan).
        for hf in hint_files:
            shutil.move(str(hf), str(hint_backup_dir / hf.name))
        assert_true(len(list(db_dir.glob("*.hint"))) == 0, "failed to remove all .hint files")

        no_hint_ms = measure_cold_starts(cli_path, db_dir, probe_keys, expected)

    with_hint_avg = sum(with_hint_ms) / len(with_hint_ms)
    no_hint_avg = sum(no_hint_ms) / len(no_hint_ms)
    speedup = no_hint_avg / with_hint_avg if with_hint_avg > 0 else 0.0

    print("=== Mini-Bitcask Round 4 Recovery Benchmark ===")
    print(f"CLI executable          : {cli_path}")
    print(f"Dataset                 : {num_records} keys x {value_size} B value")
    print(f"Compacted .data size    : {len(data_files)} file(s) | {data_bytes:,} bytes")
    print(f"Generated .hint size    : {len(hint_files)} file(s) | {hint_bytes:,} bytes")
    print(
        "With .hint (5 runs)     : "
        + ", ".join(f"{t:.2f} ms" for t in with_hint_ms)
        + f" | avg = {with_hint_avg:.2f} ms"
    )
    print(
        "Without .hint (5 runs)  : "
        + ", ".join(f"{t:.2f} ms" for t in no_hint_ms)
        + f" | avg = {no_hint_avg:.2f} ms"
    )
    print(f"Startup speedup         : {speedup:.2f}x")
    print("All recovery benchmark checks passed.")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as exc:
        print(f"[FAIL] {exc}", file=sys.stderr)
        sys.exit(1)
