#!/usr/bin/env bash
# Offline self-test for the SRS RPM repository policy helpers.
#
# The behaviour tests use a loopback TLS stub and a simulated build root; no
# network, container, source archive or RPM is required.
set -euo pipefail

HERE=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tmp_dir=$(mktemp -d)
trap 'rm -rf "$tmp_dir"' EXIT

fail() {
    printf 'selftest failed: %s\n' "$*" >&2
    exit 1
}

echo "== repository policy and baseline verifier =="
python3 -I "$HERE/test-configure-repos.py" || fail "repository policy tests failed"

echo "== syntax =="
for script in "$HERE"/*.sh; do
    bash -n "$script" || fail "bash syntax error in $script"
done
for module in \
    "$HERE/configure-repos.py" \
    "$HERE/verify-repository-baseline.py" \
    "$HERE/test-configure-repos.py"; do
    PYTHONPYCACHEPREFIX="$tmp_dir/pycache" python3 -m py_compile "$module" \
        || fail "python syntax error in $module"
done

echo "selftest passed"
