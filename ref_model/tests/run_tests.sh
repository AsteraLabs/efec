#!/usr/bin/env bash
# 1. Known-answer test: both models reproduce the golden outputs in ../vectors/.
# 2. Python vs C equivalence: same stdout (incl. -v) for every eFEC/CRC mode, self tests.
# 3. The byte-for-byte parity suite compat.py (stdout, stderr and exit code; CLI and input edge cases).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
PY="python3 $HERE/../python/efec_ref.py"
C="$HERE/../c/efec_ref"
VEC="$HERE/../vectors"
make -s -C "$HERE/../c" efec_ref
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
fail=0
for m in 0 1 2; do for c in 0 1; do
  in="$VEC/m${m}_c${c}_in.txt"; exp="$VEC/m${m}_c${c}_out.txt"
  for impl in py c; do
    if [ $impl = py ]; then $PY -m $m -c $c "$in" > "$TMP/kat.txt" || true; else $C -m $m -c $c "$in" > "$TMP/kat.txt" || true; fi
    if cmp -s "$exp" "$TMP/kat.txt"; then echo "PASS known-answer eFEC mode $m CRC mode $c ($impl)"
    else echo "FAIL known-answer eFEC mode $m CRC mode $c ($impl)"; diff "$exp" "$TMP/kat.txt" | head; fail=1; fi
  done
  python3 "$HERE/gen_vectors.py" -m $m -c $c -n 60 --seed $((m*10+c)) > "$TMP/in.txt"
  printf 'E,0011\nD,zz\nX,00\n  \nd,%s\n' "$(printf '00%.0s' $(seq 256))" >> "$TMP/in.txt"  # error/edge lines
  t=$((m+3))
  for v in "" "-v" "-r" "-e 0" "-e $t" "-e $((t+2)) -v --seed 99" "-e 256"; do
    $PY -m $m -c $c $v "$TMP/in.txt" > "$TMP/py.txt" || true
    $C  -m $m -c $c $v "$TMP/in.txt" > "$TMP/c.txt"  || true
    if cmp -s "$TMP/py.txt" "$TMP/c.txt"; then echo "PASS eFEC mode $m CRC mode $c ${v:-(plain)}  ($(grep -vc '^#' "$TMP/py.txt") result lines)"
    else echo "FAIL eFEC mode $m CRC mode $c $v"; diff "$TMP/py.txt" "$TMP/c.txt" | head; fail=1; fi
  done
  $C -m $m -c $c --selftest 1000 >/dev/null || { echo "C selftest failed m=$m c=$c"; fail=1; }
  $PY -m $m -c $c --selftest 200 >/dev/null || { echo "Python selftest failed m=$m c=$c"; fail=1; }
done; done
python3 "$HERE/compat.py" ${COMPAT_ARGS:---quick} || fail=1
[ $fail = 0 ] && echo "ALL TESTS PASSED" || echo "SOME TESTS FAILED"
exit $fail
