#!/usr/bin/env bash
# Runs the host-tool tests (stdlib only). Usage: bash tests/tools/run.sh
set -e
cd "$(dirname "$0")"
python3 -m unittest -v test_analyst test_bridge
echo "TOOLS TESTS: ALL PASS"
