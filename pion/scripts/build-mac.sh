#!/bin/bash
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"
mkdir -p out/Release
PIONC="${PIONC:-pionc2}"
"$PIONC" build --release . -o out/Release/recappi-poc
ls -lh out/Release/recappi-poc
