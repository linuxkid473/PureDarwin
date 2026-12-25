# Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
{ stdenv
, lib
, cmake
, ninja
, pkg-config
, ldid
, nativeMesonTools
, darwinCrossToolchain
, nativeLd
, libSystem
, libcxxDylib
, libcxxabiDylib
, corefoundation
, foundation
, libobjc
, appleSdk
, sdl2
, openal
, freetype
, libpng
, zlib
  # the driver SuperTux draws with is found at run time, this one is only linked against
, mesa
, superTux
, physfs
, fmt
, glm
, SDL2_image
, libogg
, libvorbis
, targetTriple ? "x86_64-apple-darwin20.4"
}:

# SuperTux in an ordinary window, drawn with OpenGL ES 2.0: what a GPU as old as the Raspberry Pi 3's still does.
# /Applications/SuperTux.app; the libraries nothing else uses are linked in
let
  cross = import ../nix/cross.nix {
    inherit lib darwinCrossToolchain nativeLd libSystem libcxxDylib libcxxabiDylib targetTriple appleSdk pkg-config cmake;
  };

  static = { pname, from, deps ? [ ], cmakeFlags ? [ ], postPatch ? "", cflags ? "" }: stdenv.mkDerivation {
    pname = "puredarwin-supertux-${pname}";
    inherit (from) version src;
    inherit postPatch;
    nativeBuildInputs = [ cmake ninja pkg-config ];
    dontUseCmakeConfigure = true;
    configurePhase = ''
      runHook preConfigure
      cat > puredarwin-toolchain.cmake <<'EOF'
      ${cross.cmakeToolchain}
      EOF
      cmake -S . -B build-pd -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE=$PWD/puredarwin-toolchain.cmake \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX=$out \
        -DCMAKE_INSTALL_LIBDIR=lib \
        -DCMAKE_PREFIX_PATH="${lib.concatStringsSep ";" deps}" \
        -DCMAKE_C_FLAGS="${cross.cflags} ${cflags}" \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
        -DBUILD_SHARED_LIBS=OFF \
        -DBUILD_TESTING=OFF \
        ${lib.escapeShellArgs cmakeFlags}
      runHook postConfigure
    '';
    buildPhase = "runHook preBuild; ninja -C build-pd; runHook postBuild";
    installPhase = "runHook preInstall; ninja -C build-pd install; runHook postInstall";
    dontFixup = true;
    meta = { inherit (from.meta) license; platforms = lib.platforms.unix; };
  };

  physfsStatic = static {
    pname = "physfs";
    from = physfs;
    cmakeFlags = [ "-DPHYSFS_BUILD_SHARED=OFF" "-DPHYSFS_BUILD_TEST=OFF" "-DPHYSFS_BUILD_DOCS=OFF" ];
    # Foundation finds the preferences folder. No CDs, so no IOKit
    cflags = "-DPHYSFS_NO_CDROM_SUPPORT=1 -I${foundation}/usr/include -I${corefoundation}/include -I${libobjc}/usr/include";
  };
  fmtStatic = static { pname = "fmt"; from = fmt; cmakeFlags = [ "-DFMT_TEST=OFF" "-DFMT_DOC=OFF" ]; };
  glmHeaders = static { pname = "glm"; from = glm; cmakeFlags = [ "-DGLM_BUILD_LIBRARY=OFF" "-DGLM_BUILD_TESTS=OFF" ]; };
  oggStatic = static { pname = "libogg"; from = libogg; cmakeFlags = [ "-DINSTALL_DOCS=OFF" ]; };
  vorbisStatic = static { pname = "libvorbis"; from = libvorbis; deps = [ oggStatic ]; };
  imageStatic = static {
    pname = "sdl2-image";
    from = SDL2_image;
    deps = [ "${sdl2}/usr" ];
    # PNG and JPEG through the stb_image it carries
    cmakeFlags = [ "-DSDL2IMAGE_SAMPLES=OFF" "-DSDL2IMAGE_BACKEND_IMAGEIO=OFF" "-DSDL2IMAGE_BACKEND_STB=ON"
      "-DSDL2IMAGE_VENDORED=OFF" "-DSDL2IMAGE_AVIF=OFF" "-DSDL2IMAGE_TIF=OFF" "-DSDL2IMAGE_WEBP=OFF" "-DSDL2IMAGE_JXL=OFF" ];
  };
  deps = [ physfsStatic fmtStatic glmHeaders oggStatic vorbisStatic imageStatic "${sdl2}/usr" "${openal}/usr" freetype libpng zlib ];
in
stdenv.mkDerivation {
  pname = "puredarwin-supertux";
  inherit (superTux) version src;
  nativeBuildInputs = [ cmake ninja pkg-config ];
  dontUseCmakeConfigure = true;

  postPatch = ''
    # OpenGL ES 2.0 off Android and the web too
    substituteInPlace CMakeLists.txt \
      --replace-fail 'elseif(NOT EMSCRIPTEN)
      set(OpenGL_GL_PREFERENCE "LEGACY")' 'elseif(USE_OPENGLES2 AND NOT EMSCRIPTEN)
      set(HAVE_OPENGL YES)
    elseif(NOT EMSCRIPTEN)
      set(OpenGL_GL_PREFERENCE "LEGACY")' \
      --replace-fail 'if(HAVE_OPENGL AND NOT ANDROID)' 'if(USE_OPENGLES2 AND NOT ANDROID)
        target_link_libraries(supertux2 PUBLIC ${mesa}/usr/lib/libGLESv2.2.dylib)
      elseif(HAVE_OPENGL AND NOT ANDROID)'
    substituteInPlace src/video/gl.hpp --replace-fail '#  include <SDL_opengles2.h>' '#  include <GLES2/gl2.h>
    #  include <GLES2/gl2ext.h>'
    # every GPU here takes textures of any size: rounded up to powers of two they do not fit the Pi's memory
    substituteInPlace src/video/glutil.hpp \
      --replace-fail '#if defined(USE_OPENGLES2) || defined(USE_OPENGLES1) || defined(HAVE_EPOXY)
      return true;' '#if defined(USE_OPENGLES2)
      return false;
    #elif defined(USE_OPENGLES1) || defined(HAVE_EPOXY)
      return true;'
    # the GLES 2 shader has no blur behind menus, and setting a uniform that is not there does nothing
    substituteInPlace src/video/gl/gl_program.hpp \
      --replace-fail 'return check_valid(m_blur_location, "blur");' 'return m_blur_location;' \
      --replace-fail 'return check_valid(m_backbuffer_location, "backbuffer");' 'return m_backbuffer_location;' \
      --replace-fail 'return check_valid(m_fragcoord2uv_location, "fragcoord2uv");' 'return m_fragcoord2uv_location;' \
      --replace-fail 'return check_valid(m_displacement_texture_location, "displacement_texture");' 'return m_displacement_texture_location;' \
      --replace-fail 'return check_valid(m_framebuffer_texture_location, "framebuffer_texture");' 'return m_framebuffer_texture_location;' \
      --replace-fail 'return check_valid(m_displacement_animate_location, "displacement_animate");' 'return m_displacement_animate_location;' \
      --replace-fail 'return check_valid(m_is_displacement_location, "is_displacement");' 'return m_is_displacement_location;'
    # "Fancy Effects" draws the scene into a texture first and looks three textures up for every pixel, for the
    # ripples of water. The VideoCore IV is too slow for that: it is off until asked for, with a shader to match
    cat > data/shader/shader100-plain.frag <<'EOF'
    #version 100

    precision mediump float;

    uniform sampler2D diffuse_texture;
    uniform float game_time;
    uniform vec2 animate;

    varying vec2 texcoord_var;
    varying vec4 diffuse_var;

    void main(void)
    {
      gl_FragColor = diffuse_var * texture2D(diffuse_texture, texcoord_var.st + (animate * game_time));
    }
    EOF
    # its own default is SDL's renderer, in a window too big for this GPU to keep up with
    substituteInPlace src/supertux/gameconfig.cpp \
      --replace-fail 'fancy_gfx(true),' 'fancy_gfx(false),' \
      --replace-fail 'video(VideoSystem::VIDEO_SDL),' 'video(VideoSystem::VIDEO_OPENGL33CORE),' \
      --replace-fail 'window_size(1280, 800),' 'window_size(800, 600),'
    substituteInPlace src/video/gl/gl_program.cpp \
      --replace-fail '#include "video/gl/gl_program.hpp"' '#include "video/gl/gl_program.hpp"
    #include "supertux/gameconfig.hpp"
    #include "supertux/globals.hpp"' \
      --replace-fail '"shader/shader100.frag"' 'g_config->fancy_gfx ? "shader/shader100.frag" : "shader/shader100-plain.frag"'
    # vertices go from the game's memory, which Mesa packs together, not through new buffers for every draw
    substituteInPlace src/video/gl/gl_vertex_arrays.cpp \
      --replace-fail 'glBindBuffer(GL_ARRAY_BUFFER, m_positions_buffer);
      glBufferData(GL_ARRAY_BUFFER, size, data, GL_DYNAMIC_DRAW);' 'glBindBuffer(GL_ARRAY_BUFFER, 0);' \
      --replace-fail 'glVertexAttribPointer(loc, 2, GL_FLOAT, GL_FALSE, 0, nullptr);' \
        'glVertexAttribPointer(loc, 2, GL_FLOAT, GL_FALSE, 0, data);' \
      --replace-fail 'glBindBuffer(GL_ARRAY_BUFFER, m_texcoords_buffer);
      glBufferData(GL_ARRAY_BUFFER, size, data, GL_DYNAMIC_DRAW);' 'glBindBuffer(GL_ARRAY_BUFFER, 0);'
    # built without networking, so without libcurl
    substituteInPlace src/util/file_system.cpp --replace-fail '#include <curl/curl.h>' '#ifdef HAVE_CURL
    #include <curl/curl.h>
    #endif'
    # SDL2 here has neither the program's folder nor joysticks
    substituteInPlace src/supertux/main.cpp \
      --replace-fail 'char* basepath_c = SDL_GetBasePath();' 'char* basepath_c = SDL_strdup(PHYSFS_getBaseDir());' \
      --replace-fail 'if (SDL_Init(flags) < 0)' 'if (SDL_Init(flags & ~(SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER | SDL_INIT_HAPTIC)) < 0)'
  '';

  configurePhase = ''
    runHook preConfigure
    cat > puredarwin-toolchain.cmake <<'EOF'
    ${cross.cmakeToolchain}
    EOF
    export PKG_CONFIG_LIBDIR=/nonexistent
    frameworks="-F${foundation}/System/Library/Frameworks -F${corefoundation}/System/Library/Frameworks"
    libs="-L${foundation}/usr/lib -L${corefoundation}/usr/lib -L${libobjc}/usr/lib $frameworks -lFoundation -lCoreFoundation -lobjc"
    cmake -S . -B build -G Ninja \
      -DCMAKE_TOOLCHAIN_FILE=$PWD/puredarwin-toolchain.cmake \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX=/Applications \
      -DCMAKE_PREFIX_PATH="${lib.concatStringsSep ";" deps}" \
      -DCMAKE_CXX_FLAGS="${cross.cxxflags} -I${mesa}/usr/include" \
      -DCMAKE_EXE_LINKER_FLAGS="${cross.ldflags} ${cross.cxxlibs} $libs -lSystem" \
      -DFREETYPE_LIBRARY=${freetype}/lib/libfreetype.a \
      -DFREETYPE_INCLUDE_DIRS=${freetype}/include/freetype2 \
      -DPNG_LIBRARY=${libpng}/lib/libpng16.a -DPNG_PNG_INCLUDE_DIR=${libpng}/include \
      -DZLIB_LIBRARY=${zlib}/lib/libz.a -DZLIB_INCLUDE_DIR=${zlib}/include \
      -DDISABLE_CPACK_BUNDLING=ON \
      -DUSE_OPENGLES2=ON \
      -DUSE_STATIC_SIMPLESQUIRREL=ON \
      -DBUILD_SHARED_LIBS=OFF \
      -DENABLE_NETWORKING=OFF \
      -DENABLE_DISCORD=OFF \
      -DBUILD_TESTS=OFF \
      -DSUPERTUX_PCH=OFF
    # the build machine's paths stay out of the program, and PhysFS names the app's folder, not the program's
    sed -i 's|^#define INSTALL_SUBDIR_SHARE .*|#define INSTALL_SUBDIR_SHARE "Contents/Resources/data"|; s|^#define BUILD_DATA_DIR .*|#define BUILD_DATA_DIR "/nonexistent"|; s|^#define BUILD_CONFIG_DATA_DIR .*|#define BUILD_CONFIG_DATA_DIR "/nonexistent"|' build/config.h
    runHook postConfigure
  '';

  buildPhase = ''
    runHook preBuild
    ninja -C build supertux2
    runHook postBuild
  '';

  installPhase = ''
    runHook preInstall
    app=$out/Applications/SuperTux.app/Contents
    mkdir -p $app/MacOS $app/Resources
    cp build/supertux2 $app/MacOS/SuperTux
    cp -R data $app/Resources/data
    chmod -R u+w $app
    find $app/Resources/data -name CMakeLists.txt -delete
    cp data/images/engine/icons/supertux.icns LICENSE.txt $app/Resources/
    cat > $app/Info.plist <<'EOF'
    <?xml version="1.0" encoding="UTF-8"?>
    <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
    <plist version="1.0">
    <dict>
    	<key>CFBundleExecutable</key>
    	<string>SuperTux</string>
    	<key>CFBundleIconFile</key>
    	<string>supertux.icns</string>
    	<key>CFBundleIdentifier</key>
    	<string>org.supertuxproject.SuperTux</string>
    	<key>CFBundleName</key>
    	<string>SuperTux</string>
    	<key>CFBundlePackageType</key>
    	<string>APPL</string>
    	<key>CFBundleShortVersionString</key>
    	<string>${superTux.version}</string>
    </dict>
    </plist>
    EOF
    int=${nativeMesonTools}/bin/install_name_tool
    for l in $(${nativeMesonTools}/bin/otool -L $app/MacOS/SuperTux | awk '/@rpath/ { print $1 }'); do
      $int -change "$l" "/usr/lib/''${l#@rpath/}" $app/MacOS/SuperTux
    done
    ${nativeMesonTools}/bin/otool -L $app/MacOS/SuperTux
    ${ldid}/bin/ldid -S $app/MacOS/SuperTux
    runHook postInstall
  '';

  dontFixup = true;
  dontStrip = true;

  meta = with lib; {
    description = "SuperTux, the jump'n'run game, on OpenGL ES 2.0";
    homepage = "https://www.supertux.org";
    license = with licenses; [ gpl3Plus cc-by-sa-40 ];
    platforms = platforms.unix;
  };
}
