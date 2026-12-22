cmake_minimum_required(VERSION 3.22)
project(playback_android LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(ANDROID AND NOT CMAKE_ANDROID_ARCH_ABI AND ANDROID_ABI)
    set(CMAKE_ANDROID_ARCH_ABI "${ANDROID_ABI}")
endif()

set(expected_android_abi "arm64-v8a")
if(NOT ANDROID OR NOT CMAKE_SYSTEM_NAME STREQUAL "Android"
   OR NOT DEFINED CMAKE_ANDROID_ARCH_ABI OR NOT CMAKE_ANDROID_ARCH_ABI STREQUAL expected_android_abi)
    message(FATAL_ERROR
        "Playback requires the Android NDK toolchain with ABI '${expected_android_abi}', "
        "got system '${CMAKE_SYSTEM_NAME}' and ABI '${CMAKE_ANDROID_ARCH_ABI}'")
endif()

set(PLAYBACK_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")

option(PLAYBACK_ANDROID_ENABLE_FREETYPE "Enable FreeType for Dear ImGui CJK font rendering" ON)
option(PLAYBACK_STRIP_LEVIPACK "Strip debug symbols from libplayback_android.so when packaging .levipack" ON)
option(PLAYBACK_BUILD_TESTS "Build Android ARM64 unit and integration test binaries" ON)

set(PLAYBACK_ANDROID_FFMPEG_DIR "$ENV{PLAYBACK_ANDROID_FFMPEG_DIR}" CACHE PATH
    "Path to prebuilt Android ARM64 static FFmpeg install prefix")
if(NOT PLAYBACK_ANDROID_FFMPEG_DIR)
    set(PLAYBACK_ANDROID_FFMPEG_DIR "${CMAKE_BINARY_DIR}/ffmpeg-arm64" CACHE PATH
        "Path to prebuilt Android ARM64 static FFmpeg install prefix" FORCE)
endif()

if(NOT EXISTS "${PLAYBACK_ANDROID_FFMPEG_DIR}/include")
    message(FATAL_ERROR
        "PLAYBACK_ANDROID_FFMPEG_DIR include directory not found: '${PLAYBACK_ANDROID_FFMPEG_DIR}/include'. "
        "Build prebuilt Android ARM64 FFmpeg via scripts/build_ffmpeg_android or pass -DPLAYBACK_ANDROID_FFMPEG_DIR=<prefix>.")
endif()

set(_pb_ffmpeg_archives
    "${PLAYBACK_ANDROID_FFMPEG_DIR}/lib/libavformat.a"
    "${PLAYBACK_ANDROID_FFMPEG_DIR}/lib/libavcodec.a"
    "${PLAYBACK_ANDROID_FFMPEG_DIR}/lib/libswscale.a"
    "${PLAYBACK_ANDROID_FFMPEG_DIR}/lib/libswresample.a"
    "${PLAYBACK_ANDROID_FFMPEG_DIR}/lib/libavutil.a"
    "${PLAYBACK_ANDROID_FFMPEG_DIR}/lib/libx264.a"
    "${PLAYBACK_ANDROID_FFMPEG_DIR}/lib/libvpx.a"
)
foreach(_pb_ffmpeg_lib IN LISTS _pb_ffmpeg_archives)
    if(NOT EXISTS "${_pb_ffmpeg_lib}")
        message(FATAL_ERROR
            "Missing prebuilt Android ARM64 FFmpeg archive: '${_pb_ffmpeg_lib}'. "
            "Build prebuilt Android ARM64 FFmpeg via scripts/build_ffmpeg_android or pass -DPLAYBACK_ANDROID_FFMPEG_DIR=<prefix>.")
    endif()
endforeach()

add_library(playback_ffmpeg INTERFACE)
target_include_directories(playback_ffmpeg SYSTEM INTERFACE "${PLAYBACK_ANDROID_FFMPEG_DIR}/include")
target_link_libraries(playback_ffmpeg INTERFACE
    ${_pb_ffmpeg_archives}
    z
    m
    android
    mediandk
)

set(PLAYBACK_OFFLINE_DEPS_DIR "$ENV{PLAYBACK_OFFLINE_DEPS_DIR}" CACHE PATH
    "Optional directory containing cached Android FetchContent source dependencies")
set(PLAYBACK_IMGUI_DIR "$ENV{PLAYBACK_IMGUI_DIR}" CACHE PATH
    "Optional path to Dear ImGui source directory (auto-fetched via FetchContent if unset)")
set(PLAYBACK_GLM_INCLUDE_DIR "$ENV{PLAYBACK_GLM_INCLUDE_DIR}" CACHE PATH
    "Optional path to GLM include directory (auto-fetched via FetchContent if unset)")
set(PLAYBACK_STB_INCLUDE_DIR "$ENV{PLAYBACK_STB_INCLUDE_DIR}" CACHE PATH
    "Optional path to stb include directory (auto-fetched via FetchContent if unset)")
set(PLAYBACK_FREETYPE_DIR "$ENV{PLAYBACK_FREETYPE_DIR}" CACHE PATH
    "Optional path to FreeType source directory (auto-fetched via FetchContent when PLAYBACK_ANDROID_ENABLE_FREETYPE=ON)")

foreach(_pb_env_var IN ITEMS
    PLAYBACK_OFFLINE_DEPS_DIR
    PLAYBACK_IMGUI_DIR
    PLAYBACK_GLM_INCLUDE_DIR
    PLAYBACK_STB_INCLUDE_DIR
    PLAYBACK_FREETYPE_DIR
)
    if(NOT ${_pb_env_var} AND DEFINED ENV{${_pb_env_var}} AND NOT "$ENV{${_pb_env_var}}" STREQUAL "")
        set(${_pb_env_var} "$ENV{${_pb_env_var}}" CACHE PATH "" FORCE)
    endif()
endforeach()

foreach(_pb_dep_var IN ITEMS
    PLAYBACK_IMGUI_DIR
    PLAYBACK_GLM_INCLUDE_DIR
    PLAYBACK_STB_INCLUDE_DIR
    PLAYBACK_FREETYPE_DIR
)
    if(${_pb_dep_var} AND NOT EXISTS "${${_pb_dep_var}}")
        message(FATAL_ERROR
            "${_pb_dep_var} does not exist: '${${_pb_dep_var}}'. Pass a valid path or unset ${_pb_dep_var} to use FetchContent.")
    endif()
endforeach()

if(PLAYBACK_OFFLINE_DEPS_DIR)
    if(EXISTS "${PLAYBACK_OFFLINE_DEPS_DIR}/nlohmann_json-src")
        set(FETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON "${PLAYBACK_OFFLINE_DEPS_DIR}/nlohmann_json-src" CACHE PATH "" FORCE)
    endif()
    if(EXISTS "${PLAYBACK_OFFLINE_DEPS_DIR}/boost_pfr-src")
        set(FETCHCONTENT_SOURCE_DIR_BOOST_PFR "${PLAYBACK_OFFLINE_DEPS_DIR}/boost_pfr-src" CACHE PATH "" FORCE)
    endif()
    if(EXISTS "${PLAYBACK_OFFLINE_DEPS_DIR}/magic_enum-src")
        set(FETCHCONTENT_SOURCE_DIR_MAGIC_ENUM "${PLAYBACK_OFFLINE_DEPS_DIR}/magic_enum-src" CACHE PATH "" FORCE)
    endif()
    if(EXISTS "${PLAYBACK_OFFLINE_DEPS_DIR}/fmt-src")
        set(FETCHCONTENT_SOURCE_DIR_FMT "${PLAYBACK_OFFLINE_DEPS_DIR}/fmt-src" CACHE PATH "" FORCE)
    endif()
    if(EXISTS "${PLAYBACK_OFFLINE_DEPS_DIR}/lunasvg-src")
        set(FETCHCONTENT_SOURCE_DIR_LUNASVG "${PLAYBACK_OFFLINE_DEPS_DIR}/lunasvg-src" CACHE PATH "" FORCE)
    endif()
    if(EXISTS "${PLAYBACK_OFFLINE_DEPS_DIR}/preloader-android")
        set(FETCHCONTENT_SOURCE_DIR_PRELOADER_ANDROID "${PLAYBACK_OFFLINE_DEPS_DIR}/preloader-android" CACHE PATH "" FORCE)
    endif()
    if(EXISTS "${PLAYBACK_OFFLINE_DEPS_DIR}/snappy")
        set(FETCHCONTENT_SOURCE_DIR_SNAPPY "${PLAYBACK_OFFLINE_DEPS_DIR}/snappy" CACHE PATH "" FORCE)
    endif()
    if(EXISTS "${PLAYBACK_OFFLINE_DEPS_DIR}/libzip-src")
        set(FETCHCONTENT_SOURCE_DIR_LIBZIP "${PLAYBACK_OFFLINE_DEPS_DIR}/libzip-src" CACHE PATH "" FORCE)
    endif()
    if(EXISTS "${PLAYBACK_OFFLINE_DEPS_DIR}/stduuid-src")
        set(FETCHCONTENT_SOURCE_DIR_STDUUID "${PLAYBACK_OFFLINE_DEPS_DIR}/stduuid-src" CACHE PATH "" FORCE)
    endif()
    if(EXISTS "${PLAYBACK_OFFLINE_DEPS_DIR}/xxhash-src")
        set(FETCHCONTENT_SOURCE_DIR_XXHASH "${PLAYBACK_OFFLINE_DEPS_DIR}/xxhash-src" CACHE PATH "" FORCE)
    endif()
    if(EXISTS "${PLAYBACK_OFFLINE_DEPS_DIR}/imgui-src")
        set(FETCHCONTENT_SOURCE_DIR_IMGUI "${PLAYBACK_OFFLINE_DEPS_DIR}/imgui-src" CACHE PATH "" FORCE)
    endif()
    if(EXISTS "${PLAYBACK_OFFLINE_DEPS_DIR}/glm-src")
        set(FETCHCONTENT_SOURCE_DIR_GLM "${PLAYBACK_OFFLINE_DEPS_DIR}/glm-src" CACHE PATH "" FORCE)
    endif()
    if(EXISTS "${PLAYBACK_OFFLINE_DEPS_DIR}/stb-src")
        set(FETCHCONTENT_SOURCE_DIR_STB "${PLAYBACK_OFFLINE_DEPS_DIR}/stb-src" CACHE PATH "" FORCE)
    endif()
    if(EXISTS "${PLAYBACK_OFFLINE_DEPS_DIR}/freetype-src")
        set(FETCHCONTENT_SOURCE_DIR_FREETYPE "${PLAYBACK_OFFLINE_DEPS_DIR}/freetype-src" CACHE PATH "" FORCE)
    endif()
endif()

if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()
include(FetchContent)

FetchContent_Declare(
    nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
)
FetchContent_Declare(
    boost_pfr
    URL https://github.com/boostorg/pfr/archive/refs/tags/boost-1.88.0.tar.gz
)
FetchContent_Declare(
    magic_enum
    URL https://github.com/Neargye/magic_enum/archive/refs/tags/v0.9.7.tar.gz
)
FetchContent_Declare(
    fmt
    URL https://github.com/fmtlib/fmt/archive/refs/tags/11.2.0.tar.gz
)
FetchContent_Declare(
    lunasvg
    URL https://github.com/sammycage/lunasvg/archive/refs/tags/v3.5.0.tar.gz
    EXCLUDE_FROM_ALL
)
FetchContent_Declare(
    preloader_android
    GIT_REPOSITORY https://github.com/LiteLDev/preloader-android.git
    GIT_TAG 0.2.2
    GIT_SHALLOW TRUE
)
FetchContent_Declare(
    snappy
    URL https://github.com/google/snappy/archive/refs/tags/1.2.2.tar.gz
)
FetchContent_Declare(
    libzip
    URL https://github.com/nih-at/libzip/releases/download/v1.11.4/libzip-1.11.4.tar.gz
)
FetchContent_Declare(
    stduuid
    URL https://github.com/mariusbancila/stduuid/archive/refs/tags/v1.2.3.tar.gz
)
FetchContent_Declare(
    xxhash
    URL https://github.com/Cyan4973/xxHash/archive/refs/tags/v0.8.3.tar.gz
)

set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install OFF CACHE BOOL "" FORCE)
set(SNAPPY_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SNAPPY_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(SNAPPY_FUZZING_BUILD OFF CACHE BOOL "" FORCE)
set(SNAPPY_INSTALL OFF CACHE BOOL "" FORCE)
set(SNAPPY_REQUIRE_AVX OFF CACHE BOOL "" FORCE)
set(SNAPPY_REQUIRE_AVX2 OFF CACHE BOOL "" FORCE)
set(BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(BUILD_REGRESS OFF CACHE BOOL "" FORCE)
set(BUILD_OSSFUZZ OFF CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_DOC OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(ENABLE_COMMONCRYPTO OFF CACHE BOOL "" FORCE)
set(ENABLE_GNUTLS OFF CACHE BOOL "" FORCE)
set(ENABLE_MBEDTLS OFF CACHE BOOL "" FORCE)
set(ENABLE_OPENSSL OFF CACHE BOOL "" FORCE)
set(ENABLE_WINDOWS_CRYPTO OFF CACHE BOOL "" FORCE)
set(ENABLE_BZIP2 OFF CACHE BOOL "" FORCE)
set(ENABLE_LZMA OFF CACHE BOOL "" FORCE)
set(ENABLE_ZSTD OFF CACHE BOOL "" FORCE)
set(ENABLE_FDOPEN OFF CACHE BOOL "" FORCE)
set(LIBZIP_DO_INSTALL OFF CACHE BOOL "" FORCE)
set(UUID_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(UUID_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(UUID_SYSTEM_GENERATOR OFF CACHE BOOL "" FORCE)
set(UUID_TIME_GENERATOR OFF CACHE BOOL "" FORCE)
set(UUID_USING_CXX20_SPAN OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(nlohmann_json preloader_android snappy libzip stduuid)
set_target_properties(snappy PROPERTIES POSITION_INDEPENDENT_CODE ON)
set_target_properties(zip PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_options(zip PRIVATE -fvisibility=hidden)

FetchContent_GetProperties(xxhash)
if(NOT xxhash_POPULATED)
    FetchContent_Populate(xxhash)
endif()
add_library(xxhash STATIC "${xxhash_SOURCE_DIR}/xxhash.c")
set_target_properties(xxhash PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(xxhash PUBLIC "${xxhash_SOURCE_DIR}")
target_compile_options(xxhash PRIVATE -fvisibility=hidden)

if(NOT PLAYBACK_IMGUI_DIR)
    FetchContent_Declare(
        imgui
        URL https://github.com/ocornut/imgui/archive/refs/tags/v1.92.7.tar.gz
    )
    FetchContent_GetProperties(imgui)
    if(NOT imgui_POPULATED)
        FetchContent_Populate(imgui)
    endif()
    set(PLAYBACK_IMGUI_DIR "${imgui_SOURCE_DIR}")
endif()

if(NOT PLAYBACK_GLM_INCLUDE_DIR)
    FetchContent_Declare(
        glm
        URL https://github.com/g-truc/glm/archive/refs/tags/1.0.1.tar.gz
    )
    FetchContent_GetProperties(glm)
    if(NOT glm_POPULATED)
        FetchContent_Populate(glm)
    endif()
    set(PLAYBACK_GLM_INCLUDE_DIR "${glm_SOURCE_DIR}")
endif()

if(NOT PLAYBACK_STB_INCLUDE_DIR)
    FetchContent_Declare(
        stb
        URL https://github.com/nothings/stb/archive/f0569113c93ad095470c54bf34a17b36646bbbb5.tar.gz
    )
    FetchContent_GetProperties(stb)
    if(NOT stb_POPULATED)
        FetchContent_Populate(stb)
    endif()
    set(PLAYBACK_STB_INCLUDE_DIR "${stb_SOURCE_DIR}")
endif()

if(PLAYBACK_ANDROID_ENABLE_FREETYPE AND NOT PLAYBACK_FREETYPE_DIR)
    FetchContent_Declare(
        freetype
        URL https://github.com/freetype/freetype/archive/refs/tags/VER-2-13-3.tar.gz
    )
    FetchContent_GetProperties(freetype)
    if(NOT freetype_POPULATED)
        FetchContent_Populate(freetype)
    endif()
    set(PLAYBACK_FREETYPE_DIR "${freetype_SOURCE_DIR}")
endif()

set(PLAYBACK_ANDROID_TARGET_ID "" CACHE STRING "Target ID from targets/matrix.json (empty = default_android_target)")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PLAYBACK_ROOT}/targets/matrix.json")
file(READ "${PLAYBACK_ROOT}/targets/matrix.json" playback_matrix)
if(PLAYBACK_ANDROID_TARGET_ID STREQUAL "")
    string(JSON PLAYBACK_ANDROID_TARGET_ID GET "${playback_matrix}" default_android_target)
endif()
string(JSON PLAYBACK_MOD_VERSION GET "${playback_matrix}" version)
string(JSON target_count LENGTH "${playback_matrix}" targets)
set(target_index 0)
while(target_index LESS target_count)
    string(JSON matrix_id GET "${playback_matrix}" targets ${target_index} id)
    if(matrix_id STREQUAL PLAYBACK_ANDROID_TARGET_ID)
        string(JSON target_os GET "${playback_matrix}" targets ${target_index} os)
        string(JSON target_arch GET "${playback_matrix}" targets ${target_index} arch)
        if(NOT target_os STREQUAL "android" OR NOT target_arch STREQUAL "arm64")
            message(FATAL_ERROR "Target '${matrix_id}' must be android/arm64, got ${target_os}/${target_arch}")
        endif()
        string(JSON mc_version GET "${playback_matrix}" targets ${target_index} mc_version)
        string(JSON profile GET "${playback_matrix}" targets ${target_index} profile)
        if(NOT EXISTS "${PLAYBACK_ROOT}/${profile}" OR IS_DIRECTORY "${PLAYBACK_ROOT}/${profile}")
            message(FATAL_ERROR "Missing profile for '${matrix_id}': ${PLAYBACK_ROOT}/${profile}")
        endif()
        string(REGEX REPLACE "^src/" "" profile_header "${profile}")
        break()
    endif()
    math(EXPR target_index "${target_index} + 1")
endwhile()
if(target_index EQUAL target_count)
    message(FATAL_ERROR "Target '${PLAYBACK_ANDROID_TARGET_ID}' was not found in targets/matrix.json")
endif()

set(PLAYBACK_ANDROID_COMMON_DEFINES
    PLAYBACK_TARGET_ID="${PLAYBACK_ANDROID_TARGET_ID}"
    PLAYBACK_MC_VERSION="${mc_version}"
    PLAYBACK_ACTIVE_PROFILE_HEADER="${profile_header}"
    PLAYBACK_PLATFORM_ANDROID=1
    PLAYBACK_ANDROID_PRELOADER=1
)

# Static Dear ImGui library for Android OpenGL ES 3 overlay
add_library(imgui STATIC
    "${PLAYBACK_IMGUI_DIR}/imgui.cpp"
    "${PLAYBACK_IMGUI_DIR}/imgui_draw.cpp"
    "${PLAYBACK_IMGUI_DIR}/imgui_tables.cpp"
    "${PLAYBACK_IMGUI_DIR}/imgui_widgets.cpp"
    "${PLAYBACK_IMGUI_DIR}/backends/imgui_impl_opengl3.cpp"
)
set_target_properties(imgui PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(imgui PUBLIC
    "${PLAYBACK_IMGUI_DIR}"
    "${PLAYBACK_IMGUI_DIR}/backends"
)
target_compile_definitions(imgui PUBLIC IMGUI_IMPL_OPENGL_ES3)
if(PLAYBACK_ANDROID_ENABLE_FREETYPE
   AND PLAYBACK_FREETYPE_DIR
   AND EXISTS "${PLAYBACK_FREETYPE_DIR}/CMakeLists.txt"
   AND EXISTS "${PLAYBACK_IMGUI_DIR}/misc/freetype/imgui_freetype.cpp")
    set(FT_DISABLE_ZLIB OFF CACHE BOOL "" FORCE)
    set(FT_DISABLE_BZIP2 ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_PNG ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_HARFBUZZ ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_BROTLI ON CACHE BOOL "" FORCE)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    add_subdirectory("${PLAYBACK_FREETYPE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/freetype" EXCLUDE_FROM_ALL)
    set_target_properties(freetype PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_compile_options(freetype PRIVATE -fvisibility=hidden)
    target_sources(imgui PRIVATE "${PLAYBACK_IMGUI_DIR}/misc/freetype/imgui_freetype.cpp")
    target_compile_definitions(imgui PUBLIC IMGUI_ENABLE_FREETYPE)
    target_link_libraries(imgui PUBLIC freetype)
    message(STATUS "Playback Android: FreeType enabled for Dear ImGui (CFF2/VF system CJK support)")
endif()
target_compile_options(imgui PRIVATE
    -fvisibility=hidden
    -fvisibility-inlines-hidden
)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PLAYBACK_ROOT}/targets/sources.json")
file(READ "${PLAYBACK_ROOT}/targets/sources.json" playback_sources)

# ARGN is the path to an array in the shared source manifest. JSON errors are fatal by default.
function(_pb_read_manifest_sources OUT_VAR JSON_CONTENT)
    string(JSON _type TYPE "${JSON_CONTENT}" ${ARGN})
    if(NOT _type STREQUAL "ARRAY")
        message(FATAL_ERROR "Expected a source array at '${ARGN}' in targets/sources.json")
    endif()
    string(JSON _len LENGTH "${JSON_CONTENT}" ${ARGN})
    set(_sources "")
    if(_len GREATER 0)
        math(EXPR _last "${_len} - 1")
        foreach(_index RANGE ${_last})
            string(JSON _relative GET "${JSON_CONTENT}" ${ARGN} ${_index})
            set(_source "${PLAYBACK_ROOT}/${_relative}")
            if(NOT EXISTS "${_source}" OR IS_DIRECTORY "${_source}")
                message(FATAL_ERROR "Missing source in targets/sources.json (${ARGN}): ${_source}")
            endif()
            list(APPEND _sources "${_source}")
        endforeach()
    endif()
    set(${OUT_VAR} "${_sources}" PARENT_SCOPE)
endfunction()

_pb_read_manifest_sources(PLAYBACK_CORE_SOURCES "${playback_sources}" core)
_pb_read_manifest_sources(PLAYBACK_CORE_ANDROID_SOURCES "${playback_sources}" core_platform android)

add_library(playback_core STATIC ${PLAYBACK_CORE_SOURCES} ${PLAYBACK_CORE_ANDROID_SOURCES})
set_target_properties(playback_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(playback_core PUBLIC
    "${PLAYBACK_ROOT}/include"
    "${PLAYBACK_ROOT}/src"
    "${PLAYBACK_GLM_INCLUDE_DIR}"
)
target_compile_definitions(playback_core PUBLIC ${PLAYBACK_ANDROID_COMMON_DEFINES})
target_link_libraries(playback_core PUBLIC nlohmann_json::nlohmann_json snappy zip stduuid xxhash playback_ffmpeg)
target_include_directories(playback_core PRIVATE "${PLAYBACK_STB_INCLUDE_DIR}")
target_compile_options(playback_core PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
    -fvisibility=hidden
    -fvisibility-inlines-hidden
)

_pb_read_manifest_sources(PLAYBACK_UI_SOURCES "${playback_sources}" ui)

add_library(playback_ui STATIC ${PLAYBACK_UI_SOURCES})
set_target_properties(playback_ui PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(playback_ui PUBLIC "${PLAYBACK_ROOT}/include" "${PLAYBACK_ROOT}/src")
target_compile_definitions(playback_ui PUBLIC ${PLAYBACK_ANDROID_COMMON_DEFINES})
target_link_libraries(playback_ui PUBLIC playback_core imgui)
target_compile_options(playback_ui PRIVATE -Wall -Wextra -Wno-unused-parameter -fvisibility=hidden -fvisibility-inlines-hidden)

# Android shared native mod: libplayback_android.so
_pb_read_manifest_sources(PLAYBACK_EDITOR_UI_SOURCES "${playback_sources}" editor_ui)
_pb_read_manifest_sources(PLAYBACK_MOD_SHARED_SOURCES "${playback_sources}" mod shared)
_pb_read_manifest_sources(PLAYBACK_MOD_ANDROID_SOURCES "${playback_sources}" mod android)
set(PLAYBACK_ANDROID_MOD_SOURCES
    ${PLAYBACK_MOD_SHARED_SOURCES}
    ${PLAYBACK_MOD_ANDROID_SOURCES}
    ${PLAYBACK_EDITOR_UI_SOURCES}
)

add_library(playback_android SHARED ${PLAYBACK_ANDROID_MOD_SOURCES})
target_include_directories(playback_android PRIVATE
    "${PLAYBACK_ROOT}/include"
    "${PLAYBACK_ROOT}/src"
    "${PLAYBACK_GLM_INCLUDE_DIR}"
    "${PLAYBACK_STB_INCLUDE_DIR}"
)
target_compile_definitions(playback_android PRIVATE ${PLAYBACK_ANDROID_COMMON_DEFINES})
target_link_libraries(playback_android
    PRIVATE
    playback_core
    playback_ui
    imgui
    preloader
    nlohmann_json::nlohmann_json
    EGL
    GLESv3
    z
    dl
    log
    android
    aaudio
)
target_compile_options(playback_android PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
    -fvisibility=hidden
    -fvisibility-inlines-hidden
)
target_link_options(playback_android PRIVATE
    -Wl,-z,max-page-size=16384
    -Wl,-z,common-page-size=16384
    -Wl,--exclude-libs,ALL
)

# The packaged manifest must agree with the release version in targets/matrix.json.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/manifest.json")
file(READ "${CMAKE_CURRENT_LIST_DIR}/manifest.json" PLAYBACK_ANDROID_MANIFEST_JSON)
string(JSON PLAYBACK_MANIFEST_VERSION ERROR_VARIABLE PLAYBACK_MANIFEST_JSON_ERR
    GET "${PLAYBACK_ANDROID_MANIFEST_JSON}" "version")
if(PLAYBACK_MANIFEST_JSON_ERR OR NOT PLAYBACK_MANIFEST_VERSION)
    message(FATAL_ERROR
        "Failed to read 'version' from ${CMAKE_CURRENT_LIST_DIR}/manifest.json: ${PLAYBACK_MANIFEST_JSON_ERR}")
endif()
if(NOT PLAYBACK_MANIFEST_VERSION STREQUAL PLAYBACK_MOD_VERSION)
    message(FATAL_ERROR "android/manifest.json version '${PLAYBACK_MANIFEST_VERSION}' does not match targets/matrix.json version '${PLAYBACK_MOD_VERSION}'")
endif()

set(PLAYBACK_STAGE_ROOT "${CMAKE_BINARY_DIR}/mod_stage")
set(PLAYBACK_STAGE_DIR "${PLAYBACK_STAGE_ROOT}/Playback")
set(PLAYBACK_LEVIPACK_OUTPUT "${CMAKE_BINARY_DIR}/playback-android-${PLAYBACK_MOD_VERSION}-arm64-v8a.levipack")

# find_program honors -DPLAYBACK_PYTHON_EXECUTABLE before searching the host.
find_program(PLAYBACK_PYTHON_EXECUTABLE NAMES python3 python NO_CMAKE_FIND_ROOT_PATH)
set(_pb_python_cmd "${PLAYBACK_PYTHON_EXECUTABLE}")
if(NOT PLAYBACK_PYTHON_EXECUTABLE AND CMAKE_HOST_WIN32)
    find_program(PLAYBACK_PY_LAUNCHER NAMES py NO_CMAKE_FIND_ROOT_PATH)
    if(PLAYBACK_PY_LAUNCHER)
        set(_pb_python_cmd "${PLAYBACK_PY_LAUNCHER}" -3)
    endif()
endif()
if(NOT _pb_python_cmd)
    message(FATAL_ERROR "Levipack verification requires Python 3 on the host. Install it on PATH or set -DPLAYBACK_PYTHON_EXECUTABLE=/path/to/python3.")
endif()

set(PLAYBACK_VERIFY_LEVIPACK "${PLAYBACK_ROOT}/scripts/verify_levipack.py")
file(GLOB PLAYBACK_LANG_FILES CONFIGURE_DEPENDS "${PLAYBACK_ROOT}/src/lang/*.json")
file(GLOB_RECURSE PLAYBACK_LICENSE_FILES CONFIGURE_DEPENDS "${PLAYBACK_ROOT}/licenses/*")
file(GLOB_RECURSE PLAYBACK_RESOURCE_PACK_FILES CONFIGURE_DEPENDS "${PLAYBACK_ROOT}/resources/*")

set(_pb_strip_cmd)
set(_pb_verify_strip)
if(PLAYBACK_STRIP_LEVIPACK)
    if(NOT CMAKE_STRIP)
        message(FATAL_ERROR "PLAYBACK_STRIP_LEVIPACK requires CMAKE_STRIP")
    endif()
    set(_pb_strip_cmd COMMAND "${CMAKE_STRIP}" --strip-unneeded "${PLAYBACK_STAGE_DIR}/libplayback_android.so")
    set(_pb_verify_strip --require-stripped)
endif()

add_custom_command(
    OUTPUT "${PLAYBACK_LEVIPACK_OUTPUT}" "${PLAYBACK_LEVIPACK_OUTPUT}.sha256"
    DEPENDS
        playback_android
        "${CMAKE_CURRENT_LIST_DIR}/manifest.json"
        "${PLAYBACK_VERIFY_LEVIPACK}"
        "${PLAYBACK_ROOT}/LICENSE"
        "${PLAYBACK_ROOT}/THIRD_PARTY_NOTICES.md"
        ${PLAYBACK_LICENSE_FILES}
        "${PLAYBACK_ROOT}/assets/fonts/lucide.ttf"
        ${PLAYBACK_LANG_FILES}
        ${PLAYBACK_RESOURCE_PACK_FILES}
    COMMAND "${CMAKE_COMMAND}" -E rm -rf "${PLAYBACK_STAGE_ROOT}"
    COMMAND "${CMAKE_COMMAND}" -E rm -f "${PLAYBACK_LEVIPACK_OUTPUT}.sha256"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${PLAYBACK_STAGE_DIR}/fonts"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${PLAYBACK_STAGE_DIR}/lang"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${PLAYBACK_STAGE_DIR}/resources/minecraft_resource_packs/playback-ui"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${CMAKE_CURRENT_LIST_DIR}/manifest.json"
        "${PLAYBACK_STAGE_DIR}/manifest.json"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${PLAYBACK_ROOT}/LICENSE"
        "${PLAYBACK_ROOT}/THIRD_PARTY_NOTICES.md"
        "${PLAYBACK_STAGE_DIR}/"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory
        "${PLAYBACK_ROOT}/licenses"
        "${PLAYBACK_STAGE_DIR}/licenses"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "$<TARGET_FILE:playback_android>"
        "${PLAYBACK_STAGE_DIR}/libplayback_android.so"
    ${_pb_strip_cmd}
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${PLAYBACK_ROOT}/assets/fonts/lucide.ttf"
        "${PLAYBACK_STAGE_DIR}/fonts/lucide.ttf"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        ${PLAYBACK_LANG_FILES}
        "${PLAYBACK_STAGE_DIR}/lang/"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory
        "${PLAYBACK_ROOT}/resources"
        "${PLAYBACK_STAGE_DIR}/resources/minecraft_resource_packs/playback-ui"
    COMMAND "${CMAKE_COMMAND}" -E chdir "${PLAYBACK_STAGE_ROOT}"
        "${CMAKE_COMMAND}" -E tar cf "${PLAYBACK_LEVIPACK_OUTPUT}" --format=zip Playback
    COMMAND ${_pb_python_cmd} "${PLAYBACK_VERIFY_LEVIPACK}" "${PLAYBACK_LEVIPACK_OUTPUT}"
        --expected-version "${PLAYBACK_MOD_VERSION}" --write-sha256 ${_pb_verify_strip}
    COMMENT "Packaging ${PLAYBACK_LEVIPACK_OUTPUT}"
    VERBATIM
)

add_custom_target(playback_android_levipack ALL DEPENDS
    "${PLAYBACK_LEVIPACK_OUTPUT}" "${PLAYBACK_LEVIPACK_OUTPUT}.sha256")

if(PLAYBACK_BUILD_TESTS)
    _pb_read_manifest_sources(PLAYBACK_TEST_SUPPORT_SOURCES "${playback_sources}" tests support)
    _pb_read_manifest_sources(PLAYBACK_UNIT_SHARED_SOURCES "${playback_sources}" tests unit_shared_sources)
    _pb_read_manifest_sources(PLAYBACK_UNIT_TEST_SOURCES "${playback_sources}" tests unit)
    _pb_read_manifest_sources(PLAYBACK_CONTRACT_TEST_SOURCES "${playback_sources}" tests contract)
    _pb_read_manifest_sources(PLAYBACK_ANDROID_UNIT_TEST_SOURCES "${playback_sources}" tests android_unit)
    _pb_read_manifest_sources(PLAYBACK_INTEGRATION_TEST_SOURCES "${playback_sources}" tests integration)
    set(_pb_process_identity "${PLAYBACK_ROOT}/src/playback/platform/android/AndroidProcessIdentity.cpp")
    if(EXISTS "${_pb_process_identity}")
        list(APPEND PLAYBACK_TEST_SUPPORT_SOURCES "${_pb_process_identity}")
    else()
        message(WARNING "Android integration tests require missing ${_pb_process_identity}")
    endif()

    # FakeGame.cpp supplies overlayRenderer() in place of the Android renderer.
    add_library(playback_android_test_ui OBJECT
        ${PLAYBACK_EDITOR_UI_SOURCES}
        ${PLAYBACK_MOD_SHARED_SOURCES}
    )
    target_link_libraries(playback_android_test_ui PUBLIC playback_ui)

    add_executable(playback_android_unit_tests
        ${PLAYBACK_TEST_SUPPORT_SOURCES}
        ${PLAYBACK_UNIT_SHARED_SOURCES}
        ${PLAYBACK_UNIT_TEST_SOURCES}
        ${PLAYBACK_CONTRACT_TEST_SOURCES}
        ${PLAYBACK_ANDROID_UNIT_TEST_SOURCES}
    )
    target_include_directories(playback_android_unit_tests PRIVATE
        "${PLAYBACK_ROOT}/include"
        "${PLAYBACK_ROOT}/src"
        "${PLAYBACK_ROOT}/tests"
    )
    target_compile_definitions(playback_android_unit_tests PRIVATE ${PLAYBACK_ANDROID_COMMON_DEFINES})
    target_link_libraries(playback_android_unit_tests PRIVATE playback_android_test_ui z dl log)
    target_compile_options(playback_android_unit_tests PRIVATE -Wall -Wextra -Wno-unused-parameter)
    target_link_options(playback_android_unit_tests PRIVATE -static-libstdc++)

    add_executable(playback_android_integration_tests
        ${PLAYBACK_TEST_SUPPORT_SOURCES}
        ${PLAYBACK_INTEGRATION_TEST_SOURCES}
        "${PLAYBACK_ROOT}/src/playback/platform/android/audio/AndroidAAudioOutput.cpp"
    )
    target_include_directories(playback_android_integration_tests PRIVATE
        "${PLAYBACK_ROOT}/include"
        "${PLAYBACK_ROOT}/src"
        "${PLAYBACK_ROOT}/tests"
    )
    target_compile_definitions(playback_android_integration_tests PRIVATE ${PLAYBACK_ANDROID_COMMON_DEFINES})
    target_link_libraries(playback_android_integration_tests PRIVATE playback_android_test_ui z dl log aaudio)
    target_compile_options(playback_android_integration_tests PRIVATE -Wall -Wextra -Wno-unused-parameter)
    target_link_options(playback_android_integration_tests PRIVATE -static-libstdc++)
endif()
