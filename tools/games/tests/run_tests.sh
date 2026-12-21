#!/usr/bin/env bash
# Run the tools/games fixture tests (host-only, no VM/network needed).
set -euo pipefail
DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
python3 -m unittest discover -s "$DIR" -p 'test_*.py' -v
