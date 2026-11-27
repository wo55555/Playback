add_rules("mode.debug", "mode.release")

add_repositories("levimc-repo https://github.com/LiteLDev/xmake-repo.git")

-- Keep in sync with targets/matrix.json (verified in on_load and scripts/check_arch.py).
local playback_version = "0.4.1"
local default_target_id = "win-x64-26.20"

local target_list = {
    {
        id           = "win-x64-26.10",
        os           = "windows",
        arch         = "x64",
        platform     = "win-x64",
        mc_version   = "26.10",
        mc_code      = 2610,
        levilamina   = "26.10.*",
        tooth_label  = "client_mc26_10",
        tooth_ll_dep = "26.10.*",
        asset_name   = "Playback-mc26.10-windows-x64.zip",
        toolchain    = "msvc",
        profile      = "src/playback/profiles/win_x64_2610.cpp",
        strategies   = {
            weather_hook     = "dimension_tick",
            rain_update_hook = "calc_rain_state",
            bgfx_lifecycle   = "d3d11_init_shutdown",
            attachable_abi   = "six_arg",
            sound_hook       = "legacy_7arg",
            chunk_hook       = "client_on_chunk_handled",
        },
        tier         = "active",
    },
    {
        id           = "win-x64-26.20",
        os           = "windows",
        arch         = "x64",
        platform     = "win-x64",
        mc_version   = "26.20",
        mc_code      = 2620,
        levilamina   = "26.20.*",
        tooth_label  = "client_mc26_20",
        tooth_ll_dep = "26.20.*",
        asset_name   = "Playback-mc26.20-windows-x64.zip",
        toolchain    = "clang-cl",
        profile      = "src/playback/profiles/win_x64_2620.cpp",
        strategies   = {
            weather_hook     = "weather_getters",
            rain_update_hook = "calc_rain_state",
            bgfx_lifecycle   = "d3d11_init_shutdown",
            attachable_abi   = "seven_arg",
            sound_hook       = "legacy_8arg",
            chunk_hook       = "client_on_chunk_handled",
        },
        tier         = "active",
    },
    {
        id           = "win-x64-26.40",
        os           = "windows",
        arch         = "x64",
        platform     = "win-x64",
        mc_version   = "26.40",
        mc_code      = 2640,
        levilamina   = "26.40.*",
        tooth_label  = "client_mc26_40",
        tooth_ll_dep = ">=26.40.5 <26.50.0",
        asset_name   = "Playback-mc26.40-windows-x64.zip",
        toolchain    = "clang-cl",
        profile      = "src/playback/profiles/win_x64_2640.cpp",
        strategies   = {
            weather_hook     = "weather_tick",
            rain_update_hook = "do_rain_update",
            bgfx_lifecycle   = "bgfx_context",
            attachable_abi   = "seven_arg",
            sound_hook       = "event_id_8arg",
            chunk_hook       = "dimension_on_chunk_loaded",
        },
        tier         = "active",
    },
    {
        id            = "win-x64-26.50",
        os            = "windows",
        arch          = "x64",
        platform      = "win-x64",
        mc_version    = "26.50",
        mc_code       = 2650,
        levilamina    = "26.51.*",
        tooth_label   = "client_mc26_50",
        tooth_ll_dep  = "26.51.*",
        asset_name    = "Playback-mc26.50-windows-x64.zip",
        toolchain     = "clang-cl",
        extra_defines = {"_HAS_CXX23=1"},
        profile       = "src/playback/profiles/win_x64_2650.cpp",
        strategies    = {
            weather_hook     = "weather_tick",
            rain_update_hook = "do_rain_update",
            bgfx_lifecycle   = "bgfx_context",
            attachable_abi   = "seven_arg",
            sound_hook       = "event_id_8arg",
            chunk_hook       = "dimension_on_chunk_loaded",
        },
        tier          = "active",
    },
    {
        id           = "win-x64-26.60",
        os           = "windows",
        arch         = "x64",
        platform     = "win-x64",
        mc_version   = "26.60",
        mc_code      = 2660,
        levilamina   = "26.60.*",
        tooth_label  = "client_mc26_60",
        tooth_ll_dep = "26.60.*",
        asset_name   = "Playback-mc26.60-windows-x64.zip",
        toolchain    = "clang-cl",
        profile      = "src/playback/profiles/win_x64_2660.cpp",
        strategies   = {
            weather_hook     = "weather_tick",
            rain_update_hook = "do_rain_update",
            bgfx_lifecycle   = "bgfx_context",
            attachable_abi   = "seven_arg",
            sound_hook       = "event_id_8arg",
            chunk_hook       = "dimension_on_chunk_loaded",
        },
        tier         = "active",
    },
    {
        id           = "android-arm64-26.70",
        os           = "android",
        arch         = "arm64",
        platform     = "android-arm64",
        mc_version   = "26.70",
        mc_code      = 2670,
        levilamina   = "26.70.*",
        tooth_label  = "client_android_mc26_70",
        tooth_ll_dep = "26.70.*",
        asset_name   = "Playback-mc26.70-android-arm64.zip",
        toolchain    = "ndk",
        profile      = "src/playback/profiles/android_arm64_2670.cpp",
        strategies   = {
            weather_hook     = "weather_tick",
            rain_update_hook = "do_rain_update",
            bgfx_lifecycle   = "bgfx_context",
            attachable_abi   = "seven_arg",
            sound_hook       = "event_id_8arg",
            chunk_hook       = "dimension_on_chunk_loaded",
        },
        tier         = "experimental",
    },
}

local targets_by_id = {}
local target_ids = {}
local active_targets = {}
for _, entry in ipairs(target_list) do
    targets_by_id[entry.id] = entry
    table.insert(target_ids, entry.id)
    if entry.tier == "active" then
        table.insert(active_targets, entry)
    end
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
    set_default(default_target_id)
    set_showmenu(true)
    set_description("Target platform and Minecraft version id from targets/matrix.json")
    set_values(table.unpack(target_ids))
option_end()

option("mc")
    set_default("")
    set_showmenu(true)
    set_description("Optional shorthand Minecraft release line (e.g. 26.20, 26.60)")
option_end()

local selected_target_id = get_config("target_id") or default_target_id
local mc_shorthand = get_config("mc")
if mc_shorthand and mc_shorthand ~= "" and selected_target_id == default_target_id then
    local candidate = "win-x64-" .. mc_shorthand
    if targets_by_id[candidate] then
        selected_target_id = candidate
    end
end

local active_target = targets_by_id[selected_target_id]
if not active_target then
    raise("Unknown Playback target_id: " .. tostring(selected_target_id))
end

add_requires("levilamina " .. active_target.levilamina, {configs = {target_type = get_config("target_type")}})
add_requires("levibuildscript")

add_requires("stduuid")
add_requires("xxhash")
add_requires("openssl")
add_requires("libzip")
add_requires("stb 2025.03.14")
if active_target.os == "android" then
    add_requires("imgui v1.92.7", {configs = {opengl3 = true}})
else
    add_requires("imgui v1.92.7", {configs = {dx11 = true, dx12 = true}})
end
-- Android uses AMediaCodec/AMediaMuxer via IMediaBackend rather than desktop ffmpeg.exe.
if active_target.os == "windows" then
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

if is_plat("windows") and not has_config("vs_runtime") then
    set_runtimes("MD")
end

-- Exact SDK header symbol probes written to generated/playback/generated/SdkExports.h.
-- Uses Lua patterns against the installed LeviLamina / MC SDK headers.
local sdk_export_probes = {
    {
        macro   = "PLAYBACK_SDK_HAS_MC_CLIENT_LEVEL",
        header  = "mc/client/multiplayer/ClientLevel.h",
        pattern = "class ClientLevel",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_SCENE_STACK_OPEN_PAUSE",
        header  = "mc/client/gui/SceneStackNavigation.h",
        pattern = "openPauseMenu",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_RESOURCE_LOCATION_GET_FULL_PATH",
        header  = "mc/deps/core/resource/ResourceLocation.h",
        pattern = "MCAPI[^;]*getFullPath",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_HUD_SCREEN_TICK",
        header  = "mc/client/gui/screens/controllers/HudScreenController.h",
        pattern = "MCAPI[^;]*%$tick%(",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_HUD_SHOW_SURVIVAL_UI",
        header  = "mc/client/gui/screens/controllers/HudScreenController.h",
        pattern = "MCAPI[^;]*_showSurvivalUI",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_CONTAINER_IS_STILL_VALID",
        header  = "mc/client/gui/screens/controllers/ContainerScreenController.h",
        pattern = "MCAPI[^;]*%$_isStillValid",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_ACTOR_RENDER_BASIC",
        header  = "mc/client/renderer/actor/ActorRenderDispatcher.h",
        pattern = "MCAPI%s+void%s+render%([^;\n]*Actor&[^;\n]*ignoreLighting%)",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_ACTOR_RENDER_POS_ROT",
        header  = "mc/client/renderer/actor/ActorRenderDispatcher.h",
        pattern = "MCAPI%s+void%s+render%([^;]*Actor&%s+entity,%s*::Vec3 const&%s+pos,%s*::Vec2 const&",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_CLIENT_ON_TICK",
        header  = "mc/client/game/ClientInstance.h",
        pattern = "MCAPI[^;]*%$onTick",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_CLIENT_UPDATE_2ARG",
        header  = "mc/client/game/ClientInstance.h",
        pattern = "%$update%([^;]*allowGameUpdate",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_CLIENT_GET_CAMERA_TARGET",
        header  = "mc/client/game/ClientInstance.h",
        pattern = "MCAPI[^;]*%$getCameraTargetActor",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_PACKET_READ_NO_HEADER",
        header  = "mc/network/Packet.h",
        pattern = "MCAPI[^;]*readNoHeader",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_PLAY_PREDICTIVE_SYNC_SOUND",
        header  = "mc/world/level/LevelSoundManager.h",
        pattern = "MCAPI[^;]*playPredictiveSynchronizedSound",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_START_MENU_REGISTER_EVENTS",
        header  = "mc/client/gui/screens/controllers/StartMenuScreenController.h",
        pattern = "MCAPI[^;]*_registerEventHandlers",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_PAUSE_REGISTER_EVENTS",
        header  = "mc/client/gui/screens/controllers/PauseScreenController.h",
        pattern = "MCAPI[^;]*_registerEventHandlers",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_HUD_REGISTER_EVENTS",
        header  = "mc/client/gui/screens/controllers/HudScreenController.h",
        pattern = "MCAPI[^;]*_registerEventHandlers",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_PLAYER_IS_SCOPING",
        header  = "mc/world/actor/player/Player.h",
        pattern = "MCAPI[^;]*isScoping",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_HAS_FINISHED_LOADING",
        header  = "mc/entity/systems/ClientLoadingProgressTickingSystem.h",
        pattern = "MCAPI[^;]*hasFinishedLoading",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_REPO_REMOVE_PACKS_IF",
        header  = "mc/resources/ResourcePackRepository.h",
        pattern = "MCAPI[^;]*_removePacksIf",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_NET_ITEM_DESC_ASSIGN",
        header  = "mc/world/item/NetworkItemStackDescriptor.h",
        pattern = "MCAPI[^;]*operator=%([^;]*NetworkItemStackDescriptor const&%)",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_ACTOR_SET_STATUS_FLAG",
        header  = "mc/world/actor/Actor.h",
        pattern = "MCAPI[^;]*setStatusFlag",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_ACTOR_IS_INSIDE_PORTAL",
        header  = "mc/world/actor/Actor.h",
        pattern = "MCAPI[^;]*isInsidePortal",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_ACTOR_IS_ON_FIRE",
        header  = "mc/world/actor/Actor.h",
        pattern = "MCAPI[^;]*isOnFire",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_ACTOR_DOLLAR_IS_ON_FIRE",
        header  = "mc/world/actor/Actor.h",
        pattern = "MCAPI[^;]*%$isOnFire",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_MOB_EFFECT_CONFUSION",
        header  = "mc/world/effect/MobEffect.h",
        pattern = "MCAPI[^;]*CONFUSION",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_LEVEL_RENDERER_FOV_NO_GAMEPLAY",
        header  = "mc/client/renderer/game/LevelRendererPlayer.h",
        pattern = "MCAPI[^;]*getFovWithoutGameplay",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_CAMERA_GET_PROJECTION_MATRIX",
        header  = "mc/deps/renderer/Camera.h",
        pattern = "MCAPI[^;]*getProjectionMatrix",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_VIEW_RENDER_OBJECT_MOVE",
        header  = "mc/deps/minecraft_renderer/objects/ViewRenderObject.h",
        pattern = "MCAPI%s+ViewRenderObject%([^;]*&&",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_GAME_SET_UI_SIZE_AND_SCALE",
        header  = "mc/client/game/MinecraftGame.h",
        pattern = "setUISizeAndScale",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_RESOURCE_PACKS_INFO_MDATA",
        header  = "mc/network/packet/ResourcePacksInfoPacket.h",
        pattern = "mData",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_MAP_GET_FULL_DATA_PACKET",
        header  = "mc/world/level/saveddata/maps/MapItemSavedData.h",
        pattern = "MCAPI[^;]*getFullDataPacket",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_UPDATE_ATTR_PAYLOAD_CTOR",
        header  = "mc/network/packet/UpdateAttributesPacket.h",
        pattern = "MCAPI%s+explicit%s+UpdateAttributesPacket%([^;]*UpdateAttributesPacketPayload",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_ITEM_STACK_FROM_DESCRIPTOR",
        header  = "mc/world/item/ItemStack.h",
        pattern = "MCAPI[^;]*fromDescriptor",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_IN_GAME_RENDER_ITEM_IN_HAND",
        header  = "mc/client/gui/screens/InGamePlayScreen.h",
        pattern = "MCAPI[^;]*%$_renderItemInHand",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_IN_GAME_SHOW_HAND",
        header  = "mc/client/gui/screens/InGamePlayScreen.h",
        pattern = "MCAPI[^;]*_showHand",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_IN_GAME_RENDER_TRANS_FP3D",
        header  = "mc/client/gui/screens/InGamePlayScreen.h",
        pattern = "MCAPI[^;]*%$_renderTransparentFirstPerson3DObjects",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_HAND_RENDER_OFFHAND_ITEM",
        header  = "mc/client/renderer/game/ItemInHandRenderer.h",
        pattern = "MCAPI[^;]*renderOffhandItem",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_HAND_RENDER_MAINHAND_ITEM",
        header  = "mc/client/renderer/game/ItemInHandRenderer.h",
        pattern = "MCAPI[^;]*renderMainhandItem",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_HUD_VIGNETTE_RENDER",
        header  = "mc/client/gui/controls/renderers/HudVignetteRenderer.h",
        pattern = "MCAPI[^;]*%$render",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_VANILLA_CAMERA_PORTAL_DATA",
        header  = "mc/deps/vanilla_camera/VanillaCameraAPI.h",
        pattern = "MCAPI[^;]*%$tryGetPortalData",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_VANILLA_OFFSET_GET_CAM_POS",
        header  = "mc/entity/systems/VanillaOffsetSystem.h",
        pattern = "MCAPI[^;]*getCameraPosition",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_COMMON_GET_GAME_VERSION",
        header  = "mc/common/Common.h",
        pattern = "MCAPI[^;]*getGameVersionString%(",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_TIMER_ADVANCE_TIME_2ARG",
        header  = "mc/util/Timer.h",
        pattern = "advanceTime%([^;]*forceOnlySingleTick",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_OPTION_REGISTRY_FULL",
        header  = "mc/client/options/IOptionRegistry.h",
        pattern = "getBobView",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_IN_GAME_SHOULD_RENDER_FP",
        header  = "mc/client/gui/screens/InGamePlayScreen.h",
        pattern = "MCAPI[^;]*%$_shouldRenderFirstPersonObjects",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_HAND_RENDER_FP_3ARG",
        header  = "mc/client/renderer/game/ItemInHandRenderer.h",
        pattern = "renderFirstPerson%([^;]*Matrix const&",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_HAND_RENDER_ATTACHABLES",
        header  = "mc/client/renderer/game/ItemInHandRenderer.h",
        pattern = "MCAPI[^;]*_renderFirstPersonHandsAndAttachables",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_PLAYER_INPUT_TICK_DECL_CTOR",
        header  = "mc/network/packet/PlayerInputTick.h",
        pattern = "PlayerInputTick%(%)",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_UPDATE_ATTRIBUTES_PAYLOAD_CTOR",
        header  = "mc/network/packet/UpdateAttributesPacketPayload.h",
        pattern = "MCAPI UpdateAttributesPacketPayload%(",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_BASE_ATTR_INVALID_INSTANCE",
        header  = "mc/world/attribute/BaseAttributeMap.h",
        pattern = "MCAPI[^;]*mInvalidInstance",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_ATTR_DATA_INSTANCE_CTOR",
        header  = "mc/world/attribute/AttributeData.h",
        pattern = "MCAPI%s+explicit%s+AttributeData%(::AttributeInstance const&",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_PACK_MANAGER_ITERATE_PACKS",
        header  = "mc/resources/ResourcePackManager.h",
        pattern = "MCAPI[^;]*iteratePacks",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_BLOCK_SETUP_DIRECT_ACCESS",
        header  = "mc/world/level/block/registry/BlockTypeRegistry.h",
        pattern = "MCAPI[^;]*setupDirectAccessBlocks",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_SKIN_CREATE_TRUSTED_DEFAULT",
        header  = "mc/world/actor/player/SerializedSkinRef.h",
        pattern = "MCAPI[^;]*createTrustedDefaultSerializedSkin",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_BASE_ATTR_UPDATE_ATTRIBUTE",
        header  = "mc/world/attribute/BaseAttributeMap.h",
        pattern = "MCAPI%s+static%s+void%s+updateAttribute",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_MAP_DATA_APPLY_TO_MAP",
        headers = {
            "mc/network/packet/ClientboundMapItemDataPacket.h",
            "mc/network/packet/ClientboundMapItemDataPacketPayload.h",
        },
        pattern = "MCAPI[^;]*applyToMap",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_BLOCK_PALETTE_INIT_FROM_DEFS",
        header  = "mc/world/level/BlockPalette.h",
        pattern = "initFromBlockDefinitions",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_DATA_DRIVEN_SETUP_ATTACHABLE",
        header  = "mc/client/model/models/DataDrivenModel.h",
        pattern = "MCAPI[^;]*setupAttachableNoChecks",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_WEATHER_TICK",
        header  = "mc/world/level/Weather.h",
        pattern = "MCAPI%s+void%s+tick%(%)",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_WEATHER_SHOULD_SNOW",
        header  = "mc/world/level/WeatherHelpers.h",
        pattern = "MCAPI[^;]*shouldSnow",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_WEATHER_TOP_SNOW_BLOCK",
        header  = "mc/world/level/WeatherHelpers.h",
        pattern = "MCAPI[^;]*getTopSnowBlockPos",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_LEVEL_CHUNK_GET_TOP_RAIN_BLOCK_POS",
        header  = "mc/world/level/chunk/LevelChunk.h",
        pattern = "MCAPI[^;]*getTopRainBlockPos",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_BIOME_GET_BIOMES_IN_DIM",
        header  = "mc/world/level/biome/registry/BiomeRegistry.h",
        pattern = "MCAPI[^;]*getBiomesInDimension",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_LEVEL_RENDERER_TICK_RAIN",
        header  = "mc/client/renderer/game/LevelRendererPlayer.h",
        pattern = "MCAPI[^;]*%$tickRain",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_BGFX_D3D12_FLIP",
        header  = "mc/external/bgfx/RendererContextD3D12.h",
        pattern = "MCAPI[^;]*%$flip",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_BGFX_D3D11_FLIP",
        header  = "mc/external/bgfx/RendererContextD3D11.h",
        pattern = "MCAPI[^;]*%$flip",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_BGFX_D3D11_PRE_RESET",
        header  = "mc/external/bgfx/RendererContextD3D11.h",
        pattern = "MCAPI[^;]*preReset",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_BGFX_D3D11_POST_RESET",
        header  = "mc/external/bgfx/RendererContextD3D11.h",
        pattern = "MCAPI[^;]*postReset",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_BGFX_CONTEXT_INIT_FINALIZE",
        header  = "mc/external/bgfx/Context.h",
        pattern = "MCAPI[^;]*_initFinalize%(",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_BGFX_CONTEXT_SHUTDOWN_BEGIN",
        header  = "mc/external/bgfx/Context.h",
        pattern = "MCAPI[^;]*_shutdownBegin%(",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_GAME_RULES_SET_GAME_RULE",
        header  = "mc/world/level/storage/GameRules.h",
        pattern = "MCAPI[^;]*_setGameRule%(",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_LEVEL_DATA_SET_DAYLIGHT_CYCLE",
        header  = "mc/world/level/storage/LevelData.h",
        pattern = "MCAPI[^;]*setDaylightCycle",
    },
    {
        macro   = "PLAYBACK_SDK_HAS_MC_BLOCK_COMPONENT_INIT_CONTEXT",
        header  = "mc/world/level/block/components/BlockComponentDescription.h",
        pattern = "struct InitializationContext",
    },
}

local function generate_sdk_exports_header(target, os, io, path, project)
    local ll_pkg = project.required_package("levilamina")
    local include_dirs = {}
    if ll_pkg then
        for _, dir in ipairs(ll_pkg:get("sysincludedirs") or {}) do
            table.insert(include_dirs, dir)
        end
        for _, dir in ipairs(ll_pkg:get("includedirs") or {}) do
            table.insert(include_dirs, dir)
        end
    end

    local lines = {
        "#pragma once",
        "// Auto-generated by xmake from installed LeviLamina / MC SDK headers.",
        "",
        '#define PLAYBACK_GENERATED_TARGET_ID "' .. active_target.id .. '"',
        "#define PLAYBACK_GENERATED_MC_CODE " .. tostring(active_target.mc_code),
        "",
        "// Explicit target behavior strategies (from targets/matrix.json).",
    }

    local strats = active_target.strategies
    if not strats then
        os.raise("missing strategies for target: " .. active_target.id)
    end
    local strategy_specs = {
        {
            key = "weather_hook",
            macro = "PLAYBACK_STRATEGY_WEATHER_HOOK",
            options = {
                { name = "dimension_tick",  define = "PLAYBACK_WEATHER_HOOK_DIMENSION_TICK", value = 1 },
                { name = "weather_getters", define = "PLAYBACK_WEATHER_HOOK_GETTERS       ", value = 2 },
                { name = "weather_tick",    define = "PLAYBACK_WEATHER_HOOK_WEATHER_TICK  ", value = 3 },
            },
        },
        {
            key = "rain_update_hook",
            macro = "PLAYBACK_STRATEGY_RAIN_UPDATE_HOOK",
            options = {
                { name = "calc_rain_state", define = "PLAYBACK_RAIN_UPDATE_CALC_RAIN_STATE", value = 1 },
                { name = "do_rain_update",  define = "PLAYBACK_RAIN_UPDATE_DO_RAIN_UPDATE ", value = 2 },
            },
        },
        {
            key = "bgfx_lifecycle",
            macro = "PLAYBACK_STRATEGY_BGFX_LIFECYCLE",
            options = {
                { name = "d3d11_init_shutdown", define = "PLAYBACK_BGFX_LIFECYCLE_D3D11_INIT_SHUTDOWN", value = 1 },
                { name = "bgfx_context",        define = "PLAYBACK_BGFX_LIFECYCLE_BGFX_CONTEXT       ", value = 2 },
            },
        },
        {
            key = "attachable_abi",
            macro = "PLAYBACK_STRATEGY_ATTACHABLE_ABI",
            options = {
                { name = "six_arg",   define = "PLAYBACK_ATTACHABLE_ABI_SIX_ARG  ", value = 1 },
                { name = "seven_arg", define = "PLAYBACK_ATTACHABLE_ABI_SEVEN_ARG", value = 2 },
            },
        },
        {
            key = "sound_hook",
            macro = "PLAYBACK_STRATEGY_SOUND_HOOK",
            options = {
                { name = "legacy_7arg",   define = "PLAYBACK_SOUND_HOOK_LEGACY_7ARG  ", value = 1 },
                { name = "legacy_8arg",   define = "PLAYBACK_SOUND_HOOK_LEGACY_8ARG  ", value = 2 },
                { name = "event_id_8arg", define = "PLAYBACK_SOUND_HOOK_EVENT_ID_8ARG", value = 3 },
            },
        },
        {
            key = "chunk_hook",
            macro = "PLAYBACK_STRATEGY_CHUNK_HOOK",
            options = {
                { name = "client_on_chunk_handled",   define = "PLAYBACK_CHUNK_HOOK_CLIENT_ON_CHUNK_HANDLED  ", value = 1 },
                { name = "dimension_on_chunk_loaded", define = "PLAYBACK_CHUNK_HOOK_DIMENSION_ON_CHUNK_LOADED", value = 2 },
            },
        },
    }

    for _, spec in ipairs(strategy_specs) do
        local selected = strats[spec.key]
        local selected_val = nil
        for _, opt in ipairs(spec.options) do
            table.insert(lines, "#define " .. opt.define .. " " .. tostring(opt.value))
            if opt.name == selected then
                selected_val = opt.value
            end
        end
        if selected_val == nil then
            os.raise(
                "Invalid strategy '" .. tostring(selected) .. "' for " .. active_target.id .. ".strategies." .. spec.key
            )
        end
        table.insert(lines, "#define " .. spec.macro .. " " .. tostring(selected_val))
        table.insert(lines, "")
    end

    for _, probe in ipairs(sdk_export_probes) do
        local exported = 0
        local headers = probe.headers or { probe.header }
        for _, rel_header in ipairs(headers) do
            for _, inc in ipairs(include_dirs) do
                local full = path.join(inc, rel_header)
                if os.isfile(full) then
                    local content = io.readfile(full) or ""
                    if content:match(probe.pattern) then
                        exported = 1
                    end
                    break
                end
            end
            if exported == 1 then
                break
            end
        end
        table.insert(lines, "#define " .. probe.macro .. " " .. tostring(exported))
    end
    table.insert(lines, "")

    local out_dir = path.join(target:autogendir(), "include")
    local out_file = path.join(out_dir, "playback", "generated", "SdkExports.h")
    local rendered = table.concat(lines, "\n")
    if not os.isfile(out_file) or io.readfile(out_file) ~= rendered then
        os.mkdir(path.directory(out_file))
        io.writefile(out_file, rendered)
    end
    target:add("includedirs", out_dir)
end

-- Verify targets/matrix.json and keep root multi-variant tooth.json in sync.
local function sync_and_verify_manifests(io, os, path, json)
    local matrix_file = path.join(os.projectdir(), "targets", "matrix.json")
    local matrix_data = json.loadfile(matrix_file)
    if not matrix_data then
        os.raise("Unable to load targets/matrix.json")
    end
    if matrix_data.version ~= playback_version then
        os.raise("xmake.lua playback_version (" .. playback_version .. ") != targets/matrix.json (" .. tostring(matrix_data.version) .. ")")
    end
    if matrix_data.default_pr_target ~= default_target_id then
        os.raise("xmake.lua default_target_id (" .. default_target_id .. ") != targets/matrix.json (" .. tostring(matrix_data.default_pr_target) .. ")")
    end
    local json_by_id = {}
    for _, entry in ipairs(matrix_data.targets or {}) do
        json_by_id[entry.id] = entry
    end
    for _, entry in ipairs(target_list) do
        local other = json_by_id[entry.id]
        if not other then
            os.raise("targets/matrix.json is missing target: " .. entry.id)
        end
        for _, field in ipairs({"os", "arch", "platform", "mc_version", "mc_code", "levilamina", "tooth_label", "tooth_ll_dep", "asset_name", "toolchain", "profile", "tier"}) do
            if other[field] ~= entry[field] then
                os.raise("targets/matrix.json mismatch for " .. entry.id .. "." .. field)
            end
        end
        local other_strategies = other.strategies or {}
        for k, v in pairs(entry.strategies or {}) do
            if other_strategies[k] ~= v then
                os.raise("targets/matrix.json mismatch for " .. entry.id .. ".strategies." .. k)
            end
        end
        for k, v in pairs(other_strategies) do
            if not entry.strategies or entry.strategies[k] ~= v then
                os.raise("targets/matrix.json unexpected strategy for " .. entry.id .. ".strategies." .. k)
            end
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

local function resolve_mod_version(os)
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

local function apply_common_target_flags()
    set_languages("c++20")
    add_defines(
        'PLAYBACK_TARGET_ID="' .. active_target.id .. '"',
        'PLAYBACK_MC_VERSION="' .. active_target.mc_version .. '"',
        "PLAYBACK_MC_CODE=" .. tostring(active_target.mc_code)
    )
    if is_plat("windows") then
        add_defines("NOMINMAX", "UNICODE", "PLAYBACK_PLATFORM_WINDOWS=1")
        set_exceptions("none") -- To avoid conflicts with /EHa.
        add_cxflags("/EHa", "/utf-8", "/W4", "/w44265", "/w44289", "/w44296", "/w45263", "/w44738", "/w45204")
        if active_target.toolchain == "clang-cl" then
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
        else
            set_toolchains("msvc")
        end
    elseif is_plat("android") then
        add_defines("PLAYBACK_PLATFORM_ANDROID=1")
        add_cxflags("-Wall", "-Wextra", "-Wno-unused-parameter", "-fPIC")
    end
    for _, def in ipairs(active_target.extra_defines or {}) do
        add_defines(def)
    end
end

local playback_core_files = {
    "src/playback/core/i18n/I18n.cpp",
    "src/playback/core/ui/GestureRecognizer.cpp",
    "src/playback/core/ui/InputModeTracker.cpp",
    "src/playback/core/ui/SettingsSchema.cpp",
    "src/playback/ports/PlatformHost.cpp",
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

local function add_nlohmann_json_headers(target)
    import("core.project.project")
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
    add_includedirs("src", {public = true})
    on_load(add_nlohmann_json_headers)
    add_files(table.unpack(playback_core_files))
    add_files(active_target.profile)

target("playback")
    add_rules("@levibuildscript/linkrule")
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
    add_headerfiles("src/**.h")
    add_files("src/**.cpp")
    remove_files(table.unpack(playback_core_files))
    remove_files("src/playback/profiles/*.cpp")
    if active_target.os == "windows" then
        remove_files("src/playback/platform/android/**.cpp")
    elseif active_target.os == "android" then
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
            "src/playback/integration/OptiPistonBridge.cpp",
            "src/playback/visuals/ReplayContainerKeepOpenHook.cpp",
            "src/playback/editor/input/EditorInput.cpp",
            "src/playback/editor/input/KeyMap.cpp",
        }
        remove_files(table.unpack(windows_only_files))
    end
    add_includedirs("src")
    set_symbols("debug")
    on_load(function (target)
        import("core.base.json")
        import("core.project.project")
        sync_and_verify_manifests(io, os, path, json)
        generate_sdk_exports_header(target, os, io, path, project)
        target:add("rules", "@levibuildscript/modpacker", {
            modVersion = resolve_mod_version(os),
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
            import("core.project.config")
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
    add_files(
        "tests/core/CoreByteBufferTests.cpp",
        "tests/core/CoreI18nAndPathTests.cpp",
        "tests/core/CorePlatformHostTests.cpp",
        "tests/core/CoreProfileTests.cpp",
        "tests/editor/EditorCommandsAndNavTests.cpp",
        "tests/editor/TimeOfDayTests.cpp"
    )
