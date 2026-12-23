set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_CMAKE_SYSTEM_NAME Darwin)
if(PORT STREQUAL "brotli")
    # Encoder allocation failures must return to the request, never exit the process.
    string(APPEND VCPKG_C_FLAGS " -DBROTLI_ENCODER_CLEANUP_ON_OOM")
    string(APPEND VCPKG_CXX_FLAGS " -DBROTLI_ENCODER_CLEANUP_ON_OOM")
endif()
list(APPEND VCPKG_HASH_ADDITIONAL_FILES "${CMAKE_CURRENT_LIST_FILE}")
