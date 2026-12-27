#!/usr/bin/env python3
"""Feed the interpreter malformed .naric files and check if it rejects it"""

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

PASS = 0
FAIL = 0


def is_crash(returncode):
    # POSIX: killed by signal (negative). Windows: NTSTATUS exception code.
    return returncode < 0 or returncode >= 0xC0000000


class Runner:
    def __init__(self, interpreter, root):
        self.interpreter = str(interpreter)
        self.root = root

    def run_file(self, path, timeout=5):
        try:
            result = subprocess.run(
                [self.interpreter, str(path)], cwd=self.root,
                capture_output=True, text=True, timeout=timeout,
            )
            return result.returncode, result.stdout + result.stderr, False
        except subprocess.TimeoutExpired as expired:
            output = expired.output or b""
            if isinstance(output, bytes):
                output = output.decode(errors="replace")
            return 124, output, True


def main():
    global PASS, FAIL
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--interpreter", required=True)
    args = parser.parse_args()

    root = Path(__file__).resolve().parent.parent
    interpreter = Path(args.interpreter).resolve()
    naric = Path(os.environ.get("NARIC") or interpreter.with_name("naric" + interpreter.suffix)).resolve()
    if not interpreter.is_file() or not naric.is_file():
        print("ERROR: interpreter or naric binary missing; build first or pass --interpreter / NARIC", file=sys.stderr)
        return 2

    runner = Runner(interpreter, root)
    mutate = str(root / "tests" / "verifier_mutate.py")

    def check(name, path):
        global PASS, FAIL
        rc, _output, timed_out = runner.run_file(path)
        if timed_out or rc == 124:
            print(f"[fail] {name}: hung (timeout)", file=sys.stderr)
            FAIL += 1
        elif rc == 0:
            print(f"[fail] {name}: accepted malformed file (exit 0)", file=sys.stderr)
            FAIL += 1
        elif is_crash(rc):
            print(f"[fail] {name}: crashed (exit {rc})", file=sys.stderr)
            FAIL += 1
        else:
            print(f"[pass] {name}: rejected cleanly (exit {rc})")
            PASS += 1

    def check_verifier(name, mutation, expect_msg, ok_path):
        global PASS, FAIL
        out = tmp / f"mut_{mutation}.naric"
        made = subprocess.run(
            [sys.executable, mutate, str(ok_path), str(out), mutation],
            cwd=root, capture_output=True, text=True, timeout=30,
        )
        if made.returncode != 0:
            print(f"[fail] {name}: mutate script failed", file=sys.stderr)
            FAIL += 1
            return
        rc, output, timed_out = runner.run_file(out)
        if timed_out or rc == 124:
            print(f"[fail] {name}: hung (timeout)", file=sys.stderr)
            FAIL += 1
        elif rc == 0:
            print(f"[fail] {name}: verifier accepted bad bytecode", file=sys.stderr)
            FAIL += 1
        elif is_crash(rc):
            print(f"[fail] {name}: crashed (rc={rc})", file=sys.stderr)
            FAIL += 1
        elif "bytecode verifier:" not in output:
            print(f"[fail] {name}: exited {rc} but not via verifier (expected '{expect_msg}')", file=sys.stderr)
            print("\n".join(output.splitlines()[:3]), file=sys.stderr)
            FAIL += 1
        elif expect_msg not in output:
            print(f"[fail] {name}: verifier fired but with wrong message (expected '{expect_msg}')", file=sys.stderr)
            print("\n".join(output.splitlines()[:3]), file=sys.stderr)
            FAIL += 1
        else:
            print(f"[pass] {name}: verifier rejected '{expect_msg}'")
            PASS += 1

    with tempfile.TemporaryDirectory(prefix="nari-naric-robustness-") as temporary:
        tmp = Path(temporary)

        # A real compiled file should still work.
        (tmp / "ok.nari").write_text("""import ffi from "std/ffi";
union NaricRoundtripUnion {
  bytes: u8[12];
  wide: u64;
}

func start() -> void {
  let members = ffi.membersof("NaricRoundtripUnion");
  if (members.union != "NaricRoundtripUnion" || members.fields[0].count != 12 || ffi.sizeof("NaricRoundtripUnion") != 16) {
    panic("union metadata did not survive .naric round-trip");
  }
}
""", encoding="utf-8")
        built = subprocess.run(
            [str(naric), "-o", str(tmp / "ok.naric"), str(tmp / "ok.nari")],
            cwd=root, capture_output=True, text=True, timeout=60,
        )
        if built.returncode != 0:
            print("ERROR: could not compile baseline file", file=sys.stderr)
            return 2
        rc, _out, timed_out = runner.run_file(tmp / "ok.naric")
        if timed_out or rc != 0:
            print("ERROR: baseline .naric does not run", file=sys.stderr)
            return 2
        print("[pass] baseline .naric runs")
        PASS += 1
        ok_bytes = (tmp / "ok.naric").read_bytes()

        cases = [
            ("bad_magic.naric", b"XXXX\x0a\x00\x00\x00", "bad magic bytes"),
            ("short_header.naric", b"NARI\x0a\x00", "truncated header"),
            ("short_strings.naric", b"NARI\x0a\x00\x00\x00", "header-only, missing strings section"),
            ("huge_count.naric", b"NARI\x0a\x00\x00\x00\x80\x80\x80\x01", "absurd string count"),
            ("short_string.naric", b"NARI\x0a\x00\x00\x00\x01\xe8\x07", "string length exceeds remaining buffer"),
        ]
        for filename, data, label in cases:
            path = tmp / filename
            path.write_bytes(data)
            check(label, path)

        # Truncating the last byte must be handled cleanly (run or reject, never crash/hang).
        truncated = tmp / "ok_minus1.naric"
        truncated.write_bytes(ok_bytes[:-1])
        rc, _out, timed_out = runner.run_file(truncated)
        if timed_out or rc == 124:
            print("[fail] truncated end: hung", file=sys.stderr)
            FAIL += 1
        elif is_crash(rc):
            print(f"[fail] truncated end: crashed (exit {rc})", file=sys.stderr)
            FAIL += 1
        else:
            print(f"[pass] truncated end: handled cleanly (exit {rc})")
            PASS += 1

        made = subprocess.run(
            [sys.executable, mutate, str(tmp / "ok.naric"), str(tmp / "short_compact.naric"), "short_compact"],
            cwd=root, capture_output=True, text=True, timeout=30,
        )
        if made.returncode != 0:
            print("ERROR: could not create truncated compact alias fixture", file=sys.stderr)
            return 2
        check("compact opcode alias missing operand", tmp / "short_compact.naric")

        for name, mutation, message in [
            ("unknown opcode", "bad_opcode", "unknown opcode 254"),
            ("constant idx out of range", "huge_const_idx", "constant index out of range"),
            ("string idx out of range", "huge_str_idx", "name/string index out of range"),
            ("local idx out of range", "bad_local_idx", "local variable index out of range"),
            ("stack underflow", "stack_underflow", "stack underflow"),
            ("jump target not boundary", "bad_jump_target", "jump target is not an instruction boundary"),
            ("empty function body", "empty_code", "empty function body"),
        ]:
            check_verifier(name, mutation, message, tmp / "ok.naric")

    print("---")
    print(f"naric robustness: {PASS} passed, {FAIL} failed")
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
