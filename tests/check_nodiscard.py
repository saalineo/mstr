#!/usr/bin/env python3
"""Verify MSTR_NODISCARD warns when return values are ignored, and that strict C99 compiles cleanly."""
import subprocess
import sys
import tempfile
from pathlib import Path


def compile_snippet(compiler: str, flags: list[str], inc: Path, src: str, ext: str) -> subprocess.CompletedProcess:
    with tempfile.TemporaryDirectory() as tmp:
        p = Path(tmp) / f"test.{ext}"
        p.write_text(src, encoding="utf-8")
        return subprocess.run(
            [compiler, *flags, f"-I{inc}", "-fsyntax-only", str(p)],
            capture_output=True,
            text=True,
        )


def expect_warns(compiler: str, flags: list[str], inc: Path, name: str, body: str, ext: str) -> None:
    hdr = '#include "mstr.hpp"\n' if ext == "cpp" else '#include "mstr.h"\n'
    src = f"{hdr}void test_fn(mstr_scope_t *sc, mstr_shared *sh, mstr s) {{\n{body}\n}}\n"
    res = compile_snippet(compiler, [*flags, "-Wall", "-Wextra", "-Wpedantic", "-Werror"], inc, src, ext)
    if res.returncode == 0:
        raise AssertionError(f"{name} ({ext}): expected compile warning/error for ignored result, but succeeded")
    if "unused" not in res.stderr and "nodiscard" not in res.stderr:
        raise AssertionError(f"{name} ({ext}): failed for unexpected reason:\n{res.stderr}")


def main() -> int:
    if len(sys.argv) != 4:
        print("usage: check_nodiscard.py <cc> <cxx> <source_dir>", file=sys.stderr)
        return 2

    cc, cxx, root = sys.argv[1], sys.argv[2], Path(sys.argv[3])
    inc = root / "include"

    c_cases = [
        ("mstr_promote", "    mstr_promote(sc, s);"),
        ("mstr_own", "    mstr_own(s);"),
        ("mstr_share", "    mstr_share(s);"),
        ("mstr_share_retain", "    mstr_share_retain(sh);"),
    ]
    for name, body in c_cases:
        expect_warns(cc, ["-std=c99"], inc, name, body, "c")

    cpp_cases = c_cases + [
        ("mstr::Scope::promote", "    (void)sc; (void)sh; mstr::Scope cpp_sc; cpp_sc.promote(s);"),
    ]
    for name, body in cpp_cases:
        expect_warns(cxx, ["-std=c++17"], inc, name, body, "cpp")

    # Strict C99 without GNU extensions must compile cleanly.
    strict_src = (
        '#include "mstr.h"\n'
        "int strict_ok(mstr_scope_t *sc, mstr_shared *sh, mstr s) {\n"
        "    mstr p = mstr_promote(sc, s);\n"
        "    mstr_box b = mstr_own(p);\n"
        "    mstr_shared *s1 = mstr_share(p);\n"
        "    mstr_shared *s2 = mstr_share_retain(sh);\n"
        "    mstr_box_free(&b);\n"
        "    mstr_share_release(s1);\n"
        "    mstr_share_release(s2);\n"
        "    return 0;\n"
        "}\n"
    )
    res = compile_snippet(
        cc, ["-std=c99", "-DMSTR_NO_GNU_EXT", "-Wall", "-Wextra", "-Wpedantic", "-Wconversion", "-Werror"],
        inc, strict_src, "c",
    )
    if res.returncode != 0:
        raise AssertionError(f"strict C99 (-DMSTR_NO_GNU_EXT) failed:\n{res.stderr}")

    print(f"nodiscard: {len(c_cases) + len(cpp_cases) + 1} compile checks passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
