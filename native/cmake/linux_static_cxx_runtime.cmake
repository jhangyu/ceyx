# Static C++ runtime for every shipped Linux shared library (user ruling
# 2026-11-22: gcc 15 with libstdc++/libgcc linked in, glibc 2.35 floor kept).
# ONE definition, three consumers:
#   - ffi.cmake includes it for dng_decoder_native
#   - the libheif source build (manifest.toml) and the libde265 vcpkg port (linux
#     triplets) pass linux_static_cxx_runtime_project_include.cmake as
#     -DCMAKE_PROJECT_INCLUDE, which applies this list to their shared libraries
# Linking libstdc++/libgcc statically removes the GLIBCXX/CXXABI requirement on
# the system; the exclude-libs list keeps the runtime archives' symbols and the
# version script keeps std:: template instantiations out of the dynamic symbol
# table, so nothing interposes on a libstdc++ the host process loads. The
# exclusion is limited to these archives (not ALL): Halide's runtime archive
# must stay visible (AC-L3).
set(CEYX_LINUX_STATIC_CXX_RUNTIME_LINK_OPTIONS
    -static-libstdc++
    -static-libgcc
    -Wl,--exclude-libs,libstdc++.a:libsupc++.a:libgcc.a:libgcc_eh.a
    -Wl,--version-script=${CMAKE_CURRENT_LIST_DIR}/linux_hide_cxx_runtime.map)
set(CEYX_LINUX_STATIC_CXX_RUNTIME_LINK_DEPENDS
    ${CMAKE_CURRENT_LIST_DIR}/linux_hide_cxx_runtime.map)

