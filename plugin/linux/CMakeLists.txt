# Carries the prebuilt libdng_decoder_native.so into the host app's build
# output directory, and builds the one plugin class (ceyx_display_plugin.cc)
# that registers native display surfaces as Flutter GL textures.
#
# Mirrors the siblings in this package: windows/CMakeLists.txt
# (`ceyx_bundled_libraries`), macOS (ceyx.podspec, `vendored_libraries`) and
# Android (build.gradle, `jniLibs`).
#
# The Flutter tooling requires CMake 3.14+ (same floor as every other
# `linux/CMakeLists.txt` template Flutter generates for plugins) — do not raise
# this.
cmake_minimum_required(VERSION 3.14)

project(ceyx_library LANGUAGES CXX)

# ---------------------------------------------------------------------------
# CRITICAL: name contract
#
# pubspec.yaml declares `pluginClass`, so the host's generated
# linux/flutter/generated_plugins.cmake treats this package as a
# method-channel plugin:
#
#   foreach(plugin ${FLUTTER_PLUGIN_LIST})
#     add_subdirectory(flutter/ephemeral/.plugin_symlinks/${plugin}/linux plugins/${plugin})
#     target_link_libraries(${BINARY_NAME} PRIVATE ${plugin}_plugin)
#     list(APPEND PLUGIN_BUNDLED_LIBRARIES $<TARGET_FILE:${plugin}_plugin>)
#     list(APPEND PLUGIN_BUNDLED_LIBRARIES ${${plugin}_bundled_libraries})
#   endforeach(plugin)
#
# `${plugin}` resolves to the pubspec package name `ceyx`, so the target must
# be named `ceyx_plugin` and the library list `ceyx_bundled_libraries`. With
# any other name CMake does not error, `flutter build linux` succeeds, and the
# .so is silently never copied next to the executable — the failure only shows
# up later as a runtime `DynamicLibrary.open` error. Do not rename either; do
# not drop PARENT_SCOPE.
# ---------------------------------------------------------------------------

set(PLUGIN_NAME "ceyx_plugin")
add_library(${PLUGIN_NAME} SHARED "ceyx_display_plugin.cc")
apply_standard_settings(${PLUGIN_NAME})
set_target_properties(${PLUGIN_NAME} PROPERTIES CXX_VISIBILITY_PRESET hidden)
target_compile_definitions(${PLUGIN_NAME} PRIVATE FLUTTER_PLUGIN_IMPL)
target_include_directories(${PLUGIN_NAME} INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}/include")
# libepoxy resolves GL entry points in the engine's context; the engine uses
# it too, and libgtk-3-dev (a Flutter Linux build prerequisite) pulls it in.
find_package(PkgConfig REQUIRED)
pkg_check_modules(CEYX_EPOXY REQUIRED IMPORTED_TARGET epoxy)
target_link_libraries(${PLUGIN_NAME} PRIVATE flutter PkgConfig::GTK PkgConfig::CEYX_EPOXY
  ${CMAKE_DL_LIBS})

# The .so is produced by the Linux Build (Vulkan native) workflow, which writes
# native/build-linux/libdng_decoder_native.so, and is committed here afterwards.
# Until it is committed, Libraries/ holds only .gitkeep. That is deliberate and
# it fails LOUDLY, not silently: Halcyon's linux/CMakeLists.txt runs
# `install(FILES "${bundled_library}" ...)` over PLUGIN_BUNDLED_LIBRARIES, which
# errors on a missing file at install time.
#
# ORDERING CONTRACT: `linux: ffiPlugin: true` in pubspec.yaml and the committed
# .so must reach the default branch TOGETHER. Landing the platform declaration
# first turns every consuming `flutter build linux` red until the binary
# follows.
#
# GLOB, NOT a hardcoded single-file list (task #18, 2026-09-01): since the
# Linux leg started building the HEIF stack (92a234c), dng_decoder_native.so
# dynamically links libheif.so.1/libde265.so.0 (LGPL-3 requires they stay
# separate shared libraries -- see
# native/third_party/heif-dist-linux/PROVENANCE.md), and a bundle missing
# either one fails to dlopen with an error naming only the decoder. Mirrors
# windows/CMakeLists.txt's `file(GLOB ... *.dll)` derivation: globbing what is
# actually staged here (by cmake/heif.cmake's UNIX-AND-NOT-APPLE POST_BUILD
# copy) is the single decision point, rather than a second hand-maintained
# list of "which .so files to ship" that can drift from it.
#
# CONFIGURE_DEPENDS re-runs the glob when the directory changes, so a .so
# committed after the first configure is still picked up.
file(GLOB ceyx_bundled_libraries_local CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/Libraries/*.so"
     "${CMAKE_CURRENT_SOURCE_DIR}/Libraries/*.so.*")

if(NOT ceyx_bundled_libraries_local)
    message(FATAL_ERROR
        "ceyx/plugin/linux: no bundled libraries found in "
        "${CMAKE_CURRENT_SOURCE_DIR}/Libraries/.\n"
        "Expected at least libdng_decoder_native.so plus its libheif.so.1 "
        "and libde265.so.0 dependencies.")
endif()

set(ceyx_have_decoder FALSE)
foreach(_lib IN LISTS ceyx_bundled_libraries_local)
    get_filename_component(_libname "${_lib}" NAME)
    if(_libname STREQUAL "libdng_decoder_native.so")
        set(ceyx_have_decoder TRUE)
    endif()
endforeach()
if(NOT ceyx_have_decoder)
    message(FATAL_ERROR
        "ceyx/plugin/linux: Libraries/ has files but none is named "
        "libdng_decoder_native.so -- refusing to ship a bundle with no "
        "decoder (found: ${ceyx_bundled_libraries_local}).")
endif()

set(ceyx_bundled_libraries ${ceyx_bundled_libraries_local} PARENT_SCOPE)
