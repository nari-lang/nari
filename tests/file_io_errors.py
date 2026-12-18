#!/usr/bin/env python3
"""CLI file-error handling"""

import argparse
import os
import stat
import subprocess
import sys
import tempfile
import threading
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--interpreter", required=True)
    args = parser.parse_args()

    root = Path(__file__).resolve().parent.parent
    interpreter = str(Path(args.interpreter).resolve())
    naric = str(Path(os.environ.get("NARIC") or Path(args.interpreter).resolve().with_name("naric" + Path(args.interpreter).suffix)).resolve())

    failures = []

    def run(cmd, stdin=None, stdout_path=None, timeout=10):
        stdout = open(stdout_path, "wb") if stdout_path else subprocess.PIPE
        try:
            result = subprocess.run(
                cmd, cwd=root, stdin=stdin, stdout=stdout,
                stderr=subprocess.PIPE, text=True, timeout=timeout,
            )
            return result.returncode, result.stdout or "", result.stderr or ""
        except subprocess.TimeoutExpired:
            return 124, "", "timed out"
        finally:
            if stdout_path:
                stdout.close()

    def expect_status(expected, cmd, stdin=None, stdout_path=None, label=None):
        # Write stdout to a file when a path is given (e.g. /dev/full), capture otherwise so failures can show it.
        if stdout_path:
            rc, _out, err = run(cmd, stdin=stdin, stdout_path=stdout_path)
            out = ""
        else:
            rc, out, err = run(cmd, stdin=stdin)
        if rc != expected:
            print(f"[fail] expected status {expected}, got {rc}: {label or ' '.join(cmd)}", file=sys.stderr)
            if out:
                print(out, file=sys.stderr)
            if err:
                print(err, file=sys.stderr)
            failures.append(label or " ".join(cmd))
            raise SystemExit(1)
        return rc, out, err

    with tempfile.TemporaryDirectory(prefix="nari-file-io-") as temporary:
        tmp = Path(temporary)
        empty = tmp / "empty.nari"
        empty.write_bytes(b"")

        expect_status(0, [interpreter, "fmt", "--check", str(empty)])
        expect_status(0, [interpreter, "fmt", "-w", str(empty)])
        assert empty.stat().st_size == 0

        for path in (tmp, tmp / "missing.nari"):
            expect_status(2, [interpreter, str(path)])
            expect_status(2, [naric, str(path)])
            expect_status(2, [interpreter, "fmt", str(path)])

        # fmt --stdin with a directory as stdin must fail with status 2.
        try:
            dir_fd = os.open(tmp, os.O_RDONLY)
        except OSError:
            print("[skip] cannot pass a directory as stdin on this platform")
        else:
            try:
                expect_status(2, [interpreter, "fmt", "--stdin"], stdin=dir_fd)
            finally:
                os.close(dir_fd)

        source = tmp / "source.nari"
        source.write_text('print("file reader checks passed");\n', encoding="utf-8")
        expect_status(0, [naric, "--no-stdlib", "-o", str(tmp / "source.naric"), str(source)])
        expect_status(0, [interpreter, str(tmp / "source.naric")])
        
        # A bad imported module must stop execution before any script code runs.
        (tmp / "bad.naric").write_bytes(b"BAD")
        (tmp / "import.nari").write_text('import "./bad.naric"; print("should not run");\n', encoding="utf-8")
        _rc, out, _err = expect_status(3, [interpreter, str(tmp / "import.nari")])
        assert out == "", f"script code ran despite malformed import: {out!r}"

        # File readers must work without a seekable input or a reliable file size.
        if hasattr(os, "mkfifo"):
            pipe = tmp / "pipe.nari"
            os.mkfifo(pipe)
            payload = source.read_bytes()

            def writer():
                with open(pipe, "wb") as handle:
                    handle.write(payload)

            thread = threading.Thread(target=writer, daemon=True)
            thread.start()
            expect_status(0, [interpreter, str(pipe)])
            thread.join(timeout=5)
        else:
            print("[skip] FIFO reader check (no mkfifo on this platform)")

        dev_full = Path("/dev/full")
        try:
            is_char = stat.S_ISCHR(dev_full.stat().st_mode)
        except OSError:
            is_char = False
        if is_char:
            # This bytecode is small enough that failure may occur only at flush/close.
            expect_status(5, [naric, "--no-stdlib", "-o", "/dev/full", str(source)])
            rc, _out, _err = run(
                [interpreter, "fmt", "--stdin"], stdin=open(source, "rb"), stdout_path="/dev/full",
            )
            if rc != 2:
                print(f"[fail] formatter ignored stdout write failure (status {rc})", file=sys.stderr)
                return 1

    print("file I/O CLI checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
