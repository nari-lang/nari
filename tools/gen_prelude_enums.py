#!/usr/bin/env python3
"""Generate C++ prelude enum metadata from src/stdlib/std/prelude.nari."""

from __future__ import annotations

import os
import sys


def is_ident_start(ch: str) -> bool:
    return ch.isalpha() or ch == "_"


def is_ident_continue(ch: str) -> bool:
    return ch.isalnum() or ch == "_"


def skip_ws_comments(src: str, i: int) -> int:
    n = len(src)
    while i < n:
        if src[i].isspace():
            i += 1
        elif src.startswith("//", i):
            nl = src.find("\n", i + 2)
            i = n if nl < 0 else nl + 1
        elif src.startswith("/*", i):
            end = src.find("*/", i + 2)
            if end < 0:
                raise ValueError("unterminated block comment")
            i = end + 2
        else:
            break
    return i


def skip_string(src: str, i: int) -> int:
    quote = src[i]
    i += 1
    n = len(src)
    while i < n:
        if src[i] == "\\":
            i += 2
        elif src[i] == quote:
            return i + 1
        else:
            i += 1
    raise ValueError("unterminated string literal")


def skip_balanced(src: str, i: int, open_ch: str, close_ch: str) -> int:
    if i >= len(src) or src[i] != open_ch:
        raise ValueError(f"expected '{open_ch}'")
    depth = 0
    n = len(src)
    while i < n:
        if src.startswith("//", i):
            nl = src.find("\n", i + 2)
            i = n if nl < 0 else nl + 1
            continue
        if src.startswith("/*", i):
            end = src.find("*/", i + 2)
            if end < 0:
                raise ValueError("unterminated block comment")
            i = end + 2
            continue
        ch = src[i]
        if ch in ("'", '"', "`"):
            i = skip_string(src, i)
            continue
        if ch == open_ch:
            depth += 1
        elif ch == close_ch:
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    raise ValueError(f"unterminated '{open_ch}' block")


def read_ident(src: str, i: int) -> tuple[str, int]:
    if i >= len(src) or not is_ident_start(src[i]):
        raise ValueError(f"expected identifier at offset {i}")
    start = i
    i += 1
    while i < len(src) and is_ident_continue(src[i]):
        i += 1
    return src[start:i], i


def parse_enum(src: str, i: int) -> tuple[str, list[str], int]:
    # i points at 'enum'.
    i += 4
    i = skip_ws_comments(src, i)
    name, i = read_ident(src, i)
    i = skip_ws_comments(src, i)

    # Skip optional generic parameters (<T, E>).
    if i < len(src) and src[i] == "<":
        depth = 0
        while i < len(src):
            if src.startswith("//", i):
                nl = src.find("\n", i + 2)
                i = len(src) if nl < 0 else nl + 1
                continue
            if src.startswith("/*", i):
                end = src.find("*/", i + 2)
                if end < 0:
                    raise ValueError(f"unterminated block comment in enum {name}")
                i = end + 2
                continue
            if src[i] == "<":
                depth += 1
            elif src[i] == ">":
                depth -= 1
                if depth == 0:
                    i += 1
                    break
            i += 1
        if depth != 0:
            raise ValueError(f"unterminated generic parameters in enum {name}")
        i = skip_ws_comments(src, i)

    if i >= len(src) or src[i] != "{":
        raise ValueError(f"expected '{{' after enum {name}")
    i += 1

    variants: list[str] = []
    while True:
        i = skip_ws_comments(src, i)
        if i >= len(src):
            raise ValueError(f"unterminated enum {name}")
        ch = src[i]
        if ch == "}":
            i += 1
            break
        if ch == ",":
            i += 1
            continue
        variant, i = read_ident(src, i)
        variants.append(variant)
        i = skip_ws_comments(src, i)
        # Skip tuple or struct variant payloads.
        if i < len(src) and src[i] == "(":
            i = skip_balanced(src, i, "(", ")")
        elif i < len(src) and src[i] == "{":
            i = skip_balanced(src, i, "{", "}")

    if not variants:
        raise ValueError(f"enum {name} has no variants")
    return name, variants, i


def parse_prelude_enums(src: str) -> list[tuple[str, list[str]]]:
    enums: list[tuple[str, list[str]]] = []
    i = 0
    n = len(src)
    while True:
        i = skip_ws_comments(src, i)
        if i >= n:
            break
        ch = src[i]
        if ch in ("'", '"', "`"):
            i = skip_string(src, i)
            continue
        if ch == "{":
            i = skip_balanced(src, i, "{", "}")
            continue
        if (
            src.startswith("enum", i)
            and (i == 0 or not is_ident_continue(src[i - 1]))
            and (i + 4 >= n or not is_ident_continue(src[i + 4]))
        ):
            name, variants, i = parse_enum(src, i)
            enums.append((name, variants))
            continue
        i += 1
    if not enums:
        raise ValueError("no top-level enum declarations found in prelude")
    return enums


def generate_cpp(enums: list[tuple[str, list[str]]]) -> str:
    lines: list[str] = [
        "// This file is generated by tools/gen_prelude_enums.py. DO NOT EDIT BY HAND!",
        "",
        "// clang-format on",
        "",
        '#include "prelude_enums.h"',
        "",
        "namespace nari::prelude_enums {",
        "namespace {",
        "",
    ]
    for idx, (name, variants) in enumerate(enums):
        lines.append(f"constexpr std::string_view kEnum{idx}_{name}Variants[] = {{")
        for variant in variants:
            lines.append(f'    "{variant}",')
        lines.append("};")
        lines.append("")
    lines.append("constexpr EnumSpec kEnums[] = {")
    for idx, (name, variants) in enumerate(enums):
        lines.append(f'    {{"{name}", kEnum{idx}_{name}Variants, {len(variants)}}},')
    lines.append("};")
    lines.append("")
    lines.append("} // namespace")
    lines.append("")
    lines.append("const EnumSpec *all(size_t &count) {")
    lines.append("    count = sizeof(kEnums) / sizeof(kEnums[0]);")
    lines.append("    return kEnums;")
    lines.append("}")
    lines.append("")
    lines.append("} // namespace nari::prelude_enums")
    lines.append("")
    lines.append("// clang-format off")
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    argv = argv if argv is not None else sys.argv[1:]
    if len(argv) != 2:
        print("usage: gen_prelude_enums.py <prelude.nari> <output.cpp>", file=sys.stderr)
        return 2
    input_path, output_path = argv

    try:
        with open(input_path, "r", encoding="utf-8") as f:
            source = f.read()
    except OSError as error:
        print(f"error: cannot read {input_path}: {error}", file=sys.stderr)
        return 2

    try:
        enums = parse_prelude_enums(source)
    except ValueError as error:
        print(f"error: failed to parse {input_path}: {error}", file=sys.stderr)
        return 3

    cpp = generate_cpp(enums)
    outdir = os.path.dirname(output_path)
    if outdir and not os.path.exists(outdir):
        os.makedirs(outdir, exist_ok=True)
    with open(output_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(cpp)
    return 0


if __name__ == "__main__":
    sys.exit(main())
