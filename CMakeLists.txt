cmake_minimum_required(VERSION 3.24)
project(libpng_cpp LANGUAGES C CXX)

include(FetchContent)
include(GNUInstallDirs)
FetchContent_Declare(libpng
    GIT_REPOSITORY https://github.com/pnggroup/libpng.git
    GIT_TAG        v1.6.59 # .github/upstream-check.sh reads and bumps this line
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none # only downloads; added below, where EXCLUDE_FROM_ALL can be given
)
FetchContent_Declare(zlib
    GIT_REPOSITORY https://github.com/madler/zlib.git
    GIT_TAG        v1.3.2 # the tag of zlib-cpp
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none
)
FetchContent_MakeAvailable(libpng zlib)

# Static libraries only: no tools, no tests. EXCLUDE_FROM_ALL also drops the install rules of both: ours below put
# everything where it cannot overwrite a system libpng or zlib.
set(ZLIB_BUILD_SHARED OFF)
set(ZLIB_BUILD_TESTING OFF)
set(ZLIB_INSTALL OFF)
if(NOT TARGET zlibstatic) # zlib-cpp in the same project adds the same one
    add_subdirectory(${zlib_SOURCE_DIR} ${zlib_BINARY_DIR} EXCLUDE_FROM_ALL)
endif()
set(PNG_SHARED OFF)
set(PNG_FRAMEWORK OFF)
set(PNG_TESTS OFF)
set(PNG_TOOLS OFF)
# The default configuration as a ready file: else libpng makes the same one with awk, when there is an awk.
set(PNG_LIBCONF_HEADER ${libpng_SOURCE_DIR}/scripts/pnglibconf.h.prebuilt)
# Answers libpng's find_package(ZLIB), so it needs no system zlib. It only compiles against zlib here, never links.
set(ZLIB_INCLUDE_DIR ${zlib_SOURCE_DIR})
set(ZLIB_LIBRARY zlibstatic)
add_subdirectory(${libpng_SOURCE_DIR} ${libpng_BINARY_DIR} EXCLUDE_FROM_ALL)
# First, so these win when the user's project has already found a system zlib.
target_include_directories(png_static BEFORE PRIVATE ${zlib_BINARY_DIR} ${zlib_SOURCE_DIR})

# The objects of both as one library of our own: libpng and zlib-cpp already export their targets, and CMake refuses
# to generate when a target is in two export sets.
add_library(libpng_cpp_c STATIC $<TARGET_OBJECTS:png_static> $<TARGET_OBJECTS:zlibstatic>)
set_target_properties(libpng_cpp_c PROPERTIES LINKER_LANGUAGE C)
target_include_directories(libpng_cpp_c PUBLIC
    $<BUILD_INTERFACE:${libpng_SOURCE_DIR}>
    $<BUILD_INTERFACE:${libpng_BINARY_DIR}> # pnglibconf.h
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/libpng_cpp>)

# C++17 stand-ins for std::expected and std::span (header-only; the header picks std:: when it can).
# SOURCE_SUBDIR points nowhere on purpose: we only need their headers, not their CMake projects.
FetchContent_Declare(tl_expected
    GIT_REPOSITORY https://github.com/TartanLlama/expected.git
    GIT_TAG        v1.3.1
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_Declare(span_lite
    GIT_REPOSITORY https://github.com/martinmoene/span-lite.git
    GIT_TAG        v0.11.0
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_MakeAvailable(tl_expected span_lite)

add_library(libpng_cpp INTERFACE)
add_library(libpng_cpp::libpng_cpp ALIAS libpng_cpp) # same name as after find_package
target_include_directories(libpng_cpp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${tl_expected_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${span_lite_SOURCE_DIR}/include>
    # libpng_cpp/ first: our png.h and stand-ins win over other copies in the same prefix
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/libpng_cpp>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(libpng_cpp INTERFACE libpng_cpp_c)
target_compile_features(libpng_cpp INTERFACE cxx_std_17)

# cmake --install, then find_package(libpng_cpp CONFIG) + libpng_cpp::libpng_cpp.
install(FILES include/png.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
# libpng's headers and the stand-ins in a subdirectory, so they never overwrite another package's copy of the same
# files (a system libpng installs png.h too).
install(FILES ${libpng_SOURCE_DIR}/png.h ${libpng_SOURCE_DIR}/pngconf.h ${libpng_BINARY_DIR}/pnglibconf.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/libpng_cpp)
install(FILES ${tl_expected_SOURCE_DIR}/include/tl/expected.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/libpng_cpp/tl)
install(FILES ${span_lite_SOURCE_DIR}/include/nonstd/span.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/libpng_cpp/nonstd)
install(TARGETS libpng_cpp libpng_cpp_c EXPORT libpng_cpp-targets)
install(EXPORT libpng_cpp-targets NAMESPACE libpng_cpp:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/libpng_cpp)
install(FILES cmake/libpng_cpp-config.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/libpng_cpp)

enable_testing()
add_executable(png_test test/png_test.cpp)
target_link_libraries(png_test PRIVATE libpng_cpp)
if(MINGW) # else code in the libstdc++ DLL does not see the test's operator new
    target_link_options(png_test PRIVATE -static)
endif()
add_test(NAME png_test COMMAND png_test)
# What libpng prints on stderr when a program sets no handlers.
set_tests_properties(png_test PROPERTIES FAIL_REGULAR_EXPRESSION "libpng (warning|error)")
