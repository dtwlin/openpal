# Clean-room Bring-Your-Own-Game (BYOG) CMake verification gate for OpenPal.
# Verifies that the builder possesses the 22 core Traditional Chinese DOS PAL
# data/font/driver files plus at least one supported DOS executable (PAL!.EXE,
# PAL.EXE, PALS!.EXE, or PALS.EXE), matching exact byte lengths and SHA-256
# digests (case-insensitively).

set(PAL_EMBED_ACTIVE OFF)
set(PAL_EMBED_DEPENDS_FILES "")

set(_PAL_CORE_MANIFEST
  "ABC.MKF|1022564|ef2920716b87b5bd0ecb184cbbcf8585512184bc0cbe4dfff07f8a4617f2af0b"
  "BALL.MKF|134704|be8e7218ee21baf64eaa90ec9f27967544a1b0136ce490604ac5f6dedb22830b"
  "DATA.MKF|66418|d9e82696a42d93f9623c63714a68a12645c7d650776eaa8510ec27b7c35e819a"
  "F.MKF|186966|6fc9a9978dd06bee8e381c80e68683b6f3033c2aa40f61eb0e1a2194fc570f65"
  "FBP.MKF|1128064|f38d0243a4f635886f27324c2a44016e7ff46db2146c853ab8edda12b8d5652c"
  "FIRE.MKF|834728|eab713c53b4236f4aeefd30239675d62e887f10bb576ce1950a5be5b0d7458dd"
  "GOP.MKF|11530322|dbb17aeb8fcef6e24232b05abb58d5e9acf06a868b73bc0dc6c9a9e955fffb9c"
  "M.MSG|212668|f6480a5095e8cc358ecb3e8329ca80996c6068c34327f2f86ec03375ad40b654"
  "MAP.MKF|1532520|a40f22319d70a97a8871dfc85494c2d28e793c1e10d752734ab8f61704355066"
  "MGO.MKF|1577442|a9f9fc0ceeccb354906a96eaf6003f9c7ece8db6789856144201d926f5ff76b1"
  "MIDI.MKF|762442|70587d762bdcea0a6e07f0f13808993045a6f382c713f0ad81793a7f6991f913"
  "MPU401.DRV|2989|c7262592950acd42db5f7336cb4ecb24c2757f6a557302895143a5018f0f67d5"
  "MUS.MKF|331284|8367c9d34331f67b20b12380e809a38d3313cae199f260d272d07fcf55e11a21"
  "PAT.MKF|8488|78b08ef4c4630b703c714da25ab6482d4524a577c56c9554a369bbf30cc67eab"
  "RGM.MKF|453202|fbeb7cbafd374af8c07088ab18996edcadd6ec52b8bb0a0af644c2cee4e26bac"
  "RNG.MKF|4546074|226a7932b94548071ecfb6274ac069f890ea347aef99c79c72b69655457310a3"
  "SETUP.DAT|20|9d71760180d2d60070b35dcf39c714ae9c056809c43202fc8e4e8a9442b0d673"
  "SSS.MKF|569640|8ebbbcfa5bdae5fe6b73752e3a6e6d3fd28d6fa857ffefcb6c8c0242eaf0252c"
  "VOC.MKF|1997044|c6e14eaaff50979df269b7d6d5f7401cb354be38e3ad737e4ca3ec473c1c5ab3"
  "WOR16.ASC|5374|17ed1353b050ea188ee02a4970e59e36dbe33ba560a4abefc62c081f6b415a8c"
  "WOR16.FON|82306|cda1bfd1b159afedbdef41af00518a38fd903c26d1d02657ea1405cfbde09857"
  "WORD.DAT|5650|856fd6649a3e5bf143af30281eb33b2c67b1f6776290ce9650b065b1f78f49bb"
)

set(_PAL_EXE_VARIANTS
  "PAL!.EXE|102831|44d1c9b15f378b29d72726b9041462a2c1070a8cf19e7c2d14b0f332e25bb932"
  "PAL.EXE|102831|f02797b352afde77e27e979cc8bdb340d0b0a0ded523dad19a642de6a177c24d"
  "PALS!.EXE|102187|f205f224c9ea4cb22f3794abccce71fd0782d133b6ea1edca1a86be2d011343d"
  "PALS.EXE|102187|5ba0b82e6eb88095a5fb443dc6c4d78f97ffc5fa11db906b8e8dd5b50f86aca0"
)

macro(_pal_verify_dir_manifest _DIR_ABS _LABEL _OUT_MATCHED_LIST)
  file(GLOB _DIR_ENTRIES RELATIVE "${_DIR_ABS}" "${_DIR_ABS}/*")
  set(_MISSING "")
  set(${_OUT_MATCHED_LIST} "")

  foreach(_PARTS IN LISTS _PAL_CORE_MANIFEST)
    string(REGEX REPLACE "^([^|]+)\\|([^|]+)\\|([^|]+)$" "\\1" _EXP_NAME "${_PARTS}")
    string(REGEX REPLACE "^([^|]+)\\|([^|]+)\\|([^|]+)$" "\\2" _EXP_SIZE "${_PARTS}")
    string(REGEX REPLACE "^([^|]+)\\|([^|]+)\\|([^|]+)$" "\\3" _EXP_HASH "${_PARTS}")

    set(_MATCHED_PATH "")
    foreach(_ENT IN LISTS _DIR_ENTRIES)
      string(TOUPPER "${_ENT}" _ENT_UP)
      if("${_ENT_UP}" STREQUAL "${_EXP_NAME}")
        set(_MATCHED_PATH "${_DIR_ABS}/${_ENT}")
        break()
      endif()
    endforeach()

    if(NOT _MATCHED_PATH)
      list(APPEND _MISSING "  - Missing: ${_EXP_NAME}")
    elseif(IS_SYMLINK "${_MATCHED_PATH}" OR IS_DIRECTORY "${_MATCHED_PATH}")
      list(APPEND _MISSING "  - Not a regular file (symlink/directory rejected): ${_EXP_NAME}")
    elseif(NOT EXISTS "${_MATCHED_PATH}")
      list(APPEND _MISSING "  - Missing: ${_EXP_NAME}")
    else()
      file(SIZE "${_MATCHED_PATH}" _ACT_SIZE)
      file(SHA256 "${_MATCHED_PATH}" _ACT_HASH)
      if(NOT "${_ACT_SIZE}" STREQUAL "${_EXP_SIZE}")
        list(APPEND _MISSING "  - Size mismatch on ${_EXP_NAME} (got ${_ACT_SIZE} B, expected ${_EXP_SIZE} B)")
      elseif(NOT "${_EXP_NAME}" STREQUAL "SETUP.DAT" AND NOT "${_ACT_HASH}" STREQUAL "${_EXP_HASH}")
        list(APPEND _MISSING "  - SHA-256 mismatch on ${_EXP_NAME} (got ${_ACT_HASH})")
      else()
        list(APPEND ${_OUT_MATCHED_LIST} "${_MATCHED_PATH}")
      endif()
    endif()
  endforeach()

  set(_PAL_FOUND_VALID_EXE OFF)
  foreach(_PARTS IN LISTS _PAL_EXE_VARIANTS)
    string(REGEX REPLACE "^([^|]+)\\|([^|]+)\\|([^|]+)$" "\\1" _EXP_NAME "${_PARTS}")
    string(REGEX REPLACE "^([^|]+)\\|([^|]+)\\|([^|]+)$" "\\2" _EXP_SIZE "${_PARTS}")
    string(REGEX REPLACE "^([^|]+)\\|([^|]+)\\|([^|]+)$" "\\3" _EXP_HASH "${_PARTS}")

    set(_MATCHED_PATH "")
    foreach(_ENT IN LISTS _DIR_ENTRIES)
      string(TOUPPER "${_ENT}" _ENT_UP)
      if("${_ENT_UP}" STREQUAL "${_EXP_NAME}")
        set(_MATCHED_PATH "${_DIR_ABS}/${_ENT}")
        break()
      endif()
    endforeach()

    if(_MATCHED_PATH AND (IS_SYMLINK "${_MATCHED_PATH}" OR IS_DIRECTORY "${_MATCHED_PATH}"))
      list(APPEND _MISSING "  - Invalid executable ${_EXP_NAME} (symlink/directory rejected)")
    elseif(_MATCHED_PATH AND EXISTS "${_MATCHED_PATH}")
      file(SIZE "${_MATCHED_PATH}" _ACT_SIZE)
      file(SHA256 "${_MATCHED_PATH}" _ACT_HASH)
      if("${_ACT_SIZE}" STREQUAL "${_EXP_SIZE}" AND "${_ACT_HASH}" STREQUAL "${_EXP_HASH}")
        set(_PAL_FOUND_VALID_EXE ON)
        list(APPEND ${_OUT_MATCHED_LIST} "${_MATCHED_PATH}")
      else()
        list(APPEND _MISSING "  - Invalid executable ${_EXP_NAME} (size=${_ACT_SIZE}, sha256=${_ACT_HASH})")
      endif()
    endif()
  endforeach()

  if(NOT _PAL_FOUND_VALID_EXE)
    list(APPEND _MISSING "  - Missing verified PAL executable (expected PAL!.EXE, PAL.EXE, PALS!.EXE, or PALS.EXE)")
  endif()

  if(_MISSING)
    string(JOIN "\n" _ERR_LINES ${_MISSING})
    message(FATAL_ERROR
      "\n[BYOG] ${_LABEL} verification failed in ${_DIR_ABS}:\n${_ERR_LINES}\n"
      "Supply a verified copy of the Traditional Chinese DOS release of Chinese Paladin (PAL).\n")
  endif()
endmacro()

if(NOT "${PAL_EMBED_GAME_DIR}" STREQUAL "")
  if(PAL_CI_NO_GAME)
    message(FATAL_ERROR
      "PAL_EMBED_GAME_DIR cannot be combined with PAL_CI_NO_GAME=ON.")
  endif()
  get_filename_component(PAL_EMBED_GAME_DIR_ABS "${PAL_EMBED_GAME_DIR}" ABSOLUTE)
  if(NOT IS_DIRECTORY "${PAL_EMBED_GAME_DIR_ABS}")
    message(FATAL_ERROR
      "[BYOG] PAL_EMBED_GAME_DIR does not exist or is not a directory: ${PAL_EMBED_GAME_DIR_ABS}")
  endif()
  _pal_verify_dir_manifest("${PAL_EMBED_GAME_DIR_ABS}" "Embedded game file" PAL_EMBED_DEPENDS_FILES)
  set(PAL_EMBED_ACTIVE ON)
  message(STATUS
    "[BYOG] STANDALONE EMBEDDED MODE (personal use only; do NOT redistribute compiled pal binary): "
    "verified game files in ${PAL_EMBED_GAME_DIR_ABS}.")
  if(NOT PAL_GAME_DIR)
    return()
  endif()
endif()

if(PAL_CI_NO_GAME)
  message(STATUS "[BYOG] PAL_CI_NO_GAME=ON: Building clean-room engine & synthetic test suite without game files.")
  return()
endif()

if(NOT PAL_GAME_DIR AND DEFINED ENV{PAL_GAME_DIR} AND NOT "$ENV{PAL_GAME_DIR}" STREQUAL "")
  set(PAL_GAME_DIR "$ENV{PAL_GAME_DIR}")
endif()

if(NOT PAL_GAME_DIR)
  message(FATAL_ERROR
    "\n[BYOG] PAL_GAME_DIR is required to build locally.\n"
    "Supply your own legally owned copy of the Traditional Chinese DOS release:\n"
    "  cmake -S . -B build -DPAL_GAME_DIR=/path/to/pal\n"
    "(For headless CI builds using synthetic tests only, pass -DPAL_CI_NO_GAME=ON.)\n")
endif()

get_filename_component(PAL_GAME_DIR_ABS "${PAL_GAME_DIR}" ABSOLUTE)
if(NOT IS_DIRECTORY "${PAL_GAME_DIR_ABS}")
  message(FATAL_ERROR "[BYOG] PAL_GAME_DIR does not exist or is not a directory: ${PAL_GAME_DIR_ABS}")
endif()

_pal_verify_dir_manifest("${PAL_GAME_DIR_ABS}" "Game file" _PAL_EXTERNAL_MATCHED_FILES)

file(WRITE "${CMAKE_BINARY_DIR}/pal_game_dir.txt" "${PAL_GAME_DIR_ABS}\n")
message(STATUS "[BYOG] Verified original PAL DOS files in ${PAL_GAME_DIR_ABS} (external only; zero bytes embedded).")
