# display.cmake - link wiring of the display surface (native/src/display).
#
# The sources themselves are picked up by pipeline.cmake's GLOB_RECURSE over
# src/; each backend/adapter translation unit compiles to nothing outside its
# platform. This file adds what those translation units link against: the
# operating system's GPU sharing API on every platform, and the Vulkan
# headers where Vulkan is the GPU API. The Vulkan loader itself is opened at
# runtime (display_surface_vulkan_<os>.cpp), never linked, so the Linux
# library keeps no libvulkan dependency.

if(NOT DNG_HOST_GENERATORS_ONLY)
target_include_directories(dng_decoder_native PRIVATE ${SRC_DIR}/display)

if(APPLE)
    find_library(COREVIDEO_LIBRARY CoreVideo)
    find_library(IOSURFACE_LIBRARY IOSurface)
    target_link_libraries(dng_decoder_native ${COREVIDEO_LIBRARY} ${IOSURFACE_LIBRARY})
else()
    find_path(CEYX_VULKAN_HEADERS_DIR vulkan/vulkan.h
        HINTS "$ENV{VULKAN_SDK}/Include" "$ENV{VULKAN_SDK}/include")
    if(NOT CEYX_VULKAN_HEADERS_DIR)
        message(FATAL_ERROR
            "Vulkan headers (vulkan/vulkan.h) not found. Install the Vulkan SDK "
            "(Windows, sets VULKAN_SDK) or libvulkan-dev (Linux); the Android NDK "
            "sysroot ships them.")
    endif()
    target_include_directories(dng_decoder_native PRIVATE ${CEYX_VULKAN_HEADERS_DIR})
    if(ANDROID)
        # libandroid exports the AHardwareBuffer API (API 26+) including
        # AHardwareBuffer_fromHardwareBuffer, which libnativewindow lacks.
        find_library(ANDROID_LIBRARY android)
        target_link_libraries(dng_decoder_native ${ANDROID_LIBRARY})
    elseif(WIN32)
        target_link_libraries(dng_decoder_native d3d11 dxgi)
    endif()
endif()
endif() # NOT DNG_HOST_GENERATORS_ONLY
