# Synopsys DesignWare USB 2.0 OTG host controller (Raspberry Pi 1-3) with the small host stack a keyboard needs
add_kext_bundle(PDDwcOtg.kext INFO_PLIST Info.plist KERNEL_PRIVATE
    BUNDLE_IDENTIFIER org.puredarwin.driver.PDDwcOtg BUNDLE_VERSION 1.0.0)
set_property(TARGET PDDwcOtg.kext PROPERTY OUTPUT_NAME PDDwcOtg)

target_sources(PDDwcOtg.kext PRIVATE
    PDDwcOtg.cpp
    PDDwcOtgHID.cpp
    PDDwcOtgLan.cpp
    PDDwcOtgNet.cpp
)

# <IOKit/network/...> as IONetworkingFamily's own CMakeLists.txt provides it
set(PUREDARWIN_DWCOTG_SHIM_DIR "${CMAKE_CURRENT_BINARY_DIR}/shim-include")
set(PUREDARWIN_IONF_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../Network/IONetworkingFamily")
file(MAKE_DIRECTORY "${PUREDARWIN_DWCOTG_SHIM_DIR}/IOKit/network")
foreach(hdr
    IOBasicOutputQueue.h IOEthernetController.h IOEthernetInterface.h
    IOEthernetStats.h IOGatedOutputQueue.h IOKernelDebugger.h
    IOMbufMemoryCursor.h IOMbufQueue.h IONetworkController.h
    IONetworkControllerPrivate.h IONetworkData.h IONetworkDebug.h
    IONetworkInterface.h IONetworkMedium.h IONetworkStack.h
    IONetworkStats.h IONetworkTypesPrivate.h IONetworkUserClient.h
    IOOutputQueue.h IOPacketQueue.h)
    file(CREATE_LINK "${PUREDARWIN_IONF_SRC_DIR}/${hdr}"
        "${PUREDARWIN_DWCOTG_SHIM_DIR}/IOKit/network/${hdr}" SYMBOLIC)
endforeach()

target_include_directories(PDDwcOtg.kext PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${PUREDARWIN_DWCOTG_SHIM_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../xnu/EXTERNAL_HEADERS
    ${CMAKE_CURRENT_SOURCE_DIR}/../../Input/IOHIDFamily/IOHIDSystem
    ${CMAKE_CURRENT_SOURCE_DIR}/../../Input/IOHIDFamily/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../Input/IOHIDFamily/IOHIDFamily
    ${CMAKE_CURRENT_SOURCE_DIR}/../../Input/IOHIDFamily
)
target_link_libraries(PDDwcOtg.kext PRIVATE xnu_kernel_private_headers)
# IONetworkingFamily is built with its private SPI, a subclass must be too or their vtables disagree
target_compile_definitions(PDDwcOtg.kext PRIVATE __PRIVATE_SPI__)
target_compile_options(PDDwcOtg.kext PRIVATE
    "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/../../Input/IOHIDFamily/include/pd_hid_compat.h"
    -Wno-sign-conversion -Wno-implicit-int-conversion -Wno-shorten-64-to-32 -Wno-unused-function)
set_property(TARGET PDDwcOtg.kext PROPERTY CXX_STANDARD 14)
add_dependencies(PDDwcOtg.kext IONetworkingFamily.kext)
install(TARGETS PDDwcOtg.kext DESTINATION System/Library/Extensions COMPONENT BaseSystem)
