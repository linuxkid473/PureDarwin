#!/bin/bash
# builds the Pi 3 loader as a Linux Image in the OrbStack VM and copies it to artifacts/loader-pi3-image
B=/Volumes/Untitled/PD-pi3-port
PIN=NixOS/nixpkgs/8f0500b9660505dc3cb647775fe9a978a74b5283
OUT=$(orb -m puredarwin-build bash -lc "cd $B/work/xnu-loader-pi3 && nix build .#kernel-arm64-pi3 --override-input nixpkgs github:$PIN --no-link --print-out-paths 2>&1 | tail -1") || exit 1
echo "loader out=$OUT"
orb -m puredarwin-build bash -c "cp -L $OUT/boot/xnu-loader.Image $B/artifacts/loader-pi3-image/xnu-loader.Image && cp -L $OUT/boot/xnu-loader-arm64.elf $B/artifacts/loader-pi3-image/ && chmod u+w $B/artifacts/loader-pi3-image/*"
shasum -a 256 $B/artifacts/loader-pi3-image/xnu-loader.Image
