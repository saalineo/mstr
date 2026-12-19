# Bounded Verification & Equivalence Checking Results

- **Generated (UTC):** 2026-12-19 09:19:15Z
- **Repository:** `/home/oxide/Desktop/mstr`

## 1. Tool Evaluation & Availability

| Tool | Status | Applicability to `mstr` (HEC / Bounded Verification) |
|---|---|---|
| `cbmc` | Not installed | Bounded C model checking (`--unwind 66`) over scalar/SWAR UTF-8, `casemap`, and SSO boundary harnesses (`cbmc_harness.c`); dynamic `tstate`/arena allocation and target SIMD intrinsics are excluded via extracted bounded kernels. |
| `alive-tv` (Alive2) | Not installed | Translation validation over loop-free/fixed-width LLVM IR (`alive2_kernels.c`: SWAR bit-hacks vs scalar loops, fused vs nested single-byte transforms); unbounded `while` loops and heap/arena calls are outside direct Alive2 scope. |
| `clang` / `opt` | Available (`/usr/bin/clang`) | Compiles and verifies LLVM IR (`-S -emit-llvm`, `opt -passes=verify`) and executes native SIMD (`AVX2`/`SSE2`) + scalar fallback differential verification suites. |
| `gcc` / `ctest` | Available (`/usr/bin/gcc`) | Executes `test_verify`, `test_verify_scalar`, `test_simd`, `test_simd_scalar`, and ASan+UBSan suites. |

## 2. Verification Boundaries & Reference Oracles

- **UTF-8 validation (`mstr_u8_valid`):** lengths `0..64` (exhaustive 1-byte `256`, exhaustive 2-byte `65536`, 2/3/4-byte boundary & surrogate placements across every offset `0..len`, and random streams at each length `0..64`) against independent RFC 3629 oracle `ref_u8_valid`.
- **UTF-8 counting (`mstr_u8_count`):** lengths `0..96` (`0..64` + `65..96` remainder) against independent Unicode Table 3-7 maximal-subpart oracle `ref_u8_count`, `mstr_u8_decode` loop, and `mstr_test_u8_count_scalar_`.
- **Trimming & case mapping (`trim_`, `casemap_`):** all 256 byte values at boundary lengths `{1, 8, 16, 22, 23, 32, 64}` plus unaligned offsets `0..31` across lengths `0..96` against independent `ref_trim_bounds` and `ref_case_byte`.
- **Substring search (`raw_find`):** haystack lengths `0..96` and needle lengths `0..40` on exact-size unpadded buffers against naive `ref_raw_find` and `mstr_test_raw_find_scalar_`.
- **SSO boundary (`MSTR_SSO_MAX == 22`):** lengths `0..25` across `mstr_from_n`, `mstr_upper`, `mstr_cat`, `mstr_slice`, and `mstr_trim_case_replace_all`.
- **SIMD remainder loops:** lengths `0..96` and offsets `0..31` covering 8B SWAR (`0..7`), 16B SSE2/NEON (`0..15`), 32B AVX2 (`0..31`), and 64B UTF-8 (`0..63`) tails.
- **Fused vs nested (`mstr_trim_case_replace_all`):** lengths `0..96` across all 3 `mstr_ascii_case` modes, 5 `(from, to)` pattern classes, nested calls, and `MSTR_PIPE`.

## 3. Executed Checks & Reproducible Commands

### Build & run `test_verify` + `test_verify_scalar` (`build`)
- **Command:** `ctest --test-dir build -R ^(verify|verify_scalar|simd|simd_scalar)$ --output-on-failure`
- **Exit code:** `0`
```text
Test project /home/oxide/Desktop/mstr/build
    Start 17: simd
1/4 Test #17: simd .............................   Passed    0.16 sec
    Start 18: simd_scalar
2/4 Test #18: simd_scalar ......................   Passed    0.17 sec
    Start 19: verify
3/4 Test #19: verify ...........................   Passed    0.03 sec
    Start 20: verify_scalar
4/4 Test #20: verify_scalar ....................   Passed    0.03 sec

100% tests passed out of 4

Total Test time (real) =   0.39 sec
```

### Direct run `./build/test_verify` (SIMD enabled)
- **Command:** `./build/test_verify`
- **Exit code:** `0`
```text
verify simd_enabled=1: 851052 checks, 0 failed
```

### Direct run `./build/test_verify_scalar` (portable SWAR/scalar)
- **Command:** `./build/test_verify_scalar`
- **Exit code:** `0`
```text
verify simd_enabled=0: 851052 checks, 0 failed
```

### ASan+UBSan verification (`build-asan`)
- **Command:** `ctest --test-dir build-asan -R ^(verify|verify_scalar|simd|simd_scalar)$ --output-on-failure`
- **Exit code:** `0`
```text
Test project /home/oxide/Desktop/mstr/build-asan
    Start 17: simd
1/4 Test #17: simd .............................   Passed    0.52 sec
    Start 18: simd_scalar
2/4 Test #18: simd_scalar ......................   Passed    0.57 sec
    Start 19: verify
3/4 Test #19: verify ...........................   Passed    0.10 sec
    Start 20: verify_scalar
4/4 Test #20: verify_scalar ....................   Passed    0.10 sec

100% tests passed out of 4

Total Test time (real) =   1.30 sec
```

### CBMC harness concrete self-test (`cbmc_harness.c`)
- **Command:** `gcc -std=c99 -Wall -Wextra -Wpedantic -Wconversion -Werror tests/verify/cbmc_harness.c -o /tmp/cbmc_harness && /tmp/cbmc_harness`
- **Exit code:** `0`
```text
passed
```

### CBMC bounded model check
- **Command:** `cbmc tests/verify/cbmc_harness.c --bounds-check --pointer-check --signed-overflow-check --unsigned-overflow-check --unwind 66 --unwinding-assertions`
- **Status:** SKIPPED (`cbmc` binary not installed in environment)

### LLVM IR emission & verification (`alive2_kernels.c`)
- **Commands:**
  - `clang -std=c99 -O0 -Xclang -disable-O0-optnone -S -emit-llvm tests/verify/alive2_kernels.c -o /tmp/alive2_O0.ll`
  - `clang -std=c99 -O2 -S -emit-llvm tests/verify/alive2_kernels.c -o /tmp/alive2_O2.ll`
  - `opt -passes=verify -disable-output /tmp/alive2_O2.ll`
- **Exit codes:** O0=`0`, O2=`0`, opt-verify=`0`
```text
LLVM IR emitted and verified cleanly
```

### Alive2 translation validation
- **Command:** `alive-tv /tmp/alive2_O0.ll /tmp/alive2_O2.ll`
- **Status:** SKIPPED (`alive-tv` binary not installed in environment)
