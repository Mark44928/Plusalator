#!/data/data/com.termux/files/usr/bin/env bash
# tests/test.sh — Plusalator engine tests via --eval (bare output, no TTY).
# Exit code: 0 if all pass, non-zero otherwise.
set -euo pipefail

TMPDIR=${TMPDIR:-/data/data/com.termux/files/usr/tmp}
export TMPDIR
mkdir -p "$TMPDIR"

BIN="./plusalator"
PASS=0
FAIL=0

fail() { echo "FAIL: $*"; FAIL=$((FAIL + 1)); }

# Capture combined stdout/stderr of --eval (exit code ignored here).
eval_out() { "$BIN" --eval "$1" 2>&1 || true; }

assert_eq() { # <expr> <expected>
  local out; out=$(eval_out "$1")
  if [ "$out" = "$2" ]; then PASS=$((PASS + 1));
  else fail "$1 -> got '$out' expected '$2'"; fi
}

assert_approx() { # <expr> <expected>  (tolerance 1e-9)
  local out; out=$(eval_out "$1")
  local ok; ok=$(awk -v a="$out" -v b="$2" 'BEGIN{
    if (a=="nan"||a=="inf"||a=="-inf") {print 0; exit}
    print (a+0==a+0 && b+0==b+0 && (a-b)<1e-9 && (a-b)>-1e-9)?1:0}')
  if [ "$ok" = "1" ]; then PASS=$((PASS + 1));
  else fail "$1 -> got '$out' expected ~$2"; fi
}

assert_err() { # <expr>  (expects exit 0 and a caret line)
  local out rc=0
  out=$("$BIN" --eval "$1" 2>&1) || rc=$?
  if [ "$rc" != "0" ]; then fail "$1 -> exit $rc expected 0"; return; fi
  if ! printf '%s\n' "$out" | grep -qF '^'; then fail "$1 -> no caret in output"; return; fi
  PASS=$((PASS + 1))
}

echo "== engine (numeric) =="
assert_eq "2+3*4" "14"
assert_eq "(2+3)*4" "20"
assert_eq "2^3^2" "512"
assert_eq "-2^2" "-4"
assert_eq "10-4" "6"
assert_approx "sqrt(2)" "1.4142135623730951"
assert_approx "pi*2" "6.283185307179586"
assert_approx "e^2" "7.38905609893"
assert_eq "floor(2.9)" "2"
assert_eq "ceil(2.1)" "3"
assert_eq "round(2.5)" "3"
assert_eq "abs(-5)" "5"
assert_eq "min(3,1,2)" "1"
assert_eq "max(3,1,2)" "3"
assert_eq "hypot(3,4)" "5"
assert_eq "pow(2,10)" "1024"
assert_eq "mod(10,3)" "1"
assert_eq "50%" "0.5"
assert_eq "200+10%" "220"
assert_eq "5!" "120"
assert_eq "0x10" "16"
assert_eq "0b101" "5"
assert_eq "0o17" "15"
assert_eq "x=5;x*2" "10"
assert_eq "x=5;2x" "10"
assert_eq "x=5;x(3)" "15"
assert_eq "x=5;-2x" "-10"
assert_eq "2(3+4)" "14"
assert_eq "(2+3)(4+5)" "45"
assert_eq "2sin(pi/2)" "2"
assert_approx "3pi" "9.42477796077"
assert_eq "f(x)=x^2+1;f(3)" "10"
assert_eq "g(a,b)=a*b+1;g(2,3)" "7"

echo "== errors (exit 0, caret present) =="
assert_err "1/0"
assert_err "1+*2"
assert_err "2 3"
assert_err "zzz+1"
assert_err "f(x)=f(x)+1;f(1)"

echo "== fuzz: 50 random inputs must terminate with exit 0 =="
RANDOM_CHARS="+-*/^%!()0123456789.abcxyzsinco"
for i in $(seq 1 50); do
  soup=""
  n=$(( (RANDOM % 40) + 1 ))
  for j in $(seq 1 $n); do
    soup="${soup}${RANDOM_CHARS:$((RANDOM % ${#RANDOM_CHARS})):1}"
  done
  rc=0
  timeout 1 "$BIN" --eval "$soup" >/dev/null 2>&1 || rc=$?
  # 0 = evaluated, 1 = graceful error (exit 0 per the --eval contract);
  # anything else — including timeout's 124 — is a crash or a hang.
  if [ "$rc" != "0" ] && [ "$rc" != "1" ]; then fail "fuzz '$soup' -> exit $rc"; else PASS=$((PASS + 1)); fi
done

echo "== regression: a failed user-function call must not leak its stack frame =="
# Before the fix, a throw inside a user-function body permanently popped a
# frame off `locals`: later assignments vanished from vars and reset could
# not clear them.
repl_out=$(printf 'f(x)=sqrt(x-5)\nf(1)\nzz=5\nvars\nquit\n' | timeout 5 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g')
if ! printf '%s\n' "$repl_out" | grep -q 'sqrt of negative number'; then
  fail "frame-leak: f(1) did not report the expected error"
elif printf '%s\n' "$repl_out" | grep -q '^zz = 5$'; then
  PASS=$((PASS + 1))
else
  fail "frame-leak: assignment after a failed call disappeared from vars"
fi

echo "== FORCE_COLOR opt-in for --eval =="
if env -u NO_COLOR FORCE_COLOR=1 "$BIN" --eval "1+1" 2>&1 | grep -q $'\033\[38;2;'; then PASS=$((PASS + 1)); else fail "FORCE_COLOR=1 did not colorize --eval output"; fi
if NO_COLOR=1 FORCE_COLOR=1 "$BIN" --eval "1+1" 2>&1 | grep -q $'\033\['; then fail "NO_COLOR lost to FORCE_COLOR"; else PASS=$((PASS + 1)); fi

echo "== v1.4.0: JSON --eval =="
json_out=$("$BIN" --json --eval '2+3' 2>&1)
if printf '%s' "$json_out" | python3 -c 'import json,sys; d=json.load(sys.stdin); assert d == {"expression": "2+3", "result": 5}' 2>/dev/null; then
  PASS=$((PASS + 1))
else
  fail "--json --eval did not produce the expected object: $json_out"
fi
json_out=$("$BIN" --eval '2+"x"' --json 2>&1)
if printf '%s' "$json_out" | python3 -c 'import json,sys; d=json.load(sys.stdin); assert d["expression"] == "2+\"x\"" and "error" in d' 2>/dev/null; then
  PASS=$((PASS + 1))
else
  fail "--json error object did not survive escaping: $json_out"
fi
if "$BIN" --json >/dev/null 2>&1; then
  fail "--json without --eval should exit non-zero"
else
  PASS=$((PASS + 1))
fi

echo "== v1.2.0: memory slots =="
# assert_repl <label> <input> <home-suffix> <expected-last-result>
assert_repl() {
  local got
  got=$(printf '%b' "$2" | HOME="$TMPDIR/plusa-$3" timeout 10 "$BIN" 2>&1 \
        | sed 's/\x1b\[[0-9;]*[A-Za-z]//g' | sed -n 's/^= //p' | tail -1)
  if [ "$got" = "$4" ]; then PASS=$((PASS + 1));
  else fail "$1 -> got '$got' expected '$4'"; fi
}
assert_repl "mr feeds ans"         'ms 42\nmr\nans * 2\nquit\n'   mem-b   "84"
mem_grep() { # <label> <input> <home-suffix> <needle>
  local out
  out=$(printf '%b' "$2" | HOME="$TMPDIR/plusa-$3" timeout 10 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g')
  if printf '%s\n' "$out" | grep -qF "$4"; then PASS=$((PASS + 1));
  else fail "$1 -> missing '$4'"; fi
}
mem_grep  "ms stores"              'ms 42\nquit\n'               mem-a   "memory = 42"
mem_grep  "m+ adds"                'ms 42\nm+ 8\nquit\n'         mem-c   "memory = 50"
mem_grep  "m- subtracts"           'ms 42\nm- 10\nquit\n'        mem-d   "memory = 32"
repl_out=$(printf 'ms 42\nmc\nmr\nquit\n' | HOME="$TMPDIR/plusa-mem-e" timeout 10 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g')
if printf '%s\n' "$repl_out" | grep -qF "memory is empty"; then PASS=$((PASS + 1));
else fail "mc/mr did not clear memory"; fi

echo "== v1.6.0: units =="
conv_out=$(printf 'units 1 km m\nunits 100 c f\nunits 1 km kg\nunits 1 zz m\nquit\n' | HOME="$TMPDIR/plusa-units" timeout 10 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g')
for expected in "1 km = 1000 m" "100 c = 212 f" "different categories" "unknown unit"; do
  if printf '%s\n' "$conv_out" | grep -qF "$expected"; then PASS=$((PASS + 1));
  else fail "units -> missing '$expected'"; fi
done

echo "== v1.2.0: angle units =="
assert_repl "deg sin(30)"          'deg\nsin(30)\nquit\n'         angle-a "0.5"
assert_repl "grad sin(100)"        'grad\nsin(100)\nquit\n'       angle-b "1"
assert_repl "rad sin(pi/2)"        'rad\nsin(pi/2)\nquit\n'       angle-c "1"
assert_repl "deg asin(1)"          'deg\nasin(1)\nquit\n'         angle-d "90"

echo "== v1.2.0: output radix =="
assert_repl "mode hex"             'mode hex\n255\nquit\n'        radix-a "0xff"
assert_repl "mode bin"             'mode bin\n5\nquit\n'          radix-b "0b101"
assert_repl "mode sci"             'mode sci\n1234\nquit\n'       radix-c "1.234000e+03"
assert_repl "hex keeps decimals"   'mode hex\n1.5\nquit\n'        radix-d "1.5"
assert_repl "mode rejects junk"    'mode nope\n1\nquit\n'         radix-e "1"

echo "== v1.2.0: no-arg commands never swallow expressions =="
assert_repl "ans * 2 evaluates"    'ms 42\nmr\nans * 2\nquit\n'   swallow-a "84"
repl_out=$(printf 'vars + 1\nquit\n' | HOME="$TMPDIR/plusa-swallow-b" timeout 10 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g')
if printf '%s\n' "$repl_out" | grep -qF "unknown name: vars"; then PASS=$((PASS + 1));
else fail "vars + 1 was swallowed by the vars command instead of evaluating"; fi


echo "== regression: bare-number display law (no exponent leaks) =="
assert_eq "0.000001"            "0.000001"
assert_eq "100000000000000000000" "100000000000000000000"
assert_eq "1e-06"               "0.000001"
assert_eq "1.5e18"              "1500000000000000000"
assert_eq "-0"                  "0"
assert_eq "0.0000001"           "0.0000001"
assert_eq "1e-300"              "1e-300"     # too wide to expand: exponent stays

echo "== v1.3.0: new builtin math functions =="
assert_eq "cbrt(27)"          "3"
assert_eq "cbrt(-8)"          "-2"
assert_eq "isprime(97)"       "1"
assert_eq "isprime(1)"        "0"
assert_eq "isprime(0)"        "0"
assert_eq "isprime(100)"      "0"
assert_eq "nextprime(20)"     "23"
assert_eq "prevprime(100)"    "97"
assert_eq "nextprime(2)"      "3"
assert_eq "prevprime(3)"      "2"
assert_eq "nextprime(0.5)"    "2"
assert_eq "prevprime(4)"      "3"
assert_err "prevprime(2)"
assert_eq "fact(5)"           "120"
assert_eq "fact(4)"           "24"
assert_eq "fact(20)"          "2432902008176640000"
assert_eq "fact(30)"          "2.65252859812e+32"
assert_eq "100!"              "9.33262154439e+157"
assert_err "fact(171)"
assert_eq "prevprime(2.5)"     "2"
assert_eq "prevprime(2.9)"     "2"
assert_eq "prevprime(3.5)"     "3"
assert_eq "prevprime(4)"       "3"
assert_eq "prevprime(3)"       "2"
assert_eq "prevprime(2.1)"     "2"
assert_err "isprime(2.5)"
assert_err "prevprime(-5)"
assert_err "prevprime(0.5)"
assert_eq "isprime(-7)"        "1"
assert_eq "gcd(12,18)"        "6"
assert_eq "lcm(4,6)"          "12"
assert_eq "clamp(5,3,7)"      "5"
assert_eq "clamp(2,3,7)"      "3"
assert_eq "clamp(9,3,7)"      "7"
assert_eq "sign(-3)"          "-1"
assert_eq "sign(0)"           "0"
assert_eq "sign(42)"          "1"
assert_eq "ncr(5,2)"          "10"
assert_eq "npr(5,2)"          "20"
assert_eq "log2(8)"           "3"
assert_eq "log2(1024)"        "10"
assert_approx "cot(pi/4)"     "1"
assert_approx "csc(pi/2)"     "1"
assert_approx "sec(pi)"       "-1"
assert_approx "asinh(0)"      "0"
assert_approx "acosh(1)"      "0"
assert_approx "atanh(0)"      "0"
assert_eq "normpdf(0,0,1)" "0.398942280401"
assert_eq "normcdf(1.96,0,1)" "0.975002104852"
assert_eq "binompdf(2,3,0.5)" "0.375"
assert_eq "binomcdf(2,3,0.5)" "0.875"
assert_eq "binompdf(0,10,0)" "1"
assert_eq "binompdf(10,10,1)" "1"
assert_eq "binomcdf(9,10,1)" "0"
assert_err "binompdf(1,1000001,0.5)"
assert_eq "poissonpdf(0,2)" "0.135335283237"
assert_eq "poissoncdf(0,2)" "0.135335283237"
assert_eq "det2(1,2,3,4)"   "-2"
assert_eq "det3(1,2,3,0,1,4,5,6,0)" "1"
assert_eq "divcount(12)"     "6"
assert_eq "totient(18)"      "6"
assert_eq "modpow(7,3,9)"    "1"
assert_eq "floordiv(13,4)"   "3"
assert_eq "ceildiv(13,4)"    "4"
assert_err "normpdf(0,0,0)"
assert_err "binompdf(4,3,0.5)"

echo "== persistent user vars survive restart =="
mkdir -p "$TMPDIR/plusa-persist"
HOME="$TMPDIR/plusa-persist" timeout 10 bash -c 'printf "x=42\ny=2*x+1\nquit\n" | "'"$BIN"'"' >/dev/null 2>&1
persisted=$(HOME="$TMPDIR/plusa-persist" timeout 10 bash -c 'printf "x\ny\nquit\n" | "'"$BIN"'"' 2>&1 | sed 's/\x1b\[[0-9;?]*[a-zA-Z]//g' | grep -E "= ")
if printf '%s\n' "$persisted" | awk '/42/{found42=1; next} /85/{if(found42) passed=1} END{exit !passed}'; then
  PASS=$((PASS + 1))
else
  fail "persist user vars -> got: $persisted"
fi

echo "== v1.3.0: physical constants are baked in =="
assert_approx "G"             "6.6743e-11"
assert_eq "c"                 "299792458"
assert_approx "h"             "6.62607015e-34"
assert_approx "sigma"         "5.670374419e-8"
assert_approx "NA"            "6.02214076e23"
assert_approx "kB"            "1.380649e-23"
assert_approx "u"             "1.6605390666e-27"

echo "== stats command =="
stats_out=$(HOME="$TMPDIR/plusa-persist" timeout 10 bash -c 'printf "stats 1 2 3 4\nquit\n" | "'"$BIN"'"' 2>&1 | sed 's/\x1b\[[0-9;?]*[a-zA-Z]//g')
if printf '%s\n' "$stats_out" | grep -q "mean" && printf '%s\n' "$stats_out" | grep -q "2.5" && printf '%s\n' "$stats_out" | grep -qE "1\.1180"; then
  PASS=$((PASS + 1))
else
  fail "stats 1 2 3 4 -> got: $stats_out"
fi

echo "== table command =="
table_out=$(HOME="$TMPDIR/plusa-persist" timeout 10 bash -c 'printf "table x^2 0 2 1\nquit\n" | "'"$BIN"'"' 2>&1 | sed 's/\x1b\[[0-9;?]*[a-zA-Z]//g')
if printf '%s\n' "$table_out" | grep -q "f(x)" && printf '%s\n' "$table_out" | grep -qE '[[:space:]]4$' && printf '%s\n' "$table_out" | grep -qE '[[:space:]]1$'; then
  PASS=$((PASS + 1))
else
  fail "table x^2 0 2 1 -> got: $table_out"
fi

echo "== table clamps huge row counts =="
tiny_out=$(HOME="$TMPDIR/plusa-persist" timeout 10 bash -c 'printf "table x 0 1 1e-300\nquit\n" | "'"$BIN"'"' 2>&1 | sed 's/\x1b\[[0-9;?]*[a-zA-Z]//g')
tiny_rows=$(printf '%s\n' "$tiny_out" | grep -cE '^[[:space:]]+[0-9]')
if [ "$tiny_rows" -eq 100 ]; then
  PASS=$((PASS + 1))
else
  fail "table 1e-300 step -> $tiny_rows rows (want 100): $tiny_out"
fi

echo "== 2026 overhaul: audit fix — user function is not shadowed by a same-named variable =="
# Before the fix, Call::eval checked variables (implicit multiplication)
# before user functions, so `f=5` hijacked every later f(...) call.
assert_eq "f(x)=x^2;f=5;f(3)" "9"
assert_eq "g=2;g(x)=x*3;g(4)" "12"
assert_eq "w(x)=x+1;w(2);w=99;w(3)" "4"
assert_err "f(x)=x^2;f=5;f(3,4)"   # wrong arity still reports against the function
# implicit multiplication must survive when no function owns the name:
assert_eq "x=5;x(3)" "15"

echo "== 2026 overhaul: audit fix — ncr/npr exact integer combinatorics =="
# The old double loop rounded at every step; ncr(56,24) came out one whole
# unit high (…276 instead of the exact …275).
assert_eq "ncr(56,24)" "4355031703297275"
assert_eq "ncr(56,25)" "5574440580220512"
assert_eq "ncr(52,4)" "270725"
assert_eq "ncr(100,50)" "1.00891344546e+29"
assert_eq "npr(20,10)" "670442572800"
assert_eq "ncr(0,0)" "1"
assert_eq "ncr(7,0)" "1"
assert_eq "npr(7,0)" "1"
assert_eq "ncr(10,10)" "1"
assert_eq "npr(5,5)" "120"
assert_eq "ncr(9,4)" "126"
assert_eq "npr(1e300,2)" "inf"      # beyond exact range: old double path, inf
assert_err "ncr(3,5)"
assert_err "ncr(-1,1)"
assert_err "npr(2.5,1)"

echo "== 2026 overhaul: hyperbolic / trunc / atan2 / mean (with did-you-mean) =="
assert_eq "sinh(0)" "0"
assert_eq "cosh(0)" "1"
assert_eq "tanh(0)" "0"
assert_approx "sinh(1)" "1.1752011936"
assert_approx "atan2(1,1)" "0.785398163397"
assert_approx "atan2(1,0)" "1.570796326795"
assert_eq "trunc(2.7)" "2"
assert_eq "trunc(-2.7)" "-2"
assert_eq "trunc(0.9)" "0"
assert_eq "mean(1,2,3)" "2"
assert_eq "mean(4)" "4"
assert_eq "mean(2,4,6,8)" "5"
assert_repl "deg atan2(1,1)" 'deg\natan2(1,1)\nquit\n' atan2-a "45"
suggest_out=$(eval_out "sqr(4)")
if printf '%s\n' "$suggest_out" | grep -qF "did you mean 'sqrt'"; then PASS=$((PASS + 1));
else fail "sqr(4) did not suggest sqrt: $suggest_out"; fi
assert_err "sinh(x)=x+1"   # builtins stay unshadowable…
assert_err "mean(x)=x"     # …including the variadic ones
assert_err "gcd(a,b)=a"

echo "== 2026 overhaul: variadic log(x, base) / gcd / lcm + gamma =="
assert_eq "log(8,2)" "3"
assert_eq "log(9,3)" "2"
assert_eq "log(1000,10)" "3"
assert_eq "log(100)" "2"             # one-arg form unchanged (log10)
assert_eq "log(2)" "0.301029995664"
assert_err "log(0)"
assert_err "log(-4)"
assert_err "log(100,1)"
assert_err "log(100,-2)"
assert_err "log(4,1,1)"              # more than two args
assert_eq "gcd(12,18)" "6"           # two-arg form unchanged
assert_eq "gcd(12,18,8)" "2"
assert_eq "gcd(7)" "7"
assert_eq "gcd(0,5,3)" "1"
assert_eq "lcm(4,6)" "12"
assert_eq "lcm(2,3,4)" "12"
assert_eq "lcm(0,5)" "0"
assert_eq "gamma(5)" "24"
assert_eq "gamma(1)" "1"
assert_eq "gamma(2)" "1"
assert_eq "gamma(0.5)" "1.77245385091"
assert_eq "gamma(-0.5)" "-3.54490770181"
assert_err "gamma(0)"                # poles at non-positive integers
assert_err "gamma(-2)"

echo "== 2026 overhaul: error carets point at the offending token =="
assert_caret_at() { # <expr> <expected caret line>
  local out caret
  out=$(eval_out "$1")
  caret=$(printf '%s\n' "$out" | sed -n '2p')
  if [ "$caret" = "$2" ]; then PASS=$((PASS + 1));
  else fail "$1 -> caret line '$caret' expected '$2'"; fi
}
assert_caret_at "1+zzz" "  ^"        # unknown variable: caret on the name
assert_caret_at "10*(qq+1)" "    ^"
assert_caret_at "sqrt(zz)" "     ^"  # inside an argument
assert_caret_at "sqr(4)" "^"         # unknown function: caret on the call

echo "== 2026 overhaul: mode oct =="
assert_repl "mode oct"             'mode oct\n15\nquit\n'   oct-a "0o17"
assert_repl "mode oct zero"        'mode oct\n0\nquit\n'    oct-b "0o0"
assert_repl "mode oct keeps decimals" 'mode oct\n1.5\nquit\n' oct-c "1.5"
assert_repl "mode oct 255"         'mode oct\n255\nquit\n'  oct-d "0o377"
assert_repl "mode oct rejects junk" 'mode octt\n1\nquit\n'  oct-e "1"
# persistence: mode oct written to config is restored in a fresh session
# and in --eval alike.
oct_home="$TMPDIR/plusa-oct-p"
printf 'mode oct\nquit\n' | HOME="$oct_home" timeout 10 "$BIN" >/dev/null 2>&1
oct_got=$(printf '15\nquit\n' | HOME="$oct_home" timeout 10 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g' | sed -n 's/^= //p' | tail -1)
if [ "$oct_got" = "0o17" ]; then PASS=$((PASS + 1));
else fail "mode oct did not persist -> got '$oct_got'"; fi
oct_eval=$(HOME="$oct_home" timeout 10 "$BIN" --eval "15" 2>&1)
if [ "$oct_eval" = "0o17" ]; then PASS=$((PASS + 1));
else fail "--eval did not restore mode oct -> got '$oct_eval'"; fi

echo "== 2026 overhaul: multi-line continuation on open '(' =="
assert_repl "continuation joins lines" '(1 +\n2) * 3\nquit\n'        cont-a "9"
assert_repl "continuation in expressions" '2 * (3 +\n4)\nquit\n'     cont-b "14"
assert_repl "multi-line function def" 'f(x) = (x^2 +\n1) * 2\nf(3)\nquit\n' cont-c "20"
repl_out=$(printf '1+(2\n\n7*6\nquit\n' | HOME="$TMPDIR/plusa-cont-d" timeout 10 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g')
if printf '%s\n' "$repl_out" | grep -qF "(cancelled)" && printf '%s\n' "$repl_out" | grep -qF "= 42"; then
  PASS=$((PASS + 1))
else
  fail "empty continuation line did not cancel cleanly: $repl_out"
fi

echo "== 2026 overhaul: builtins command + persistent history =="
repl_out=$(printf 'builtins\nquit\n' | HOME="$TMPDIR/plusa-bi" timeout 10 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g')
if printf '%s\n' "$repl_out" | grep -qF "built-in functions" \
   && printf '%s\n' "$repl_out" | grep -qF "sqrt/1" \
   && printf '%s\n' "$repl_out" | grep -qF "gamma/1" \
   && printf '%s\n' "$repl_out" | grep -qF "min/1+"; then
  PASS=$((PASS + 1))
else
  fail "builtins listing incomplete: $repl_out"
fi
repl_out=$(printf 'builtins + 1\nquit\n' | HOME="$TMPDIR/plusa-bi2" timeout 10 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g')
if printf '%s\n' "$repl_out" | grep -qF "unknown name: builtins"; then
  PASS=$((PASS + 1))
else
  fail "builtins + 1 was swallowed instead of evaluating"
fi
hist_home="$TMPDIR/plusa-hist"
mkdir -p "$hist_home"   # saveHistory writes straight into $HOME (no mkdir -p there)
printf '40+2\nquit\n' | HOME="$hist_home" timeout 10 "$BIN" >/dev/null 2>&1
hist_out=$(printf 'history\nquit\n' | HOME="$hist_home" timeout 10 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g')
if printf '%s\n' "$hist_out" | grep -qF "40+2"; then
  PASS=$((PASS + 1))
else
  fail "history did not persist across sessions: $hist_out"
fi

echo "== 2026 audit: crash class — huge inputs must error cleanly, never SIGSEGV =="
# Unary/'='/BinOp chains recurse the parser/evaluator once per token; before
# the per-statement token cap these overflowed the 8 MB stack (60k '=' chain
# segfaulted via --eval; 500k '+' chain and 200k '-' chain via paste).
chain_ok=$(awk 'BEGIN{for(i=0;i<2000;i++)printf "1+"; print "1"}')
assert_eq "$chain_ok" "2001"    # 3999 tokens: still under the cap, must work
chain_bad=$(awk 'BEGIN{for(i=0;i<3000;i++)printf "1+"; print "1"}')
chain_out=$("$BIN" --eval "$chain_bad" 2>&1) || true
if printf '%s\n' "$chain_out" | grep -qF "expression too long"; then
  PASS=$((PASS + 1))
else
  fail "3000-term chain did not report 'expression too long': $(printf '%s' "$chain_out" | tail -1)"
fi
# eval-depth guard: callDepth (64) alone does not bound eval recursion when
# bodies carry deep chains; the call-left chain accumulates depth per level.
deep_def=$(awk 'BEGIN{printf "f(x)=f(x)"; for(i=0;i<2000;i++) printf "+1"; print ""}')
deep_out=$(printf '%s\nf(1)\n' "$deep_def" | HOME="$TMPDIR/plusa-deep" timeout 30 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g')
if printf '%s\n' "$deep_out" | grep -qE "nested too deeply|recursion too deep"; then
  PASS=$((PASS + 1))
else
  fail "deep function recursion did not error gracefully: $(printf '%s' "$deep_out" | tail -1)"
fi

echo "== 2026 audit: did-you-mean bounds — noise and giant-identifier hangs =="
# 2-char names matched almost everything (levenshtein-2 hits like zz -> 'G');
# and a megabyte identifier used to run an O(n^2) levenshtein -> hang.
zz_out=$(eval_out "1+zz")
if printf '%s\n' "$zz_out" | grep -qF "did you mean"; then
  fail "short-name suggestion noise leaked through: $zz_out"
else
  PASS=$((PASS + 1))
fi
awk 'BEGIN{for(i=0;i<40000;i++)printf "a"; print "=1"; for(i=0;i<40000;i++)printf "b"; print ""}' > "$TMPDIR/plusa-hugename.txt"
echo quit >> "$TMPDIR/plusa-hugename.txt"
hang_out=$(HOME="$TMPDIR/plusa-hn" timeout 30 "$BIN" < "$TMPDIR/plusa-hugename.txt" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g')
if printf '%s\n' "$hang_out" | grep -qF "unknown name:"; then
  PASS=$((PASS + 1))
else
  fail "giant identifier did not produce a clean unknown-name error (hang?)"
fi

echo "== 2026 audit: error carets — multi-statement offset + wide chars =="
# Parser columns are per-statement and per-byte; carets must land on the full
# line, shifted past earlier statements, in rendered terminal cells.
assert_caret_at "1+1; zz" "     ^"    # caret under z (col 6), not col 1
assert_caret_at "1;zzz" "  ^"         # caret under first z of stmt 2
assert_caret_at "1+1; 中" "     ^"    # CJK at col 6 (byte) = cell 6
assert_caret_at "1 + 中 + zz" "    ^" # error on 中 itself, ASCII prefix aligns
assert_caret_at "é+zz" "^"            # 2-byte latin at col 1

echo "== 2026 audit: empty / separator-only input is a silent no-op =="
# evalLine used to return a fabricated 0 for zero-statement input.
empty_out=$("$BIN" --eval "" 2>&1)
if [ -z "$empty_out" ]; then PASS=$((PASS + 1)); else fail "--eval '' printed '$empty_out'"; fi
semi_out=$("$BIN" --eval ";" 2>&1)
if [ -z "$semi_out" ]; then PASS=$((PASS + 1)); else fail "--eval ';' printed '$semi_out'"; fi
json_empty=$("$BIN" --json --eval "" 2>&1)
if [ -z "$json_empty" ]; then PASS=$((PASS + 1)); else fail "--json --eval '' printed '$json_empty'"; fi
repl_out=$(printf ';\n1\nquit\n' | HOME="$TMPDIR/plusa-empty" timeout 10 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g')
if printf '%s\n' "$repl_out" | grep -qE "^= 0$" || ! printf '%s\n' "$repl_out" | grep -qF "= 1"; then
  fail "REPL bare ';' fabricated a result or broke normal eval"
else
  PASS=$((PASS + 1))
fi

echo "== 2026 audit: built-in function names are not assignable variables =="
# sqrt=5 used to create a variable while sqrt(4) kept calling the builtin:
# one name, two meanings.
assert_err "sqrt=5"
assert_err "min=5"
assert_err "log=2"
assert_eq "f(x)=x^2;f=5;f(3)" "9"   # user functions stay as they were (not shadowed)

echo "== 2026 audit: mode oct survives the settings menu =="
# The settings menu saved the radix with an inline ternary that predated oct
# and silently rewrote mode=dec on every theme switch.
oct_home="$TMPDIR/plusa-oct-settings"
printf 'mode oct\nsettings\n1\nmono\nquit\nquit\n' | HOME="$oct_home" timeout 10 "$BIN" >/dev/null 2>&1
if grep -q "^mode=oct$" "$oct_home/.config/plusalator/config" 2>/dev/null \
   && grep -q "^theme=mono$" "$oct_home/.config/plusalator/config" 2>/dev/null; then
  PASS=$((PASS + 1))
else
  fail "settings-menu theme switch clobbered mode oct: $(cat "$oct_home/.config/plusalator/config" 2>/dev/null)"
fi

echo "== 2026 audit: strict numeric command arguments =="
# bench/primes/factorize/stats silently accepted "12abc" (stol/stoll/>> take
# the leading number); plot/table were already strict via parseIntArg.
bench_out=$(printf 'bench 1+ 12abc\nquit\n' | HOME="$TMPDIR/plusa-bench" timeout 60 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g')
if printf '%s\n' "$bench_out" | grep -qF "unknown name: abc" && ! printf '%s\n' "$bench_out" | grep -qF "evals"; then
  PASS=$((PASS + 1))
else
  fail "bench accepted '12abc' as an eval count: $bench_out"
fi
pr_out=$(printf 'primes 12abc\nquit\n' | HOME="$TMPDIR/plusa-pr" timeout 10 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g')
if printf '%s\n' "$pr_out" | grep -qF "invalid integer: 12abc"; then
  PASS=$((PASS + 1))
else
  fail "primes accepted '12abc': $pr_out"
fi
fac_out=$(printf 'factorize 9x\nquit\n' | HOME="$TMPDIR/plusa-fac" timeout 10 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g')
if printf '%s\n' "$fac_out" | grep -qF "invalid integer: 9x"; then
  PASS=$((PASS + 1))
else
  fail "factorize accepted '9x': $fac_out"
fi
st_out=$(printf 'stats 1 2 3x\nquit\n' | HOME="$TMPDIR/plusa-st" timeout 10 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g')
if printf '%s\n' "$st_out" | grep -qF "stats: not a number: 3x"; then
  PASS=$((PASS + 1))
else
  fail "stats silently dropped junk '3x': $st_out"
fi
st2_out=$(printf 'stats 1,2,3\nquit\n' | HOME="$TMPDIR/plusa-st2" timeout 10 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g')
if printf '%s\n' "$st2_out" | grep -qE "mean +2"; then
  PASS=$((PASS + 1))
else
  fail "stats 1,2,3 regression: $st2_out"
fi
assert_err "modpow(2.5,3,7)"   # non-integer base used to truncate to 2 silently
assert_eq "modpow(-2,3,7)" "6" # negative integer base still works
assert_err "0x"                # bare radix prefixes are malformed, not zero
assert_err "0b"
assert_err "0o"
assert_eq "0x7ff" "2047"       # valid literals unaffected

echo "== 2026 audit: long history lines survive restart intact =="
# fgets' 4096-byte buffer split longer entries into two bogus lines.
hl_home="$TMPDIR/plusa-hlong"
mkdir -p "$hl_home"   # saveHistory writes straight into $HOME (no mkdir -p there)
nines=$(awk 'BEGIN{for(i=0;i<4500;i++)printf "9"}')
{ printf '%s\n' "$nines"; echo quit; } | HOME="$hl_home" timeout 30 "$BIN" >/dev/null 2>&1
hist_out=$(printf 'history\nquit\n' | HOME="$hl_home" timeout 10 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g')
if printf '%s\n' "$hist_out" | awk '/^1  /{ if (length($0) >= 4410) ok=1 } END{exit !ok}'; then
  PASS=$((PASS + 1))
else
  fail "long history entry was split/clipped"
fi

echo "== 2026 audit: status line keeps its last character =="
# resize() counted bytes while the width came from a cell count: the 2-byte
# '·' made every status lose its final byte ("0 func" instead of "0 funcs").
st_line=$(printf 'quit\n' | HOME="$TMPDIR/plusa-stl" timeout 10 "$BIN" 2>&1 | sed 's/\x1b\[[0-9;]*[A-Za-z]//g' | grep -m1 "vars")
case "$st_line" in
  *funcs) PASS=$((PASS + 1));;
  *) fail "status line truncated: '$st_line'";;
esac

echo "== 2026 audit: tab separates command from argument =="
assert_repl "tab-separated mode" 'mode\toct\n15\nquit\n' tab-a "0o17"

echo "== 2026 audit: external SIGINT must resume the REPL, never exit (raw mode) =="
# ISIG is off in the editor, so read() got the raw SIGINT interruption: the
# EINTR return looked like EOF and quit the loop. Needs a pty to reproduce.
if command -v python3 >/dev/null 2>&1 && python3 -c 'import pty' 2>/dev/null; then
  cat > "$TMPDIR/plusa-sigint.py" <<'PYEOF'
import os, pty, signal, sys, time, select
home, binpath = sys.argv[1], sys.argv[2]
os.makedirs(home, exist_ok=True)
pid, fd = pty.fork()
if pid == 0:
    os.environ["HOME"] = home
    try:
        os.execv(binpath, [binpath])
    except Exception:
        os._exit(127)
def drain(t=0.3):
    end = time.time() + t
    while time.time() < end:
        if select.select([fd], [], [], 0.05)[0]:
            try:
                if not os.read(fd, 65536):
                    break
            except OSError:
                break
def alive():
    w, _ = os.waitpid(pid, os.WNOHANG)
    return w != pid
time.sleep(1.0); drain()
os.write(fd, b"1+1\n"); time.sleep(0.4); drain()
os.write(fd, b"abc"); time.sleep(0.3)
os.kill(pid, signal.SIGINT)          # external interrupt mid-edit
time.sleep(0.6); drain(0.4)
survived = alive()
if survived:
    os.write(fd, b"\n"); time.sleep(0.4); drain()   # submit the pending "abc" line
    os.write(fd, b"quit\n"); time.sleep(0.5)
    try:
        os.waitpid(pid, 0)
    except ChildProcessError:
        pass
os._exit(0 if survived else 1)
PYEOF
  sig_home=$(mktemp -d "$TMPDIR/plusa-sigint.XXXXXX")
  sig_rc=0
  timeout 30 python3 "$TMPDIR/plusa-sigint.py" "$sig_home" "$(pwd)/plusalator" >/dev/null 2>&1 || sig_rc=1
  if [ "$sig_rc" = 0 ]; then PASS=$((PASS + 1));
  else fail "external SIGINT during editing must resume the REPL, not exit it"; fi
else
  echo "(skipped: python3/pty unavailable)"
fi

echo
echo "RESULT: $PASS passed, $FAIL failed"
[ "$FAIL" = "0" ]
