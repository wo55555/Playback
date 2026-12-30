#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#ifdef small
#undef small
#endif

#include "backends/imgui_impl_dx11.h"
#include "imgui.h"
#include "imgui_internal.h"
#include <cfloat>

#include "playback/audio/PreviewAudio.h"
#include "playback/configuration/PreferencesStore.h"
#include "playback/core/i18n/I18n.h"
#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/HostTypes.h"
#include "playback/core/ui/InputModeTracker.h"
#include "playback/core/ui/UiMetrics.h"
#include "playback/editor/EditorRuntimeHost.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/editor/ui/EditorRootView.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/game/System.h"
#include "playback/media/ImageCodec.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/screen/SelectReplayScreen.h"
#include "playback/state/EditorAction.h"
#include "playback/state/EditorState.h"
#include "playback/state/ReplayBrowserState.h"
#include "playback/state/ReplayBrowserViewModel.h"
#include "playback/state/UiSemanticTree.h"
#include "playback/state/editor/EditorViewModel.h"
#include "playback/ui/HostUi.h"
#include "playback/ui/foundation/Context.h"
#include "playback/ui/foundation/UiFontLoader.h"
#include "playback/ui/gallery/ComponentGallery.h"
#include "playback/ui/foundation/Theme.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/visuals/ReplayHudVisibility.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ui_preview {
void configurePreviewHost(std::filesystem::path const& repoRoot, std::filesystem::path const& tempRoot);
playback::core::ui::PlatformTraits androidPreviewTraits() noexcept;
void setPreviewHostProfile(std::optional<playback::core::ui::PlatformTraits> androidTraits);
void setPreviewThumbnailTextures(void* defaultSrv, std::unordered_map<std::string, void*> perPathSrvs);
void resetPreviewRuntimeState();
} // namespace ui_preview

namespace {

using Microsoft::WRL::ComPtr;

enum class PresetFilter : uint8_t { All, Pc, Android };
enum class PreviewScreen : uint8_t { ReplayBrowser, ReplayEditor, ComponentGallery };

struct CliOptions {
    bool                  headless{false};
    bool                  gallery{false};
    bool                  showHitboxes{false};
    std::filesystem::path outDir{"ui_preview_out"};
    PresetFilter          preset{PresetFilter::All};
    std::string           lang{"zh_CN"};
    std::filesystem::path backdropPath;
    std::filesystem::path dumpUiTreePath;
    bool                  showHelp{false};
};

struct ViewportPreset {
    char const* label;
    int         width;
    int         height;
    float       dpiScale;
    bool        isAndroidTouch;
};

constexpr std::array<ViewportPreset, 4> kInteractivePresets{
    {
     {"PC 1600x900", 1600, 900, 1.0f, false},
     {"PC 780x620", 780, 620, 1.0f, false},
     {"PC 760x420", 760, 420, 1.0f, false},
     {"Android 1280x720 @2x Touch", 1280, 720, 2.0f, true},
     }
};

void printUsage() {
    std::printf(
        "Usage: ui-preview [options]\n"
        "  --headless                 Run offscreen batch capture and exit\n"
        "  --gallery                  Render ComponentGallery PNGs into --out and exit\n"
        "  --show-hitboxes            Enable playback::ui hitbox debug overlay\n"
        "  --out <dir>                Output directory for headless PNGs (default: ui_preview_out)\n"
        "  --preset <all|pc|android>  Scene subset to capture in headless mode (default: all)\n"
        "  --lang <zh_CN|en_US>       Locale code (default: zh_CN)\n"
        "  --backdrop <png>           Optional PNG image used for viewport & card thumbnails\n"
        "  --dump-ui-tree <path>      Dump semantic UI tree JSON snapshot for preview state\n"
        "  -h, --help                 Show this help message\n"
    );
}

bool parseCli(int argc, char** argv, CliOptions& opts) {
    for (int i = 1; i < argc; ++i) {
        std::string_view const arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            opts.showHelp = true;
            return true;
        }
        if (arg == "--headless") {
            opts.headless = true;
            continue;
        }
        if (arg == "--gallery") {
            opts.gallery = true;
            continue;
        }
        if (arg == "--show-hitboxes") {
            opts.showHitboxes = true;
            continue;
        }
        auto nextValue = [&](std::string_view flag) -> std::optional<std::string_view> {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for %.*s\n", static_cast<int>(flag.size()), flag.data());
                return std::nullopt;
            }
            return std::string_view{argv[++i]};
        };
        if (arg == "--out") {
            auto val = nextValue(arg);
            if (!val) return false;
            opts.outDir = std::filesystem::path(std::string(*val));
        } else if (arg == "--preset") {
            auto val = nextValue(arg);
            if (!val) return false;
            if (*val == "all") {
                opts.preset = PresetFilter::All;
            } else if (*val == "pc") {
                opts.preset = PresetFilter::Pc;
            } else if (*val == "android") {
                opts.preset = PresetFilter::Android;
            } else {
                std::fprintf(stderr, "Invalid --preset value: %.*s\n", static_cast<int>(val->size()), val->data());
                return false;
            }
        } else if (arg == "--lang") {
            auto val = nextValue(arg);
            if (!val) return false;
            opts.lang = std::string(*val);
        } else if (arg == "--backdrop") {
            auto val = nextValue(arg);
            if (!val) return false;
            opts.backdropPath = std::filesystem::path(std::string(*val));
        } else if (arg == "--dump-ui-tree") {
            auto val = nextValue(arg);
            if (!val) return false;
            opts.dumpUiTreePath = std::filesystem::path(std::string(*val));
        } else {
            std::fprintf(stderr, "Unknown argument: %.*s\n", static_cast<int>(arg.size()), arg.data());
            return false;
        }
    }
    return true;
}

std::filesystem::path findRepoRoot() {
    auto looksLikeRepo = [](std::filesystem::path const& candidate) {
        std::error_code ec;
        return std::filesystem::is_directory(candidate / "src" / "lang", ec)
            && std::filesystem::exists(candidate / "assets" / "fonts" / "lucide.ttf", ec);
    };

    auto searchUpward = [&](std::filesystem::path start) -> std::optional<std::filesystem::path> {
        std::error_code ec;
        start = std::filesystem::weakly_canonical(start, ec);
        if (ec || start.empty()) return std::nullopt;
        for (auto cur = start; !cur.empty(); cur = cur.parent_path()) {
            if (looksLikeRepo(cur)) return cur;
            if (cur == cur.parent_path()) break;
        }
        return std::nullopt;
    };

    std::error_code ec;
    if (auto found = searchUpward(std::filesystem::current_path(ec)); found) {
        return *found;
    }

    std::array<wchar_t, 4096> exeBuf{};
    DWORD const               len = GetModuleFileNameW(nullptr, exeBuf.data(), static_cast<DWORD>(exeBuf.size()));
    if (len > 0 && len < exeBuf.size()) {
        std::filesystem::path const exeDir = std::filesystem::path(std::wstring_view(exeBuf.data(), len)).parent_path();
        if (auto found = searchUpward(exeDir); found) {
            return *found;
        }
    }

#if defined(PLAYBACK_UI_PREVIEW_REPO_ROOT)
    {
        std::filesystem::path const configuredRoot(PLAYBACK_UI_PREVIEW_REPO_ROOT);
        if (looksLikeRepo(configuredRoot)) {
            return configuredRoot;
        }
    }
#endif

    return std::filesystem::current_path(ec);
}

struct BackdropTheme {
    std::array<uint8_t, 3> skyTop;
    std::array<uint8_t, 3> skyHorizon;
    std::array<uint8_t, 3> sunColor;
    std::array<uint8_t, 3> farRidge;
    std::array<uint8_t, 3> midHill;
    std::array<uint8_t, 3> grassTop;
    std::array<uint8_t, 3> dirtCliff;
    std::array<uint8_t, 3> waterColor;
    float                  sunX;
    float                  sunY;
    float                  phase;
};

constexpr std::array<BackdropTheme, 6> kProceduralThemes{
    {
     // Daylight Alpine Valley (also used as default editor backdrop)
        {{48, 114, 212},
         {154, 206, 245},
         {255, 246, 198},
         {76, 112, 138},
         {68, 128, 72},
         {92, 166, 68},
         {114, 88, 64},
         {42, 112, 178},
         0.76f,
         0.24f,
         0.0f},
     // Golden Sunset Peaks
        {{44, 48, 108},
         {236, 146, 94},
         {255, 216, 136},
         {104, 72, 102},
         {82, 86, 62},
         {118, 134, 58},
         {94, 70, 56},
         {56, 86, 132},
         0.28f,
         0.34f,
         1.3f},
     // Emerald Mountain Ridge
        {{38, 102, 186},
         {132, 198, 224},
         {245, 248, 222},
         {58, 98, 112},
         {48, 118, 84},
         {72, 158, 86},
         {98, 96, 92},
         {34, 124, 152},
         0.62f,
         0.20f,
         2.6f},
     // Crimson Nether Horizon
        {{58, 18, 24},
         {154, 48, 34},
         {255, 164, 72},
         {84, 30, 32},
         {106, 42, 34},
         {136, 54, 42},
         {74, 34, 34},
         {232, 104, 28},
         0.50f,
         0.42f,
         3.9f},
     // Twilight Taiga Coast
        {{22, 34, 68},
         {86, 116, 164},
         {218, 228, 248},
         {46, 66, 92},
         {42, 78, 68},
         {56, 102, 78},
         {76, 74, 82},
         {30, 68, 118},
         0.80f,
         0.22f,
         5.1f},
     // Warm Mesa Canyon
        {{66, 124, 196},
         {216, 196, 162},
         {255, 236, 184},
         {156, 104, 78},
         {178, 98, 62},
         {198, 126, 74},
         {148, 72, 48},
         {54, 128, 156},
         0.36f,
         0.26f,
         6.4f},
     }
};

std::vector<uint8_t> buildProceduralBackdrop(uint32_t width, uint32_t height, BackdropTheme const& t) {
    std::vector<uint8_t> rgba(static_cast<size_t>(width) * height * 4u, 255u);

    auto lerpU8 = [](uint8_t a, uint8_t b, float f) -> uint8_t {
        float const v =
            static_cast<float>(a) + (static_cast<float>(b) - static_cast<float>(a)) * std::clamp(f, 0.0f, 1.0f);
        return static_cast<uint8_t>(std::clamp(std::lround(v), 0l, 255l));
    };

    auto setPixel = [&](uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b) {
        size_t const idx = (static_cast<size_t>(y) * width + x) * 4u;
        rgba[idx + 0]    = r;
        rgba[idx + 1]    = g;
        rgba[idx + 2]    = b;
        rgba[idx + 3]    = 255u;
    };

    // Quantized voxel column step for crisp blocky silhouettes.
    uint32_t const blockPx = std::max(4u, width / 96u);

    for (uint32_t y = 0; y < height; ++y) {
        float const ny = static_cast<float>(y) / static_cast<float>(height);
        for (uint32_t x = 0; x < width; ++x) {
            float const nx = static_cast<float>(x) / static_cast<float>(width);

            // Sky vertical gradient
            float const skyT = std::pow(std::clamp(ny / 0.65f, 0.0f, 1.0f), 0.85f);
            uint8_t     r    = lerpU8(t.skyTop[0], t.skyHorizon[0], skyT);
            uint8_t     g    = lerpU8(t.skyTop[1], t.skyHorizon[1], skyT);
            uint8_t     b    = lerpU8(t.skyTop[2], t.skyHorizon[2], skyT);

            // Soft sun halo + crisp square sun block
            float const dx   = (nx - t.sunX) * (static_cast<float>(width) / static_cast<float>(height));
            float const dy   = ny - t.sunY;
            float const dist = std::sqrt(dx * dx + dy * dy);
            if (dist < 0.22f) {
                float const halo = std::pow(1.0f - dist / 0.22f, 2.2f) * 0.55f;
                r                = lerpU8(r, t.sunColor[0], halo);
                g                = lerpU8(g, t.sunColor[1], halo);
                b                = lerpU8(b, t.sunColor[2], halo);
            }
            if (std::abs(dx) < 0.042f && std::abs(dy) < 0.042f) {
                r = t.sunColor[0];
                g = t.sunColor[1];
                b = t.sunColor[2];
            }

            // Blocky horizontal cloud bands
            uint32_t const bx      = x / (blockPx * 2u);
            float const    cloudFx = static_cast<float>(bx) * 0.31f + t.phase;
            float const    cloudH  = 0.14f + 0.08f * std::sin(cloudFx) + 0.04f * std::cos(cloudFx * 2.1f);
            if (ny > cloudH && ny < cloudH + 0.036f && std::sin(cloudFx * 1.4f) > 0.18f) {
                float const shade = (ny > cloudH + 0.024f) ? 0.62f : 0.85f;
                r                 = lerpU8(r, 244, shade);
                g                 = lerpU8(g, 248, shade);
                b                 = lerpU8(b, 255, shade);
            }

            // Stepped voxel terrain silhouettes (far ridge, mid hill, foreground meadow/water)
            uint32_t const col    = x / blockPx;
            float const    cx     = static_cast<float>(col) * 0.11f + t.phase;
            float const    farY   = 0.50f - 0.09f * std::sin(cx * 0.85f) - 0.05f * std::cos(cx * 1.9f);
            float const    midY   = 0.61f - 0.07f * std::sin(cx * 1.25f + 1.1f) - 0.03f * std::cos(cx * 2.7f);
            float const    nearY  = 0.72f - 0.045f * std::sin(cx * 1.6f + 2.4f);
            float const    waterY = 0.755f;

            if (ny >= farY) {
                float const fog = std::clamp((ny - farY) * 2.5f, 0.0f, 1.0f);
                r               = lerpU8(t.farRidge[0], t.skyHorizon[0], 0.28f * (1.0f - fog));
                g               = lerpU8(t.farRidge[1], t.skyHorizon[1], 0.28f * (1.0f - fog));
                b               = lerpU8(t.farRidge[2], t.skyHorizon[2], 0.28f * (1.0f - fog));
            }
            if (ny >= midY) {
                uint32_t const cellHash = ((x / blockPx) * 73856093u) ^ ((y / blockPx) * 19349663u);
                float const    jitter   = (static_cast<float>(cellHash & 15u) / 15.0f - 0.5f) * 14.0f;
                auto           clampAdd = [&](uint8_t base) -> uint8_t {
                    return static_cast<uint8_t>(std::clamp(std::lround(static_cast<float>(base) + jitter), 0l, 255l));
                };
                r = clampAdd(t.midHill[0]);
                g = clampAdd(t.midHill[1]);
                b = clampAdd(t.midHill[2]);
            }
            if (ny >= nearY) {
                uint32_t const cellHash = ((x / blockPx) * 83492791u) ^ ((y / blockPx) * 2971215073u);
                float const    jitter   = (static_cast<float>(cellHash & 15u) / 15.0f - 0.5f) * 16.0f;
                auto           clampAdd = [&](uint8_t base) -> uint8_t {
                    return static_cast<uint8_t>(std::clamp(std::lround(static_cast<float>(base) + jitter), 0l, 255l));
                };
                bool const isGrassLayer =
                    (ny - nearY) < (static_cast<float>(blockPx) * 1.4f / static_cast<float>(height));
                if (isGrassLayer) {
                    r = clampAdd(t.grassTop[0]);
                    g = clampAdd(t.grassTop[1]);
                    b = clampAdd(t.grassTop[2]);
                } else {
                    r = clampAdd(t.dirtCliff[0]);
                    g = clampAdd(t.dirtCliff[1]);
                    b = clampAdd(t.dirtCliff[2]);
                }
            }
            if (ny >= waterY && nearY > waterY - 0.03f) {
                float const ripple = 0.5f + 0.5f * std::sin(nx * 46.0f + ny * 90.0f + t.phase);
                r                  = lerpU8(t.waterColor[0], t.skyHorizon[0], 0.22f * ripple);
                g                  = lerpU8(t.waterColor[1], t.skyHorizon[1], 0.22f * ripple);
                b                  = lerpU8(t.waterColor[2], t.skyHorizon[2], 0.22f * ripple);
            }

            setPixel(x, y, r, g, b);
        }
    }
    return rgba;
}

ComPtr<ID3D11ShaderResourceView>
createTextureSrv(ID3D11Device* device, uint32_t width, uint32_t height, uint8_t const* rgba) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width            = width;
    desc.Height           = height;
    desc.MipLevels        = 1;
    desc.ArraySize        = 1;
    desc.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage            = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags        = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initData{};
    initData.pSysMem     = rgba;
    initData.SysMemPitch = width * 4u;

    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(device->CreateTexture2D(&desc, &initData, &texture))) {
        return nullptr;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format                    = desc.Format;
    srvDesc.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels       = 1;
    srvDesc.Texture2D.MostDetailedMip = 0;

    ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(device->CreateShaderResourceView(texture.Get(), &srvDesc, &srv))) {
        return nullptr;
    }
    return srv;
}

ComPtr<ID3D11ShaderResourceView> loadPngSrv(ID3D11Device* device, std::filesystem::path const& pngPath) {
    std::ifstream file(pngPath, std::ios::binary | std::ios::ate);
    if (!file) return nullptr;
    auto const size = file.tellg();
    if (size <= 0) return nullptr;
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    file.seekg(0, std::ios::beg);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), size)) return nullptr;

    playback::media::DecodedRgbaImage img;
    if (!playback::media::decodePngToRgba(bytes, img) || img.width == 0 || img.height == 0) {
        return nullptr;
    }
    return createTextureSrv(device, img.width, img.height, img.rgba.data());
}

struct D3D11Context {
    ComPtr<ID3D11Device>           device;
    ComPtr<ID3D11DeviceContext>    context;
    ComPtr<IDXGISwapChain>         swapChain;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11Texture2D>        offscreenTex;
    ComPtr<ID3D11Texture2D>        stagingTex;
    int                            width{0};
    int                            height{0};
    bool                           headless{true};

    bool initHeadless() {
        headless                                  = true;
        UINT const                  flags         = 0;
        constexpr D3D_FEATURE_LEVEL levels[]      = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
        D3D_FEATURE_LEVEL           selectedLevel = D3D_FEATURE_LEVEL_11_0;
        HRESULT                     hr            = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            flags,
            levels,
            static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION,
            &device,
            &selectedLevel,
            &context
        );
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(
                nullptr,
                D3D_DRIVER_TYPE_WARP,
                nullptr,
                flags,
                levels,
                static_cast<UINT>(std::size(levels)),
                D3D11_SDK_VERSION,
                &device,
                &selectedLevel,
                &context
            );
        }
        return SUCCEEDED(hr) && device && context;
    }

    bool initWindowed(HWND hwnd, int w, int h) {
        headless = false;
        DXGI_SWAP_CHAIN_DESC sd{};
        sd.BufferCount                        = 2;
        sd.BufferDesc.Width                   = static_cast<UINT>(w);
        sd.BufferDesc.Height                  = static_cast<UINT>(h);
        sd.BufferDesc.Format                  = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.BufferDesc.RefreshRate.Numerator   = 60;
        sd.BufferDesc.RefreshRate.Denominator = 1;
        sd.Flags                              = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        sd.BufferUsage                        = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow                       = hwnd;
        sd.SampleDesc.Count                   = 1;
        sd.Windowed                           = TRUE;
        sd.SwapEffect                         = DXGI_SWAP_EFFECT_DISCARD;

        constexpr D3D_FEATURE_LEVEL levels[]      = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
        D3D_FEATURE_LEVEL           selectedLevel = D3D_FEATURE_LEVEL_11_0;
        HRESULT                     hr            = D3D11CreateDeviceAndSwapChain(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            0,
            levels,
            static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION,
            &sd,
            &swapChain,
            &device,
            &selectedLevel,
            &context
        );
        if (FAILED(hr)) {
            hr = D3D11CreateDeviceAndSwapChain(
                nullptr,
                D3D_DRIVER_TYPE_WARP,
                nullptr,
                0,
                levels,
                static_cast<UINT>(std::size(levels)),
                D3D11_SDK_VERSION,
                &sd,
                &swapChain,
                &device,
                &selectedLevel,
                &context
            );
        }
        if (FAILED(hr) || !device || !context || !swapChain) return false;
        width  = w;
        height = h;
        return rebuildSwapChainTarget();
    }

    bool rebuildSwapChainTarget() {
        rtv.Reset();
        ComPtr<ID3D11Texture2D> backBuffer;
        if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))) return false;
        return SUCCEEDED(device->CreateRenderTargetView(backBuffer.Get(), nullptr, &rtv));
    }

    bool resizeWindowed(int w, int h) {
        if (w <= 0 || h <= 0) return false;
        if (w == width && h == height && rtv) return true;
        rtv.Reset();
        if (FAILED(swapChain->ResizeBuffers(0, static_cast<UINT>(w), static_cast<UINT>(h), DXGI_FORMAT_UNKNOWN, 0))) {
            return false;
        }
        width  = w;
        height = h;
        return rebuildSwapChainTarget();
    }

    bool ensureOffscreenTarget(int w, int h) {
        if (w <= 0 || h <= 0) return false;
        if (w == width && h == height && rtv && offscreenTex && stagingTex) return true;

        rtv.Reset();
        offscreenTex.Reset();
        stagingTex.Reset();

        D3D11_TEXTURE2D_DESC rtDesc{};
        rtDesc.Width            = static_cast<UINT>(w);
        rtDesc.Height           = static_cast<UINT>(h);
        rtDesc.MipLevels        = 1;
        rtDesc.ArraySize        = 1;
        rtDesc.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
        rtDesc.SampleDesc.Count = 1;
        rtDesc.Usage            = D3D11_USAGE_DEFAULT;
        rtDesc.BindFlags        = D3D11_BIND_RENDER_TARGET;

        if (FAILED(device->CreateTexture2D(&rtDesc, nullptr, &offscreenTex))) return false;
        if (FAILED(device->CreateRenderTargetView(offscreenTex.Get(), nullptr, &rtv))) return false;

        D3D11_TEXTURE2D_DESC stDesc = rtDesc;
        stDesc.Usage                = D3D11_USAGE_STAGING;
        stDesc.BindFlags            = 0;
        stDesc.CPUAccessFlags       = D3D11_CPU_ACCESS_READ;
        if (FAILED(device->CreateTexture2D(&stDesc, nullptr, &stagingTex))) return false;

        width  = w;
        height = h;
        return true;
    }

    void renderImGuiDrawData(ImDrawData* drawData) {
        D3D11_VIEWPORT vp{};
        vp.Width    = static_cast<float>(width);
        vp.Height   = static_cast<float>(height);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        context->RSSetViewports(1, &vp);

        ID3D11RenderTargetView* rtView = rtv.Get();
        context->OMSetRenderTargets(1, &rtView, nullptr);

        constexpr float clearColor[4] = {0.051f, 0.059f, 0.075f, 1.0f};
        context->ClearRenderTargetView(rtView, clearColor);

        ImGui_ImplDX11_RenderDrawData(drawData);
    }

    bool saveActiveTargetToPng(std::filesystem::path const& outPath) {
        ComPtr<ID3D11Texture2D> srcTex;
        if (headless) {
            srcTex = offscreenTex;
        } else {
            if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(&srcTex)))) return false;
            D3D11_TEXTURE2D_DESC srcDesc{};
            srcTex->GetDesc(&srcDesc);
            if (!stagingTex) {
                D3D11_TEXTURE2D_DESC stDesc = srcDesc;
                stDesc.Usage                = D3D11_USAGE_STAGING;
                stDesc.BindFlags            = 0;
                stDesc.CPUAccessFlags       = D3D11_CPU_ACCESS_READ;
                if (FAILED(device->CreateTexture2D(&stDesc, nullptr, &stagingTex))) return false;
            } else {
                D3D11_TEXTURE2D_DESC curDesc{};
                stagingTex->GetDesc(&curDesc);
                if (curDesc.Width != srcDesc.Width || curDesc.Height != srcDesc.Height) {
                    stagingTex.Reset();
                    D3D11_TEXTURE2D_DESC stDesc = srcDesc;
                    stDesc.Usage                = D3D11_USAGE_STAGING;
                    stDesc.BindFlags            = 0;
                    stDesc.CPUAccessFlags       = D3D11_CPU_ACCESS_READ;
                    if (FAILED(device->CreateTexture2D(&stDesc, nullptr, &stagingTex))) return false;
                }
            }
        }
        if (!srcTex || !stagingTex) return false;

        context->CopyResource(stagingTex.Get(), srcTex.Get());

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(stagingTex.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;

        bool const ok = playback::media::encodeRgbaPngToFile(
            outPath,
            static_cast<uint32_t>(width),
            static_cast<uint32_t>(height),
            static_cast<uint8_t const*>(mapped.pData),
            mapped.RowPitch,
            true
        );
        context->Unmap(stagingTex.Get(), 0);
        return ok;
    }
};

void loadPreviewFonts() { playback::ui::loadReplayUiFonts(ImGui::GetIO(), playback::editor::ui::kBaseFontSize); }

struct StyleTracker {
    ImGuiStyle                         baseStyle{};
    bool                               hasBase{false};
    bool                               lastAndroid{false};
    float                              lastDpi{-1.0f};
    float                              lastUiScale{-1.0f};
    playback::core::ui::DisplayMetrics lastDisplayMetrics{};
    playback::core::ui::UiMetrics      lastUiMetrics{};
    playback::core::ui::GestureOutput  simulatedGesture{};

    // Degraded scenarios can override a copy of androidPreviewTraits() for their frames.
    std::optional<playback::core::ui::PlatformTraits> androidTraitsOverride;

    void applyFrameMetrics(int width, int height, float dpiScale, bool isAndroidTouch, float deltaTime) {
        using namespace playback;

        if (isAndroidTouch) {
            ui_preview::setPreviewHostProfile(androidTraitsOverride.value_or(ui_preview::androidPreviewTraits()));
        } else {
            ui_preview::setPreviewHostProfile(std::nullopt);
        }
        auto& tracker = core::ui::globalInputModeTracker();
        tracker.reset(ui::traits().defaultInputMode);

        float const w = static_cast<float>(width);
        float const h = static_cast<float>(height);

        float uiScale = 1.0f;
        if (isAndroidTouch) {
            float tierFactor = 1.0f;
            switch (editor::ui::currentUiScaleTier()) {
            case core::ui::UiScaleTier::Small:
                tierFactor = 0.85f;
                break;
            case core::ui::UiScaleTier::Large:
                tierFactor = 1.15f;
                break;
            case core::ui::UiScaleTier::Huge:
                tierFactor = 1.30f;
                break;
            case core::ui::UiScaleTier::Medium:
            case core::ui::UiScaleTier::Auto:
            default:
                tierFactor = 1.0f;
                break;
            }
            uiScale = std::clamp(dpiScale * tierFactor, 0.85f, 5.5f);
        } else {
            uiScale = editor::ui::calculateReplayUIScale(editor::ui::currentUiScaleTier(), h);
        }

        auto& io                   = ImGui::GetIO();
        io.DisplaySize             = ImVec2(w, h);
        io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
        io.DeltaTime               = deltaTime;

        core::ui::DisplayMetrics dm{};
        dm.framebufferWidth  = w;
        dm.framebufferHeight = h;
        dm.dpiScale          = dpiScale;
        dm.userScale         = uiScale;
        dm.setInputCapabilities(tracker.capabilities());
        dm.preference = editor::ui::currentLayoutPreference();

        auto const uiMetrics = core::ui::buildUiMetrics(dm, uiScale);
        lastDisplayMetrics   = dm;
        lastUiMetrics        = uiMetrics;
        editor::ui::setCurrentDisplayMetrics(dm);
        editor::ui::setCurrentUiMetrics(uiMetrics);
        editor::ui::metrics::setActiveUiMetrics(uiMetrics);
        editor::ui::setCurrentGestureOutput(simulatedGesture);

        if (uiMetrics.isTouch()) {
            io.ConfigFlags |= ImGuiConfigFlags_IsTouchScreen;
            io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
        } else {
            io.ConfigFlags &= ~ImGuiConfigFlags_IsTouchScreen;
            io.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
        }

        auto& style = ImGui::GetStyle();
        if (!hasBase) {
            baseStyle = style;
            hasBase   = true;
        }
        bool const needsStyleReset = (lastAndroid != isAndroidTouch) || std::abs(lastDpi - dpiScale) > 0.001f
                                  || std::abs(lastUiScale - uiScale) > 0.001f;
        if (needsStyleReset) {
            style = baseStyle;
            if (isAndroidTouch) {
                style.ScaleAllSizes(uiScale);
                style.TouchExtraPadding = ImVec2(6.0f * dpiScale, 6.0f * dpiScale);
            } else {
                style.TouchExtraPadding = ImVec2(0.0f, 0.0f);
            }
            lastAndroid = isAndroidTouch;
            lastDpi     = dpiScale;
            lastUiScale = uiScale;
        }
        style.FontSizeBase  = editor::ui::kBaseFontSize;
        style.FontScaleMain = uiScale;
    }
};

struct MockDataBundle {
    playback::state::ReplayBrowserState browserState;
    playback::state::EditorState        editorState;
    std::vector<std::string>            replayPaths;
};

MockDataBundle buildMockData() {
    using namespace playback;
    using namespace playback::state;
    using namespace playback::state::editing::model;
    using playback::core::format::ReplayCompatibilityMode;

    MockDataBundle bundle;
    int const      activeProtocol = game::system::protocolVersion(game::activeContext());
    auto const     now            = std::filesystem::file_time_type::clock::now();

    auto snapshot      = std::make_shared<ReplayBrowserSnapshot>();
    snapshot->revision = 1;

    auto addReplay = [&](std::string             id,
                         std::string             name,
                         std::string             world,
                         std::string             gameVer,
                         int                     proto,
                         ReplayCompatibilityMode compat,
                         int                     ticks,
                         std::uintmax_t          bytes,
                         int                     hoursAgo,
                         bool                    canOpen,
                         std::string             problem = {}) {
        ReplayBrowserEntry e;
        e.path              = std::filesystem::path("replays") / (id + ".playback");
        e.replayId          = std::move(id);
        e.replayName        = std::move(name);
        e.worldName         = std::move(world);
        e.gameVersion       = std::move(gameVer);
        e.protocolVersion   = proto;
        e.compatibilityMode = compat;
        e.durationTicks     = ticks;
        e.totalTicks        = ticks;
        e.fileSize          = bytes;
        e.lastModified      = now - std::chrono::hours(hoursAgo);
        e.canOpen           = canOpen;
        e.problem           = std::move(problem);
        bundle.replayPaths.push_back(e.path.generic_string());
        snapshot->replays.push_back(std::move(e));
    };

    addReplay(
        "replay-overworld-01",
        "Overworld Cinematic",
        "Survival Season 4",
        "1.26.20",
        activeProtocol,
        ReplayCompatibilityMode::SameProtocol,
        1880,
        5033164u,
        1,
        true
    );
    addReplay(
        "replay-alpine-02",
        "Alpine Castle Flyover",
        "Creative Hub",
        "1.26.20",
        activeProtocol,
        ReplayCompatibilityMode::SameProtocol,
        1040,
        2621440u,
        5,
        true
    );
    addReplay(
        "replay-nether-03",
        "Nether Bridge Chase",
        "Hardcore SMP",
        "1.26.20",
        activeProtocol,
        ReplayCompatibilityMode::SameProtocol,
        620,
        1468006u,
        19,
        true
    );
    addReplay(
        "replay-redstone-04",
        "Redstone Lab Showcase",
        "Tech World",
        "26.60",
        activeProtocol + 12,
        ReplayCompatibilityMode::Downgrade,
        440,
        892416u,
        42,
        true
    );
    addReplay(
        "replay-village-05",
        "Quick Village Test",
        "Flat Test",
        "1.26.20",
        activeProtocol,
        ReplayCompatibilityMode::SameProtocol,
        160,
        34714u,
        74,
        true
    );
    addReplay(
        "replay-legacy-06",
        "Legacy Arena Archive",
        "Old Lobby",
        "1.20.40",
        622,
        ReplayCompatibilityMode::Incompatible,
        1300,
        3145728u,
        240,
        false,
        "Incompatible protocol v622 (requires v1.26.20)"
    );

    bundle.browserState.visible   = true;
    bundle.browserState.operation = ReplayBrowserOperation::None;
    bundle.browserState.snapshot  = snapshot;

    // Build mock EditorProject (EditorStateExt)
    auto project           = std::make_shared<EditorStateExt>();
    project->projectName   = "Overworld Cinematic";
    project->projectPath   = "replays/replay-overworld-01.playback";
    project->currentTick   = 80;
    project->totalTicks    = 1880;
    project->playing       = false;
    project->playbackSpeed = 1.0f;
    project->activeSceneId = "scene-1";
    project->exportInTick  = 0;
    project->exportOutTick = 1200;

    CameraEntity cam1;
    cam1.id      = "cam-1";
    cam1.name    = "Camera 1";
    cam1.enabled = true;
    {
        Clip c1;
        c1.id            = "clip-1";
        c1.replayFile    = "replay-overworld-01.playback";
        c1.inTick        = 0;
        c1.outTick       = 1200;
        c1.trackTick     = 0;
        c1.name          = "Opening Pan";
        c1.color         = {0.29f, 0.56f, 0.89f, 1.0f};
        c1.exportEnabled = true;
        cam1.clips.push_back(std::move(c1));
    }
    {
        CameraKeyframe kf0;
        kf0.position          = {-384.200f, 82.500f, -168.400f};
        kf0.yaw               = -18.50f;
        kf0.pitch             = 4.20f;
        kf0.fov               = 75.0f;
        kf0.interpolationType = CameraInterpolationType::Smooth;
        cam1.keysByTick[0]    = kf0;

        CameraKeyframe kf80;
        kf80.position          = {-368.700f, 79.240f, -154.511f};
        kf80.yaw               = -0.03f;
        kf80.pitch             = 0.05f;
        kf80.fov               = 96.8f;
        kf80.interpolationType = CameraInterpolationType::Smooth;
        cam1.keysByTick[80]    = kf80;

        CameraKeyframe kf420;
        kf420.position          = {-342.100f, 88.600f, -126.300f};
        kf420.yaw               = 24.00f;
        kf420.pitch             = -6.50f;
        kf420.fov               = 82.0f;
        kf420.mode              = CameraKeyframeMode::FirstPerson;
        kf420.interpolationType = CameraInterpolationType::EaseInOut;
        cam1.keysByTick[420]    = kf420;

        CameraKeyframe kf960;
        kf960.position          = {-310.000f, 94.000f, -95.200f};
        kf960.yaw               = 42.50f;
        kf960.pitch             = -11.00f;
        kf960.fov               = 70.0f;
        kf960.mode              = CameraKeyframeMode::ThirdPerson;
        kf960.thirdPersonCustom = true;
        kf960.interpolationType = CameraInterpolationType::Smooth;
        cam1.keysByTick[960]    = kf960;
    }

    CameraEntity cam2;
    cam2.id      = "cam-2";
    cam2.name    = "Camera 2";
    cam2.enabled = true;
    {
        Clip c2;
        c2.id            = "clip-2";
        c2.replayFile    = "replay-overworld-01.playback";
        c2.inTick        = 1200;
        c2.outTick       = 1880;
        c2.trackTick     = 1200;
        c2.name          = "Ridge Reveal";
        c2.color         = {0.22f, 0.72f, 0.56f, 1.0f};
        c2.exportEnabled = true;
        cam2.clips.push_back(std::move(c2));
    }
    {
        CameraKeyframe kf1200;
        kf1200.position       = {-296.400f, 98.000f, -84.000f};
        kf1200.yaw            = 60.0f;
        kf1200.pitch          = -14.0f;
        kf1200.fov            = 72.0f;
        cam2.keysByTick[1200] = kf1200;

        CameraKeyframe kf1800;
        kf1800.position       = {-275.000f, 102.500f, -60.000f};
        kf1800.yaw            = 78.0f;
        kf1800.pitch          = -9.5f;
        kf1800.fov            = 68.0f;
        kf1800.mode           = CameraKeyframeMode::ThirdPerson;
        cam2.keysByTick[1800] = kf1800;
    }

    Scene scene1;
    scene1.id      = "scene-1";
    scene1.name    = "Scene 1";
    scene1.cameras = {cam1, cam2};
    scene1.markers = {
        {"m-1", "Hero Shot",    80  },
        {"m-2", "Cut to Cam 2", 1200}
    };
    scene1.exportInTick  = 0;
    scene1.exportOutTick = 1200;

    project->cameras = scene1.cameras;
    project->markers = scene1.markers;
    project->scenes  = {scene1};

    auto& es                    = bundle.editorState;
    es.replayVisible            = true;
    es.editorVisible            = true;
    es.hudVisible               = true;
    es.paused                   = true;
    es.recordedGameVersion      = "1.26.20";
    es.activeReplayWorldName    = "Survival Season 4";
    es.compatibilityReport.mode = ReplayCompatibilityMode::SameProtocol;
    es.activeCameraId           = "cam-1";
    es.playbackSpeed            = 1.0f;
    es.currentTick              = 80;
    es.totalTicks               = 1880;
    es.canUndo                  = true;
    es.undoCount                = 3;
    es.undoLabel                = "Move Keyframe";
    es.undoHistory              = {"Move Keyframe", "Add Camera 2", "Set FOV 96.8"};
    es.project                  = project;
    es.capabilities             = EditorCapabilities{
                    .cameraEditing = true,
                    .videoEditing  = true,
                    .videoExport   = true,
    };
    es.persistence.projectFile = "replays/replay-overworld-01.pbproj";
    es.browser                 = bundle.browserState;
    es.browser.visible         = false;

    es.replayPlayers = {
        {"uuid-wo555", "wo555", true, true},
    };
    auto const passiveMobFilter = static_cast<uint8_t>(visuals::EntityFilterCategory::PassiveMobs);
    auto const playerFilter     = static_cast<uint8_t>(visuals::EntityFilterCategory::Players);
    es.replayEntities           = {
        {"player:wo555", "wo555",       0.0f,  false, playerFilter    },
        {"entity:3669",  "llama #3669", 8.4f,  true,  passiveMobFilter},
        {"entity:3679",  "cow #3679",   14.2f, true,  passiveMobFilter},
        {"entity:8271",  "sheep #8271", 19.6f, true,  passiveMobFilter},
        {"entity:0975",  "pig #0975",   23.1f, true,  passiveMobFilter},
    };
    es.viewportEntities = {
        {"player:wo555", "wo555",       -364.0f, 76.0f, -148.0f, 1.8f,  7.2f,  true,  true,  false, playerFilter    },
        {"entity:3669",  "llama #3669", -360.5f, 76.0f, -144.2f, 1.87f, 8.4f,  false, false, true,  passiveMobFilter},
        {"entity:3679",  "cow #3679",   -355.0f, 75.0f, -140.8f, 1.4f,  14.2f, false, false, true,  passiveMobFilter},
        {"entity:8271",  "sheep #8271", -351.2f, 75.0f, -136.4f, 1.3f,  19.6f, false, false, true,  passiveMobFilter},
        {"entity:0975",  "pig #0975",   -347.8f, 75.0f, -133.0f, 0.9f,  23.1f, false, false, true,  passiveMobFilter},
    };

    return bundle;
}

ImGuiWindow* findActiveWindowContaining(char const* needle) {
    auto* ctx = ImGui::GetCurrentContext();
    if (!ctx) return nullptr;
    for (int i = 0; i < ctx->Windows.Size; ++i) {
        ImGuiWindow* w = ctx->Windows[i];
        if (!w || (!w->Active && !w->WasActive)) continue;
        if (std::strstr(w->Name, needle) != nullptr) {
            return w;
        }
    }
    return nullptr;
}

playback::state::editor::EditorViewModel::RuntimeCallbacks previewCallbacks() {
    using namespace playback;
    state::editor::EditorViewModel::RuntimeCallbacks callbacks{};
    callbacks.onUiScaleTierChanged = editor::ui::setCurrentUiScaleTier;
    callbacks.onLayoutPreferenceChanged = editor::ui::setCurrentLayoutPreference;
    callbacks.onSimulatedInputModeChanged = [](std::optional<core::ui::InputMode> mode) {
        core::ui::globalInputModeTracker().setSimulatedInputMode(mode);
    };
    callbacks.onHudElementShownChanged = visuals::setHudElementShown;
    callbacks.queryHudElementShown = visuals::isHudElementShown;
    callbacks.onPreviewAudioMutedChanged = audio::preview::setMuted;
    callbacks.onPreviewAudioVolumeChanged = audio::preview::setVolume;
    callbacks.onPreviewAudioSilentWhilePausedChanged = audio::preview::setSilentWhilePaused;
    callbacks.queryPreviewAudio = [] {
        return state::editor::PreviewAudioUiState{
            .muted = audio::preview::isMuted(),
            .volume = audio::preview::volume(),
            .silentWhilePaused = audio::preview::isSilentWhilePaused(),
        };
    };
    callbacks.queryPreviewAudioMuted = audio::preview::isMuted;
    callbacks.queryPreviewAudioVolume = audio::preview::volume;
    callbacks.queryPreviewAudioSilentWhilePaused = audio::preview::isSilentWhilePaused;
    callbacks.onRecordingIndicatorChanged = screen::setRecordingIndicatorPosition;
    return callbacks;
}

struct PreviewApp {
    D3D11Context                                     d3d;
    StyleTracker                                     styleTracker;
    MockDataBundle                                   mock;
    playback::ui::gallery::GalleryState              galleryState;
    std::vector<ComPtr<ID3D11ShaderResourceView>>    ownedTextures;
    ID3D11ShaderResourceView*                        viewportSrv{nullptr};
    playback::state::browser::ReplayBrowserViewModel browserViewModel;
    playback::configuration::PreferencesStore editorPreferences{playback::game::activeContext()};
    playback::state::editor::EditorViewModel editorViewModel{&editorPreferences, &playback::game::activeContext()};
    playback::screen::select_replay::SelectReplayScreen browserScreen;
    playback::editor::ui::EditorRootView editorRoot;

    bool initTextures(std::filesystem::path const& backdropPath) {
        std::unordered_map<std::string, void*> perPathSrvs;

        if (!backdropPath.empty()) {
            auto custom = loadPngSrv(d3d.device.Get(), backdropPath);
            if (!custom) {
                std::fprintf(stderr, "Failed to load --backdrop PNG: %s\n", backdropPath.string().c_str());
                return false;
            }
            viewportSrv = custom.Get();
            ownedTextures.push_back(std::move(custom));
            for (auto const& pathKey : mock.replayPaths) {
                perPathSrvs[pathKey] = viewportSrv;
            }
        } else {
            constexpr uint32_t kTexW = 640u;
            constexpr uint32_t kTexH = 360u;
            for (size_t i = 0; i < kProceduralThemes.size(); ++i) {
                auto rgba = buildProceduralBackdrop(kTexW, kTexH, kProceduralThemes[i]);
                auto srv  = createTextureSrv(d3d.device.Get(), kTexW, kTexH, rgba.data());
                if (!srv) return false;
                if (i == 0) viewportSrv = srv.Get();
                if (i < mock.replayPaths.size()) {
                    perPathSrvs[mock.replayPaths[i]] = srv.Get();
                }
                ownedTextures.push_back(std::move(srv));
            }
        }

        ui_preview::setPreviewThumbnailTextures(viewportSrv, std::move(perPathSrvs));
        editorRoot.setGameTexture(reinterpret_cast<ImTextureID>(viewportSrv));
        return true;
    }

    void setupMockCallbacks() {
        browserViewModel.setDomainSubmitter([](playback::state::EditorAction action) { (void)action; });
        editorViewModel.setRuntimeCallbacks(previewCallbacks());
        editorViewModel.setDomainSubmitter([this](playback::state::EditorAction action) {
            using playback::state::EditorActionType;
            switch (action.type) {
            case EditorActionType::TogglePause:
                mock.editorState.paused = !mock.editorState.paused;
                break;
            case EditorActionType::Seek:
                mock.editorState.currentTick = std::clamp(action.tick, 0, mock.editorState.totalTicks);
                break;
            default:
                break;
            }
        });
        editorViewModel.initialize();
        editorRoot.initializeInput();
        editorRoot.setCameraProviders({
            playback::editor::graphics::currentRenderCameraProjection,
            playback::editor::graphics::currentRendererCameraState,
        });
    }

    void drawPreviewScreen(PreviewScreen screen, float dt) {
        playback::ui::FrameScope uiFrame(styleTracker.lastDisplayMetrics, styleTracker.lastUiMetrics);
        if (screen == PreviewScreen::ComponentGallery) {
            playback::ui::applyTheme(playback::ui::ctx().theme);
            playback::ui::gallery::drawComponentGallery(galleryState);
            return;
        }
        auto& capabilities = mock.editorState.capabilities;
        capabilities.ffmpegVideoExport =
            capabilities.videoExport && playback::ui::traits().supportsVideoEncoding;
        mock.editorState.browser.visible = (screen == PreviewScreen::ReplayBrowser);
        // Follow EditorRuntimeHost::draw with the preview's synthetic domain state.
        if (mock.editorState.browser.visible) {
            browserViewModel.syncDomainState(mock.editorState.browser);
            browserScreen.draw(browserViewModel);
        } else if (screen == PreviewScreen::ReplayEditor) {
            editorViewModel.syncDomainState(mock.editorState, dt);
            editorRoot.draw(editorViewModel);
        }
    }

    void runFrame(
        PreviewScreen screen,
        int           width,
        int           height,
        float         dpiScale,
        bool          isAndroidTouch,
        float         dt = 1.0f / 60.0f
    ) {
        if (d3d.headless) {
            d3d.ensureOffscreenTarget(width, height);
        }
        styleTracker.applyFrameMetrics(width, height, dpiScale, isAndroidTouch, dt);
        ImGui_ImplDX11_NewFrame();
        ImGui::NewFrame();

        drawPreviewScreen(screen, dt);

        ImGui::Render();
        d3d.renderImGuiDrawData(ImGui::GetDrawData());
    }

    void warmupFrames(PreviewScreen screen, int width, int height, float dpiScale, bool isAndroidTouch, int count = 6) {
        for (int i = 0; i < count; ++i) {
            runFrame(screen, width, height, dpiScale, isAndroidTouch);
        }
    }

    void
    injectClick(PreviewScreen screen, int width, int height, float dpiScale, bool isAndroidTouch, float x, float y) {
        auto& io = ImGui::GetIO();
        io.AddMousePosEvent(x, y);
        runFrame(screen, width, height, dpiScale, isAndroidTouch);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        runFrame(screen, width, height, dpiScale, isAndroidTouch);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        runFrame(screen, width, height, dpiScale, isAndroidTouch);
        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        runFrame(screen, width, height, dpiScale, isAndroidTouch);
    }

    void
    injectKeyPress(PreviewScreen screen, int width, int height, float dpiScale, bool isAndroidTouch, ImGuiKey key) {
        auto& io = ImGui::GetIO();
        io.AddKeyEvent(key, true);
        runFrame(screen, width, height, dpiScale, isAndroidTouch);
        io.AddKeyEvent(key, false);
        runFrame(screen, width, height, dpiScale, isAndroidTouch);
    }

    bool captureScene(
        std::filesystem::path const& outDir,
        char const*                  filename,
        PreviewScreen                screen,
        int                          width,
        int                          height,
        float                        dpiScale,
        bool                         isAndroidTouch,
        int                          warmupCount = 6
    ) {
        warmupFrames(screen, width, height, dpiScale, isAndroidTouch, warmupCount);
        auto const outPath = outDir / filename;
        if (!d3d.saveActiveTargetToPng(outPath)) {
            std::fprintf(stderr, "Failed to write %s\n", outPath.string().c_str());
            return false;
        }
        std::printf("Captured %s (%dx%d)\n", filename, width, height);
        return true;
    }

    bool runHeadlessSuite(CliOptions const& opts) {
        std::error_code ec;
        std::filesystem::create_directories(opts.outDir, ec);
        if (ec) {
            std::fprintf(stderr, "Failed to create output directory %s\n", opts.outDir.string().c_str());
            return false;
        }

        namespace editor_actions = playback::state::editor::actions;
        editorViewModel.dispatch(editor_actions::SetUiScaleTier{playback::core::ui::UiScaleTier::Auto});
        editorViewModel.dispatch(editor_actions::SetLayoutPreference{playback::core::ui::LayoutPreference::Auto});

        auto& io = ImGui::GetIO();
        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);

        bool const runPc      = (opts.preset == PresetFilter::All || opts.preset == PresetFilter::Pc);
        bool const runAndroid = (opts.preset == PresetFilter::All || opts.preset == PresetFilter::Android);

        auto ensureBrowserModalClosed = [&](int w, int h, float dpi, bool android) {
            if (findActiveWindowContaining("##rb-modal-overlay") || findActiveWindowContaining("##rb-detail")) {
                injectKeyPress(PreviewScreen::ReplayBrowser, w, h, dpi, android, ImGuiKey_Escape);
                warmupFrames(PreviewScreen::ReplayBrowser, w, h, dpi, android, 4);
            }
        };

        namespace browser_ns      = playback::state::browser;
        namespace browser_actions = browser_ns::actions;

        auto switchBrowserToList = [&](int w, int h) -> bool {
            browserViewModel.dispatch(browser_actions::SetViewMode{browser_ns::BrowserViewMode::Details});
            warmupFrames(PreviewScreen::ReplayBrowser, w, h, 1.0f, false, 6);
            return findActiveWindowContaining("##list-row") != nullptr;
        };

        auto switchBrowserToGrid = [&](int w, int h) -> bool {
            browserViewModel.dispatch(browser_actions::SetViewMode{browser_ns::BrowserViewMode::Grid});
            warmupFrames(PreviewScreen::ReplayBrowser, w, h, 1.0f, false, 6);
            return findActiveWindowContaining("##card") != nullptr;
        };

        auto resetEditorOverlays = [&]() {
            editorViewModel.dispatch(editor_actions::CloseActiveModal{});
            editorViewModel.dispatch(editor_actions::CancelTickInput{});
            editorViewModel.dispatch(editor_actions::SetInspectorDrawerOpen{false});
            editorViewModel.dispatch(editor_actions::SetCompactTimelineExpanded{false});
            editorViewModel.dispatch(editor_actions::SetCompactTimelinePinned{false});
            editorViewModel.dispatch(editor_actions::ResetTimelineZoom{});
            editorViewModel.dispatch(editor_actions::SetViewportMaximized{false});
            editorViewModel.dispatch(
                editor_actions::SetInspectorPage{playback::state::editor::InspectorPage::Selection}
            );
            styleTracker.simulatedGesture = {};
            playback::editor::ui::setCurrentGestureOutput(playback::core::ui::GestureOutput{});
            editorRoot.setSoftKeyboardHeightPx(0.0f);
        };

        auto setMockCam1ClipOutTick = [&](int outTick) {
            if (!mock.editorState.project) return;
            auto updated = std::make_shared<playback::state::editing::model::EditorStateExt>(*mock.editorState.project);
            updated->exportInTick  = 0;
            updated->exportOutTick = 1200;
            if (!updated->cameras.empty() && !updated->cameras[0].clips.empty()) {
                updated->cameras[0].clips[0].outTick = outTick;
            }
            if (!updated->scenes.empty()) {
                updated->scenes[0].exportInTick  = 0;
                updated->scenes[0].exportOutTick = 1200;
                if (!updated->scenes[0].cameras.empty() && !updated->scenes[0].cameras[0].clips.empty()) {
                    updated->scenes[0].cameras[0].clips[0].outTick = outTick;
                }
            }
            mock.editorState.project = std::move(updated);
        };

        auto populateMockCompletedExport = [&](int w, int h, float dpi, bool android) {
            auto& st              = mock.editorState.exportStatus;
            st                    = {};
            st.state              = playback::exporting::ExportState::Running;
            st.format             = playback::exporting::ExportFormat::Mp4Video;
            st.outputPath         = "E:/Replays/Exports/Survival_Season_4_001.mp4";
            st.writtenFrames      = 1800;
            st.totalFrames        = 1800;
            st.requestedStartTick = 0;
            st.requestedEndTick   = 1200;
            st.effectiveStartTick = 0;
            st.effectiveEndTick   = 1200;
            st.outputBytes        = 48ULL * 1024ULL * 1024ULL;
            st.elapsedSeconds     = 12.4;
            st.outputWidth        = 1920;
            st.outputHeight       = 1080;
            st.outputFrameRate    = {60, 1};
            st.outputContainer    = playback::exporting::ExportContainer::Mp4;
            st.outputCodec        = playback::exporting::ExportVideoCodec::H264;
            warmupFrames(PreviewScreen::ReplayEditor, w, h, dpi, android, 2);

            st.state = playback::exporting::ExportState::Completed;
            warmupFrames(PreviewScreen::ReplayEditor, w, h, dpi, android, 2);

            st.state = playback::exporting::ExportState::Idle;
        };

        if (runPc) {
            // 01: PC Replay Browser Grid 1600x900
            if (!captureScene(
                    opts.outDir,
                    "01_pc_list_grid_1600x900.png",
                    PreviewScreen::ReplayBrowser,
                    1600,
                    900,
                    1.0f,
                    false,
                    14
                )) {
                return false;
            }

            // 02: PC Replay Browser Table/Details 1600x900
            if (!switchBrowserToList(1600, 900)) {
                std::fprintf(stderr, "Warning: could not verify list view transition for 02_pc_list_table\n");
            }
            if (!captureScene(
                    opts.outDir,
                    "02_pc_list_table_1600x900.png",
                    PreviewScreen::ReplayBrowser,
                    1600,
                    900,
                    1.0f,
                    false,
                    6
                )) {
                return false;
            }

            // 03: PC Replay Browser Grid + Detail Modal 1600x900
            if (!switchBrowserToGrid(1600, 900)) {
                std::fprintf(stderr, "Warning: could not verify grid view restoration for 03_pc_list_modal\n");
            }
            if (mock.editorState.browser.snapshot && !mock.editorState.browser.snapshot->replays.empty()) {
                browserViewModel.dispatch(
                    browser_actions::SelectItem{mock.editorState.browser.snapshot->replays[0].replayId, 0, false, false}
                );
                browserViewModel.dispatch(browser_actions::SetDetailDrawerOpen{true});
            }
            warmupFrames(PreviewScreen::ReplayBrowser, 1600, 900, 1.0f, false, 6);
            if (!findActiveWindowContaining("##rb-modal-overlay") && !findActiveWindowContaining("##rb-detail")) {
                std::fprintf(stderr, "Warning: PC replay detail modal was not detected open\n");
            }
            if (!captureScene(
                    opts.outDir,
                    "03_pc_list_modal_1600x900.png",
                    PreviewScreen::ReplayBrowser,
                    1600,
                    900,
                    1.0f,
                    false,
                    6
                )) {
                return false;
            }
            ensureBrowserModalClosed(1600, 900, 1.0f, false);

            // 04: PC Replay Browser Medium 780x620
            if (!captureScene(
                    opts.outDir,
                    "04_pc_list_medium_780x620.png",
                    PreviewScreen::ReplayBrowser,
                    780,
                    620,
                    1.0f,
                    false,
                    8
                )) {
                return false;
            }

            // 05: PC Editor Expanded 1600x900
            editorViewModel.selection().clear();
            resetEditorOverlays();
            if (!captureScene(
                    opts.outDir,
                    "05_pc_editor_expanded_1600x900.png",
                    PreviewScreen::ReplayEditor,
                    1600,
                    900,
                    1.0f,
                    false,
                    6
                )) {
                return false;
            }

            // 06: PC Editor Keyframe Inspector 1600x900
            resetEditorOverlays();
            editorViewModel.dispatch(editor_actions::FocusCameraKeyframe{"cam-1", 80});
            if (!captureScene(
                    opts.outDir,
                    "06_pc_editor_kf_inspector_1600x900.png",
                    PreviewScreen::ReplayEditor,
                    1600,
                    900,
                    1.0f,
                    false,
                    6
                )) {
                return false;
            }

            // 07: PC Editor World Inspector 1600x900
            resetEditorOverlays();
            editorViewModel.dispatch(editor_actions::SetInspectorPage{playback::state::editor::InspectorPage::World});
            if (!captureScene(
                    opts.outDir,
                    "07_pc_editor_world_inspector_1600x900.png",
                    PreviewScreen::ReplayEditor,
                    1600,
                    900,
                    1.0f,
                    false,
                    6
                )) {
                return false;
            }

            // 08: PC Editor Export Modal with UX-9 Gap Preflight 1600x900
            resetEditorOverlays();
            setMockCam1ClipOutTick(960);
            editorViewModel.dispatch(editor_actions::OpenExportDialog{});
            if (!captureScene(
                    opts.outDir,
                    "08_pc_editor_export_modal_1600x900.png",
                    PreviewScreen::ReplayEditor,
                    1600,
                    900,
                    1.0f,
                    false,
                    6
                )) {
                return false;
            }
            setMockCam1ClipOutTick(1200);
            editorViewModel.dispatch(editor_actions::CloseActiveModal{});

            // 09: PC Editor Export Receipt Modal 1600x900
            resetEditorOverlays();
            populateMockCompletedExport(1600, 900, 1.0f, false);
            if (!captureScene(
                    opts.outDir,
                    "09_pc_editor_export_receipt_1600x900.png",
                    PreviewScreen::ReplayEditor,
                    1600,
                    900,
                    1.0f,
                    false,
                    6
                )) {
                return false;
            }
            editorViewModel.dispatch(editor_actions::CloseActiveModal{});

            // 10: PC Editor Settings Modal 1600x900
            resetEditorOverlays();
            editorViewModel.dispatch(editor_actions::OpenSettingsModal{});
            if (!captureScene(
                    opts.outDir,
                    "10_pc_editor_settings_modal_1600x900.png",
                    PreviewScreen::ReplayEditor,
                    1600,
                    900,
                    1.0f,
                    false,
                    6
                )) {
                return false;
            }
            editorViewModel.dispatch(editor_actions::CloseActiveModal{});

            // 11: PC Editor Medium 780x620
            editorViewModel.selection().clear();
            resetEditorOverlays();
            if (!captureScene(
                    opts.outDir,
                    "11_pc_editor_medium_780x620.png",
                    PreviewScreen::ReplayEditor,
                    780,
                    620,
                    1.0f,
                    false,
                    6
                )) {
                return false;
            }

            // 12: PC Editor Fullscreen 1600x900
            resetEditorOverlays();
            editorViewModel.dispatch(editor_actions::SetViewportMaximized{true});
            if (!captureScene(
                    opts.outDir,
                    "12_pc_editor_fullscreen_1600x900.png",
                    PreviewScreen::ReplayEditor,
                    1600,
                    900,
                    1.0f,
                    false,
                    6
                )) {
                return false;
            }
            editorViewModel.dispatch(editor_actions::SetViewportMaximized{false});
        }

        if (runAndroid) {
            // Ensure browser starts in grid mode with modal closed before Android captures.
            ensureBrowserModalClosed(1280, 720, 2.0f, true);
            resetEditorOverlays();

            // 13: Android Replay Browser Grid 1280x720 @2x Touch
            if (!captureScene(
                    opts.outDir,
                    "13_android_list_grid_1280x720.png",
                    PreviewScreen::ReplayBrowser,
                    1280,
                    720,
                    2.0f,
                    true,
                    14
                )) {
                return false;
            }

            // 14: Android Replay Browser Detail Modal 1280x720 @2x Touch
            if (auto* firstCard = findActiveWindowContaining("##card"); firstCard != nullptr) {
                float const tapX = firstCard->Pos.x + firstCard->Size.x * 0.5f;
                float const tapY = firstCard->Pos.y + firstCard->Size.y * 0.35f;
                injectClick(PreviewScreen::ReplayBrowser, 1280, 720, 2.0f, true, tapX, tapY);
                warmupFrames(PreviewScreen::ReplayBrowser, 1280, 720, 2.0f, true, 6);
            } else {
                std::fprintf(stderr, "Warning: could not locate replay card for 14_android_list_modal\n");
            }
            if (!findActiveWindowContaining("##rb-modal-overlay") && !findActiveWindowContaining("##rb-detail")) {
                std::fprintf(stderr, "Warning: Android replay detail modal was not detected open\n");
            }
            if (!captureScene(
                    opts.outDir,
                    "14_android_list_modal_1280x720.png",
                    PreviewScreen::ReplayBrowser,
                    1280,
                    720,
                    2.0f,
                    true,
                    6
                )) {
                return false;
            }
            ensureBrowserModalClosed(1280, 720, 2.0f, true);

            // 15: Android Editor Main 1280x720 @2x Touch
            editorViewModel.selection().clear();
            resetEditorOverlays();
            editorViewModel.dispatch(editor_actions::SeekTo{180});
            if (!captureScene(
                    opts.outDir,
                    "15_android_editor_main_1280x720.png",
                    PreviewScreen::ReplayEditor,
                    1280,
                    720,
                    2.0f,
                    true,
                    6
                )) {
                return false;
            }

            // 16: Android Editor Multi-Track 1280x720 @2x Touch
            editorViewModel.dispatch(editor_actions::SeekTo{80});
            resetEditorOverlays();
            editorViewModel.dispatch(editor_actions::SetCompactTimelineExpanded{true});
            if (!captureScene(
                    opts.outDir,
                    "16_android_editor_multitrack_1280x720.png",
                    PreviewScreen::ReplayEditor,
                    1280,
                    720,
                    2.0f,
                    true,
                    6
                )) {
                return false;
            }
            editorViewModel.dispatch(editor_actions::SetCompactTimelineExpanded{false});

            // 17: Android Editor Compact Menu Modal 1280x720 @2x Touch
            resetEditorOverlays();
            if (!editorViewModel.uiState().exportUi.hasLastCompletedExport) {
                populateMockCompletedExport(1280, 720, 2.0f, true);
                editorViewModel.dispatch(editor_actions::CloseActiveModal{});
            }
            editorViewModel.dispatch(editor_actions::OpenCompactMenu{});
            if (!captureScene(
                    opts.outDir,
                    "17_android_editor_menu_modal_1280x720.png",
                    PreviewScreen::ReplayEditor,
                    1280,
                    720,
                    2.0f,
                    true,
                    6
                )) {
                return false;
            }
            editorViewModel.dispatch(editor_actions::CloseActiveModal{});

            // 18: Android Editor Tick IME 1280x720 @2x Touch
            resetEditorOverlays();
            editorRoot.setSoftKeyboardHeightPx(288.0f);
            editorViewModel.dispatch(
                editor_actions::OpenTickInput{playback::state::editor::TickInputTarget::Playhead, 80, 0, 1880}
            );
            if (!captureScene(
                    opts.outDir,
                    "18_android_editor_tick_ime_1280x720.png",
                    PreviewScreen::ReplayEditor,
                    1280,
                    720,
                    2.0f,
                    true,
                    6
                )) {
                return false;
            }
            editorViewModel.dispatch(editor_actions::CancelTickInput{});
            editorRoot.setSoftKeyboardHeightPx(0.0f);

            // 19: Android Editor Export Modal with UX-9 Gap Preflight 1280x720 @2x Touch
            resetEditorOverlays();
            setMockCam1ClipOutTick(960);
            editorViewModel.dispatch(editor_actions::OpenExportDialog{});
            if (!captureScene(
                    opts.outDir,
                    "19_android_editor_export_modal_1280x720.png",
                    PreviewScreen::ReplayEditor,
                    1280,
                    720,
                    2.0f,
                    true,
                    6
                )) {
                return false;
            }
            setMockCam1ClipOutTick(1200);
            editorViewModel.dispatch(editor_actions::CloseActiveModal{});

            // 20: Android Editor Export Receipt Modal 1280x720 @2x Touch
            resetEditorOverlays();
            editorViewModel.dispatch(editor_actions::OpenExportReceiptModal{});
            if (!captureScene(
                    opts.outDir,
                    "20_android_editor_export_receipt_1280x720.png",
                    PreviewScreen::ReplayEditor,
                    1280,
                    720,
                    2.0f,
                    true,
                    6
                )) {
                return false;
            }
            editorViewModel.dispatch(editor_actions::CloseActiveModal{});

            // 21: Android Editor Hold + 4x Zoom on Existing Camera Keyframe 1280x720 @2x Touch
            resetEditorOverlays();
            runFrame(PreviewScreen::ReplayEditor, 1280, 720, 2.0f, true);
            editorViewModel.dispatch(editor_actions::SetCompactTimelinePinned{true});
            editorViewModel.dispatch(editor_actions::SeekTo{80});
            runFrame(PreviewScreen::ReplayEditor, 1280, 720, 2.0f, true);
            editorViewModel.dispatch(editor_actions::ZoomTimelineIn{});
            runFrame(PreviewScreen::ReplayEditor, 1280, 720, 2.0f, true);
            editorViewModel.dispatch(editor_actions::ZoomTimelineIn{});
            if (!captureScene(
                    opts.outDir,
                    "21_android_editor_hold_4x_1280x720.png",
                    PreviewScreen::ReplayEditor,
                    1280,
                    720,
                    2.0f,
                    true,
                    6
                )) {
                return false;
            }
            editorViewModel.dispatch(editor_actions::SetCompactTimelinePinned{false});
            editorViewModel.dispatch(editor_actions::ResetTimelineZoom{});

            // 22: Android Editor Moving Auto-Hide Timeline 1280x720 @2x Touch
            resetEditorOverlays();
            playback::core::ui::GestureOutput movingGesture{};
            movingGesture.passthroughTouchActive       = true;
            movingGesture.passthroughDirectionalActive = true;
            styleTracker.simulatedGesture              = movingGesture;
            bool const ok22                            = captureScene(
                opts.outDir,
                "22_android_editor_moving_autohide_1280x720.png",
                PreviewScreen::ReplayEditor,
                1280,
                720,
                2.0f,
                true,
                6
            );
            styleTracker.simulatedGesture = {};
            playback::editor::ui::setCurrentGestureOutput(playback::core::ui::GestureOutput{});
            if (!ok22) {
                return false;
            }
        }

        return true;
    }

    void runGalleryFrame(int width, int height, float dpiScale, bool isAndroidTouch, float dt = 1.0f / 60.0f) {
        if (d3d.headless) {
            d3d.ensureOffscreenTarget(width, height);
        }
        styleTracker.applyFrameMetrics(width, height, dpiScale, isAndroidTouch, dt);
        ImGui_ImplDX11_NewFrame();
        ImGui::NewFrame();

        {
            playback::ui::FrameScope uiFrame(styleTracker.lastDisplayMetrics, styleTracker.lastUiMetrics);
            playback::ui::applyTheme(playback::ui::ctx().theme);
            playback::ui::gallery::drawComponentGallery(galleryState);
        }

        ImGui::Render();
        d3d.renderImGuiDrawData(ImGui::GetDrawData());
    }

    bool captureGalleryScene(
        std::filesystem::path const& outDir,
        char const*                  filename,
        int                          width,
        int                          height,
        float                        dpiScale,
        bool                         isAndroidTouch,
        bool                         showHitboxes,
        int                          warmupCount = 4
    ) {
        bool const prevHitboxes = playback::ui::debugShowHitboxes();
        playback::ui::setDebugShowHitboxes(showHitboxes);
        for (int i = 0; i < warmupCount; ++i) {
            runGalleryFrame(width, height, dpiScale, isAndroidTouch);
        }
        auto const outPath = outDir / filename;
        bool const ok      = d3d.saveActiveTargetToPng(outPath);
        playback::ui::setDebugShowHitboxes(prevHitboxes);
        if (!ok) {
            std::fprintf(stderr, "Failed to write %s\n", outPath.string().c_str());
            return false;
        }
        std::printf("Captured %s (%dx%d)\n", outPath.string().c_str(), width, height);
        return true;
    }

    bool runGallerySuite(CliOptions const& opts) {
        std::error_code ec;
        std::filesystem::create_directories(opts.outDir, ec);
        if (ec) {
            std::fprintf(stderr, "Failed to create output directory: %s\n", opts.outDir.string().c_str());
            return false;
        }

        if (!captureGalleryScene(
                opts.outDir,
                "gallery_desktop_1600x900.png",
                1600,
                900,
                1.0f,
                false,
                opts.showHitboxes
            )) {
            return false;
        }
        if (!captureGalleryScene(opts.outDir, "gallery_touch_1280x720.png", 1280, 720, 2.0f, true, opts.showHitboxes)) {
            return false;
        }
        if (!captureGalleryScene(opts.outDir, "gallery_touch_hitboxes_1280x720.png", 1280, 720, 2.0f, true, true)) {
            return false;
        }
        return true;
    }
};

// --- Interactive Win32 window state & message mapping ---

struct InteractiveState {
    PreviewApp*   app{nullptr};
    PreviewScreen screen{PreviewScreen::ReplayEditor};
    int           presetIndex{0};
    bool          showSwitcher{true};
    bool          langZh{true};
    bool          captureRequested{false};
    int           captureCounter{1};
    std::string   lastCaptureStatus;
    int           pendingResizeW{0};
    int           pendingResizeH{0};
};

ImGuiKey virtualKeyToImGuiKey(WPARAM vk) {
    switch (vk) {
    case VK_TAB:
        return ImGuiKey_Tab;
    case VK_LEFT:
        return ImGuiKey_LeftArrow;
    case VK_RIGHT:
        return ImGuiKey_RightArrow;
    case VK_UP:
        return ImGuiKey_UpArrow;
    case VK_DOWN:
        return ImGuiKey_DownArrow;
    case VK_PRIOR:
        return ImGuiKey_PageUp;
    case VK_NEXT:
        return ImGuiKey_PageDown;
    case VK_HOME:
        return ImGuiKey_Home;
    case VK_END:
        return ImGuiKey_End;
    case VK_INSERT:
        return ImGuiKey_Insert;
    case VK_DELETE:
        return ImGuiKey_Delete;
    case VK_BACK:
        return ImGuiKey_Backspace;
    case VK_SPACE:
        return ImGuiKey_Space;
    case VK_RETURN:
        return ImGuiKey_Enter;
    case VK_ESCAPE:
        return ImGuiKey_Escape;
    case VK_F1:
        return ImGuiKey_F1;
    case VK_SHIFT:
        return ImGuiKey_LeftShift;
    case VK_CONTROL:
        return ImGuiKey_LeftCtrl;
    case VK_MENU:
        return ImGuiKey_LeftAlt;
    default:
        if (vk >= '0' && vk <= '9') return static_cast<ImGuiKey>(ImGuiKey_0 + (vk - '0'));
        if (vk >= 'A' && vk <= 'Z') return static_cast<ImGuiKey>(ImGuiKey_A + (vk - 'A'));
        return ImGuiKey_None;
    }
}

void resizeWindowClientArea(HWND hwnd, int clientW, int clientH) {
    RECT        rc{0, 0, clientW, clientH};
    DWORD const style   = static_cast<DWORD>(GetWindowLongW(hwnd, GWL_STYLE));
    DWORD const exStyle = static_cast<DWORD>(GetWindowLongW(hwnd, GWL_EXSTYLE));
    AdjustWindowRectEx(&rc, style, FALSE, exStyle);
    SetWindowPos(
        hwnd,
        nullptr,
        0,
        0,
        rc.right - rc.left,
        rc.bottom - rc.top,
        SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE
    );
}

LRESULT CALLBACK previewWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<InteractiveState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (ImGui::GetCurrentContext() != nullptr) {
        auto& io = ImGui::GetIO();
        switch (msg) {
        case WM_MOUSEMOVE:
            io.AddMousePosEvent(
                static_cast<float>(static_cast<short>(LOWORD(lParam))),
                static_cast<float>(static_cast<short>(HIWORD(lParam)))
            );
            return 0;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
            SetCapture(hwnd);
            io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
            return 0;
        case WM_LBUTTONUP:
            if (GetCapture() == hwnd) ReleaseCapture();
            io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
            return 0;
        case WM_RBUTTONDOWN:
        case WM_RBUTTONDBLCLK:
            io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
            return 0;
        case WM_RBUTTONUP:
            io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
            return 0;
        case WM_MBUTTONDOWN:
            io.AddMouseButtonEvent(ImGuiMouseButton_Middle, true);
            return 0;
        case WM_MBUTTONUP:
            io.AddMouseButtonEvent(ImGuiMouseButton_Middle, false);
            return 0;
        case WM_MOUSEWHEEL:
            io.AddMouseWheelEvent(
                0.0f,
                static_cast<float>(GET_WHEEL_DELTA_WPARAM(wParam)) / static_cast<float>(WHEEL_DELTA)
            );
            return 0;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            if (wParam == VK_F1 && state && (lParam & (1 << 30)) == 0) {
                state->showSwitcher = !state->showSwitcher;
                return 0;
            }
            io.AddKeyEvent(ImGuiMod_Ctrl, (GetKeyState(VK_CONTROL) & 0x8000) != 0);
            io.AddKeyEvent(ImGuiMod_Shift, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
            io.AddKeyEvent(ImGuiMod_Alt, (GetKeyState(VK_MENU) & 0x8000) != 0);
            if (auto const key = virtualKeyToImGuiKey(wParam); key != ImGuiKey_None) {
                io.AddKeyEvent(key, true);
            }
            return 0;
        }
        case WM_KEYUP:
        case WM_SYSKEYUP: {
            io.AddKeyEvent(ImGuiMod_Ctrl, (GetKeyState(VK_CONTROL) & 0x8000) != 0);
            io.AddKeyEvent(ImGuiMod_Shift, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
            io.AddKeyEvent(ImGuiMod_Alt, (GetKeyState(VK_MENU) & 0x8000) != 0);
            if (auto const key = virtualKeyToImGuiKey(wParam); key != ImGuiKey_None) {
                io.AddKeyEvent(key, false);
            }
            return 0;
        }
        case WM_CHAR:
            if (wParam > 0 && wParam < 0x10000) {
                io.AddInputCharacterUTF16(static_cast<ImWchar16>(wParam));
            }
            return 0;
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
            io.AddFocusEvent(msg == WM_SETFOCUS);
            return 0;
        default:
            break;
        }
    }

    switch (msg) {
    case WM_SIZE:
        if (state && wParam != SIZE_MINIMIZED) {
            state->pendingResizeW = LOWORD(lParam);
            state->pendingResizeH = HIWORD(lParam);
        }
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

void drawFloatingSwitcher(InteractiveState& st, HWND hwnd, CliOptions const& opts) {
    if (!st.showSwitcher) return;

    ImGui::SetNextWindowPos({12.0f, 12.0f}, ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowBgAlpha(0.88f);
    ImGuiWindowFlags const flags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings;
    if (ImGui::Begin("UI Preview (F1)##ui_preview_switcher", &st.showSwitcher, flags)) {
        if (ImGui::RadioButton("ReplayBrowser", st.screen == PreviewScreen::ReplayBrowser)) {
            st.screen = PreviewScreen::ReplayBrowser;
        }
        ImGui::SameLine();
        if (ImGui::RadioButton("ReplayEditor", st.screen == PreviewScreen::ReplayEditor)) {
            st.screen = PreviewScreen::ReplayEditor;
        }
        ImGui::SameLine();
        if (ImGui::RadioButton("Gallery", st.screen == PreviewScreen::ComponentGallery)) {
            st.screen = PreviewScreen::ComponentGallery;
        }

        ImGui::Separator();
        if (ImGui::BeginCombo("Preset", kInteractivePresets[static_cast<size_t>(st.presetIndex)].label)) {
            for (int i = 0; i < static_cast<int>(kInteractivePresets.size()); ++i) {
                bool const selected = (st.presetIndex == i);
                if (ImGui::Selectable(kInteractivePresets[static_cast<size_t>(i)].label, selected)) {
                    st.presetIndex = i;
                    auto const& p  = kInteractivePresets[static_cast<size_t>(i)];
                    resizeWindowClientArea(hwnd, p.width, p.height);
                }
                if (selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }

        if (ImGui::Checkbox("zh_CN", &st.langZh)) {
            playback::i18n::setActiveLocale(st.langZh ? "zh_CN" : "en_US");
        }
        ImGui::SameLine();
        bool showHitboxes = playback::ui::debugShowHitboxes();
        if (ImGui::Checkbox("Hitboxes", &showHitboxes)) {
            playback::ui::setDebugShowHitboxes(showHitboxes);
        }
        ImGui::SameLine();
        if (ImGui::Button("Capture PNG")) {
            st.captureRequested = true;
        }
        if (!st.lastCaptureStatus.empty()) {
            ImGui::TextUnformatted(st.lastCaptureStatus.c_str());
        } else {
            ImGui::TextDisabled("Out: %s", opts.outDir.string().c_str());
        }
    }
    ImGui::End();
}

int runInteractiveMode(PreviewApp& app, CliOptions const& opts) {
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_CLASSDC | CS_DBLCLKS;
    wc.lpfnWndProc   = previewWndProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"PlaybackUiPreviewWindow";
    RegisterClassExW(&wc);

    auto const& initialPreset = kInteractivePresets[0];
    RECT        rc{0, 0, initialPreset.width, initialPreset.height};
    AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0);

    HWND hwnd = CreateWindowExW(
        0,
        wc.lpszClassName,
        L"Playback UI Preview (Press F1 to toggle toolbar)",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        rc.right - rc.left,
        rc.bottom - rc.top,
        nullptr,
        nullptr,
        wc.hInstance,
        nullptr
    );
    if (!hwnd) return 1;

    if (!app.d3d.initWindowed(hwnd, initialPreset.width, initialPreset.height)) {
        DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    ImGui_ImplDX11_Init(app.d3d.device.Get(), app.d3d.context.Get());
    loadPreviewFonts();
    if (!app.initTextures(opts.backdropPath)) {
        ImGui_ImplDX11_Shutdown();
        DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    InteractiveState state{};
    state.app    = &app;
    state.langZh = (opts.lang == "zh_CN");
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&state));

    ShowWindow(hwnd, SW_SHOWDEFAULT);
    UpdateWindow(hwnd);

    auto lastTime = std::chrono::steady_clock::now();
    bool running  = true;
    while (running) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) {
                running = false;
            }
        }
        if (!running) break;

        if (state.pendingResizeW > 0 && state.pendingResizeH > 0) {
            app.d3d.resizeWindowed(state.pendingResizeW, state.pendingResizeH);
            state.pendingResizeW = 0;
            state.pendingResizeH = 0;
        }

        auto const  now = std::chrono::steady_clock::now();
        float const dt  = std::clamp(std::chrono::duration<float>(now - lastTime).count(), 1.0f / 240.0f, 0.1f);
        lastTime        = now;

        auto const& preset = kInteractivePresets[static_cast<size_t>(state.presetIndex)];
        app.styleTracker.applyFrameMetrics(app.d3d.width, app.d3d.height, preset.dpiScale, preset.isAndroidTouch, dt);
        ImGui_ImplDX11_NewFrame();
        ImGui::NewFrame();

        app.drawPreviewScreen(state.screen, dt);

        bool const doCapture   = state.captureRequested;
        state.captureRequested = false;
        if (!doCapture) {
            drawFloatingSwitcher(state, hwnd, opts);
        }

        ImGui::Render();
        app.d3d.renderImGuiDrawData(ImGui::GetDrawData());

        if (doCapture) {
            std::error_code ec;
            std::filesystem::create_directories(opts.outDir, ec);
            auto const outFile = opts.outDir / ("capture_" + std::to_string(state.captureCounter++) + ".png");
            if (app.d3d.saveActiveTargetToPng(outFile)) {
                state.lastCaptureStatus = "Saved: " + outFile.filename().string();
            } else {
                state.lastCaptureStatus = "Save failed";
            }
        }

        app.d3d.swapChain->Present(1, 0);
    }

    ImGui_ImplDX11_Shutdown();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return 0;
}

} // namespace

static bool dumpPreviewUiTree(PreviewApp const& app, std::filesystem::path const& outPath) {
    using namespace playback;
    state::UiSemanticTree tree;
    tree.setEnabled(true);

    auto const& dm           = app.styleTracker.lastDisplayMetrics;
    float const screenWidth  = dm.framebufferWidth > 0.0f ? dm.framebufferWidth : 1600.0f;
    float const screenHeight = dm.framebufferHeight > 0.0f ? dm.framebufferHeight : 900.0f;
    state::UiRect const screenRect{0.0f, 0.0f, screenWidth, screenHeight};
    auto const& model       = app.mock.editorState;
    auto const& ui          = app.editorViewModel.uiState();
    bool const  editorShown = model.editorVisible && !model.editorUiHidden;
    bool const  exportOn    = exporting::isExportActive(model.exportStatus.state);

    auto inspectorName = [](state::editor::InspectorPage page) -> char const* {
        switch (page) {
        case state::editor::InspectorPage::Selection: return "selection";
        case state::editor::InspectorPage::World:     return "world";
        case state::editor::InspectorPage::Export:    return "export";
        case state::editor::InspectorPage::Settings:  return "settings";
        }
        return "unknown";
    };
    auto modalName = [](state::editor::EditorModal modal) -> char const* {
        switch (modal) {
        case state::editor::EditorModal::None:          return "none";
        case state::editor::EditorModal::Export:        return "export";
        case state::editor::EditorModal::ExportReceipt: return "export_receipt";
        case state::editor::EditorModal::Settings:      return "settings";
        case state::editor::EditorModal::CompactMenu:  return "compact_menu";
        }
        return "unknown";
    };

    tree.beginFrame(1);
    tree.record({
        .path    = "/root",
        .id      = "playback.root",
        .label   = "Playback",
        .kind    = "root",
        .visible = true,
        .enabled = true,
        .value   = model.browser.visible ? "browser" : (model.editorVisible ? "editor" : "hidden"),
        .rect    = screenRect,
    });
    tree.record({
        .path    = "/browser",
        .id      = "playback.browser",
        .label   = "Replay Browser",
        .kind    = "screen",
        .visible = model.browser.visible,
        .enabled = !model.browser.busy(),
        .value   = model.browser.visible ? (model.browser.busy() ? "busy" : "open") : "closed",
        .rect    = model.browser.visible ? screenRect : state::UiRect{},
    });
    tree.record({
        .path    = "/editor",
        .id      = "playback.editor",
        .label   = "Replay Editor",
        .kind    = "screen",
        .visible = editorShown,
        .enabled = model.editorVisible,
        .value   = model.editorVisible
                     ? (model.editorUiHidden
                            ? "ui_hidden"
                            : (ui.mode == state::editor::EditorWorkspaceMode::Render ? "render" : "edit"))
                     : "closed",
        .rect    = editorShown ? screenRect : state::UiRect{},
    });
    tree.record({
        .path    = "/replay",
        .id      = "playback.replay",
        .label   = model.activeReplayWorldName.empty() ? "Replay" : model.activeReplayWorldName,
        .kind    = "status",
        .visible = model.replayVisible,
        .enabled = model.replayVisible,
        .value   = model.replayVisible ? "active" : "inactive",
    });
    tree.record({
        .path    = "/editor/playback",
        .id      = "playback.transport",
        .label   = "Playback",
        .kind    = "transport",
        .visible = model.editorVisible,
        .enabled = model.replayVisible,
        .value   = model.paused ? "paused" : "playing",
    });
    tree.record({
        .path    = "/editor/inspector",
        .id      = "playback.inspector",
        .label   = "Inspector",
        .kind    = "tab",
        .visible = editorShown,
        .enabled = model.editorVisible,
        .value   = inspectorName(ui.inspectorPage),
    });
    tree.record({
        .path    = "/editor/export",
        .id      = "playback.export",
        .label   = "Export",
        .kind    = "status",
        .visible = exportOn || model.editorVisible,
        .enabled = model.capabilities.videoExport,
        .value   = exportOn ? "active" : "idle",
    });
    if (ui.activeModal != state::editor::EditorModal::None) {
        tree.record({
            .path    = "/editor/modal",
            .id      = "playback.modal",
            .label   = modalName(ui.activeModal),
            .kind    = "modal",
            .visible = true,
            .enabled = true,
            .modal   = true,
            .value   = modalName(ui.activeModal),
        });
    }
    tree.endFrame();

    std::error_code       ec;
    std::filesystem::path targetPath = outPath;
    if (std::filesystem::is_directory(targetPath, ec)) {
        targetPath /= "ui_tree.json";
    }
    if (targetPath.has_parent_path()) {
        std::filesystem::create_directories(targetPath.parent_path(), ec);
        if (ec) {
            std::fprintf(stderr, "Failed to create directory for %s\n", targetPath.string().c_str());
            return false;
        }
    }
    std::ofstream ofs(targetPath, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        std::fprintf(stderr, "Failed to write UI tree JSON to %s\n", targetPath.string().c_str());
        return false;
    }
    auto const json = tree.toJson();
    ofs.write(json.data(), static_cast<std::streamsize>(json.size()));
    ofs.put('\n');
    std::printf("Dumped UI tree to %s\n", targetPath.string().c_str());
    return static_cast<bool>(ofs);
}

int main(int argc, char** argv) {
    CliOptions opts;
    if (!parseCli(argc, argv, opts)) {
        printUsage();
        return 1;
    }
    if (opts.showHelp) {
        printUsage();
        return 0;
    }

    auto const      repoRoot = findRepoRoot();
    std::error_code ec;
    auto const      tempRoot =
        std::filesystem::temp_directory_path(ec) / ("playback_ui_preview_" + std::to_string(GetCurrentProcessId()));
    std::filesystem::remove_all(tempRoot, ec);
    std::filesystem::create_directories(tempRoot / "config", ec);

    ui_preview::configurePreviewHost(repoRoot, tempRoot);
    ui_preview::resetPreviewRuntimeState();

    auto const langDir    = repoRoot / "src" / "lang";
    auto const loadResult = playback::i18n::loadDirectory(langDir);
    if (!loadResult.ok) {
        std::fprintf(
            stderr,
            "Warning: failed to load translations from %s (%s)\n",
            langDir.string().c_str(),
            loadResult.error.c_str()
        );
    }
    playback::i18n::setActiveLocale(opts.lang);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    auto& io        = ImGui::GetIO();
    io.IniFilename  = nullptr;
    io.LogFilename  = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImGui::StyleColorsDark();

    PreviewApp app;
    app.mock = buildMockData();
    app.setupMockCallbacks();

    if (opts.showHitboxes) {
        playback::ui::setDebugShowHitboxes(true);
    }

    int exitCode = 0;
    if (!opts.dumpUiTreePath.empty() && !opts.headless && !opts.gallery) {
        if (!dumpPreviewUiTree(app, opts.dumpUiTreePath)) {
            exitCode = 1;
        }
    } else if (opts.gallery) {
        auto const startTime = std::chrono::steady_clock::now();
        if (!app.d3d.initHeadless()) {
            std::fprintf(stderr, "Failed to initialize D3D11 headless device\n");
            exitCode = 1;
        } else {
            ImGui_ImplDX11_Init(app.d3d.device.Get(), app.d3d.context.Get());
            loadPreviewFonts();
            if (!app.runGallerySuite(opts)) {
                exitCode = 1;
            }
            ImGui_ImplDX11_Shutdown();
        }
        auto const elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startTime).count();
        std::printf("Gallery capture finished in %lld ms (exit=%d)\n", static_cast<long long>(elapsedMs), exitCode);
    } else if (opts.headless) {
        auto const startTime = std::chrono::steady_clock::now();
        if (!app.d3d.initHeadless()) {
            std::fprintf(stderr, "Failed to initialize D3D11 headless device\n");
            exitCode = 1;
        } else {
            ImGui_ImplDX11_Init(app.d3d.device.Get(), app.d3d.context.Get());
            loadPreviewFonts();
            if (!app.initTextures(opts.backdropPath) || !app.runHeadlessSuite(opts)) {
                exitCode = 1;
            }
            if (exitCode == 0 && !opts.dumpUiTreePath.empty() && !dumpPreviewUiTree(app, opts.dumpUiTreePath)) {
                exitCode = 1;
            }
            ImGui_ImplDX11_Shutdown();
        }
        auto const elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startTime).count();
        std::printf("Headless capture finished in %lld ms (exit=%d)\n", static_cast<long long>(elapsedMs), exitCode);
    } else {
        exitCode = runInteractiveMode(app, opts);
    }

    app.editorViewModel.resetSession();
    app.editorViewModel.setDomainSubmitter({});
    app.editorRoot.resetVisualState();
    ImGui::DestroyContext();
    std::filesystem::remove_all(tempRoot, ec);
    return exitCode;
}
