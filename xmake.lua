add_rules("mode.debug", "mode.release")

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

local function load_sources(os, path, json)
    local sources_path = path.join(os.projectdir(), "targets", "sources.json")
    local sources = json.loadfile(sources_path)
    if type(sources) ~= "table" or not sources.schema or type(sources.core_platform) ~= "table"
        or type(sources.mod) ~= "table" or type(sources.tests) ~= "table" then
        os.raise("Missing or malformed Playback source manifest: " .. sources_path)
    end
    local function check_list(name, list)
        if type(list) ~= "table" then
            os.raise("Expected source list '" .. name .. "' in " .. sources_path)
        end
        for i, file in pairs(list) do
            if type(i) ~= "number" or type(file) ~= "string" or file == "" then
                os.raise("Invalid source in '" .. name .. "' in " .. sources_path)
            end
        end
    end
    for _, name in ipairs({"core", "ui", "editor_ui", "ui_gallery"}) do
        check_list(name, sources[name])
    end
    for _, name in ipairs({"windows", "android"}) do
        check_list("core_platform." .. name, sources.core_platform[name])
    end
    for _, name in ipairs({"shared", "windows", "android"}) do
        check_list("mod." .. name, sources.mod[name])
    end
    for _, name in ipairs({"support", "unit_shared_sources", "unit", "contract", "integration", "windows_integration", "android_unit"}) do
        check_list("tests." .. name, sources.tests[name])
    end
    for i, file in ipairs(sources.tests.support) do
        sources.tests.support[i] = path.join(os.projectdir(), file)
    end
    return sources
end

local function register_anchor_verify()
    target("android_anchor_verify")
        set_default(false)
        set_kind("binary")
        set_languages("c++20")
        if is_plat("windows") then
            add_cxflags("/utf-8", {tools = {"cl", "clang_cl"}})
        end
        add_includedirs("include", "src")
        add_defines("PLAYBACK_OFFLINE_ELF_LOADER")
        add_files("tools/android_anchor_verify/main.cpp")
        on_load(function (target)
            import("core.base.json")
            local sources = load_sources(os, path, json)
            for _, file in ipairs(sources.mod.android) do
                if file:find("src/playback/platform/android/mc/anchors/", 1, true) == 1 then
                    target:add("files", file)
                end
            end
        end)
    target_end()
end

-- Host-only builds do not need a game profile or its packages.
if is_plat("linux") or os.getenv("PLAYBACK_ANCHOR_VERIFY_ONLY") == "1" then
    register_anchor_verify()
    return
end

add_repositories("levimc-repo https://github.com/LiteLDev/xmake-repo.git")

local function add_source_list(target, list)
    for _, f in ipairs(list or {}) do
        target:add("files", f)
    end
end

local function validate_target_platform(entry, config)
    local prefix = "Playback target " .. entry.id .. ": "
    if entry.os ~= "windows" and entry.os ~= "android" then
        return prefix .. "unsupported matrix OS: " .. tostring(entry.os)
    end
    if type(entry.arch) ~= "string" or entry.arch == "" then
        return prefix .. "missing matrix architecture"
    end
    local plat = config.get("plat")
    local arch = config.get("arch")
    if plat and plat ~= "" and plat ~= entry.os then
        return prefix .. "expected plat=" .. entry.os .. ", got " .. plat
    end
    local android_arm64_alias = entry.os == "android" and entry.arch == "arm64" and arch == "arm64-v8a"
    if arch and arch ~= "" and arch ~= entry.arch and not android_arm64_alias then
        return prefix .. "expected arch=" .. entry.arch .. ", got " .. arch
    end
end

local function resolve_active_target(io, os, path, json, config)
    local matrix, targets_by_id, active_targets = load_matrix(io, os, path, json)
    local selected_id = config.get("target_id")
    if not selected_id or selected_id == "" then
        local android = config.get("plat") == "android"
        local mc_shorthand = config.get("mc")
        if mc_shorthand and mc_shorthand ~= "" then
            selected_id = (android and "android-arm64-" or "win-x64-") .. mc_shorthand
        elseif android then
            selected_id = matrix.default_android_target
            if not selected_id or selected_id == "" then
                for _, entry in ipairs(matrix.targets) do
                    if entry.os == "android" then
                        selected_id = entry.id
                    end
                end
            end
        else
            selected_id = matrix.default_pr_target
        end
    end
    local entry = targets_by_id[selected_id]
    if not entry then
        os.raise("Unknown Playback target_id: " .. tostring(selected_id))
    end
    local platform_error = validate_target_platform(entry, config)
    if platform_error then
        os.raise(platform_error)
    end
    return matrix, entry, active_targets
end

-- Self-contained GPL FFmpeg shared libraries (5 libav* DLLs + MSVC .lib import libs)
-- built with the MSYS2 UCRT64 GCC toolchain.
-- Codec libraries come from MSYS2 static packages because x265, libvpl and svt-av1 are
-- C/C++ GCC builds that cannot be linked by an MSVC-built FFmpeg.
package("playback-ffmpeg")
    set_kind("library")
    set_homepage("https://www.ffmpeg.org")
    set_license("GPL-3.0")
    add_urls("https://ffmpeg.org/releases/ffmpeg-$(version).tar.bz2", {alias = "home"})
    add_urls("https://github.com/FFmpeg/FFmpeg/archive/n$(version).zip", {alias = "github"})
    add_versions("home:8.1.2", "b4925bd4411e654ad3884bc8da1860b0d860bd64a95a17220de48cfcd5f0a859")
    add_versions("github:8.1.2", "c6660eee2507ef9644c7dff3b91df97cdc89332effedfbd19d1819291fd820b4")
    add_configs("codecs", {description = "Bundled encoder set (bump to force a rebuild).", default = "x264-x265-svtav1-vpx-nvenc-amf-qsv-shared-2", type = "string"})
    add_deps("msys2", {configs = {msystem = "UCRT64", base_devel = true}})
    add_links("avformat", "avcodec", "swscale", "swresample", "avutil")
    on_install("@windows", function (package)
        import("core.tool.toolchain")
        import("lib.detect.find_tool")

        local msys2      = assert(package:dep("msys2"), "MSYS2 dependency was not resolved")
        local msys2_base = assert(msys2:dep("msys2-base"), "MSYS2 base dependency was not resolved")
        local bash       = path.join(msys2_base:installdir("usr", "bin"), "bash.exe")
        local envs       = {MSYSTEM = "UCRT64", CHERE_INVOKING = "1", MSYS2_PATH_TYPE = "minimal"}
        local function run(script)
            os.vrunv(bash, {"-leo", "pipefail", "-c", script}, {envs = envs})
        end

        local mingw_packages = {
            "libx264", "x265", "svt-av1", "libvpx", "ffnvcodec-headers", "amf-headers", "libvpl", "zlib", "nasm",
            "pkgconf", "gcc"
        }
        for i, name in ipairs(mingw_packages) do
            mingw_packages[i] = "mingw-w64-ucrt-x86_64-" .. name
        end
        run("pacman --noconfirm -S --needed make diffutils " .. table.concat(mingw_packages, " "))

        local install_prefix_u = "$(cygpath -u '" .. path.unix(package:installdir()) .. "')"
        local configs = {
            "--prefix=\"" .. install_prefix_u .. "\"",
            "--target-os=mingw64",
            "--arch=x86_64",
            "--pkg-config=pkg-config",
            "--pkg-config-flags=--static",
            "--extra-ldflags=\"-L$PWD/static-libs -static-libgcc -static-libstdc++ -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic\"",
            "--extra-libs=\"-lstdc++ -lwinpthread\"",
            "--enable-shared",
            "--disable-static",
            "--disable-programs",
            "--disable-doc",
            "--disable-debug",
            "--disable-avdevice",
            "--disable-avfilter",
            "--disable-autodetect",
            "--disable-network",
            "--disable-everything",
            "--enable-protocol=file",
            -- Export encoders (EncoderCatalog.cpp), the audio mux (ExportAudioMuxer.cpp) and the WAV sidecar.
            "--enable-encoder=libx264,libx265,libsvtav1,libvpx_vp9,prores_ks,gif,png",
            "--enable-encoder=h264_nvenc,hevc_nvenc,av1_nvenc,h264_amf,hevc_amf,av1_amf",
            "--enable-encoder=h264_qsv,hevc_qsv,av1_qsv,h264_mf,hevc_mf",
            "--enable-encoder=aac,opus,flac,pcm_s16le,pcm_f32le",
            "--enable-muxer=mp4,mov,matroska,webm,gif,wav",
            -- Imported audio (ExternalAudioCache.cpp: wav, mp3, ogg, flac, m4a, aac, opus) and the mod's own
            -- exports, so audio can be muxed into them and frames can be extracted.
            "--enable-demuxer=wav,mov,matroska,mp3,ogg,flac,aac,gif",
            "--enable-decoder=h264,hevc,av1,vp9,prores,gif,png",
            "--enable-decoder=aac,mp3,mp3float,vorbis,opus,flac,alac,adpcm_ms,adpcm_ima_wav,pcm_alaw,pcm_mulaw",
            "--enable-decoder=pcm_u8,pcm_s16le,pcm_s24le,pcm_s32le,pcm_f32le,pcm_f64le",
            "--enable-parser=h264,hevc,av1,vp9,png,gif,aac,mpegaudio,flac,opus,vorbis",
            "--enable-bsf=h264_mp4toannexb,hevc_mp4toannexb,vp9_superframe,av1_frame_split,extract_extradata",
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
        -- Isolate static .a archives in $PWD/static-libs so MinGW ld never binds .dll.a import stubs.
        -- x265.pc lists -lgcc_s and -lgcc. The first breaks the static link; the second links libgcc's
        -- __main ahead of the CRT's, so C++ static constructors run twice and libvpl crashes at startup.
        run("mkdir -p static-libs pkgconfig && " ..
            "cp -f /ucrt64/lib/libx264.a /ucrt64/lib/libx265.a /ucrt64/lib/libSvtAv1Enc.a " ..
            "/ucrt64/lib/libvpx.a /ucrt64/lib/libvpl.a /ucrt64/lib/libz.a " ..
            "/ucrt64/lib/libwinpthread.a /ucrt64/lib/libpthread.a /ucrt64/lib/libstdc++.a static-libs/ && " ..
            "sed -E 's/-lgcc(_s)?\\b//g' /ucrt64/lib/pkgconfig/x265.pc > pkgconfig/x265.pc && " ..
            "export PKG_CONFIG_PATH=\"$PWD/pkgconfig\" && ./configure " .. table.concat(configs, " ") ..
            " || { tail -n 40 ffbuild/config.log; exit 1; }")
        run("make -j" .. tostring(os.default_njob()) .. " && make install")

        run("PREFIX_U=\"" .. install_prefix_u .. "\" && " ..
            "objdump -p \"$PREFIX_U\"/bin/*.dll | grep -E \"bin/|DLL Name\" && " ..
            "if objdump -p \"$PREFIX_U\"/bin/*.dll | grep \"DLL Name\" | " ..
            "grep -qiE \"libgcc|libstdc\\+\\+|libwinpthread|libx264|libx265|SvtAv1|libvpx|libvpl|zlib1\"; then " ..
            "echo \"ERROR: Forbidden DLL import detected:\" >&2; " ..
            "objdump -p \"$PREFIX_U\"/bin/*.dll | grep \"DLL Name\" | " ..
            "grep -iE \"libgcc|libstdc\\+\\+|libwinpthread|libx264|libx265|SvtAv1|libvpx|libvpl|zlib1\" >&2; " ..
            "exit 1; fi")

        local lib_dir = package:installdir("lib")
        local bin_dir = package:installdir("bin")
        local msvc = toolchain.load("msvc")
        local msvc_envs = msvc and msvc:check() and msvc:runenvs() or nil
        local lib_tool = msvc_envs and find_tool("lib", {envs = msvc_envs}) or nil
        local dlltool = (not lib_tool) and assert(find_tool("llvm-dlltool"), "Neither MSVC lib.exe nor llvm-dlltool was found") or nil

        for _, name in ipairs({"avutil", "swresample", "swscale", "avcodec", "avformat"}) do
            local dlls = os.files(path.join(bin_dir, name .. "-*.dll"))
            assert(#dlls == 1, "Expected 1 DLL for " .. name .. " in " .. bin_dir .. ", found " .. tostring(#dlls))
            local dll_name = path.filename(dlls[1])

            local defs = os.files(path.join(lib_dir, name .. "-*.def"))
            if #defs == 0 then
                defs = os.files(path.join(lib_dir, name .. ".def"))
            end
            if #defs == 0 then
                defs = os.files(path.join(bin_dir, name .. "-*.def"))
            end
            if #defs == 0 then
                defs = os.files(path.join(bin_dir, name .. ".def"))
            end
            assert(#defs > 0, "FFmpeg .def file not found for " .. name)
            local def_file = defs[1]
            local def_text = io.readfile(def_file)
            if not def_text:match("^%s*LIBRARY%s+") and not def_text:match("\n%s*LIBRARY%s+") then
                io.writefile(def_file, "LIBRARY " .. dll_name .. "\n" .. def_text)
            end

            local out_lib = path.join(lib_dir, name .. ".lib")
            if lib_tool then
                os.vrunv(lib_tool.program, {"/NOLOGO", "/MACHINE:X64", "/DEF:" .. def_file, "/OUT:" .. out_lib}, {envs = msvc_envs})
            else
                os.vrunv(dlltool.program, {"-m", "i386:x86-64", "-d", def_file, "-l", out_lib, "-D", dll_name})
            end
            assert(os.isfile(out_lib), "Failed to generate import library: " .. out_lib)
        end

        for _, stub in ipairs(os.files(path.join(lib_dir, "*.dll.a"))) do
            os.rm(stub)
        end
        for _, exp in ipairs(os.files(path.join(lib_dir, "*.exp"))) do
            os.rm(exp)
        end
    end)
    on_test(function (package)
        assert(package:has_cfuncs("avcodec_version", {includes = "libavcodec/avcodec.h"}))
        assert(os.isfile(path.join(package:installdir("include"), "libavcodec", "avcodec.h")), "libavcodec/avcodec.h missing")
        for _, name in ipairs({"avutil", "swresample", "swscale", "avcodec", "avformat"}) do
            assert(os.isfile(path.join(package:installdir("lib"), name .. ".lib")), name .. ".lib missing")
            local dlls = os.files(path.join(package:installdir("bin"), name .. "-*.dll"))
            assert(#dlls > 0, name .. "-*.dll missing")
        end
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
    if active_target.packaging == "preloader-universal" then
        return playback_version
    end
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
        config.set("_pb_arch", entry.arch, {force = true})
        config.set("_pb_levilamina", entry.levilamina or "", {force = true})
        config.set("_pb_toolchain", entry.toolchain, {force = true})
        config.set("_pb_mod_version", resolve_mod_version(os, matrix.version, entry), {force = true})
    end)
option_end()

local pb_os         = get_config("plat") or get_config("_pb_os")
local pb_levilamina = get_config("_pb_levilamina")
local pb_toolchain  = get_config("_pb_toolchain")

if pb_os == "windows" and pb_levilamina and pb_levilamina ~= "" then
    add_requires("levilamina " .. pb_levilamina, {configs = {target_type = get_config("target_type")}})
    add_requires("levibuildscript")
end

add_requires("stduuid", "xxhash", "libzip", "snappy")
add_requires("stb 2025.03.14")
if pb_os == "android" then
    add_requires("nlohmann_json", "glm")
    add_requires("imgui v1.92.7", {configs = {opengl3 = true, freetype = true}})
elseif pb_os == "windows" then
    add_requires("imgui v1.92.7", {configs = {dx11 = true, dx12 = true}})
    add_requires("playback-ffmpeg 8.1.2")
end

if is_plat("windows") and not has_config("vs_runtime") then
    set_runtimes("MD")
end

-- Verify target profile files exist and keep root multi-variant lip.toml in sync.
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

    local file = path.join(os.projectdir(), "lip.toml")
    local text = io.readfile(file)
    if not text then
        return
    end
    local normalized = text:gsub("\r\n", "\n")
    local first_table = normalized:find("\n%[")
    local header = first_table and normalized:sub(1, first_table - 1) or normalized
    local body = first_table and normalized:sub(first_table) or ""
    local synced_header, count = header:gsub('(version%s*=%s*)"[^"]*"', '%1"' .. playback_version .. '"', 1)
    if count == 0 then
        os.raise("lip.toml missing top-level version field")
    end
    local synced = synced_header .. body
    if synced ~= normalized then
        io.writefile(file, synced)
        print("lip.toml updated to " .. playback_version)
    end
    if not synced_header:match("^format%s*=%s*4%f[%D]") and not synced_header:match("\nformat%s*=%s*4%f[%D]") then
        os.raise("lip.toml must declare format = 4")
    end

    local variants = {}
    local current_label = nil
    local current_sub = nil
    for raw_line in (synced .. "\n"):gmatch("(.-)\n") do
        local line = raw_line:match("^%s*(.-)%s*$")
        local array_name = line:match("^%[%[variants%.(.-)%]%]$")
        local table_name = (not array_name) and line:match("^%[variants%.(.-)%]$") or nil
        if array_name then
            local base, sub = array_name:match("^(.-)%.([^.]+)$")
            if base and sub then
                current_label = base
                current_sub = sub
            else
                current_label = array_name
                current_sub = ""
                variants[current_label] = variants[current_label] or {deps = {}, urls = {}, types = {}, platform = nil}
            end
        elseif table_name then
            local base, sub = table_name:match("^(.-)%.([^.]+)$")
            if base and sub then
                current_label = base
                current_sub = sub
            end
        elseif line:match("^%[") then
            current_label = nil
            current_sub = nil
        elseif current_label and variants[current_label] and line ~= "" and not line:match("^#") then
            local v = variants[current_label]
            if current_sub == "" then
                local plat = line:match('^platform%s*=%s*"([^"]*)"$')
                if plat then
                    v.platform = plat
                end
            elseif current_sub == "deps" then
                local k, val = line:match('^"([^"]+)"%s*=%s*"([^"]*)"$')
                if k and val then
                    v.deps[k] = val
                end
            elseif current_sub == "assets" then
                local atype = line:match('^type%s*=%s*"([^"]*)"$')
                if atype then
                    table.insert(v.types, atype)
                end
                local url = line:match('^urls%s*=%s*%[%s*"([^"]*)"%s*%]$')
                if url then
                    table.insert(v.urls, url)
                end
            end
        end
    end

    for _, entry in ipairs(active_targets) do
        local variant = variants[entry.tooth_label]
        local pkg = entry.tooth_ll_pkg
        local dep = variant and pkg and variant.deps[pkg]
        local url = variant and variant.urls[1] or ""
        if dep ~= entry.tooth_ll_dep or not url:find("/" .. entry.asset_name, 1, true) then
            os.raise(
                "lip.toml variant " .. entry.tooth_label ..
                " must depend on " .. tostring(pkg) .. " = " .. entry.tooth_ll_dep ..
                " and download " .. entry.asset_name
            )
        end
    end

    local android_variant = variants['""']
    local android_url = android_variant and android_variant.urls[1] or ""
    local android_type = android_variant and android_variant.types[1] or ""
    if not android_variant or android_variant.platform ~= "android-arm64" or android_type ~= "mcmod"
        or not android_url:find("{{id}}", 1, true)
        or not android_url:find("{{version}}", 1, true)
        or not android_url:find("/Playback-client-android-arm64.mcmod", 1, true) then
        os.raise('lip.toml default variant "" must target android-arm64 and download Playback-client-android-arm64.mcmod as type mcmod')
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
    elseif pb_os == "android" then
        add_defines("PLAYBACK_PLATFORM_ANDROID=1", "PLAYBACK_ANDROID_PRELOADER=1", "IMGUI_IMPL_OPENGL_ES3")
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

local function add_android_ffmpeg(target, os, path, config)
    local prefix = os.getenv("PLAYBACK_ANDROID_FFMPEG_DIR")
    if not prefix or prefix == "" then
        prefix = path.join(config.builddir(), "ffmpeg-arm64")
    end
    prefix = path.absolute(prefix)
    local function require_file(file)
        if not os.isfile(file) then
            os.raise("Missing " .. file .. "; set PLAYBACK_ANDROID_FFMPEG_DIR to the Android ARM64 FFmpeg prefix built by scripts/build_ffmpeg_android")
        end
    end
    local include = path.join(prefix, "include")
    require_file(path.join(include, "libavcodec", "avcodec.h"))
    target:add("sysincludedirs", include, {public = true})
    for _, name in ipairs({"avformat", "avcodec", "swscale", "swresample", "avutil", "x264"}) do
        local archive = path.join(prefix, "lib", "lib" .. name .. ".a")
        require_file(archive)
        target:add("links", archive, {public = true})
    end
    for _, name in ipairs({"vpx", "fdk-aac", "opus"}) do
        local archive = path.join(prefix, "lib", "lib" .. name .. ".a")
        if os.isfile(archive) then
            target:add("links", archive, {public = true})
        end
    end
    target:add("syslinks", "z", "m", "android", "mediandk", "dl", "log", {public = true})
end

local function find_ffmpeg_dlls(os, path, project)
    local ffmpeg_package = project.required_package("playback-ffmpeg")
    if not ffmpeg_package then
        os.raise("FFmpeg package was not resolved")
    end
    local bin_dir = path.join(ffmpeg_package:installdir(), "bin")
    local dlls = {}
    for _, pattern in ipairs({"av*.dll", "sw*.dll"}) do
        for _, dll in ipairs(os.files(path.join(bin_dir, pattern))) do
            table.insert(dlls, dll)
        end
    end
    table.sort(dlls)
    if #dlls ~= 5 then
        os.raise("Expected 5 FFmpeg DLLs in " .. bin_dir .. ", found " .. tostring(#dlls))
    end
    return dlls
end

local function copy_ffmpeg_dlls_to_target(target, os, path, project)
    if not target:is_plat("windows") then
        return
    end
    local dest_dir = path.directory(target:targetfile())
    for _, dll in ipairs(find_ffmpeg_dlls(os, path, project)) do
        os.cp(dll, path.join(dest_dir, path.filename(dll)))
    end
end

-- Shared domain core and the active platform's file and time implementations.
target("playback_core")
    set_kind("static")
    apply_common_target_flags()
    add_packages("snappy", "libzip", "stduuid", "xxhash", {public = true})
    add_packages("stb")
    if is_plat("windows") then
        add_packages("playback-ffmpeg", {public = true})
    elseif pb_os == "android" then
        add_packages("nlohmann_json", "glm", {public = true})
    end
    add_includedirs("include", "src", {public = true})
    on_load(function (target)
        import("core.base.json")
        import("core.project.config")
        import("core.project.project")
        local _, active_target = resolve_active_target(io, os, path, json, config)
        local sources = load_sources(os, path, json)
        add_source_list(target, sources.core)
        apply_matrix_defines(target, active_target)
        if active_target.os == "android" then
            add_source_list(target, sources.core_platform.android)
            add_android_ffmpeg(target, os, path, config)
        elseif active_target.os == "windows" then
            add_source_list(target, sources.core_platform.windows)
            add_core_header_deps(target, project)
        end
    end)

target("playback_ui")
    set_kind("static")
    apply_common_target_flags()
    add_deps("playback_core")
    add_packages("imgui", {public = true})
    add_includedirs("include", "src", {public = true})
    on_load(function (target)
        import("core.base.json")
        import("core.project.config")
        local _, active_target = resolve_active_target(io, os, path, json, config)
        local sources = load_sources(os, path, json)
        add_source_list(target, sources.ui)
        apply_matrix_defines(target, active_target)
    end)

target("playback")
    add_deps("playback_core")
    add_deps("playback_ui")
    apply_common_target_flags()
    add_packages("stduuid")
    add_packages("xxhash")
    add_packages("libzip")
    add_packages("stb")
    add_packages("imgui")
    add_packages("snappy")
    if pb_os == "windows" then
        add_rules("@levibuildscript/linkrule")
        add_packages("levilamina")
        add_syslinks("d3d11", "d3d12", "dxgi", "dcomp", "d3dcompiler", "ole32", "shell32", "gdi32", "winmm", "delayimp", "ws2_32", "bcrypt", "advapi32")
    elseif pb_os == "android" then
        set_basename("playback_android")
        add_syslinks("EGL", "GLESv3", "aaudio", "log", "android")
        add_cxxflags("-fvisibility=hidden", "-fvisibility-inlines-hidden")
        add_shflags("-Wl,-z,max-page-size=16384", "-Wl,-z,common-page-size=16384", "-Wl,--exclude-libs,ALL", {force = true})
    end
    set_kind("shared")
    if is_mode("debug") then
        add_defines("DEBUG")
    end
    add_headerfiles("include/**.h", "src/**.h")
    add_includedirs("include", "src")
    set_symbols("debug")
    on_load(function (target)
        import("core.base.json")
        import("core.project.config")
        local matrix, active_target, active_targets = resolve_active_target(io, os, path, json, config)
        local sources = load_sources(os, path, json)
        add_source_list(target, sources.editor_ui)
        add_source_list(target, sources.mod.shared)
        if active_target.os == "android" then
            add_source_list(target, sources.mod.android)
            local preloader = os.getenv("PLAYBACK_ANDROID_PRELOADER_DIR")
            if preloader and preloader ~= "" then
                target:add("includedirs", path.join(preloader, "include"))
                target:add("linkdirs", path.join(preloader, "lib"))
                target:add("links", "preloader")
            end
        elseif active_target.os == "windows" then
            add_source_list(target, sources.mod.windows)
        else
            os.raise("Unsupported Playback mod OS: " .. tostring(active_target.os))
        end
        sync_and_verify_manifests(io, os, path, json, matrix, active_targets)
        apply_matrix_defines(target, active_target)
    end)
    on_config(function (target)
        if target:is_plat("windows") then
            import("core.project.project")
            for _, dll in ipairs(find_ffmpeg_dlls(os, path, project)) do
                target:add("shflags", "/DELAYLOAD:" .. path.filename(dll), {force = true})
            end
        end
    end)
    after_build(function (target)
        import("utils.archive")
        import("core.base.json")
        import("core.project.config")
        import("core.project.project")

        local matrix, active_target = resolve_active_target(io, os, path, json, config)
        local bindir = path.join(path.absolute(config.builddir()), "bin")
        local output_dir = path.join(bindir, target:name())
        if active_target.os == "android" then
            output_dir = path.join(bindir, "android-stage", "Playback")
        end
        if os.isdir(output_dir) then
            os.rm(output_dir)
        end
        os.mkdir(output_dir)
        local root = os.projectdir()
        os.cp(path.join(root, "LICENSE"), output_dir)
        os.cp(path.join(root, "THIRD_PARTY_NOTICES.md"), output_dir)
        os.cp(path.join(root, "licenses"), path.join(output_dir, "licenses"))
        os.cp(path.join(root, "src", "lang"), path.join(output_dir, "lang"))
        assert(os.isfile(path.join(root, "assets", "fonts", "lucide.ttf")), "icon font asset was not found")
        os.cp(path.join(root, "assets", "fonts"), path.join(output_dir, "fonts"))

        local resource_dir = path.join(root, "resources")
        assert(os.isfile(path.join(resource_dir, "manifest.json")), "resource pack manifest.json was not found")
        assert(os.isfile(path.join(resource_dir, "ui", "start_screen.json")), "main-menu button resource was not found")
        if active_target.os == "android" then
            local manifest = path.join(root, "android", "manifest.json")
            local metadata = json.loadfile(manifest)
            if not metadata or metadata.version ~= matrix.version then
                os.raise("android/manifest.json version must match targets/matrix.json version " .. matrix.version)
            end
            os.cp(manifest, output_dir)
            os.cp(target:targetfile(), path.join(output_dir, "libplayback_android.so"))
            os.cp(resource_dir, path.join(output_dir, "resources", "minecraft_resource_packs", "playback-ui"))
            local levipack = path.join(bindir, active_target.asset_name)
            local zip = levipack .. ".zip"
            os.tryrm(zip)
            archive.archive(zip, "Playback", {curdir = path.directory(output_dir), recurse = true})
            os.tryrm(levipack)
            os.mv(zip, levipack)
            cprint("${bright green}[Playback]: ${reset}Android package generated to " .. levipack)
            return
        end

        if active_target.os == "windows" then
            local binary = target:targetfile()
            os.cp(binary, output_dir)
            local pdb = path.join(path.directory(binary), path.basename(binary) .. ".pdb")
            if os.isfile(pdb) then
                os.cp(pdb, output_dir)
            end
            local template = io.readfile(path.join(root, "manifest.json"))
            local manifest = template:gsub("%${(%w+)}", {
                modName = target:name(),
                modFile = path.filename(binary),
                modVersion = resolve_mod_version(os, matrix.version, active_target),
                modPlatform = config.get("target_type") or "client"
            })
            io.writefile(path.join(output_dir, "manifest.json"), manifest)
            for _, dll in ipairs(find_ffmpeg_dlls(os, path, project)) do
                os.cp(dll, path.join(output_dir, path.filename(dll)))
            end

            local installed_pack = path.join(output_dir, "resource_packs", target:name() .. "-ui")
            local mcpack         = path.join(bindir, target:name() .. "-ui.mcpack")
            local mcpack_zip     = mcpack .. ".zip"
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

target("playback_unit_tests")
    set_default(false)
    set_kind("binary")
    apply_common_target_flags()
    add_deps("playback_core")
    add_deps("playback_ui")
    add_packages("snappy", "libzip", "stduuid", "xxhash")
    add_includedirs("include", "src", "tests")
    if is_plat("windows") then
        add_cxflags("/bigobj", {tools = {"cl", "clang_cl"}})
        add_syslinks("shell32", "ws2_32", "bcrypt", "advapi32")
    end
    on_load(function (target)
        import("core.base.json")
        import("core.project.config")
        local _, active_target = resolve_active_target(io, os, path, json, config)
        local sources = load_sources(os, path, json)
        add_source_list(target, sources.tests.support)
        add_source_list(target, sources.tests.unit_shared_sources)
        add_source_list(target, sources.editor_ui)
        add_source_list(target, sources.mod.shared)
        add_source_list(target, sources.tests.unit)
        add_source_list(target, sources.tests.contract)
        if active_target.os == "android" then
            add_source_list(target, sources.tests.android_unit)
        elseif active_target.os == "windows" then
            target:add("files", "src/playback/platform/windows/WindowsProcessIdentity.cpp")
        end
        apply_matrix_defines(target, active_target)
    end)
    after_build(function (target)
        import("core.project.project")
        copy_ffmpeg_dlls_to_target(target, os, path, project)
    end)

target("playback_integration_tests")
    set_default(false)
    set_kind("binary")
    apply_common_target_flags()
    add_deps("playback_core")
    add_deps("playback_ui")
    add_packages("snappy", "libzip", "stduuid", "xxhash")
    add_includedirs("include", "src", "tests")
    if is_plat("windows") then
        add_syslinks("d3d11", "d3dcompiler", "winmm", "shell32", "ws2_32", "bcrypt", "advapi32")
    end
    on_load(function (target)
        import("core.base.json")
        import("core.project.config")
        local _, active_target = resolve_active_target(io, os, path, json, config)
        local sources = load_sources(os, path, json)
        add_source_list(target, sources.tests.support)
        add_source_list(target, sources.tests.integration)
        add_source_list(target, sources.editor_ui)
        add_source_list(target, sources.mod.shared)
        if active_target.os == "windows" then
            add_source_list(target, sources.tests.windows_integration)
            target:add("files", "src/playback/platform/windows/WindowsProcessIdentity.cpp")
            target:add("files", "src/playback/platform/windows/WindowsWaveOutAudioOutput.cpp")
        end
        apply_matrix_defines(target, active_target)
    end)
    after_build(function (target)
        import("core.project.project")
        copy_ffmpeg_dlls_to_target(target, os, path, project)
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
    add_syslinks("d3d11", "dxgi", "user32", "gdi32", "shell32")
    add_files(
        "src/playback/screen/RecordDialogs.cpp",
        "src/playback/screen/SelectReplayScreen.cpp",
        "src/playback/state/EditorLayoutStore.cpp",
        "src/playback/utils/ShellUtils.cpp",
        "tools/ui_preview/UiPreviewStubs.cpp",
        "tools/ui_preview/main.cpp"
    )
    on_load(function (target)
        import("core.base.json")
        import("core.project.config")
        local _, active_target = resolve_active_target(io, os, path, json, config)
        local sources = load_sources(os, path, json)
        add_source_list(target, sources.editor_ui)
        add_source_list(target, sources.ui_gallery)
        -- Preview needs the fake game without the test runner.
        for _, file in ipairs(sources.tests.support) do
            if path.filename(file) == "FakeGame.cpp" then
                target:add("files", file)
            end
        end
        apply_matrix_defines(target, active_target)
        local repo_root = os.projectdir():gsub("\\", "/")
        target:add("defines", 'PLAYBACK_UI_PREVIEW_REPO_ROOT="' .. repo_root .. '"')
    end)
    after_build(function (target)
        import("core.project.project")
        copy_ffmpeg_dlls_to_target(target, os, path, project)
    end)
end

register_anchor_verify()
