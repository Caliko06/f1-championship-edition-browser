# Include after the f1ce_game calls. NULL defaults to the existing Node build.
if(NOT EMSCRIPTEN)
  return()
endif()

set(browser_data_default OFF)
if(F1CE_HOST STREQUAL "WEB")
  set(browser_data_default ON)
endif()
option(F1CE_BROWSER_DATA "Read the disc over HTTP in the browser" ${browser_data_default})
unset(browser_data_default)
if(NOT F1CE_BROWSER_DATA)
  return()
endif()

target_sources(f1ce_runtime PRIVATE
  "${CMAKE_CURRENT_LIST_DIR}/data_index.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/data_range.cpp")
set_property(SOURCE runtime/fs.cpp APPEND PROPERTY COMPILE_DEFINITIONS F1CE_BROWSER_DATA=1)

# Automated browser site staging: builds a complete, self-contained ${CMAKE_BINARY_DIR}/site/
# directory with index.html, f1ce.{js,wasm}, f1ce_online.{js,wasm}, data_manifest.json, and
# (when a local disc is present) a PS3_GAME symlink for local serving.
set(F1CE_SITE_DIR "${CMAKE_BINARY_DIR}/site" CACHE PATH "Output directory for staged browser site artifacts")
set(F1CE_DATA_MANIFEST "chill" CACHE STRING "Disc manifest profile for tools/make_manifest_web.py (chill|lean|all|<tsv path>)")
get_filename_component(F1CE_REPO_ROOT "${CMAKE_SOURCE_DIR}/.." ABSOLUTE)

set(_default_disc "${F1CE_REPO_ROOT}/game/[BCES-00005]-Formula 1 Championship Edition/PS3_GAME")
if(NOT EXISTS "${_default_disc}/PARAM.SFO" AND EXISTS "${F1CE_REPO_ROOT}/game/PS3_GAME/PARAM.SFO")
  set(_default_disc "${F1CE_REPO_ROOT}/game/PS3_GAME")
endif()
set(F1CE_DISC_DIR "${_default_disc}" CACHE PATH "Path to unpacked PS3_GAME disc directory")
unset(_default_disc)

# S4 design C, the default: serve a staged PS3_GAME whose Wad archives hold every entry decoded (Wad::open skips LZSS
# when stored == size) under their own names (offline.u1.wad, manifest "alias"), so tools/stage_brc.py brotli-compresses
# them. Cold boot to the first picture at 20 Mbit/s 150 ms: 89.7 -> 70.9 MB on the wire, 37.6 -> 30.9 s (2026-12-17).
# OFF serves the retail disc unchanged.
option(F1CE_UNPACKED_WADS "Stage and serve unpacked WADs (tools/stage_unpacked_disc.py)" ON)
set(_site_disc "${F1CE_DISC_DIR}")
if(F1CE_UNPACKED_WADS)
  set(_site_disc "${CMAKE_BINARY_DIR}/disc_unpacked/PS3_GAME")
  set(_staged_sizes "${CMAKE_BINARY_DIR}/disc_unpacked/sizes.json")
endif()

set(F1CE_SITE_OUTPUTS)

foreach(target IN ITEMS f1ce f1ce_online)
  if(NOT TARGET ${target})
    continue()
  endif()
  set(F1CE_BOOT_IMAGE EBOOT)
  if(target STREQUAL "f1ce_online")
    set(F1CE_BOOT_IMAGE ONLINE)
  endif()
  set(boot_js "${CMAKE_CURRENT_BINARY_DIR}/data_boot_${target}.js")
  configure_file("${CMAKE_CURRENT_LIST_DIR}/data_boot.js" "${boot_js}" @ONLY)
  target_link_options(${target} PRIVATE
    -sNODERAWFS=0 -sENVIRONMENT=web,worker
    "--pre-js=${boot_js}")
  set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${boot_js}")

  # Replace any legacy manual symlinks in site/ so Ninja stages real, self-contained files.
  foreach(ext IN ITEMS js wasm)
    set(_staged "${F1CE_SITE_DIR}/${target}.${ext}")
    if(IS_SYMLINK "${_staged}")
      file(REMOVE "${_staged}")
    endif()
  endforeach()

  if(APPLE OR CMAKE_HOST_APPLE)
    set(_stage_copy cp -c)
  else()
    set(_stage_copy ${CMAKE_COMMAND} -E copy)
  endif()

  add_custom_command(
    OUTPUT "${F1CE_SITE_DIR}/${target}.js" "${F1CE_SITE_DIR}/${target}.wasm"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${F1CE_SITE_DIR}"
    COMMAND ${CMAKE_COMMAND} -E rm -f "${F1CE_SITE_DIR}/${target}.js" "${F1CE_SITE_DIR}/${target}.wasm" "${F1CE_SITE_DIR}/${target}.wasm.br"
    COMMAND ${_stage_copy} "$<TARGET_FILE:${target}>" "${F1CE_SITE_DIR}/${target}.js"
    COMMAND ${_stage_copy} "${CMAKE_BINARY_DIR}/${target}.wasm" "${F1CE_SITE_DIR}/${target}.wasm"
    DEPENDS ${target}
    COMMENT "Staging ${target}.{js,wasm} -> ${F1CE_SITE_DIR}"
  )
  list(APPEND F1CE_SITE_OUTPUTS "${F1CE_SITE_DIR}/${target}.js" "${F1CE_SITE_DIR}/${target}.wasm")
endforeach()

if(TARGET f1ce_stamp)
  add_custom_command(
    OUTPUT "${F1CE_SITE_DIR}/index.html"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${F1CE_SITE_DIR}"
    COMMAND "${Python3_EXECUTABLE}" "${F1CE_STAMP_REPO}/tools/build_stamp.py" --html "${F1CE_STAMP_CPP}"
      "${CMAKE_CURRENT_LIST_DIR}/index.html" "${F1CE_SITE_DIR}/index.html"
    DEPENDS "${CMAKE_CURRENT_LIST_DIR}/index.html" "${F1CE_STAMP_CPP}" f1ce_stamp
    COMMENT "Staging index.html (build stamp) -> ${F1CE_SITE_DIR}"
  )
else()
  add_custom_command(
    OUTPUT "${F1CE_SITE_DIR}/index.html"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${F1CE_SITE_DIR}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_LIST_DIR}/index.html" "${F1CE_SITE_DIR}/index.html"
    DEPENDS "${CMAKE_CURRENT_LIST_DIR}/index.html"
    COMMENT "Staging index.html -> ${F1CE_SITE_DIR}"
  )
endif()
list(APPEND F1CE_SITE_OUTPUTS "${F1CE_SITE_DIR}/index.html")

add_custom_command(
  OUTPUT "${F1CE_SITE_DIR}/seed_profiles.json"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${F1CE_SITE_DIR}"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_LIST_DIR}/seed_profiles.json" "${F1CE_SITE_DIR}/seed_profiles.json"
  DEPENDS "${CMAKE_CURRENT_LIST_DIR}/seed_profiles.json"
  COMMENT "Staging seed_profiles.json -> ${F1CE_SITE_DIR}"
)
list(APPEND F1CE_SITE_OUTPUTS "${F1CE_SITE_DIR}/seed_profiles.json")

add_custom_command(
  OUTPUT "${F1CE_SITE_DIR}/online_warm.json"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${F1CE_SITE_DIR}"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_LIST_DIR}/online_warm.json" "${F1CE_SITE_DIR}/online_warm.json"
  DEPENDS "${CMAKE_CURRENT_LIST_DIR}/online_warm.json"
  COMMENT "Staging online_warm.json -> ${F1CE_SITE_DIR}"
)
list(APPEND F1CE_SITE_OUTPUTS "${F1CE_SITE_DIR}/online_warm.json")

# public/: what crawlers, link previews and the browser chrome fetch (robots, sitemap, llms.txt, manifest, icons, og.jpg,
# the loader frame). Served as-is; deploy/worker.mjs PUBLIC lists the same names.
file(GLOB F1CE_PUBLIC CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/public/*")
foreach(_pub IN LISTS F1CE_PUBLIC)
  get_filename_component(_name "${_pub}" NAME)
  add_custom_command(
    OUTPUT "${F1CE_SITE_DIR}/${_name}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${F1CE_SITE_DIR}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_pub}" "${F1CE_SITE_DIR}/${_name}"
    DEPENDS "${_pub}"
  )
  list(APPEND F1CE_SITE_OUTPUTS "${F1CE_SITE_DIR}/${_name}")
endforeach()

if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/shader_seed.bin.br")
  find_program(F1CE_NODE_EXE NAMES node REQUIRED)
  # Stage shader_seed.bin first, then shader_seed.bin.br so .br mtime >= raw mtime (serve.py .br freshness rule).
  add_custom_command(
    OUTPUT "${F1CE_SITE_DIR}/shader_seed.bin" "${F1CE_SITE_DIR}/shader_seed.bin.br"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${F1CE_SITE_DIR}"
    COMMAND "${F1CE_NODE_EXE}" -e "const fs=require('fs'),z=require('zlib');fs.writeFileSync(process.argv[2],z.brotliDecompressSync(fs.readFileSync(process.argv[1])))"
      "${CMAKE_CURRENT_LIST_DIR}/shader_seed.bin.br" "${F1CE_SITE_DIR}/shader_seed.bin"
    COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_LIST_DIR}/shader_seed.bin.br" "${F1CE_SITE_DIR}/shader_seed.bin.br"
    DEPENDS "${CMAKE_CURRENT_LIST_DIR}/shader_seed.bin.br"
    COMMENT "Staging shader_seed.bin{,.br} -> ${F1CE_SITE_DIR}"
    VERBATIM
  )
  list(APPEND F1CE_SITE_OUTPUTS "${F1CE_SITE_DIR}/shader_seed.bin" "${F1CE_SITE_DIR}/shader_seed.bin.br")
endif()

find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(_manifest_script "${F1CE_REPO_ROOT}/tools/make_manifest_web.py")
if(EXISTS "${F1CE_DISC_DIR}/PARAM.SFO" AND EXISTS "${_manifest_script}")
  set(_manifest_deps "${_manifest_script}" "${F1CE_DISC_DIR}/PARAM.SFO")
  if(EXISTS "${F1CE_DATA_MANIFEST}")
    list(APPEND _manifest_deps "${F1CE_DATA_MANIFEST}")
  endif()
  set(_manifest_extra)
  if(F1CE_UNPACKED_WADS)
    # The decrypted executables (EBOOT.elf, ONLINE.elf) come from tools/dump_elf, a host tool built with the system
    # compiler (this tree cross-compiles with em++).
    set(_dump_elf "${CMAKE_BINARY_DIR}/dump_elf")
    add_custom_command(
      OUTPUT "${_dump_elf}"
      COMMAND c++ -std=c++17 -O2 -I "${F1CE_REPO_ROOT}/src" -o "${_dump_elf}"
        "${F1CE_REPO_ROOT}/tools/dump_elf.cpp" "${F1CE_REPO_ROOT}/src/runtime/self_decrypt.cpp"
      DEPENDS "${F1CE_REPO_ROOT}/tools/dump_elf.cpp" "${F1CE_REPO_ROOT}/src/runtime/self_decrypt.cpp"
      COMMENT "Building the host tool dump_elf"
    )
    add_custom_command(
      OUTPUT "${_staged_sizes}"
      COMMAND "${Python3_EXECUTABLE}" "${F1CE_REPO_ROOT}/tools/stage_unpacked_disc.py"
        "${F1CE_DISC_DIR}" "${_site_disc}" --emit-sizes-json "${_staged_sizes}" --dump-elf "${_dump_elf}"
      DEPENDS "${F1CE_REPO_ROOT}/tools/stage_unpacked_disc.py" "${F1CE_REPO_ROOT}/tools/unpack_wad.py" "${_dump_elf}"
        "${F1CE_DISC_DIR}/PARAM.SFO"
      COMMENT "Staging unpacked WADs -> ${_site_disc}"
      USES_TERMINAL
    )
    list(APPEND _manifest_deps "${_staged_sizes}")
    set(_manifest_extra --sizes-json "${_staged_sizes}")
  endif()
  add_custom_command(
    OUTPUT "${F1CE_SITE_DIR}/data_manifest.json"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${F1CE_SITE_DIR}"
    COMMAND "${Python3_EXECUTABLE}" "${_manifest_script}"
      "${F1CE_SITE_DIR}/data_manifest.json"
      --disc "${_site_disc}"
      --manifest "${F1CE_DATA_MANIFEST}"
      ${_manifest_extra}
    DEPENDS ${_manifest_deps}
    COMMENT "Generating data_manifest.json (${F1CE_DATA_MANIFEST}) -> ${F1CE_SITE_DIR}"
  )
  list(APPEND F1CE_SITE_OUTPUTS "${F1CE_SITE_DIR}/data_manifest.json")

  # Repoint a symlink left by the other F1CE_UNPACKED_WADS mode; a real directory is never touched.
  if(IS_SYMLINK "${F1CE_SITE_DIR}/PS3_GAME")
    file(READ_SYMLINK "${F1CE_SITE_DIR}/PS3_GAME" _site_link)
    if(NOT _site_link STREQUAL _site_disc)
      file(REMOVE "${F1CE_SITE_DIR}/PS3_GAME")
    endif()
    unset(_site_link)
  endif()
  if(NOT EXISTS "${F1CE_SITE_DIR}/PS3_GAME" AND NOT IS_SYMLINK "${F1CE_SITE_DIR}/PS3_GAME")
    file(MAKE_DIRECTORY "${F1CE_SITE_DIR}")
    file(CREATE_LINK "${_site_disc}" "${F1CE_SITE_DIR}/PS3_GAME" SYMBOLIC)
  endif()
else()
  message(STATUS "F1CE site staging: disc not found at '${F1CE_DISC_DIR}' — skipping data_manifest.json generation (set -DF1CE_DISC_DIR=...)")
endif()

add_custom_target(f1ce_site ALL DEPENDS ${F1CE_SITE_OUTPUTS})
