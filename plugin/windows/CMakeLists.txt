# Carries the prebuilt dng_decoder_native.dll into the host app's build output
# directory, and builds the one plugin class (ceyx_display_plugin.cpp) that
# registers native display surfaces as Flutter GPU-surface textures.
#
# Mirrors the macOS (ceyx.podspec) and Android (build.gradle) siblings in this
# package.
#
# The Flutter tooling requires CMake 3.14+ (same floor as every other
# `windows/CMakeLists.txt` template Flutter generates for plugins) — do not
# raise this, it would break older Visual Studio toolchains.
cmake_minimum_required(VERSION 3.14)

project(ceyx_library LANGUAGES CXX)

# ---------------------------------------------------------------------------
# CRITICAL: name contract
#
# pubspec.yaml declares `pluginClass`, so the host's generated
# windows/flutter/generated_plugins.cmake treats this package as a
# method-channel plugin:
#
#   foreach(plugin ${FLUTTER_PLUGIN_LIST})
#     add_subdirectory(flutter/ephemeral/.plugin_symlinks/${plugin}/windows plugins/${plugin})
#     target_link_libraries(${BINARY_NAME} PRIVATE ${plugin}_plugin)
#     list(APPEND PLUGIN_BUNDLED_LIBRARIES $<TARGET_FILE:${plugin}_plugin>)
#     list(APPEND PLUGIN_BUNDLED_LIBRARIES ${${plugin}_bundled_libraries})
#   endforeach(plugin)
#
# `${plugin}` resolves to the pubspec package name `ceyx`, so the target must
# be named `ceyx_plugin` and the library list `ceyx_bundled_libraries`. With
# any other name CMake does not error, `flutter build windows` succeeds, and
# the DLL is silently never copied next to the exe — the failure only shows
# up later as a runtime `DynamicLibrary.open` error. Do not rename either;
# do not drop PARENT_SCOPE.
# ---------------------------------------------------------------------------

set(PLUGIN_NAME "ceyx_plugin")
add_library(${PLUGIN_NAME} SHARED
  "include/ceyx/ceyx_display_plugin_c_api.h"
  "ceyx_display_plugin.cpp"
)
apply_standard_settings(${PLUGIN_NAME})
set_target_properties(${PLUGIN_NAME} PROPERTIES CXX_VISIBILITY_PRESET hidden)
target_compile_definitions(${PLUGIN_NAME} PRIVATE FLUTTER_PLUGIN_IMPL)
target_include_directories(${PLUGIN_NAME} INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(${PLUGIN_NAME} PRIVATE flutter flutter_wrapper_plugin)

# The DLLs are produced on a Windows build machine (this repo cannot compile or
# link Windows binaries) and obtained either from a ceyx GitHub Release by
# Halcyon's scripts/build_apps.py, or by copying a CI artifact here by hand.
#
# DERIVED, NOT HAND-WRITTEN. Since the HEIF route was enabled,
# dng_decoder_native.dll dynamically imports heif.dll and libde265.dll (LGPL-3
# requires they stay separate shared libraries -- see
# native/third_party/heif-dist-windows/PROVENANCE.md), and a bundle missing
# either one fails at LoadLibrary with an error naming only the decoder. A
# second hand-maintained list of "which DLLs to ship" would be a duplicate that
# drifts from cmake/heif.cmake's staging; globbing what is actually here makes
# the placement step the single decision point.
#
# CONFIGURE_DEPENDS re-runs the glob when the directory changes, so a DLL
# fetched after the first configure is still picked up.
file(GLOB ceyx_bundled_libraries_local CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/Libraries/*.dll")

# Loud failure, deliberately. The contract comment above explains why an EMPTY
# ceyx_bundled_libraries is the worst outcome available: CMake does not error,
# `flutter build windows` succeeds, and nothing is ever copied next to the exe.
# The failure then surfaces as a runtime DynamicLibrary.open error with no
# compile-time signal pointing back here.
if(NOT ceyx_bundled_libraries_local)
    message(FATAL_ERROR
        "ceyx/plugin/windows: no bundled libraries found in "
        "${CMAKE_CURRENT_SOURCE_DIR}/Libraries/.\n"
        "Expected at least dng_decoder_native.dll plus its heif.dll and "
        "libde265.dll dependencies.\n"
        "Obtain them from the Halcyon checkout with:\n"
        "  python3 scripts/build_apps.py --fetch-native\n"
        "which downloads the pinned ceyx release assets and places all three "
        "here.")
endif()

# Named assertion for the decoder itself: a Libraries/ holding only the two
# HEIF dependencies would pass the emptiness check above and still ship an
# application with no decoder at all.
set(ceyx_have_decoder FALSE)
foreach(_lib IN LISTS ceyx_bundled_libraries_local)
    get_filename_component(_libname "${_lib}" NAME)
    if(_libname STREQUAL "dng_decoder_native.dll")
        set(ceyx_have_decoder TRUE)
    endif()
endforeach()
if(NOT ceyx_have_decoder)
    message(FATAL_ERROR
        "ceyx/plugin/windows: Libraries/ has DLLs but not "
        "dng_decoder_native.dll:\n  ${ceyx_bundled_libraries_local}")
endif()

# Printed on every configure so the shipped set is visible in the build log,
# rather than being an invisible consequence of what happened to be on disk.
# This is also what makes a stale hand-placed library AUDIBLE instead of
# silently winning over the pinned release.
message(STATUS "ceyx: bundling ${ceyx_bundled_libraries_local}")

set(ceyx_bundled_libraries
  ${ceyx_bundled_libraries_local}
  PARENT_SCOPE
)
