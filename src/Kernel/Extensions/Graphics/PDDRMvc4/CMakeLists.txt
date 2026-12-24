# CMakeLists.txt - the clean-room VideoCore IV driver over the vc4 uapi
# Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT
include("${CMAKE_CURRENT_SOURCE_DIR}/../../../fbsdkpi/fbsdkpi.cmake")
include("${CMAKE_CURRENT_SOURCE_DIR}/../../../fbsdkpi/drm/drm.cmake")

set(drmkmod "${PD_DRMKMOD_DIR}")
pd_drm_layout("${drmkmod}" drminc drmdefs drmopts)
pd_drm_core_includes("${drmkmod}" coreinc)

# the same linuxkpi directories add_fbsdkpi_driver gives its own objects
set(lkpiinc ${drminc}
    "${FBSDKPI_DIR}/pd/lkpi-override"
    "${FBSDKPI_DIR}/freebsd/linuxkpi/common/include"
    "${FBSDKPI_DIR}/freebsd/linuxkpi/dummy/include"
    "${FBSDKPI_DIR}/pd/fbsd-extra"
    "${FBSDKPI_DIR}/freebsd"
    "${FBSDKPI_DIR}/haiku/freebsd_iflib/compat")
set(lkpiopt "SHELL:-include ${FBSDKPI_DIR}/pd/fbsd-extra/pd_lkpi_pre.h"
    ${drmopts} -Werror=implicit-function-declaration)

set(core)
foreach(src IN LISTS PD_DRM_CORE_SOURCES)
    list(APPEND core "${drmkmod}/drivers/gpu/drm/${src}")
endforeach()
foreach(src IN LISTS PD_DRM_DMABUF_SOURCES)
    list(APPEND core "${drmkmod}/drivers/dma-buf/${src}")
endforeach()
foreach(src IN LISTS PD_DRM_VIDEO_SOURCES)
    list(APPEND core "${drmkmod}/drivers/video/${src}")
endforeach()
foreach(src IN LISTS PD_DRM_PD_SOURCES)
    list(APPEND core "${PD_DRM_DIR}/src/${src}")
endforeach()
_fbsdkpi_objects(PDDRMvc4_drm SOURCES ${core}
    INCLUDES ${lkpiinc} ${coreinc}
    DEFINITIONS FBSD_DRIVER=1 _XOPEN_SOURCE ${drmdefs}
        KBUILD_MODNAME=\"drm\" LINUXKPI_PARAM_PREFIX=drm_
    OPTIONS ${lkpiopt})

# the driver itself, see docs/pi3b/VC4-PLAN.md; mesa/ holds mesa's checks of the command lists and shaders
set(vc4src pd_vc4_drv.c pd_vc4_bo.c pd_vc4_hw.c
    mesa/vc4_gem.c mesa/vc4_validate.c mesa/vc4_render_cl.c mesa/vc4_validate_shaders.c)
list(TRANSFORM vc4src PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")
_fbsdkpi_objects(PDDRMvc4_vc4 SOURCES ${vc4src}
    INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/shim" "${CMAKE_CURRENT_SOURCE_DIR}/mesa"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/uapi" "${drmkmod}/include/uapi/drm" ${lkpiinc} ${coreinc}
    DEFINITIONS FBSD_DRIVER=1 _XOPEN_SOURCE ${drmdefs} USE_VC4_SIMULATOR
        KBUILD_MODNAME=\"vc4\" LINUXKPI_PARAM_PREFIX=vc4_
    OPTIONS ${lkpiopt})

add_fbsdkpi_driver(PDDRMvc4
    CLASS PDDRMvc4
    BUNDLE_IDENTIFIER org.puredarwin.driver.PDDRMvc4
    INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist"
    LINUXKPI_DRM
    SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/glue.c"
    LKPI_INCLUDES ${drminc}
    LKPI_DEFINITIONS ${drmdefs} KBUILD_MODNAME=\"linuxkpi\"
    LKPI_OPTIONS ${drmopts}
    OBJECTS PDDRMvc4_drm PDDRMvc4_vc4
    XNU_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/../../../fbsdkpi/xnu/PDDRMPlatformDevice.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/pd_vc4_console.cpp"
)

# the V3D attaches only when asked to with the pdvc4=1 boot-arg
target_compile_definitions(PDDRMvc4.kext PRIVATE PDDRM_OPT_IN_BOOTARG="pdvc4"
    PDDRMFramebuffer=PDDRMFramebufferVc4 PDDRMPresenter=PDDRMPresenterVc4 PDDRMModeClient=PDDRMModeClientVc4)
target_include_directories(PDDRMvc4.kext PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../IOGraphicsFamily"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../fbsdkpi/drm/include")
