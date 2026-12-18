#!/usr/bin/env python3
"""Trace JIT must actually execute (not just compile) hot loops."""

import argparse
import os
import subprocess
import sys
from pathlib import Path


def check_trace(interpreter, root, script, required_functions):
    env = dict(os.environ, NARI_TRACE_STATS="1")
    result = subprocess.run(
        [str(interpreter), str(root / script)],
        cwd=root, env=env, capture_output=True, text=True, timeout=60,
    )
    output = result.stdout + result.stderr
    if result.returncode != 0:
        print(output, file=sys.stderr)
        raise AssertionError(f"trace test failed: {script}")
    traced = set()
    for line in output.splitlines():
        if line.startswith("[trace-stats]"):
            for token in line.split():
                if token.startswith("func="):
                    traced.add(token)
    if len(traced) < required_functions:
        print(output, file=sys.stderr)
        raise AssertionError(f"expected {required_functions} traced functions in {script}; saw {len(traced)}")
    print(f"trace executed in {script} ({len(traced)} traced function(s))")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--interpreter", required=True)
    args = parser.parse_args()

    root = Path(__file__).resolve().parent.parent
    interpreter = Path(args.interpreter).resolve()

    check_trace(interpreter, root, "tests/expect_pass/test_trace_jit_const_mod.nari", 3)
    check_trace(interpreter, root, "tests/expect_pass/test_jit_float_eq_ne.nari", 1)
    check_trace(interpreter, root, "tests/expect_pass/test_trace_jit_overflow.nari", 4)
    check_trace(interpreter, root, "tests/expect_pass/test_trace_jit_function_name.nari", 1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
