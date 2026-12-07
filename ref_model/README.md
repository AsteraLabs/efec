# eFEC reference model

A software reference model of the eFEC flit protection described in the top-level
[README](../README.md). Use it to:

- **Encode:** compute the CRC bytes and ECC bytes of a flit;
- **Decode:** decode a received flit (corrected flit + status), with or without injected errors;
- **Check:** check the CRC bytes of a flit;
- **Golden model:** generate golden vectors for, and check results of, the RTL in this repository;
- **Trace:** follow each encode/decode stage step by step (`-v`).

There are two implementations with the same command line, input format and output, byte for byte:

| Implementation | Requirements |
|---|---|
| `python/efec_ref.py` | Python 3.8 or later, standard library only |
| `c/efec_ref.c` | any C99 compiler, standard library only |

The model supports exactly the modes of the top-level README:

| `-m` eFEC mode | t (bytes corrected) | Data | CRC bytes | ECC bytes |
|---|---|---|---|---|
| 0 (2'b00) | 3 | 0..241 | 242..249 (8) | 250..255 (6) |
| 1 (2'b01) | 4 | 0..241 | 242..247 (6) | 248..255 (8) |
| 2 (2'b1x) | 5 | 0..241 | 242..245 (4) | 246..255 (10) |

| `-c` CRC mode | Content of the CRC bytes |
|---|---|
| 0: CRC-8 only | `CRC8 0`, `CRC8 1`, ... in bytes 242, 243, ... |
| 1: CRC-8 + CRC-32 | CRC-32 in bytes 242..245, then `CRC8 4`, `CRC8 5`, ... from byte 246 (none for t=5) |

---

## 1. Quick start

```bash
cd ref_model
python3 python/efec_ref.py -h                       # help

# a 242-byte example payload 00 01 02 ... f1
P=$(python3 -c "print(bytes(range(242)).hex())")

# encode (eFEC mode 0, CRC mode 0) -> 256-byte flit
python3 python/efec_ref.py -m 0 -c 0 -s "E,$P"

# encode, inject 2 random byte errors, decode
python3 python/efec_ref.py -m 0 -c 0 -e 2 -s "E,$P"

# C version: build once, then the same commands with ./c/efec_ref
make -C c && ./c/efec_ref -m 0 -c 0 -s "E,$P"
```

## 2. Build and install

**Python:** no build needed. Optionally, `pip install .` (in `ref_model/`) installs an `efec_ref`
command.

**C:**
```bash
make -C c                # builds c/efec_ref   (make -C c CC=clang  works too)
make -C c test           # self tests for all eFEC/CRC modes
make -C c install        # installs ~/.local/bin/efec_ref_c   (PREFIX=/path to change)
```
On Windows, `cl /O2 c\efec_ref.c` (MSVC) or MinGW `gcc -O2 -o efec_ref.exe c/efec_ref.c` work.

## 3. Command line

```
efec_ref [-h] [-m {0,1,2}] [-c {0,1}] [-s STRING] [-v] [-r] [-e N]
         [--seed SEED] [--selftest N] [input]
```

| Option | Meaning |
|---|---|
| `-m`, `--efec-mode {0,1,2}` | eFEC mode: 0 = t=3, 1 = t=4, 2 = t=5 (default 0); 3 is accepted as 2 (2'b1x) |
| `-c`, `--crc-mode {0,1}` | CRC mode: 0 = CRC-8 only, 1 = CRC-8 + CRC-32 (default 0) |
| `input` | input file with one operation per line; `-` or omitted = stdin |
| `-s`, `--string STRING` | take the input from this string instead of a file; `;` separates lines |
| `-v`, `--verbose` | print the code parameters and every encode/decode stage as `# ...` lines |
| `-r`, `--reverse` | all hex strings, in and out, list the **last byte first** (RTL `%h` order) |
| `-e`, `--errors N` | inject N random byte errors (0..256) after encoding / before decoding |
| `--seed SEED` | seed for `-e` and `--selftest` (default 1); same seed = same errors |
| `--selftest N` | run N random encode → corrupt (0..t+1 errors) → decode checks |

**Exit codes:**

| Code | Meaning |
|---|---|
| 0 | all lines processed; an `UNCORRECTABLE` decode is a normal result |
| 1 | at least one malformed line (`<op>,ERROR,...`), or a self-test failure |
| 2 | bad command line, or the input file can't be read |

## 4. Input format

One operation per line: `<op>,<hex>`.

- **Byte order:** without `-r`, the first two hex digits are **flit byte 0**. With `-r`, they are
  the last byte (byte 255 of a flit, byte 241 of a payload).
- **Ignored:** case of the operation and the hex digits, an optional `0x` prefix, and spaces,
  tabs and `_` inside the hex.
- **Skipped lines:** blank lines and lines starting with `#`.

| Op | `<hex>` | What it does | RTL counterpart |
|---|---|---|---|
| `E` | 242 data bytes | adds the CRC bytes (per `-c`) and the ECC: full 256-byte flit | complete transmit path |
| `E` | k = 250 / 248 / 246 bytes (data + CRC bytes) | adds the ECC only | `rs256_t*_enc` (`din` = k bytes) |
| `D` | 256-byte received flit | decodes, then re-checks the CRC bytes of the result | `rs256_t*_dec` |
| `C` | k bytes (data + CRC bytes) | checks the CRC bytes only | CRC checkers |

## 5. Output format

| Line | Meaning |
|---|---|
| `E,<flit>` | the encoded 256-byte flit |
| `D,<status>,<n>,<crc>,<flit>` | decoder result (see below) |
| `C,<crc>,<computed CRC bytes>` | `PASS` / `FAIL`, and the CRC bytes computed from the data |
| `I,<N>,<pos:xor ...>,<flit>` | with `-e`: the injected errors (byte position : XOR value) and the corrupted flit; the `D,...` line for it follows |
| `<op>,ERROR,<message>` | the line could not be processed (wrong length, bad hex, unknown op) |

Fields of a `D` line:

| Field | Values |
|---|---|
| `status` | `NO_ERROR`: the flit is a valid codeword. `CORRECTED`: n bytes were corrected. `UNCORRECTABLE`: more errors than the code can correct were detected, and the flit is returned **unchanged**. |
| `n` | number of corrected bytes (0 unless `CORRECTED`) |
| `crc` | `PASS` / `FAIL`: the CRC bytes of the output flit recomputed from its data bytes 0..241 |
| `flit` | the corrected flit (or the received flit, if `UNCORRECTABLE`) |

## 6. Worked examples

These examples use the payload `P` = bytes `00 01 02 ... f1` from the quick start. Long hex
strings are shortened with `...`.

### 6.1 Encode

```
$ python3 python/efec_ref.py -m 0 -c 0 -s "E,$P"
E,000102...eff0f1 bce52c431bba5056 c7c563d9644c
                  └ bytes 242..249  └ bytes 250..255
                    CRC8 0..7         ECC
```
The tail (bytes 242..255) of the same payload in every mode:

| Mode | Bytes 242..255 |
|---|---|
| `-m 0 -c 0` | `bce52c431bba5056` CRC8 0..7 · `c7c563d9644c` ECC |
| `-m 0 -c 1` | `936d6ffa` CRC-32 · `1bba5056` CRC8 4..7 · `9cb8bb236213` ECC |
| `-m 1 -c 0` | `bce52c431bba` CRC8 0..5 · `4ad223f9de64f49a` ECC |
| `-m 1 -c 1` | `936d6ffa` CRC-32 · `1bba` CRC8 4..5 · `59d096caf46e9410` ECC |
| `-m 2 -c 0` | `bce52c43` CRC8 0..3 · `8df2140c1ba4a22ef794` ECC |
| `-m 2 -c 1` | `936d6ffa` CRC-32 · `c44bae555440e6b84b1f` ECC |

To run only the RS encoder (`rs256_t*_enc`), give the k data + CRC bytes; the model then adds only
the ECC:
```
$ F=$(python3 python/efec_ref.py -m 0 -s "E,$P" | cut -d, -f2)     # full flit
$ python3 python/efec_ref.py -m 0 -s "E,${F:0:500}"                 # first 250 bytes -> same flit
```

### 6.2 Decode with correctable errors

```
$ python3 python/efec_ref.py -m 0 -e 2 --seed 7 -s "D,$F"
I,2,25:d9 215:c7,000102...18c01a...d610d8...      <- bytes 25 and 215 corrupted
D,CORRECTED,2,PASS,000102...1819...d6d7...        <- both corrected, CRC bytes check
```

### 6.3 Decode with too many errors

```
$ python3 python/efec_ref.py -m 0 -e 5 --seed 7 -s "D,$F"
I,5,25:a6 47:68 82:76 215:6f 254:06,...
D,UNCORRECTABLE,0,FAIL,...                         <- the received flit, unchanged
```
With more than t errors, the decoder either reports `UNCORRECTABLE` or, rarely, decodes to another
codeword (`CORRECTED`, wrong data). The CRC bytes then usually show `FAIL`, which is how such
miscorrections are caught.

### 6.4 Check the CRC bytes only

```
$ python3 python/efec_ref.py -m 0 -s "C,${F:0:500}"     # data + CRC bytes of a good flit
C,PASS,bce52c431bba5056
$ B=${F:0:20}ff${F:22}                                   # change byte 10
$ python3 python/efec_ref.py -m 0 -s "C,${B:0:500}"
C,FAIL,3fe2ef409dd5203d                                  # CRC bytes computed from the changed data
```

### 6.5 Step-by-step trace

`-v` first describes the code (field, generator polynomials, flit layout), then prints every stage:
```
$ python3 python/efec_ref.py -m 0 -v -e 2 --seed 7 -s "D,$F"
#  [ERR] byte  25 ^= d9  (19 -> c0)
#  [ERR] byte 215 ^= c7  (d7 -> 10)
#  [1] Syndromes ...  S0=1e S1=cb S2=e1 S3=61 S4=19 S5=28
#  [3] Euclid ...     Lambda(x) = 25*x^2 + 5d*x + dc   (deg 2)   Omega(x) = 14*x + bb
#  [4] Chien search Lambda(X_p^-1) == 0: roots at positions [25, 215]
#  [5] Forney ...     p= 25  e=d9   p=215  e=c7
#  [6] Extension byte 255: e_255 = S0 ^ sum(e_p) = 00
#  [7] CORRECTED, 2 symbol(s); corrected word re-checked: all syndromes zero
#  [8] CRC check on bytes 0..241: computed bce52c431bba5056, received bce52c431bba5056 -> PASS
D,CORRECTED,2,PASS,...
```
These intermediate values (syndromes, Λ, Ω, error positions and values) can be compared with
internal signals of `rs256_t*_dec` when debugging.

### 6.6 Batch processing

Put one operation per line in a file:
```
# my_vectors.txt
E,<242-byte payload>
D,<256-byte received flit>
C,<k bytes>
```
```
$ python3 python/efec_ref.py -m 1 -c 1 my_vectors.txt > results.txt
$ ./c/efec_ref -m 1 -c 1 my_vectors.txt > results_c.txt      # identical output, faster
```
`tests/gen_vectors.py -m M -c C -n N [--seed S]` writes such a file with random payloads and
decode lines with 0..t+2 byte errors.

## 7. Using the model with the RTL

**Byte order.** The RTL packs a flit as `logic [255:0][7:0]` (byte i = `flit[i]`), so `%h`,
`$fscanf("%h")`, `$readmemh` and `$display` handle byte 255 first. Use `-r` to exchange hex
strings with a testbench in that order:
```
$ python3 python/efec_ref.py -m 0 -r -s "E,<payload, byte 241 first>"   # prints byte 255 first
```

**Signal mapping.**

| Model | RTL |
|---|---|
| `E,<k bytes>` → flit | `rs256_t*_enc`: `din` = bytes 0..k−1, `dout` = flit |
| `D,NO_ERROR,0` | `pm_no_error` |
| `D,CORRECTED,n` | `pm_<n>_error` (n = 1..t) |
| `D,UNCORRECTABLE,0` | `pm_fail` |
| `D` flit | `dout` of `rs256_t*_dec` |
| bytes 242..245 in CRC mode 1 | `crc_out` of `crc32_encoder` / `crc_in` of `crc32_checker` = `flit[245:242]` |

**Before and after the fix PRs.** The model describes the **intended** behaviour. Against the
current `main`, expect these differences until the open fix PRs are merged:

| Fix PR (branch) | Difference on `main` |
|---|---|
| `fix/dec-fifo-depth` | `dout` is wrong when flits arrive on consecutive cycles |
| `fix/dec-omega-degree-check` | rare frames with more than t errors are flagged `pm_<n>_error` instead of `pm_fail`, and some flag nothing |
| `fix/dec-raw-output-on-fail` | on `pm_fail`, `dout` is partially modified instead of the received flit |
| `fix/crc32-encoder-byte-order`, `fix/crc32-signature-placement` | CRC mode 1: the CRC-32 value and its placement in bytes 242..245 differ |

The RS encoder, and correctable decodes with at least one idle cycle between flits, already
match `main`.

## 8. Code definitions

**ECC.** An extended Reed-Solomon code over the composite field GF((2⁴)²) of `gf_func.sv`:
GF(2⁴) = x⁴+x+1, GF(2⁸) = GF(2⁴)[y]/(y²+y+0x9), α = 0x10.
- Bytes 0..254 form an RS(255, 256−2t) codeword with g(x) = ∏_{j=1}^{2t−1} (x + α^j). Byte p is
  the coefficient of x^(254−p).
- Byte 255 is the XOR of bytes 0..254. The minimum distance is 2t+1, so any t byte errors in the
  256 bytes are corrected, byte 255 included.
- **Decoder:** bounded-distance (Euclid, Chien, Forney). A correction is accepted only if the error
  locator Λ has degree 1..t with exactly that many distinct roots, deg Ω ≤ deg Λ, every error
  value is non-zero, and the corrected word is a codeword. Otherwise the result is
  `UNCORRECTABLE` and the received flit is returned unchanged.

**CRC-8 bytes.** The 8-byte PCIe flit CRC: a Reed-Solomon check over GF(2⁸) =
GF(2)[x]/(x⁸+x⁵+x³+x+1), α = 0x02, g(x) = ∏_{j=1}^{8} (x + α^j).
- With m(x) = Σ B_i·x^(241−i) over data bytes B_0..B_241, `CRC8 j` is the coefficient of x^j of
  m(x)·x⁸ mod g(x).
- eFEC modes 1 and 2 keep `CRC8 0..5` and `CRC8 0..3`.

**CRC-32.** P(x) = 0x1_741B8CD7 (Koopman 0xBA0DC66B), init 0, no final XOR.
- The bit stream is data bytes 0..241, bit 0 of each byte first; the first bit has the highest
  degree. R(x) = M(x)·x³² mod P(x).
- R follows the data in bytes 242..245, x³¹ first: byte 242+i bit j = coefficient of x^(31−8i−j).
- Bytes 0..245 are then a multiple of P(x), so every error burst of up to 32 bits is detected.
- Check value: R("123456789") = `AC1F3AA5`.

## 9. Tests

```bash
tests/run_tests.sh            # about a minute: known answers, Python/C equivalence, self tests
python3 tests/compat.py       # full Python/C parity suite (longer)
```

| Test | What it checks |
|---|---|
| Known answers | both models reproduce `vectors/m<M>_c<C>_out.txt` from `vectors/m<M>_c<C>_in.txt`, for all six mode pairs |
| Equivalence | Python and C give identical output, including `-v`, `-r` and `-e`, on random vectors in every mode |
| Parity (`compat.py`) | identical stdout, stderr and exit code on command-line and input edge cases |

The files in `vectors/` can also serve directly as golden vectors for RTL testbenches.
