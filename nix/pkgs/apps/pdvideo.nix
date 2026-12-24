# Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
{ stdenv
, lib
, darwinCrossToolchain
, nativeLd
, nativeMesonTools
, ldid
, libSystem
, appleSdk
, ffmpeg
, wayland
, waylandScanner
, waylandProtocols
, libdrm
, audiotoolbox
, corefoundation
, src ? ../../../src/Userspace/pdvideo
, targetTriple ? "arm64-apple-darwin20.4"
}:

# the Raspberry Pi 3's video player window: decoded and converted by the VideoCore IV, shown as a dma-buf
stdenv.mkDerivation {
  pname = "puredarwin-pdvideo";
  version = "0.1";
  inherit src;
  dontConfigure = true;
  dontFixup = true;
  dontStrip = true;
  nativeBuildInputs = [ waylandScanner ];

  buildPhase = ''
    runHook preBuild
    export SDK="${appleSdk}/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk"
    cc=${darwinCrossToolchain}/bin/${targetTriple}-clang
    protocols=${waylandProtocols}/share/wayland-protocols
    for x in stable/xdg-shell/xdg-shell:xdg-shell \
        unstable/xdg-decoration/xdg-decoration-unstable-v1:xdg-decoration-v1 \
        unstable/linux-dmabuf/linux-dmabuf-unstable-v1:linux-dmabuf-v1; do
      wayland-scanner client-header $protocols/''${x%:*}.xml ''${x#*:}-client-protocol.h
      wayland-scanner private-code $protocols/''${x%:*}.xml ''${x#*:}-protocol.c
    done
    for f in *.c; do
      $cc -isysroot "$SDK" -mmacosx-version-min=26.5 -D_DARWIN_C_SOURCE -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 \
        -fno-stack-protector -O2 -Wall \
        -I. -I${../../../src/Kernel/Extensions/Platform/PDBcm2835VCHIQ} \
        -I${../../../src/Kernel/Extensions/Graphics/PDDRMvc4/include/uapi/drm} -I${libdrm}/include/libdrm \
        -I${ffmpeg}/usr/include -I${audiotoolbox}/usr/include -I${corefoundation}/include \
        -I${wayland}/include -I${libSystem}/usr/include \
        -c "$f" -o "''${f%.c}.o"
    done
    $cc -isysroot "$SDK" -mmacosx-version-min=26.5 -fuse-ld=${nativeLd}/bin/ld -nostdlib \
      -L${libSystem}/usr/lib -L${ffmpeg}/usr/lib -L${wayland}/lib \
      -Wl,-dylib_file,/usr/lib/system/libdyld.dylib:${libSystem}/usr/lib/system/libdyld.dylib \
      -Wl,-platform_version,macos,26.5,26.5 \
      -F${audiotoolbox}/System/Library/Frameworks -framework AudioToolbox \
      -L${corefoundation}/usr/lib -lCoreFoundation \
      *.o -lavformat -lavcodec -lswresample -lavutil -lwayland-client -lSystem -o pdvideo
    ${nativeMesonTools}/bin/install_name_tool -change @rpath/libwayland-client.0.dylib \
      /usr/lib/libwayland-client.0.dylib pdvideo
    ${ldid}/bin/ldid -S pdvideo
    runHook postBuild
  '';

  installPhase = ''
    runHook preInstall
    install -Dm755 pdvideo $out/usr/bin/pdvideo
    runHook postInstall
  '';

  meta = with lib; {
    description = "Video player window using the Raspberry Pi VideoCore IV";
    license = licenses.bsd2;
    platforms = platforms.unix;
  };
}
