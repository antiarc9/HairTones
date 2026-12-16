cmake_minimum_required(VERSION 3.21)

project(HairTones VERSION 1.1.0 LANGUAGES CXX)

# CommonLibSSE-NG 7.2.0, copied from Lustre (plugin/lib).
set(BUILD_TESTS OFF CACHE BOOL "Disable CommonLibSSE tests" FORCE)
set(COMMONLIB_PREBUILT ON CACHE BOOL "Use the pinned CommonLibSSE release build when compatible" FORCE)
add_subdirectory(lib/CommonLibSSE-NG)
if(NOT COMMAND add_commonlibsse_plugin)
    include(lib/CommonLibSSE-NG/cmake/CommonLibSSE.cmake)
endif()

add_commonlibsse_plugin(HairTones
    NAME HairTones
    AUTHOR "HairTones"
    VERSION ${PROJECT_VERSION}
    SOURCES
        src/main.cpp
        src/Compose.cpp
)
target_compile_features(HairTones PRIVATE cxx_std_23)
target_include_directories(HairTones PRIVATE src)
target_precompile_headers(HairTones PRIVATE src/PCH.h)
target_compile_definitions(HairTones PRIVATE HAIRTONES_VERSION="${PROJECT_VERSION}")
# DirectXTex: CPU decoding of the hair DDS files (every BC format); no D3D calls are used from it.
find_package(directxtex CONFIG REQUIRED)
target_link_libraries(HairTones PRIVATE Microsoft::DirectXTex)
# Offline test of the colour code (not shipped): makes a preview picture from a hair DDS.
add_executable(HairTonesTest tools/compose_test.cpp src/Compose.cpp)
target_compile_features(HairTonesTest PRIVATE cxx_std_23)
target_include_directories(HairTonesTest PRIVATE src)
target_link_libraries(HairTonesTest PRIVATE Microsoft::DirectXTex)
