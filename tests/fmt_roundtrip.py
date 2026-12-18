#!/usr/bin/env python3
"""`nari fmt` tests"""

import argparse
import difflib
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--interpreter", required=True)
    args = parser.parse_args()

    root = Path(__file__).resolve().parent.parent
    interpreter = Path(args.interpreter).resolve()
    if not interpreter.is_file():
        print(f"ERROR: interpreter not found: {interpreter} (build it first)", file=sys.stderr)
        return 2
    fixtures = root / "tests" / "fmt"
    skip_network = os.environ.get("SKIP_NETWORK_TESTS") == "1"
    fail = False

    def fmt_file(path):
        return subprocess.run(
            [str(interpreter), "fmt", str(path)], cwd=root,
            capture_output=True, timeout=30,
        )

    print("== golden fixtures ==")
    for input_path in sorted(fixtures.glob("*.input.nari")):
        expected_path = input_path.with_name(input_path.name.replace(".input.nari", ".expected.nari"))
        name = input_path.name.replace(".input.nari", "")
        result = fmt_file(input_path)
        if result.returncode != 0:
            print(f"[fail] {name} (formatter error: {result.stderr.decode(errors='replace')})")
            fail = True
            continue
        out = result.stdout.decode(errors="replace").replace("\r\n", "\n").rstrip("\n")
        expected = expected_path.read_text(encoding="utf-8", errors="replace").rstrip("\n") if expected_path.exists() else ""
        if out != expected:
            print(f"[fail] {name}")
            diff = difflib.unified_diff(
                (out + "\n").splitlines(keepends=True), (expected + "\n").splitlines(keepends=True),
            )
            sys.stdout.writelines(list(diff)[:20])
            fail = True
        else:
            print(f"[pass] {name}")

    print("== corpus idempotency ==")
    count = 0
    corpus = (
        list((root / "tests" / "expect_pass").glob("*.nari"))
        + list((root / "tests" / "expect_fail").glob("*.nari"))
        + list((root / "examples").glob("*.nari"))
        + list((root / "src/stdlib/std").glob("*.nari"))
    )
    with tempfile.TemporaryDirectory(prefix="nari-fmt-") as temporary:
        scratch = Path(temporary) / "scratch.nari"
        for path in corpus:
            if not path.is_file():
                continue
            count += 1
            first = fmt_file(path)
            if first.returncode != 0:
                print(f"[fail] formatter error: {path}")
                fail = True
                continue
            scratch.write_bytes(first.stdout)
            second = fmt_file(scratch)
            if second.stdout != first.stdout:
                print(f"[fail] not idempotent: {path}")
                diff = difflib.unified_diff(
                    first.stdout.decode(errors="replace").splitlines(keepends=True),
                    second.stdout.decode(errors="replace").splitlines(keepends=True),
                )
                sys.stdout.writelines(list(diff)[:10])
                fail = True
    print(f"idempotency checked on {count} files")

    print("== semantics preservation ==")
    with tempfile.TemporaryDirectory(prefix="nari-fmt-corpus-") as temporary:
        copied_tests = Path(temporary) / "tests"
        shutil.copytree(root / "tests", copied_tests)
        all_files = sorted(copied_tests.rglob("*.nari"))
        for path in all_files:
            result = subprocess.run(
                [str(interpreter), "fmt", "-w", str(path)], cwd=root,
                capture_output=True, timeout=30,
            )
            if result.returncode != 0:
                print(f"[fail] fmt -w: {path.relative_to(temporary)}")
                fail = True

        def run_formatted(path):
            try:
                result = subprocess.run(
                    [str(interpreter), str(path)], cwd=root,
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30,
                )
                return result.returncode == 0
            except subprocess.TimeoutExpired:
                return False

        run_pass = 0
        run_fail = 0
        for path in sorted((copied_tests / "expect_pass").rglob("*.nari")):
            if "npkg" in path.name:
                continue
            if skip_network and path.name == "test_spawn_methods.nari":
                continue
            if run_formatted(path):
                run_pass += 1
            else:
                print(f"[fail] formatted test broke: {path.relative_to(temporary)}")
                run_fail += 1
                fail = True
        print(f"formatted expect_pass: {run_pass} passed, {run_fail} failed")

        still_failing = 0
        now_passing = 0
        for path in sorted((copied_tests / "expect_fail").glob("*.nari")):
            if run_formatted(path):
                print(f"[fail] expect_fail now passes after formatting: {path.relative_to(temporary)}")
                now_passing += 1
                fail = True
            else:
                still_failing += 1
        print(f"formatted expect_fail: {still_failing} still failing, {now_passing} unexpectedly passing")

    if not fail:
        print("nari fmt: all tests passed")
    else:
        print("nari fmt: FAILURES above", file=sys.stderr)
    return 1 if fail else 0


if __name__ == "__main__":
    sys.exit(main())
