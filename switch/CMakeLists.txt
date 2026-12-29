# Fable: The Lost Chapters (original Xbox, title 4D5300D1), statically recompiled, as a Switch homebrew (NRO).
# Built on mvp-nx's Switch layer and its modified XboxXBE-Recomp SDK (sdk/runtime), with this folder as the host in
# place of the SDK's Windows app/. The x86 code is recompiled on the PC first (build-tools\xbe_recomp): this build
# takes game/generated/game as it is.
#
# cmake -S switch -B build-switch -G Ninja -DCMAKE_TOOLCHAIN_FILE=$DEVKITPRO/cmake/Switch.cmake -DCMAKE_BUILD_TYPE=Release
# Targets: fable_host_check (the runtime and this host alone, no recompiled code) and fable_nro.
# PORT_NVK=ON also links NVK (mesa-switch in nvk_sdk/) for the Vulkan renderer; off (default) builds deko3d only.

cmake_minimum_required(VERSION 3.22)
project(fable_switch LANGUAGES C CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

get_filename_component(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/.. ABSOLUTE)
set(HOST ${CMAKE_CURRENT_SOURCE_DIR})
set(GAME ${ROOT}/game/src)
set(SDK ${ROOT}/sdk)
set(THIRD ${ROOT}/third_party)
set(NVK_SDK ${ROOT}/nvk_sdk CACHE PATH "mesa-switch install (NVK)")
set(GEN ${ROOT}/game/generated/game CACHE PATH "recompiled code (build-tools\\xbe_recomp)")
option(PORT_NVK "link NVK (mesa-switch) for the Vulkan renderer" OFF)

# NVK's headers once it is built; the Khronos headers otherwise (vk_shader.cpp needs only the headers)
if(PORT_NVK AND EXISTS ${NVK_SDK}/include/vulkan/vulkan.h)
    set(VULKAN_INCLUDE ${NVK_SDK}/include)
else()
    set(VULKAN_INCLUDE ${THIRD}/Vulkan-Headers/include)
endif()

if(NOT EXISTS ${GEN}/image_symbols.h)
    message(FATAL_ERROR "No recompiled code in ${GEN}: run build-tools\\xbe_recomp config\\game.toml in game\\")
endif()
set(HAVE_GEN OFF)
if(EXISTS ${GEN}/x86_func_mapping.cpp)
    set(HAVE_GEN ON)
    file(STRINGS ${ROOT}/game/config/game.toml GAME_PARTITIONS REGEX "^partitions *=")
    string(REGEX MATCH "[0-9]+" GAME_PARTITIONS "${GAME_PARTITIONS}")
    math(EXPR last "${GAME_PARTITIONS} - 1")
    set(GEN_SOURCES ${GEN}/x86_func_mapping.cpp)
    foreach(i RANGE ${last})
        list(APPEND GEN_SOURCES ${GEN}/x86_recomp.${i}.cpp)
    endforeach()
endif()
file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/build_info.h CONTENT "#define PORT_NX_BUILD \"switch-0.0.1\"\n")
# the time of each build, in the log's first line (which NRO ran)
add_custom_target(build_stamp COMMAND ${CMAKE_COMMAND} -DOUT=${CMAKE_CURRENT_BINARY_DIR}/build_stamp.h
    -P ${CMAKE_CURRENT_SOURCE_DIR}/stamp.cmake BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/build_stamp.h)

# glslang with its HLSL front end (the SDK's shaders are HLSL), built here for the Switch
set(ENABLE_OPT OFF CACHE BOOL "" FORCE)
set(ENABLE_HLSL ON CACHE BOOL "" FORCE)
set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL "" FORCE)
set(ENABLE_SPVREMAPPER OFF CACHE BOOL "" FORCE)
set(GLSLANG_TESTS OFF CACHE BOOL "" FORCE)
set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(BUILD_EXTERNAL OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
# its precompiled header is named by an MSYS path (/c/...) the Windows-hosted GCC cannot open
set(CMAKE_DISABLE_PRECOMPILE_HEADERS ON)
add_subdirectory(${THIRD}/glslang ${CMAKE_CURRENT_BINARY_DIR}/glslang EXCLUDE_FROM_ALL)
add_subdirectory(${THIRD}/tomlplusplus ${CMAKE_CURRENT_BINARY_DIR}/tomlplusplus EXCLUDE_FROM_ALL)
# the deko3d renderer: the SPIR-V the shaders compile to as GLSL (SPIRV-Cross), and uam, which makes it DKSH
add_subdirectory(${THIRD}/uam ${CMAKE_CURRENT_BINARY_DIR}/uam EXCLUDE_FROM_ALL)
set(SPVC ${THIRD}/SPIRV-Cross)
add_library(spirv_cross_glsl STATIC ${SPVC}/spirv_cross.cpp ${SPVC}/spirv_parser.cpp ${SPVC}/spirv_cross_parsed_ir.cpp
                                    ${SPVC}/spirv_cfg.cpp ${SPVC}/spirv_glsl.cpp)
target_include_directories(spirv_cross_glsl PUBLIC ${SPVC})
target_compile_options(spirv_cross_glsl PRIVATE -O2 -w)
# frame generation (framegen.cpp): reads the shaders out of the player's Lossless.dll, which is never part of this
# repository. The revisions are part of the shader cache's key: change them with SPIRV-Cross or uam
set(LSFG ${THIRD}/lsfg-deko3d)
file(GLOB LSFG_SOURCES ${LSFG}/src/*.cpp)
file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/lsfg/lsfg/common/version.hpp CONTENT
"#pragma once
#include <string_view>
namespace lsfg::version {
inline constexpr std::string_view spirv_cross_revision = \"vulkan-sdk-1.4.363.0\";
inline constexpr std::string_view uam_revision = \"fable-2\";
}
")
add_library(lsfg STATIC ${LSFG_SOURCES} ${LSFG}/scheduler/SwitchLSFGScheduler.cpp)
target_include_directories(lsfg PUBLIC ${LSFG}/include ${LSFG}/scheduler ${CMAKE_CURRENT_BINARY_DIR}/lsfg)
target_link_libraries(lsfg PUBLIC spirv_cross_glsl)
target_compile_options(lsfg PRIVATE -O2 -w)
set(IMGUI_SOURCES ${THIRD}/imgui/imgui.cpp ${THIRD}/imgui/imgui_draw.cpp ${THIRD}/imgui/imgui_tables.cpp
    ${THIRD}/imgui/imgui_widgets.cpp)
if(PORT_NVK)
    list(APPEND IMGUI_SOURCES ${THIRD}/imgui/backends/imgui_impl_vulkan.cpp)
endif()

# the SDK's runtime but its Windows parts; xdk/d3d8.cpp and xdk/dsound.cpp stay, gpu/render_thread.cpp has an ARM path
file(GLOB RUNTIME_SOURCES ${SDK}/runtime/*/*.cpp)
list(FILTER RUNTIME_SOURCES EXCLUDE REGEX "/runtime/app/|/core/input\\.cpp$|/gpu/d3d12\\.cpp$|/audio/xaudio2\\.cpp$")
file(GLOB GAME_HOST_SOURCES CONFIGURE_DEPENDS ${GAME}/*/*.cpp)
file(GLOB SWITCH_SOURCES CONFIGURE_DEPENDS ${HOST}/*.cpp)
set(EXTRA_C_SOURCES)
if(PORT_NVK)
    list(APPEND EXTRA_C_SOURCES ${HOST}/switch_elf_stubs.c)
else()
    list(REMOVE_ITEM SWITCH_SOURCES ${HOST}/vulkan.cpp)
endif()
set(HOST_SOURCES ${RUNTIME_SOURCES} ${GAME_HOST_SOURCES} ${SWITCH_SOURCES})

set(HOST_INCLUDES ${HOST}/compat ${SDK}/harness/compat ${HOST} ${GAME} ${SDK}/runtime ${GEN} ${CMAKE_CURRENT_BINARY_DIR}
    ${THIRD}/glslang ${VULKAN_INCLUDE} ${THIRD}/SPIRV-Cross ${THIRD}/uam
    ${LSFG}/include ${LSFG}/scheduler ${CMAKE_CURRENT_BINARY_DIR}/lsfg)
# x86 chars are signed, as the game's code and the runtime were written for
set(HOST_OPTIONS -fno-strict-aliasing -fsigned-char)
if(PORT_NVK)
    list(APPEND HOST_OPTIONS -DPORT_NVK)
endif()
# every log level (info and debug lines too) in this release build, for console diagnostics
option(PORT_VERBOSE_LOG "log info and debug lines" OFF)
if(PORT_VERBOSE_LOG)
    list(APPEND HOST_OPTIONS -DXBE_VERBOSE_LOG)
endif()
set_source_files_properties(${IMGUI_SOURCES} PROPERTIES COMPILE_DEFINITIONS IMGUI_DISABLE_DEFAULT_SHELL_FUNCTIONS)
set_source_files_properties(${HOST_SOURCES} PROPERTIES COMPILE_OPTIONS "-include;${HOST}/compat/crt.h")
set_source_files_properties(${HOST}/vk_shader.cpp PROPERTIES COMPILE_DEFINITIONS ENABLE_HLSL)

# the host and runtime alone, to find their compile errors before the long build of the recompiled code
add_library(fable_host_check OBJECT ${HOST_SOURCES} ${IMGUI_SOURCES} ${EXTRA_C_SOURCES})
target_include_directories(fable_host_check PRIVATE ${HOST_INCLUDES})
target_include_directories(fable_host_check SYSTEM PRIVATE ${THIRD}/imgui)
target_compile_options(fable_host_check PRIVATE ${HOST_OPTIONS})
target_link_libraries(fable_host_check PRIVATE tomlplusplus::tomlplusplus)
add_dependencies(fable_host_check build_stamp)

if(HAVE_GEN)
    # the recompiled code without FMA, so its float results match the console's
    set_source_files_properties(${GEN_SOURCES} PROPERTIES COMPILE_OPTIONS
        "-O2;-w;-fno-strict-aliasing;-fsigned-char;-ffp-contract=off")
    add_executable(fable ${HOST_SOURCES} ${GEN_SOURCES} ${IMGUI_SOURCES} ${EXTRA_C_SOURCES})
    add_dependencies(fable build_stamp)
    # explicit edge: ninja did not rebuild main.cpp on a new stamp through the depfile alone
    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/main.cpp PROPERTIES OBJECT_DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/build_stamp.h)
    set_target_properties(fable PROPERTIES OUTPUT_NAME fable)
    target_include_directories(fable PRIVATE ${HOST_INCLUDES})
    target_include_directories(fable SYSTEM PRIVATE ${THIRD}/imgui)
    target_compile_options(fable PRIVATE ${HOST_OPTIONS})
    set(NVK_LIBS)
    if(PORT_NVK)
        # NVK, linked statically as BLACK-NX-PORT does; its own (HLSL-less) glslang is left out
        file(GLOB NVK_ARCHIVES ${NVK_SDK}/lib/lib*.a)
        list(FILTER NVK_ARCHIVES EXCLUDE REGEX "/lib(EGL|GL|GLESv1_CM|GLESv2|glapi)\\.a$")
        list(REMOVE_ITEM NVK_ARCHIVES ${NVK_SDK}/lib/libvulkan.a)
        file(GLOB NVK_RLIBS ${NVK_SDK}/lib/*.rlib)
        set(NVK_LIBS -Wl,--allow-multiple-definition ${NVK_SDK}/lib/libvulkan.a ${NVK_ARCHIVES} ${NVK_RLIBS})
    endif()
    # relaunch.cpp: every thread and every wait of the program goes through it
    target_link_options(fable PRIVATE -Wl,--wrap=threadCreate -Wl,--wrap=threadClose -Wl,--wrap=svcSleepThread
        -Wl,--wrap=svcWaitProcessWideKeyAtomic -Wl,--wrap=svcWaitSynchronization)
    target_link_libraries(fable PRIVATE
        tomlplusplus::tomlplusplus glslang glslang-default-resource-limits lsfg uamlib spirv_cross_glsl deko3d
        -Wl,--start-group
        ${NVK_LIBS}
        zstd expat z nx stdc++ m pthread
        -Wl,--end-group)

    nx_generate_nacp(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/fable.nacp
        NAME "Fable: The Lost Chapters" AUTHOR "fable-nx" VERSION "0.0.1")
    set(ICON ${HOST}/icon.jpg)
    if(EXISTS ${ICON})
        nx_create_nro(fable NACP ${CMAKE_CURRENT_BINARY_DIR}/fable.nacp ICON ${ICON})
    else()
        nx_create_nro(fable NACP ${CMAKE_CURRENT_BINARY_DIR}/fable.nacp)
    endif()
    # nx_create_nro makes the fable_nro target
endif()
