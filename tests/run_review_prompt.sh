#!/bin/bash
set -euo pipefail
root="$(cd -- "$(dirname -- "$0")/.." && pwd)"
work="$(mktemp -d /tmp/xntfs-review-tests.XXXXXXXX)"
trap 'rm -r -- "$work"' EXIT
xcrun swiftc -parse-as-library -swift-version 5 -default-isolation MainActor \
    -target "$(uname -m)-apple-macos15.4" \
    "$root/Shared/DiagnosticRecorder.swift" "$root/xntfs/Model/NTFSDevice.swift" \
    "$root/xntfs/Services/"*.swift "$root/tests/test_review_prompt.swift" \
    -o "$work/test-review"
"$work/test-review"
