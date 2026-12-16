cmake_minimum_required(VERSION 3.22)
project(playback_android LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(ANDROID AND NOT CMAKE_ANDROID_ARCH_ABI AND ANDROID_ABI)
    set(CMAKE_ANDROID_ARCH_ABI "${ANDROID_ABI}")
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

set(PLAYBACK_ANDROID_TARGET_ID "android-arm64-26.60" CACHE STRING "Target ID from targets/matrix.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PLAYBACK_ROOT}/targets/matrix.json")
file(READ "${PLAYBACK_ROOT}/targets/matrix.json" playback_matrix)
string(JSON target_count LENGTH "${playback_matrix}" targets)
set(target_index 0)
while(target_index LESS target_count)
    string(JSON matrix_id GET "${playback_matrix}" targets ${target_index} id)
    if(matrix_id STREQUAL PLAYBACK_ANDROID_TARGET_ID)
        string(JSON mc_version GET "${playback_matrix}" targets ${target_index} mc_version)
        string(JSON profile GET "${playback_matrix}" targets ${target_index} profile)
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

# Core domain static library (matches xmake.lua playback_core_files)
set(PLAYBACK_CORE_SOURCES
    "${PLAYBACK_ROOT}/src/playback/audio/AudioWaveform.cpp"
    "${PLAYBACK_ROOT}/src/playback/audio/AvAudioDecoder.cpp"
    "${PLAYBACK_ROOT}/src/playback/audio/ExportAudioMuxer.cpp"
    "${PLAYBACK_ROOT}/src/playback/audio/ExportAudioWav.cpp"
    "${PLAYBACK_ROOT}/src/playback/audio/ExternalAudioCache.cpp"
    "${PLAYBACK_ROOT}/src/playback/audio/ExternalAudioMixer.cpp"
    "${PLAYBACK_ROOT}/src/playback/audio/ExternalAudioPreview.cpp"
    "${PLAYBACK_ROOT}/src/playback/audio/PreviewAudioState.cpp"
    "${PLAYBACK_ROOT}/src/playback/audio/WavDecode.cpp"
    "${PLAYBACK_ROOT}/src/playback/configuration/ConfigStore.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/action/ActionRegistry.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/exporting/ExportAudioLedger.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/format/AsyncArchiveWriter.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/format/ChunkCacheCodec.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/format/ModDataCodec.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/format/PlaybackArchiveReader.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/format/PlaybackChunkCodec.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/format/PlaybackMeta.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/i18n/I18n.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/io/ReplayPackArchive.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/keyframe/RecordedPlayerView.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/protocol/BedrockWireCodec.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/recording/ConfigurationPacketStore.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/recording/DeferredSensitivePacketQueue.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/recording/EntityMovementTracker.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/recording/GameRuntimeRecordingBackend.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/recording/LocalViewTracker.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/recording/MemorySoundRecorder.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/recording/ModDataRecorder.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/recording/PassiveWorldCache.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/recording/LocalPlayerRemap.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/recording/TerrainPacketFilter.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/recording/RecordingEngine.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/recording/RecordingNaming.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/recording/ReplayArchiveExporter.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/DeferredSeekMoveCoalescer.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/EntityVisibilityDiff.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/EntityPoseInterpolation.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/GameRuntimeReplayBackend.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/LegacyReplayLoader.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayArchiveDispatch.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayCameraController.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayChunkSchedule.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayClock.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayConfigPacketFilter.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayDimensionState.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayDimensionCoordinator.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayEngine.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayEngineClientTick.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayExportTimelineState.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayEntityRoster.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayEnvironmentState.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayEnvironmentObserver.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/WorldEnvironmentApplier.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayStartGameEnvironment.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayMemorySoundCache.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayModDataRouter.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayPacketPolicy.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayPacketStreamer.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayPlaybackClock.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayScreenPreviewState.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplaySeekDeferralState.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayWorldLifecycle.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/ReplayWorldSpec.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/SeekFreezeController.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/replay/TerrainChunkInjectionPlan.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/ui/AdaptiveLayoutSolver.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/ui/FileBrowserModel.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/ui/FloatingPillModel.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/ui/GestureRecognizer.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/ui/InputModeTracker.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/ui/KeyInputRouter.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/ui/PointerOwnership.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/ui/RecordingHudModel.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/ui/SettingsSchema.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/ui/TouchDisambiguator.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/ui/UiFontPlan.cpp"
    "${PLAYBACK_ROOT}/src/playback/integration/CompatApi.cpp"
    "${PLAYBACK_ROOT}/src/playback/integration/ModDataRegistry.cpp"
    "${PLAYBACK_ROOT}/src/playback/io/ReplayLibrary.cpp"
    "${PLAYBACK_ROOT}/src/playback/media/AvSupport.cpp"
    "${PLAYBACK_ROOT}/src/playback/packet/PacketLifecycle.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/io/LibzipArchive.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/io/StbImageCodec.cpp"
    "${PLAYBACK_ROOT}/src/playback/ports/PlatformHost.cpp"
    "${PLAYBACK_ROOT}/src/playback/ports/PacketCodec.cpp"
    "${PLAYBACK_ROOT}/src/playback/ports/AudioFileDecoder.cpp"
    "${PLAYBACK_ROOT}/src/playback/ports/GameAudioGainStage.cpp"
    "${PLAYBACK_ROOT}/src/playback/ports/ImageCodec.cpp"
    "${PLAYBACK_ROOT}/src/playback/ports/PcmAudioOutput.cpp"
    "${PLAYBACK_ROOT}/src/playback/ports/PreferencesStore.cpp"
    "${PLAYBACK_ROOT}/src/playback/ports/ProcessIdentity.cpp"
    "${PLAYBACK_ROOT}/src/playback/ports/ZipArchive.cpp"
    "${PLAYBACK_ROOT}/src/playback/profiles/ActiveProfile.cpp"
    "${PLAYBACK_ROOT}/src/playback/utils/PathUtils.cpp"
    "${PLAYBACK_ROOT}/src/playback/keyframe/CameraKeyframeChange.cpp"
    "${PLAYBACK_ROOT}/src/playback/keyframe/CameraKeyframeHandler.cpp"
    "${PLAYBACK_ROOT}/src/playback/keyframe/CameraTimelineEvaluator.cpp"
    "${PLAYBACK_ROOT}/src/playback/keyframe/CameraTimelineRegistry.cpp"
    "${PLAYBACK_ROOT}/src/playback/keyframe/FreezeTimelineEvaluator.cpp"
    "${PLAYBACK_ROOT}/src/playback/keyframe/KeyframeTrack.cpp"
    "${PLAYBACK_ROOT}/src/playback/keyframe/SpeedTimelineEvaluator.cpp"
    "${PLAYBACK_ROOT}/src/playback/keyframe/TimelapseTimelineEvaluator.cpp"
    "${PLAYBACK_ROOT}/src/playback/keyframe/TimeOfDayTimelineEvaluator.cpp"
    "${PLAYBACK_ROOT}/src/playback/keyframe/WeatherTimelineEvaluator.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/EditorContext.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/browser/ReplayBrowserViewModel.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/editor/EditorViewModel.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/recording/RecordingViewModel.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/editing/CameraBindingOps.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/editing/ClipOps.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/editing/ProjectSerializer.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/editing/ProjectStore.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/editing/models/SelectionModel.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/editing/commands/AudioCommands.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/editing/commands/CameraCommands.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/editing/commands/ClipCommands.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/editing/commands/CommandFactory.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/editing/commands/CommandStack.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/editing/commands/FreezeCommands.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/editing/commands/MarkerCommands.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/editing/commands/SpeedCommands.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/editing/commands/TimeOfDayCommands.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/editing/commands/TimelapseCommands.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/editing/commands/VisibilityCommands.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/editing/commands/WeatherCommands.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/EcoModeJournal.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/EncoderCatalog.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/EncoderDetection.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/ExportCoordinator.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/ExportEstimate.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/ExportKeyframeApplier.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/ExportNaming.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/ExportNormalize.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/ExportPageModel.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/ExportPresets.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/ExportSummary.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/AvVideoSession.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/FfmpegVideoWriter.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/FrameWorkerPool.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/PngSequenceWriter.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/UserExportPresets.cpp"
    "${PLAYBACK_ROOT}/src/playback/editor/ui/panels/StatusBarText.cpp"
    "${PLAYBACK_ROOT}/src/playback/screen/RecordIndicatorState.cpp"
    "${PLAYBACK_ROOT}/src/playback/visuals/FramePixelBufferPool.cpp"
    "${PLAYBACK_ROOT}/src/playback/visuals/PixelSourceExportCapture.cpp"
    "${PLAYBACK_ROOT}/src/playback/visuals/FrameTap.cpp"
    "${PLAYBACK_ROOT}/src/playback/visuals/ReplayHudVisibilityState.cpp"
    "${PLAYBACK_ROOT}/src/playback/visuals/ReplayThumbnail.cpp"
    "${PLAYBACK_ROOT}/src/playback/visuals/ReplayWorldEnvCore.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/ExportPlanCompiler.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/OfflineRenderBoundary.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/ReplayExportDriver.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/ReplayExportService.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/SoftwareOfflineRender.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/TransparentBackground.cpp"
    "${PLAYBACK_ROOT}/src/playback/editor/graphics/ReplayUILayout.cpp"
    "${PLAYBACK_ROOT}/src/playback/editor/input/EditorInputState.cpp"
)

add_library(playback_core STATIC ${PLAYBACK_CORE_SOURCES})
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

set(PLAYBACK_UI_SOURCES
    "${PLAYBACK_ROOT}/src/playback/ui/component/Button.cpp"
    "${PLAYBACK_ROOT}/src/playback/ui/component/ListItem.cpp"
    "${PLAYBACK_ROOT}/src/playback/ui/component/Overlay.cpp"
    "${PLAYBACK_ROOT}/src/playback/ui/component/SearchBar.cpp"
    "${PLAYBACK_ROOT}/src/playback/ui/component/Selection.cpp"
    "${PLAYBACK_ROOT}/src/playback/ui/component/Surface.cpp"
    "${PLAYBACK_ROOT}/src/playback/ui/foundation/Context.cpp"
    "${PLAYBACK_ROOT}/src/playback/ui/foundation/Interaction.cpp"
    "${PLAYBACK_ROOT}/src/playback/ui/foundation/Painter.cpp"
    "${PLAYBACK_ROOT}/src/playback/ui/foundation/UiFontLoader.cpp"
    "${PLAYBACK_ROOT}/src/playback/ui/theme/Theme.cpp"
    "${PLAYBACK_ROOT}/src/playback/editor/input/KeyMap.cpp"
)

add_library(playback_ui STATIC ${PLAYBACK_UI_SOURCES})
set_target_properties(playback_ui PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(playback_ui PUBLIC "${PLAYBACK_ROOT}/include" "${PLAYBACK_ROOT}/src")
target_compile_definitions(playback_ui PUBLIC ${PLAYBACK_ANDROID_COMMON_DEFINES})
target_link_libraries(playback_ui PUBLIC playback_core imgui)
target_compile_options(playback_ui PRIVATE -Wall -Wextra -Wno-unused-parameter -fvisibility=hidden -fvisibility-inlines-hidden)

# Android shared native mod: libplayback_android.so
file(GLOB_RECURSE PLAYBACK_EDITOR_UI_SOURCES CONFIGURE_DEPENDS
    "${PLAYBACK_ROOT}/src/playback/editor/ui/*.cpp"
)
list(REMOVE_ITEM PLAYBACK_EDITOR_UI_SOURCES
    "${PLAYBACK_ROOT}/src/playback/editor/ui/panels/StatusBarText.cpp"
)

set(PLAYBACK_ANDROID_MOD_SOURCES
    "${PLAYBACK_ROOT}/src/playback/audio/ExportAudioCapture.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/AndroidModEntry.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/audio/AndroidAudioHooks.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/audio/AndroidFmodGainStage.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/AndroidPlatformHost.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/AndroidFeatureStubs.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/AndroidJniBridge.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/audio/AndroidAAudioOutput.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/input/AndroidInputBridge.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/renderer/AndroidEglOverlay.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/renderer/AndroidExportFrameCapture.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/renderer/AndroidFilePickerOverlay.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/renderer/AndroidHudOverlay.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/runtime/AndroidActivityLifecycleHook.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/runtime/AndroidGameAnchors.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/runtime/AndroidGameRuntime.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/runtime/AndroidGameRuntimePort.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/runtime/AndroidNativePacketCodec.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/runtime/AndroidNativePacketRemap.cpp"
    "${PLAYBACK_ROOT}/src/playback/utils/ShellUtils.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/EditorController.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/EditorLayoutStore.cpp"
    "${PLAYBACK_ROOT}/src/playback/app/EditorRuntimeHost.cpp"
    "${PLAYBACK_ROOT}/src/playback/app/PlaybackUiHost.cpp"
    "${PLAYBACK_ROOT}/src/playback/screen/select_replay/SelectReplayScreen.cpp"
    "${PLAYBACK_ROOT}/src/playback/screen/RecordDialogs.cpp"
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

# Read mod version from android/manifest.json and package playback-android-<version>-arm64-v8a.levipack
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/manifest.json")
file(READ "${CMAKE_CURRENT_LIST_DIR}/manifest.json" PLAYBACK_ANDROID_MANIFEST_JSON)
string(JSON PLAYBACK_MOD_VERSION ERROR_VARIABLE PLAYBACK_MANIFEST_JSON_ERR
    GET "${PLAYBACK_ANDROID_MANIFEST_JSON}" "version")
if(PLAYBACK_MANIFEST_JSON_ERR OR NOT PLAYBACK_MOD_VERSION)
    message(FATAL_ERROR
        "Failed to read 'version' from ${CMAKE_CURRENT_LIST_DIR}/manifest.json: ${PLAYBACK_MANIFEST_JSON_ERR}")
endif()

set(PLAYBACK_STAGE_ROOT "${CMAKE_BINARY_DIR}/mod_stage")
set(PLAYBACK_STAGE_DIR "${PLAYBACK_STAGE_ROOT}/Playback")
set(PLAYBACK_LEVIPACK_OUTPUT "${CMAKE_BINARY_DIR}/playback-android-${PLAYBACK_MOD_VERSION}-arm64-v8a.levipack")

file(GLOB PLAYBACK_LANG_FILES CONFIGURE_DEPENDS "${PLAYBACK_ROOT}/src/lang/*.json")
file(GLOB_RECURSE PLAYBACK_RESOURCE_PACK_FILES CONFIGURE_DEPENDS "${PLAYBACK_ROOT}/resources/*")

set(_pb_strip_cmd)
if(PLAYBACK_STRIP_LEVIPACK AND CMAKE_STRIP)
    set(_pb_strip_cmd COMMAND "${CMAKE_STRIP}" --strip-unneeded "${PLAYBACK_STAGE_DIR}/libplayback_android.so")
endif()

add_custom_command(
    OUTPUT "${PLAYBACK_LEVIPACK_OUTPUT}"
    DEPENDS
        playback_android
        "${CMAKE_CURRENT_LIST_DIR}/manifest.json"
        "${PLAYBACK_ROOT}/assets/fonts/lucide.ttf"
        ${PLAYBACK_LANG_FILES}
        ${PLAYBACK_RESOURCE_PACK_FILES}
    COMMAND "${CMAKE_COMMAND}" -E rm -rf "${PLAYBACK_STAGE_ROOT}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${PLAYBACK_STAGE_DIR}/fonts"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${PLAYBACK_STAGE_DIR}/lang"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${PLAYBACK_STAGE_DIR}/resources/minecraft_resource_packs/playback-ui"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${CMAKE_CURRENT_LIST_DIR}/manifest.json"
        "${PLAYBACK_STAGE_DIR}/manifest.json"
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
    COMMENT "Packaging ${PLAYBACK_LEVIPACK_OUTPUT}"
    VERBATIM
)

add_custom_target(playback_android_levipack ALL DEPENDS "${PLAYBACK_LEVIPACK_OUTPUT}")

set(PLAYBACK_UNIT_TEST_SOURCES
    "${PLAYBACK_ROOT}/tests/platform/android/android_native_packet_remap_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/audio/av_audio_decoder_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/audio/preview_audio_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/audio/wav_decode_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/action_registry_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/adaptive_ui_core_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/audio_and_visuals_state_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/byte_buffer_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/camera_basis_math_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/camera_projection_queue_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/compat_api_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/configuration_packet_store_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/entity_pose_interpolation_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/export_audio_ledger_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/file_browser_model_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/format_codec_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/gain_stage_lifecycle_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/game_runtime_replay_support_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/game_runtime_replay_native_ports_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/hud_and_overlay_policy_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/input_routing_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/offline_tick_gate_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/protocol_codec_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/local_player_remap_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/recorded_player_view_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/recording_components_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/replay_snapshot_pose_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/replay_components_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/replay_engine_core_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/replay_engine_export_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/replay_export_timeline_state_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/game_runtime_replay_backend_dimension_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/replay_dimension_coordinator_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/replay_environment_state_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/replay_environment_apply_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/world_environment_applier_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/replay_environment_observer_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/replay_pack_archive_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/replay_packet_isolation_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/replay_packet_policy_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/replay_start_game_environment_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/replay_playback_clock_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/replay_seek_deferral_state_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/seek_freeze_controller_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/terrain_chunk_injection_plan_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/touch_and_input_core_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/core/ui_font_plan_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/editor/editor_presentation_helpers_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/editor/rotation_commit_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/editor/subject_label_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/exporting/export_coordinator_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/exporting/export_keyframe_applier_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/exporting/export_core_runtime_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/exporting/export_drag_scroll_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/exporting/export_page_model_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/exporting/export_pause_and_transparency_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/exporting/export_pipeline_config_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/exporting/frame_writer_contract_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/exporting/offline_render_boundary_fault_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/exporting/offline_render_boundary_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/exporting/replay_export_driver_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/exporting/replay_export_service_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/exporting/software_offline_render_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/keyframe/keyframe_evaluators_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/keyframe/third_person_pull_back_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/media/av_support_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/ports/replay_session_defaults_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/state/editing_commands_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/state/editor_view_model_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/state/recording_view_model_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/state/replay_browser_view_model_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/state/state_primitives_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/visuals/pixel_source_export_capture_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/visuals/replay_hud_game_type_test.cpp"
    "${PLAYBACK_ROOT}/tests/unit/visuals/thumbnail_cache_and_capture_test.cpp"
)

set(PLAYBACK_INTEGRATION_TEST_SOURCES
    "${PLAYBACK_ROOT}/tests/integration/archive_roundtrip_test.cpp"
    "${PLAYBACK_ROOT}/tests/integration/async_archive_writer_test.cpp"
    "${PLAYBACK_ROOT}/tests/integration/audio_export_wav_test.cpp"
    "${PLAYBACK_ROOT}/tests/integration/av_video_mux_test.cpp"
    "${PLAYBACK_ROOT}/tests/integration/contracts/platform_host_contract_test.cpp"
    "${PLAYBACK_ROOT}/tests/integration/contracts/preferences_store_contract_test.cpp"
    "${PLAYBACK_ROOT}/tests/integration/contracts/zip_archive_contract_test.cpp"
    "${PLAYBACK_ROOT}/tests/integration/legacy_replay_loader_test.cpp"
    "${PLAYBACK_ROOT}/tests/integration/project_persistence_test.cpp"
    "${PLAYBACK_ROOT}/tests/integration/png_sequence_writer_test.cpp"
    "${PLAYBACK_ROOT}/tests/integration/process_export_core_test.cpp"
    "${PLAYBACK_ROOT}/tests/integration/recording_engine_test.cpp"
    "${PLAYBACK_ROOT}/tests/integration/replay_engine_test.cpp"
    "${PLAYBACK_ROOT}/tests/integration/replay_environment_backend_test.cpp"
    "${PLAYBACK_ROOT}/tests/integration/replay_library_test.cpp"
)

if(PLAYBACK_BUILD_TESTS)
    add_executable(playback_android_unit_tests
        "${PLAYBACK_ROOT}/tests/testing/test_main.cpp"
        "${PLAYBACK_ROOT}/tests/testing/fake_packet_codec.cpp"
        "${PLAYBACK_ROOT}/tests/testing/playback_archive_writer.cpp"
        ${PLAYBACK_UNIT_TEST_SOURCES}
        "${PLAYBACK_ROOT}/src/playback/platform/android/runtime/AndroidNativePacketRemap.cpp"
        "${PLAYBACK_ROOT}/tests/platform/android/entity_component_probe_test.cpp"
        "${PLAYBACK_ROOT}/tests/platform/android/local_dimension_read_latch_test.cpp"
        "${PLAYBACK_ROOT}/tests/platform/android/android_game_anchors_weather_test.cpp"
        "${PLAYBACK_ROOT}/tests/platform/android/android_game_anchors_hud_container_test.cpp"
        "${PLAYBACK_ROOT}/tests/platform/android/android_game_anchors_offline_time_test.cpp"
        "${PLAYBACK_ROOT}/tests/platform/android/android_weather_pin_test.cpp"
    )
    target_include_directories(playback_android_unit_tests PRIVATE
        "${PLAYBACK_ROOT}/include"
        "${PLAYBACK_ROOT}/src"
        "${PLAYBACK_ROOT}/tests"
    )
    target_compile_definitions(playback_android_unit_tests PRIVATE ${PLAYBACK_ANDROID_COMMON_DEFINES})
    target_link_libraries(playback_android_unit_tests PRIVATE playback_core z dl log)
    target_compile_options(playback_android_unit_tests PRIVATE -Wall -Wextra -Wno-unused-parameter)
    target_link_options(playback_android_unit_tests PRIVATE -static-libstdc++)

    add_executable(playback_android_integration_tests
        "${PLAYBACK_ROOT}/tests/testing/test_main.cpp"
        "${PLAYBACK_ROOT}/tests/testing/fake_packet_codec.cpp"
        "${PLAYBACK_ROOT}/tests/testing/playback_archive_writer.cpp"
        ${PLAYBACK_INTEGRATION_TEST_SOURCES}
    )
    target_include_directories(playback_android_integration_tests PRIVATE
        "${PLAYBACK_ROOT}/include"
        "${PLAYBACK_ROOT}/src"
        "${PLAYBACK_ROOT}/tests"
    )
    target_compile_definitions(playback_android_integration_tests PRIVATE ${PLAYBACK_ANDROID_COMMON_DEFINES})
    target_link_libraries(playback_android_integration_tests PRIVATE playback_core z dl log)
    target_compile_options(playback_android_integration_tests PRIVATE -Wall -Wextra -Wno-unused-parameter)
    target_link_options(playback_android_integration_tests PRIVATE -static-libstdc++)
endif()
