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

package("playback-ffmpeg")
    set_kind("binary")
    set_base("ffmpeg")
    add_urls("https://ffmpeg.org/releases/ffmpeg-$(version).tar.bz2")
    add_versions("7.1", "fd59e6160476095082e94150ada5a6032d7dcc282fe38ce682a00c18e7820528")
    on_load(function (package)
        package:add("deps", "nasm")
        if package:config("libx264") then
            package:add("deps", "x264")
        end
        package:add("deps", "msys2", {configs = {msystem = "MINGW64", base_devel = true}})
    end)
    on_install("@windows", function (package)
        local msys2      = assert(package:dep("msys2"), "MSYS2 dependency was not resolved")
        local msys2_base = assert(msys2:dep("msys2-base"), "MSYS2 base dependency was not resolved")
        local bash        = path.join(msys2_base:installdir("usr", "bin"), "bash.exe")
        os.vrunv(bash, {
            "-leo",
            "pipefail",
            "-c",
            "pacman --noconfirm -S --needed --overwrite '*' make mingw-w64-ucrt-x86_64-uchardet " ..
                "mingw-w64-ucrt-x86_64-iconv mingw-w64-ucrt-x86_64-pkgconf"
        })
        os.addenv("PATH", msys2_base:installdir("ucrt64", "bin"))
        package:base():script("install")(package)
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
    add_requires("openssl")
    add_requires("libzip")
    add_requires("stb 2025.03.14")
    if pb_os == "android" then
        add_requires("imgui v1.92.7", {configs = {opengl3 = true}})
    else
        add_requires("imgui v1.92.7", {configs = {dx11 = true, dx12 = true}})
    end
    -- Android builds do not bundle desktop ffmpeg.exe.
    if pb_os == "windows" then
        add_requires("playback-ffmpeg 7.1", {
            configs = {
                shared = false,
                gpl = true,
                ffmpeg = true,
                ffprobe = false,
                ffplay = false,
                libx264 = true,
            }
        })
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
    "src/playback/core/format/ModDataCodec.cpp",
    "src/playback/core/i18n/I18n.cpp",
    "src/playback/core/ui/GestureRecognizer.cpp",
    "src/playback/core/ui/InputModeTracker.cpp",
    "src/playback/core/ui/SettingsSchema.cpp",
    "src/playback/integration/ModDataRegistry.cpp",
    "src/playback/ports/PlatformHost.cpp",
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
    "src/playback/state/editing/commands/WeatherCommands.cpp",
}

local function add_nlohmann_json_headers(target, project)
    local ll_pkg = project.required_package("levilamina")
    if ll_pkg then
        for _, dir in ipairs(ll_pkg:get("sysincludedirs") or {}) do
            if dir:find("nlohmann_json", 1, true) then
                target:add("sysincludedirs", dir, {public = true})
            end
        end
    end
end

-- Pure C++20 domain core + active target profile: zero mc/, ll/, Win32, DX, or ImGui dependencies.
target("playback_core")
    set_kind("static")
    apply_common_target_flags()
    add_includedirs("include", "src", {public = true})
    add_files(table.unpack(playback_core_files))
    on_load(function (target)
        import("core.base.json")
        import("core.project.config")
        import("core.project.project")
        local _, active_target = resolve_active_target(io, os, path, json, config)
        apply_matrix_defines(target, active_target)
        add_nlohmann_json_headers(target, project)
    end)

target("playback")
    add_rules("@levibuildscript/linkrule")
    add_rules("@levibuildscript/modpacker", {
        modVersion = get_config("_pb_mod_version") or ""
    })
    add_deps("playback_core")
    apply_common_target_flags()
    add_packages("levilamina")
    add_packages("stduuid")
    add_packages("xxhash")
    add_packages("openssl")
    add_packages("libzip")
    add_packages("stb")
    add_packages("imgui")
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
    if pb_os == "android" then
        remove_files("src/playback/platform/windows/**.cpp")
        -- Windows-only D3D/Win32 hook and desktop FFmpeg/media TUs; replaced by
        -- src/playback/platform/android/ + cross-platform abstractions in Phase 4 implementation.
        local windows_only_files = {
            "src/playback/exporting/OfflineRenderTimeHooks.cpp",
            "src/playback/exporting/FfmpegVideoWriter.cpp",
            "src/playback/audio/ExportAudioMuxer.cpp",
            "src/playback/audio/ExternalAudioCache.cpp",
            "src/playback/audio/ExternalAudioPreview.cpp",
            "src/playback/exporting/EcoModeJournal.cpp",
            "src/playback/visuals/ReplayContainerKeepOpenHook.cpp",
            "src/playback/editor/input/EditorInput.cpp",
            "src/playback/editor/input/KeyMap.cpp",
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

target("editor-unit-tests")
    set_default(false)
    set_kind("binary")
    apply_common_target_flags()
    add_deps("playback_core")
    add_includedirs("include")
    add_files(
        "tests/core/CoreByteBufferTests.cpp",
        "tests/core/CoreI18nAndPathTests.cpp",
        "tests/core/CorePlatformHostTests.cpp",
        "tests/core/CoreProfileTests.cpp",
        "tests/editor/CompatP2Tests.cpp",
        "tests/editor/EditorCommandsAndNavTests.cpp",
        "tests/editor/TimeOfDayTests.cpp"
    )
    on_load(function (target)
        import("core.base.json")
        import("core.project.config")
        local _, active_target = resolve_active_target(io, os, path, json, config)
        apply_matrix_defines(target, active_target)
    end)
