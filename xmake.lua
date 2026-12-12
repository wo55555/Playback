add_rules("mode.debug", "mode.release")

add_repositories("levimc-repo https://github.com/LiteLDev/xmake-repo.git")

-- Load targets/matrix.json as the Single Source of Truth in script scope.
local function load_matrix(io, os, path, json)
    local matrix_path = path.join(os.projectdir(), "targets", "matrix.json")
    local matrix = json.loadfile(matrix_path)
    if not matrix then
        os.raise("Unable to load targets/matrix.json from " .. matrix_path)
    end
    local targets_by_id = {}
    local active_targets = {}
    for _, entry in ipairs(matrix.targets or {}) do
        targets_by_id[entry.id] = entry
        if entry.tier == "active" then
            table.insert(active_targets, entry)
        end
    end
    return matrix, targets_by_id, active_targets
end

local function resolve_active_target(io, os, path, json, config)
    local matrix, targets_by_id, active_targets = load_matrix(io, os, path, json)
    local selected_id = config.get("target_id")
    if not selected_id or selected_id == "" then
        local mc_shorthand = config.get("mc")
        if mc_shorthand and mc_shorthand ~= "" then
            selected_id = "win-x64-" .. mc_shorthand
        else
            selected_id = matrix.default_pr_target
        end
    end
    local entry = targets_by_id[selected_id]
    if not entry then
        os.raise("Unknown Playback target_id: " .. tostring(selected_id))
    end
    return matrix, entry, active_targets
end

-- Standalone, fully static GPL ffmpeg.exe built with the MSYS2 MINGW64 GCC toolchain.
-- Codec libraries come from MSYS2 static packages because x265, libvpl and svt-av1 are
-- C/C++ GCC builds that cannot be linked by an MSVC-built FFmpeg.
package("playback-ffmpeg")
    set_kind("binary")
    set_homepage("https://www.ffmpeg.org")
    set_license("GPL-3.0")
    add_urls("https://ffmpeg.org/releases/ffmpeg-$(version).tar.bz2", {alias = "home"})
    add_urls("https://github.com/FFmpeg/FFmpeg/archive/n$(version).zip", {alias = "github"})
    add_versions("home:8.1.2", "b4925bd4411e654ad3884bc8da1860b0d860bd64a95a17220de48cfcd5f0a859")
    add_versions("github:8.1.2", "c6660eee2507ef9644c7dff3b91df97cdc89332effedfbd19d1819291fd820b4")
    add_configs("codecs", {description = "Bundled encoder set (bump to force a rebuild).", default = "x264-x265-svtav1-vpx-nvenc-amf-qsv-3", type = "string"})
    add_deps("msys2", {configs = {msystem = "MINGW64", base_devel = true}})
    on_install("@windows", function (package)
        local msys2      = assert(package:dep("msys2"), "MSYS2 dependency was not resolved")
        local msys2_base = assert(msys2:dep("msys2-base"), "MSYS2 base dependency was not resolved")
        local bash       = path.join(msys2_base:installdir("usr", "bin"), "bash.exe")
        local envs       = {MSYSTEM = "MINGW64", CHERE_INVOKING = "1", MSYS2_PATH_TYPE = "minimal"}
        local function run(script)
            os.vrunv(bash, {"-leo", "pipefail", "-c", script}, {envs = envs})
        end

        local mingw_packages = {
            "libx264", "x265", "svt-av1", "libvpx", "ffnvcodec-headers", "amf-headers", "libvpl", "zlib", "nasm",
            "pkgconf", "gcc"
        }
        for i, name in ipairs(mingw_packages) do
            mingw_packages[i] = "mingw-w64-x86_64-" .. name
        end
        run("pacman --noconfirm -S --needed make diffutils " .. table.concat(mingw_packages, " "))

        local configs = {
            "--prefix=\"$(cygpath -u '" .. path.unix(package:installdir()) .. "')\"",
            "--target-os=mingw64",
            "--arch=x86_64",
            "--pkg-config=pkg-config",
            "--pkg-config-flags=--static",
            "--extra-ldflags=-static",
            "--extra-libs=-lstdc++",
            "--enable-static",
            "--disable-shared",
            "--disable-debug",
            "--disable-doc",
            "--disable-ffplay",
            "--disable-ffprobe",
            "--disable-autodetect",
            "--disable-network",
            "--disable-everything",
            "--enable-indev=lavfi",
            "--enable-protocol=file,pipe",
            -- Export encoders (EncoderCatalog.cpp), the audio mux (ExportAudioMuxer.cpp) and the WAV sidecar.
            "--enable-encoder=libx264,libx265,libsvtav1,libvpx_vp9,prores_ks,gif,png",
            "--enable-encoder=h264_nvenc,hevc_nvenc,av1_nvenc,h264_amf,hevc_amf,av1_amf",
            "--enable-encoder=h264_qsv,hevc_qsv,av1_qsv,h264_mf,hevc_mf",
            "--enable-encoder=aac,opus,flac,pcm_s16le,pcm_f32le,rawvideo,wrapped_avframe",
            "--enable-muxer=mp4,mov,matroska,webm,gif,image2,wav,null,rawvideo,pcm_f32le",
            -- Imported audio (ExternalAudioCache.cpp: wav, mp3, ogg, flac, m4a, aac, opus) and the mod's own
            -- exports, so audio can be muxed into them and frames can be extracted.
            "--enable-demuxer=rawvideo,wav,mov,matroska,image2,image2pipe,image_png_pipe,gif,mp3,ogg,flac,aac,pcm_f32le",
            "--enable-decoder=rawvideo,wrapped_avframe,h264,hevc,vp9,prores,gif,png",
            "--enable-decoder=aac,mp3,mp3float,vorbis,opus,flac,alac,adpcm_ms,adpcm_ima_wav,pcm_alaw,pcm_mulaw",
            "--enable-decoder=pcm_u8,pcm_s16le,pcm_s24le,pcm_s32le,pcm_f32le,pcm_f64le",
            "--enable-parser=h264,hevc,av1,vp9,png,gif,aac,mpegaudio,flac,opus,vorbis",
            "--enable-bsf=h264_mp4toannexb,hevc_mp4toannexb,vp9_superframe,av1_frame_split,extract_extradata",
            -- The CLI auto-inserts scale/format/aresample/aformat/trim/atrim and transpose/hflip/vflip (autorotate).
            "--enable-filter=scale,format,aformat,aresample,null,anull,trim,atrim,transpose,hflip,vflip",
            "--enable-filter=pad,split,palettegen,paletteuse,fps,setpts,colorchannelmixer",
            "--enable-filter=testsrc,testsrc2,color,nullsrc,sine,anullsrc",
            "--enable-gpl",
            "--enable-version3",
            "--enable-w32threads",
            "--enable-d3d11va",
            "--enable-dxva2",
            "--enable-mediafoundation",
            "--enable-zlib",
            "--enable-libx264",
            "--enable-libx265",
            "--enable-libsvtav1",
            "--enable-libvpx",
            "--enable-ffnvcodec",
            "--enable-nvenc",
            "--enable-amf",
            "--enable-libvpl",
        }
        -- x265.pc lists -lgcc_s and -lgcc. The first breaks the static link; the second links libgcc's
        -- __main ahead of the CRT's, so C++ static constructors run twice and libvpl crashes at startup.
        run("mkdir -p pkgconfig && sed -E 's/-lgcc(_s)?\\b//g' /mingw64/lib/pkgconfig/x265.pc > pkgconfig/x265.pc && " ..
            "export PKG_CONFIG_PATH=\"$PWD/pkgconfig\" && ./configure " .. table.concat(configs, " ") ..
            " || { tail -n 40 ffbuild/config.log; exit 1; }")
        run("make -j" .. tostring(os.default_njob()) .. " && make install")
    end)
    on_test(function (package)
        os.vrun("ffmpeg -version")
    end)
package_end()

option("target_type")
    set_default("client")
    set_showmenu(true)
    set_values("client")
option_end()

option("target_id")
    set_default("")
    set_showmenu(true)
    set_description("Target platform and Minecraft version id from targets/matrix.json")
option_end()

option("mc")
    set_default("")
    set_showmenu(true)
    set_description("Optional shorthand Minecraft release line (e.g. 26.20, 26.60)")
option_end()

local function resolve_mod_version(os, playback_version, active_target)
    local version_override = os.getenv("PLAYBACK_VERSION")
    local raw = (version_override and version_override:match("%S")) and version_override or playback_version
    raw = raw:gsub("^%s+", ""):gsub("%s+$", ""):gsub("^v", "")
    local major, minor, patch, suffix = raw:match("^(%d+)%.(%d+)%.(%d+)(.*)$")
    if not major then
        return playback_version .. "-mc" .. active_target.mc_version
    end
    local base = major .. "." .. minor .. "." .. patch .. (suffix or "")
    if not base:find("-mc", 1, true) then
        return base .. "-mc" .. active_target.mc_version
    end
    return base
end

-- Resolves targets/matrix.json during `xmake f` before package resolution and target loading.
option("playback_target")
    set_showmenu(false)
    add_deps("target_id", "mc")
    on_check(function (option)
        import("core.base.json")
        import("core.project.config")
        local matrix, entry = resolve_active_target(io, os, path, json, config)
        option:set_value(entry.id)
        config.set("_pb_target_id", entry.id, {force = true})
        config.set("_pb_os", entry.os, {force = true})
        config.set("_pb_levilamina", entry.levilamina, {force = true})
        config.set("_pb_toolchain", entry.toolchain, {force = true})
        config.set("_pb_mod_version", resolve_mod_version(os, matrix.version, entry), {force = true})
    end)
option_end()

local pb_os         = get_config("_pb_os")
local pb_levilamina = get_config("_pb_levilamina")
local pb_toolchain  = get_config("_pb_toolchain")

if pb_levilamina and pb_levilamina ~= "" then
    add_requires("levilamina " .. pb_levilamina, {configs = {target_type = get_config("target_type")}})
    add_requires("levibuildscript")

    add_requires("stduuid")
    add_requires("xxhash")
    add_requires("libzip")
    add_requires("stb 2025.03.14")
    add_requires("snappy")
    if pb_os == "android" then
        add_requires("imgui v1.92.7", {configs = {opengl3 = true}})
    else
        add_requires("imgui v1.92.7", {configs = {dx11 = true, dx12 = true}})
    end
    -- Android builds do not bundle desktop ffmpeg.exe.
    if pb_os == "windows" then
        add_requires("playback-ffmpeg 8.1.2")
    end
end

if is_plat("windows") and not has_config("vs_runtime") then
    set_runtimes("MD")
end

-- Verify target profile files exist and keep root multi-variant tooth.json in sync.
local function sync_and_verify_manifests(io, os, path, json, matrix, active_targets)
    local playback_version = matrix.version
    if not playback_version then
        os.raise("targets/matrix.json missing version")
    end
    for _, entry in ipairs(matrix.targets or {}) do
        local profile_file = path.join(os.projectdir(), entry.profile)
        if not os.isfile(profile_file) then
            os.raise("Missing profile header for " .. entry.id .. ": " .. entry.profile)
        end
    end

    local file = path.join(os.projectdir(), "tooth.json")
    local text = io.readfile(file)
    if not text then
        return
    end
    local synced = text:gsub('("version"%s*:%s*)"[^"]*"', '%1"' .. playback_version .. '"', 1)
    if synced ~= text then
        io.writefile(file, synced)
        print("tooth.json updated to " .. playback_version)
    end
    local decoded = json.decode(synced)
    local variants = {}
    for _, variant in ipairs(decoded.variants or {}) do
        variants[variant.label] = variant
    end
    for _, entry in ipairs(active_targets) do
        local variant = variants[entry.tooth_label]
        local dep = variant and variant.dependencies and variant.dependencies["github.com/LiteLDev/LeviLamina#client"]
        local url = variant and variant.assets and variant.assets[1] and variant.assets[1].urls and variant.assets[1].urls[1] or ""
        if dep ~= entry.tooth_ll_dep or not url:find("/" .. entry.asset_name, 1, true) then
            os.raise(
                "tooth.json variant " .. entry.tooth_label ..
                " must depend on LeviLamina " .. entry.tooth_ll_dep ..
                " and download " .. entry.asset_name
            )
        end
    end
end

local function apply_common_target_flags()
    set_languages("c++20")
    if is_plat("windows") then
        add_defines("NOMINMAX", "UNICODE", "PLAYBACK_PLATFORM_WINDOWS=1")
        set_exceptions("none") -- To avoid conflicts with /EHa.
        add_cxflags("/EHa", "/utf-8", "/W4", "/w44265", "/w44289", "/w44296", "/w45263", "/w44738", "/w45204")
        if pb_toolchain == "clang-cl" then
            add_cxflags(
                "/EHs",
                "-Wno-microsoft-cast",
                "-Wno-invalid-offsetof",
                "-Wno-c++2b-extensions",
                "-Wno-microsoft-include",
                "-Wno-overloaded-virtual",
                "-Wno-ignored-qualifiers",
                "-Wno-missing-field-initializers",
                "-Wno-potentially-evaluated-expression",
                "-Wno-pragma-system-header-outside-header",
                {tools = {"clang_cl"}}
            )
            add_defines("_USE_STD_VECTOR_ALGORITHMS=0")
            set_toolchains("clang-cl")
        elseif pb_toolchain == "msvc" then
            set_toolchains("msvc")
        end
    elseif is_plat("android") then
        add_defines("PLAYBACK_PLATFORM_ANDROID=1")
        add_cxflags("-Wall", "-Wextra", "-Wno-unused-parameter", "-fPIC")
    end
end

local function apply_matrix_defines(target, active_target)
    local active_profile_header = active_target.profile:gsub("^src/", "")
    target:add("defines",
        'PLAYBACK_TARGET_ID="' .. active_target.id .. '"',
        'PLAYBACK_MC_VERSION="' .. active_target.mc_version .. '"',
        'PLAYBACK_ACTIVE_PROFILE_HEADER="' .. active_profile_header .. '"'
    )
    for _, def in ipairs(active_target.extra_defines or {}) do
        target:add("defines", def)
    end
end

local playback_core_files = {
    "src/playback/audio/AudioWaveform.cpp",
    "src/playback/audio/ExportAudioMuxer.cpp",
    "src/playback/audio/ExportAudioWav.cpp",
    "src/playback/audio/ExternalAudioCache.cpp",
    "src/playback/audio/ExternalAudioMixer.cpp",
    "src/playback/audio/ExternalAudioPreview.cpp",
    "src/playback/audio/PreviewAudioState.cpp",
    "src/playback/audio/WavDecode.cpp",
    "src/playback/configuration/ConfigStore.cpp",
    "src/playback/core/action/ActionRegistry.cpp",
    "src/playback/core/exporting/ExportAudioLedger.cpp",
    "src/playback/core/format/AsyncArchiveWriter.cpp",
    "src/playback/core/format/ChunkCacheCodec.cpp",
    "src/playback/core/format/ModDataCodec.cpp",
    "src/playback/core/format/PlaybackArchiveReader.cpp",
    "src/playback/core/format/PlaybackChunkCodec.cpp",
    "src/playback/core/format/PlaybackMeta.cpp",
    "src/playback/core/i18n/I18n.cpp",
    "src/playback/core/io/ReplayPackArchive.cpp",
    "src/playback/core/keyframe/RecordedPlayerView.cpp",
    "src/playback/core/protocol/BedrockWireCodec.cpp",
    "src/playback/core/recording/ConfigurationPacketStore.cpp",
    "src/playback/core/recording/EntityMovementTracker.cpp",
    "src/playback/core/recording/GameRuntimeRecordingBackend.cpp",
    "src/playback/core/recording/LocalViewTracker.cpp",
    "src/playback/core/recording/MemorySoundRecorder.cpp",
    "src/playback/core/recording/ModDataRecorder.cpp",
    "src/playback/core/recording/PassiveWorldCache.cpp",
    "src/playback/core/recording/RecordingEngine.cpp",
    "src/playback/core/recording/RecordingNaming.cpp",
    "src/playback/core/recording/ReplayArchiveExporter.cpp",
    "src/playback/core/replay/DeferredSeekMoveCoalescer.cpp",
    "src/playback/core/replay/EntityVisibilityDiff.cpp",
    "src/playback/core/replay/EntityPoseInterpolation.cpp",
    "src/playback/core/replay/GameRuntimeReplayBackend.cpp",
    "src/playback/core/replay/LegacyReplayLoader.cpp",
    "src/playback/core/replay/ReplayArchiveDispatch.cpp",
    "src/playback/core/replay/ReplayCameraController.cpp",
    "src/playback/core/replay/ReplayChunkSchedule.cpp",
    "src/playback/core/replay/ReplayClock.cpp",
    "src/playback/core/replay/ReplayConfigPacketFilter.cpp",
    "src/playback/core/replay/ReplayDimensionState.cpp",
    "src/playback/core/replay/ReplayEngine.cpp",
    "src/playback/core/replay/ReplayExportTimelineState.cpp",
    "src/playback/core/replay/ReplayEntityRoster.cpp",
    "src/playback/core/replay/ReplayEnvironmentState.cpp",
    "src/playback/core/replay/ReplayEnvironmentObserver.cpp",
    "src/playback/core/replay/WorldEnvironmentApplier.cpp",
    "src/playback/core/replay/ReplayStartGameEnvironment.cpp",
    "src/playback/core/replay/ReplayMemorySoundCache.cpp",
    "src/playback/core/replay/ReplayModDataRouter.cpp",
    "src/playback/core/replay/ReplayPacketPolicy.cpp",
    "src/playback/core/replay/ReplayPacketStreamer.cpp",
    "src/playback/core/replay/ReplayPlaybackClock.cpp",
    "src/playback/core/replay/ReplayScreenPreviewState.cpp",
    "src/playback/core/replay/ReplaySeekDeferralState.cpp",
    "src/playback/core/replay/ReplayWorldLifecycle.cpp",
    "src/playback/core/replay/ReplayWorldSpec.cpp",
    "src/playback/core/replay/SeekFreezeController.cpp",
    "src/playback/core/replay/TerrainChunkInjectionPlan.cpp",
    "src/playback/core/ui/AdaptiveLayoutSolver.cpp",
    "src/playback/core/ui/FloatingPillModel.cpp",
    "src/playback/core/ui/GestureRecognizer.cpp",
    "src/playback/core/ui/InputModeTracker.cpp",
    "src/playback/core/ui/KeyInputRouter.cpp",
    "src/playback/core/ui/PointerOwnership.cpp",
    "src/playback/core/ui/RecordingHudModel.cpp",
    "src/playback/core/ui/SettingsSchema.cpp",
    "src/playback/core/ui/TouchDisambiguator.cpp",
    "src/playback/core/ui/UiFontPlan.cpp",
    "src/playback/integration/CompatApi.cpp",
    "src/playback/integration/ModDataRegistry.cpp",
    "src/playback/io/ReplayLibrary.cpp",
    "src/playback/packet/PacketLifecycle.cpp",
    "src/playback/platform/io/LibzipArchive.cpp",
    "src/playback/platform/io/StbImageCodec.cpp",
    "src/playback/ports/PlatformHost.cpp",
    "src/playback/ports/AudioFileDecoder.cpp",
    "src/playback/ports/GameAudioGainStage.cpp",
    "src/playback/ports/PcmAudioOutput.cpp",
    "src/playback/ports/ProcessIdentity.cpp",
    "src/playback/ports/ProcessRunner.cpp",
    "src/playback/ports/ZipArchive.cpp",
    "src/playback/profiles/ActiveProfile.cpp",
    "src/playback/utils/PathUtils.cpp",
    "src/playback/keyframe/CameraKeyframeChange.cpp",
    "src/playback/keyframe/CameraKeyframeHandler.cpp",
    "src/playback/keyframe/CameraTimelineEvaluator.cpp",
    "src/playback/keyframe/CameraTimelineRegistry.cpp",
    "src/playback/keyframe/FreezeTimelineEvaluator.cpp",
    "src/playback/keyframe/KeyframeTrack.cpp",
    "src/playback/keyframe/SpeedTimelineEvaluator.cpp",
    "src/playback/keyframe/TimelapseTimelineEvaluator.cpp",
    "src/playback/keyframe/TimeOfDayTimelineEvaluator.cpp",
    "src/playback/keyframe/WeatherTimelineEvaluator.cpp",
    "src/playback/state/EditorContext.cpp",
    "src/playback/state/browser/ReplayBrowserViewModel.cpp",
    "src/playback/state/editor/EditorViewModel.cpp",
    "src/playback/state/recording/RecordingViewModel.cpp",
    "src/playback/state/editing/CameraBindingOps.cpp",
    "src/playback/state/editing/ClipOps.cpp",
    "src/playback/state/editing/ProjectSerializer.cpp",
    "src/playback/state/editing/ProjectStore.cpp",
    "src/playback/state/editing/models/SelectionModel.cpp",
    "src/playback/state/editing/commands/AudioCommands.cpp",
    "src/playback/state/editing/commands/CameraCommands.cpp",
    "src/playback/state/editing/commands/ClipCommands.cpp",
    "src/playback/state/editing/commands/CommandFactory.cpp",
    "src/playback/state/editing/commands/CommandStack.cpp",
    "src/playback/state/editing/commands/FreezeCommands.cpp",
    "src/playback/state/editing/commands/MarkerCommands.cpp",
    "src/playback/state/editing/commands/SpeedCommands.cpp",
    "src/playback/state/editing/commands/TimeOfDayCommands.cpp",
    "src/playback/state/editing/commands/TimelapseCommands.cpp",
    "src/playback/state/editing/commands/VisibilityCommands.cpp",
    "src/playback/state/editing/commands/WeatherCommands.cpp",
    "src/playback/exporting/EcoModeJournal.cpp",
    "src/playback/exporting/EncoderCatalog.cpp",
    "src/playback/exporting/EncoderDetection.cpp",
    "src/playback/exporting/ExportCoordinator.cpp",
    "src/playback/exporting/ExportEstimate.cpp",
    "src/playback/exporting/ExportKeyframeApplier.cpp",
    "src/playback/exporting/ExportNaming.cpp",
    "src/playback/exporting/ExportNormalize.cpp",
    "src/playback/exporting/ExportPageModel.cpp",
    "src/playback/exporting/ExportPresets.cpp",
    "src/playback/exporting/ExportSummary.cpp",
    "src/playback/exporting/FfmpegVideoWriter.cpp",
    "src/playback/exporting/FrameWorkerPool.cpp",
    "src/playback/exporting/PngSequenceWriter.cpp",
    "src/playback/exporting/UserExportPresets.cpp",
    "src/playback/editor/ui/panels/StatusBarText.cpp",
    "src/playback/screen/RecordIndicatorState.cpp",
    "src/playback/visuals/FramePixelBufferPool.cpp",
    "src/playback/visuals/PixelSourceExportCapture.cpp",
    "src/playback/visuals/FrameTap.cpp",
    "src/playback/visuals/ReplayHudVisibilityState.cpp",
    "src/playback/visuals/ReplayThumbnail.cpp",
    "src/playback/visuals/ReplayWorldEnvCore.cpp",
    "src/playback/exporting/ExportPlanCompiler.cpp",
    "src/playback/exporting/OfflineRenderBoundary.cpp",
    "src/playback/exporting/ReplayExportDriver.cpp",
    "src/playback/exporting/ReplayExportService.cpp",
    "src/playback/exporting/SoftwareOfflineRender.cpp",
    "src/playback/exporting/TransparentBackground.cpp",
    "src/playback/editor/graphics/ReplayUILayout.cpp",
    "src/playback/editor/input/EditorInputState.cpp",
}

local function add_core_header_deps(target, project)
    local ll_pkg = project.required_package("levilamina")
    if ll_pkg then
        for _, dir in ipairs(ll_pkg:get("sysincludedirs") or {}) do
            if dir:find("nlohmann_json", 1, true) or dir:find("glm", 1, true) then
                target:add("sysincludedirs", dir, {public = true})
            end
        end
    end
end

-- Pure C++20 domain core + active target profile: zero mc/, ll/, Win32, DX, or ImGui dependencies.
target("playback_core")
    set_kind("static")
    apply_common_target_flags()
    add_packages("snappy", "libzip", "stduuid", "xxhash", {public = true})
    add_packages("stb")
    add_includedirs("include", "src", {public = true})
    add_files(table.unpack(playback_core_files))
    on_load(function (target)
        import("core.base.json")
        import("core.project.config")
        import("core.project.project")
        local _, active_target = resolve_active_target(io, os, path, json, config)
        apply_matrix_defines(target, active_target)
        add_core_header_deps(target, project)
    end)

local playback_ui_files = {
    "src/playback/ui/component/Button.cpp",
    "src/playback/ui/component/ListItem.cpp",
    "src/playback/ui/component/Overlay.cpp",
    "src/playback/ui/component/SearchBar.cpp",
    "src/playback/ui/component/Selection.cpp",
    "src/playback/ui/component/Surface.cpp",
    "src/playback/ui/foundation/Context.cpp",
    "src/playback/ui/foundation/Interaction.cpp",
    "src/playback/ui/foundation/Painter.cpp",
    "src/playback/ui/foundation/UiFontLoader.cpp",
    "src/playback/ui/theme/Theme.cpp",
    "src/playback/editor/input/KeyMap.cpp",
}

target("playback_ui")
    set_kind("static")
    apply_common_target_flags()
    add_deps("playback_core")
    add_packages("imgui", {public = true})
    add_includedirs("include", "src", {public = true})
    add_files(table.unpack(playback_ui_files))
    on_load(function (target)
        import("core.base.json")
        import("core.project.config")
        local _, active_target = resolve_active_target(io, os, path, json, config)
        apply_matrix_defines(target, active_target)
    end)

target("playback")
    add_rules("@levibuildscript/linkrule")
    add_rules("@levibuildscript/modpacker", {
        modVersion = get_config("_pb_mod_version") or ""
    })
    add_deps("playback_core")
    add_deps("playback_ui")
    apply_common_target_flags()
    add_packages("levilamina")
    add_packages("stduuid")
    add_packages("xxhash")
    add_packages("libzip")
    add_packages("stb")
    add_packages("imgui")
    add_packages("snappy")
    if is_plat("windows") then
        add_syslinks("d3d11", "d3d12", "dxgi", "dcomp", "d3dcompiler", "ole32", "shell32", "gdi32", "winmm")
    elseif is_plat("android") then
        add_syslinks("log", "android", "EGL", "GLESv3", "mediandk", "aaudio")
    end
    set_kind("shared")
    if is_mode("debug") then
        add_defines("DEBUG")
    end
    add_headerfiles("include/**.h", "src/**.h")
    add_files("src/**.cpp")
    remove_files(table.unpack(playback_core_files))
    remove_files(table.unpack(playback_ui_files))
    remove_files("src/playback/ui/gallery/**.cpp")
    if pb_os == "android" then
        remove_files("src/playback/platform/windows/**.cpp")
        -- Windows-only D3D/Win32 hook and desktop FFmpeg/media TUs; replaced by
        -- src/playback/platform/android/ + cross-platform abstractions in Phase 4 implementation.
        local windows_only_files = {
            "src/playback/exporting/OfflineRenderTimeHooks.cpp",
            "src/playback/exporting/OfflineRenderPlatformPort.cpp",
            "src/playback/exporting/ExportDriverPlatformPort.cpp",
            "src/playback/visuals/ReplayContainerKeepOpenHook.cpp",
            "src/playback/editor/input/EditorInput.cpp",
        }
        remove_files(table.unpack(windows_only_files))
    else
        remove_files("src/playback/platform/android/**.cpp")
    end
    add_includedirs("include", "src")
    set_symbols("debug")
    on_load(function (target)
        import("core.base.json")
        import("core.project.config")
        local matrix, active_target, active_targets = resolve_active_target(io, os, path, json, config)
        sync_and_verify_manifests(io, os, path, json, matrix, active_targets)
        apply_matrix_defines(target, active_target)
    end)
    after_build(function (target)
        import("utils.archive")
        import("core.base.json")
        import("core.project.config")
        import("core.project.project")

        local _, active_target = resolve_active_target(io, os, path, json, config)

        local output_dir = path.join(os.projectdir(), "bin", target:name())
        os.mkdir(output_dir)
        os.cp(path.join(os.projectdir(), "LICENSE"), output_dir)
        os.cp(path.join(os.projectdir(), "THIRD_PARTY_NOTICES.md"), output_dir)

        local license_source = path.join(os.projectdir(), "licenses")
        local license_dir = path.join(output_dir, "licenses")
        os.tryrm(license_dir)
        os.cp(license_source, license_dir)

        local lang_source = path.join(os.projectdir(), "src", "lang")
        local lang_dir = path.join(output_dir, "lang")
        os.tryrm(lang_dir)
        os.cp(lang_source, lang_dir)

        local font_source = path.join(os.projectdir(), "assets", "fonts", "lucide.ttf")
        local font_dir    = path.join(output_dir, "fonts")
        assert(os.isfile(font_source), "icon font asset was not found")
        os.tryrm(font_dir)
        os.mkdir(font_dir)
        os.cp(font_source, font_dir)

        if active_target.os == "windows" then
            local ffmpeg_package = assert(
                project.required_package("playback-ffmpeg"),
                "FFmpeg package was not resolved"
            )
            local ffmpeg_source  = path.join(ffmpeg_package:installdir(), "bin", "ffmpeg.exe")
            local tools_dir      = path.join(output_dir, "tools")
            assert(os.isfile(ffmpeg_source), "bundled ffmpeg executable was not found")
            os.mkdir(tools_dir)
            os.cp(ffmpeg_source, path.join(tools_dir, "ffmpeg.exe"))
        end

        local resource_dir = path.join(os.projectdir(), "resources")
        if os.isdir(resource_dir) then
            local installed_pack = path.join(output_dir, "resource_packs", target:name() .. "-ui")
            local mcpack         = path.join(os.projectdir(), "bin", target:name() .. "-ui.mcpack")
            local mcpack_zip     = mcpack .. ".zip"
            assert(os.isfile(path.join(resource_dir, "manifest.json")), "resource pack manifest.json was not found")
            assert(
                os.isfile(path.join(resource_dir, "ui", "start_screen.json")),
                "main-menu button resource was not found"
            )
            os.tryrm(installed_pack)
            os.cp(resource_dir, installed_pack)
            os.tryrm(mcpack)
            os.tryrm(mcpack_zip)
            archive.archive(mcpack_zip, "*", {
                curdir = resource_dir,
                recurse = true
            })
            os.mv(mcpack_zip, mcpack)
            cprint("${bright green}[Playback]: ${reset}Main-menu button resource pack installed to " .. installed_pack)
            cprint("${bright green}[Playback]: ${reset}Standalone UI resource pack generated to " .. mcpack)
        end

        if active_target.os == "windows" then
            import("lib.detect.find_tool")
            local script_path  = path.join(os.projectdir(), "scripts", "check_symbols.py")
            local buildir      = path.absolute(config.builddir())
            local profile_path = path.join(os.projectdir(), active_target.profile)
            local py_tool      = find_tool("py")
            if py_tool then
                os.execv(py_tool.program, {"-3", script_path, "--build-dir", buildir, "--profile", profile_path})
            else
                local python_tool = assert(
                    find_tool("python3") or find_tool("python"),
                    "Python interpreter was not found for scripts/check_symbols.py"
                )
                os.execv(python_tool.program, {script_path, "--build-dir", buildir, "--profile", profile_path})
            end
        end
    end)

local playback_unit_test_files = {
    "tests/unit/audio/preview_audio_test.cpp",
    "tests/unit/audio/wav_decode_test.cpp",
    "tests/unit/core/action_registry_test.cpp",
    "tests/unit/core/adaptive_ui_core_test.cpp",
    "tests/unit/core/audio_and_visuals_state_test.cpp",
    "tests/unit/core/byte_buffer_test.cpp",
    "tests/unit/core/camera_basis_math_test.cpp",
    "tests/unit/core/camera_projection_queue_test.cpp",
    "tests/unit/core/compat_api_test.cpp",
    "tests/unit/core/configuration_packet_store_test.cpp",
    "tests/unit/core/entity_pose_interpolation_test.cpp",
    "tests/unit/core/export_audio_ledger_test.cpp",
    "tests/unit/core/format_codec_test.cpp",
    "tests/unit/core/game_runtime_replay_support_test.cpp",
    "tests/unit/core/hud_and_overlay_policy_test.cpp",
    "tests/unit/core/input_routing_test.cpp",
    "tests/unit/core/offline_tick_gate_test.cpp",
    "tests/unit/core/protocol_codec_test.cpp",
    "tests/unit/core/recorded_player_view_test.cpp",
    "tests/unit/core/recording_components_test.cpp",
    "tests/unit/core/replay_snapshot_pose_test.cpp",
    "tests/unit/core/replay_components_test.cpp",
    "tests/unit/core/replay_engine_core_test.cpp",
    "tests/unit/core/replay_engine_export_test.cpp",
    "tests/unit/core/replay_export_timeline_state_test.cpp",
    "tests/unit/core/game_runtime_replay_backend_dimension_test.cpp",
    "tests/unit/core/replay_environment_state_test.cpp",
    "tests/unit/core/replay_environment_apply_test.cpp",
    "tests/unit/core/world_environment_applier_test.cpp",
    "tests/unit/core/replay_environment_observer_test.cpp",
    "tests/unit/core/replay_pack_archive_test.cpp",
    "tests/unit/core/replay_packet_isolation_test.cpp",
    "tests/unit/core/replay_packet_policy_test.cpp",
    "tests/unit/core/replay_start_game_environment_test.cpp",
    "tests/unit/core/replay_playback_clock_test.cpp",
    "tests/unit/core/replay_seek_deferral_state_test.cpp",
    "tests/unit/core/seek_freeze_controller_test.cpp",
    "tests/unit/core/terrain_chunk_injection_plan_test.cpp",
    "tests/unit/core/touch_and_input_core_test.cpp",
    "tests/unit/core/ui_font_plan_test.cpp",
    "tests/unit/editor/editor_presentation_helpers_test.cpp",
    "tests/unit/editor/rotation_commit_test.cpp",
    "tests/unit/editor/subject_label_test.cpp",
    "tests/unit/exporting/export_coordinator_test.cpp",
    "tests/unit/exporting/export_keyframe_applier_test.cpp",
    "tests/unit/exporting/export_core_runtime_test.cpp",
    "tests/unit/exporting/export_drag_scroll_test.cpp",
    "tests/unit/exporting/export_page_model_test.cpp",
    "tests/unit/exporting/export_pause_and_transparency_test.cpp",
    "tests/unit/exporting/export_pipeline_config_test.cpp",
    "tests/unit/exporting/frame_writer_contract_test.cpp",
    "tests/unit/exporting/offline_render_boundary_fault_test.cpp",
    "tests/unit/exporting/offline_render_boundary_test.cpp",
    "tests/unit/exporting/replay_export_driver_test.cpp",
    "tests/unit/exporting/replay_export_service_test.cpp",
    "tests/unit/exporting/software_offline_render_test.cpp",
    "tests/unit/keyframe/keyframe_evaluators_test.cpp",
    "tests/unit/keyframe/third_person_pull_back_test.cpp",
    "tests/unit/ports/replay_session_defaults_test.cpp",
    "tests/unit/state/editing_commands_test.cpp",
    "tests/unit/state/editor_view_model_test.cpp",
    "tests/unit/state/recording_view_model_test.cpp",
    "tests/unit/state/replay_browser_view_model_test.cpp",
    "tests/unit/state/state_primitives_test.cpp",
    "tests/unit/visuals/pixel_source_export_capture_test.cpp",
    "tests/unit/visuals/replay_hud_game_type_test.cpp",
    "tests/unit/visuals/thumbnail_cache_and_capture_test.cpp",
}

local playback_integration_test_files = {
    "tests/integration/archive_roundtrip_test.cpp",
    "tests/integration/async_archive_writer_test.cpp",
    "tests/integration/audio_export_wav_test.cpp",
    "tests/integration/contracts/platform_host_contract_test.cpp",
    "tests/integration/contracts/preferences_store_contract_test.cpp",
    "tests/integration/contracts/zip_archive_contract_test.cpp",
    "tests/integration/legacy_replay_loader_test.cpp",
    "tests/integration/project_persistence_test.cpp",
    "tests/integration/png_sequence_writer_test.cpp",
    "tests/integration/process_export_core_test.cpp",
    "tests/integration/recording_engine_test.cpp",
    "tests/integration/replay_engine_test.cpp",
    "tests/integration/replay_environment_backend_test.cpp",
    "tests/integration/replay_library_test.cpp",
}

target("playback_unit_tests")
    set_default(false)
    set_kind("binary")
    apply_common_target_flags()
    add_deps("playback_core")
    add_packages("snappy", "libzip", "stduuid", "xxhash")
    add_includedirs("include", "src", "tests")
    add_files("tests/testing/test_main.cpp", "tests/testing/playback_archive_writer.cpp")
    add_files(table.unpack(playback_unit_test_files))
    on_load(function (target)
        import("core.base.json")
        import("core.project.config")
        local _, active_target = resolve_active_target(io, os, path, json, config)
        apply_matrix_defines(target, active_target)
    end)

target("playback_integration_tests")
    set_default(false)
    set_kind("binary")
    apply_common_target_flags()
    add_deps("playback_core")
    add_packages("snappy", "libzip", "stduuid", "xxhash")
    add_includedirs("include", "src", "tests")
    add_files("tests/testing/test_main.cpp", "tests/testing/playback_archive_writer.cpp")
    add_files(table.unpack(playback_integration_test_files))
    if is_plat("windows") then
        add_files("tests/platform/windows/downsample_shader_test.cpp")
        add_syslinks("d3d11", "d3dcompiler")
    end
    on_load(function (target)
        import("core.base.json")
        import("core.project.config")
        local _, active_target = resolve_active_target(io, os, path, json, config)
        apply_matrix_defines(target, active_target)
    end)

if is_plat("windows") then
target("ui-preview")
    set_default(false)
    set_kind("binary")
    set_rundir("$(projectdir)")
    apply_common_target_flags()
    add_deps("playback_core")
    add_deps("playback_ui")
    add_packages("imgui", "stb")
    add_includedirs("include", "src")
    add_syslinks("d3d11", "dxgi", "user32", "gdi32")
    add_files(
        "src/playback/app/PlaybackUiHost.cpp",
        "src/playback/ui/gallery/ComponentGallery.cpp",
        "src/playback/editor/ui/**.cpp",
        "src/playback/screen/RecordDialogs.cpp",
        "src/playback/screen/select_replay/SelectReplayScreen.cpp",
        "src/playback/editor/graphics/ReplayUILayout.cpp",
        "src/playback/state/EditorLayoutStore.cpp",
        "src/playback/exporting/ExportPlanCompiler.cpp",
        "src/playback/exporting/TransparentBackground.cpp",
        "src/playback/utils/ShellUtils.cpp",
        "tools/ui_preview/UiPreviewStubs.cpp",
        "tools/ui_preview/main.cpp"
    )
    remove_files("src/playback/editor/ui/panels/StatusBarText.cpp")
    on_load(function (target)
        import("core.base.json")
        import("core.project.config")
        local _, active_target = resolve_active_target(io, os, path, json, config)
        apply_matrix_defines(target, active_target)
        local repo_root = os.projectdir():gsub("\\", "/")
        target:add("defines", 'PLAYBACK_UI_PREVIEW_REPO_ROOT="' .. repo_root .. '"')
    end)
end
