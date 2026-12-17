#!/bin/bash
# usage: run-attr.sh <tree> <flake-attr>   (inside the OrbStack VM) builds a flake package and prints its store path
cd "$1" || exit 2
nix build ".#$2" --no-link --print-out-paths --print-build-logs -L
echo "NIX_EXIT=$?"
