#!/usr/bin/env python3
"""Black-box crash recovery and persistence tests for bitcask_cli."""

import argparse
from pathlib import Path
import subprocess
import sys
import tempfile


def run_cli(cli_path: Path, db_dir: Path, *args: str) -> subprocess.CompletedProcess:
    cmd = [str(cli_path), str(db_dir), *args]
    return subprocess.run(cmd, capture_output=True, text=True, check=False)


def assert_true(cond: bool, msg: str) -> None:
    if not cond:
        raise AssertionError(msg)


def main() -> int:
    parser = argparse.ArgumentParser(description="Black-box recovery tests for bitcask_cli.")
    parser.add_argument("--cli", required=True, help="Path to bitcask_cli executable")
    args = parser.parse_args()

    cli_path = Path(args.cli)
    if not cli_path.is_file():
        print(f"[FAIL] CLI executable not found: {cli_path}", file=sys.stderr)
        return 1

    assertions = 0

    with tempfile.TemporaryDirectory(prefix="bitcask_recovery_test_") as tmp:
        db_dir = Path(tmp) / "db"
        data_file = db_dir / "000001.data"

        # 1. Basic cross-process put / overwrite / del / get checks.
        res = run_cli(cli_path, db_dir, "put", "alpha", "one")
        assert_true(res.returncode == 0 and res.stdout.rstrip("\r\n") == "OK",
                    f"put alpha failed: rc={res.returncode}, out={res.stdout!r}, err={res.stderr!r}")
        assertions += 1

        res = run_cli(cli_path, db_dir, "put", "beta", "two")
        assert_true(res.returncode == 0 and res.stdout.rstrip("\r\n") == "OK",
                    f"put beta failed: rc={res.returncode}, out={res.stdout!r}, err={res.stderr!r}")
        assertions += 1

        res = run_cli(cli_path, db_dir, "put", "empty", "")
        assert_true(res.returncode == 0 and res.stdout.rstrip("\r\n") == "OK",
                    f"put empty failed: rc={res.returncode}, out={res.stdout!r}, err={res.stderr!r}")
        assertions += 1

        res = run_cli(cli_path, db_dir, "put", "alpha", "one_updated")
        assert_true(res.returncode == 0 and res.stdout.rstrip("\r\n") == "OK",
                    f"overwrite alpha failed: rc={res.returncode}, out={res.stdout!r}, err={res.stderr!r}")
        assertions += 1

        res = run_cli(cli_path, db_dir, "del", "beta")
        assert_true(res.returncode == 0 and res.stdout.rstrip("\r\n") == "OK",
                    f"del beta failed: rc={res.returncode}, out={res.stdout!r}, err={res.stderr!r}")
        assertions += 1

        res = run_cli(cli_path, db_dir, "del", "beta")
        assert_true(res.returncode == 2 and res.stdout.rstrip("\r\n") == "NOT_FOUND",
                    f"second del beta unexpected: rc={res.returncode}, out={res.stdout!r}, err={res.stderr!r}")
        assertions += 1

        res = run_cli(cli_path, db_dir, "get", "alpha")
        assert_true(res.returncode == 0 and res.stdout.rstrip("\r\n") == "one_updated",
                    f"get alpha failed: rc={res.returncode}, out={res.stdout!r}, err={res.stderr!r}")
        assertions += 1

        res = run_cli(cli_path, db_dir, "get", "beta")
        assert_true(res.returncode == 2 and res.stdout.rstrip("\r\n") == "NOT_FOUND",
                    f"get deleted beta unexpected: rc={res.returncode}, out={res.stdout!r}, err={res.stderr!r}")
        assertions += 1

        res = run_cli(cli_path, db_dir, "get", "empty")
        assert_true(res.returncode == 0 and res.stdout == "\n",
                    f"get empty failed: rc={res.returncode}, out={res.stdout!r}, err={res.stderr!r}")
        assertions += 1

        res = run_cli(cli_path, db_dir, "get", "missing")
        assert_true(res.returncode == 2 and res.stdout.rstrip("\r\n") == "NOT_FOUND",
                    f"get missing unexpected: rc={res.returncode}, out={res.stdout!r}, err={res.stderr!r}")
        assertions += 1

        res = run_cli(cli_path, db_dir, "put", "", "bad")
        assert_true(res.returncode != 0 and len(res.stderr.strip()) > 0,
                    f"empty key should fail: rc={res.returncode}, err={res.stderr!r}")
        assertions += 1

        res = run_cli(cli_path, db_dir, "unknown_cmd", "k")
        assert_true(res.returncode != 0 and len(res.stderr.strip()) > 0,
                    f"unknown command should fail: rc={res.returncode}, err={res.stderr!r}")
        assertions += 1

        assert_true(data_file.is_file(), f"data file missing: {data_file}")
        valid_size = data_file.stat().st_size
        assert_true(valid_size > 0, "data file should be non-empty")
        assertions += 1

        # 2. Simulate partial write crash (< 13 bytes header tail) and verify truncation on get.
        with data_file.open("ab") as fp:
            fp.write(b"\x12\x34\x56\x78\x00\x20\x00")
        assert_true(data_file.stat().st_size == valid_size + 7, "partial tail append failed")
        assertions += 1

        res = run_cli(cli_path, db_dir, "get", "alpha")
        assert_true(res.returncode == 0 and res.stdout.rstrip("\r\n") == "one_updated",
                    f"get alpha after partial tail failed: rc={res.returncode}, out={res.stdout!r}, err={res.stderr!r}")
        assert_true(data_file.stat().st_size == valid_size,
                    f"expected file truncated back to {valid_size}, got {data_file.stat().st_size}")
        assertions += 1

        # 3. Simulate corrupt full-header record tail (CRC mismatch) followed by new put.
        corrupt_tail = b"\xFF\xEE\xDD\xCC\x00\x03\x00\x00\x00\x05\x00\x00\x00abc12345"
        with data_file.open("ab") as fp:
            fp.write(corrupt_tail)
        assert_true(data_file.stat().st_size == valid_size + len(corrupt_tail),
                    "corrupt tail append failed")
        assertions += 1

        res = run_cli(cli_path, db_dir, "put", "gamma", "three")
        assert_true(res.returncode == 0 and res.stdout.rstrip("\r\n") == "OK",
                    f"put gamma after corrupt tail failed: rc={res.returncode}, out={res.stdout!r}, err={res.stderr!r}")
        assertions += 1

        expected_new_size = valid_size + 13 + len("gamma") + len("three")
        assert_true(data_file.stat().st_size == expected_new_size,
                    f"expected size {expected_new_size}, got {data_file.stat().st_size}")
        assertions += 1

        res = run_cli(cli_path, db_dir, "get", "alpha")
        assert_true(res.returncode == 0 and res.stdout.rstrip("\r\n") == "one_updated",
                    f"get alpha final failed: rc={res.returncode}, out={res.stdout!r}")
        res = run_cli(cli_path, db_dir, "get", "gamma")
        assert_true(res.returncode == 0 and res.stdout.rstrip("\r\n") == "three",
                    f"get gamma final failed: rc={res.returncode}, out={res.stdout!r}")
        res = run_cli(cli_path, db_dir, "get", "empty")
        assert_true(res.returncode == 0 and res.stdout == "\n",
                    f"get empty final failed: rc={res.returncode}, out={res.stdout!r}")
        res = run_cli(cli_path, db_dir, "get", "beta")
        assert_true(res.returncode == 2 and res.stdout.rstrip("\r\n") == "NOT_FOUND",
                    f"get beta final failed: rc={res.returncode}, out={res.stdout!r}")
        assertions += 4

    print(f"All Python recovery checks passed ({assertions} assertions, cli={cli_path}).")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as exc:
        print(f"[FAIL] {exc}", file=sys.stderr)
        sys.exit(1)
