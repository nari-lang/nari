#!/usr/bin/env python3
"""Named/namespace imports from precompiled (.naric) modules."""

import argparse
import os
import shutil
import subprocess
import tempfile
from pathlib import Path


def run(cmd, cwd, expect_fail=False):
    result = subprocess.run(
        [str(c) for c in cmd], cwd=cwd, capture_output=True, text=True, timeout=30,
    )
    if expect_fail:
        assert result.returncode != 0, (cmd, result.stdout, result.stderr)
    else:
        assert result.returncode == 0, (cmd, result.stdout, result.stderr)
    return result


def check(name, condition, detail=""):
    assert condition, f"{name} failed: {detail}"
    print(f"[pass] {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--interpreter", required=True)
    args = parser.parse_args()
    interpreter = Path(args.interpreter).resolve()
    naric = Path(os.environ.get("NARIC") or interpreter.with_name("naric" + interpreter.suffix)).resolve()
    assert naric.is_file(), f"naric binary not found at {naric}"

    with tempfile.TemporaryDirectory(prefix="nari-naric-imports-") as temporary:
        root = Path(temporary)

        def write(relpath, text):
            path = root / relpath
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
            return path

        def compile_nari(relpath):
            src = root / relpath
            out = src.with_suffix(".naric")
            run([naric, "-o", str(out), str(src)], root)
            return out

        def run_script(relpath, expect_fail=False):
            return run([interpreter, str(root / relpath)], root, expect_fail=expect_fail)

        def lines(relpath, expect_fail=False):
            result = run_script(relpath, expect_fail)
            return result if expect_fail else result.stdout.strip().splitlines()

        # A library module with function, let, and aliased exports.
        write("lib_a.nari", """export func answer() { return 42; }
export let magic = 41;
func helper(x) { return x + 1; }
export { helper as inc };
""")
        compile_nari("lib_a.nari")

        write("lib_b.nari", """export func answer() { return 99; }
export let magic = 7;
""")
        compile_nari("lib_b.nari")

        # Named imports from a .naric module.
        write("main_named.nari", """import { answer, magic, inc } from "./lib_a.naric";
print(answer());
print(magic);
print(inc(1));
""")
        check("named imports from .naric", lines("main_named.nari") == ["42", "41", "2"])

        # Namespace imports from a .naric module.
        write("main_ns.nari", """import lib from "./lib_a.naric";
print(lib.answer());
print(lib.magic);
print(lib.inc(41));
""")
        check("namespace imports from .naric", lines("main_ns.nari") == ["42", "41", "42"])

        # Side-effect imports still work (and run the module top level).
        write("lib_side.nari", """print("lib-side");
export func answer() { return 42; }
""")
        compile_nari("lib_side.nari")
        write("main_side.nari", """import "./lib_side.naric";
print("main-side");
""")
        check("side-effect import from .naric", lines("main_side.nari") == ["lib-side", "main-side"])

        # Two compiled modules with colliding mangled names, imported both
        # ways in one program: each binding must resolve to its own module.
        write("main_two.nari", """import { answer as a1, magic as m1 } from "./lib_a.naric";
import { answer as a2, magic as m2 } from "./lib_b.naric";
import ns1 from "./lib_a.naric";
import ns2 from "./lib_b.naric";
print(a1());
print(a2());
print(m1);
print(m2);
print(ns1.answer());
print(ns2.answer());
print(ns1.inc(41));
print(ns2.magic);
""")
        check(
            "colliding compiled modules stay distinct",
            lines("main_two.nari") == ["42", "99", "41", "7", "42", "99", "42", "7"],
        )

        # Bare package specifier resolving to a .naric via [exports], with
        # named import, namespace import, and the short-name alias.
        write("pkglib/nari.toml", """packageFormat = 1
name = "vendor/libpkg"
version = "1.0.0"

[exports]
"." = "libpkg.naric"
""")
        shutil.copyfile(root / "lib_a.naric", root / "pkglib" / "libpkg.naric")
        write("pkgapp/nari.toml", """packageFormat = 1
name = "vendor/pkgapp"
version = "0.1.0"
entry = "src/main.nari"

[dependencies]
"vendor/libpkg" = { path = "../pkglib" }
""")
        write("pkgapp/src/main.nari", """import { answer, inc } from "vendor/libpkg";
import pkg from "libpkg";
print(answer());
print(inc(4));
print(pkg.magic);
""")
        check("bare package import of .naric", lines("pkgapp/src/main.nari") == ["42", "5", "41"])

        # An importer compiled with naric embeds its .naric dependency.
        compiled = compile_nari("main_named.nari")
        result = run([interpreter, str(compiled)], root)
        check("compiled importer runs", result.stdout.strip().splitlines() == ["42", "41", "2"])

        # Named import of a name the module does not export: parse error.
        write("main_bad_export.nari", """import { nope } from "./lib_a.naric";
print(nope);
""")
        result = run_script("main_bad_export.nari", expect_fail=True)
        check(
            "unknown export rejected",
            "does not export 'nope'" in (result.stdout + result.stderr),
            result.stdout + result.stderr,
        )

        # Namespace import of a module with no exports: parse error.
        write("lib_plain.nari", """func hidden() { return 1; }
print(hidden());
""")
        compile_nari("lib_plain.nari")
        write("main_noexports.nari", """import p from "./lib_plain.naric";
print(p);
""")
        result = run_script("main_noexports.nari", expect_fail=True)
        check(
            "export-less module rejected for namespace import",
            "does not define explicit exports" in (result.stdout + result.stderr),
            result.stdout + result.stderr,
        )

        # A pre-v13 file (unsupported format version) is rejected cleanly,
        # not crashed on, when imported.
        stale = root / "stale.naric"
        stale.write_bytes(b"NARI" + (12).to_bytes(2, "little") + (0).to_bytes(2, "little"))
        write("main_stale.nari", """import { answer } from "./stale.naric";
print(answer());
""")
        result = run_script("main_stale.nari", expect_fail=True)
        check(
            "stale format version rejected",
            "module exports" in (result.stdout + result.stderr),
            result.stdout + result.stderr,
        )


if __name__ == "__main__":
    main()
