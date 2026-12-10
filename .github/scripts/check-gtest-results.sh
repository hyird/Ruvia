#!/usr/bin/env bash
set -euo pipefail

report="$1"
if ! grep -Eq '<testsuites[^>]* tests="[1-9][0-9]*"' "$report"; then
  echo "No GoogleTest cases ran: $report" >&2
  exit 1
fi
if grep -q '<skipped' "$report"; then
  echo "Behavior regression skipped: $report" >&2
  exit 1
fi
