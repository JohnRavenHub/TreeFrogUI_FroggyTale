#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
make -f Makefile.sf3000 sf3000 "$@"
