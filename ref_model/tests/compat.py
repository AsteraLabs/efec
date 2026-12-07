#!/usr/bin/env python3
"""Python <-> C parity suite: every case must give byte-identical stdout, stderr and exit code.

Usage: compat.py [--quick]
"""
import os
import random
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
PY = [sys.executable, os.path.join(HERE, "..", "python", "efec_ref.py")]
C = [os.path.join(HERE, "..", "c", "efec_ref")]
sys.path.insert(0, os.path.join(HERE, "..", "python"))
import efec_ref as R  # noqa: E402

QUICK = "--quick" in sys.argv
TMP = tempfile.mkdtemp(prefix="efec_compat_")


def run(cmd, args, stdin=b""):
    p = subprocess.run(cmd + args, input=stdin, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return p.stdout, p.stderr, p.returncode


def fpath(name, data):
    p = os.path.join(TMP, name)
    with open(p, "wb") as f:
        f.write(data)
    return p


passed = failed = 0


def check(label, args, stdin=b""):
    global passed, failed
    a, b = run(PY, args, stdin), run(C, args, stdin)
    if a == b:
        passed += 1
        return a
    failed += 1
    print("MISMATCH [%s] args=%r" % (label, args))
    for what, x, y in zip(("stdout", "stderr", "rc"), a, b):
        if x != y:
            xs = x if isinstance(x, int) else x[:400]
            ys = y if isinstance(y, int) else y[:400]
            print("   %s\n     py: %r\n      c: %r" % (what, xs, ys))
    return a


# ---------------------------------------------------------------- sample data
rnd = random.Random(42)
sc3 = R.Scheme(0, 0)
pay = [rnd.randrange(256) for _ in range(242)]
PAYHEX = R.hexs(pay)
CW = R.fec_encode(sc3, pay + R.detection_bytes(sc3, pay))
CWHEX = R.hexs(CW)
bad = list(CW)
bad[5] ^= 0x33
bad[255] ^= 1
BADHEX = R.hexs(bad)

# ---------------------------------------------------------------- 1. command line
cli = [
    [], ["-h"], ["--help"], ["-vh"], ["-hx"], ["-x"], ["--bogus"], ["--bogus=1"], ["--=x"], ["--verbose=1"],
    ["-m"], ["-m", "4"], ["-m", "x"], ["-m", "+1"], ["-m", " 1"], ["-m", "1 "], ["-m", "-1"], ["-m", "-0"],
    ["-m", "01"], ["-m", "3"], ["-m1"], ["-m", "0", "-m", "2"], ["-mh"], ["--efec-mode=2"], ["--efec-mode", "1"],
    ["--efec-mode="], ["-c"], ["-c", "2"], ["-c", "foo"], ["-c1"], ["--crc-mode=1"], ["--crc-mode", "0"],
    ["--crc-mode="], ["-m2c1"], ["-m", "2", "-c", "1", "-v", "-s", "E," + PAYHEX],
    ["-e"], ["-e", "-1"], ["-e", "257"], ["-e", "256"], ["-e", "0"], ["-e", "-0"], ["-e", "1e3"],
    ["-e", "99999999999999999999"], ["--errors=3"], ["--seed"], ["--seed", "x"], ["--seed", ""], ["--seed=-1"],
    ["--seed", "18446744073709551617"], ["--seed", "-18446744073709551617"], ["--selftest", "-1"],
    ["--selftest", "2147483648"], ["--selftest", "abc"], ["--selftest", "0"], ["--selftest", "5"],
    ["--selftest=7", "-m", "2", "-c", "1"], ["--selftest", "4", "--seed", "123456789012345678901234567890"],
    ["-s"], ["-s", ""], ["-s", ";;"], ["-s", "E," + PAYHEX], ["-sE," + PAYHEX], ["-vs", "E," + PAYHEX],
    ["-rvs", "D," + BADHEX], ["-v", "-r", "-s", "D," + BADHEX], ["-s", "D," + BADHEX, "--", "-x"],
    ["-s", "D," + BADHEX, "extra1", "extra2"], ["/nonexistent/file"], [TMP], ["-"], ["--", "-"],
    ["-s", "E,00;D,11;X,22;e,%s;d,%s" % (PAYHEX, CWHEX)], ["-e", "3", "--seed", "9", "-s", "E," + PAYHEX],
    ["-s", "E," + PAYHEX, "-m"], ["-ve"], ["-ve", "2", "-s", "E," + PAYHEX], ["-\xe9"], ["--efec=1"], ["--crc", "1"],
    ["-z", "1"], ["--mode", "1"], ["--efecmode=1"],
]
for args in cli:
    check("cli", args, stdin=("E," + PAYHEX + "\n").encode())

# ---------------------------------------------------------------- 2. input text handling
lines_ok = ["E," + PAYHEX, "D," + BADHEX, "D," + CWHEX]
cases = {
    "lf": "\n".join(lines_ok) + "\n",
    "crlf": "\r\n".join(lines_ok) + "\r\n",
    "cr": "\r".join(lines_ok) + "\r",
    "mixed_no_final_nl": lines_ok[0] + "\r\n" + lines_ok[1] + "\r" + lines_ok[2],
    "blank_and_comments": "\n\n  # comment\n#x\n" + lines_ok[0] + "\n\n\n",
    "surrounding_ws": " \t" + lines_ok[0] + " \t\v\f\n",
    "inner_ws_underscore": "E, " + "_".join(PAYHEX[i:i + 8] for i in range(0, len(PAYHEX), 8)) + "\n",
    "inner_space_hex": "E," + " ".join(PAYHEX[i:i + 2] for i in range(0, len(PAYHEX), 2)) + "\n",
    "inner_tab": "E," + PAYHEX[:10] + "\t" + PAYHEX[10:] + "\n",
    "tab_then_underscore": "E," + PAYHEX + "\t_\n",
    "prefix_0x": "E,0x" + PAYHEX + "\nE,0X" + PAYHEX + "\nE, 0x " + PAYHEX + "\n",
    "upper_hex": "E," + PAYHEX.upper() + "\n",
    "lower_ops": "e," + PAYHEX + "\nd," + BADHEX + "\n",
    "op_ws": "  e  ," + PAYHEX + "\n",
    "unknown_op": "X," + PAYHEX + "\nEE," + PAYHEX + "\n,\n" + "Q" * 200 + ",00\n",
    "no_comma": "E\nD\nE" + PAYHEX + "\n",
    "empty_hex": "E,\nD,\n",
    "odd_hex": "E,abc\n",
    "bad_char": "E,12g4\nE,12,34\nE,1;2\n",
    "length_errors": "E,00\nE," + "00" * 243 + "\nD," + "00" * 255 + "\nD," + "00" * 257 + "\nD," + "00" * 5000 + "\n",
    "k_bytes_t3": "E," + "11" * 250 + "\n",
    "semicolon_in_file": "E," + PAYHEX + ";D," + CWHEX + "\n",
    "comment_after_ws": "   #E,zz\n",
    "check_lines": "C," + CWHEX[:500] + "\nC," + BADHEX[:500] + "\nc, " + CWHEX[:500] + "\nC,00\nC," + CWHEX + "\n",
}
for name, text in cases.items():
    p = fpath(name + ".txt", text.encode("latin-1"))
    for extra in ([], ["-v"], ["-r"], ["-e", "2"], ["-m", "2", "-c", "1"]):
        check("input:" + name, extra + [p])
    check("stdin:" + name, [], stdin=text.encode("latin-1"))
    check("stdin-dash:" + name, ["-"], stdin=text.encode("latin-1"))

# raw bytes that differ between C and naive Python handling
binary = {
    "latin1_chars": b"E,12\xe94\nE\xe9," + PAYHEX.encode() + b"\n\xa0E," + PAYHEX.encode() + b"\n",
    "nel_vt_ff_bytes": b"E," + PAYHEX.encode() + b"\x85\nE,\x0b" + PAYHEX.encode() + b"\x0c\n",
    "unicode_sep": "E,12\u2028".encode("utf-8") + b"\nE,\x1c00\n",
    "control_chars": b"E,\x01\x02\nE,\x7f\n",
    "nul_byte": b"E,00\x0000\n",
    "high_op": b"\xff\xfe,00\n",
}
for name, data in binary.items():
    p = fpath(name + ".bin", data)
    check("bytes:" + name, [p])
    check("bytes-stdin:" + name, [], stdin=data)

# ---------------------------------------------------------------- 3. bulk vectors, all schemes and options
n = 40 if QUICK else 400
for m in (0, 1, 2, 3):
    for crc in (0, 1):
        sc = R.Scheme(m, crc)
        t = sc.t
        rng = random.Random(m * 100 + crc)
        out = []
        for i in range(n):
            p = [rng.randrange(256) for _ in range(242)]
            cw = R.fec_encode(sc, p + R.detection_bytes(sc, p))
            out.append("E," + R.hexs(p))
            if i % 10 == 0:
                out.append("E," + R.hexs(cw[:sc.k]))
            rx = list(cw)
            for q in rng.sample(range(256), rng.randint(0, 2 * t + 6)):
                rx[q] ^= rng.randrange(1, 256)
            out.append("D," + R.hexs(rx))
            out.append("C," + R.hexs(rx[:sc.k]))
            if i % 25 == 0:                              # degenerate inputs
                out.append("D," + "00" * 256)
                out.append("D," + "ff" * 256)
                out.append("D," + "00" * 255 + "01")
                out.append("D," + "01" + "00" * 255)
        path = fpath("bulk_m%d_c%d.txt" % (m, crc), ("\n".join(out) + "\n").encode())
        for extra in ([], ["-v"], ["-r"], ["-e", str(t)], ["-e", str(t + 2), "--seed", "77", "-v"], ["-e", "256"],
                      ["-e", str(t + 1), "-v"], ["-r", "-v"]):
            check("bulk m=%d c=%d %s" % (m, crc, " ".join(extra)), ["-m", str(m), "-c", str(crc)] + extra + [path])
        check("selftest m=%d c=%d" % (m, crc), ["-m", str(m), "-c", str(crc), "--selftest", "50" if QUICK else "500",
                                                "--seed", str(t)])

print("compat: %d cases identical, %d mismatches" % (passed, failed))
sys.exit(1 if failed else 0)
