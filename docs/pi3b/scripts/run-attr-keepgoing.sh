#!/bin/bash
# usage: run-attr-keepgoing.sh <tree> <flake-attr>   (inside the OrbStack VM) like run-attr.sh but keeps building after a failure
cd "$1" || exit 2
nix build ".#$2" --no-link --print-out-paths --print-build-logs -L --keep-going
echo "NIX_EXIT=$?"
