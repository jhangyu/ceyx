# CMAKE_PROJECT_INCLUDE hook for third-party shared libraries (libheif, libde265):
# applies the shared static-C++-runtime link options, see linux_static_cxx_runtime.cmake.
include(${CMAKE_CURRENT_LIST_DIR}/linux_static_cxx_runtime.cmake)
string(JOIN " " _ceyx_static_cxx_flags ${CEYX_LINUX_STATIC_CXX_RUNTIME_LINK_OPTIONS})
string(APPEND CMAKE_SHARED_LINKER_FLAGS " ${_ceyx_static_cxx_flags}")
