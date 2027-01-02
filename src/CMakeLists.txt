project("reliberty")

if (NOT CMAKE_SYSTEM_NAME MATCHES "Linux" AND NOT WIN32)
    message(FATAL_ERROR "reliberty builds for Linux (x86_64 and aarch64) and Windows x64.")
endif()

add_compile_options(
    -fno-strict-aliasing
    -Wno-switch
    -Wno-unused-function
    -Wno-unused-variable
    -Wno-unused-but-set-variable
    -Wno-void-pointer-to-int-cast
    -Wno-int-to-void-pointer-cast
    -Wno-invalid-offsetof
    -Wno-null-arithmetic
    -Wno-null-conversion
    -Wno-tautological-undefined-compare
    -ffp-model=strict
)

add_compile_definitions(SDL_MAIN_HANDLED)

set(RELIBERTY_CXX_SOURCES
    "app.cpp"
    "exports.cpp"
    "main.cpp"
    "misc_impl.cpp"
    "preload_executable.cpp"
    "sdl_listener.cpp"
    "stdafx.cpp"
    "${CMAKE_CURRENT_BINARY_DIR}/version.cpp"

    "debugging/debug_options.cpp"
    "reports/run_log.cpp"
    "reports/crash_test.cpp"
    "$<$<PLATFORM_ID:Linux>:reports/crash_report_linux.cpp>"
    "$<$<PLATFORM_ID:Windows>:reports/crash_report_windows.cpp>"

    "kernel/imports.cpp"
    "kernel/aes_ecb.cpp"
    "kernel/crypt.cpp"
    "kernel/thread_profile.cpp"
    "kernel/xdm.cpp"
    "kernel/heap.cpp"
    "kernel/memory.cpp"
    "kernel/xam.cpp"
    "kernel/io/file_system.cpp"
    "kernel/io/rpf_overlay.cpp"

    "locale/config_locale.cpp"
    "locale/locale.cpp"

    "os/file_writer.cpp"

    "$<$<PLATFORM_ID:Linux>:os/linux/logger_linux.cpp>"
    "$<$<PLATFORM_ID:Linux>:os/linux/media_linux.cpp>"
    "$<$<PLATFORM_ID:Linux>:os/linux/process_linux.cpp>"
    "$<$<PLATFORM_ID:Linux>:os/linux/user_linux.cpp>"
    "$<$<PLATFORM_ID:Linux>:os/linux/version_linux.cpp>"
    "$<$<PLATFORM_ID:Windows>:os/windows/logger_windows.cpp>"
    "$<$<PLATFORM_ID:Windows>:os/windows/media_windows.cpp>"
    "$<$<PLATFORM_ID:Windows>:os/windows/process_windows.cpp>"
    "$<$<PLATFORM_ID:Windows>:os/windows/user_windows.cpp>"
    "$<$<PLATFORM_ID:Windows>:os/windows/version_windows.cpp>"

    "cpu/guest_thread.cpp"

    "gpu/video.cpp"
    "gpu/command_processor.cpp"
    "gpu/display_sync.cpp"
    "gpu/imgui/imgui_common.cpp"

    "apu/audio.cpp"
    "apu/xma_decoder.cpp"
    "apu/xma_hw.cpp"
    "apu/driver/sdl_driver.cpp"

    "hid/hid.cpp"
    "hid/gyro.cpp"
    "hid/driver/sdl_hid.cpp"

    "ui/game_window.cpp"
    "ui/button_glyphs.cpp"
    "ui/cheats_menu.cpp"
    "ui/imgui_menu.cpp"
    "ui/menu_kit.cpp"
    "ui/settings_host.cpp"
    "ui/settings_menu.cpp"
    "ui/settings_pictures.cpp"

    "user/config.cpp"
    "user/game_menu_settings.cpp"
    "user/persistent_storage_manager.cpp"
    "user/registry.cpp"
    "user/paths.cpp"
    "user/game_files.cpp"
    "user/played_game.cpp"

    "utils/bit_stream.cpp"
    "utils/ring_buffer.cpp"
)

# Compiled once per game: hooks on the game's functions and what depends on its structures.
set(RELIBERTY_GAME_SOURCES
    "hooks/game_info.cpp"
    "hooks/system_hooks.cpp"
    "hooks/gpu_hooks.cpp"
    "hooks/game_hooks.cpp"

    "patches/gta4_patches.cpp"
    "patches/gta4_aspect_ratio_patches.cpp"
    "patches/gta4_input_patches.cpp"
    "patches/audio_patches.cpp"
    "patches/memcpy_patches.cpp"   # native memcpy (the recompiled one has broken control flow)
    "patches/gta4_draw_distance.cpp" # IDE models for traces, guards in the entity lists (issues #21, #63)
    "patches/gta4_bounds_store.cpp" # bounds/collision store diagnostics (issue #21)
    "patches/gta4_link_cycle.cpp" # stop a u16 index chain that points back at itself (#17)
    "patches/gta4_camera_look.cpp" # 1:1 camera look: mouse/gyro deltas into the camera (#26)
    "patches/gta4_controls.cpp" # keyboard and mouse drive the game's actions (#6)
    "patches/gta4_button_prompts.cpp" # PlayStation and keyboard pictures in the game's texts
    "patches/gta4_lod_nodes.cpp" # LOD node pool: drop repeated releases (issue #21)
    "patches/gta4_streaming_heap.cpp" # buddy heap diagnostics (issue #32)
    "patches/gta4_streaming_trace.cpp" # streaming request timing (issue #34)
    "patches/gta4_test_switches.cpp" # switches for reproducible tests (no traffic)
    "patches/gta4_script_commands.cpp" # the game's script commands from the host (#51)
    "patches/gta4_cheats.cpp" # cheats menu actions (#53)
    "patches/eflc_episode.cpp" # --episode, and settings per episode
)

set(RELIBERTY_THIRDPARTY_SOURCES
    "${RELIBERTY_THIRDPARTY_ROOT}/imgui/backends/imgui_impl_sdl3.cpp"
    "${RELIBERTY_THIRDPARTY_ROOT}/imgui/imgui.cpp"
    "${RELIBERTY_THIRDPARTY_ROOT}/imgui/imgui_demo.cpp"
    "${RELIBERTY_THIRDPARTY_ROOT}/imgui/imgui_draw.cpp"
    "${RELIBERTY_THIRDPARTY_ROOT}/imgui/imgui_tables.cpp"
    "${RELIBERTY_THIRDPARTY_ROOT}/imgui/imgui_widgets.cpp"
    "${RELIBERTY_THIRDPARTY_ROOT}/implot/implot.cpp"
    "${RELIBERTY_THIRDPARTY_ROOT}/implot/implot_demo.cpp"
    "${RELIBERTY_THIRDPARTY_ROOT}/implot/implot_items.cpp"
    "${RELIBERTY_TOOLS_ROOT}/XenosRecomp/thirdparty/smol-v/source/smolv.cpp"
)
set_source_files_properties(${RELIBERTY_THIRDPARTY_SOURCES} PROPERTIES SKIP_PRECOMPILE_HEADERS ON)

set(RELIBERTY_THIRDPARTY_INCLUDES
    "${RELIBERTY_THIRDPARTY_ROOT}/concurrentqueue"
    "${RELIBERTY_THIRDPARTY_ROOT}/ddspp"
    "${RELIBERTY_THIRDPARTY_ROOT}/imgui"
    "${RELIBERTY_THIRDPARTY_ROOT}/implot"
    "${RELIBERTY_THIRDPARTY_ROOT}/json/include"
    "${RELIBERTY_THIRDPARTY_ROOT}/magic_enum/include"
    "${RELIBERTY_THIRDPARTY_ROOT}/stb"
    "${RELIBERTY_THIRDPARTY_ROOT}/unordered_dense/include"
    "${RELIBERTY_TOOLS_ROOT}/XenosRecomp/thirdparty/smol-v/source"
)

# Version information (written into the build directory).
include("version.cmake")
set(VERSION_TXT "${PROJECT_SOURCE_DIR}/res/version.txt")
set(SHOW_GIT_INFO_AND_BUILD_TYPE 0)
if (NOT ${CMAKE_BUILD_TYPE} MATCHES "Release")
    set(SHOW_GIT_INFO_AND_BUILD_TYPE 1)
endif()
GenerateVersionSources(
    OUTPUT_DIR ${CMAKE_CURRENT_BINARY_DIR}
    VERSION_TXT ${VERSION_TXT}
    H_TEMPLATE "${PROJECT_SOURCE_DIR}/res/version.h.template"
    CXX_TEMPLATE "${PROJECT_SOURCE_DIR}/res/version.cpp.template"
    BUILD_TYPE ${CMAKE_BUILD_TYPE}
    SHOW_GIT_INFO ${SHOW_GIT_INFO_AND_BUILD_TYPE}
    SHOW_BUILD_TYPE ${SHOW_GIT_INFO_AND_BUILD_TYPE}
)

# What logs and crash reports call this build: the release's tag (RELIBERTY_VERSION, as in make_bundle.py)
# and the commit. The version above is the engine's own and does not follow releases.
find_package(Git)
execute_process(COMMAND ${GIT_EXECUTABLE} -C "${CMAKE_SOURCE_DIR}" rev-parse --short HEAD
    OUTPUT_VARIABLE RELIBERTY_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
string(STRIP "$ENV{RELIBERTY_VERSION} ${RELIBERTY_COMMIT}" RELIBERTY_BUILD_ID)
configure_file("res/build_id.h.template" "${CMAKE_CURRENT_BINARY_DIR}/build_id.h" @ONLY)

# The engine is two kinds of static library (docs/building.md "The engine's libraries"):
#   reliberty_shared     libreliberty.a: everything that does not depend on the game, compiled once
#   reliberty_game_<id>  libreliberty_game.a, one per game: hooks/ and patches/, which name guest
#                        functions and addresses, and g_game (game_info.h)
# reliberty-<id> is both plus the game's code (reliberty_recomp_<id>, recompiled from the player's
# default.xex). reliberty-builder (issue #75) links the same archives, built without game files,
# against code it generates on the player's machine.
if (CMAKE_SYSTEM_NAME MATCHES "Linux")
    find_package(PkgConfig REQUIRED)
    find_package(X11 REQUIRED)
    pkg_search_module(GLIB REQUIRED glib-2.0)
    pkg_search_module(GIO REQUIRED gio-2.0)
endif()

# The menus' fonts as byte arrays: Roboto Medium from imgui's fonts (ui/imgui_menu.cpp) and Liberation
# Sans (ui/menu_kit.cpp).
function(reliberty_embed_fonts header) # <variable> <file> ...
    set(fonts ${ARGN})
    set(output "${CMAKE_CURRENT_BINARY_DIR}/${header}")
    set(text "#pragma once\n#include <cstdint>\n")
    set(newer FALSE)
    while (fonts)
        list(POP_FRONT fonts variable file)
        if (NOT EXISTS "${output}" OR "${file}" IS_NEWER_THAN "${output}")
            set(newer TRUE)
        endif()
        list(APPEND variables ${variable})
        set(file_${variable} "${file}")
    endwhile()
    if (NOT newer)
        return()
    endif()
    foreach(variable IN LISTS variables)
        file(READ "${file_${variable}}" font_hex HEX)
        string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," font_bytes "${font_hex}")
        string(APPEND text "inline constexpr uint8_t ${variable}[] = { ${font_bytes} };\n")
    endforeach()
    file(WRITE "${output}" "${text}")
endfunction()
reliberty_embed_fonts(roboto_medium.h g_robotoMedium "${RELIBERTY_THIRDPARTY_ROOT}/imgui/misc/fonts/Roboto-Medium.ttf")
reliberty_embed_fonts(liberation_sans.h
    g_liberationSansRegular "${CMAKE_CURRENT_SOURCE_DIR}/res/fonts/LiberationSans-Regular.ttf"
    g_liberationSansBold "${CMAKE_CURRENT_SOURCE_DIR}/res/fonts/LiberationSans-Bold.ttf")

# Host shaders (HLSL -> SPIR-V headers in the build directory).
function(compile_shader FILE_PATH TARGET_NAME)
    set(HLSL_FILE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/gpu/shader/hlsl/${FILE_PATH}.hlsl)
    set(OUTPUT_FILE_PATH ${CMAKE_CURRENT_BINARY_DIR}/gpu/shader/hlsl/${FILE_PATH}.hlsl.spirv.h)
    cmake_path(GET HLSL_FILE_PATH STEM HLSL_NAME)
    add_custom_command(
        OUTPUT ${OUTPUT_FILE_PATH}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/gpu/shader/hlsl
        COMMAND ${DIRECTX_DXC_TOOL} -T ${TARGET_NAME} -HV 2021 -all-resources-bound -spirv -fvk-use-dx-layout ${ARGN} -E shaderMain -Fh ${OUTPUT_FILE_PATH} ${HLSL_FILE_PATH} -Vn g_${HLSL_NAME}_spirv
        DEPENDS ${HLSL_FILE_PATH}
    )
    set_property(GLOBAL APPEND PROPERTY RELIBERTY_HOST_SHADERS ${OUTPUT_FILE_PATH})
endfunction()

function(compile_vertex_shader FILE_PATH)
    compile_shader(${FILE_PATH} vs_6_0 -fvk-invert-y)
endfunction()

function(compile_pixel_shader FILE_PATH)
    compile_shader(${FILE_PATH} ps_6_0)
endfunction()

compile_pixel_shader(blend_color_alpha_ps)
compile_pixel_shader(xenos_debug_ps)
compile_pixel_shader(xenos_color_to_depth_ps)
compile_pixel_shader(xenos_color_to_stencil_ps)
compile_pixel_shader(xenos_depth_to_color_ps)
compile_pixel_shader(xenos_downsample_ps)
compile_pixel_shader(xenos_edge_codes_ps)
compile_pixel_shader(xenos_taa_ps)
compile_pixel_shader(xenos_taa_record_ps)
compile_vertex_shader(copy_vs)
compile_pixel_shader(copy_color_ps)
compile_pixel_shader(copy_depth_ps)
compile_pixel_shader(csd_filter_ps)
compile_vertex_shader(csd_no_tex_vs)
compile_vertex_shader(csd_vs)
compile_pixel_shader(gaussian_blur_3x3)
compile_pixel_shader(gaussian_blur_5x5)
compile_pixel_shader(gaussian_blur_7x7)
compile_pixel_shader(gaussian_blur_9x9)
compile_pixel_shader(gamma_correction_ps)
compile_pixel_shader(imgui_ps)
compile_vertex_shader(imgui_vs)
compile_pixel_shader(resolve_msaa_color_2x)
compile_pixel_shader(resolve_msaa_color_4x)
compile_pixel_shader(resolve_msaa_color_8x)
compile_pixel_shader(resolve_msaa_depth_2x)
compile_pixel_shader(resolve_msaa_depth_4x)
compile_pixel_shader(resolve_msaa_depth_8x)

get_property(RELIBERTY_HOST_SHADERS GLOBAL PROPERTY RELIBERTY_HOST_SHADERS)

# The <ppc/...> headers the engine is compiled against, made without the game files
# (tools/build/engine_ppc_headers.cmake), so the engine can be built once and shipped. ARGN: the
# script's options. reliberty_recomp_<id> checks that its generated ppc_config.h is the committed one.
file(GLOB_RECURSE RELIBERTY_ENGINE_SCANNED CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/*.h" "${CMAKE_CURRENT_SOURCE_DIR}/*.inl")
function(reliberty_ppc_headers target ppc_dir)
    cmake_parse_arguments(ARG "" "" "OPTIONS;INPUTS" ${ARGN})
    add_custom_command(
        OUTPUT "${ppc_dir}/ppc/ppc_recomp_shared.h"
        COMMAND ${CMAKE_COMMAND}
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEMPLATE=${RELIBERTY_TOOLS_ROOT}/XenonRecomp/XenonUtils/ppc_context.h"
            "-DOUT=${ppc_dir}"
            ${ARG_OPTIONS}
            -P "${RELIBERTY_TOOLS_ROOT}/build/engine_ppc_headers.cmake"
        DEPENDS ${RELIBERTY_ENGINE_SCANNED} ${ARG_INPUTS}
            "${RELIBERTY_TOOLS_ROOT}/XenonRecomp/XenonUtils/ppc_context.h"
            "${RELIBERTY_TOOLS_ROOT}/build/engine_ppc_headers.cmake"
        COMMENT "<ppc/...> headers of ${target}"
    )
    target_sources(${target} PRIVATE "${ppc_dir}/ppc/ppc_recomp_shared.h")
    target_include_directories(${target} PRIVATE "${ppc_dir}")
endfunction()

# What both kinds of library are compiled with.
function(reliberty_engine_library target)
    if (RELIBERTY_DEBUG_TOOLS)
        target_compile_definitions(${target} PRIVATE RELIBERTY_DEBUG_TOOLS=1)
    endif()

    target_link_libraries(${target} PRIVATE
        fmt::fmt
        libzstd_static
        o1heap
        XenonUtils
        SDL3::SDL3-static
        tomlplusplus::tomlplusplus
        xxHash::xxhash
        plume
        ffmpeg
        ${X11_LIBRARIES} ${GLIB_LIBRARIES} ${GIO_LIBRARIES}
    )
    # RPF archive decryption: tiny-AES (kernel/aes_ecb.cpp).
    target_include_directories(${target} PRIVATE "${RELIBERTY_TOOLS_ROOT}/XenonRecomp/thirdparty/tiny-AES-c")
    target_compile_definitions(${target} PRIVATE AES256=1)

    if (WIN32)
        target_link_libraries(${target} PRIVATE dwmapi shcore shell32 ole32 uuid winmm synchronization bcrypt ws2_32 crypt32 advapi32)
    endif()

    target_include_directories(${target} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_BINARY_DIR}        # version.h, known_games.h
        "${CMAKE_CURRENT_BINARY_DIR}/gpu"  # gpu/shader/hlsl/*.spirv.h
        "${CMAKE_CURRENT_SOURCE_DIR}/api"
        "${CMAKE_SOURCE_DIR}/recomp"       # <shader/shader_cache.h>
        "${RELIBERTY_TOOLS_ROOT}/XenonRecomp/thirdparty/simde"
        ${RELIBERTY_THIRDPARTY_INCLUDES}
    )
    if (CMAKE_SYSTEM_NAME MATCHES "Linux")
        target_include_directories(${target} PRIVATE ${X11_INCLUDE_DIR} ${GLIB_INCLUDE_DIRS} ${GIO_INCLUDE_DIRS})
    endif()

    target_precompile_headers(${target} PRIVATE "stdafx.h")
endfunction()

# The supported games' names, for messages about the wrong game's files.
set(RELIBERTY_KNOWN_GAMES "")
foreach(id IN LISTS RELIBERTY_SUPPORTED_GAMES)
    string(APPEND RELIBERTY_KNOWN_GAMES "    { \"${id}\", \"${RELIBERTY_${id}_title}\", ${RELIBERTY_${id}_media_id}, ${RELIBERTY_${id}_image_size} },\n")
endforeach()
configure_file("res/known_games.h.template" "${CMAKE_CURRENT_BINARY_DIR}/known_games.h" @ONLY)

add_library(reliberty_shared STATIC ${RELIBERTY_CXX_SOURCES} ${RELIBERTY_THIRDPARTY_SOURCES} ${RELIBERTY_HOST_SHADERS})
set_target_properties(reliberty_shared PROPERTIES OUTPUT_NAME reliberty)
reliberty_engine_library(reliberty_shared)
reliberty_ppc_headers(reliberty_shared "${CMAKE_CURRENT_BINARY_DIR}/shared"
    OPTIONS "-DSHARED=ON" "-DCONFIG=${RELIBERTY_gta4-us_DIR}/ppc_config.h"
    INPUTS "${RELIBERTY_gta4-us_DIR}/ppc_config.h")

foreach(id IN LISTS RELIBERTY_GAMES)
    set(game_dir "${CMAKE_CURRENT_BINARY_DIR}/games/${id}")
    set(dir "${RELIBERTY_${id}_DIR}")

    add_library(reliberty_game_${id} STATIC ${RELIBERTY_GAME_SOURCES})
    set_target_properties(reliberty_game_${id} PROPERTIES OUTPUT_NAME reliberty_game ARCHIVE_OUTPUT_DIRECTORY "${game_dir}")
    reliberty_engine_library(reliberty_game_${id})
    string(TOUPPER "${RELIBERTY_${id}_game}" game)
    target_compile_definitions(reliberty_game_${id} PRIVATE RELIBERTY_GAME_${game}=1)
    foreach(key game region title media_id image_size)
        set(${key} "${RELIBERTY_${id}_${key}}")
    endforeach()
    configure_file("res/game_config.h.template" "${game_dir}/game_config.h" @ONLY)

    set(options "-DCONFIG=${dir}/ppc_config.h")
    set(inputs "${dir}/ppc_config.h")
    if (EXISTS "${dir}/addresses.txt")
        list(APPEND options "-DADDRESSES=${dir}/addresses.txt")
        list(APPEND inputs "${dir}/addresses.txt")
    endif()
    reliberty_ppc_headers(reliberty_game_${id} "${game_dir}" OPTIONS ${options} INPUTS ${inputs})

    # Whole archives: the generated code defines every guest function as a weak symbol, and a weak
    # definition does not pull the engine's strong override (a hook) out of a normal archive.
    # With RELIBERTY_ENGINE_BUNDLE the executable is never built: its link command is the template
    # for reliberty-builder's (tools/build/make_bundle.py).
    set(recomp reliberty_recomp_${id})
    if (RELIBERTY_ENGINE_BUNDLE)
        set(recomp reliberty_recomp)
    endif()
    add_executable(reliberty-${id} reliberty.cpp)
    target_link_libraries(reliberty-${id} PRIVATE
        "$<LINK_LIBRARY:WHOLE_ARCHIVE,reliberty_shared,reliberty_game_${id}>" ${recomp})
    if (WIN32)
        # 8 MB host stacks. The recompiled code runs on the host stack; Linux threads already get
        # that, and a Windows exe defaults to 1 MB. std::thread inherits the image's reserve.
        target_link_options(reliberty-${id} PRIVATE "-Wl,--stack,8388608")
        # The Windows prod exe is a window program: started from Explorer or reliberty-builder's
        # Play, a console program gets a console window of its own, which took the focus from the
        # fullscreen game (no input or sound until Alt+Tab). ShowConsole in config.toml opens one
        # when wanted. Dev builds keep theirs for the log.
        if (NOT RELIBERTY_DEBUG_TOOLS)
            set_target_properties(reliberty-${id} PROPERTIES WIN32_EXECUTABLE TRUE)
        endif()
    endif()
endforeach()

# The launcher, reliberty[.exe]: takes what it shares with the games (PC settings, the configuration)
# out of libreliberty.a, and no game code. An ordinary archive on purpose: a reference to something
# only a game has does not link.
add_executable(reliberty-launcher
    "launcher/main.cpp"
    "launcher/games.cpp"
    "launcher/art.cpp"
    "${RELIBERTY_THIRDPARTY_ROOT}/imgui/backends/imgui_impl_sdlrenderer3.cpp"
)
set_source_files_properties("${RELIBERTY_THIRDPARTY_ROOT}/imgui/backends/imgui_impl_sdlrenderer3.cpp" PROPERTIES
    SKIP_PRECOMPILE_HEADERS ON
    COMPILE_DEFINITIONS "SDL_TRUE_renamed_true=true;SDL_FALSE_renamed_false=false") # written for an SDL3 preview
set_target_properties(reliberty-launcher PROPERTIES OUTPUT_NAME reliberty)
target_link_libraries(reliberty-launcher PRIVATE reliberty_shared)
reliberty_engine_library(reliberty-launcher)
target_include_directories(reliberty-launcher PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/shared" # <ppc/...>, for stdafx.h
    "${RELIBERTY_TOOLS_ROOT}/XenonRecomp/thirdparty/libmspack/libmspack/mspack")
if (WIN32)
    set_target_properties(reliberty-launcher PROPERTIES WIN32_EXECUTABLE TRUE)
    # Bundles set it (container-build.sh); the same icon as reliberty-builder's.
    set(RELIBERTY_BUILDER_ICON "" CACHE FILEPATH "The .ico for reliberty.exe (svg_to_ico)")
    if (RELIBERTY_BUILDER_ICON)
        enable_language(RC)
        configure_file("${CMAKE_SOURCE_DIR}/tools/builder/gui/icon.rc.in" "${CMAKE_CURRENT_BINARY_DIR}/icon.rc" @ONLY)
        set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/icon.rc" PROPERTIES OBJECT_DEPENDS "${RELIBERTY_BUILDER_ICON}")
        target_sources(reliberty-launcher PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/icon.rc")
    endif()
endif()
