#!/usr/bin/env python3
"""Compile Nari programs to native executables with `naric --aot` and compare to the interpreter."""

import argparse
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

EXTRA_TESTS = [
    "tests/expect_pass/test_arith_ub_regressions.nari",
    "tests/expect_pass/test_bytes.nari",
    "tests/expect_pass/test_eval.nari",
    "tests/expect_pass/test_regex.nari",
    "tests/expect_pass/test_static_class_members.nari",
    "tests/expect_pass/test_string_functions.nari",
    "tests/expect_pass/test_stdlib_date.nari",
    "tests/expect_pass/test_trace_jit_const_mod.nari",
]

CUSTOM_SCRIPT = r"""
const MOD = 2147483647

func mix(h: number, v: number) -> number {
    return (h * 31 + v) % 1000000007
}

func build_tree(d: int, s: int) -> any {
    if (d == 0) {
        return { kind: 0, val: (s % 97) + 1, left: null, right: null }
    }
    let a = (s * 48271) % MOD
    let b = (a * 48271) % MOD
    return {
        kind: 1,
        val: 0,
        left: build_tree(d - 1, a),
        right: build_tree(d - 1, b),
    }
}

func eval_tree(n: any) -> int {
    if (n == null) { return 0 }
    return n.val + eval_tree(n.left) + eval_tree(n.right)
}

class Base {
    public x: number
    init(x: number) { this.x = x }
    step() -> void { this.x = (this.x * 3 + 7) % 97 }
}

class Derived extends Base {
    public boost: number
    init(x: number, boost: number) {
        this.x = x
        this.boost = boost
    }
    step() -> void { this.x = (this.x + this.boost) % 97 }
}

class Counter {
    static count: number = 0
    static inc() -> void { Counter.count = (Counter.count + 1) % 97 }
    public init() { Counter.inc() }
}

func sum_and_mod(x: number) -> number {
    let s = 0
    for (let i = 0; i < 32; i = i + 1) {
        s = (s + i * x) % MOD
    }
    return s
}

func mod_by_zero() -> number {
    let divisor = 3
    let result = 0
    for (let i = 0; i < 20; i = i + 1) {
        result = i % divisor
        if (i == 12) { divisor = 0 }
    }
    return result
}

let tree = build_tree(5, 1337)
let cs = mix(0, eval_tree(tree))

let base = Base(5)
let derived = Derived(7, 11)
base.step()
derived.step()
base.step()
cs = mix(cs, base.x)
cs = mix(cs, derived.x)

let padded = "   spaces   "
let text = "[" + padded.trim() + "]"
cs = mix(cs, text.length())
cs = mix(cs, padded.length())

let huge = 1.0 * 100000000000.0 * 100000000000.0
cs = mix(cs, huge & 0xFFFFFFFF)
let nan_val = 0.0 / 0.0
cs = mix(cs, nan_val | 0)

let z = mod_by_zero()
if (typeof(z) != "float" || z == z) { panic("modulo by zero must produce NaN") }
cs = mix(cs, 17)

let c1 = Counter()
let c2 = Counter()
Counter.inc()
cs = mix(cs, Counter.count)

let by = bytes([1, 2, 3])
by[1] = 9
by.push(4)
let byte_sum = 0
for (v in by) { byte_sum = byte_sum + v }
let spread = [...by]
cs = mix(cs, byte_sum + by.length())
cs = mix(cs, spread[1])
cs = mix(cs, sum_and_mod(7))
cs = mix(cs, sum_and_mod(2.5))

let add = func(a: int, b: int) -> int { return a + b }
cs = mix(cs, add(40, 2))

// Exercise closure captures and wide object literals.
func make_counter(start: int) -> any {
    let n = start
    return func() -> int {
        n = n + 1
        return n
    }
}
let counter = make_counter(40)
cs = mix(cs, counter() + counter())
let wide = { a: 1, b: 2, c: 3, d: 4, e: 5, f: 6, g: 7, h: 8 }
cs = mix(cs, wide.g + wide.h)
print(cs, text, padded, by, byte_sum, spread[0])
"""


def resolve_naric(interpreter: Path) -> Path:
    env = os.environ.get("NARIC")
    if env:
        return Path(env).resolve()
    return interpreter.with_name("naric" + interpreter.suffix)


def runtime_library_candidates(naric: Path):
    names = ("nari_runtime_min.lib", "libnari_runtime_min.a")
    for directory in (naric.parent, naric.parent.parent / "lib", naric.parent.parent / "lib64"):
        for name in names:
            yield directory / name


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--interpreter", required=True)
    args = parser.parse_args()

    root = Path(__file__).resolve().parent.parent
    interpreter = Path(args.interpreter).resolve()
    if not interpreter.is_file():
        print(f"ERROR: interpreter not found: {interpreter}", file=sys.stderr)
        return 2

    naric = resolve_naric(interpreter)
    if not naric.is_file():
        print("AOT test skipped: naric not found next to interpreter")
        return 0
    if not any(path.is_file() for path in runtime_library_candidates(naric)):
        print("AOT test skipped: AOT runtime archives are not built for this platform")
        return 0

    exe_suffix = ".exe" if os.name == "nt" else ""
    failures = []
    with tempfile.TemporaryDirectory(prefix="nari-aot-test-") as tmp:
        work = Path(tmp)

        def check_case(name: str, source: Path, extra_args=()):
            ref = subprocess.run(
                [str(interpreter), str(source)],
                cwd=root,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                timeout=60,
            )
            if ref.returncode != 0:
                failures.append(f"{name}: interpreter failed (rc={ref.returncode}): {ref.stderr[-300:]}")
                return
            output = work / name
            exe = work / f"{name}{exe_suffix}"
            comp = subprocess.run(
                [str(naric), "--aot", *extra_args, str(source), "-o", str(output)],
                cwd=root,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                timeout=120,
            )
            if comp.returncode != 0 or not exe.is_file():
                failures.append(f"{name}: AOT compile failed (rc={comp.returncode}): {comp.stderr[-300:]}")
                return
            got = subprocess.run(
                [str(exe)],
                cwd=work,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                timeout=60,
            )
            if got.returncode != ref.returncode:
                failures.append(
                    f"{name}: exit code {got.returncode} != {ref.returncode}; stderr={got.stderr[-300:]}"
                )
            elif got.stdout != ref.stdout:
                failures.append(f"{name}: stdout mismatch\n--- interpreter ---\n{ref.stdout}\n--- AOT ---\n{got.stdout}")
            else:
                print(f"[pass] {name}")

        custom = work / "aot_custom.nari"
        custom.write_text(CUSTOM_SCRIPT)
        check_case("aot_custom", custom)

        strict_ok = work / "aot_strict_typed.nari"
        strict_ok.write_text(
            '"use strict";\n'
            'func fib_loop(n: int) -> int {\n'
            '    let a = 0;\n'
            '    let b = 1;\n'
            '    for (let i = 0; i < n; i++) {\n'
            '        let t = a + b;\n'
            '        a = b;\n'
            '        b = t;\n'
            '    }\n'
            '    return a;\n'
            '}\n'
            'func fma_sum(x: float, y: float, n: int) -> float {\n'
            '    let acc = 0.0;\n'
            '    for (let i = 0; i < n; i++) {\n'
            '        acc = acc + x * y;\n'
            '    }\n'
            '    return acc;\n'
            '}\n'
            'func flag_select(c: bool, a: int, b: int) -> int {\n'
            '    if (c) { return a; }\n'
            '    return b;\n'
            '}\n'
            'print(fib_loop(30));\n'
            'print(fma_sum(1.5, 2.0, 10));\n'
            'print(flag_select(true, 7, 9));\n'
            'print(flag_select(false, 7, 9));\n'
        )
        check_case("aot_strict_typed", strict_ok)
        check_case("aot_strict_native", strict_ok, ("--strict-aot",))

        strict_eval = work / "aot_strict_eval.nari"
        strict_eval.write_text('print(eval("1 + 2"))\n')
        strict_eval_output = work / "aot_strict_eval"
        strict_eval_exe = work / f"aot_strict_eval{exe_suffix}"
        comp = subprocess.run(
            [str(naric), "--aot", "--strict-aot", str(strict_eval), "-o", str(strict_eval_output)],
            cwd=root,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=120,
        )
        if comp.returncode == 0 or strict_eval_exe.exists():
            failures.append(f"aot_strict_eval: --strict-aot should reject eval fallback (rc={comp.returncode})")
        elif "strict AOT" not in comp.stderr or "eval" not in comp.stderr:
            failures.append(f"aot_strict_eval: missing strict AOT diagnostic: {comp.stderr[-300:]}")
        else:
            print("[pass] aot_strict_eval")

        strict_bad = work / "aot_strict_bad.nari"
        strict_bad.write_text(
            '"use strict";\n'
            'func inc(x: int) -> int { return x + 1; }\n'
            'let bad: any = "nope";\n'
            'print(inc(bad));\n'
        )
        bad_output = work / "aot_strict_bad"
        bad_exe = work / f"aot_strict_bad{exe_suffix}"
        comp = subprocess.run(
            [str(naric), "--aot", str(strict_bad), "-o", str(bad_output)],
            cwd=root,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=120,
        )
        if comp.returncode != 0 or not bad_exe.is_file():
            failures.append(f"aot_strict_bad: AOT compile failed (rc={comp.returncode}): {comp.stderr[-300:]}")
        else:
            got = subprocess.run([str(bad_exe)], cwd=work, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60)
            if got.returncode == 0 or "TypeError" not in got.stderr:
                failures.append(f"aot_strict_bad: expected TypeError exit, got rc={got.returncode}, stderr={got.stderr[-200:]}")
            else:
                print("[pass] aot_strict_bad")

        # Verify compact LLVM IR and typed JSON specializations.
        lint_src = work / "aot_ir_lint.nari"
        lint_src.write_text(
            'import { JSON } from "std/serialization"\n'
            'type Tp { id: int, name: string, score: int, tags: int[], active: bool }\n'
            'func run() -> int {\n'
            '    let n = 64\n'
            '    let cs = 0\n'
            '    for (let i = 0; i < n; i++) {\n'
            '        let o: Tp = { id: i, name: "user-" + to_string(i), score: (i * 131) % 10000, tags: [i % 5, i % 7, i % 11], active: i % 2 == 0 }\n'
            '        let s = JSON.stringify(o).unwrap()\n'
            '        let p = JSON.parse<Tp>(s).unwrap()\n'
            '        cs = (cs * 31 + (p.id + p.score + p.tags[0] + p.tags[1] + p.tags[2] + s.length())) % 2147483647\n'
            '        if (p.active) cs = (cs * 31 + 1) % 2147483647\n'
            '    }\n'
            '    return cs\n'
            '}\n'
            'print(run())\n'
        )
        lint_output = work / "aot_ir_lint"
        lint_exe = work / f"aot_ir_lint{exe_suffix}"
        lint_env = dict(os.environ)
        lint_env["NARI_AOT_KEEP_LL"] = "1"
        lint_env["NARI_AOT_NO_SHARD"] = "1"
        lint_env["NARI_AOT_CACHE_DIR"] = "none"
        proc = subprocess.Popen(
            [str(naric), "--aot", str(lint_src), "-o", str(lint_output)],
            cwd=root,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=lint_env,
        )
        ll_path = Path(f"{lint_exe}_s0.ll")
        try:
            out, err = proc.communicate(timeout=120)
            if proc.returncode != 0 or not lint_exe.is_file():
                failures.append(f"aot_ir_lint: AOT compile failed (rc={proc.returncode}): {err[-300:]}")
            elif not ll_path.is_file():
                failures.append(f"aot_ir_lint: expected LLVM IR file was not emitted: {ll_path}")
            else:
                ir = ll_path.read_text()
                declared = set(re.findall(r"^declare\s+[^@]+@([A-Za-z0-9_.$-]+)\(", ir, re.M))
                dead = sorted(name for name in declared if len(re.findall(r"@" + re.escape(name) + r"\b", ir)) <= 1)
                missing_specializations = []
                if not re.search(r"call\s+i32\s+@aot_json_parse_scalar_raw\(", ir):
                    missing_specializations.append("aot_json_parse_scalar_raw")
                if not re.search(r"call\s+ptr\s+@aot_json_buf_put_int\(", ir):
                    missing_specializations.append("aot_json_buf_put_int")
                got = subprocess.run(
                    [str(lint_exe)],
                    cwd=work,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True,
                    timeout=60,
                )
                if dead:
                    failures.append(f"aot_ir_lint: unused external LLVM declarations: {', '.join(dead)}")
                elif missing_specializations:
                    failures.append(f"aot_ir_lint: missing JSON specializations: {', '.join(missing_specializations)}")
                elif got.returncode != 0:
                    failures.append(f"aot_ir_lint: executable failed (rc={got.returncode}): {got.stderr[-300:]}")
                else:
                    print("[pass] aot_ir_lint")
        finally:
            if ll_path.exists():
                ll_path.unlink()

        for rel in EXTRA_TESTS:
            check_case(Path(rel).stem, root / rel)

    if failures:
        for failure in failures:
            print(f"[fail] {failure}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
