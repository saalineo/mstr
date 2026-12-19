#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 saalineo
"""Reproducible bounded verification runner & report generator."""

from __future__ import annotations

import datetime
import pathlib
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
OUT_MD = ROOT / "tests" / "verify" / "RESULTS.md"


def run_cmd(cmd: list[str], cwd: pathlib.Path = ROOT) -> tuple[int, str]:
    p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    out = (p.stdout + p.stderr).strip()
    return p.returncode, out


def main() -> int:
    tools = {
        name: shutil.which(name)
        for name in ("cmake", "ctest", "gcc", "clang", "opt", "cbmc", "alive-tv")
    }

    lines: list[str] = []
    lines.append("# Bounded Verification & Equivalence Checking Results\n")
    lines.append(f"- **Generated (UTC):** {datetime.datetime.now(datetime.timezone.utc).strftime('%Y-%m-%d %H:%M:%SZ')}")
    lines.append(f"- **Repository:** `{ROOT}`\n")

    lines.append("## 1. Tool Evaluation & Availability\n")
    lines.append("| Tool | Status | Applicability to `mstr` (HEC / Bounded Verification) |")
    lines.append("|---|---|---|")
    lines.append(
        f"| `cbmc` | {'Available (`' + tools['cbmc'] + '`)' if tools['cbmc'] else 'Not installed'} | "
        "Bounded C model checking (`--unwind 66`) over scalar/SWAR UTF-8, `casemap`, and SSO boundary harnesses (`cbmc_harness.c`); dynamic `tstate`/arena allocation and target SIMD intrinsics are excluded via extracted bounded kernels. |"
    )
    lines.append(
        f"| `alive-tv` (Alive2) | {'Available (`' + tools['alive-tv'] + '`)' if tools['alive-tv'] else 'Not installed'} | "
        "Translation validation over loop-free/fixed-width LLVM IR (`alive2_kernels.c`: SWAR bit-hacks vs scalar loops, fused vs nested single-byte transforms); unbounded `while` loops and heap/arena calls are outside direct Alive2 scope. |"
    )
    lines.append(
        f"| `clang` / `opt` | Available (`{tools['clang'] or 'missing'}`) | "
        "Compiles and verifies LLVM IR (`-S -emit-llvm`, `opt -passes=verify`) and executes native SIMD (`AVX2`/`SSE2`) + scalar fallback differential verification suites. |"
    )
    lines.append(
        f"| `gcc` / `ctest` | Available (`{tools['gcc'] or 'missing'}`) | "
        "Executes `test_verify`, `test_verify_scalar`, `test_simd`, `test_simd_scalar`, and ASan+UBSan suites. |\n"
    )

    lines.append("## 2. Verification Boundaries & Reference Oracles\n")
    lines.append("- **UTF-8 validation (`mstr_u8_valid`):** lengths `0..64` (exhaustive 1-byte `256`, exhaustive 2-byte `65536`, 2/3/4-byte boundary & surrogate placements across every offset `0..len`, and random streams at each length `0..64`) against independent RFC 3629 oracle `ref_u8_valid`.")
    lines.append("- **UTF-8 counting (`mstr_u8_count`):** lengths `0..96` (`0..64` + `65..96` remainder) against independent Unicode Table 3-7 maximal-subpart oracle `ref_u8_count`, `mstr_u8_decode` loop, and `mstr_test_u8_count_scalar_`.")
    lines.append("- **Trimming & case mapping (`trim_`, `casemap_`):** all 256 byte values at boundary lengths `{1, 8, 16, 22, 23, 32, 64}` plus unaligned offsets `0..31` across lengths `0..96` against independent `ref_trim_bounds` and `ref_case_byte`.")
    lines.append("- **Substring search (`raw_find`):** haystack lengths `0..96` and needle lengths `0..40` on exact-size unpadded buffers against naive `ref_raw_find` and `mstr_test_raw_find_scalar_`.")
    lines.append("- **SSO boundary (`MSTR_SSO_MAX == 22`):** lengths `0..25` across `mstr_from_n`, `mstr_upper`, `mstr_cat`, `mstr_slice`, and `mstr_trim_case_replace_all`.")
    lines.append("- **SIMD remainder loops:** lengths `0..96` and offsets `0..31` covering 8B SWAR (`0..7`), 16B SSE2/NEON (`0..15`), 32B AVX2 (`0..31`), and 64B UTF-8 (`0..63`) tails.")
    lines.append("- **Fused vs nested (`mstr_trim_case_replace_all`):** lengths `0..96` across all 3 `mstr_ascii_case` modes, 5 `(from, to)` pattern classes, nested calls, and `MSTR_PIPE`.\n")

    lines.append("## 3. Executed Checks & Reproducible Commands\n")
    overall_rc = 0

    checks: list[tuple[str, list[str], bool]] = [
        ("Build & run `test_verify` + `test_verify_scalar` (`build`)", ["ctest", "--test-dir", "build", "-R", "^(verify|verify_scalar|simd|simd_scalar)$", "--output-on-failure"], True),
        ("Direct run `./build/test_verify` (SIMD enabled)", ["./build/test_verify"], True),
        ("Direct run `./build/test_verify_scalar` (portable SWAR/scalar)", ["./build/test_verify_scalar"], True),
        ("ASan+UBSan verification (`build-asan`)", ["ctest", "--test-dir", "build-asan", "-R", "^(verify|verify_scalar|simd|simd_scalar)$", "--output-on-failure"], (ROOT / "build-asan").exists()),
    ]

    for title, cmd, enabled in checks:
        cmd_str = " ".join(cmd)
        if not enabled:
            lines.append(f"### {title}\n- **Command:** `{cmd_str}`\n- **Status:** SKIPPED (directory not configured)\n")
            continue
        rc, out = run_cmd(cmd)
        if rc != 0:
            overall_rc = 1
        lines.append(f"### {title}\n- **Command:** `{cmd_str}`\n- **Exit code:** `{rc}`\n```text\n{out}\n```\n")

    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = pathlib.Path(tmp)

        # Concrete sanity run of CBMC harness
        cbmc_bin = tmp_path / "cbmc_harness_concrete"
        rc_c, out_c = run_cmd(
            ["gcc", "-std=c99", "-Wall", "-Wextra", "-Wpedantic", "-Wconversion", "-Werror",
             str(ROOT / "tests/verify/cbmc_harness.c"), "-o", str(cbmc_bin)]
        )
        if rc_c == 0:
            rc_r, out_r = run_cmd([str(cbmc_bin)])
            rc_c = rc_r
            out_c = (out_c + "\n" + out_r).strip()
        if rc_c != 0:
            overall_rc = 1
        lines.append(
            "### CBMC harness concrete self-test (`cbmc_harness.c`)\n"
            "- **Command:** `gcc -std=c99 -Wall -Wextra -Wpedantic -Wconversion -Werror tests/verify/cbmc_harness.c -o /tmp/cbmc_harness && /tmp/cbmc_harness`\n"
            f"- **Exit code:** `{rc_c}`\n"
            f"```text\n{out_c or 'passed'}\n```\n"
        )

        # Formal CBMC run if installed
        cbmc_cmd = [
            "cbmc", "tests/verify/cbmc_harness.c",
            "--bounds-check", "--pointer-check", "--signed-overflow-check",
            "--unsigned-overflow-check", "--unwind", "66", "--unwinding-assertions",
        ]
        if tools["cbmc"]:
            rc_cbmc, out_cbmc = run_cmd(cbmc_cmd)
            if rc_cbmc != 0:
                overall_rc = 1
            lines.append(f"### CBMC bounded model check\n- **Command:** `{' '.join(cbmc_cmd)}`\n- **Exit code:** `{rc_cbmc}`\n```text\n{out_cbmc}\n```\n")
        else:
            lines.append(f"### CBMC bounded model check\n- **Command:** `{' '.join(cbmc_cmd)}`\n- **Status:** SKIPPED (`cbmc` binary not installed in environment)\n")

        # LLVM IR emission & verifier check for Alive2 kernels
        ll_o0 = tmp_path / "alive2_O0.ll"
        ll_o2 = tmp_path / "alive2_O2.ll"
        rc_ll0, out_ll0 = run_cmd(["clang", "-std=c99", "-O0", "-Xclang", "-disable-O0-optnone", "-S", "-emit-llvm", str(ROOT / "tests/verify/alive2_kernels.c"), "-o", str(ll_o0)])
        rc_ll2, out_ll2 = run_cmd(["clang", "-std=c99", "-O2", "-S", "-emit-llvm", str(ROOT / "tests/verify/alive2_kernels.c"), "-o", str(ll_o2)])
        rc_opt, out_opt = run_cmd(["opt", "-passes=verify", "-disable-output", str(ll_o2)]) if rc_ll2 == 0 else (rc_ll2, out_ll2)
        if rc_ll0 != 0 or rc_ll2 != 0 or rc_opt != 0:
            overall_rc = 1
        lines.append(
            "### LLVM IR emission & verification (`alive2_kernels.c`)\n"
            "- **Commands:**\n"
            "  - `clang -std=c99 -O0 -Xclang -disable-O0-optnone -S -emit-llvm tests/verify/alive2_kernels.c -o /tmp/alive2_O0.ll`\n"
            "  - `clang -std=c99 -O2 -S -emit-llvm tests/verify/alive2_kernels.c -o /tmp/alive2_O2.ll`\n"
            "  - `opt -passes=verify -disable-output /tmp/alive2_O2.ll`\n"
            f"- **Exit codes:** O0=`{rc_ll0}`, O2=`{rc_ll2}`, opt-verify=`{rc_opt}`\n"
            f"```text\n{(out_ll0 + out_ll2 + out_opt).strip() or 'LLVM IR emitted and verified cleanly'}\n```\n"
        )

        alive_cmd = ["alive-tv", "/tmp/alive2_O0.ll", "/tmp/alive2_O2.ll"]
        if tools["alive-tv"]:
            rc_al, out_al = run_cmd(["alive-tv", str(ll_o0), str(ll_o2)])
            if rc_al != 0:
                overall_rc = 1
            lines.append(f"### Alive2 translation validation\n- **Command:** `{' '.join(alive_cmd)}`\n- **Exit code:** `{rc_al}`\n```text\n{out_al}\n```\n")
        else:
            lines.append(f"### Alive2 translation validation\n- **Command:** `{' '.join(alive_cmd)}`\n- **Status:** SKIPPED (`alive-tv` binary not installed in environment)\n")

    OUT_MD.write_text("\n".join(lines))
    print(f"Wrote {OUT_MD} (rc={overall_rc})")
    return overall_rc


if __name__ == "__main__":
    sys.exit(main())
