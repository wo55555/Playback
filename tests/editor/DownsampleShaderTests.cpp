#include "playback/platform/windows/render/DownsampleShader.h"
#include "playback/exporting/AlphaKey.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string_view>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
using namespace playback::editor::graphics;

int gFailureCount = 0;

void check(bool condition, char const* expr, int line) {
    if (condition) return;
    std::cerr << "FAIL line " << line << ": " << expr << '\n';
    ++gFailureCount;
}

#define CHECK(cond) check((cond), #cond, __LINE__)

ComPtr<ID3DBlob> compileShader() {
    ComPtr<ID3DBlob> shader;
    ComPtr<ID3DBlob> errors;
    HRESULT const    hr = D3DCompile(
        DownsampleShaderSource,
        std::strlen(DownsampleShaderSource),
        nullptr,
        nullptr,
        nullptr,
        DownsampleShaderEntry,
        DownsampleShaderProfile,
        0,
        0,
        &shader,
        &errors
    );
    if (FAILED(hr)) {
        std::cerr << "Downsample shader: " << (errors ? static_cast<char const*>(errors->GetBufferPointer()) : "?")
                  << '\n';
        return nullptr;
    }
    return shader;
}

void testSourceIsHlsl() {
    std::string_view const source{DownsampleShaderSource};
    CHECK(source.find("constexpr") == std::string_view::npos);
    CHECK(source.find("namespace") == std::string_view::npos);
    CHECK(source.find("R\"(") == std::string_view::npos);
    CHECK(source.find("cbuffer Params") != std::string_view::npos);
    CHECK(sizeof(DownsampleShaderParams) == 8 * sizeof(uint32_t));
}

struct Gpu {
    ComPtr<ID3D11Device>        device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11ComputeShader> shader;
};

// Runs the shader on WARP: packed source bytes in, packed RGBA bytes out.
std::vector<uint8_t> dispatch(
    Gpu&                        gpu,
    std::vector<uint8_t> const& source,
    uint32_t                    width,
    uint32_t                    height,
    bool                        bgra,
    uint32_t                    factor,
    bool                        keyed,
    uint32_t                    key
) {
    uint32_t const targetWidth  = width / factor;
    uint32_t const targetHeight = height / factor;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width            = width;
    desc.Height           = height;
    desc.MipLevels        = 1;
    desc.ArraySize        = 1;
    desc.Format           = bgra ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage            = D3D11_USAGE_DEFAULT;
    desc.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA           initial{source.data(), width * 4, 0};
    ComPtr<ID3D11Texture2D>          sourceTexture;
    ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(gpu.device->CreateTexture2D(&desc, &initial, &sourceTexture))
        || FAILED(gpu.device->CreateShaderResourceView(sourceTexture.Get(), nullptr, &srv)))
        return {};

    desc.Width     = targetWidth;
    desc.Height    = targetHeight;
    desc.Format    = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    ComPtr<ID3D11Texture2D>           targetTexture;
    ComPtr<ID3D11UnorderedAccessView> uav;
    if (FAILED(gpu.device->CreateTexture2D(&desc, nullptr, &targetTexture))
        || FAILED(gpu.device->CreateUnorderedAccessView(targetTexture.Get(), nullptr, &uav)))
        return {};

    desc.Usage          = D3D11_USAGE_STAGING;
    desc.BindFlags      = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(gpu.device->CreateTexture2D(&desc, nullptr, &staging))) return {};

    DownsampleShaderParams const params{
        targetWidth,
        targetHeight,
        factor,
        keyed ? 1u : 0u,
        key & 0xFFFFFF,
        playback::exporting::AlphaKeyTolerance,
    };
    D3D11_BUFFER_DESC bufferDesc{};
    bufferDesc.ByteWidth = sizeof(params);
    bufferDesc.Usage     = D3D11_USAGE_IMMUTABLE;
    bufferDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA constants{&params, 0, 0};
    ComPtr<ID3D11Buffer>   buffer;
    if (FAILED(gpu.device->CreateBuffer(&bufferDesc, &constants, &buffer))) return {};

    auto* context = gpu.context.Get();
    context->CSSetShader(gpu.shader.Get(), nullptr, 0);
    context->CSSetShaderResources(0, 1, srv.GetAddressOf());
    context->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
    context->CSSetConstantBuffers(0, 1, buffer.GetAddressOf());
    context->Dispatch((targetWidth + 7) / 8, (targetHeight + 7) / 8, 1);
    ID3D11UnorderedAccessView* noUav = nullptr;
    context->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
    context->CopyResource(staging.Get(), targetTexture.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return {};
    std::vector<uint8_t> output(static_cast<size_t>(targetWidth) * targetHeight * 4);
    for (uint32_t y = 0; y < targetHeight; ++y) {
        std::memcpy(
            output.data() + static_cast<size_t>(y) * targetWidth * 4,
            static_cast<uint8_t const*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
            targetWidth * 4
        );
    }
    context->Unmap(staging.Get(), 0);
    return output;
}

bool withinOne(std::vector<uint8_t> const& a, std::vector<uint8_t> const& b) {
    if (a.size() != b.size() || a.empty()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if ((a[i] > b[i] ? a[i] - b[i] : b[i] - a[i]) > 1) return false;
    }
    return true;
}

// Mostly key with terrain-like colours, the 2x edge case the transparent export produces.
std::vector<uint8_t> scene(uint32_t width, uint32_t height, uint32_t key) {
    std::vector<uint8_t> rgba;
    uint32_t             state = 12345;
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            state = state * 1664525u + 1013904223u;
            if ((state >> 24) % 3 == 0 || x + y < width / 2) {
                rgba.insert(rgba.end(), {uint8_t(key >> 16), uint8_t(key >> 8), uint8_t(key), 255});
            } else {
                rgba.insert(rgba.end(), {uint8_t(state >> 8), uint8_t(state >> 16), uint8_t(state >> 4), 255});
            }
        }
    }
    return rgba;
}

std::vector<uint8_t> swizzle(std::vector<uint8_t> pixels) {
    for (size_t i = 0; i < pixels.size(); i += 4) std::swap(pixels[i], pixels[i + 2]);
    return pixels;
}

std::vector<uint8_t>
cpuKey(std::vector<uint8_t> const& rgba, uint32_t width, uint32_t height, uint32_t factor, uint32_t key) {
    std::vector<uint8_t> output(static_cast<size_t>(width / factor) * (height / factor) * 4);
    playback::exporting::keyDownsampleRows(
        rgba.data(),
        width,
        height,
        width * 4,
        false,
        key,
        output.data(),
        width / factor,
        height / factor,
        0,
        height / factor
    );
    return output;
}

void testShaderMatchesCpu() {
    auto const blob = compileShader();
    CHECK(blob != nullptr);
    if (!blob) return;

    Gpu gpu;
    if (FAILED(D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            0,
            nullptr,
            0,
            D3D11_SDK_VERSION,
            &gpu.device,
            nullptr,
            &gpu.context
        ))
        || FAILED(
            gpu.device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &gpu.shader)
        )) {
        std::cerr << "WARP unavailable, skipping the downsample dispatch checks\n";
        return;
    }

    for (uint32_t const key : {0x00FF00u, 0x87CEEBu}) {
        for (uint32_t const factor : {2u, 3u}) {
            uint32_t const width = 12 * factor, height = 6 * factor;
            auto const     rgba = scene(width, height, key);
            auto const     cpu  = cpuKey(rgba, width, height, factor, key);
            CHECK(withinOne(dispatch(gpu, rgba, width, height, false, factor, true, key), cpu));
            CHECK(withinOne(dispatch(gpu, swizzle(rgba), width, height, true, factor, true, key), cpu));
        }
    }

    // Exact blocks: all key, one key sample of four, and a red-blue mix that ignores the key samples.
    std::vector<uint8_t> const blocks{
        0, 255, 0,   255, 0,  255, 0,   255, 0,  255, 0, 255, 200, 10,  20,  255, 0,  255, 0, 255, 0, 255,
        0, 255, 200, 10,  20, 255, 200, 10,  20, 255, 0, 255, 0,   255, 200, 10,  20, 255, 0, 255, 0, 255,
        0, 0,   0,   255, 10, 20,  240, 255, 0,  255, 0, 255, 0,   255, 0,   255, 0,  0,   0, 255,
    };
    auto const keyed = dispatch(gpu, blocks, 4, 4, false, 2, true, 0x00FF00);
    CHECK(withinOne(keyed, {0, 0, 0, 0, 200, 10, 20, 191, 105, 15, 130, 128, 0, 0, 0, 128}));

    // Without a key it is a plain box average of every channel.
    auto const plain = dispatch(gpu, blocks, 4, 4, false, 2, false, 0);
    CHECK(withinOne(plain, {0, 255, 0, 255, 150, 71, 15, 255, 53, 135, 65, 255, 0, 128, 0, 255}));
}

} // namespace

void runDownsampleShaderTests() {
    gFailureCount = 0;
    testSourceIsHlsl();
    testShaderMatchesCpu();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " DownsampleShader test(s) failed\n";
        std::exit(EXIT_FAILURE);
    }
}
