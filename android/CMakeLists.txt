cmake_minimum_required(VERSION 3.22)
project(playback_android LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(ANDROID AND NOT CMAKE_ANDROID_ARCH_ABI AND ANDROID_ABI)
    set(CMAKE_ANDROID_ARCH_ABI "${ANDROID_ABI}")
endif()

set(PLAYBACK_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")

set(PLAYBACK_OFFLINE_DEPS_DIR "E:/LeviInstances/work/bedd-android/build-mod/_deps" CACHE PATH
    "Directory containing cached Android FetchContent source dependencies")
set(PLAYBACK_IMGUI_DIR "E:/build/pb-android-deps/imgui" CACHE PATH
    "Path to Dear ImGui source directory")
set(PLAYBACK_GLM_INCLUDE_DIR
    "C:/Users/32204/AppData/Local/.xmake/packages/g/glm/1.0.1/0837f5285eec477891add461f07f461c/include"
    CACHE PATH "Path to GLM include directory")
set(PLAYBACK_STB_INCLUDE_DIR
    "C:/Users/32204/AppData/Local/.xmake/packages/s/stb/2025.03.14/5add428b704648039c039d4d74bed865/include"
    CACHE PATH "Path to stb include directory")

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

set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(nlohmann_json preloader_android)

set(PLAYBACK_ANDROID_COMMON_DEFINES
    PLAYBACK_TARGET_ID="android-arm64-26.60"
    PLAYBACK_MC_VERSION="26.60"
    PLAYBACK_ACTIVE_PROFILE_HEADER="playback/profiles/targets/android_arm64_2660.h"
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
target_compile_options(imgui PRIVATE
    -fvisibility=hidden
    -fvisibility-inlines-hidden
)

# Core domain static library (matches xmake.lua playback_core_files)
set(PLAYBACK_CORE_SOURCES
    "${PLAYBACK_ROOT}/src/playback/core/format/ModDataCodec.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/i18n/I18n.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/ui/GestureRecognizer.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/ui/InputModeTracker.cpp"
    "${PLAYBACK_ROOT}/src/playback/core/ui/SettingsSchema.cpp"
    "${PLAYBACK_ROOT}/src/playback/integration/ModDataRegistry.cpp"
    "${PLAYBACK_ROOT}/src/playback/ports/PlatformHost.cpp"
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
    "${PLAYBACK_ROOT}/src/playback/exporting/EncoderCatalog.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/ExportEstimate.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/ExportNaming.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/ExportNormalize.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/ExportPageModel.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/ExportPresets.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/ExportSummary.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/UserExportPresets.cpp"
    "${PLAYBACK_ROOT}/src/playback/editor/ui/panels/StatusBarText.cpp"
)

add_library(playback_core STATIC ${PLAYBACK_CORE_SOURCES})
set_target_properties(playback_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(playback_core PUBLIC
    "${PLAYBACK_ROOT}/include"
    "${PLAYBACK_ROOT}/src"
    "${PLAYBACK_GLM_INCLUDE_DIR}"
)
target_compile_definitions(playback_core PUBLIC ${PLAYBACK_ANDROID_COMMON_DEFINES})
target_link_libraries(playback_core PUBLIC nlohmann_json::nlohmann_json)
target_compile_options(playback_core PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
    -fvisibility=hidden
    -fvisibility-inlines-hidden
)

# Android shared native mod: libplayback_android.so
file(GLOB_RECURSE PLAYBACK_EDITOR_UI_SOURCES CONFIGURE_DEPENDS
    "${PLAYBACK_ROOT}/src/playback/editor/ui/*.cpp"
)
list(REMOVE_ITEM PLAYBACK_EDITOR_UI_SOURCES
    "${PLAYBACK_ROOT}/src/playback/editor/ui/panels/StatusBarText.cpp"
)

set(PLAYBACK_ANDROID_MOD_SOURCES
    "${PLAYBACK_ROOT}/src/playback/platform/android/AndroidModEntry.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/AndroidPlatformHost.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/AndroidFeatureStubs.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/input/AndroidInputBridge.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/renderer/AndroidEglOverlay.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/runtime/AndroidEditorSession.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/runtime/AndroidGameAnchors.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/runtime/AndroidGameRuntime.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/android/runtime/AndroidReplayStore.cpp"
    "${PLAYBACK_ROOT}/src/playback/platform/common/StbImageCodec.cpp"
    "${PLAYBACK_ROOT}/src/playback/visuals/ReplayThumbnail.cpp"
    "${PLAYBACK_ROOT}/src/playback/utils/ShellUtils.cpp"
    "${PLAYBACK_ROOT}/src/playback/state/EditorLayoutStore.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/ExportPlanCompiler.cpp"
    "${PLAYBACK_ROOT}/src/playback/exporting/TransparentBackground.cpp"
    "${PLAYBACK_ROOT}/src/playback/editor/graphics/ReplayUILayout.cpp"
    "${PLAYBACK_ROOT}/src/playback/screen/select_replay/SelectReplayScreen.cpp"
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
    imgui
    preloader
    nlohmann_json::nlohmann_json
    EGL
    GLESv3
    z
    dl
    log
    android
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

# Stage mod_stage/Playback/ and package playback-android-0.4.3-arm64-v8a.levipack
set(PLAYBACK_STAGE_ROOT "${CMAKE_BINARY_DIR}/mod_stage")
set(PLAYBACK_STAGE_DIR "${PLAYBACK_STAGE_ROOT}/Playback")
set(PLAYBACK_LEVIPACK_OUTPUT "${CMAKE_BINARY_DIR}/playback-android-0.4.3-arm64-v8a.levipack")

file(GLOB PLAYBACK_LANG_FILES CONFIGURE_DEPENDS "${PLAYBACK_ROOT}/src/lang/*.json")

add_custom_command(
    OUTPUT "${PLAYBACK_LEVIPACK_OUTPUT}"
    DEPENDS
        playback_android
        "${CMAKE_CURRENT_LIST_DIR}/manifest.json"
        "${PLAYBACK_ROOT}/assets/fonts/lucide.ttf"
        ${PLAYBACK_LANG_FILES}
    COMMAND "${CMAKE_COMMAND}" -E rm -rf "${PLAYBACK_STAGE_ROOT}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${PLAYBACK_STAGE_DIR}/fonts"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${PLAYBACK_STAGE_DIR}/lang"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${CMAKE_CURRENT_LIST_DIR}/manifest.json"
        "${PLAYBACK_STAGE_DIR}/manifest.json"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "$<TARGET_FILE:playback_android>"
        "${PLAYBACK_STAGE_DIR}/libplayback_android.so"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${PLAYBACK_ROOT}/assets/fonts/lucide.ttf"
        "${PLAYBACK_STAGE_DIR}/fonts/lucide.ttf"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        ${PLAYBACK_LANG_FILES}
        "${PLAYBACK_STAGE_DIR}/lang/"
    COMMAND "${CMAKE_COMMAND}" -E chdir "${PLAYBACK_STAGE_ROOT}"
        "${CMAKE_COMMAND}" -E tar cf "${PLAYBACK_LEVIPACK_OUTPUT}" --format=zip Playback
    COMMENT "Packaging ${PLAYBACK_LEVIPACK_OUTPUT}"
    VERBATIM
)

add_custom_target(playback_android_levipack ALL DEPENDS "${PLAYBACK_LEVIPACK_OUTPUT}")
