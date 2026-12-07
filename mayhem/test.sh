#!/usr/bin/env bash
# mayhem/test.sh — run mako's known-answer selftest (built by build.sh) and check the real
# daemon's config-error reporting. Emits CTRF.
set -uo pipefail
[ -n "${SOURCE_DATE_EPOCH:-}" ] || unset SOURCE_DATE_EPOCH
: "${SRC:=/mayhem}"
cd "$SRC"

emit_ctrf() {
  local tool="$1" passed="$2" failed="$3" skipped="${4:-0}" pending="${5:-0}" other="${6:-0}"
  local tests=$(( passed + failed + skipped + pending + other ))
  cat > "${CTRF_REPORT:-$SRC/ctrf-report.json}" <<JSON
{
  "results": {
    "tool": { "name": "$tool" },
    "summary": {
      "tests": $tests,
      "passed": $passed,
      "failed": $failed,
      "pending": $pending,
      "skipped": $skipped,
      "other": $other
    }
  }
}
JSON
  printf 'CTRF {"results":{"tool":{"name":"%s"},"summary":{"tests":%d,"passed":%d,"failed":%d,"pending":%d,"skipped":%d,"other":%d}}}\n' \
    "$tool" "$tests" "$passed" "$failed" "$pending" "$skipped" "$other"
  [ "$failed" -eq 0 ]
}

T="$SRC/mayhem/build-test"
for b in "$T/selftest" "$T/meson/mako"; do
  [ -x "$b" ] || { echo "missing $b — run mayhem/build.sh" >&2; emit_ctrf mako-selftest 0 1; exit 1; }
done

EXPECTED=23
out=$("$T/selftest" "$SRC/mayhem/tests" 2>&1); rc=$?
echo "$out"
passed=$(grep -c '^PASS ' <<<"$out")
failed=$(grep -c '^FAIL ' <<<"$out")
# A selftest that did not run every check (or failed) counts the missing ones as failures.
if [ "$rc" -ne 0 ] || [ "$passed" -ne "$EXPECTED" ]; then
  missing=$(( EXPECTED - passed - failed )); [ "$missing" -gt 0 ] && failed=$(( failed + missing ))
  [ "$failed" -eq 0 ] && failed=1
fi

# The real daemon: a config with an unknown option must be rejected with its line number.
err=$(HOME=/nonexistent "$T/meson/mako" -c "$SRC/mayhem/tests/bad-key.ini" 2>&1 >/dev/null); rc=$?
if [ "$rc" -eq 1 ] && grep -q "^\[bad-key.ini:2\] Failed to parse option 'not-an-option=1'" <<<"$err"; then
  echo "PASS mako_cli_bad_config"; passed=$((passed + 1))
else
  echo "FAIL mako_cli_bad_config (rc=$rc): $err"; failed=$((failed + 1))
fi
# --help prints the usage text.
if "$T/meson/mako" --help | grep -q '^Usage: mako \[options...\]'; then
  echo "PASS mako_cli_help"; passed=$((passed + 1))
else
  echo "FAIL mako_cli_help"; failed=$((failed + 1))
fi

emit_ctrf mako-selftest "$passed" "$failed"
