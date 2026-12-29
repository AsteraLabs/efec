/* SPDX-License-Identifier: BSD-3-Clause
 *
 * efec_ref.c - reference model of the eFEC flit protection described in README.md:
 * eFEC mode 0/1/2 (extended RS, t = 3/4/5) with CRC mode 0 (CRC-8) or 1 (CRC-8 + CRC-32).
 *
 * C99, standard library only.  Same CLI, input format and output (including -v) as
 * python/efec_ref.py.
 *
 * Input : lines "E,<hex>", "D,<hex>" or "C,<hex>" (first two hex digits = flit byte 0)
 *           E: 242 payload bytes (CRC bytes + ECC added) or k bytes (ECC only)
 *           D: 256-byte received flit
 *           C: k bytes (payload + CRC bytes): check the CRC bytes only
 * Output: "E,<256-byte codeword hex>"
 *         "D,<status>,<n>,<detect>,<256-byte corrected codeword hex>"
 * With -e N, N random byte errors are injected after encoding (E) or into the given
 * codeword (D); an "I,<N>,<pos:xor ...>,<corrupted hex>" line is printed, followed by
 * the "D,..." result of decoding the corrupted codeword.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#define N        256
#define PAYLOAD  242
#define MAXP     32           /* max polynomial length handled */

/* ============================================================================
 * Galois fields
 *   FEC: composite GF((2^4)^2) of gf_func.sv, GF(2^4)=x^4+x+1, y^2+y+mu (mu=0x9),
 *        primitive element alpha = 0x10
 *   DET: CRC-8 bytes (8-byte PCIe flit CRC) field GF(2^8) = GF(2)[x]/(x^8+x^5+x^3+x+1), alpha = 0x02
 * ==========================================================================*/
typedef struct {
    uint8_t exp[510];
    uint8_t log[256];
    const char *name;
} gf_t;

static gf_t GF_FEC, GF_DET;

static unsigned gf4_mult(unsigned a, unsigned b)
{
    unsigned r = 0;
    for (int i = 0; i < 4; i++) {
        if ((b >> i) & 1) r ^= a;
        a <<= 1;
        if (a & 0x10) a ^= 0x13;
    }
    return r;
}

/* Literal port of gf8_mult_comp() (Karatsuba over GF(2^4)). */
static unsigned gf8_mult_comp(unsigned a, unsigned b)
{
    unsigned a1 = a >> 4, a0 = a & 15, b1 = b >> 4, b0 = b & 15;
    unsigned a0b0 = gf4_mult(a0, b0), a1b1 = gf4_mult(a1, b1);
    return ((gf4_mult(a1 ^ a0, b1 ^ b0) ^ a0b0) << 4) | (gf4_mult(a1b1, 0x9) ^ a0b0);
}

static unsigned poly_mult_mod(unsigned a, unsigned b, unsigned P)
{
    unsigned r = 0;
    while (b) {
        if (b & 1) r ^= a;
        b >>= 1;
        a <<= 1;
        if (a & 0x100) a ^= P;
    }
    return r;
}

static unsigned gf_poly_mult(unsigned a, unsigned b) { return poly_mult_mod(a, b, 0x12B); }

static void gf_init(gf_t *gf, unsigned (*mult)(unsigned, unsigned), unsigned gen, const char *name)
{
    unsigned x = 1;
    gf->name = name;
    memset(gf->log, 0, sizeof gf->log);
    for (int i = 0; i < 255; i++) {
        gf->exp[i] = (uint8_t)x;
        gf->log[x] = (uint8_t)i;
        x = mult(x, gen);
    }
    if (x != 1) { fprintf(stderr, "internal error: generator not primitive\n"); exit(2); }
    for (int i = 255; i < 510; i++) gf->exp[i] = gf->exp[i - 255];
}

static unsigned gf_mul(const gf_t *gf, unsigned a, unsigned b)
{
    if (!a || !b) return 0;
    return gf->exp[gf->log[a] + gf->log[b]];
}

static unsigned gf_div(const gf_t *gf, unsigned a, unsigned b)
{
    if (!a) return 0;
    return gf->exp[gf->log[a] + 255 - gf->log[b]];
}

static unsigned gf_pow_a(const gf_t *gf, int e) { return gf->exp[((e % 255) + 255) % 255]; }

/* ============================================================================
 * Polynomials: c[i] = coefficient of x^i, n = length (trimmed, n >= 1)
 * ==========================================================================*/
typedef struct {
    int n;
    uint8_t c[MAXP];
} poly_t;

static void poly_trim(poly_t *p)
{
    while (p->n > 1 && p->c[p->n - 1] == 0) p->n--;
}

static int poly_deg(const poly_t *p)
{
    int n = p->n;
    while (n > 1 && p->c[n - 1] == 0) n--;
    return (n == 1 && p->c[0] == 0) ? -1 : n - 1;
}

static poly_t poly_const(unsigned v)
{
    poly_t p;
    memset(&p, 0, sizeof p);
    p.n = 1;
    p.c[0] = (uint8_t)v;
    return p;
}

static poly_t poly_mul(const gf_t *gf, const poly_t *a, const poly_t *b)
{
    poly_t r;
    memset(&r, 0, sizeof r);
    r.n = a->n + b->n - 1;
    for (int i = 0; i < a->n; i++)
        if (a->c[i])
            for (int j = 0; j < b->n; j++) r.c[i + j] ^= (uint8_t)gf_mul(gf, a->c[i], b->c[j]);
    poly_trim(&r);
    return r;
}

static poly_t poly_add(const poly_t *a, const poly_t *b)
{
    poly_t r;
    memset(&r, 0, sizeof r);
    r.n = a->n > b->n ? a->n : b->n;
    for (int i = 0; i < r.n; i++)
        r.c[i] = (uint8_t)((i < a->n ? a->c[i] : 0) ^ (i < b->n ? b->c[i] : 0));
    poly_trim(&r);
    return r;
}

static void poly_divmod(const gf_t *gf, const poly_t *a0, const poly_t *b, poly_t *q, poly_t *rem)
{
    poly_t a = *a0, r;
    poly_trim(&a);
    int db = poly_deg(b);
    unsigned inv_lead = gf_div(gf, 1, b->c[db]);
    memset(q, 0, sizeof *q);
    q->n = (a.n - db) > 1 ? (a.n - db) : 1;
    r = a;
    for (int i = a.n - 1; i >= db; i--) {
        unsigned c = r.c[i];
        if (c) {
            unsigned f = gf_mul(gf, c, inv_lead);
            q->c[i - db] = (uint8_t)f;
            for (int j = 0; j <= db; j++) r.c[i - db + j] ^= (uint8_t)gf_mul(gf, f, b->c[j]);
        }
    }
    poly_trim(q);
    memset(rem, 0, sizeof *rem);
    if (db > 0) {
        rem->n = db;
        memcpy(rem->c, r.c, (size_t)db);
    } else {
        rem->n = 1;
    }
    poly_trim(rem);
}

static unsigned poly_eval(const gf_t *gf, const poly_t *p, unsigned x)
{
    unsigned r = 0;
    for (int i = p->n - 1; i >= 0; i--) r = gf_mul(gf, r, x) ^ p->c[i];
    return r;
}

/* Pretty-print, highest degree first (same format as the Python model). */
static const char *poly_str(const gf_t *gf, const poly_t *p, int alpha_form)
{
    static char buf[4][1024];
    static int slot = 0;
    char *s = buf[slot = (slot + 1) & 3];
    size_t len = 0;
    s[0] = 0;
    for (int d = p->n - 1; d >= 0; d--) {
        unsigned c = p->c[d];
        char cs[16], term[48];
        if (!c) continue;
        if (alpha_form) snprintf(cs, sizeof cs, "a^%d", gf->log[c]);
        else snprintf(cs, sizeof cs, "%02x", c);
        if (d == 0) snprintf(term, sizeof term, "%s", cs);
        else if (alpha_form && c == 1) {
            if (d == 1) snprintf(term, sizeof term, "x");
            else snprintf(term, sizeof term, "x^%d", d);
        } else if (d == 1) snprintf(term, sizeof term, "%s*x", cs);
        else snprintf(term, sizeof term, "%s*x^%d", cs, d);
        len += (size_t)snprintf(s + len, 1024 - len, "%s%s", len ? " + " : "", term);
    }
    if (!len) strcpy(s, "0");
    return s;
}

/* prod_{j=first}^{first+count-1} (x + alpha^j) */
static poly_t gen_poly(const gf_t *gf, int first, int count)
{
    poly_t g = poly_const(1), f;
    for (int j = first; j < first + count; j++) {
        f = poly_const(gf_pow_a(gf, j));
        f.n = 2;
        f.c[1] = 1;
        g = poly_mul(gf, &g, &f);
    }
    return g;
}

/* m(x)*x^r mod g(x); msg[0] = highest-degree coeff; out[0] = coeff of x^(r-1). */
static void lfsr_remainder(const gf_t *gf, const poly_t *g, const uint8_t *msg, int len, uint8_t *out)
{
    int r = g->n - 1;
    uint8_t reg[MAXP] = {0};
    for (int i = 0; i < len; i++) {
        unsigned fb = msg[i] ^ reg[0];
        memmove(reg, reg + 1, (size_t)(r - 1));
        reg[r - 1] = 0;
        if (fb)
            for (int j = 0; j < r; j++) reg[j] ^= (uint8_t)gf_mul(gf, fb, g->c[r - 1 - j]);
    }
    memcpy(out, reg, (size_t)r);
}

/* ============================================================================
 * Scheme
 * ==========================================================================*/
typedef struct {
    int efec_mode;                   /* 0/1/2 (2'b00/2'b01/2'b1x; 3 = 2'b11) */
    int crc_mode;                    /* 0: CRC-8 only, 1: CRC-8 + CRC-32 */
    int t, k, nsyn, det_len;
    poly_t g_fec, g_det;
    uint8_t H[10][N];
} scheme_t;

static void scheme_init(scheme_t *sc, int efec_mode, int crc_mode)
{
    int t = efec_mode == 0 ? 3 : efec_mode == 1 ? 4 : 5;
    sc->efec_mode = efec_mode;
    sc->crc_mode = crc_mode;
    sc->t = t;
    sc->k = N - 2 * t;               /* FEC data bytes (payload + CRC bytes) */
    sc->nsyn = 2 * t;
    sc->det_len = (t == 3) ? 8 : (t == 4) ? 6 : 4;
    sc->g_fec = gen_poly(&GF_FEC, 1, 2 * t - 1);
    /* CRC-8 bytes: the 8-byte PCIe flit CRC, g(x) = prod_{j=1}^{8} (x + alpha^j) */
    sc->g_det = gen_poly(&GF_DET, 1, 8);
    for (int y = 0; y < sc->nsyn; y++)
        for (int p = 0; p < N; p++)
            sc->H[y][p] = (uint8_t)(p < 255 ? gf_pow_a(&GF_FEC, y * (254 - p)) : (y == 0));
}

/* ============================================================================
 * Output helpers
 * ==========================================================================*/
static int g_verbose = 0;

#if defined(__GNUC__)
static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#endif
static void logf_(const char *fmt, ...)
{
    va_list ap;
    if (!g_verbose) return;
    fputc('#', stdout);
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fputc('\n', stdout);
}

static int g_reverse = 0;     /* -r: hex strings list byte 255 (last symbol) first */

static const char *hexs(const uint8_t *b, int n)
{
    static char buf[4][2 * N + 1];
    static int slot = 0;
    char *s = buf[slot = (slot + 1) & 3];
    for (int i = 0; i < n; i++) sprintf(s + 2 * i, "%02x", b[i]);
    s[2 * n] = 0;
    return s;
}

/* Codeword/payload hex in the user-selected byte order. */
static const char *cwhex(const uint8_t *b, int n)
{
    uint8_t r[N];
    if (!g_reverse) return hexs(b, n);
    for (int i = 0; i < n; i++) r[i] = b[n - 1 - i];
    return hexs(r, n);
}

/* ============================================================================
 * CRC-32 (crc32_encoder_par.sv / crc32_checker_par.sv): P=0x1_741B8CD7, init 0, xorout 0,
 * non-reflected.  Stream: bytes 0..241, bit 0 of each byte first; the 32-bit signature
 * follows the data in bytes 242..245, x^31 first (byte 242 bit 0).
 * ==========================================================================*/
#define CRC32_POLY 0x741B8CD7u

/* R = M(x)*x^32 mod P over bytes 0..241, LSB of each byte first, init 0, no final XOR. */
static uint32_t crc32_koopman(const uint8_t *payload)
{
    uint32_t crc = 0;
    for (int i = 0; i < PAYLOAD; i++) {
        unsigned b = payload[i];
        for (int j = 0; j < 8; j++) {
            unsigned fb = ((crc >> 31) ^ (b >> j)) & 1;
            crc <<= 1;
            if (fb) crc ^= CRC32_POLY;
        }
    }
    return crc;
}

/* Flit bytes 242..245 holding the signature: the bit stream (bytes in order, LSB first)
 * continues with x^31 .. x^0, so bytes 0..245 are a multiple of P(x):
 * byte 242+i bit j = coeff of x^(31-8i-j). */
static void crc32_field(uint32_t crc, uint8_t *out)
{
    for (int i = 0; i < 4; i++) {
        out[i] = 0;
        for (int j = 0; j < 8; j++) out[i] |= (uint8_t)(((crc >> (31 - 8 * i - j)) & 1) << j);
    }
}

/* The 8-byte PCIe flit CRC of the payload: CRC8 byte j = coeff of x^j of m(x)*x^8 mod g(x),
 * m(x) = sum_{i=0}^{241} B_i*x^(241-i).  CRC8 byte j goes to flit byte 242+j. */
static void crc8_bytes(const scheme_t *sc, const uint8_t *payload, uint8_t *crc8)
{
    uint8_t rs[8];
    lfsr_remainder(&GF_DET, &sc->g_det, payload, PAYLOAD, rs);
    for (int j = 0; j < 8; j++) crc8[j] = rs[7 - j];
}

/* CRC bytes 242..k-1 for a 242-byte payload (README flit format). */
static void detection_bytes(const scheme_t *sc, const uint8_t *payload, uint8_t *out, int log)
{
    uint8_t crc8[8];
    crc8_bytes(sc, payload, crc8);
    if (log) logf_("  [CRC] CRC-8 bytes 0..7 (8-byte flit CRC, coeff of x^0..x^7) = %s", hexs(crc8, 8));
    memcpy(out, crc8, (size_t)sc->det_len);
    if (sc->crc_mode == 0) {
        if (log) logf_("  [CRC] CRC mode 0: bytes 242..%d = CRC8 0..%d", 241 + sc->det_len, sc->det_len - 1);
        return;
    }
    uint32_t crc = crc32_koopman(payload);
    crc32_field(crc, out);
    if (log) {
        logf_("  [CRC] CRC mode 1: CRC-32 = 0x%08x -> bytes 242..245 = %s (x^31 first: byte 242 bit 0)",
              crc, hexs(out, 4));
        if (sc->det_len > 4) logf_("  [CRC] bytes 246..%d = CRC8 4..%d", 241 + sc->det_len, sc->det_len - 1);
    }
}

/* ============================================================================
 * FEC encoder
 * ==========================================================================*/
static void fec_encode(const scheme_t *sc, const uint8_t *data, uint8_t *cw, int log)
{
    unsigned ext = 0;
    memcpy(cw, data, (size_t)sc->k);
    lfsr_remainder(&GF_FEC, &sc->g_fec, data, sc->k, cw + sc->k);
    for (int i = 0; i < 255; i++) ext ^= cw[i];
    cw[255] = (uint8_t)ext;
    if (log) {
        logf_("  [FEC] c(x) = sum_{p=0}^{254} c_p*x^(254-p); parity = m(x)*x^%d mod g(x)", 2 * sc->t - 1);
        logf_("  [FEC] parity bytes %d..254 = %s", sc->k, hexs(cw + sc->k, 255 - sc->k));
        logf_("  [FEC] byte 255 (overall parity) = XOR(c_0..c_254) = %02x", ext);
    }
}

/* ============================================================================
 * FEC decoder (behaviour of rs256_t{3,4,5}_dec)
 * ==========================================================================*/
typedef struct {
    const char *status;
    int count, fail;
    uint8_t err[N];
    uint8_t out[N];
} dec_t;

static void euclid_key_equation(const scheme_t *sc, const poly_t *S, poly_t *lam, poly_t *omg, int log)
{
    const gf_t *gf = &GF_FEC;
    int t = sc->t, it = 0;
    poly_t r_prev, r = *S, u_prev = poly_const(0), u = poly_const(1), q, rem, tmp;
    memset(&r_prev, 0, sizeof r_prev);
    r_prev.n = 2 * t + 1;
    r_prev.c[2 * t] = 1;
    poly_trim(&r);
    while (poly_deg(&r) >= t) {
        it++;
        poly_divmod(gf, &r_prev, &r, &q, &rem);
        r_prev = r;
        r = rem;
        tmp = poly_mul(gf, &q, &u);
        tmp = poly_add(&u_prev, &tmp);
        u_prev = u;
        u = tmp;
        if (log)
            logf_("    iter %d: q(x) = %s | r(x) = %s | Lambda(x) = %s",
                  it, poly_str(gf, &q, 0), poly_str(gf, &r, 0), poly_str(gf, &u, 0));
    }
    if (log && it == 0) logf_("    deg S(x) < t: no Euclid iteration needed");
    *lam = u;
    *omg = r;
}

static void syndromes(const scheme_t *sc, const uint8_t *c, uint8_t *S)
{
    for (int y = 0; y < sc->nsyn; y++) {
        unsigned acc = 0;
        for (int p = 0; p < N; p++) acc ^= gf_mul(&GF_FEC, c[p], sc->H[y][p]);
        S[y] = (uint8_t)acc;
    }
}

static void fec_decode(const scheme_t *sc, const uint8_t *rx, dec_t *res, int log)
{
    const gf_t *gf = &GF_FEC;
    int t = sc->t, any = 0, any_hi = 0;
    uint8_t S[10];
    char line[256];

    memset(res, 0, sizeof *res);

    /* Stage 1: syndromes */
    syndromes(sc, rx, S);
    for (int y = 0; y < sc->nsyn; y++) {
        any |= S[y] != 0;
        if (y) any_hi |= S[y] != 0;
    }
    if (log) {
        size_t l = 0;
        logf_("  [1] Syndromes S_j = sum_p r_p*X_p^j (X_p = a^(254-p); S_0 also adds r_255):");
        for (int y = 0; y < sc->nsyn; y++) l += (size_t)sprintf(line + l, "%sS%d=%02x", y ? " " : "", y, S[y]);
        logf_("      %s", line);
    }

    /* Stage 2: classification */
    if (!any) {
        res->status = "NO_ERROR";
        if (log) logf_("  [2] All syndromes zero -> valid codeword, nothing to correct");
        memcpy(res->out, rx, N);
        return;
    }
    if (!any_hi) {
        res->err[255] = S[0];
        res->status = "CORRECTED";
        res->count = 1;
        if (log) {
            logf_("  [2] S1..S%d = 0, S0 != 0 -> only byte 255 (extension symbol) is wrong", sc->nsyn - 1);
            logf_("      e_255 = S0 = %02x", S[0]);
        }
        for (int p = 0; p < N; p++) res->out[p] = rx[p] ^ res->err[p];
        return;
    }
    if (log) logf_("  [2] Non-zero syndromes -> solve key equation");

    /* Stage 3: key equation */
    poly_t Sp, lam, omg, lam_odd;
    memset(&Sp, 0, sizeof Sp);
    Sp.n = sc->nsyn;
    memcpy(Sp.c, S, (size_t)sc->nsyn);
    poly_trim(&Sp);
    if (log) logf_("  [3] Euclid on x^%d and S(x) = %s", 2 * t, poly_str(gf, &Sp, 0));
    euclid_key_equation(sc, &Sp, &lam, &omg, log);
    int lam_deg = poly_deg(&lam);
    if (log) {
        logf_("      Lambda(x) = %s   (deg %d)", poly_str(gf, &lam, 0), lam_deg);
        logf_("      Omega(x)  = %s", poly_str(gf, &omg, 0));
    }

    /* Stage 4: Chien search over positions 0..254 */
    lam_odd = lam;
    for (int d = 0; d < lam.n; d++)
        if (!(d & 1)) lam_odd.c[d] = 0;
    int roots[N], nroots = 0;
    for (int p = 0; p < 255; p++)
        if (poly_eval(gf, &lam, gf_pow_a(gf, p + 1)) == 0) roots[nroots++] = p;
    if (log) {
        size_t l = 0;
        l += (size_t)sprintf(line + l, "[");
        for (int i = 0; i < nroots && l < sizeof line - 16; i++)
            l += (size_t)sprintf(line + l, "%s%d", i ? ", " : "", roots[i]);
        sprintf(line + l, "]");
        logf_("  [4] Chien search Lambda(X_p^-1) == 0: roots at positions %s (%d found, deg Lambda = %d)",
              line, nroots, lam_deg);
    }

    /* Stage 5: Forney */
    if (log && nroots) logf_("  [5] Forney e_p = Omega(X_p^-1) / (X_p^-1 * Lambda'(X_p^-1)):");
    for (int i = 0; i < nroots; i++) {
        int p = roots[i];
        unsigned xinv = gf_pow_a(gf, p + 1);
        unsigned num = poly_eval(gf, &omg, xinv), den = poly_eval(gf, &lam_odd, xinv);
        unsigned e = den ? gf_div(gf, num, den) : 0;     /* den = 0 only at a repeated root (rejected) */
        res->err[p] = (uint8_t)e;
        if (log) logf_("      p=%3d  e=%02x  (%02x -> %02x)", p, e, rx[p], rx[p] ^ e);
    }

    /* Stage 6: extension symbol */
    unsigned e255 = S[0];
    for (int i = 0; i < nroots; i++) e255 ^= res->err[roots[i]];
    res->err[255] = (uint8_t)e255;
    if (log) logf_("  [6] Extension byte 255: e_255 = S0 ^ sum(e_p) = %02x%s", e255,
                   e255 ? "  (byte 255 corrected)" : "");

    /* Stage 7: accept or reject */
    int omg_deg = poly_deg(&omg);
    /* Bounded-distance decoding: accept only a consistent error pattern of weight <= t
     * whose correction yields a codeword. */
    char why[96] = "";
    int weight = 0, zero_val = 0;
    for (int i = 0; i < nroots; i++)
        if (!res->err[roots[i]]) zero_val = 1;
    if (lam_deg <= 0)
        snprintf(why, sizeof why, "deg Lambda = 0 (no error locator)");
    else if (nroots != lam_deg)
        snprintf(why, sizeof why, "deg Lambda (%d) != number of roots (%d)", lam_deg, nroots);
    else if (omg_deg > lam_deg)
        snprintf(why, sizeof why, "deg Omega (%d) > deg Lambda (%d)", omg_deg, lam_deg);
    else if (zero_val)
        snprintf(why, sizeof why, "zero error value at a Chien root");
    else {
        uint8_t chk[10];
        for (int p = 0; p < N; p++) {
            res->out[p] = rx[p] ^ res->err[p];
            weight += res->err[p] != 0;
        }
        syndromes(sc, res->out, chk);
        if (weight > t)
            snprintf(why, sizeof why, "%d corrections > t = %d", weight, t);
        else
            for (int y = 0; y < sc->nsyn; y++)
                if (chk[y]) { snprintf(why, sizeof why, "corrected word is not a codeword"); break; }
    }
    if (why[0]) {
        res->fail = 1;
        res->status = "UNCORRECTABLE";
        res->count = 0;
        memset(res->err, 0, N);
        memcpy(res->out, rx, N);
        if (log) logf_("  [7] %s -> UNCORRECTABLE (output = received flit)", why);
        return;
    }
    res->status = "CORRECTED";
    res->count = weight;
    if (log) logf_("  [7] CORRECTED, %d symbol(s); corrected word re-checked: all syndromes zero", res->count);
}

/* ============================================================================
 * Line processing
 * ==========================================================================*/
static void describe_scheme(const scheme_t *sc)
{
    printf("# ==========================================================================\n");
    printf("# eFEC mode %d (t=%d), CRC mode %d: extended RS(256,%d) over %s\n",
           sc->efec_mode, sc->t, sc->crc_mode, sc->k, GF_FEC.name);
    printf("#   flit bytes 0..241 data | %d..%d CRC | %d..255 ECC\n", PAYLOAD, sc->k - 1, sc->k);
    printf("#   FEC generator g(x) = prod_{j=1}^{%d} (x + a^j)\n", 2 * sc->t - 1);
    printf("#     = %s\n", poly_str(&GF_FEC, &sc->g_fec, 1));
    printf("#     = %s   (hex)\n", poly_str(&GF_FEC, &sc->g_fec, 0));
    printf("#   codeword: c_p = coeff of x^(254-p) for p=0..254, c_255 = XOR(c_0..c_254)\n");
    printf("#   parity-check: H[j][p] = X_p^j, X_p = a^(254-p); H[j][255] = (j==0); j = 0..%d\n",
           sc->nsyn - 1);
    printf("#   d_min = %d -> corrects up to %d symbol errors anywhere in 256 bytes\n",
           2 * sc->t + 1, sc->t);
    printf("#   CRC-8 bytes = 8-byte PCIe flit CRC over %s:\n", GF_DET.name);
    printf("#     g(x) = prod_{j=1}^{8} (x + a^j) = %s\n", poly_str(&GF_DET, &sc->g_det, 1));
    printf("#     CRC8 j = coeff of x^j of m(x)*x^8 mod g(x), m(x) = sum_{i=0}^{241} B_i*x^(241-i)\n");
    if (sc->crc_mode == 0) {
        printf("#   CRC mode 0: bytes 242..%d = CRC8 0..%d\n", 241 + sc->det_len, sc->det_len - 1);
    } else {
        if (sc->det_len > 4)
            printf("#   CRC mode 1: bytes 242..245 = CRC-32; bytes 246..%d = CRC8 4..%d\n",
                   241 + sc->det_len, sc->det_len - 1);
        else
            printf("#   CRC mode 1: bytes 242..245 = CRC-32\n");
        printf("#   CRC-32: P(x)=0x1%08X (Koopman 0xBA0DC66B), init 0, xorout 0; R = M(x)*x^32 mod P(x),\n",
               CRC32_POLY);
        printf("#     M = bytes 0..241 LSB of each byte first; R follows the data in bytes 242..245, x^31\n");
        printf("#     first (byte 242 bit 0 = x^31), so bytes 0..245 are a multiple of P(x)\n");
    }
    printf("# ==========================================================================\n");
}

static int hexval(int ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static int is_ws(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r'; }

/* 'c' for printable ASCII, \xNN otherwise (same as the Python model). */
static const char *char_repr(unsigned char c)
{
    static char buf[8];
    if (c >= 0x21 && c <= 0x7E) snprintf(buf, sizeof buf, "%c", c);
    else snprintf(buf, sizeof buf, "\\x%02x", c);
    return buf;
}

/* Returns byte count, or -1 with errmsg set.  Rules: strip whitespace at both ends,
 * then drop every '_' and ' ', then an optional 0x/0X prefix. */
static int parse_hex(const char *in, uint8_t *out, int max, char *errmsg, size_t errlen)
{
    size_t len = strlen(in), b = 0, e = len, n = 0;
    char *s = malloc(len + 1);
    int nb = 0;
    while (b < e && is_ws((unsigned char)in[b])) b++;
    while (e > b && is_ws((unsigned char)in[e - 1])) e--;
    for (size_t i = b; i < e; i++)
        if (in[i] != '_' && in[i] != ' ') s[n++] = in[i];
    s[n] = 0;
    char *h = s;
    if (n >= 2 && h[0] == '0' && (h[1] == 'x' || h[1] == 'X')) { h += 2; n -= 2; }
    for (size_t i = 0; i < n; i++)
        if (hexval(h[i]) < 0) {
            snprintf(errmsg, errlen, "invalid hex digit '%s' at position %d", char_repr((unsigned char)h[i]), (int)i);
            free(s);
            return -1;
        }
    if (n % 2) {
        snprintf(errmsg, errlen, "odd number of hex digits");
        free(s);
        return -1;
    }
    for (size_t i = 0; i < n; i += 2) {
        if (nb < max) out[nb] = (uint8_t)(hexval(h[i]) << 4 | hexval(h[i + 1]));
        nb++;
    }
    free(s);
    return nb;
}

static char *strip(char *s)
{
    char *e;
    while (*s && is_ws((unsigned char)*s)) s++;
    e = s + strlen(s);
    while (e > s && is_ws((unsigned char)e[-1])) *--e = 0;
    return s;
}

/* ============================================================================
 * Error injection (-e N): splitmix64, identical sequence to the Python model
 * ==========================================================================*/
static int g_nerr = -1;                 /* -1 = injection off */
static uint64_t g_inj_state;            /* -e stream; --selftest uses its own */

static uint64_t splitmix64(uint64_t *s)
{
    uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

/* XOR non-zero random values into nerr distinct random byte positions. */
static int inject_errors(const uint8_t *cw, uint8_t *rx, int nerr, int *pos, uint8_t *val, uint64_t *st)
{
    int perm[N];
    for (int i = 0; i < N; i++) perm[i] = i;
    for (int i = 0; i < nerr; i++) {                    /* partial Fisher-Yates */
        int j = i + (int)(splitmix64(st) % (uint64_t)(N - i)), tmp = perm[i];
        perm[i] = perm[j];
        perm[j] = tmp;
    }
    for (int i = 1; i < nerr; i++)                      /* sort chosen positions */
        for (int j = i; j > 0 && perm[j - 1] > perm[j]; j--) {
            int tmp = perm[j];
            perm[j] = perm[j - 1];
            perm[j - 1] = tmp;
        }
    memcpy(rx, cw, N);
    for (int i = 0; i < nerr; i++) {
        pos[i] = perm[i];
        val[i] = (uint8_t)(1 + splitmix64(st) % 255);
        rx[pos[i]] ^= val[i];
    }
    return nerr;
}

static void decode_and_report(const scheme_t *sc, const uint8_t *data, dec_t *res)
{
    uint8_t exp[MAXP];
    fec_decode(sc, data, res, 1);
    detection_bytes(sc, res->out, exp, 0);
    int ok = !memcmp(exp, res->out + PAYLOAD, (size_t)(sc->k - PAYLOAD));
    logf_("  [8] CRC check on bytes 0..241: computed %s, received %s -> %s",
          hexs(exp, sc->k - PAYLOAD), hexs(res->out + PAYLOAD, sc->k - PAYLOAD), ok ? "PASS" : "FAIL");
    printf("D,%s,%d,%s,%s\n", res->status, res->count, ok ? "PASS" : "FAIL", cwhex(res->out, N));
}

static void inject_and_decode(const scheme_t *sc, const uint8_t *cw, int lineno)
{
    int pos[N];
    uint8_t val[N], rx[N];
    char list[N * 8 + 1];
    size_t l = 0;
    dec_t res;
    int nerr = inject_errors(cw, rx, g_nerr, pos, val, &g_inj_state);
    if (g_verbose) {
        printf("# ---- line %d: INJECT %d error(s) ----\n", lineno, nerr);
        for (int i = 0; i < nerr; i++)
            logf_("  [ERR] byte %3d ^= %02x  (%02x -> %02x)", pos[i], val[i], cw[pos[i]], rx[pos[i]]);
    }
    list[0] = 0;
    for (int i = 0; i < nerr; i++) l += (size_t)sprintf(list + l, "%s%d:%02x", i ? " " : "", pos[i], val[i]);
    printf("I,%d,%s,%s\n", nerr, list, cwhex(rx, N));
    if (g_verbose) printf("# ---- line %d: DECODE ----\n", lineno);
    decode_and_report(sc, rx, &res);
    logf_("  [9] Decoder output %s the original codeword", memcmp(res.out, cw, N) ? "DOES NOT match" : "matches");
}

static int process_line(const scheme_t *sc, char *raw, int lineno)
{
    char *line = strip(raw), *comma, *op, errmsg[128];
    uint8_t data[N + 64], msg[N], cw[N];
    int n;

    if (!*line || *line == '#') return 1;
    comma = strchr(line, ',');
    if (comma) *comma = 0;              /* op = strip(text before ','), ASCII upper-cased */
    op = strip(line);
    for (char *c = op; *c; c++)
        if (*c >= 'a' && *c <= 'z') *c = (char)(*c - 32);
    n = parse_hex(comma ? comma + 1 : "", data, (int)sizeof data, errmsg, sizeof errmsg);
    if (n < 0) {
        printf("%s,ERROR,line %d: %s\n", op, lineno, errmsg);
        return 0;
    }
    if (g_reverse && n <= (int)sizeof data)
        for (int i = 0; i < n / 2; i++) {
            uint8_t tmp = data[i];
            data[i] = data[n - 1 - i];
            data[n - 1 - i] = tmp;
        }
    if (!strcmp(op, "E")) {
        if (g_verbose) printf("# ---- line %d: ENCODE (%d bytes in) ----\n", lineno, n);
        if (n == PAYLOAD) {
            memcpy(msg, data, PAYLOAD);
            detection_bytes(sc, data, msg + PAYLOAD, 1);
        } else if (n == sc->k) {
            memcpy(msg, data, (size_t)sc->k);
            logf_("  [CRC] %d-byte input: CRC bytes taken from input", sc->k);
        } else {
            printf("E,ERROR,line %d: expected %d or %d bytes, got %d\n", lineno, PAYLOAD, sc->k, n);
            return 0;
        }
        fec_encode(sc, msg, cw, 1);
        printf("E,%s\n", cwhex(cw, N));
        if (g_nerr >= 0) inject_and_decode(sc, cw, lineno);
        return 1;
    }
    if (!strcmp(op, "D")) {
        dec_t res;
        if (n != N) {
            printf("D,ERROR,line %d: expected %d bytes, got %d\n", lineno, N, n);
            return 0;
        }
        if (g_nerr >= 0) {
            inject_and_decode(sc, data, lineno);
            return 1;
        }
        if (g_verbose) printf("# ---- line %d: DECODE ----\n", lineno);
        decode_and_report(sc, data, &res);
        return 1;
    }
    if (!strcmp(op, "C")) {
        uint8_t exp[MAXP];
        if (n != sc->k) {
            printf("C,ERROR,line %d: expected %d bytes, got %d\n", lineno, sc->k, n);
            return 0;
        }
        if (g_verbose) printf("# ---- line %d: CHECK CRC bytes ----\n", lineno);
        detection_bytes(sc, data, exp, 1);
        int ok = !memcmp(exp, data + PAYLOAD, (size_t)(sc->k - PAYLOAD));
        logf_("  [CRC] computed %s, received %s -> %s", hexs(exp, sc->k - PAYLOAD),
              hexs(data + PAYLOAD, sc->k - PAYLOAD), ok ? "PASS" : "FAIL");
        printf("C,%s,%s\n", ok ? "PASS" : "FAIL", hexs(exp, sc->k - PAYLOAD));
        return 1;
    }
    printf("%s,ERROR,line %d: unknown operation (use E, D or C)\n", op, lineno);
    return 0;
}

/* ============================================================================
 * Self test (splitmix64; same vectors and messages as the Python model)
 * ==========================================================================*/
static int selftest(const scheme_t *sc, long nvec, uint64_t seed)
{
    long bad = 0;
    uint64_t st = seed;
    for (long i = 0; i < nvec; i++) {
        uint8_t payload[PAYLOAD], msg[N], cw[N], rx[N], val[N];
        int pos[N];
        dec_t res;
        for (int j = 0; j < PAYLOAD; j++) payload[j] = (uint8_t)(splitmix64(&st) % 256);
        memcpy(msg, payload, PAYLOAD);
        detection_bytes(sc, payload, msg + PAYLOAD, 0);
        fec_encode(sc, msg, cw, 0);
        fec_decode(sc, cw, &res, 0);
        if (strcmp(res.status, "NO_ERROR")) { printf("selftest: encoder output is not a codeword\n"); return 0; }
        int ne = (int)(splitmix64(&st) % (uint64_t)(sc->t + 2));
        inject_errors(cw, rx, ne, pos, val, &st);
        fec_decode(sc, rx, &res, 0);
        if (ne <= sc->t && (memcmp(res.out, cw, N) || res.count != ne)) {
            bad++;
            printf("selftest FAIL #%ld: %d errors not corrected\n", i, ne);
        }
    }
    printf("selftest eFEC mode %d (t=%d) CRC mode %d: %ld vectors, %ld failures\n",
           sc->efec_mode, sc->t, sc->crc_mode, nvec, bad);
    return bad == 0;
}

/* ============================================================================
 * main
 * ==========================================================================*/
static const char HELP[] =
    "usage: efec_ref [-h] [-m {0,1,2}] [-c {0,1}] [-s STRING] [-v] [-r] [-e N]\n"
    "                [--seed SEED] [--selftest N] [input]\n"
    "\n"
    "eFEC reference model: eFEC mode 0/1/2 (t = 3/4/5) with CRC mode 0 or 1\n"
    "\n"
    "  input                 input file ('-' or omitted = stdin)\n"
    "  -h, --help            show this help and exit\n"
    "  -m, --efec-mode {0,1,2}\n"
    "                        eFEC mode: 0 = t=3, 1 = t=4, 2 = t=5 (2'b1x; 3 is\n"
    "                        accepted as 2) (default 0)\n"
    "  -c, --crc-mode {0,1}  CRC mode: 0 = CRC-8 only, 1 = CRC-8 + CRC-32 (default 0)\n"
    "  -s, --string STRING   process this string instead of a file (';' separates lines)\n"
    "  -v, --verbose         describe the code and every encode/decode stage\n"
    "  -r, --reverse         hex strings list the last byte first (byte 255 / 241\n"
    "                        first, RTL %h order)\n"
    "  -e, --errors N        inject N random byte errors (0..256) after encoding /\n"
    "                        before decoding\n"
    "  --seed SEED           PRNG seed for -e and --selftest (default 1)\n"
    "  --selftest N          run N random encode/corrupt/decode vectors\n";

/* Strict decimal integer [+-]?[0-9]+.  *v gets the value modulo 2^64 (two's complement for
 * negatives, like Python's int & (2^64-1)); *big is set if |value| does not fit in 31 bits. */
static int parse_int(const char *s, uint64_t *v, int *big)
{
    int neg = 0;
    uint64_t r = 0, mag = 0;
    *big = 0;
    if (*s == '+' || *s == '-') neg = *s++ == '-';
    if (!*s) return 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return 0;
        r = r * 10u + (uint64_t)(*s - '0');
        if (!*big) {
            mag = mag * 10u + (uint64_t)(*s - '0');
            if (mag > 2147483647u) *big = 1;
        }
    }
    *v = neg ? (uint64_t)0 - r : r;
    if (neg && mag) *big |= 2;           /* bit 1: negative non-zero */
    return 1;
}

static int usage_error(const char *fmt, const char *arg)
{
    fflush(stdout);
    fprintf(stderr, "efec_ref: ");
    fprintf(stderr, fmt, arg);
    fprintf(stderr, "\nTry 'efec_ref --help' for more information.\n");
    return 2;
}

typedef struct {
    int efec_mode, crc_mode, verbose, reverse, nerr, help;
    long selftest;
    uint64_t seed;
    const char *str, *input;
} opts_t;

/* Returns 0 on success, else the usage_error() exit code. */
static int set_value(opts_t *o, char key, const char *val)
{
    uint64_t v;
    int big;
    switch (key) {
    case 'm':
        if (!parse_int(val, &v, &big) || big || v > 3) return usage_error("%s", "--efec-mode must be 0, 1 or 2");
        o->efec_mode = (int)v;
        break;
    case 'c':
        if (!parse_int(val, &v, &big) || big || v > 1) return usage_error("%s", "--crc-mode must be 0 or 1");
        o->crc_mode = (int)v;
        break;
    case 's':
        o->str = val;
        break;
    case 'e':
        if (!parse_int(val, &v, &big) || big || v > N) return usage_error("%s", "-e/--errors must be an integer in 0..256");
        o->nerr = (int)v;
        break;
    case 'S':
        if (!parse_int(val, &v, &big)) return usage_error("%s", "--seed must be an integer");
        o->seed = v;
        break;
    case 'T':
        if (!parse_int(val, &v, &big) || big) return usage_error("%s", "--selftest must be an integer in 0..2147483647");
        o->selftest = (long)v;
        break;
    }
    return 0;
}

static void set_flag(opts_t *o, char key)
{
    if (key == 'h') o->help = 1;
    else if (key == 'v') o->verbose = 1;
    else o->reverse = 1;
}

/* Hand-written parser, identical rules and messages to parse_args() in efec_ref.py. */
static int parse_args(int argc, char **argv, opts_t *o)
{
    static const struct { const char *name; char key; int takes_val; } LONG[] = {
        {"--help", 'h', 0}, {"--verbose", 'v', 0}, {"--reverse", 'r', 0},
        {"--efec-mode", 'm', 1}, {"--crc-mode", 'c', 1}, {"--string", 's', 1}, {"--errors", 'e', 1},
        {"--seed", 'S', 1}, {"--selftest", 'T', 1},
    };
    int only_pos = 0, rc;
    for (int i = 1; i < argc && !o->help; i++) {
        char *a = argv[i];
        if (!only_pos && !strcmp(a, "--")) {
            only_pos = 1;
        } else if (!only_pos && a[0] == '-' && a[1] == '-') {
            char *eq = strchr(a, '=');
            size_t l = eq ? (size_t)(eq - a) : strlen(a);
            int k = -1;
            for (int j = 0; j < (int)(sizeof LONG / sizeof LONG[0]); j++)
                if (strlen(LONG[j].name) == l && !strncmp(a, LONG[j].name, l)) k = j;
            if (eq) *eq = 0;
            if (k < 0) return usage_error("unknown option %s", a);
            if (!LONG[k].takes_val) {
                if (eq) return usage_error("option %s takes no value", a);
                set_flag(o, LONG[k].key);
            } else {
                const char *val = eq ? eq + 1 : NULL;
                if (!val) {
                    if (i + 1 >= argc) return usage_error("option %s requires a value", a);
                    val = argv[++i];
                }
                if ((rc = set_value(o, LONG[k].key, val))) return rc;
            }
        } else if (!only_pos && a[0] == '-' && a[1]) {
            for (int j = 1; a[j]; j++) {
                char ch = a[j];
                if (strchr("hvr", ch)) {
                    set_flag(o, ch);
                } else if (strchr("mcse", ch)) {
                    const char *val = a + j + 1;
                    char opt[3] = {'-', ch, 0};
                    if (!*val) {
                        if (i + 1 >= argc) return usage_error("option %s requires a value", opt);
                        val = argv[++i];
                    }
                    if ((rc = set_value(o, ch, val))) return rc;
                    break;
                } else {
                    char opt[16];
                    snprintf(opt, sizeof opt, "-%s", char_repr((unsigned char)ch));
                    return usage_error("unknown option %s", opt);
                }
            }
        } else {
            if (o->input) return usage_error("unexpected argument '%s'", a);
            o->input = a;
        }
    }
    return 0;
}

/* Reads the whole stream; *len gets the byte count (may contain NUL bytes). */
static char *read_all(FILE *f, size_t *len)
{
    size_t cap = 1 << 16, r;
    char *buf = malloc(cap);
    *len = 0;
    while ((r = fread(buf + *len, 1, cap - *len - 1, f)) > 0) {
        *len += r;
        if (cap - *len < 2) buf = realloc(buf, cap *= 2);
    }
    buf[*len] = 0;
    return buf;
}

int main(int argc, char **argv)
{
    opts_t o = {0, 0, 0, 0, -1, 0, -1, 1, NULL, NULL};
    scheme_t sc;
    int rc;

#ifdef _WIN32
    /* Binary stdio: LF line ends and no Ctrl-Z EOF, so output is byte-identical to Python. */
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
#endif
    if ((rc = parse_args(argc, argv, &o))) return rc;
    if (o.help) { fputs(HELP, stdout); return 0; }
    g_verbose = o.verbose;
    g_reverse = o.reverse;
    g_nerr = o.nerr;

    gf_init(&GF_FEC, gf8_mult_comp, 0x10, "GF((2^4)^2), GF(2^4)=x^4+x+1, y^2+y+0x9, alpha=0x10");
    gf_init(&GF_DET, gf_poly_mult, 0x02, "GF(2^8), p(x)=x^8+x^5+x^3+x+1 (0x12B), alpha=0x02");
    scheme_init(&sc, o.efec_mode, o.crc_mode);

    if (o.selftest >= 0) return selftest(&sc, o.selftest, o.seed) ? 0 : 1;
    g_inj_state = o.seed;

    char *text;
    size_t len;
    if (o.str) {
        text = malloc(strlen(o.str) + 1);
        strcpy(text, o.str);
        for (char *c = text; *c; c++)
            if (*c == ';') *c = '\n';
    } else {
        FILE *f = stdin;
        if (o.input && strcmp(o.input, "-")) {
            f = fopen(o.input, "rb");
            if (!f) {
                fflush(stdout);
                fprintf(stderr, "efec_ref: %s: %s\n", o.input, strerror(errno));
                return 2;
            }
        }
        text = read_all(f, &len);
        if (ferror(f)) {                 /* e.g. a directory: fopen succeeds, fread fails */
            int e = errno;
            fflush(stdout);
            fprintf(stderr, "efec_ref: %s: %s\n", o.input ? o.input : "-", strerror(e));
            return 2;
        }
        if (f != stdin) fclose(f);
        if (strlen(text) != len) {
            fflush(stdout);
            fprintf(stderr, "efec_ref: input contains NUL byte(s)\n");
            return 2;
        }
    }

    if (g_verbose) describe_scheme(&sc);
    int ok = 1, lineno = 0;
    char *p = text;
    while (*p) {                         /* lines end at \r\n, \r or \n */
        char *nl = strpbrk(p, "\r\n");
        lineno++;
        if (!nl) {
            ok &= process_line(&sc, p, lineno);
            break;
        }
        int crlf = (nl[0] == '\r' && nl[1] == '\n');
        *nl = 0;
        ok &= process_line(&sc, p, lineno);
        p = nl + 1 + crlf;
    }
    free(text);
    return ok ? 0 : 1;
}
