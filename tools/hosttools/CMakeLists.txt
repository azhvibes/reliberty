# Native build of the code-generation tools the reliberty build runs on the build machine
# (they cannot come from a cross build). Configured by tools/build/container-build.sh.
cmake_minimum_required(VERSION 3.20)
project(RelibertyHostTools C CXX)

set(RELIBERTY_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
set(CMAKE_CXX_STANDARD 20)
set(BUILD_SHARED_LIBS OFF)
add_compile_options(-O3)

if(WIN32)
    # Cross-compiled for the Windows engine bundle: XenonRecomp's fmt 11.0.2 calls malloc and
    # free in format.h without including <cstdlib>, which libc++ on mingw does not pull in.
    add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include cstdlib>")
endif()

# Same order as tools/CMakeLists.txt so the shared thirdparty targets resolve identically.
add_subdirectory("${RELIBERTY_ROOT}/tools/file_to_c" file_to_c)
add_subdirectory("${RELIBERTY_ROOT}/tools/XenonRecomp" XenonRecomp)
add_subdirectory("${RELIBERTY_ROOT}/tools/XenosRecomp" XenosRecomp)

# XenonRecomp takes the config and the ppc_context.h template on its command line
# (container-build.sh writes a config with absolute paths into build/generated/).

add_executable(xex_tool xex_tool.cpp "${RELIBERTY_ROOT}/src/kernel/aes_ecb.cpp")
target_include_directories(xex_tool PRIVATE
    "${RELIBERTY_ROOT}/src"
    "${RELIBERTY_ROOT}/thirdparty/stb"
    "${RELIBERTY_ROOT}/tools/XenonRecomp/thirdparty/tiny-AES-c")
target_link_libraries(xex_tool PRIVATE XenonUtils)

add_subdirectory("${RELIBERTY_ROOT}/tools/builder" builder)

# Cross-compiled for the Windows engine bundle (container-build.sh --bundle): UTF-8 code page.
if(WIN32)
    foreach(tool XenonRecomp XenosRecomp xex_tool reliberty-builder-cli reliberty-builder reliberty-builder-packed)
        if(TARGET ${tool})
            target_sources(${tool} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/windows-utf8.rc")
        endif()
    endforeach()
endif()
