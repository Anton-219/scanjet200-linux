#!/usr/bin/env bash
# End-to-end tests against the simulated scanner (no hardware needed).
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=tests/out
rm -rf "$OUT"
mkdir -p "$OUT/state"
export SCANJET_STATE_DIR="$PWD/$OUT/state"
export SCANJET_DATA_DIR="$PWD/data"
export TMPDIR="$PWD/$OUT"
export FAKE_SCAN_LOG="$PWD/$OUT/captures.log"
BIN=./scanjet200-fake
pass=0
fail=0
ok() { echo "  ok   $1"; pass=$((pass + 1)); }
bad() { echo "  FAIL $1"; fail=$((fail + 1)); }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }

echo "selftest"
check "replay programs parse" "$BIN selftest >/dev/null"

echo "list"
check "simulated scanner is found" "$BIN list | grep -q 'Scanjet 200'"

echo "uncalibrated scan"
$BIN -q scan -o "$OUT/raw.png"
check "PNG written" "[ -s $OUT/raw.png ]"
check "LINCNT patched to A4 (3508 rows × 3 lines)" "tail -1 $OUT/captures.log | grep -q '^10524 1 543$'"

echo "calibrate"
FAKE_PATTERN=white $BIN -q calibrate --dpi 300
check "shading profile saved" "[ -s $OUT/state/shading-300.bin ]"
check "dark pass ran with lamp off and 20 mm height" "grep -q '^708 0 543$' $OUT/captures.log"

echo "calibrated scans"
$BIN -q scan -o "$OUT/color.png"
$BIN -q scan --mode gray -o "$OUT/gray.png"
$BIN -q scan --mode text -o "$OUT/text.png"
$BIN -q scan --dpi 150 -o "$OUT/150.png"
$BIN -q scan --dpi 300 --height 50 -o "$OUT/strip.png"
$BIN -q scan --size letter -o "$OUT/letter.png"
FAKE_PATTERN=white $BIN -q scan -o "$OUT/white.png"
FAKE_PATTERN=white $BIN -q scan --no-shading -o "$OUT/white-raw.png"
check "unsupported dpi rejected" "! $BIN -q scan --dpi 250 -o $OUT/x.png 2>/dev/null"
check "no raw scratch left behind" "! ls $OUT/*.raw16 2>/dev/null | grep -q ."
$BIN -q scan --keep-raw -o "$OUT/keep.png"
check "--keep-raw keeps the CIS dump" "[ -s $OUT/keep.raw16 ]"

echo "machine interface (--json, exit codes)"
jsonl() { python3 -I -c 'import json,sys; ev=[json.loads(l) for l in sys.stdin]; print(ev[-1]["event"], ev[-1].get("code", ""), ev[-1].get("complete", ""))'; }
check "scan --json: stdout is JSON lines ending in done" \
    "[ \"\$($BIN --json scan --height 30 -o $OUT/j.png 2>/dev/null | jsonl)\" = 'done  True' ]"
check "status --json reports carriage and calibration" \
    "$BIN --json status | python3 -I -c 'import json,sys; d=json.load(sys.stdin); assert d[\"carriage_home\"] and d[\"calibrated\"][\"300\"]'"
expect_exit() { set +e; FAKE_FAIL=$2 $BIN --json scan -o $OUT/x.png >"$OUT/exit.json" 2>/dev/null; local rc=$?; set -e
    [ "$rc" = "$1" ] && grep -q "\"code\":\"$3\"" "$OUT/exit.json"; }
check "not connected → exit 3 not_found" "expect_exit 3 not_found not_found"
check "in use → exit 4 busy" "expect_exit 4 busy busy"
check "no permission → exit 5 permission" "expect_exit 5 access permission"
check "bad option → exit 2 usage" "{ $BIN --json scan --mode foo >/dev/null; [ \$? = 2 ]; }"
check "stream ending early → done with complete=false" \
    "[ \"\$(FAKE_SHORT=1 $BIN --json scan --height 60 -o $OUT/short.png 2>/dev/null | jsonl)\" = 'done  False' ]"
FAKE_SPL=5160 $BIN --json scan --dpi 600 -o "$OUT/cancel.png" >"$OUT/cancel.json" 2>/dev/null &
scan_pid=$!
timeout 10 bash -c "until grep -q capture $OUT/cancel.json 2>/dev/null; do sleep 0.01; done" || true
kill -INT "$scan_pid"
set +e; wait "$scan_pid"; cancel_rc=$?; set -e
check "SIGINT → parks, exit 130 cancelled, no files left" \
    "[ $cancel_rc = 130 ] && grep -q '\"phase\":\"parking\"' $OUT/cancel.json && grep -q '\"code\":\"cancelled\"' $OUT/cancel.json && ! ls $OUT/cancel.png $OUT/cancel.raw16 2>/dev/null"

echo "scan-to-pdf"
if command -v img2pdf >/dev/null; then
    pdf_out=$(SCANJET200="$PWD/$BIN" contrib/scan-to-pdf -o "$OUT/doc.pdf" -- -q --height 40 2>/dev/null </dev/null)
    check "PDF written, stdout is only its path" "[ \"$pdf_out\" = $OUT/doc.pdf ] && head -c4 $OUT/doc.pdf | grep -q '%PDF'"
    check "several pages without a terminal are refused" "! SCANJET200=$PWD/$BIN setsid contrib/scan-to-pdf -n 2 -o $OUT/x.pdf </dev/null >/dev/null 2>&1"
else
    echo "  skip img2pdf not installed"
fi

echo "image checks"
python3 -I tests/check_images.py "$OUT" && ok "image geometry and calibration" || bad "image geometry and calibration"

echo
echo "$pass passed, $fail failed"
[ "$fail" -eq 0 ]
