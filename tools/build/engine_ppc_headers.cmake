# cmake -DSOURCE_DIR=<src> -DCONFIG=<ppc_config.h> -DTEMPLATE=<ppc_context.h template> -DOUT=<dir>
#       [-DADDRESSES=<addresses.txt> | -DSHARED=ON] -P engine_ppc_headers.cmake
#
# The <ppc/...> headers the engine (src/) is compiled against, made without the game: the committed
# ppc_config.h, ppc_context.h as XenonRecomp writes it (the template after an include of
# ppc_config.h), and ppc_recomp_shared.h with only the guest functions the engine's sources name.
# XenonRecomp's own ppc_recomp_shared.h declares all ~37000 and needs default.xex; the engine only
# uses these, so it can be built once and shipped (reliberty-builder, issue #75). Files are
# rewritten only when their contents change, so the precompiled header is not rebuilt for nothing.
#
# src/ names GTA IV's guest addresses. With ADDRESSES (another game on the same engine) the sub_
# names become that game's by macros, and GuestAddress(0x...) looks literals up in the table at
# compile time (an address the table lacks does not compile). A sub_ that is not in the table gets
# a name no guest function has, so a leftover hook cannot replace whatever is at that address.
#
# SHARED: for libreliberty, compiled once for all games. No sub_ names, no GuestAddress and none of
# ppc_config.h's image constants, so code that depends on the game does not compile there; the
# guest function table is found through g_game (game_info.h).

function(write_if_changed path content)
    if (EXISTS "${path}")
        file(READ "${path}" old)
        if (old STREQUAL content)
            return()
        endif()
    endif()
    file(WRITE "${path}" "${content}")
endfunction()

file(READ "${CONFIG}" config)
file(READ "${TEMPLATE}" template)
if (SHARED)
    string(REGEX REPLACE "#define PPC_(IMAGE|CODE)_[A-Z]+ [^\n]*\n" "" config "${config}")
    foreach(macro "PPC_LOOKUP_FUNC(x, y)" "PPC_CALL_INDIRECT_FUNC(x)" "PPC_FUNC_TRACE(addr)")
        string(FIND "${template}" "#define ${macro}" at)
        if (at EQUAL -1)
            message(FATAL_ERROR "${TEMPLATE} no longer defines ${macro}")
        endif()
    endforeach()
    # What the template defines with the image constants.
    string(APPEND template "
#undef PPC_LOOKUP_FUNC
#undef PPC_CALL_INDIRECT_FUNC
#undef PPC_FUNC_TRACE
#include <game_info.h>
#define PPC_LOOKUP_FUNC(x, y) *(PPCFunc**)((x) + g_game.functionTable + (uint64_t(uint32_t(y) - g_game.codeBase) * 2))
")
    write_if_changed("${OUT}/ppc/ppc_config.h" "${config}")
    write_if_changed("${OUT}/ppc/ppc_context.h" "#pragma once\n#include \"ppc_config.h\"\n\n${template}")
    write_if_changed("${OUT}/ppc/ppc_recomp_shared.h" "#pragma once\n\n#include \"ppc_config.h\"\n#include \"ppc_context.h\"\n")
    return()
endif()
write_if_changed("${OUT}/ppc/ppc_config.h" "${config}")
write_if_changed("${OUT}/ppc/ppc_context.h" "#pragma once\n#include \"ppc_config.h\"\n\n${template}")

file(GLOB_RECURSE sources "${SOURCE_DIR}/*.cpp" "${SOURCE_DIR}/*.h" "${SOURCE_DIR}/*.inl")
set(names "")
foreach(source IN LISTS sources)
    file(STRINGS "${source}" lines REGEX "sub_[0-9A-F][0-9A-F][0-9A-F][0-9A-F][0-9A-F][0-9A-F][0-9A-F][0-9A-F]")
    foreach(line IN LISTS lines)
        string(REGEX MATCHALL "sub_[0-9A-F][0-9A-F][0-9A-F][0-9A-F][0-9A-F][0-9A-F][0-9A-F][0-9A-F]" found "${line}")
        list(APPEND names ${found})
    endforeach()
endforeach()
list(REMOVE_DUPLICATES names)
list(SORT names)

set(shared "#pragma once\n\n#include \"ppc_config.h\"\n#include \"ppc_context.h\"\n\n")
set(table "")
if (ADDRESSES)
    file(STRINGS "${ADDRESSES}" lines REGEX "^[0-9A-F]+ [0-9A-F]+")
    foreach(line IN LISTS lines)
        string(REGEX MATCH "^([0-9A-F]+) ([0-9A-F]+)" _ "${line}")
        set(address_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
        string(APPEND table "    { 0x${CMAKE_MATCH_1}u, 0x${CMAKE_MATCH_2}u },\n")
    endforeach()
    foreach(name IN LISTS names)
        string(REPLACE "sub_" "" address "${name}")
        if (DEFINED address_${address})
            set(to "sub_${address_${address}}")
        else()
            set(to "unmapped_${name}")
        endif()
        string(APPEND shared "#define ${name} ${to}\n#define __imp__${name} __imp__${to}\n")
    endforeach()
    string(APPEND shared "
struct GuestAddressPair { uint32_t gta4, game; };
inline constexpr GuestAddressPair kGuestAddresses[] = {
${table}};
consteval uint32_t GuestAddress(uint32_t address)
{
    for (const auto& pair : kGuestAddresses)
        if (pair.gta4 == address)
            return pair.game;
    throw \"address missing from the game's address table (recomp/config/<id>/addresses.txt)\";
}

")
else()
    string(APPEND shared "consteval uint32_t GuestAddress(uint32_t address) { return address; }\n\n")
endif()

foreach(name IN LISTS names)
    string(APPEND shared "PPC_EXTERN_FUNC(${name});\n")
endforeach()
write_if_changed("${OUT}/ppc/ppc_recomp_shared.h" "${shared}")
