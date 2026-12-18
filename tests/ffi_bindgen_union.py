#!/usr/bin/env python3
"""FFI bindgen must flatten fixed-size union arrays into repeated fields."""

import argparse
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
    interpreter = str(Path(args.interpreter).resolve())
    bindgen = str(root / "tools" / "ffi_bindgen.nari")
    header = str(root / "tests" / "ffi_bindgen_union.h")

    def check_output(backend, extra):
        with tempfile.NamedTemporaryFile(suffix=".nari", delete=False) as out:
            out_path = out.name
        try:
            result = subprocess.run(
                [interpreter, bindgen, "--input", header, "--output", out_path, "--backend", backend] + extra,
                cwd=root, capture_output=True, text=True, timeout=60,
            )
            assert result.returncode == 0, (backend, result.stdout, result.stderr)
            generated = Path(out_path).read_text(encoding="utf-8", errors="replace")
            lines = generated.splitlines()
            assert any(line.startswith("union SDL_Event {") for line in lines), generated
            assert "    padding: u8[56];" in generated, generated
            assert any(line.startswith("type EventHolder {") for line in lines), generated
            assert "    event: SDL_Event;" in generated, generated
        finally:
            Path(out_path).unlink(missing_ok=True)
        print(f"[pass] ffi_bindgen union ({backend})")

    if os.name != "nt" and shutil.which("cc"):
        check_output("legacy", [])
    else:
        print("[skip] ffi_bindgen legacy (no POSIX cc preprocessor on PATH)")
    clang = shutil.which("clang-cl") or shutil.which("clang")
    if clang:
        check_output("clang-json", ["--cc", Path(clang).name])
    return 0


if __name__ == "__main__":
    sys.exit(main())
