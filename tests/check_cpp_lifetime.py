#!/usr/bin/env python3
"""Verify [[clang::lifetimebound]] catches dangling C++ uses without false positives."""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def compile_cpp(compiler: str, inc: Path, src: str) -> subprocess.CompletedProcess:
    with tempfile.TemporaryDirectory() as tmp:
        p = Path(tmp) / "test.cpp"
        p.write_text(src, encoding="utf-8")
        return subprocess.run(
            [compiler, "-std=c++17", "-Wall", "-Wextra", "-Wpedantic", "-Werror", f"-I{inc}", "-fsyntax-only", str(p)],
            capture_output=True,
            text=True,
        )


def supports_diag(compiler: str, inc: Path, canary: str) -> bool:
    r = compile_cpp(compiler, inc, canary)
    return r.returncode != 0 and ("dangling" in r.stderr or "return-stack-address" in r.stderr)


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: check_cpp_lifetime.py <cxx> <source_dir>", file=sys.stderr)
        return 2

    cxx, root = sys.argv[1], Path(sys.argv[2])
    inc = root / "include"

    # Positive test with configured C++ compiler (GCC or Clang)
    ok_src = (
        '#include "mstr.hpp"\n'
        "int ok_fn() {\n"
        '    mstr s = mstr::from("hello-world-sso");\n'
        "    std::string_view sv = s;\n"
        "    const char *p = s.data();\n"
        "    mstr::Box b(s);\n"
        "    mstr v = b.view();\n"
        "    return (int)(sv.size() + v.size() + (p != nullptr));\n"
        "}\n"
    )
    res = compile_cpp(cxx, inc, ok_src)
    if res.returncode != 0:
        raise AssertionError(f"positive C++ lifetime test failed under {cxx}:\n{res.stderr}")

    # Negative dangling tests under Clang (where [[clang::lifetimebound]] is active)
    clangxx = cxx if "clang" in Path(cxx).name else shutil.which("clang++")
    if clangxx:
        res = compile_cpp(clangxx, inc, ok_src)
        if res.returncode != 0:
            raise AssertionError(f"positive C++ lifetime test failed under {clangxx}:\n{res.stderr}")

        dangling_cases: dict[str, str] = {}
        if supports_diag(
            clangxx,
            inc,
            "#include <string_view>\n"
            "union C { unsigned char b[24]; operator std::string_view() const [[clang::lifetimebound]]; static C from(); };\n"
            "inline C::operator std::string_view() const [[clang::lifetimebound]] { return {}; }\n"
            "void f() { std::string_view sv = C::from(); (void)sv; }\n",
        ):
            dangling_cases["sv_from_temp_mstr"] = 'std::string_view sv = mstr::from("hello"); (void)sv;'
            dangling_cases["return_sv_local"] = (
                'auto f = []() -> std::string_view { mstr s = mstr::from("hello"); return s; }; (void)f;'
            )

        if supports_diag(
            clangxx,
            inc,
            "union C { unsigned char b[24]; const char *p() const [[clang::lifetimebound]]; static C from(); };\n"
            "inline const char *C::p() const [[clang::lifetimebound]] { return nullptr; }\n"
            "void f() { const char *q = C::from().p(); (void)q; }\n",
        ):
            dangling_cases["data_from_temp_mstr"] = 'const char *p = mstr::from("hello").data(); (void)p;'
            dangling_cases["return_data_local"] = (
                'auto f = []() -> const char * { mstr s = mstr::from("hello"); return s.data(); }; (void)f;'
            )

        if supports_diag(
            clangxx,
            inc,
            "struct V { unsigned char b[24]; };\n"
            "union C { unsigned char b[24]; V v() const [[clang::lifetimebound]]; };\n"
            "void f() { V x = C{}.v(); (void)x; }\n",
        ):
            dangling_cases["view_from_temp_box"] = 'mstr v = mstr::Box(mstr::from("hello")).view(); (void)v;'
            dangling_cases["return_view_local_box"] = (
                'auto f = []() -> mstr { mstr::Box b(mstr::from("hello")); return b.view(); }; (void)f;'
            )

        for name, body in dangling_cases.items():
            src = f'#include "mstr.hpp"\nvoid bad_fn() {{\n    {body}\n}}\n'
            r = compile_cpp(clangxx, inc, src)
            if r.returncode == 0:
                raise AssertionError(f"{name}: expected Clang lifetimebound diagnostic, but compiled cleanly")
        print(f"cpp_lifetime: {len(dangling_cases) + 2} checks passed (clang={clangxx})")
    else:
        print("cpp_lifetime: 1 positive check passed (clang++ not found)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
