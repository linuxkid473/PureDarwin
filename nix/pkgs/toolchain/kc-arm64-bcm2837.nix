# Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
# Raspberry Pi 3B (BCM2837) boot kernel collection. Same shape as kc-arm64-t8010.nix: the codeless KPI bundles
# come from the xnu source tree with the kernel version filled in, the collection header sits at kcBase.
{ stdenv
, python3
, lib
, kcTools
, kernel
, kernelSource
, kexts
# drivers added on top: kext bundle names from the same set, or full paths to kexts built elsewhere
, extraKexts ? [ ]
# where the collection header goes: the 4K-page layout xnu-loader's pi3 platform expects (as sun50i and virt4k)
, kcBase ? null
}:

stdenv.mkDerivation {
  pname = "puredarwin-kc-arm64-bcm2837";
  version = "0.1";

  dontUnpack = true;

  buildPhase = ''
    runHook preBuild
    # the codeless KPI bundles (com.apple.kpi.*) live in the xnu tree, as in kc-arm64.nix
    KERNEL_EXTS=${kernelSource}/src/Kernel/xnu/config/System.kext/PlugIns
    KEXTS=${kexts}/System/Library/Extensions

    KERNEL_BIN=$(ls "${kernel}"/System/Library/Kernels/kernel* | head -n1)

    codeless=()
    CODELESS_DIR="$TMPDIR/puredarwin-codeless"
    mkdir -p "$CODELESS_DIR"
    for p in "$KERNEL_EXTS"/*.kext; do
      name=$(basename "$p")
      mkdir -p "$CODELESS_DIR/$name"
      sed \
        -e 's/###KERNEL_VERSION_LONG###/25.5.0/g' \
        -e 's/###KERNEL_VERSION_SHORT###/25.5/g' \
        "$p/Info.plist" > "$CODELESS_DIR/$name/Info.plist"
      codeless+=( -codeless "$CODELESS_DIR/$name" )
    done

    # PDIOSurface's PDAccelerator derives from IOAccelerator (IOGraphicsFamily): list it after that kext, the
    # collection builder resolves a superclass only from kexts listed before it
    ${kcTools}/bin/kc-builder \
      -kernel "$KERNEL_BIN" \
      -kext "$KEXTS/corecrypto.kext" \
      -kext "$KEXTS/pthread.kext" \
      -kext "$KEXTS/amfi.kext" \
      -kext "$KEXTS/Sandbox.kext" \
      -kext "$KEXTS/IOHIDFamily.kext" \
      -kext "$KEXTS/PDSerialHID.kext" \
      -kext "$KEXTS/IONetworkingFamily.kext" \
      -kext "$KEXTS/PDDwcOtg.kext" \
      -kext "$KEXTS/PDArmPlatformExpert.kext" \
      -kext "$KEXTS/IOStorageFamily.kext" \
      -kext "$KEXTS/ext4.kext" \
      -kext "$KEXTS/Ext4FileSystemDriver.kext" \
      -kext "$KEXTS/IOPCIFamily.kext" \
      -kext "$KEXTS/IOGraphicsFamily.kext" \
      -kext "$KEXTS/IOGOPFramebuffer.kext" \
      -kext "$KEXTS/PDBcm2835SD.kext" \
      -kext "$KEXTS/PDBcm2835VCHIQ.kext" \
      -kext "$KEXTS/AppleFileSystemDriver.kext" \
      -kext "$KEXTS/msdosfs.kext" \
      -kext "$KEXTS/PDIOSurface.kext" \
      -kext "$KEXTS/PDWatchdog.kext" \
      -kext "$KEXTS/PDDiskImages2.kext" \
      -kext "$KEXTS/PDLifs.kext" \
      -kext "$KEXTS/PDKeyStore.kext" \
      ${lib.concatMapStrings (k: "-kext \"" + (if lib.hasPrefix "/" k then k else "$KEXTS/" + k + ".kext") + "\" ") extraKexts}\
      "''${codeless[@]}" \
      ${lib.optionalString (kcBase != null) "-kc-base ${kcBase}"} \
      -o kernel
    # a collection whose kexts outgrow the window below the kernel overwrites the kernel at boot
    ${python3}/bin/python3 ${./kc-check.py} kernel
    runHook postBuild
  '';

  installPhase = ''
    runHook preInstall
    mkdir -p $out
    mkdir -p $out/System/Library/Kernels
    cp kernel $out/System/Library/Kernels/kernel.release.bcm2837
    cp kernel $out/kernel
    runHook postInstall
  '';

  meta = with lib; {
    description = "PureDarwin arm64 BCM2837 (Raspberry Pi 3) boot kernel collection, assembled by kc-tools' kc-builder";
    platforms = platforms.unix;
  };
}
