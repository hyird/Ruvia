cmake_minimum_required(VERSION 3.28)
project(ruvia_allocator_consumer LANGUAGES CXX)

set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
find_package(ruvia CONFIG REQUIRED COMPONENTS core)

# Selecting the wrong installed backend must fail at link time, even when
# mimalloc itself is available to the consumer.
target_link_libraries(ruvia::detail_core_allocator_mimalloc INTERFACE ruvia_test_wrong_allocator_backend)

add_executable(allocator_consumer ../../core/system_allocator.cpp)
target_link_libraries(allocator_consumer PRIVATE ruvia::core)
set_property(TARGET allocator_consumer PROPERTY RUVIA_CORE_USE_SYSTEM_ALLOCATOR ON)
enable_testing()
add_test(NAME allocator_consumer COMMAND allocator_consumer)
set_tests_properties(allocator_consumer PROPERTIES TIMEOUT 5)
