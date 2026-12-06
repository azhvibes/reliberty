# Cross-compile Windows x64 with llvm-mingw (clang, lld, mingw-w64 headers and UCRT import
# libraries, libc++; tools/build/Containerfile.mingw, /opt/llvm-mingw). Unlike the MSVC CRT and
# Windows SDK, the whole toolchain may be redistributed, so reliberty-builder can ship it.

if(NOT _RELIBERTY_WINDOWS_MINGW)
    set(_RELIBERTY_WINDOWS_MINGW 1)

    set(CMAKE_SYSTEM_NAME Windows)
    set(CMAKE_SYSTEM_PROCESSOR AMD64)

    set(LLVM_MINGW_DIR "/opt/llvm-mingw" CACHE PATH "llvm-mingw installation")
    set(_TRIPLE x86_64-w64-mingw32)

    set(CMAKE_C_COMPILER "${LLVM_MINGW_DIR}/bin/${_TRIPLE}-clang")
    set(CMAKE_CXX_COMPILER "${LLVM_MINGW_DIR}/bin/${_TRIPLE}-clang++")
    set(CMAKE_RC_COMPILER "${LLVM_MINGW_DIR}/bin/${_TRIPLE}-windres")
    # The wrappers imply the target, but CMake's C++ dependency scan (clang-scan-deps) does not see
    # it: on an aarch64 machine it then scanned for aarch64 and rejected -march=sandybridge.
    set(CMAKE_C_COMPILER_TARGET ${_TRIPLE})
    set(CMAKE_CXX_COMPILER_TARGET ${_TRIPLE})
    set(CMAKE_AR "${LLVM_MINGW_DIR}/bin/llvm-ar")
    set(CMAKE_RANLIB "${LLVM_MINGW_DIR}/bin/llvm-ranlib")

    # <Windows.h> for sources written against the MSVC headers (mingw-compat/Windows.h), and
    # the Windows 10 API everywhere: mingw-w64 defaults _WIN32_WINNT to Windows 7 as soon as
    # any CRT header is included, before src/stdafx.h can set it.
    set(_FLAGS "-isystem ${CMAKE_CURRENT_LIST_DIR}/mingw-compat -D_WIN32_WINNT=0x0A00")
    string(APPEND CMAKE_C_FLAGS_INIT " ${_FLAGS} ")
    string(APPEND CMAKE_CXX_FLAGS_INIT " ${_FLAGS} ")

    # Everything static: no libc++, libunwind or winpthread DLLs next to the exe.
    string(APPEND CMAKE_EXE_LINKER_FLAGS_INIT " -static ")

    set(CMAKE_FIND_ROOT_PATH "${LLVM_MINGW_DIR}/${_TRIPLE}")
    set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
    set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
    set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
    set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
endif()
