add_rules("mode.debug", "mode.release")

add_repositories("levimc-repo https://github.com/LiteLDev/xmake-repo.git")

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

add_requires("levilamina >=26.60.10 <26.61.0", {configs = {target_type = get_config("target_type")}})

add_requires("levibuildscript")

add_requires("stduuid")
add_requires("xxhash")
add_requires("openssl")
add_requires("libzip")
add_requires("imgui v1.92.7", {configs = {dx11 = true, dx12 = true}})
add_requires("playback-ffmpeg 8.1.2")

if not has_config("vs_runtime") then
    set_runtimes("MD")
end

local get_version = function(os)
    local version_override      = os.getenv("PLAYBACK_VERSION")
    local has_version_override = version_override and version_override:match("%S") ~= nil
    local tag                   = has_version_override and version_override or os.iorun("git describe --tags --abbrev=0 --always")
    tag                         = (tag or ""):gsub("^%s+", ""):gsub("%s+$", "")

    local major, minor, patch, suffix = tag:match("^v?(%d+)%.(%d+)%.(%d+)(.*)$")
    if not major then
        local ci = os.getenv("CI")
        if has_version_override or ci == "true" or ci == "1" then
            os.raise("Unable to parse Playback version tag: " .. (tag ~= "" and tag or "<empty>"))
        end
        print("Failed to parse version tag, using 0.0.0")
        return "0.0.0"
    end

    if suffix ~= "" then return major .. "." .. minor .. "." .. patch .. suffix end
    return major .. "." .. minor .. "." .. patch
end

target("playback")
    add_rules("@levibuildscript/linkrule")
    if is_plat("windows") then
        add_defines("NOMINMAX", "UNICODE")
        set_exceptions("none") -- To avoid conflicts with /EHa.
        add_cxflags( "/EHa", "/utf-8", "/W4", "/w44265", "/w44289", "/w44296", "/w45263", "/w44738", "/w45204")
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
        set_toolchains("clang-cl")
    end
    add_packages("levilamina")
    add_packages("stduuid")
    add_packages("xxhash")
    add_packages("openssl")
    add_packages("libzip")
    add_packages("imgui")
    add_syslinks("d3d11", "d3d12", "dxgi", "dcomp", "d3dcompiler", "windowscodecs", "ole32", "comdlg32", "shell32", "gdi32", "winmm")
    set_kind("shared")
    set_languages("c++20")
    if is_mode("debug") then
        add_defines("DEBUG")
    end
    add_headerfiles("include/**.h", "src/**.h")
    add_files("src/**.cpp")
    add_includedirs("include", "src")
    set_symbols("debug")
    on_load(function (target)
        target:add("rules", "@levibuildscript/modpacker", {
            modVersion = get_version(os),
        })
    end)
    after_build(function (target)
        import("utils.archive")
        import("core.project.project")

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

        local ffmpeg_package = assert(
            project.required_package("playback-ffmpeg"),
            "FFmpeg package was not resolved"
        )
        local ffmpeg_source  = path.join(ffmpeg_package:installdir(), "bin", "ffmpeg.exe")
        local tools_dir      = path.join(output_dir, "tools")
        assert(os.isfile(ffmpeg_source), "bundled ffmpeg executable was not found")
        os.mkdir(tools_dir)
        os.cp(ffmpeg_source, path.join(tools_dir, "ffmpeg.exe"))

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
    end)

target("editor-unit-tests")
    set_default(false)
    set_kind("binary")
    set_languages("c++20")
    add_cxflags("/utf-8")
    add_includedirs("tests/stubs", "src", "include")
    add_syslinks("d3d11", "d3dcompiler")
    on_load(function (target)
        import("core.project.project")
        local ll_pkg = project.required_package("levilamina")
        if ll_pkg then
            for _, dir in ipairs(ll_pkg:get("sysincludedirs") or {}) do
                if dir:find("nlohmann_json", 1, true) or dir:find("glm", 1, true) then
                    target:add("sysincludedirs", dir)
                end
            end
        end
    end)
    add_files(
        "tests/editor/CompatP2Tests.cpp",
        "tests/editor/CompositionGuideTests.cpp",
        "tests/editor/DownsampleShaderTests.cpp",
        "tests/editor/EditorCommandsAndNavTests.cpp",
        "tests/editor/EntityMenuTests.cpp",
        "tests/editor/ExportEncoderTests.cpp",
        "tests/editor/ExportPresetTests.cpp",
        "tests/editor/ExportPageModelTests.cpp",
        "tests/editor/ExportPauseTests.cpp",
        "tests/editor/ReplayReloadStateTests.cpp",
        "tests/editor/TimeOfDayTests.cpp",
        "src/playback/integration/ModDataCodec.cpp",
        "src/playback/integration/ModDataRegistry.cpp",
        "tests/editor/SceneVisibilityTests.cpp",
        "tests/editor/StatusBarTextTests.cpp",
        "tests/editor/TransparentExportTests.cpp",
        "tests/editor/TimelineToolbarLayoutTests.cpp",
        "tests/editor/TextWrapTests.cpp",
        "src/playback/editor/ui/panels/StatusBarText.cpp",
        "src/playback/exporting/EncoderCatalog.cpp",
        "src/playback/exporting/ExportEstimate.cpp",
        "src/playback/exporting/ExportNaming.cpp",
        "src/playback/exporting/ExportNormalize.cpp",
        "src/playback/exporting/ExportPageModel.cpp",
        "src/playback/exporting/ExportPresets.cpp",
        "src/playback/exporting/ExportSummary.cpp",
        "src/playback/keyframe/CameraKeyframeChange.cpp",
        "src/playback/keyframe/CameraKeyframeHandler.cpp",
        "src/playback/keyframe/CameraTimelineEvaluator.cpp",
        "src/playback/keyframe/KeyframeTrack.cpp",
        "src/playback/keyframe/SpeedTimelineEvaluator.cpp",
        "src/playback/keyframe/TimelapseTimelineEvaluator.cpp",
        "src/playback/keyframe/TimeOfDayTimelineEvaluator.cpp",
        "src/playback/keyframe/WeatherTimelineEvaluator.cpp",
        "src/playback/state/editing/commands/AudioCommands.cpp",
        "src/playback/state/editing/commands/CameraCommands.cpp",
        "src/playback/state/editing/commands/ClipCommands.cpp",
        "src/playback/state/editing/commands/CommandFactory.cpp",
        "src/playback/state/editing/commands/CommandStack.cpp",
        "src/playback/state/editing/commands/FreezeCommands.cpp",
        "src/playback/state/editing/commands/MarkerCommands.cpp",
        "src/playback/state/editing/commands/SpeedCommands.cpp",
        "src/playback/state/editing/commands/TimelapseCommands.cpp",
        "src/playback/state/editing/commands/TimeOfDayCommands.cpp",
        "src/playback/state/editing/commands/VisibilityCommands.cpp",
        "src/playback/state/editing/commands/WeatherCommands.cpp",
        "src/playback/state/editing/CameraBindingOps.cpp",
        "src/playback/state/editing/ClipOps.cpp",
        "src/playback/state/editing/ProjectSerializer.cpp",
        "src/playback/state/editing/models/SelectionModel.cpp"
    )
