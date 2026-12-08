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

  add_custom_command(
    OUTPUT "${F1CE_SITE_DIR}/${target}.js" "${F1CE_SITE_DIR}/${target}.wasm"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${F1CE_SITE_DIR}"
    COMMAND ${CMAKE_COMMAND} -E rm -f "${F1CE_SITE_DIR}/${target}.js" "${F1CE_SITE_DIR}/${target}.wasm" "${F1CE_SITE_DIR}/${target}.wasm.br"
    COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:${target}>" "${F1CE_SITE_DIR}/${target}.js"
    COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_BINARY_DIR}/${target}.wasm" "${F1CE_SITE_DIR}/${target}.wasm"
    DEPENDS ${target}
    COMMENT "Staging ${target}.{js,wasm} -> ${F1CE_SITE_DIR}"
  )
  list(APPEND F1CE_SITE_OUTPUTS "${F1CE_SITE_DIR}/${target}.js" "${F1CE_SITE_DIR}/${target}.wasm")
endforeach()

add_custom_command(
  OUTPUT "${F1CE_SITE_DIR}/index.html"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${F1CE_SITE_DIR}"
  COMMAND "${Python3_EXECUTABLE}" "${F1CE_STAMP_REPO}/tools/build_stamp.py" --html "${F1CE_STAMP_CPP}"
    "${CMAKE_CURRENT_LIST_DIR}/index.html" "${F1CE_SITE_DIR}/index.html"
  DEPENDS "${CMAKE_CURRENT_LIST_DIR}/index.html" "${F1CE_STAMP_CPP}" f1ce_stamp
  COMMENT "Staging index.html (build stamp) -> ${F1CE_SITE_DIR}"
)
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

find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(_manifest_script "${F1CE_REPO_ROOT}/tools/make_manifest_web.py")
if(EXISTS "${F1CE_DISC_DIR}/PARAM.SFO" AND EXISTS "${_manifest_script}")
  set(_manifest_deps "${_manifest_script}" "${F1CE_DISC_DIR}/PARAM.SFO")
  if(EXISTS "${F1CE_DATA_MANIFEST}")
    list(APPEND _manifest_deps "${F1CE_DATA_MANIFEST}")
  endif()
  add_custom_command(
    OUTPUT "${F1CE_SITE_DIR}/data_manifest.json"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${F1CE_SITE_DIR}"
    COMMAND "${Python3_EXECUTABLE}" "${_manifest_script}"
      "${F1CE_SITE_DIR}/data_manifest.json"
      --disc "${F1CE_DISC_DIR}"
      --manifest "${F1CE_DATA_MANIFEST}"
    DEPENDS ${_manifest_deps}
    COMMENT "Generating data_manifest.json (${F1CE_DATA_MANIFEST}) -> ${F1CE_SITE_DIR}"
  )
  list(APPEND F1CE_SITE_OUTPUTS "${F1CE_SITE_DIR}/data_manifest.json")

  if(NOT EXISTS "${F1CE_SITE_DIR}/PS3_GAME" AND NOT IS_SYMLINK "${F1CE_SITE_DIR}/PS3_GAME")
    file(MAKE_DIRECTORY "${F1CE_SITE_DIR}")
    file(CREATE_LINK "${F1CE_DISC_DIR}" "${F1CE_SITE_DIR}/PS3_GAME" SYMBOLIC)
  endif()
else()
  message(STATUS "F1CE site staging: disc not found at '${F1CE_DISC_DIR}' — skipping data_manifest.json generation (set -DF1CE_DISC_DIR=...)")
endif()

add_custom_target(f1ce_site ALL DEPENDS ${F1CE_SITE_OUTPUTS})
