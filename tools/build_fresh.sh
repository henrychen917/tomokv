#!/bin/bash
# Check both object graphs without running the phony strict-engine recursion.
# -o strict-engine alone would miss stale strict sources: check its real targets first.
set -eu
make -q BUILD_ROOT="$PWD/build/strict-engine" TOMO_STRICT_BUILD=1 TOMO_STRICT_ENGINE=1 \
    TOMO_STRICT_RECURSION=1 strict-engine-objects
make -q -o strict-engine all
