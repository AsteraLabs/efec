#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
efec_ref.py - reference model of the eFEC flit protection described in README.md:
eFEC mode 0/1/2 (extended RS, t = 3/4/5) with CRC mode 0 (CRC-8) or 1 (CRC-8 + CRC-32).

Pure Python 3 (>= 3.8), standard library only.

Input : lines of the form  "E,<hex>", "D,<hex>" or "C,<hex>"
          E  encode.  <hex> = 242 payload bytes  -> CRC bytes + ECC are added
                      <hex> = k bytes (250/248/246) -> ECC only (CRC bytes supplied)
          D  decode.  <hex> = 256-byte received flit
          C  check the CRC bytes only.  <hex> = k bytes (payload + CRC bytes)
        The first two hex digits are symbol/byte 0 (flit byte 0).
Output: "E,<256-byte codeword hex>"
        "D,<status>,<n>,<detect>,<256-byte corrected codeword hex>"
          status = NO_ERROR | CORRECTED | UNCORRECTABLE, n = symbols corrected,
          detect = PASS | FAIL (CRC bytes re-checked on the decoder output)
With -e N, N random byte errors are injected: after encoding (E) or into the given
codeword (D).  An "I,<N>,<pos:xor ...>,<corrupted hex>" line is printed, followed by
the "D,..." result of decoding the corrupted codeword.
With -v, "# ..." lines describe the code and every encode/decode stage.
"""

import os
import re
import sys

# =============================================================================
# FEC field: GF(2^8) as the composite field GF((2^4)^2) used by gf_func.sv
#   GF(2^4): x^4 + x + 1;  GF(2^8) = GF(2^4)[y]/(y^2 + y + mu), mu = 0x9
#   byte = {a1[7:4], a0[3:0]} <-> a1*beta + a0.  Primitive element alpha = beta = 0x10.
# =============================================================================
MU = 0x9
ALPHA = 0x10


def gf4_mult(a, b):
    r = 0
    for i in range(4):
        if (b >> i) & 1:
            r ^= a
        a <<= 1
        if a & 0x10:
            a ^= 0x13
    return r


def gf8_mult_comp(a, b):
    """Literal port of gf8_mult_comp() (Karatsuba over GF(2^4))."""
    a1, a0, b1, b0 = a >> 4, a & 15, b >> 4, b & 15
    a0b0 = gf4_mult(a0, b0)
    a1b1 = gf4_mult(a1, b1)
    return ((gf4_mult(a1 ^ a0, b1 ^ b0) ^ a0b0) << 4) | (gf4_mult(a1b1, MU) ^ a0b0)


class GF:
    """GF(2^8) with log/antilog tables built from a multiply function and a generator."""

    def __init__(self, mult, gen, name):
        self.name = name
        self.exp = [0] * 510
        self.log = [0] * 256
        x = 1
        for i in range(255):
            self.exp[i] = x
            self.log[x] = i
            x = mult(x, gen)
        assert x == 1 and len(set(self.exp[:255])) == 255, "generator is not primitive"
        for i in range(255, 510):
            self.exp[i] = self.exp[i - 255]

    def mul(self, a, b):
        if a == 0 or b == 0:
            return 0
        return self.exp[self.log[a] + self.log[b]]

    def div(self, a, b):
        if b == 0:
            raise ZeroDivisionError
        if a == 0:
            return 0
        return self.exp[self.log[a] - self.log[b] + 255]

    def pow_a(self, e):
        return self.exp[e % 255]

    def apow(self, v):
        """Pretty 'a^k' form of a field element."""
        return "0" if v == 0 else "a^%d" % self.log[v]


def _gf_poly_mult(a, b, poly=0x12B):
    r = 0
    while b:
        if b & 1:
            r ^= a
        b >>= 1
        a <<= 1
        if a & 0x100:
            a ^= poly
    return r


GF_FEC = GF(gf8_mult_comp, ALPHA, "GF((2^4)^2), GF(2^4)=x^4+x+1, y^2+y+0x9, alpha=0x10")
# PCIe flit CRC (CRC-8 bytes) field: GF(2^8) = GF(2)[x]/(x^8+x^5+x^3+x+1), alpha = x = 0x02
GF_DET = GF(_gf_poly_mult, 0x02, "GF(2^8), p(x)=x^8+x^5+x^3+x+1 (0x12B), alpha=0x02")

# =============================================================================
# Polynomial helpers (coefficient lists, index = degree)
# =============================================================================


def poly_trim(p):
    p = list(p)
    while len(p) > 1 and p[-1] == 0:
        p.pop()
    return p


def poly_deg(p):
    p = poly_trim(p)
    return -1 if (len(p) == 1 and p[0] == 0) else len(p) - 1


def poly_mul(gf, a, b):
    r = [0] * (len(a) + len(b) - 1)
    for i, x in enumerate(a):
        if x:
            for j, y in enumerate(b):
                r[i + j] ^= gf.mul(x, y)
    return poly_trim(r)


def poly_add(a, b):
    n = max(len(a), len(b))
    return poly_trim([(a[i] if i < len(a) else 0) ^ (b[i] if i < len(b) else 0) for i in range(n)])


def poly_divmod(gf, a, b):
    a = poly_trim(a)
    db = poly_deg(b)
    q = [0] * max(1, len(a) - db)
    r = list(a)
    inv_lead = gf.div(1, b[db])
    for i in range(len(a) - 1, db - 1, -1):
        c = r[i]
        if c:
            f = gf.mul(c, inv_lead)
            q[i - db] = f
            for j in range(db + 1):
                r[i - db + j] ^= gf.mul(f, b[j])
    return poly_trim(q), poly_trim(r[:db] if db > 0 else [0])


def poly_eval(gf, p, x):
    r = 0
    for c in reversed(p):
        r = gf.mul(r, x) ^ c
    return r


def poly_str(gf, p, var="x", alpha_form=False):
    terms = []
    for d in range(len(p) - 1, -1, -1):
        c = p[d]
        if c == 0:
            continue
        cs = gf.apow(c) if alpha_form else "%02x" % c
        if d == 0:
            terms.append(cs)
        elif alpha_form and c == 1:
            terms.append(var if d == 1 else "%s^%d" % (var, d))
        else:
            terms.append("%s*%s" % (cs, var) if d == 1 else "%s*%s^%d" % (cs, var, d))
    return " + ".join(terms) if terms else "0"


def gen_poly(gf, first, count):
    """prod_{j=first}^{first+count-1} (x + alpha^j)"""
    g = [1]
    for j in range(first, first + count):
        g = poly_mul(gf, g, [gf.pow_a(j), 1])
    return g


def lfsr_remainder(gf, g, msg):
    """Systematic remainder of m(x)*x^r mod g(x); msg[0] is the highest-degree coeff.
    Returns r bytes, highest-degree first (coeff of x^(r-1) ... x^0)."""
    r = len(g) - 1
    reg = [0] * r
    for b in msg:
        fb = b ^ reg[0]
        reg = reg[1:] + [0]
        if fb:
            for j in range(r):
                reg[j] ^= gf.mul(fb, g[r - 1 - j])
    return reg


# =============================================================================
# Scheme parameters (README flit format)
# =============================================================================
N = 256
PAYLOAD = 242
EFEC_T = {0: 3, 1: 4, 2: 5, 3: 5}     # eFEC mode 2'b00 / 2'b01 / 2'b1x -> t
DET_LEN = {3: 8, 4: 6, 5: 4}          # CRC bytes between payload and ECC


class Scheme:
    def __init__(self, efec_mode, crc_mode):
        self.efec_mode = efec_mode
        self.crc_mode = crc_mode           # 0: CRC-8 only, 1: CRC-8 + CRC-32
        t = self.t = EFEC_T[efec_mode]
        self.k = N - 2 * t                 # FEC data bytes (payload + CRC bytes)
        self.nsyn = 2 * t                  # syndromes S0..S(2t-1)
        self.det_len = DET_LEN[t]
        # FEC: RS(255, 256-2t) with roots alpha^1..alpha^(2t-1), extended by byte 255
        self.g_fec = gen_poly(GF_FEC, 1, 2 * t - 1)
        # CRC-8 bytes: the 8-byte PCIe flit CRC, g(x) = prod_{j=1}^{8} (x + alpha^j)
        self.g_det = gen_poly(GF_DET, 1, 8)
        # Locator of codeword position p (0..254): X_p = alpha^(254-p)
        self.H = [[(GF_FEC.pow_a(y * (254 - p)) if p < 255 else (1 if y == 0 else 0))
                   for p in range(N)] for y in range(self.nsyn)]


# =============================================================================
# CRC-32 (crc32_encoder_par.sv / crc32_checker_par.sv)
#   P(x) = 0x1_741B8CD7 (Koopman 0xBA0DC66B), init 0, xorout 0, non-reflected.
#   Bit stream: flit bytes 0..241, each byte bit 0 first.  The 32-bit signature
#   follows the data in bytes 242..245, x^31 first (byte 242 bit 0).
# =============================================================================
CRC32_POLY = 0x741B8CD7


def crc32_koopman(payload):
    """R = M(x)*x^32 mod P over bytes 0..241, LSB of each byte first, init 0, no final XOR."""
    crc = 0
    for b in payload:
        for i in range(8):
            fb = ((crc >> 31) ^ (b >> i)) & 1
            crc = (crc << 1) & 0xFFFFFFFF
            if fb:
                crc ^= CRC32_POLY
    return crc


def crc32_field(crc):
    """The 4 flit bytes 242..245 holding the signature.  The flit bit stream (bytes in order,
    LSB first) continues with x^31 .. x^0, so bytes 0..245 are a multiple of P(x):
    byte 242+i bit j = coeff of x^(31-8i-j)."""
    return [sum(((crc >> (31 - 8 * i - j)) & 1) << j for j in range(8)) for i in range(4)]


def crc8_bytes(sc, payload):
    """The 8-byte PCIe flit CRC of the payload: CRC8 byte j = coeff of x^j of
    m(x)*x^8 mod g(x), m(x) = sum_{i=0}^{241} B_i*x^(241-i).  CRC8 byte j goes to flit byte 242+j."""
    return lfsr_remainder(GF_DET, sc.g_det, payload)[::-1]


def detection_bytes(sc, payload, log=None):
    """CRC bytes 242..(k-1) for the given 242-byte payload (README flit format)."""
    crc8 = crc8_bytes(sc, payload)
    if log:
        log("  [CRC] CRC-8 bytes 0..7 (8-byte flit CRC, coeff of x^0..x^7) = %s" % hexs(crc8))
    if sc.crc_mode == 0:
        if log:
            log("  [CRC] CRC mode 0: bytes 242..%d = CRC8 0..%d" % (241 + sc.det_len, sc.det_len - 1))
        return crc8[:sc.det_len]
    crc = crc32_koopman(payload)
    crc_b = crc32_field(crc)
    if log:
        log("  [CRC] CRC mode 1: CRC-32 = 0x%08x -> bytes 242..245 = %s (x^31 first: byte 242 bit 0)"
            % (crc, hexs(crc_b)))
        if sc.det_len > 4:
            log("  [CRC] bytes 246..%d = CRC8 4..%d" % (241 + sc.det_len, sc.det_len - 1))
    return crc_b + crc8[4:sc.det_len]


# =============================================================================
# FEC encoder (== p_gen_t{3,4,5}: unique solution of H*c = 0)
# =============================================================================


def fec_encode(sc, data, log=None):
    assert len(data) == sc.k
    par = lfsr_remainder(GF_FEC, sc.g_fec, data)        # bytes k..254
    cw = list(data) + par
    ext = 0
    for b in cw:
        ext ^= b
    cw.append(ext)                                       # byte 255 = overall parity
    if log:
        log("  [FEC] c(x) = sum_{p=0}^{254} c_p*x^(254-p); parity = m(x)*x^%d mod g(x)" % (2 * sc.t - 1))
        log("  [FEC] parity bytes %d..254 = %s" % (sc.k, hexs(par)))
        log("  [FEC] byte 255 (overall parity) = XOR(c_0..c_254) = %02x" % ext)
    return cw


# =============================================================================
# FEC decoder (rs256_t{3,4,5}_dec with the decoder fixes applied)
# =============================================================================


class DecodeResult:
    pass


def euclid_key_equation(sc, S, log=None):
    """Sugiyama: Lambda(x)*S(x) = Omega(x) mod x^(2t), deg Omega < t."""
    gf, t = GF_FEC, sc.t
    r_prev, r = [0] * (2 * t) + [1], poly_trim(S)
    u_prev, u = [0], [1]
    it = 0
    while poly_deg(r) >= t:
        it += 1
        q, rem = poly_divmod(gf, r_prev, r)
        r_prev, r = r, rem
        u_prev, u = u, poly_add(u_prev, poly_mul(gf, q, u))
        if log:
            log("    iter %d: q(x) = %s | r(x) = %s | Lambda(x) = %s"
                % (it, poly_str(gf, q), poly_str(gf, r), poly_str(gf, u)))
    if log and it == 0:
        log("    deg S(x) < t: no Euclid iteration needed")
    return u, r


def syndromes(sc, c):
    gf = GF_FEC
    out = []
    for y in range(sc.nsyn):
        acc = 0
        for p in range(N):
            acc ^= gf.mul(c[p], sc.H[y][p])
        out.append(acc)
    return out


def fec_decode(sc, rx, log=None):
    gf, t = GF_FEC, sc.t
    res = DecodeResult()
    res.err = [0] * N
    res.fail = False
    res.count = 0

    # ---- Stage 1: syndromes --------------------------------------------------
    S = syndromes(sc, rx)
    if log:
        log("  [1] Syndromes S_j = sum_p r_p*X_p^j (X_p = a^(254-p); S_0 also adds r_255):")
        log("      " + " ".join("S%d=%02x" % (j, s) for j, s in enumerate(S)))

    # ---- Stage 2: classification ---------------------------------------------
    if not any(S):
        res.status = "NO_ERROR"
        if log:
            log("  [2] All syndromes zero -> valid codeword, nothing to correct")
        res.out = list(rx)
        return res
    if not any(S[1:]):
        res.err[255] = S[0]
        res.status, res.count = "CORRECTED", 1
        if log:
            log("  [2] S1..S%d = 0, S0 != 0 -> only byte 255 (extension symbol) is wrong" % (sc.nsyn - 1))
            log("      e_255 = S0 = %02x" % S[0])
        res.out = [a ^ b for a, b in zip(rx, res.err)]
        return res
    if log:
        log("  [2] Non-zero syndromes -> solve key equation")

    # ---- Stage 3: key equation -----------------------------------------------
    if log:
        log("  [3] Euclid on x^%d and S(x) = %s" % (2 * t, poly_str(gf, poly_trim(S))))
    lam, omg = euclid_key_equation(sc, S, log)
    lam_deg = poly_deg(lam)
    if log:
        log("      Lambda(x) = %s   (deg %d)" % (poly_str(gf, lam), lam_deg))
        log("      Omega(x)  = %s" % poly_str(gf, omg))

    # ---- Stage 4: Chien search over positions 0..254 -------------------------
    lam_odd = [c if (d & 1) else 0 for d, c in enumerate(lam)]   # = x*Lambda'(x)
    roots = []
    for p in range(255):
        xinv = gf.pow_a(p + 1)                     # X_p^-1 = a^-(254-p)
        if poly_eval(gf, lam, xinv) == 0:
            roots.append(p)
    if log:
        log("  [4] Chien search Lambda(X_p^-1) == 0: roots at positions %s (%d found, deg Lambda = %d)"
            % (roots, len(roots), lam_deg))

    # ---- Stage 5: Forney -----------------------------------------------------
    if log and roots:
        log("  [5] Forney e_p = Omega(X_p^-1) / (X_p^-1 * Lambda'(X_p^-1)):")
    for p in roots:
        xinv = gf.pow_a(p + 1)
        num, den = poly_eval(gf, omg, xinv), poly_eval(gf, lam_odd, xinv)
        e = gf.div(num, den) if den else 0          # den = 0 only at a repeated root (rejected below)
        res.err[p] = e
        if log:
            log("      p=%3d  e=%02x  (%02x -> %02x)" % (p, e, rx[p], rx[p] ^ e))

    # ---- Stage 6: extension symbol -------------------------------------------
    e255 = S[0]
    for p in roots:
        e255 ^= res.err[p]
    res.err[255] = e255
    if log:
        log("  [6] Extension byte 255: e_255 = S0 ^ sum(e_p) = %02x%s"
            % (e255, "  (byte 255 corrected)" if e255 else ""))

    # ---- Stage 7: accept or reject ------------------------------------------
    omg_deg = poly_deg(omg)
    # Bounded-distance decoding: accept only a consistent error pattern of weight <= t
    # whose correction yields a codeword.
    why = None
    if lam_deg <= 0:
        why = "deg Lambda = 0 (no error locator)"
    elif len(roots) != lam_deg:
        why = "deg Lambda (%d) != number of roots (%d)" % (lam_deg, len(roots))
    elif omg_deg > lam_deg:
        why = "deg Omega (%d) > deg Lambda (%d)" % (omg_deg, lam_deg)
    elif any(res.err[p] == 0 for p in roots):
        why = "zero error value at a Chien root"
    else:
        out = [a ^ b for a, b in zip(rx, res.err)]
        weight = sum(1 for e in res.err if e)
        if weight > t:
            why = "%d corrections > t = %d" % (weight, t)
        elif any(syndromes(sc, out)):
            why = "corrected word is not a codeword"
    if why:
        res.fail, res.status, res.count = True, "UNCORRECTABLE", 0
        res.err = [0] * N
        res.out = list(rx)
        if log:
            log("  [7] %s -> UNCORRECTABLE (output = received flit)" % why)
        return res
    res.status, res.count, res.out = "CORRECTED", weight, out
    if log:
        log("  [7] CORRECTED, %d symbol(s); corrected word re-checked: all syndromes zero" % res.count)
    return res


# =============================================================================
# Line processing
# =============================================================================


def hexs(b):
    return "".join("%02x" % x for x in b)


REVERSE = False      # -r: hex strings list byte 255 (last symbol) first, like RTL %h


def cwhex(b):
    """Codeword/payload hex in the user-selected byte order."""
    return hexs(b[::-1] if REVERSE else b)


WS = " \t\n\v\f\r"     # C isspace() set; text is latin-1 so every byte maps to one char


def ws_strip(s):
    return s.strip(WS)


def ascii_upper(s):
    return "".join(chr(ord(c) - 32) if "a" <= c <= "z" else c for c in s)


def char_repr(ch):
    return ch if 0x21 <= ord(ch) <= 0x7E else "\\x%02x" % ord(ch)


def parse_hex(s):
    s = ws_strip(s).replace("_", "").replace(" ", "")
    if s[:2] in ("0x", "0X"):
        s = s[2:]
    for i, ch in enumerate(s):
        if ch not in "0123456789abcdefABCDEF":
            raise ValueError("invalid hex digit '%s' at position %d" % (char_repr(ch), i))
    if len(s) % 2:
        raise ValueError("odd number of hex digits")
    return list(bytes.fromhex(s))


def describe_scheme(sc, out):
    gf = GF_FEC
    out("# ==========================================================================")
    out("# eFEC mode %d (t=%d), CRC mode %d: extended RS(256,%d) over %s"
        % (sc.efec_mode, sc.t, sc.crc_mode, sc.k, gf.name))
    out("#   flit bytes 0..241 data | %d..%d CRC | %d..255 ECC" % (PAYLOAD, sc.k - 1, sc.k))
    out("#   FEC generator g(x) = prod_{j=1}^{%d} (x + a^j)" % (2 * sc.t - 1))
    out("#     = %s" % poly_str(gf, sc.g_fec, alpha_form=True))
    out("#     = %s   (hex)" % poly_str(gf, sc.g_fec))
    out("#   codeword: c_p = coeff of x^(254-p) for p=0..254, c_255 = XOR(c_0..c_254)")
    out("#   parity-check: H[j][p] = X_p^j, X_p = a^(254-p); H[j][255] = (j==0); j = 0..%d"
        % (sc.nsyn - 1))
    out("#   d_min = %d -> corrects up to %d symbol errors anywhere in 256 bytes" % (2 * sc.t + 1, sc.t))
    out("#   CRC-8 bytes = 8-byte PCIe flit CRC over %s:" % GF_DET.name)
    out("#     g(x) = prod_{j=1}^{8} (x + a^j) = %s" % poly_str(GF_DET, sc.g_det, alpha_form=True))
    out("#     CRC8 j = coeff of x^j of m(x)*x^8 mod g(x), m(x) = sum_{i=0}^{241} B_i*x^(241-i)")
    if sc.crc_mode == 0:
        out("#   CRC mode 0: bytes 242..%d = CRC8 0..%d" % (241 + sc.det_len, sc.det_len - 1))
    else:
        out("#   CRC mode 1: bytes 242..245 = CRC-32%s"
            % ("; bytes 246..%d = CRC8 4..%d" % (241 + sc.det_len, sc.det_len - 1) if sc.det_len > 4 else ""))
        out("#   CRC-32: P(x)=0x1%08X (Koopman 0xBA0DC66B), init 0, xorout 0; R = M(x)*x^32 mod P(x),"
            % CRC32_POLY)
        out("#     M = bytes 0..241 LSB of each byte first; R follows the data in bytes 242..245, x^31")
        out("#     first (byte 242 bit 0 = x^31), so bytes 0..245 are a multiple of P(x)")
    out("# ==========================================================================")


class Rng:
    """splitmix64 - identical sequence in the C model (efec_ref.c)."""
    M = (1 << 64) - 1

    def __init__(self, seed):
        self.s = seed & self.M

    def next(self):
        self.s = (self.s + 0x9E3779B97F4A7C15) & self.M
        z = self.s
        z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & self.M
        z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & self.M
        return z ^ (z >> 31)


def inject_errors(cw, nerr, rng):
    """XOR non-zero random values into nerr distinct random byte positions."""
    perm = list(range(N))
    for i in range(nerr):                          # partial Fisher-Yates
        j = i + rng.next() % (N - i)
        perm[i], perm[j] = perm[j], perm[i]
    errs = [(p, 1 + rng.next() % 255) for p in sorted(perm[:nerr])]
    rx = list(cw)
    for p, v in errs:
        rx[p] ^= v
    return rx, errs


def decode_and_report(sc, data, out, log):
    res = fec_decode(sc, data, log)
    exp = detection_bytes(sc, res.out[:PAYLOAD])
    ok = exp == res.out[PAYLOAD:sc.k]
    if log:
        log("  [8] CRC check on bytes 0..241: computed %s, received %s -> %s"
            % (hexs(exp), hexs(res.out[PAYLOAD:sc.k]), "PASS" if ok else "FAIL"))
    out("D,%s,%d,%s,%s" % (res.status, res.count, "PASS" if ok else "FAIL", cwhex(res.out)))
    return res


def inject_and_decode(sc, cw, lineno, out, log, inj):
    nerr, rng = inj
    rx, errs = inject_errors(cw, nerr, rng)
    if log:
        out("# ---- line %d: INJECT %d error(s) ----" % (lineno, nerr))
        for p, v in errs:
            log("  [ERR] byte %3d ^= %02x  (%02x -> %02x)" % (p, v, cw[p], rx[p]))
    out("I,%d,%s,%s" % (nerr, " ".join("%d:%02x" % e for e in errs), cwhex(rx)))
    if log:
        out("# ---- line %d: DECODE ----" % lineno)
    res = decode_and_report(sc, rx, out, log)
    if log:
        log("  [9] Decoder output %s the original codeword"
            % ("matches" if res.out == list(cw) else "DOES NOT match"))


def process_line(sc, line, lineno, out, verbose, inj=None):
    line = ws_strip(line)
    if not line or line.startswith("#"):
        return True
    op, _, hx = line.partition(",")
    op = ascii_upper(ws_strip(op))
    log = (lambda s: out("#" + s)) if verbose else None
    try:
        data = parse_hex(hx)
        if REVERSE:
            data = data[::-1]
    except ValueError as e:
        out("%s,ERROR,line %d: %s" % (op, lineno, e))
        return False
    if op == "E":
        if verbose:
            out("# ---- line %d: ENCODE (%d bytes in) ----" % (lineno, len(data)))
        if len(data) == PAYLOAD:
            msg = data + detection_bytes(sc, data, log)
        elif len(data) == sc.k:
            msg = data
            if log:
                log("  [CRC] %d-byte input: CRC bytes taken from input" % sc.k)
        else:
            out("E,ERROR,line %d: expected %d or %d bytes, got %d" % (lineno, PAYLOAD, sc.k, len(data)))
            return False
        cw = fec_encode(sc, msg, log)
        out("E," + cwhex(cw))
        if inj:
            inject_and_decode(sc, cw, lineno, out, log, inj)
        return True
    if op == "D":
        if len(data) != N:
            out("D,ERROR,line %d: expected %d bytes, got %d" % (lineno, N, len(data)))
            return False
        if inj:
            inject_and_decode(sc, data, lineno, out, log, inj)
            return True
        if verbose:
            out("# ---- line %d: DECODE ----" % lineno)
        decode_and_report(sc, data, out, log)
        return True
    if op == "C":
        if len(data) != sc.k:
            out("C,ERROR,line %d: expected %d bytes, got %d" % (lineno, sc.k, len(data)))
            return False
        if verbose:
            out("# ---- line %d: CHECK CRC bytes ----" % lineno)
        exp = detection_bytes(sc, data[:PAYLOAD], log)
        ok = exp == data[PAYLOAD:sc.k]
        if log:
            log("  [CRC] computed %s, received %s -> %s"
                % (hexs(exp), hexs(data[PAYLOAD:sc.k]), "PASS" if ok else "FAIL"))
        out("C,%s,%s" % ("PASS" if ok else "FAIL", hexs(exp)))
        return True
    out("%s,ERROR,line %d: unknown operation (use E, D or C)" % (op, lineno))
    return False


def selftest(sc, n, seed, out):
    """Random encode -> inject 0..t+1 symbol errors -> decode (same vectors as the C model)."""
    rng = Rng(seed)
    bad = 0
    for i in range(n):
        payload = [rng.next() % 256 for _ in range(PAYLOAD)]
        cw = fec_encode(sc, payload + detection_bytes(sc, payload))
        if fec_decode(sc, cw).status != "NO_ERROR":
            out("selftest: encoder output is not a codeword")
            return False
        ne = rng.next() % (sc.t + 2)
        rx, _ = inject_errors(cw, ne, rng)
        res = fec_decode(sc, rx)
        if ne <= sc.t and (res.out != cw or res.count != ne):
            bad += 1
            out("selftest FAIL #%d: %d errors not corrected" % (i, ne))
    out("selftest eFEC mode %d (t=%d) CRC mode %d: %d vectors, %d failures"
        % (sc.efec_mode, sc.t, sc.crc_mode, n, bad))
    return bad == 0


PROG = "efec_ref"
HELP = """\
usage: efec_ref [-h] [-m {0,1,2}] [-c {0,1}] [-s STRING] [-v] [-r] [-e N]
                [--seed SEED] [--selftest N] [input]

eFEC reference model: eFEC mode 0/1/2 (t = 3/4/5) with CRC mode 0 or 1

  input                 input file ('-' or omitted = stdin)
  -h, --help            show this help and exit
  -m, --efec-mode {0,1,2}
                        eFEC mode: 0 = t=3, 1 = t=4, 2 = t=5 (2'b1x; 3 is
                        accepted as 2) (default 0)
  -c, --crc-mode {0,1}  CRC mode: 0 = CRC-8 only, 1 = CRC-8 + CRC-32 (default 0)
  -s, --string STRING   process this string instead of a file (';' separates lines)
  -v, --verbose         describe the code and every encode/decode stage
  -r, --reverse         hex strings list the last byte first (byte 255 / 241
                        first, RTL %h order)
  -e, --errors N        inject N random byte errors (0..256) after encoding /
                        before decoding
  --seed SEED           PRNG seed for -e and --selftest (default 1)
  --selftest N          run N random encode/corrupt/decode vectors
"""
INT_RE = re.compile(r"[+-]?[0-9]+\Z")
SHORT_FLAGS, SHORT_VALUES = "hvr", "mcse"
LONG_FLAGS = {"--help": "h", "--verbose": "v", "--reverse": "r"}
LONG_VALUES = {"--efec-mode": "m", "--crc-mode": "c", "--string": "s", "--errors": "e", "--seed": "seed",
               "--selftest": "selftest"}


class UsageError(Exception):
    pass


def parse_args(argv):
    """Hand-written parser, identical rules and messages to main() in efec_ref.c."""
    o = {"m": 0, "c": 0, "s": None, "v": False, "r": False, "e": None, "seed": 1,
         "selftest": None, "input": None, "help": False}

    def setval(key, name, val):
        if key == "m":
            if not INT_RE.match(val) or int(val) not in (0, 1, 2, 3):
                raise UsageError("--efec-mode must be 0, 1 or 2")
            o["m"] = int(val)
        elif key == "c":
            if not INT_RE.match(val) or int(val) not in (0, 1):
                raise UsageError("--crc-mode must be 0 or 1")
            o["c"] = int(val)
        elif key == "s":
            o["s"] = val
        elif key == "e":
            if not INT_RE.match(val) or not 0 <= int(val) <= N:
                raise UsageError("-e/--errors must be an integer in 0..%d" % N)
            o["e"] = int(val)
        elif key == "seed":
            if not INT_RE.match(val):
                raise UsageError("--seed must be an integer")
            o["seed"] = int(val) & Rng.M
        elif key == "selftest":
            if not INT_RE.match(val) or not 0 <= int(val) <= 2147483647:
                raise UsageError("--selftest must be an integer in 0..2147483647")
            o["selftest"] = int(val)

    def setflag(key):
        if key == "h":
            o["help"] = True
        else:
            o[key] = True

    i, only_pos = 0, False
    while i < len(argv):
        a = argv[i]
        i += 1
        if not only_pos and a == "--":
            only_pos = True
        elif not only_pos and a.startswith("--"):
            name, eq, val = a.partition("=")
            if name in LONG_FLAGS:
                if eq:
                    raise UsageError("option %s takes no value" % name)
                setflag(LONG_FLAGS[name])
            elif name in LONG_VALUES:
                if not eq:
                    if i >= len(argv):
                        raise UsageError("option %s requires a value" % name)
                    val = argv[i]
                    i += 1
                setval(LONG_VALUES[name], name, val)
            else:
                raise UsageError("unknown option %s" % name)
        elif not only_pos and len(a) > 1 and a[0] == "-":
            j = 1
            while j < len(a):
                ch = a[j]
                if ch in SHORT_FLAGS:
                    setflag(ch)
                    j += 1
                elif ch in SHORT_VALUES:
                    val = a[j + 1:]
                    if not val:
                        if i >= len(argv):
                            raise UsageError("option -%s requires a value" % ch)
                        val = argv[i]
                        i += 1
                    setval(ch, "-" + ch, val)
                    break
                else:
                    raise UsageError("unknown option -%s" % char_repr(ch))
        else:
            if o["input"] is not None:
                raise UsageError("unexpected argument '%s'" % a)
            o["input"] = a
        if o["help"]:
            break
    return o


def split_lines(text):
    lines = re.split(r"\r\n|\r|\n", text)
    if lines[-1] == "":
        lines.pop()
    return lines


def main(argv=None):
    if argv is None:   # byte-transparent view of the command line (matches C's char**)
        argv = [os.fsencode(a).decode("latin-1") for a in sys.argv[1:]]
    wr = sys.stdout.buffer.write

    def out(s):
        wr((s + "\n").encode("latin-1"))

    def err(msg):
        sys.stdout.flush()
        sys.stderr.buffer.write(("%s: %s\n" % (PROG, msg)).encode("latin-1"))

    try:
        a = parse_args(argv)
    except UsageError as e:
        err(str(e))
        sys.stderr.buffer.write(b"Try 'efec_ref --help' for more information.\n")
        return 2
    if a["help"]:
        wr(HELP.encode("latin-1"))
        return 0
    sc = Scheme(a["m"], a["c"])
    global REVERSE
    REVERSE = a["r"]

    if a["selftest"] is not None:
        return 0 if selftest(sc, a["selftest"], a["seed"], out) else 1

    if a["s"] is not None:
        text = a["s"].replace(";", "\n")
    else:
        try:
            if a["input"] is not None and a["input"] != "-":
                with open(os.fsencode(a["input"].encode("latin-1")), "rb") as f:
                    raw = f.read()
            else:
                raw = sys.stdin.buffer.read()
        except OSError as e:
            err("%s: %s" % (a["input"], e.strerror))
            return 2
        if b"\0" in raw:
            err("input contains NUL byte(s)")
            return 2
        text = raw.decode("latin-1")

    if a["v"]:
        describe_scheme(sc, out)
    inj = (a["e"], Rng(a["seed"])) if a["e"] is not None else None
    ok = True
    for i, line in enumerate(split_lines(text), 1):
        ok &= process_line(sc, line, i, out, a["v"], inj)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
