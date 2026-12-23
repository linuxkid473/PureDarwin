add_kext_bundle(PDBcm2835VCHIQ.kext INFO_PLIST Info.plist KERNEL_PRIVATE
    BUNDLE_IDENTIFIER org.puredarwin.kext.PDBcm2835VCHIQ BUNDLE_VERSION 1.0.0)
set_property(TARGET PDBcm2835VCHIQ.kext PROPERTY OUTPUT_NAME PDBcm2835VCHIQ)

target_sources(PDBcm2835VCHIQ.kext PRIVATE PDBcm2835VCHIQ.cpp)
target_link_libraries(PDBcm2835VCHIQ.kext PRIVATE xnu_kernel_private_headers)
target_compile_options(PDBcm2835VCHIQ.kext PRIVATE
    -Wno-sign-conversion -Wno-implicit-int-conversion -Wno-shorten-64-to-32)
set_property(TARGET PDBcm2835VCHIQ.kext PROPERTY CXX_STANDARD 14)

install(TARGETS PDBcm2835VCHIQ.kext DESTINATION System/Library/Extensions COMPONENT BaseSystem)
