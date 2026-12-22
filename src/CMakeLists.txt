cmake_minimum_required(VERSION 3.20)
project(f1ce_recomp C CXX)

# Static recompilation of Formula One: Championship Edition (PS3) for the browser and headless tests.
# Generated sources come from tools/recomp.py (run it first); game data is read at runtime.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# The desktop host is maintained upstream.
set(F1CE_HOST WEB CACHE STRING "Host backend: WEB (browser) or NULL (headless)")
set_property(CACHE F1CE_HOST PROPERTY STRINGS WEB NULL)
if(NOT F1CE_HOST STREQUAL "WEB" AND NOT F1CE_HOST STREQUAL "NULL")
  message(FATAL_ERROR "F1CE_HOST must be WEB or NULL")
endif()
option(F1CE_TRACE_PC "Track the guest PC of memory accesses and F1CE_WATCH_LINE stores (debugging, slower)" OFF)
if(F1CE_TRACE_PC)
  add_compile_definitions(F1CE_TRACE_PC)
endif()

# Profile-guided and link-time optimisation (clang).
# GEN = instrumented training build, writes <F1CE_PGO_DIR>/default_<id>.profraw when the game exits;
# USE = optimised with F1CE_PGO_PROFILE (tools/pgo_train.sh runs the training and merges the profile).
set(F1CE_PGO OFF CACHE STRING "Profile-guided optimisation: OFF, GEN (training build) or USE")
set_property(CACHE F1CE_PGO PROPERTY STRINGS OFF GEN USE)
set(F1CE_PGO_DIR "${CMAKE_SOURCE_DIR}/pgo/raw" CACHE PATH "Where the F1CE_PGO=GEN build writes its raw profiles")
set(F1CE_PGO_PROFILE "${CMAKE_SOURCE_DIR}/pgo/f1ce.profdata" CACHE FILEPATH "Merged profile for F1CE_PGO=USE")
option(F1CE_LTO "ThinLTO across the game" OFF)
set(F1CE_OPT_COMPILE)
set(F1CE_OPT_LINK)
if(F1CE_PGO STREQUAL "GEN")
  list(APPEND F1CE_OPT_COMPILE -fprofile-generate=${F1CE_PGO_DIR})
  list(APPEND F1CE_OPT_LINK -fprofile-generate=${F1CE_PGO_DIR})
  add_compile_definitions(F1CE_PGO_GEN)
elseif(F1CE_PGO STREQUAL "USE")
  if(NOT EXISTS "${F1CE_PGO_PROFILE}")
    message(FATAL_ERROR "F1CE_PGO=USE: no profile at ${F1CE_PGO_PROFILE} (run tools/pgo_train.sh)")
  endif()
  # functions changed since the training (recomp.py, runtime edits) just lose their profile
  list(APPEND F1CE_OPT_COMPILE -fprofile-use=${F1CE_PGO_PROFILE} -Wno-profile-instr-unprofiled
    -Wno-profile-instr-out-of-date -Wno-profile-instr-missing -Wno-backend-plugin)
elseif(F1CE_PGO)
  message(FATAL_ERROR "F1CE_PGO must be OFF, GEN or USE")
endif()
if(F1CE_LTO)
  list(APPEND F1CE_OPT_COMPILE -flto=thin)
  list(APPEND F1CE_OPT_LINK -flto=thin -Wl,--thinlto-cache-dir=${CMAKE_BINARY_DIR}/lto_cache)
endif()
add_compile_options(${F1CE_OPT_COMPILE})
add_link_options(${F1CE_OPT_LINK})

file(GLOB GENERATED_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/generated/ppu_*.cpp)
if(NOT GENERATED_SOURCES)
  message(FATAL_ERROR "No generated sources: run 'python tools/recomp.py' first")
endif()

set(RUNTIME_SOURCES
  runtime/core.cpp
  runtime/loader.cpp
  runtime/self_decrypt.cpp
  runtime/lv2.cpp
  runtime/fs.cpp
  runtime/car_log.cpp
  runtime/tt_probe.cpp
  runtime/ai_skill.cpp
  runtime/hle_sys.cpp
  runtime/hle_misc.cpp
  runtime/hle_aspect.cpp
  runtime/hle_cubemap.cpp
  runtime/hle_gfxopts.cpp
  runtime/hle_skipfn.cpp
  runtime/hle_joblist.cpp
  runtime/hle_quickrace.cpp
  runtime/hle_boot.cpp
  runtime/hle_lzss.cpp
  runtime/hle_frontend.cpp
  runtime/hle_physics.cpp
  runtime/hle_handling.cpp
  runtime/hle_ai.cpp
  runtime/hle_penalties.cpp
  runtime/hle_mfd.cpp
  runtime/hle_replay.cpp
  runtime/hle_rumble.cpp
  runtime/hle_aidrive.cpp
  runtime/hle_usbd.cpp
  runtime/hle_net.cpp
  runtime/hle_online_qa.cpp
  runtime/hle_camera.cpp
  runtime/practice_ghost.cpp
  runtime/hle_gcm.cpp
  runtime/hle_spurs.cpp
  runtime/hle_savedata.cpp
  runtime/spu.cpp
  runtime/spu_pm.cpp
  runtime/hle_geom.cpp
  runtime/geom_native_job.cpp
  runtime/geom_skin_job.cpp
  runtime/geom_op0.cpp
)
if(F1CE_HOST STREQUAL "WEB")
  # browser: WebGL2 renderer (rsx_gl.cpp under __EMSCRIPTEN__), keyboard, no SDL (runtime/host_web.cpp)
  list(APPEND RUNTIME_SOURCES runtime/host_web.cpp runtime/rsx.cpp runtime/rsx_common.cpp runtime/rsx_gl.cpp)
else()
  list(APPEND RUNTIME_SOURCES runtime/host_null.cpp runtime/rsx_null.cpp)
endif()

# x86-64-v3 (AVX2/FMA): needed for fused VMX multiply-add and fast byte swaps.
# Spelled out as features because zig's driver does not accept -march=x86-64-v3.
set(ARCH_FLAGS -msse4.2 -mpopcnt -mavx -mavx2 -mfma -mbmi -mbmi2 -mlzcnt -mmovbe -mf16c)
if(EMSCRIPTEN)
  # wasm32: SSE/AVX intrinsics map onto SIMD128 (emscripten headers); bmi/lzcnt/movbe/f16c/popcnt have no wasm flag
  set(ARCH_FLAGS -msimd128 -msse4.2 -mavx -mavx2 -mfma)
  add_compile_options(-pthread -fwasm-exceptions)   # ThreadExit (core.cpp) and LuaError (hle_frontend.cpp) unwind guest frames
  # guest window = linear memory (ppu_runtime.h gmem): guest regions below 816 MiB, host data/heap from there to 1200 MiB
  # (kernel.h mem::HOST_BASE = 0x33000000 / HOST_END = 0x4B000000; mem::init checks both)
  add_link_options(-O1 -Wl,--strip-debug -pthread -fwasm-exceptions -sPROXY_TO_PTHREAD -sGLOBAL_BASE=855638016 -sINITIAL_MEMORY=1258291200
    -sSTACK_SIZE=2MB -sDEFAULT_PTHREAD_STACK_SIZE=1MB -sASSERTIONS=0 -sEXIT_RUNTIME=1
    -sPTHREAD_POOL_SIZE=10 -sPTHREAD_POOL_SIZE_STRICT=0)   # main, rsx, rsx_parse, vblank, ... start without a Worker spawn each
  add_link_options(-Wl,--wrap=fma)   # core.cpp: the guest's single-precision fused multiply-adds as one rounded add
  if(F1CE_HOST STREQUAL "WEB")
    add_link_options(-sMIN_WEBGL_VERSION=2 -sMAX_WEBGL_VERSION=2 -sENVIRONMENT=web,worker -lidbfs.js -lwebsocket.js
      --pre-js=${CMAKE_SOURCE_DIR}/wasm/pre_web.js)   # idbfs: the player's saves persist (pre_web.js)
  endif()
  if(F1CE_HOST STREQUAL "NULL")
    add_link_options(-sNODERAWFS=1 -sENVIRONMENT=node --pre-js=${CMAKE_SOURCE_DIR}/wasm/pre_node.js)   # M1: headless in node, real files
  endif()
endif()

option(F1CE_HOST_GUARD "wasm diagnostic: guest stores into the host's linear memory are fatal (ppu_runtime.h)" OFF)
if(F1CE_HOST_GUARD)
  add_compile_definitions(F1CE_HOST_GUARD)
endif()
add_library(ppu_generated OBJECT ${GENERATED_SOURCES})
# files whose giant functions (up to ~14k lines) take hours to compile instrumented: trained without a profile
set(F1CE_PGO_SKIP ppu_030 ppu_035 ppu_045 CACHE STRING "Generated files built without PGO instrumentation")
if(F1CE_PGO STREQUAL "GEN")
  foreach(f ${F1CE_PGO_SKIP})
    set_property(SOURCE ${CMAKE_SOURCE_DIR}/generated/${f}.cpp APPEND PROPERTY COMPILE_OPTIONS -fno-profile-generate)
  endforeach()
endif()
target_include_directories(ppu_generated PRIVATE runtime generated)
target_compile_definitions(ppu_generated PRIVATE PPU_GENERATED_TU)
set(PPU_OPT_FLAG -O2)
target_compile_options(ppu_generated PRIVATE ${ARCH_FLAGS} ${PPU_OPT_FLAG} -fno-strict-aliasing -Wno-unused-label
  -Wno-unused-variable -Wno-parentheses-equality -fwrapv)

# Ahead-of-time translated SPU blocks (src/tools/spu_aot.py from src/tools/spu_blocks.bin.z).
set(_spu_table "${CMAKE_SOURCE_DIR}/generated/spu/spu_aot_table.cpp")
set(_spu_blocks "${CMAKE_SOURCE_DIR}/tools/spu_blocks.bin.z")
set(_spu_aot_py "${CMAKE_SOURCE_DIR}/tools/spu_aot.py")
if(EXISTS "${_spu_blocks}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_spu_blocks}" "${_spu_aot_py}")
  if(NOT EXISTS "${_spu_table}" OR "${_spu_blocks}" IS_NEWER_THAN "${_spu_table}" OR "${_spu_aot_py}" IS_NEWER_THAN "${_spu_table}")
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    execute_process(COMMAND "${Python3_EXECUTABLE}" "${_spu_aot_py}" RESULT_VARIABLE _spu_rc)
    if(NOT _spu_rc EQUAL 0)
      message(FATAL_ERROR "src/tools/spu_aot.py failed with exit code ${_spu_rc}")
    endif()
  endif()
endif()
unset(_spu_table)
unset(_spu_blocks)
unset(_spu_aot_py)
file(GLOB SPU_AOT_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/generated/spu/*.cpp)
if(NOT SPU_AOT_SOURCES)
  if(EXISTS "${CMAKE_SOURCE_DIR}/tools/spu_blocks.bin.z")
    message(FATAL_ERROR "src/generated/spu/ is empty despite spu_blocks.bin.z being present")
  endif()
  file(WRITE ${CMAKE_SOURCE_DIR}/generated/spu/spu_aot_table.cpp
    "#include \"spu.h\"
const SpuAotBlock g_spu_aot[1] = {{0, nullptr, -1}};
const u32 g_spu_aot_count = 0;
const SpuAotCluster g_spu_aot_clusters[1] = {{0, 0, 0, nullptr, 0, nullptr, nullptr, 0}};
const u32 g_spu_aot_cluster_count = 0;
")
  set(SPU_AOT_SOURCES ${CMAKE_SOURCE_DIR}/generated/spu/spu_aot_table.cpp)
endif()
# the geometry job's call trees as native functions (tools/spu_native_fn.py, GEOMETRY_JOB.md); a folder of their own:
# spu_aot.py clears generated/spu
set(_spu_native_py "${CMAKE_SOURCE_DIR}/tools/spu_native_fn.py")
set(_spu_eboot_elf "${CMAKE_SOURCE_DIR}/input/EBOOT.elf")
set(_spu_native_stamp "${CMAKE_SOURCE_DIR}/generated/spu_geom/native_jobs.cpp")
if(EXISTS "${_spu_native_py}" AND EXISTS "${_spu_eboot_elf}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${_spu_native_py}" "${CMAKE_SOURCE_DIR}/tools/spu_aot.py" "${CMAKE_SOURCE_DIR}/tools/spu.py" "${_spu_eboot_elf}")
  if(NOT EXISTS "${_spu_native_stamp}" OR "${_spu_native_py}" IS_NEWER_THAN "${_spu_native_stamp}"
     OR "${CMAKE_SOURCE_DIR}/tools/spu_aot.py" IS_NEWER_THAN "${_spu_native_stamp}"
     OR "${_spu_eboot_elf}" IS_NEWER_THAN "${_spu_native_stamp}")
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    execute_process(COMMAND "${Python3_EXECUTABLE}" "${_spu_native_py}" RESULT_VARIABLE _spu_nat_rc)
    if(NOT _spu_nat_rc EQUAL 0)
      message(FATAL_ERROR "src/tools/spu_native_fn.py failed with exit code ${_spu_nat_rc}")
    endif()
  endif()
endif()
unset(_spu_native_py)
unset(_spu_eboot_elf)
unset(_spu_native_stamp)
file(GLOB SPU_GEOM_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/generated/spu_geom/*.cpp)
list(APPEND SPU_AOT_SOURCES ${SPU_GEOM_SOURCES})
add_library(spu_aot OBJECT ${SPU_AOT_SOURCES})
target_include_directories(spu_aot PRIVATE runtime generated)
target_compile_options(spu_aot PRIVATE ${ARCH_FLAGS} ${PPU_OPT_FLAG} -fno-strict-aliasing -fwrapv -Wno-unused-function -Wno-unused-label)

# The runtime is shared by the game (f1ce: EBOOT.BIN) and the multiplayer executable the game exitspawns into
# (f1ce_online: ONLINE.BIN, translated by 'tools/recomp.py online' into generated_online; built when that exists).
add_library(f1ce_runtime OBJECT ${RUNTIME_SOURCES})
target_include_directories(f1ce_runtime PRIVATE runtime generated)
target_compile_options(f1ce_runtime PRIVATE ${ARCH_FLAGS} -fno-strict-aliasing -fwrapv)
if(F1CE_HOST STREQUAL "WEB")
  # The browser switches images by navigation and carries the native room protocol over WebSocket.
  target_compile_definitions(f1ce_runtime PRIVATE F1CE_HOST_WEB F1CE_WEB_ROOM)
  # Build stamp (tools/build_stamp.py): git HEAD + dirty flag, rechecked on every ninja run and rewritten only when it
  # changes. The wasm carries it (host_web.cpp prints "[fce] engine"), the staged index.html gets the same (wasm/data.cmake).
  # The repo is found through the real path of this file, so a build from a symlinked source tree stamps the right checkout.
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  get_filename_component(_cml_real "${CMAKE_CURRENT_LIST_FILE}" REALPATH)
  get_filename_component(F1CE_STAMP_REPO "${_cml_real}/../.." ABSOLUTE)
  set(F1CE_STAMP_CPP "${CMAKE_BINARY_DIR}/build_stamp.cpp")
  add_custom_target(f1ce_stamp
    COMMAND "${Python3_EXECUTABLE}" "${F1CE_STAMP_REPO}/tools/build_stamp.py" "${F1CE_STAMP_REPO}" "${F1CE_STAMP_CPP}"
    BYPRODUCTS "${F1CE_STAMP_CPP}" VERBATIM)
  target_sources(f1ce_runtime PRIVATE "${F1CE_STAMP_CPP}")
  add_dependencies(f1ce_runtime f1ce_stamp)
endif()
if(F1CE_PGO STREQUAL "USE")   # a new profile recompiles the game's own sources
  set_property(SOURCE ${RUNTIME_SOURCES} ${GENERATED_SOURCES} ${SPU_AOT_SOURCES} APPEND PROPERTY OBJECT_DEPENDS
    ${F1CE_PGO_PROFILE})
endif()
file(GLOB ONLINE_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/generated_online/ppu_*.cpp)
if(ONLINE_SOURCES)
  add_library(ppu_generated_online OBJECT ${ONLINE_SOURCES})
  target_include_directories(ppu_generated_online PRIVATE runtime generated_online)
  target_compile_definitions(ppu_generated_online PRIVATE PPU_GENERATED_TU)
  target_compile_options(ppu_generated_online PRIVATE ${ARCH_FLAGS} ${PPU_OPT_FLAG} -fno-strict-aliasing -Wno-unused-label
    -Wno-unused-variable -Wno-parentheses-equality -fwrapv)
endif()

function(f1ce_game target generated)
  add_executable(${target} $<TARGET_OBJECTS:f1ce_runtime> $<TARGET_OBJECTS:${generated}> $<TARGET_OBJECTS:spu_aot>)
  if(F1CE_HOST STREQUAL "WEB")
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS ${CMAKE_SOURCE_DIR}/wasm/pre_web.js)   # pre_web.js edits relink
  endif()
  if(WIN32)
    target_link_options(${target} PRIVATE -static -Wl,--stack,8388608 -Wl,-Map=${target}.map)
  elseif(NOT EMSCRIPTEN)
    find_package(Threads REQUIRED)
    target_link_libraries(${target} PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
    # native builds (linux/build.sh): libstdc++/libgcc linked in, so the AppImage needs only the build machine's glibc
    # or newer (the zig cross build links libc++ statically and targets glibc 2.28)
    if(NOT CMAKE_CROSSCOMPILING)
      target_link_options(${target} PRIVATE -static-libstdc++ -static-libgcc)
    endif()
  endif()
endfunction()
f1ce_game(f1ce ppu_generated)
if(ONLINE_SOURCES)
  f1ce_game(f1ce_online ppu_generated_online)
endif()

include(wasm/data.cmake)   # browser: the disc over HTTP (src/wasm/data_*.cpp) and automated site/ staging
