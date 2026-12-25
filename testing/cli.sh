#!/bin/bash
set -eu
client=$1
dir=$(mktemp -d)
trap 'rm -rf -- "$dir"' EXIT
export HOME="$dir"
unset CODEX_HOME

# A fresh home stops connection attempts at sign-in, before desktop or network access.
expect_connection() {
  if "$client" "$@" </dev/null 2>"$dir/error"; then
    echo "Expected an immediate connection for: $*" >&2
    exit 1
  fi
  grep -Fq 'Cannot open ~/.codex/auth.json' "$dir/error"
}
expect_connection
expect_connection --mic
expect_connection --mic-target test
expect_connection hello
CODEX_HOME="" expect_connection

mkdir "$dir/custom home"
printf '%s\n' '{"tokens":{"access_token":""}}' > "$dir/custom home/auth.json"
if CODEX_HOME="$dir/custom home" "$client" </dev/null 2>"$dir/error"; then exit 1; fi
grep -Fq 'Missing Codex access token' "$dir/error"

for level in xlow low medium high xhigh default; do
  printf '/effort %s\nexit\n' "$level" |
    "$client" --effort "$level" --repl >"$dir/output" 2>"$dir/error"
  grep -Fq "[effort] $level on next connection" "$dir/output"
done

for level in '' invalid HIGH 'low high'; do
  if "$client" --effort "$level" --help >/dev/null 2>"$dir/error"; then exit 1; fi
  grep -Fq 'Invalid effort level' "$dir/error"

  # Missing and invalid levels stay local and leave the REPL usable.
  printf '/effort %s\n/effort medium\nexit\n' "$level" |
    "$client" --repl >"$dir/output" 2>"$dir/error"
  grep -Fq 'Invalid effort level' "$dir/error"
  test "$(grep -Fc '[effort]' "$dir/output")" -eq 1
  grep -Fq '[effort] medium on next connection' "$dir/output"
  if grep -Fq 'Cannot open ~/.codex/auth.json' "$dir/error"; then exit 1; fi
done

if "$client" --timeout 1 "" </dev/null 2>"$dir/error"; then exit 1; fi
grep -Fq '8192 UTF-8 bytes' "$dir/error"

# Listing inputs without a PipeWire server leaves the microphone and session idle.
printf '/mic-list\n/mic-status\nexit\n' |
  PIPEWIRE_REMOTE="$dir/missing" "$client" --repl >"$dir/output" 2>"$dir/error"
grep -Eq 'No audio inputs found|Cannot query PipeWire audio sources' "$dir/output"
grep -q 'Microphone inactive' "$dir/output"
if grep -Fq 'Cannot open ~/.codex/auth.json' "$dir/error"; then exit 1; fi

expect_repl_connection() {
  printf '/disconnect\nexit\n' | "$client" --repl "$@" 2>"$dir/error"
  test "$(grep -Fc 'Cannot open ~/.codex/auth.json' "$dir/error")" -eq 1
}
expect_repl_connection --mic
expect_repl_connection --mic-target test

test -s "$dir/.skydive-niri.sqlite3"

# Oversized text must not trigger sign-in or prevent the next REPL command.
printf '%08193d\n/mic-status\nexit\n' 0 | "$client" --repl >"$dir/output" 2>"$dir/error"
grep -q 'Microphone inactive' "$dir/output"
grep -Fq '8192 UTF-8 bytes' "$dir/error"
if grep -Fq 'Cannot open ~/.codex/auth.json' "$dir/error"; then exit 1; fi
