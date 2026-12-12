# The recompiled game for the Xbox 360 on the open xsdk and vulkan4xenon (docs/RECOMP_PLAN.md).
# tools/xsdk/build_recomp.sh writes the shader bundle and configures this with xsdk's toolchain file. The
# translated sources come from tools/recomp/translate.py (build/recomp/out, out_lua, out_msvcp), the converted
# shaders from tools/recomp/shaders.py (build/recomp/gl_shaders.inc).
cmake_minimum_required(VERSION 3.22)
project(isaac360_recomp C CXX)

if(NOT XSDK)
    message(FATAL_ERROR "Configure with -DCMAKE_TOOLCHAIN_FILE=<xsdk>/cmake/xsdk.cmake")
endif()

set(VULKAN4XENON "" CACHE PATH "vulkan4xenon checkout, with build/libvulkan4xenon.a built")
set(BOI_SHADERS "" CACHE PATH "the shader bundle's folder: boi_shaders.c (build_recomp.sh)")
set(ISAAC_GIT_COMMIT "" CACHE STRING "Source commit for the log's first line")
set(ISAAC_TITLE_ID "0x42343630" CACHE STRING "The XEX's title ID ('B460')")
set(BOI_GEN_OPT "-O2" CACHE STRING "Optimisation of the translated code")

get_filename_component(ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(RECOMP "${ROOT}/src/recomp")

# record forms of 64-bit values in 32-bit mode (tools/xsdk/record_forms.py; a change needs a clean build)
set(CMAKE_C_COMPILER_LAUNCHER python3 "${ROOT}/tools/xsdk/record_forms.py")
set(CMAKE_CXX_COMPILER_LAUNCHER python3 "${ROOT}/tools/xsdk/record_forms.py")

# char signed as on the PC, no strict aliasing (guest memory is read through casts and memcpy), no fused
# multiply-adds, so floats come out as on the PC's /fp:precise. No counted (mtctr/bdnz) loops: the toolchain's
# GCC 15.3 gets the "runs once" guard it puts before some of them wrong (li rN,1; mtctr rN; b), so such a loop
# copies or visits fewer items than it should, on the console only.
set(COMMON_FLAGS -fsigned-char -fno-strict-aliasing -ffp-contract=off -ffunction-sections -fdata-sections
                 -fno-branch-count-reg)

# the translated images, one library each (each folder has its own decls.h)
foreach(SET out out_lua out_msvcp)
    file(GLOB GEN_${SET} "${ROOT}/build/recomp/${SET}/f*.c")
    add_library(guest_${SET} STATIC ${GEN_${SET}} "${ROOT}/build/recomp/${SET}/functions.c")
    target_include_directories(guest_${SET} PRIVATE "${RECOMP}" "${ROOT}/build/recomp/${SET}")
    # no unwind tables: nothing unwinds through translated frames (a guest throw stops the game; newlib's longjmp
    # only loads the registers setjmp saved), and .eh_frame held 1.8 MB of the console's memory for them
    target_compile_options(guest_${SET} PRIVATE ${BOI_GEN_OPT} ${COMMON_FLAGS} -std=gnu99 -w
                           -fno-asynchronous-unwind-tables -fno-unwind-tables)
endforeach()

file(GLOB SHIM_SOURCES "${RECOMP}/shims_*.cpp")
list(FILTER SHIM_SOURCES EXCLUDE REGEX "shims_gl_pt\\.cpp$")
set(HOST_SOURCES "${RECOMP}/host_xsdk.cpp" "${RECOMP}/runtime.cpp" "${RECOMP}/gl_vk.cpp" "${RECOMP}/vfile.cpp" "${RECOMP}/lz.cpp" "${RECOMP}/hle_vorbis.cpp" "${RECOMP}/hle_png.cpp" "${RECOMP}/hle_inflate.cpp" "${RECOMP}/hle_image.cpp" "${RECOMP}/hle_archive.cpp" "${RECOMP}/hle_theora.cpp" ${SHIM_SOURCES})
set(C_SOURCES "${ROOT}/src/recomp/big_alloc.c" "${BOI_SHADERS}/boi_shaders.c" "${ROOT}/src/third_party/miniz/miniz_tinfl.c")

# libtheora 1.1.1's decoder for the videos (src/third_party/libtheora, hle_theora.cpp)
file(GLOB THEORA_SOURCES "${ROOT}/src/third_party/libtheora/lib/*.c")
add_library(isaac360_theora STATIC ${THEORA_SOURCES})
target_include_directories(isaac360_theora PRIVATE "${ROOT}/src/third_party/libtheora/include" "${ROOT}/src/third_party/libtheora/lib")
target_compile_options(isaac360_theora PRIVATE -O2 ${COMMON_FLAGS} -std=gnu99 -w)

# Lua 5.3.3, native: serves the game's Lua imports in place of the translated DLL (shims_lua.cpp, lua_isaac360.h)
set(LUA53 "${ROOT}/src/third_party/lua-5.3.3/src")
file(GLOB LUA53_SOURCES "${LUA53}/*.c")
add_library(isaac360_lua53 STATIC ${LUA53_SOURCES} "${RECOMP}/lua_isaac360.c")
target_include_directories(isaac360_lua53 PRIVATE "${LUA53}" "${RECOMP}")
target_compile_definitions(isaac360_lua53 PRIVATE ISAAC360_LUA)
target_compile_options(isaac360_lua53 PRIVATE -O2 ${COMMON_FLAGS} -std=gnu99 -w)

add_executable(isaac360 ${HOST_SOURCES} ${C_SOURCES})
target_include_directories(isaac360 PRIVATE "${RECOMP}" "${ROOT}/build/recomp" "${LUA53}" "${ROOT}/src/third_party/libtheora/include")
target_include_directories(isaac360 SYSTEM PRIVATE "${ROOT}/src/third_party/vulkan-headers/include" "${VULKAN4XENON}/include")
target_compile_definitions(isaac360 PRIVATE ISAAC360_XSDK=1)
target_compile_options(isaac360 PRIVATE -O2 ${COMMON_FLAGS})
set_source_files_properties(${HOST_SOURCES} PROPERTIES COMPILE_OPTIONS
    "-std=gnu++17;-Wall;-Wno-unused-parameter;-Wno-unused-function;-Wno-unused-variable;-Wno-sign-compare;-Wno-class-memaccess;-Wno-maybe-uninitialized")
set_source_files_properties(${C_SOURCES} PROPERTIES COMPILE_OPTIONS "-std=gnu99;-w")
if(ISAAC_GIT_COMMIT)
    target_compile_definitions(isaac360 PRIVATE ISAAC_GIT_COMMIT="${ISAAC_GIT_COMMIT}")
endif()

# The hot code in the middle: xsdk's linker script, with the sections of tools/recomp/hot_funcs.txt's functions (made
# by tools/perf/hot_order.py from PC runs' call counts) placed together in its order, then the libraries they call,
# then the runtime and everything else; ahead of them the cold code of the list's "cold fNNN" files, so the hot code
# and the runtime lie near the middle of .text. A frame's code then lies in a few megabytes instead of across all of
# it, so the core's address translations and the L2 keep more of it, and calls stay direct branches from the hot code
# and from most of the cold code at either end (ld sends a call more than 32 MB away through a stub of its own: lis,
# addi, mtctr, bctr). translate.py names each hot function's section .text.hot.F_x_f (X86_HOT), which the cold files'
# rules (.text.F_*) leave for the list's; an older translation's plain .text.F_x_f names are taken as well.
set(HOT_FUNCS "${ROOT}/tools/recomp/hot_funcs.txt")
set(XSDK_LD "${XSDK_ROOT}/src/xsdk.ld")
set(TEXT_RULE "*(.text .text.*)")
file(READ "${XSDK_LD}" LD_TEXT)
string(FIND "${LD_TEXT}" "${TEXT_RULE}" TEXT_AT)
string(FIND "${LD_TEXT}" "${TEXT_RULE}" TEXT_LAST REVERSE)
if(TEXT_AT EQUAL -1 OR NOT TEXT_AT EQUAL TEXT_LAST)
    message(FATAL_ERROR "${XSDK_LD}: not one ${TEXT_RULE} for the hot code to go before")
endif()
set(HOT_RULES "")
set(COLD_RULES "")
set(HOT_COUNT 0)
set(COLD_COUNT 0)
if(EXISTS "${HOT_FUNCS}")
    file(STRINGS "${HOT_FUNCS}" HOT_LINES REGEX "^[0-9a-f]+ ")
    foreach(HOT_LINE ${HOT_LINES})
        string(REGEX MATCH "^[0-9a-f]+" HOT_ADDR "${HOT_LINE}")
        string(APPEND HOT_RULES "\t\t*(.text.hot.F_${HOT_ADDR}_f .text.hot.F_${HOT_ADDR} .text.F_${HOT_ADDR}_f .text.F_${HOT_ADDR})\n")
        math(EXPR HOT_COUNT "${HOT_COUNT} + 1")
    endforeach()
    file(STRINGS "${HOT_FUNCS}" COLD_LINES REGEX "^cold f[0-9]+\\.c\\.obj$")
    foreach(COLD_LINE ${COLD_LINES})
        string(REGEX REPLACE "^cold " "" COLD_FILE "${COLD_LINE}")
        string(APPEND COLD_RULES "\t\t*libguest_out.a:${COLD_FILE}(.text .text.F_* .text.S_*)\n")
        math(EXPR COLD_COUNT "${COLD_COUNT} + 1")
    endforeach()
endif()
# then the libraries it calls (floor, which -mcpu=cell has no instruction for, memcpy, new and delete, the SDK's
# locks and clocks), which the plain order put past the far end of the translated code
set(LIB_RULES "\t\t*libisaac360_lua53.a:*(.text .text.*)\n\t\t*libm.a:*(.text .text.*)\n\t\t*libc.a:*(.text .text.*)\n\t\t*libgcc.a:*(.text .text.*)\n\t\t*libstdc++.a:*(.text .text.*)\n\t\t*libxsdk.a:*(.text .text.*)\n")
string(REPLACE "${TEXT_RULE}" "/* cold code ahead of the hot code: tools/recomp/hot_funcs.txt's cold files */\n${COLD_RULES}\t\t/* the hot code: tools/recomp/hot_funcs.txt */\n${HOT_RULES}\t\t*(.text.hot.*)\n${LIB_RULES}\t\t${TEXT_RULE}" LD_TEXT "${LD_TEXT}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/isaac360.ld" "${LD_TEXT}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${HOT_FUNCS}" "${XSDK_LD}")
string(FIND "${CMAKE_EXE_LINKER_FLAGS}" "-T ${XSDK_LD}" LD_FLAG_AT)
if(LD_FLAG_AT EQUAL -1)
    message(FATAL_ERROR "the link flags name no -T ${XSDK_LD} to replace: ${CMAKE_EXE_LINKER_FLAGS}")
endif()
string(REPLACE "-T ${XSDK_LD}" "-T ${CMAKE_CURRENT_BINARY_DIR}/isaac360.ld" CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS}")
message(STATUS "isaac360: ${COLD_COUNT} files' cold code, then ${HOT_COUNT} hot functions (${CMAKE_CURRENT_BINARY_DIR}/isaac360.ld)")
set_property(TARGET isaac360 APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/isaac360.ld")

target_link_libraries(isaac360 PRIVATE guest_out guest_out_lua guest_out_msvcp isaac360_theora isaac360_lua53 "${VULKAN4XENON}/build/libvulkan4xenon.a")
set_property(TARGET isaac360 APPEND PROPERTY LINK_DEPENDS "${VULKAN4XENON}/build/libvulkan4xenon.a")
target_link_options(isaac360 PRIVATE "-Wl,--gc-sections,--no-warn-execstack,-Map,${CMAKE_CURRENT_BINARY_DIR}/isaac360.map")
# big blocks from the kernel's pages, given back whole (src/recomp/big_alloc.c)
target_link_options(isaac360 PRIVATE "-Wl,--wrap=malloc,--wrap=free,--wrap=realloc,--wrap=calloc,--wrap=_free_r,--wrap=_realloc_r,--wrap=sbrk,--wrap=memalign")
xsdk_add_xex(isaac360 TITLE_ID ${ISAAC_TITLE_ID} NAME "isaac360")
