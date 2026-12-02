cmake_minimum_required(VERSION 3.21)

option(PAL_USE_CLANG "Select Clang (clang/clang++) when C/CXX compilers are not explicitly specified" OFF)
if(PAL_USE_CLANG AND NOT CMAKE_TOOLCHAIN_FILE AND NOT CMAKE_C_COMPILER AND NOT CMAKE_CXX_COMPILER)
  set(_pal_found_clang_pair OFF)
  foreach(_pal_sfx IN ITEMS "" -23 -22 -21 -20 -19 -18 -17 -16 -15)
    unset(_pal_cand_cc CACHE)
    unset(_pal_cand_cxx CACHE)
    find_program(_pal_cand_cc NAMES "clang${_pal_sfx}")
    find_program(_pal_cand_cxx NAMES "clang++${_pal_sfx}")
    if(_pal_cand_cc AND _pal_cand_cxx)
      set(CMAKE_C_COMPILER "${_pal_cand_cc}" CACHE FILEPATH "C compiler" FORCE)
      set(CMAKE_CXX_COMPILER "${_pal_cand_cxx}" CACHE FILEPATH "CXX compiler" FORCE)
      set(_pal_found_clang_pair ON)
      break()
    endif()
  endforeach()
  unset(_pal_cand_cc CACHE)
  unset(_pal_cand_cxx CACHE)
  if(NOT _pal_found_clang_pair)
    message(FATAL_ERROR
      "PAL_USE_CLANG=ON, but no matching clang/clang++ compiler pair "
      "(clang or clang-23..clang-15) was found in PATH.")
  endif()
elseif(CMAKE_CXX_COMPILER AND NOT CMAKE_C_COMPILER AND "${CMAKE_CXX_COMPILER}" MATCHES "clang\\+\\+")
  string(REGEX REPLACE "clang\\+\\+([^/\\]*)$" "clang\\1" _pal_derived_cc "${CMAKE_CXX_COMPILER}")
  if(NOT "${_pal_derived_cc}" STREQUAL "${CMAKE_CXX_COMPILER}")
    unset(_pal_cand_cc CACHE)
    find_program(_pal_cand_cc NAMES "${_pal_derived_cc}")
    if(_pal_cand_cc)
      set(CMAKE_C_COMPILER "${_pal_cand_cc}" CACHE FILEPATH "C compiler" FORCE)
    endif()
    unset(_pal_cand_cc CACHE)
  endif()
endif()

project(openpal VERSION 1.0.0 LANGUAGES C CXX)
if(WIN32)
  enable_language(RC)
endif()

if(PAL_USE_CLANG AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(FATAL_ERROR
    "PAL_USE_CLANG=ON, but the configured C++ compiler is ${CMAKE_CXX_COMPILER_ID} "
    "('${CMAKE_CXX_COMPILER}'). Clear the build directory (or pass --fresh) when switching compilers.")
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(PAL_CI_NO_GAME "Allow building engine & synthetic tests without local game files" OFF)
option(PAL_ENABLE_AVX2 "Enable AVX2 instructions on x86_64" OFF)
option(PAL_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(PAL_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(PAL_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(PAL_ENABLE_COVERAGE "Enable Clang source-based code coverage (-fprofile-instr-generate -fcoverage-mapping)" OFF)
option(PAL_STATIC "Link SDL2, libx86emu, libpng, zlib and the C++ runtime statically (portable binary)" OFF)
set(PAL_STATIC_PREFIX "${CMAKE_CURRENT_SOURCE_DIR}/third_party/static" CACHE PATH
  "Install prefix populated by scripts/build_static_deps.sh for PAL_STATIC builds")
set(PAL_GAME_DIR "" CACHE PATH "Path to user-supplied original PAL DOS game directory")
set(PAL_EMBED_GAME_DIR "" CACHE PATH
  "Optional path to verified PAL DOS directory to embed into standalone runtime binary (personal use only)")

if(PAL_ENABLE_SANITIZERS AND PAL_ENABLE_TSAN)
  message(FATAL_ERROR "PAL_ENABLE_SANITIZERS and PAL_ENABLE_TSAN are mutually exclusive.")
endif()
if(PAL_STATIC AND (PAL_ENABLE_SANITIZERS OR PAL_ENABLE_TSAN))
  message(FATAL_ERROR "PAL_STATIC cannot be combined with sanitizer builds (the sanitizer runtimes require a dynamic C++ runtime).")
endif()
if(PAL_ENABLE_COVERAGE)
  if(PAL_ENABLE_SANITIZERS OR PAL_ENABLE_TSAN OR PAL_STATIC)
    message(FATAL_ERROR
      "PAL_ENABLE_COVERAGE cannot be combined with PAL_ENABLE_SANITIZERS, "
      "PAL_ENABLE_TSAN, or PAL_STATIC.")
  endif()
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR
      "PAL_ENABLE_COVERAGE requires Clang (-DPAL_USE_CLANG=ON), but the "
      "configured compiler is ${CMAKE_CXX_COMPILER_ID}.")
  endif()
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/clang_lto.cmake")
if(PAL_ENABLE_COVERAGE AND NOT _pal_pgo_mode_upper STREQUAL "OFF")
  message(FATAL_ERROR "PAL_ENABLE_COVERAGE cannot be combined with PAL_PGO_MODE=${PAL_PGO_MODE}.")
endif()
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/verify_game_dir.cmake")

find_package(Threads REQUIRED)

set(PAL_BUILD_RPATHS "")
set(PAL_EXTRA_LINK_FLAGS "")
if(WIN32 AND (MINGW OR CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU"))
  list(APPEND PAL_EXTRA_LINK_FLAGS
    -Wl,--high-entropy-va
    -Wl,--dynamicbase
    -Wl,--nxcompat
    -Wl,--no-insert-timestamp
    -Wl,--stack,16777216
  )
endif()

if(PAL_STATIC)
  include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/static_deps.cmake")
  list(APPEND PAL_EXTRA_LINK_FLAGS ${PAL_STATIC_LINK_FLAGS})
else()
  find_package(PNG REQUIRED)
  find_package(ZLIB REQUIRED)
  set(PAL_PNG_LIBRARIES PNG::PNG)
  set(PAL_ZLIB_LIBRARIES ZLIB::ZLIB)

  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(SYS_SDL2 QUIET sdl2)
  endif()

  if(SYS_SDL2_FOUND)
    set(PAL_SDL2_INCLUDE_DIRS ${SYS_SDL2_INCLUDE_DIRS})
    set(PAL_SDL2_LIBRARIES ${SYS_SDL2_LIBRARIES})
    foreach(_dir IN LISTS SYS_SDL2_LIBRARY_DIRS)
      list(APPEND PAL_EXTRA_LINK_FLAGS "-L${_dir}")
    endforeach()
  else()
    set(_TP_SDL_INC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sdl2_dev/usr/include")
    set(_TP_SDL_INC_ARCH "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sdl2_dev/usr/include/${CMAKE_LIBRARY_ARCHITECTURE}")
    set(_TP_SDL_LIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sdl2_dev/lib")
    set(_TP_SDL_LIB "${_TP_SDL_LIB_DIR}/libSDL2.so")
    if(EXISTS "${_TP_SDL_INC}/SDL2/SDL.h" AND EXISTS "${_TP_SDL_LIB}")
      set(PAL_SDL2_INCLUDE_DIRS "${_TP_SDL_INC}" "${_TP_SDL_INC_ARCH}")
      set(PAL_SDL2_LIBRARIES SDL2)
      list(APPEND PAL_EXTRA_LINK_FLAGS "-L${_TP_SDL_LIB_DIR}")
      file(RELATIVE_PATH _REL_SDL_DIR "${CMAKE_BINARY_DIR}" "${_TP_SDL_LIB_DIR}")
      list(APPEND PAL_BUILD_RPATHS "$ORIGIN/${_REL_SDL_DIR}")
    else()
      message(FATAL_ERROR "SDL2 headers/libs not found. Install libsdl2-dev or run ./scripts/bootstrap_deps.sh")
    endif()
  endif()

  find_path(SYS_X86EMU_INCLUDE_DIR x86emu.h)
  find_library(SYS_X86EMU_LIBRARY x86emu)

  if(SYS_X86EMU_INCLUDE_DIR AND SYS_X86EMU_LIBRARY)
    set(PAL_X86EMU_INCLUDE_DIRS "${SYS_X86EMU_INCLUDE_DIR}")
    set(PAL_X86EMU_LIBRARIES "${SYS_X86EMU_LIBRARY}")
  else()
    set(_TP_X86_INC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/x86emu/usr/include")
    set(_TP_X86_LIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/x86emu/lib")
    file(GLOB _TP_X86_SO "${_TP_X86_LIB_DIR}/libx86emu.so*")
    if(EXISTS "${_TP_X86_INC}/x86emu.h" AND _TP_X86_SO)
      set(PAL_X86EMU_INCLUDE_DIRS "${_TP_X86_INC}")
      if(EXISTS "${_TP_X86_LIB_DIR}/libx86emu.so")
        set(PAL_X86EMU_LIBRARIES x86emu)
        list(APPEND PAL_EXTRA_LINK_FLAGS "-L${_TP_X86_LIB_DIR}")
      else()
        list(GET _TP_X86_SO 0 _TP_X86_FIRST_SO)
        set(PAL_X86EMU_LIBRARIES "${_TP_X86_FIRST_SO}")
      endif()
      file(RELATIVE_PATH _REL_X86_DIR "${CMAKE_BINARY_DIR}" "${_TP_X86_LIB_DIR}")
      list(APPEND PAL_BUILD_RPATHS "$ORIGIN/${_REL_X86_DIR}")
    else()
      message(FATAL_ERROR "libx86emu not found. Install libx86emu-dev or run ./scripts/bootstrap_deps.sh")
    endif()
  endif()
endif()

set(PAL_PREFIX_MAP_FLAGS "")
if(NOT PAL_ENABLE_COVERAGE)
  file(REAL_PATH "${CMAKE_CURRENT_SOURCE_DIR}" _PAL_REAL_SOURCE_DIR)
  file(REAL_PATH "${CMAKE_BINARY_DIR}" _PAL_REAL_BINARY_DIR)
  set(PAL_PREFIX_MAP_FLAGS
    "-ffile-prefix-map=${CMAKE_CURRENT_SOURCE_DIR}=."
    "-ffile-prefix-map=${_PAL_REAL_SOURCE_DIR}=."
    "-ffile-prefix-map=${CMAKE_BINARY_DIR}=."
    "-ffile-prefix-map=${_PAL_REAL_BINARY_DIR}=."
  )
  if(PAL_STATIC AND PAL_STATIC_PREFIX)
    list(APPEND PAL_PREFIX_MAP_FLAGS "-ffile-prefix-map=${PAL_STATIC_PREFIX}=.")
    if(EXISTS "${PAL_STATIC_PREFIX}")
      file(REAL_PATH "${PAL_STATIC_PREFIX}" _PAL_REAL_STATIC_PREFIX)
      list(APPEND PAL_PREFIX_MAP_FLAGS "-ffile-prefix-map=${_PAL_REAL_STATIC_PREFIX}=.")
    endif()
  endif()
  if(CMAKE_SYSROOT)
    list(APPEND PAL_PREFIX_MAP_FLAGS "-ffile-prefix-map=${CMAKE_SYSROOT}=.")
    if(EXISTS "${CMAKE_SYSROOT}")
      file(REAL_PATH "${CMAKE_SYSROOT}" _PAL_REAL_SYSROOT)
      list(APPEND PAL_PREFIX_MAP_FLAGS "-ffile-prefix-map=${_PAL_REAL_SYSROOT}=.")
    endif()
  endif()
  list(REMOVE_DUPLICATES PAL_PREFIX_MAP_FLAGS)
endif()

set(PAL_WARNING_FLAGS
  -Wall
  -Wextra
  -Wpedantic
  ${PAL_PREFIX_MAP_FLAGS}
)
if(PAL_WARNINGS_AS_ERRORS)
  list(APPEND PAL_WARNING_FLAGS -Werror)
endif()

set(PAL_ARCH_FLAGS "")
if(PAL_ENABLE_AVX2)
  message(STATUS "PAL_ENABLE_AVX2=ON: AVX2 kernels use runtime function multiversioning in simd_blend.cpp (global -mavx2 omitted for baseline x86_64/ARM64 portability)")
endif()

set(PAL_SANITIZER_COMPILE_FLAGS "")
set(PAL_SANITIZER_LINK_FLAGS "")
if(PAL_ENABLE_SANITIZERS)
  set(PAL_SANITIZER_COMPILE_FLAGS -fsanitize=address,undefined -fno-omit-frame-pointer)
  set(PAL_SANITIZER_LINK_FLAGS -fsanitize=address,undefined)
elseif(PAL_ENABLE_TSAN)
  set(PAL_SANITIZER_COMPILE_FLAGS -fsanitize=thread -fno-omit-frame-pointer)
  set(PAL_SANITIZER_LINK_FLAGS -fsanitize=thread)
endif()

set(PAL_COVERAGE_COMPILE_FLAGS "")
set(PAL_COVERAGE_LINK_FLAGS "")
if(PAL_ENABLE_COVERAGE)
  set(PAL_COVERAGE_COMPILE_FLAGS -fprofile-instr-generate -fcoverage-mapping)
  set(PAL_COVERAGE_LINK_FLAGS -fprofile-instr-generate)
endif()

function(pal_apply_first_party_compile_flags target_name)
  target_compile_options(${target_name} PRIVATE
    ${PAL_WARNING_FLAGS}
    ${PAL_ARCH_FLAGS}
    ${PAL_LTO_COMPILE_FLAGS}
    ${PAL_PGO_COMPILE_FLAGS}
    ${PAL_SANITIZER_COMPILE_FLAGS}
    ${PAL_COVERAGE_COMPILE_FLAGS}
  )
endfunction()

function(pal_apply_tsan_env test_name)
  if(PAL_ENABLE_TSAN)
    if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.22")
      set_tests_properties(${test_name} PROPERTIES ENVIRONMENT_MODIFICATION
        "TSAN_OPTIONS=path_list_prepend:halt_on_error=1;TSAN_OPTIONS=path_list_append:suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/tsan.supp")
    else()
      set_tests_properties(${test_name} PROPERTIES ENVIRONMENT
        "TSAN_OPTIONS=halt_on_error=1:suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/tsan.supp")
    endif()
  endif()
endfunction()

# Standalone GPL-2.0-or-later DBOPL synthesizer target
add_library(pal_opl STATIC
  src/opl/dbopl.cpp
)
target_include_directories(pal_opl PUBLIC src/opl)
target_compile_options(pal_opl PRIVATE
  -w
  ${PAL_PREFIX_MAP_FLAGS}
  ${PAL_LTO_COMPILE_FLAGS}
  ${PAL_PGO_COMPILE_FLAGS}
  ${PAL_SANITIZER_COMPILE_FLAGS}
  ${PAL_COVERAGE_COMPILE_FLAGS}
)
target_link_options(pal_opl PUBLIC
  ${PAL_PGO_LINK_FLAGS}
  ${PAL_SANITIZER_LINK_FLAGS}
  ${PAL_COVERAGE_LINK_FLAGS}
)

# Standalone MIT TinySoundFont (.sf2) synthesizer target
add_library(pal_tsf STATIC
  src/midi/tsf_impl.cpp
)
target_include_directories(pal_tsf SYSTEM PUBLIC src/midi)
target_compile_options(pal_tsf PRIVATE
  -w
  ${PAL_PREFIX_MAP_FLAGS}
  ${PAL_LTO_COMPILE_FLAGS}
  ${PAL_PGO_COMPILE_FLAGS}
  ${PAL_SANITIZER_COMPILE_FLAGS}
  ${PAL_COVERAGE_COMPILE_FLAGS}
)
target_link_options(pal_tsf PUBLIC
  ${PAL_PGO_LINK_FLAGS}
  ${PAL_SANITIZER_LINK_FLAGS}
  ${PAL_COVERAGE_LINK_FLAGS}
)

# Clean-room C++20 runtime library
set(PAL_CORE_SOURCES
  src/game_manifest.cpp
  src/runtime_cli.cpp
  src/video.cpp
  src/palette_smoother.cpp
  src/glyph_layer.cpp
  src/upscaler.cpp
  src/mpu401.cpp
  src/midi_synth.cpp
  src/audio.cpp
  src/cheats.cpp
  src/fast_travel.cpp
  src/fast_travel_overlay.cpp
  src/endings.cpp
  src/dos/embedded_vfs.cpp
  src/dos/vfs.cpp
  src/dos/ems.cpp
  src/dos/xms.cpp
  src/dos/keyboard.cpp
  src/dos/mouse.cpp
  src/dos/dos_kernel.cpp
  src/dos/dos_mcb.cpp
  src/dos/dos_exec.cpp
  src/dos/dos_file_io.cpp
  src/dos/dos_console.cpp
  src/machine.cpp
  src/machine_pal_hooks.cpp
  src/render_policy.cpp
  src/frame_mailbox.cpp
  src/frame_profiler.cpp
  src/gpu/gl_loader.cpp
  src/gpu/gl_shaders.cpp
  src/gpu/gl_renderer.cpp
  src/gpu/gpu_frame_mailbox.cpp
  src/emu_session.cpp
  src/sdl_host.cpp
  src/sdl_host_input.cpp
  src/sdl_host_video.cpp
  src/sdl_host_audio.cpp
  src/sdl_host_headless.cpp
  src/util/png_io.cpp
  src/util/simd_blend.cpp
  src/util/thread_pool.cpp
  src/util/win32_platform.cpp
)

add_library(pal_core STATIC ${PAL_CORE_SOURCES})
target_compile_definitions(pal_core PUBLIC
  $<$<BOOL:${WIN32}>:SDL_MAIN_HANDLED WIN32_LEAN_AND_MEAN NOMINMAX>
)
target_include_directories(pal_core PUBLIC
  src
)
target_include_directories(pal_core SYSTEM PUBLIC
  ${PAL_SDL2_INCLUDE_DIRS}
  ${PAL_X86EMU_INCLUDE_DIRS}
)
target_link_options(pal_core PUBLIC
  ${PAL_EXTRA_LINK_FLAGS}
  ${PAL_LTO_LINK_FLAGS}
  ${PAL_PGO_LINK_FLAGS}
  ${PAL_SANITIZER_LINK_FLAGS}
  ${PAL_COVERAGE_LINK_FLAGS}
)
target_link_libraries(pal_core PUBLIC
  pal_opl
  pal_tsf
  ${PAL_SDL2_LIBRARIES}
  ${PAL_X86EMU_LIBRARIES}
  ${PAL_PNG_LIBRARIES}
  ${PAL_ZLIB_LIBRARIES}
  $<$<BOOL:${WIN32}>:winmm>
  Threads::Threads
)
pal_apply_first_party_compile_flags(pal_core)

if(PAL_EMBED_ACTIVE)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  set(_PAL_EMBED_CPP "${CMAKE_BINARY_DIR}/generated/embedded_game_data.cpp")
  add_custom_command(
    OUTPUT "${_PAL_EMBED_CPP}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/generated"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/generate_embedded_vfs.py"
            --game-dir "${PAL_EMBED_GAME_DIR_ABS}"
            --output "${_PAL_EMBED_CPP}"
    DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/cmake/generate_embedded_vfs.py"
      ${PAL_EMBED_DEPENDS_FILES}
    COMMENT "Packing verified PAL DOS files into compressed in-memory VFS (personal use only)"
    VERBATIM
  )
  set(_PAL_RUNTIME_EMBED_SRC "${_PAL_EMBED_CPP}")
else()
  set(_PAL_RUNTIME_EMBED_SRC "src/dos/embedded_vfs_stub.cpp")
endif()

add_executable(pal-linux src/main.cpp "${_PAL_RUNTIME_EMBED_SRC}")
target_link_libraries(pal-linux PRIVATE pal_core)
pal_apply_first_party_compile_flags(pal-linux)
target_link_options(pal-linux PRIVATE
  ${PAL_PGO_LINK_FLAGS}
  ${PAL_BOLT_LINK_FLAGS}
  ${PAL_SANITIZER_LINK_FLAGS}
  ${PAL_COVERAGE_LINK_FLAGS}
)
set_target_properties(pal-linux PROPERTIES
  BUILD_WITH_INSTALL_RPATH FALSE
  INSTALL_RPATH ""
  BUILD_RPATH "${PAL_BUILD_RPATHS}"
)
if(WIN32)
  set_source_files_properties(src/win32/pal.rc PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/win32/pal.manifest"
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/src/win32"
  )
  target_sources(pal-linux PRIVATE src/win32/pal.rc)
  set_target_properties(pal-linux PROPERTIES
    WIN32_EXECUTABLE TRUE
    OUTPUT_NAME "pal"
  )
endif()

# Synthetic conformance, emulation, GPU parity, cheat, concurrency & hygiene tests
enable_testing()
add_executable(pal_tests
  tests/pal_tests.cpp
  tests/pal_coverage_tests.cpp
  src/dos/embedded_vfs_stub.cpp
)
target_include_directories(pal_tests PRIVATE tests)
target_link_libraries(pal_tests PRIVATE pal_core)
pal_apply_first_party_compile_flags(pal_tests)
target_link_options(pal_tests PRIVATE
  ${PAL_PGO_LINK_FLAGS}
  ${PAL_SANITIZER_LINK_FLAGS}
  ${PAL_COVERAGE_LINK_FLAGS}
)
set_target_properties(pal_tests PROPERTIES
  BUILD_WITH_INSTALL_RPATH FALSE
  INSTALL_RPATH ""
  BUILD_RPATH "${PAL_BUILD_RPATHS}"
)

add_test(NAME clean_repo_hygiene
  COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_clean_repo.sh")
if(NOT CMAKE_CROSSCOMPILING)
  add_test(NAME cmake_lto_options_contract
    COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cmake_lto_options.sh")
  set_tests_properties(cmake_lto_options_contract PROPERTIES ENVIRONMENT
    "PAL_TEST_STATIC=${PAL_STATIC};PAL_TEST_STATIC_PREFIX=${PAL_STATIC_PREFIX}")
  add_test(NAME pal_cli_entrypoints
    COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cli_entrypoints.sh"
      $<TARGET_FILE:pal-linux>)
  pal_apply_tsan_env(pal_cli_entrypoints)
endif()
if(NOT CMAKE_CROSSCOMPILING OR CMAKE_CROSSCOMPILING_EMULATOR)
  add_test(NAME pal_unit_conformance COMMAND pal_tests)
  pal_apply_tsan_env(pal_unit_conformance)
endif()

if(PAL_LTO_ACTIVE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT WIN32)
  set(_pal_lto_verify_cmd
    "${CMAKE_CURRENT_SOURCE_DIR}/scripts/verify_clang_lto.sh"
    --build-dir "${CMAKE_BINARY_DIR}")
  if(PAL_STATIC)
    list(APPEND _pal_lto_verify_cmd --static-prefix "${PAL_STATIC_PREFIX}")
    if(PAL_PGO_X86EMU_LIB)
      list(APPEND _pal_lto_verify_cmd --x86emu-lib "${PAL_PGO_X86EMU_LIB}")
    endif()
  endif()
  if(_pal_pgo_mode_upper STREQUAL "USE")
    list(APPEND _pal_lto_verify_cmd --verify-pgo "${PAL_PGO_PROFILE_FILE}")
  endif()
  list(APPEND _pal_lto_verify_cmd
    $<TARGET_FILE:pal-linux>
    $<TARGET_FILE:pal_tests>)
  add_test(NAME clang_lto_bitcode_and_elf_verify COMMAND ${_pal_lto_verify_cmd})
endif()

if(PAL_STATIC)
  add_executable(pal_static_verify_probe tests/static_verify_probe.cpp)
  target_compile_options(pal_static_verify_probe PRIVATE ${PAL_PREFIX_MAP_FLAGS} ${PAL_LTO_COMPILE_FLAGS})
  target_link_options(pal_static_verify_probe PRIVATE ${PAL_LTO_LINK_FLAGS})
  if(WIN32)
    target_link_options(pal_static_verify_probe PRIVATE
      -Wl,--high-entropy-va
      -Wl,--dynamicbase
      -Wl,--nxcompat
      -Wl,--no-insert-timestamp
      -Wl,--stack,16777216
    )
    set(PAL_WIN64_VERIFIER "${CMAKE_CURRENT_SOURCE_DIR}/scripts/verify_win64_binary.sh")
    set(_pal_win64_verify_cmd
      "${PAL_WIN64_VERIFIER}"
      --expect-gui $<TARGET_FILE:pal-linux>
      --expect-manifest $<TARGET_FILE:pal-linux>
    )
    if(PAL_LTO_ACTIVE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
      list(APPEND _pal_win64_verify_cmd
        --verify-lto
        --build-dir "${CMAKE_BINARY_DIR}"
        --static-prefix "${PAL_STATIC_PREFIX}"
      )
    endif()
    list(APPEND _pal_win64_verify_cmd
      $<TARGET_FILE:pal-linux>
      $<TARGET_FILE:pal_tests>
    )
    add_test(NAME win64_static_pe_portability COMMAND ${_pal_win64_verify_cmd})
    add_test(NAME win64_verifier_rejects_dynamic_cxx_runtime
      COMMAND "${PAL_WIN64_VERIFIER}" $<TARGET_FILE:pal_static_verify_probe>)
    set_tests_properties(win64_verifier_rejects_dynamic_cxx_runtime PROPERTIES WILL_FAIL TRUE)
  else()
    set(PAL_STATIC_VERIFIER "${CMAKE_CURRENT_SOURCE_DIR}/scripts/verify_static_binary.sh")
    add_test(NAME static_portable_dependencies
      COMMAND "${PAL_STATIC_VERIFIER}"
        $<TARGET_FILE:pal-linux> $<TARGET_FILE:pal_tests>)
    add_test(NAME static_verifier_rejects_dynamic_cxx_runtime
      COMMAND "${PAL_STATIC_VERIFIER}" $<TARGET_FILE:pal_static_verify_probe>)
    set_tests_properties(static_verifier_rejects_dynamic_cxx_runtime PROPERTIES WILL_FAIL TRUE)
    add_test(NAME static_runs_with_empty_environment
      COMMAND env -i $<TARGET_FILE:pal-linux> --help)
    set_tests_properties(static_runs_with_empty_environment PROPERTIES
      PASS_REGULAR_EXPRESSION "--headless-script")
  endif()
endif()
