# Synopsys DesignWare USB 2.0 OTG host controller (Raspberry Pi 1-3) with the small host stack a keyboard needs
add_kext_bundle(PDDwcOtg.kext INFO_PLIST Info.plist KERNEL_PRIVATE
    BUNDLE_IDENTIFIER org.puredarwin.driver.PDDwcOtg BUNDLE_VERSION 1.0.0)
set_property(TARGET PDDwcOtg.kext PROPERTY OUTPUT_NAME PDDwcOtg)

target_sources(PDDwcOtg.kext PRIVATE
    PDDwcOtg.cpp
    PDDwcOtgHID.cpp
)

target_include_directories(PDDwcOtg.kext PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../IOHIDFamily/IOHIDSystem
    ${CMAKE_CURRENT_SOURCE_DIR}/../IOHIDFamily/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../IOHIDFamily/IOHIDFamily
    ${CMAKE_CURRENT_SOURCE_DIR}/../IOHIDFamily
)
target_link_libraries(PDDwcOtg.kext PRIVATE xnu_kernel_private_headers)
target_compile_options(PDDwcOtg.kext PRIVATE
    "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/../IOHIDFamily/include/pd_hid_compat.h"
    -Wno-sign-conversion -Wno-implicit-int-conversion -Wno-shorten-64-to-32 -Wno-unused-function)
set_property(TARGET PDDwcOtg.kext PROPERTY CXX_STANDARD 14)
install(TARGETS PDDwcOtg.kext DESTINATION System/Library/Extensions COMPONENT BaseSystem)
