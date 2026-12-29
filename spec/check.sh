#!/usr/bin/env bash
set -euo pipefail

SPEC_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SPEC="$SPEC_DIR/ReceiverLifecycle.tla"
CFG="${1:-$SPEC_DIR/ReceiverLifecycle.cfg}"
# TLC looks a relative -config up beside the spec, so pass it an absolute path.
CFG="$(cd "$(dirname "$CFG")" && pwd)/$(basename "$CFG")"

JAR="${TLA2TOOLS:-$HOME/.local/share/tla2tools/tla2tools-1.7.4.jar}"
EXPECTED_SHA="936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88"

if [ ! -f "$JAR" ]; then
  echo "error: tla2tools.jar v1.7.4 not found at $JAR" >&2
  echo "install user-locally with:" >&2
  echo "  mkdir -p \"$HOME/.local/share/tla2tools\" && curl -fsSL https://github.com/tlaplus/tlaplus/releases/download/v1.7.4/tla2tools.jar -o \"$JAR\"" >&2
  exit 2
fi

ACTUAL_SHA="$(shasum -a 256 "$JAR" | awk '{print $1}')"
if [ "$ACTUAL_SHA" != "$EXPECTED_SHA" ]; then
  echo "error: tla2tools.jar sha256 mismatch: got $ACTUAL_SHA, expected $EXPECTED_SHA" >&2
  exit 2
fi

if [ -n "${JAVA:-}" ]; then
  JAVA_BIN="$JAVA"
elif [ -x "/opt/homebrew/opt/openjdk@11/bin/java" ]; then
  JAVA_BIN="/opt/homebrew/opt/openjdk@11/bin/java"
elif command -v java >/dev/null 2>&1; then
  JAVA_BIN="$(command -v java)"
else
  echo "error: Java 11+ not found; set JAVA=/path/to/java or install openjdk@11 via Homebrew" >&2
  exit 2
fi

TMP_META="$(mktemp -d "${TMPDIR:-/tmp}/eta-tlc-meta.XXXXXX")"
trap 'rm -rf "$TMP_META"' EXIT

exec "$JAVA_BIN" -XX:+UseParallelGC -cp "$JAR" tlc2.TLC \
  -workers auto \
  -metadir "$TMP_META" \
  -config "$CFG" \
  "$SPEC"
