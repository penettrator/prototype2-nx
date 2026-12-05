# Prototype 2 - Nintendo Switch build (ReXGlue Horizon fork SDK + static NVK).
# Generated code and app sources live in ../project (shared with the Windows build); codegen is a
# separate host step (tools/codegen.ps1) because a cross-built rexglue cannot run here.
# Scheme follows Mercenaries2-NX app/CMakeLists.txt (see X360_TO_SWITCH_PORTING_GUIDE.md stage 4).
cmake_minimum_required(VERSION 3.25)
project(prototype2 VERSION 1.1 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(P2_PROJECT "${CMAKE_CURRENT_SOURCE_DIR}/../project")
set(REXSDK_DIR "" CACHE PATH "ReXGlue SDK source (Horizon fork)")
if(NOT REXSDK_DIR)
    message(FATAL_ERROR "Set REXSDK_DIR to the patched Horizon-fork SDK")
endif()
# WORKLOG #107: the presenter's FSR 1 (EASU + RCAS) and CAS paths only need their SPIR-V, which the SDK ships
# built; the macro also gates members of rex/ui/presenter.h, so it is set for every target (one class layout).
add_compile_definitions(REX_HAS_FIDELITYFX_SDK=1)
add_subdirectory("${REXSDK_DIR}" rexglue-sdk)
option(P2_RELEASE_DIAGNOSTICS_OFF "Use basic FPS integration without SDK profiling" ON)
if(P2_RELEASE_DIAGNOSTICS_OFF)
    set_source_files_properties("${REXSDK_DIR}/src/ui/switch_perf.cpp" DIRECTORY "${REXSDK_DIR}"
        PROPERTIES HEADER_FILE_ONLY TRUE)
    target_sources(rexglue_switch_startup PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/release_perf.cpp")
    set_source_files_properties("${REXSDK_DIR}/src/ui/vulkan/vulkan_presenter.cpp" DIRECTORY "${REXSDK_DIR}/src/ui"
        PROPERTIES COMPILE_DEFINITIONS "REX_SWITCH_RELEASE_DIAGNOSTICS=1")
endif()

if(NOT EXISTS "${P2_PROJECT}/generated/default/sources.cmake")
    message(FATAL_ERROR "Run tools/codegen.ps1 first")
endif()
# sources.cmake lists paths relative to the project directory.
set(_saved_dir "${CMAKE_CURRENT_SOURCE_DIR}")
include("${P2_PROJECT}/generated/default/sources.cmake")
set(P2_GENERATED "")
foreach(src ${GENERATED_SOURCES})
    if(IS_ABSOLUTE "${src}")
        list(APPEND P2_GENERATED "${src}")
    else()
        list(APPEND P2_GENERATED "${P2_PROJECT}/${src}")
    endif()
endforeach()
add_library(prototype2_recomp OBJECT ${P2_GENERATED})
target_include_directories(prototype2_recomp PRIVATE "${P2_PROJECT}" "${P2_PROJECT}/src" "${P2_PROJECT}/generated/default" "${CMAKE_CURRENT_SOURCE_DIR}/../build/switch-hot")
target_link_libraries(prototype2_recomp PRIVATE rex::runtime)
rexglue_apply_target_settings(prototype2_recomp)
target_precompile_headers(prototype2_recomp PRIVATE "${P2_PROJECT}/generated/default/prototype2_pch.h")

set(P2_APP_SOURCES
    "${P2_PROJECT}/src/main.cpp"
    "${P2_PROJECT}/src/switch_screenshot.cpp")
file(GLOB P2_SWITCH_EXTRA CONFIGURE_DEPENDS "${P2_PROJECT}/src/switch_*.cpp" "${P2_PROJECT}/src/native/*.cpp")
option(P2_LAZY_PAIR_TRACE "Construct collision-pair trace records only for sampled calls" ON)
option(P2_COLLISION_FILTER_LOCALS "Keep terminal collision-filter registers local (experimental)" OFF)
if(P2_COLLISION_FILTER_LOCALS)
    set(_p2_collision_source "${P2_PROJECT}/generated/default/prototype2_recomp.109.cpp")
    file(STRINGS "${_p2_collision_source}" _p2_collision_marker
         REGEX "^#if defined[(]P2_COLLISION_FILTER_LOCALS[)] // terminal pair filter$")
    if(NOT _p2_collision_marker)
        message(FATAL_ERROR "Run tools/prepare_collision_filter_locals.py before enabling P2_COLLISION_FILTER_LOCALS")
    endif()
    set_property(SOURCE "${_p2_collision_source}" APPEND PROPERTY
                 COMPILE_DEFINITIONS P2_COLLISION_FILTER_LOCALS=1)
endif()
# PERF pass 77: register-local copy of sub_8275E060 (tools/prepare_ribbon_locals.py); runtime flag p2_ribbon_locals.
option(P2_RIBBON_LOCALS "Build the register-local copy of sub_8275E060 (selected at run time, default off)" ON)
if(P2_RIBBON_LOCALS)
    set(_p2_ribbon_func "${P2_PROJECT}/generated/default/prototype2_recomp.26.cpp")
    set(_p2_ribbon_call "${P2_PROJECT}/generated/default/prototype2_recomp.181.cpp")
    file(STRINGS "${_p2_ribbon_func}" _p2_ribbon_marker REGEX "^#if defined[(]P2_RIBBON_LOCALS[)] // ribbon register locals")
    file(STRINGS "${_p2_ribbon_call}" _p2_ribbon_call_marker REGEX "^#if defined[(]P2_RIBBON_LOCALS[)] // ribbon register locals")
    if(NOT _p2_ribbon_marker OR NOT _p2_ribbon_call_marker)
        message(FATAL_ERROR "Run tools/prepare_ribbon_locals.py before enabling P2_RIBBON_LOCALS")
    endif()
    set_property(SOURCE "${_p2_ribbon_func}" "${_p2_ribbon_call}" "${P2_PROJECT}/src/switch_ribbon_dispatch.cpp"
                 APPEND PROPERTY COMPILE_DEFINITIONS P2_RIBBON_LOCALS=1)
endif()
# PERF pass 79: register-local copies of the collision pair subtree of job 829AC940 (tools/prepare_pair_locals.py);
# runtime flag p2_pair_locals.
option(P2_PAIR_LOCALS "Build the register-local copies of the 829AC940 pair subtree (selected at run time, default off)" ON)
if(P2_PAIR_LOCALS)
    set(_p2_pair_sources "")
    foreach(_n 0 53 71 84 101 152)
        set(_p2_pair_file "${P2_PROJECT}/generated/default/prototype2_recomp.${_n}.cpp")
        file(STRINGS "${_p2_pair_file}" _p2_pair_marker REGEX "^#if defined[(]P2_PAIR_LOCALS[)] // pair register locals")
        if(NOT _p2_pair_marker)
            message(FATAL_ERROR "Run tools/prepare_pair_locals.py before enabling P2_PAIR_LOCALS (${_p2_pair_file})")
        endif()
        list(APPEND _p2_pair_sources "${_p2_pair_file}")
    endforeach()
    set_property(SOURCE ${_p2_pair_sources} "${P2_PROJECT}/src/switch_pair_dispatch.cpp"
                 APPEND PROPERTY COMPILE_DEFINITIONS P2_PAIR_LOCALS=1)
endif()
option(P2_JOB_CHILD_TIMING "Diagnostic timing of calls inside job829AC940" OFF)
if(P2_JOB_CHILD_TIMING)
    if(P2_RELEASE_DIAGNOSTICS_OFF)
        message(FATAL_ERROR "P2_JOB_CHILD_TIMING requires the diagnostic configuration")
    endif()
    set_property(SOURCE "${P2_PROJECT}/generated/default/prototype2_recomp.143.cpp"
                        "${P2_PROJECT}/src/switch_job_child_probe.cpp" APPEND PROPERTY
                 COMPILE_DEFINITIONS P2_JOB_CHILD_TIMING=1)
endif()
if(P2_LAZY_PAIR_TRACE)
    set_property(SOURCE "${P2_PROJECT}/src/switch_collision_probe.cpp" APPEND PROPERTY
                 COMPILE_DEFINITIONS P2_LAZY_PAIR_TRACE=1)
endif()
list(APPEND P2_APP_SOURCES ${P2_SWITCH_EXTRA})
list(REMOVE_DUPLICATES P2_APP_SOURCES)
add_executable(prototype2 ${P2_APP_SOURCES})
# Invalidate saved SPIR-V if any translator implementation or interface changes.
file(GLOB P2_SHADER_CACHE_INPUTS CONFIGURE_DEPENDS
    "${REXSDK_DIR}/src/graphics/pipeline/shader/*.cpp"
    "${REXSDK_DIR}/include/rex/graphics/pipeline/shader/*.h")
list(APPEND P2_SHADER_CACHE_INPUTS "${REXSDK_DIR}/include/rex/graphics/xenos.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${P2_SHADER_CACHE_INPUTS})
set(P2_SHADER_CACHE_DIGEST "")
foreach(input IN LISTS P2_SHADER_CACHE_INPUTS)
    file(SHA256 "${input}" digest)
    string(APPEND P2_SHADER_CACHE_DIGEST "${digest}")
endforeach()
string(SHA256 P2_SHADER_CACHE_DIGEST "${P2_SHADER_CACHE_DIGEST}")
set_property(SOURCE "${P2_PROJECT}/src/native/native_renderer.cpp" APPEND PROPERTY
    COMPILE_DEFINITIONS "P2_SHADER_CACHE_DIGEST=\"${P2_SHADER_CACHE_DIGEST}\"")
target_include_directories(prototype2 PRIVATE "${P2_PROJECT}" "${P2_PROJECT}/src" "${P2_PROJECT}/generated/default" "${CMAKE_CURRENT_SOURCE_DIR}/../build/switch-hot"
    "${REXSDK_DIR}/src/core" "${REXSDK_DIR}/src/graphics" "${REXSDK_DIR}/thirdparty/glslang")
target_link_libraries(prototype2 PRIVATE prototype2_recomp rex::runtime)
rexglue_configure_target(prototype2 GPU_PLUGINS xenos)
if(P2_RELEASE_DIAGNOSTICS_OFF)
    target_compile_definitions(prototype2 PRIVATE P2_RELEASE_DIAGNOSTICS_OFF=1)
endif()

set_property(TARGET prototype2 APPEND PROPERTY LINK_DEPENDS "${REXGLUE_SWITCH_NVK_SDK}/lib/libvulkan.a")
set(P2_SWITCH_HEAP_MB 2048 CACHE STRING "Capped Switch heap size in MiB")
set_source_files_properties("${REXSDK_DIR}/src/ui/runtime_switch.cpp" DIRECTORY "${REXSDK_DIR}"
    PROPERTIES COMPILE_DEFINITIONS "REX_SWITCH_HEAP_MB=${P2_SWITCH_HEAP_MB}")
set(P2_SWITCH_HOST_STACK_MB 8 CACHE STRING "Host stack budget per Xbox thread in MiB")
set_source_files_properties("${REXSDK_DIR}/src/system/xthread.cpp" DIRECTORY "${REXSDK_DIR}/src/system"
    PROPERTIES COMPILE_DEFINITIONS "REX_SWITCH_HOST_STACK_MB=${P2_SWITCH_HOST_STACK_MB}")
# Tens of thousands of registrations; -O3 takes many minutes and it runs once.
set_source_files_properties("${P2_PROJECT}/generated/default/prototype2_register.cpp"
    PROPERTIES COMPILE_OPTIONS "-O0" SKIP_PRECOMPILE_HEADERS ON)
foreach(t prototype2 prototype2_recomp)
    target_compile_options(${t} PRIVATE -ffp-contract=off -fno-strict-aliasing)
endforeach()
rexglue_switch_add_nro(prototype2 NAME "Prototype 2" AUTHOR "penettrator" VERSION "1.1" ICON "${CMAKE_CURRENT_SOURCE_DIR}/../extras/icon.jpg")

option(P2_GUEST_STACK_AUDIT "Instrument generated function returns (diagnostic overhead)" OFF)
foreach(t prototype2 prototype2_recomp)
    target_compile_definitions(${t} PRIVATE P2_GUEST_STACK_AUDIT=$<BOOL:${P2_GUEST_STACK_AUDIT}>)
endforeach()

option(P2_TASK_LIFETIME_AUDIT "Record targeted task lifecycle events (diagnostic)" OFF)
foreach(t prototype2 prototype2_recomp)
    target_compile_definitions(${t} PRIVATE P2_TASK_LIFETIME_AUDIT=$<BOOL:${P2_TASK_LIFETIME_AUDIT}>)
endforeach()

option(P2_DIRECT_CALLS "Allow inlining of unhooked generated calls" OFF)
foreach(t prototype2 prototype2_recomp)
    target_compile_definitions(${t} PRIVATE P2_DIRECT_CALLS=$<BOOL:${P2_DIRECT_CALLS}>)
endforeach()
if(P2_DIRECT_CALLS)
    set_property(SOURCE "${P2_PROJECT}/generated/default/prototype2_recomp.0.cpp" APPEND PROPERTY
      COMPILE_OPTIONS "-fopt-info-inline-optimized=/work/build/direct-call-inlining.0.log")
endif()

# First LTO stage is limited to guest code. Native renderer/xxHash/SDK keep their
# validated compilation settings; do not couple driver/cache changes to this test.
option(P2_GUEST_LTO "Optimize generated guest code across translation units" OFF)
if(P2_GUEST_LTO)
    if(NOT P2_DIRECT_CALLS)
        message(FATAL_ERROR "Guest LTO experiment requires protected direct calls")
    endif()
    target_compile_options(prototype2_recomp PRIVATE -flto -fno-fat-lto-objects -frounding-math)
    target_link_options(prototype2 PRIVATE -flto=2 -flto-partition=balanced -frounding-math
      -ffp-contract=off -fno-strict-aliasing)
endif()

# PERF pass 10 (from sa2-nx docs/cpu-rounds.md, ReXGlue 0.10 family): compiler-only items for the recompiled guest
# code, each exact by construction and each with its own switch (default OFF = previous build):
#  - P2_OMIT_FRAME_POINTER: AArch64 GCC keeps the x29 chain in every non-leaf function (65,000 "mov x29, sp" in the
#    release ELF); this frees x29 for the register-hungry recompiled code. Guest stack chains in the diagnostic
#    sampler stop at guest frames (pc samples unaffected). PGO counters are not affected.
#  - P2_NO_MATH_ERRNO: sqrt without the errno check and library branch; nothing reads errno (-ftrapping-math kept).
#  - P2_GUEST_INLINE_AUTO / P2_GUEST_INLINE_GROWTH: the LTO inliner's limits for guest code with a profile (sa2-nx:
#    64 / 12 % -> 41 % fewer executed calls). GCC keeps these per function, so they are compile options.
option(P2_OMIT_FRAME_POINTER "Guest code without the x29 frame chain" OFF)
option(P2_NO_MATH_ERRNO "-fno-math-errno on the guest code" OFF)
set(P2_GUEST_INLINE_AUTO "" CACHE STRING "--param=max-inline-insns-auto for guest code (empty: compiler default)")
set(P2_GUEST_INLINE_GROWTH "" CACHE STRING "--param=inline-unit-growth for guest code (empty: compiler default)")
if(P2_OMIT_FRAME_POINTER)
    target_compile_options(prototype2_recomp PRIVATE -fomit-frame-pointer)
endif()
if(P2_NO_MATH_ERRNO)
    target_compile_options(prototype2_recomp PRIVATE -fno-math-errno)
endif()
if(P2_GUEST_INLINE_AUTO)
    target_compile_options(prototype2_recomp PRIVATE --param=max-inline-insns-auto=${P2_GUEST_INLINE_AUTO})
endif()
if(P2_GUEST_INLINE_GROWTH)
    target_compile_options(prototype2_recomp PRIVATE --param=inline-unit-growth=${P2_GUEST_INLINE_GROWTH})
endif()
# PERF pass 12: P2_GUEST_O2 builds the guest code at -O2 instead of -O3 (sa2-nx: smaller hot code, fewer i-cache misses
# on the A57; the profile still fits: -O level does not change the instrumented CFG). P2_RO_CONSTANTS_OFF turns the
# folded read-only constants (tools/p2_ro_constants.py) back into loads.
option(P2_GUEST_O2 "Guest code at -O2 instead of -O3" OFF)
option(P2_RO_CONSTANTS_OFF "Folded .rdata constants back to guest loads" OFF)
if(P2_GUEST_O2)
    target_compile_options(prototype2_recomp PRIVATE -O2)
    target_link_options(prototype2 PRIVATE -O2)
endif()
if(P2_RO_CONSTANTS_OFF)
    target_compile_definitions(prototype2_recomp PRIVATE REX_RO_CONSTANTS_OFF=1)
endif()
# PERF pass 13 (sa2-nx codegen rounds, tools/p2_*.py on the generated code): P2_ICALL_CENSUS counts every guest
# indirect call (site, target) for tools/p2_indirect_calls.py --promote (measurement build only). Compile-time
# switches back: REX_FLOAT_LOADS_INTEGER, REX_SINGLE_FLOATS_OFF, REX_INLINE_MEMCALLS_OFF, P2_PROMOTIONS_OFF,
# REX_RO_CONSTANTS_OFF (P2_GUEST_EXTRA_DEFS, ;-list).
option(P2_ICALL_CENSUS "Count guest indirect calls per site and target (measurement build)" OFF)
set(P2_GUEST_EXTRA_DEFS "" CACHE STRING "Extra compile definitions for the guest code (;-list)")
if(P2_ICALL_CENSUS)
    target_compile_definitions(prototype2_recomp PRIVATE P2_ICALL_CENSUS=1)
endif()
if(P2_GUEST_EXTRA_DEFS)
    target_compile_definitions(prototype2_recomp PRIVATE ${P2_GUEST_EXTRA_DEFS})
endif()
message(STATUS "P2 pass 13: icall census ${P2_ICALL_CENSUS}, extra defs '${P2_GUEST_EXTRA_DEFS}'")
message(STATUS "P2 pass 12: guest -O2 ${P2_GUEST_O2}, ro-constants-off ${P2_RO_CONSTANTS_OFF}")
message(STATUS "P2 guest codegen: omit-frame-pointer ${P2_OMIT_FRAME_POINTER}, no-math-errno ${P2_NO_MATH_ERRNO}, inline-auto '${P2_GUEST_INLINE_AUTO}', unit-growth '${P2_GUEST_INLINE_GROWTH}'")

option(P2_LEAF_LOCALS "Cache complete register images in callback-free guest leaf functions" OFF)
option(P2_ARM_VMX "Lower integer VMX permutes and partial stores directly to ARM64" OFF)
foreach(t prototype2 prototype2_recomp)
 target_compile_definitions(${t} PRIVATE P2_LEAF_LOCALS=$<BOOL:${P2_LEAF_LOCALS}> P2_ARM_VMX=$<BOOL:${P2_ARM_VMX}>)
endforeach()
if(P2_LEAF_LOCALS AND P2_GUEST_STACK_AUDIT)
 message(FATAL_ERROR "Leaf register cache requires context-reading stack diagnostics off")
endif()
option(P2_NVK_AB_DIAG "Enable live NVK A/B diagnostic telemetry in switch_nvk_ab.cpp" OFF)
if(P2_NVK_AB_DIAG)
    target_compile_definitions(prototype2 PRIVATE P2_NVK_AB_DIAG=1)
    if(TARGET rexglue_switch_startup)
        target_compile_definitions(rexglue_switch_startup PRIVATE P2_NVK_AB_DIAG=1)
    endif()
endif()
# Diagnostic wrappers preserve all original NVK/WSI/libnx arguments and returns.
target_link_options(prototype2 PRIVATE "LINKER:--wrap=bqQueueBuffer")

# WORKLOG #126: profile-guided optimization of the generated guest code (prototype2_recomp only).
# GEN: instrumented build, the game writes /pgo/*.gcda on the SD card (switch_pgo.cpp); USE: optimized with them.
# Both stages must use the same build directory layout (-fprofile-prefix-path strips it from the file names).
set(P2_PGO "OFF" CACHE STRING "Application and guest code PGO stage: OFF, GEN or USE")
set(P2_PGO_DATA "${CMAKE_CURRENT_SOURCE_DIR}/../config/pgo-data" CACHE STRING "Directory with the .gcda files for P2_PGO=USE")
option(P2_PGO_SDK "PERF pass 47: also profile the SDK runtime/core/audio libraries" ON)
set(P2_PGO_GEN_DIR "/pgo" CACHE STRING "SD folder the GEN build writes its .gcda files to (PERF pass 13: a fresh one per session)")
if(P2_PGO STREQUAL "GEN")
    # run97: the indirect-call value profiler uses a thread-local libgcov variable, null on guest threads (crash at
    # start): arc counts only.
    target_compile_options(prototype2_recomp PRIVATE -fprofile-generate=${P2_PGO_GEN_DIR} -fno-profile-values -fprofile-update=single
      "-fprofile-prefix-path=${CMAKE_BINARY_DIR}")
    target_link_options(prototype2 PRIVATE -fprofile-generate=${P2_PGO_GEN_DIR})
    target_compile_definitions(prototype2 PRIVATE P2_PGO_GEN=1 "P2_PGO_GEN_DIR_STR=\"${P2_PGO_GEN_DIR}\"")
    # WORKLOG #127: the port's own code too (native renderer, skinning, culling: ring and sim thread work).
    target_compile_options(prototype2 PRIVATE -fprofile-generate=${P2_PGO_GEN_DIR} -fno-profile-values -fprofile-update=single
      "-fprofile-prefix-path=${CMAKE_BINARY_DIR}")
    # PERF pass 47: the SDK's runtime, core and audio libraries too (HLE kernel, threading, XMA wrapper).
    if(P2_PGO_SDK)
      foreach(_p2_sdk_target rexruntime rexcore rexaudio)
        if(TARGET ${_p2_sdk_target})
          target_compile_options(${_p2_sdk_target} PRIVATE -fprofile-generate=${P2_PGO_GEN_DIR} -fno-profile-values
            -fprofile-update=single "-fprofile-prefix-path=${CMAKE_BINARY_DIR}")
        endif()
      endforeach()
    endif()
elseif(P2_PGO STREQUAL "USE")
    target_compile_options(prototype2_recomp PRIVATE "-fprofile-use=${P2_PGO_DATA}" -fprofile-partial-training -fprofile-correction
      "-fprofile-prefix-path=${CMAKE_BINARY_DIR}" -Wno-missing-profile -Wno-coverage-mismatch)
    target_link_options(prototype2 PRIVATE "-fprofile-use=${P2_PGO_DATA}" -fprofile-partial-training)
    target_compile_options(prototype2 PRIVATE "-fprofile-use=${P2_PGO_DATA}" -fprofile-partial-training
      -fprofile-correction "-fprofile-prefix-path=${CMAKE_BINARY_DIR}" -Wno-missing-profile -Wno-coverage-mismatch)
    if(P2_PGO_SDK)
      foreach(_p2_sdk_target rexruntime rexcore rexaudio)
        if(TARGET ${_p2_sdk_target})
          target_compile_options(${_p2_sdk_target} PRIVATE "-fprofile-use=${P2_PGO_DATA}" -fprofile-partial-training
            -fprofile-correction "-fprofile-prefix-path=${CMAKE_BINARY_DIR}" -Wno-missing-profile -Wno-coverage-mismatch)
        endif()
      endforeach()
    endif()
endif()
