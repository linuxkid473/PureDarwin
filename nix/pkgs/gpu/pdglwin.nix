# Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT
{ stdenv, lib, darwinCrossToolchain, nativeLd, nativeMesonTools, ldid, appleSdk, libSystem
, corefoundation, foundation, libobjc, appkit, carbon, onyx2d, coretext, quartzcore
, corevideo, coregraphics, applicationservices, coreservices, windowserver, openglFramework, mesa, glu
, wayland, waylandScanner, waylandProtocols
, src
, targetTriple ? "x86_64-apple-darwin20.4" }:

# GL in a window, with the driver's name and the frame rate: pdglwin is a Wayland EGL client, pdglview an NSOpenGLView
stdenv.mkDerivation {
  pname = "puredarwin-pdglwin";
  version = "0.1";
  inherit src;
  dontConfigure = true;
  dontFixup = true;
  dontStrip = true;
  nativeBuildInputs = [ waylandScanner ];

  buildPhase = ''
    runHook preBuild
    SDK="${appleSdk}/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk"
    cc="${darwinCrossToolchain}/bin/${targetTriple}-clang -isysroot $SDK -mmacosx-version-min=26.5"
    cflags="-D_DARWIN_C_SOURCE -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -fno-stack-protector -O2 -Wall -I${libSystem}/usr/include -I${mesa}/usr/include"
    ldflags="-fuse-ld=${nativeLd}/bin/ld -nostdlib -L${libSystem}/usr/lib -Wl,-platform_version,macos,26.5,26.5 \
      -Wl,-dylib_file,/usr/lib/system/libdyld.dylib:${libSystem}/usr/lib/system/libdyld.dylib"
    protocols=${waylandProtocols}/share/wayland-protocols
    for x in stable/xdg-shell/xdg-shell:xdg-shell unstable/xdg-decoration/xdg-decoration-unstable-v1:xdg-decoration-v1; do
      wayland-scanner client-header $protocols/''${x%:*}.xml ''${x#*:}-client-protocol.h
      wayland-scanner private-code $protocols/''${x%:*}.xml ''${x#*:}-protocol.c
    done
    $cc $cflags -I. -I${wayland}/include pdglwin.c xdg-shell-protocol.c xdg-decoration-v1-protocol.c $ldflags \
      -L${wayland}/lib -L${mesa}/usr/lib -lwayland-client -lwayland-egl -lEGL -lGLESv2 -lSystem -o pdglwin
    $cc $cflags -x objective-c -fno-objc-arc -fblocks -Wno-deprecated-declarations -Wno-multichar \
      -I${libobjc}/usr/include -I${corefoundation}/include \
      -I${foundation}/usr/include -I${onyx2d}/usr/include -I${coretext}/usr/include \
      -I${quartzcore}/usr/include -I${corevideo}/usr/include -I${applicationservices}/usr/include \
      -I${coregraphics}/usr/include -I${coreservices}/usr/include -I${windowserver}/usr/include \
      -F${appkit}/System/Library/Frameworks -F${carbon}/System/Library/Frameworks \
      -F${coregraphics}/System/Library/Frameworks -F${openglFramework}/System/Library/Frameworks \
      -c pdglview.m -o pdglview.o
    $cc $ldflags -L${libobjc}/usr/lib -L${corefoundation}/usr/lib \
      -L${foundation}/usr/lib -L${appkit}/usr/lib -L${coregraphics}/usr/lib \
      -F${appkit}/System/Library/Frameworks -F${carbon}/System/Library/Frameworks \
      -Wl,-dylib_file,/usr/lib/libGL.1.dylib:${mesa}/usr/lib/libGL.1.dylib -Wl,-dylib_file,/usr/lib/libGLU.1.dylib:${glu}/usr/lib/libGLU.1.dylib \
      pdglview.o ${quartzcore}/System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore ${openglFramework}/System/Library/Frameworks/OpenGL.framework/Versions/A/OpenGL -lAppKit -lCoreGraphics -lFoundation -lCoreFoundation -lobjc -lSystem -o pdglview
    for l in libwayland-client.0 libwayland-egl.1; do
      ${nativeMesonTools}/bin/install_name_tool -change @rpath/$l.dylib /usr/lib/$l.dylib pdglwin
    done
    ${ldid}/bin/ldid -S pdglwin
    ${ldid}/bin/ldid -S pdglview
    runHook postBuild
  '';

  installPhase = ''
    runHook preInstall
    install -Dm755 -t $out/usr/bin pdglwin pdglview
    runHook postInstall
  '';

  meta = {
    description = "GL window tests: a Wayland EGL client and an NSOpenGLView";
    license = lib.licenses.mit;
    platforms = lib.platforms.unix;
  };
}
