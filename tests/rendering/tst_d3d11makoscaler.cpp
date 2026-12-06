// Headless GPU regression for MAKO Scaler. Runs the production D3D11 pass on
// WARP and the production libplacebo user shader on Vulkan, and compares both
// to a CPU port of MAKO's spatial_scaling.comp. Also checks letterboxing,
// the restored viewport, dithering and when the scaler activates.
#include "streaming/video/ffmpeg-renderers/d3d11makoscaler.h"
#include "path.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <d3dcompiler.h>
#include <d3d11sdklayers.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/vulkan.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

using Microsoft::WRL::ComPtr;
using Pixel = std::array<float, 4>;

static void require(bool result, const char* message)
{
    if (!result) throw std::runtime_error(message);
}

struct Image {
    int width = 0;
    int height = 0;
    std::vector<Pixel> pixels;

    const Pixel& at(int x, int y) const {
        return pixels[size_t(std::clamp(y, 0, height - 1)) * width + std::clamp(x, 0, width - 1)];
    }
};

// MAKO's sharpened cubic, tension 0.8
static std::array<double, 4> cubicWeights(double f)
{
    const double t = 0.8, f2 = f * f, f3 = f2 * f;
    return {t * (-f + 2 * f2 - f3),
            1 + (t - 3) * f2 + (2 - t) * f3,
            t * f + (3 - 2 * t) * f2 + (t - 2) * f3,
            t * (-f2 + f3)};
}

static double smoothstep(double e0, double e1, double x)
{
    const double t = std::clamp((x - e0) / (e1 - e0), 0.0, 1.0);
    return t * t * (3 - 2 * t);
}

static double luma(const std::array<double, 4>& c)
{
    return 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2];
}

// Both shaders snap a position within 1/256 of a texel onto it, so a pixel that
// sits exactly on a texel uses the same 2x2 neighborhood on every GPU
static double snapToTexel(double position)
{
    const double nearest = std::floor(position + 0.5);
    return std::abs(position - nearest) <= 1.0 / 256 ? nearest : position;
}

// spatial_scaling.comp in double precision, with the folded linear samples
// written out as the 16 taps they stand for
static std::array<double, 3> reference(const Image& src, int dw, int dh, int ox, int oy, double sharpness)
{
    const double sx = snapToTexel((ox + 0.5) * src.width / dw - 0.5);
    const double sy = snapToTexel((oy + 0.5) * src.height / dh - 0.5);
    const int bx = int(std::floor(sx)), by = int(std::floor(sy));
    const double fx = sx - bx, fy = sy - by;
    const auto hw = cubicWeights(fx), vw = cubicWeights(fy);

    std::array<double, 4> reconstructed{};
    for (int j = 0; j < 4; ++j) {
        for (int i = 0; i < 4; ++i) {
            const Pixel& p = src.at(bx - 1 + i, by - 1 + j);
            for (int c = 0; c < 4; ++c) reconstructed[c] += hw[i] * vw[j] * p[c];
        }
    }

    auto load = [&](int x, int y) {
        const Pixel& p = src.at(x, y);
        return std::array<double, 4>{p[0], p[1], p[2], p[3]};
    };
    const auto c00 = load(bx, by), c10 = load(bx + 1, by), c01 = load(bx, by + 1), c11 = load(bx + 1, by + 1);
    std::array<double, 4> bilinear{}, lo{}, hi{}, average{};
    for (int c = 0; c < 4; ++c) {
        const double top = c00[c] + (c10[c] - c00[c]) * fx;
        const double bottom = c01[c] + (c11[c] - c01[c]) * fx;
        bilinear[c] = top + (bottom - top) * fy;
        lo[c] = std::min(std::min(c00[c], c10[c]), std::min(c01[c], c11[c]));
        hi[c] = std::max(std::max(c00[c], c10[c]), std::max(c01[c], c11[c]));
        reconstructed[c] = std::clamp(reconstructed[c], lo[c], hi[c]);
        average[c] = 0.25 * (c00[c] + c10[c] + c01[c] + c11[c]);
    }

    const double l00 = luma(c00), l10 = luma(c10), l01 = luma(c01), l11 = luma(c11);
    const double contrast = std::max(std::max(l00, l10), std::max(l01, l11)) -
                            std::min(std::min(l00, l10), std::min(l01, l11));
    const double ringingRisk = smoothstep(0.06, 0.30, contrast);
    const double horizontalEdge = std::abs(l10 - l00) + std::abs(l11 - l01);
    const double verticalEdge = std::abs(l01 - l00) + std::abs(l11 - l10);
    const double confidence = std::abs(horizontalEdge - verticalEdge) / (horizontalEdge + verticalEdge + 0.0001);
    const double gain = 3.0 * sharpness * (0.18 + (0.32 - 0.18) * confidence) * (1.0 + (0.55 - 1.0) * ringingRisk);
    const double envelope = 3.0 * (0.02 + contrast * 0.08);

    std::array<double, 3> result{};
    for (int c = 0; c < 3; ++c) {
        const double base = reconstructed[c] + (bilinear[c] - reconstructed[c]) * ringingRisk * 0.22;
        const double sharpened = base + (base - average[c]) * gain;
        result[c] = std::clamp(sharpened, lo[c] - envelope, hi[c] + envelope);
    }
    return result;
}

// Values the intermediate stores exactly, so the copy into it is lossless
static float quantize(float value, int levels)
{
    return std::round(std::clamp(value, 0.0f, 1.0f) * levels) / levels;
}

static Image pattern(int kind, int width, int height, int levels)
{
    Image image{width, height, std::vector<Pixel>(size_t(width) * height)};
    uint32_t seed = 0x2545F491u;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            Pixel p{};
            if (kind == 0) {
                // Hard edges: one-pixel lines, a white block and a dark field
                const bool line = (x % 4 == 1) || (y % 5 == 2);
                const bool block = x > width / 3 && x < width * 2 / 3 && y > height / 3 && y < height * 2 / 3;
                const float v = block ? 1.0f : (line ? 0.85f : 0.08f);
                p = {v, block ? 1.0f : v * 0.5f, line ? 0.2f : 0.9f, 1};
            }
            else if (kind == 1) {
                for (int c = 0; c < 3; ++c) {
                    seed = seed * 1664525u + 1013904223u;
                    p[c] = float(seed >> 8) / float(1u << 24);
                }
                p[3] = 1;
            }
            else {
                p = {float(x) / std::max(width - 1, 1), float(y) / std::max(height - 1, 1),
                     float(x + y) / std::max(width + height - 2, 1), 1};
            }
            for (int c = 0; c < 3; ++c) p[c] = quantize(p[c], levels);
            image.pixels[size_t(y) * width + x] = p;
        }
    }
    return image;
}

struct Gpu {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11InfoQueue> debug;
    ComPtr<ID3D11VertexShader> vertex;
    ComPtr<ID3D11PixelShader> copy;
    ComPtr<ID3D11InputLayout> layout;
    ComPtr<ID3D11Buffer> indices;
    ComPtr<ID3D11RasterizerState> rasterizer;
    ComPtr<ID3D11SamplerState> sampler;
    pl_vulkan vk = nullptr;
    pl_renderer renderer = nullptr;
    pl_log log = nullptr;
    HMODULE loader = nullptr;

    Gpu() {
        D3D_FEATURE_LEVEL level;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                      D3D11_CREATE_DEVICE_DEBUG, nullptr, 0, D3D11_SDK_VERSION,
                                      &device, &level, &context);
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                   D3D11_SDK_VERSION, &device, &level, &context);
        }
        require(SUCCEEDED(hr), "WARP device creation failed");
        device.As(&debug);
        const QByteArray code = Path::readDataFile("d3d11_vertex.fxc");
        require(SUCCEEDED(device->CreateVertexShader(code.data(), code.size(), nullptr, &vertex)), "vertex shader failed");
        D3D11_INPUT_ELEMENT_DESC elements[] = {
            {"POSITION",0,DXGI_FORMAT_R32G32_FLOAT,0,0,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"TEXCOORD",0,DXGI_FORMAT_R32G32_FLOAT,0,8,D3D11_INPUT_PER_VERTEX_DATA,0}
        };
        require(SUCCEEDED(device->CreateInputLayout(elements, 2, code.data(), code.size(), &layout)), "input layout failed");
        const char* copyCode = "Texture2D<float4> tex:register(t0); float4 main(float4 p:SV_POSITION):SV_TARGET { return tex.Load(int3(int2(p.xy),0)); }";
        ComPtr<ID3DBlob> blob, errors;
        require(SUCCEEDED(D3DCompile(copyCode, std::strlen(copyCode), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &blob, &errors)), "copy shader compile failed");
        require(SUCCEEDED(device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &copy)), "copy shader failed");
        const uint16_t values[] = {0,1,2,2,1,3};
        D3D11_BUFFER_DESC ib{};
        ib.ByteWidth = sizeof(values); ib.Usage = D3D11_USAGE_IMMUTABLE; ib.BindFlags = D3D11_BIND_INDEX_BUFFER;
        D3D11_SUBRESOURCE_DATA data{}; data.pSysMem = values;
        require(SUCCEEDED(device->CreateBuffer(&ib, &data, &indices)), "index buffer failed");
        D3D11_RASTERIZER_DESC rs{};
        rs.FillMode = D3D11_FILL_SOLID; rs.CullMode = D3D11_CULL_NONE; rs.DepthClipEnable = TRUE;
        require(SUCCEEDED(device->CreateRasterizerState(&rs, &rasterizer)), "rasterizer failed");
        // The renderer's common pixel sampler
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxAnisotropy = 1; sd.ComparisonFunc = D3D11_COMPARISON_ALWAYS; sd.MaxLOD = D3D11_FLOAT32_MAX;
        require(SUCCEEDED(device->CreateSamplerState(&sd, &sampler)), "sampler failed");

        loader = LoadLibraryW(L"vulkan-1.dll");
        require(loader != nullptr, "Vulkan loader unavailable");
        pl_log_params logging{}; logging.log_cb = pl_log_simple; logging.log_level = PL_LOG_WARN;
        log = pl_log_create(PL_API_VER, &logging);
        pl_vulkan_params vulkan = pl_vulkan_default_params;
        vulkan.get_proc_addr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader,"vkGetInstanceProcAddr"));
        vk = pl_vulkan_create(log, &vulkan);
        require(vk != nullptr, "Vulkan/libplacebo device creation failed");
        renderer = pl_renderer_create(log, vk->gpu);
        require(renderer != nullptr, "libplacebo renderer creation failed");
    }
    ~Gpu() {
        if (renderer) pl_renderer_destroy(&renderer);
        if (vk) pl_vulkan_destroy(&vk);
        if (log) pl_log_destroy(&log);
        if (loader) FreeLibrary(loader);
    }

    // The production user shader, with the renderer's sharpness substitution
    const pl_hook* loadHook(int sharpness) {
        QFile file(QStringLiteral("enhancer/MAKO/MakoScaler.glsl"));
        require(file.open(QIODevice::ReadOnly), "MakoScaler.glsl not found");
        QByteArray shader = file.readAll();
        static const QByteArray defaultSharpness = "#define SHARPNESS 0.80";
        require(shader.count(defaultSharpness) == 1, "MakoScaler.glsl has no unique sharpness line");
        shader.replace(defaultSharpness, "#define SHARPNESS " + QByteArray::number(sharpness / 100.0, 'f', 2));
        const pl_hook* hook = pl_mpv_user_shader_parse(vk->gpu, shader.constData(), shader.size());
        require(hook != nullptr, "libplacebo could not parse MakoScaler.glsl");
        return hook;
    }

    std::vector<Pixel> placebo(const Image& image, int dw, int dh, const pl_hook* hook) {
        pl_tex_params params{};
        params.w = image.width; params.h = image.height;
        params.format = pl_find_named_fmt(vk->gpu, "rgba32f");
        params.sampleable = true; params.initial_data = image.pixels.data();
        pl_tex source = pl_tex_create(vk->gpu, &params);
        params.w = dw; params.h = dh; params.initial_data = nullptr;
        params.renderable = true; params.host_readable = true;
        pl_tex target = pl_tex_create(vk->gpu, &params);
        require(source && target, "libplacebo texture creation failed");
        pl_frame src{}, dst{};
        src.num_planes = dst.num_planes = 1;
        src.planes[0].texture = source; dst.planes[0].texture = target;
        src.planes[0].components = dst.planes[0].components = 3;
        for (int c = 0; c < 3; ++c) src.planes[0].component_mapping[c] = dst.planes[0].component_mapping[c] = c;
        src.repr.sys = dst.repr.sys = PL_COLOR_SYSTEM_RGB;
        src.repr.levels = dst.repr.levels = PL_COLOR_LEVELS_FULL;
        src.color.primaries = dst.color.primaries = PL_COLOR_PRIM_BT_709;
        src.color.transfer = dst.color.transfer = PL_COLOR_TRC_GAMMA22;
        pl_render_params render = pl_render_fast_params;
        render.force_low_bit_depth_fbos = false;
        render.hooks = &hook;
        render.num_hooks = 1;
        require(pl_render_image(renderer, &src, &dst, &render), "libplacebo render failed");
        std::vector<Pixel> result(size_t(dw) * dh);
        pl_tex_transfer_params read{}; read.tex = target; read.ptr = result.data();
        require(pl_tex_download(vk->gpu, &read), "libplacebo readback failed");
        pl_tex_destroy(vk->gpu, &source); pl_tex_destroy(vk->gpu, &target);
        return result;
    }

    // Draws through the production upscaler into a letterboxed float target
    // and returns the destination rectangle
    std::vector<Pixel> draw(D3D11MakoScaler& scaler, const Image& image, int dw, int dh,
                            bool pq, bool dither, float levels) {
        const int sw = image.width, sh = image.height;
        context->ClearState();
        if (debug) debug->ClearStoredMessages();
        require(scaler.configure(device.Get(), context.Get(), sw, sh, 3, 2, dw, dh, 1, 1) && scaler.active(), "scaler configure failed");
        context->IASetInputLayout(layout.Get());
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->IASetIndexBuffer(indices.Get(), DXGI_FORMAT_R16_UINT, 0);
        context->VSSetShader(vertex.Get(), nullptr, 0);
        context->RSSetState(rasterizer.Get());
        context->PSSetSamplers(0, 1, sampler.GetAddressOf());
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = sw; desc.Height = sh; desc.ArraySize = desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_IMMUTABLE; desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA upload{}; upload.pSysMem = image.pixels.data(); upload.SysMemPitch = sw * sizeof(Pixel);
        ComPtr<ID3D11Texture2D> source, output, staging;
        ComPtr<ID3D11ShaderResourceView> sourceView;
        ComPtr<ID3D11RenderTargetView> outputView;
        require(SUCCEEDED(device->CreateTexture2D(&desc, &upload, &source)) &&
                SUCCEEDED(device->CreateShaderResourceView(source.Get(), nullptr, &sourceView)), "upload failed");
        // Stands in for the color conversion pass
        scaler.beginSourcePass(context.Get());
        context->PSSetShader(copy.Get(), nullptr, 0);
        context->PSSetShaderResources(0, 1, sourceView.GetAddressOf());
        context->DrawIndexed(6, 0, 0);
        ID3D11ShaderResourceView* nullView = nullptr;
        context->PSSetShaderResources(0, 1, &nullView);
        desc.Width = dw + 6; desc.Height = dh + 4; desc.Usage = D3D11_USAGE_DEFAULT; desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        require(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &output)) &&
                SUCCEEDED(device->CreateRenderTargetView(output.Get(), nullptr, &outputView)), "output target failed");
        const float border[] = {.125f, .25f, .375f, 1};
        context->ClearRenderTargetView(outputView.Get(), border);
        // Dither inputs: a fixed threshold of one half and no grain, so the
        // expected result is plain rounding
        ComPtr<ID3D11Texture2D> thresholds;
        ComPtr<ID3D11ShaderResourceView> thresholdView;
        ComPtr<ID3D11Buffer> ditherConstants;
        if (dither) {
            D3D11_TEXTURE2D_DESC threshold{};
            threshold.Width = threshold.Height = threshold.ArraySize = threshold.MipLevels = 1;
            threshold.Format = DXGI_FORMAT_R32_FLOAT; threshold.SampleDesc.Count = 1;
            threshold.Usage = D3D11_USAGE_IMMUTABLE; threshold.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            const float half = .5f; D3D11_SUBRESOURCE_DATA td{}; td.pSysMem = &half; td.SysMemPitch = sizeof(float);
            require(SUCCEEDED(device->CreateTexture2D(&threshold, &td, &thresholds)) &&
                    SUCCEEDED(device->CreateShaderResourceView(thresholds.Get(), nullptr, &thresholdView)), "threshold texture failed");
            ID3D11ShaderResourceView* views[] = {thresholdView.Get(), thresholdView.Get()};
            context->PSSetShaderResources(3, 2, views);
            const float zeros[8] = {};
            D3D11_BUFFER_DESC cb{}; cb.ByteWidth = sizeof(zeros); cb.Usage = D3D11_USAGE_IMMUTABLE; cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            D3D11_SUBRESOURCE_DATA cd{}; cd.pSysMem = zeros;
            require(SUCCEEDED(device->CreateBuffer(&cb, &cd, &ditherConstants)), "dither constants failed");
            context->PSSetConstantBuffers(1, 1, ditherConstants.GetAddressOf());
        }
        D3D11_VIEWPORT viewport{0, 0, float(dw + 6), float(dh + 4), 0, 1};
        scaler.scale(context.Get(), outputView.Get(), pq, dither, levels, viewport);
        D3D11_VIEWPORT restored{}; UINT count = 1; context->RSGetViewports(&count, &restored);
        require(restored.Width == viewport.Width && restored.Height == viewport.Height &&
                restored.TopLeftX == 0 && restored.TopLeftY == 0, "overlay viewport not restored");
        desc.Usage = D3D11_USAGE_STAGING; desc.BindFlags = 0; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        require(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &staging)), "staging failed");
        context->CopyResource(staging.Get(), output.Get());
        D3D11_MAPPED_SUBRESOURCE mapping{};
        require(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapping)), "readback failed");
        std::vector<Pixel> result(size_t(dw) * dh);
        for (int y = 0; y < dh + 4; ++y) {
            auto row = reinterpret_cast<const Pixel*>(static_cast<const char*>(mapping.pData) + size_t(y) * mapping.RowPitch);
            for (int x = 0; x < dw + 6; ++x) {
                if (x >= 3 && x < dw + 3 && y >= 2 && y < dh + 2) result[size_t(y - 2) * dw + x - 3] = row[x];
                else require(row[x] == Pixel{border[0], border[1], border[2], border[3]}, "letterbox modified");
            }
        }
        context->Unmap(staging.Get(), 0);
        if (debug) {
            for (UINT64 i = 0; i < debug->GetNumStoredMessagesAllowedByRetrievalFilter(); ++i) {
                SIZE_T bytes = 0; debug->GetMessage(i, nullptr, &bytes);
                std::vector<char> storage(bytes); auto message = reinterpret_cast<D3D11_MESSAGE*>(storage.data());
                debug->GetMessage(i, message, &bytes);
                if (message->Severity <= D3D11_MESSAGE_SEVERITY_WARNING) {
                    std::fprintf(stderr, "D3D11: %s\n", message->pDescription);
                    require(false, "GPU validation message");
                }
            }
        }
        return result;
    }
};

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    require(argc == 2, "Pass the app/shaders directory as the sole argument");
    QDir::setCurrent(QString::fromLocal8Bit(argv[1]));
    try {
        Gpu gpu;
        int cases = 0;
        double worstD3d11 = 0, worstPlacebo = 0;
        // 17x9 -> 64x35 puts output row 17 exactly on source row 4, and the
        // transposed size does the same for a column
        const std::array<std::array<int, 4>, 6> sizes = {{
            {16, 10, 40, 25}, {32, 18, 48, 27}, {17, 9, 64, 35}, {9, 17, 35, 64},
            {20, 20, 21, 21}, {3, 2, 12, 8}
        }};
        const int sharpnessSettings[] = {0, 50, 80, 100};

        // The D3D11 pass against the CPU reference, for both intermediates
        for (bool tenBit : {false, true}) {
            const int levels = tenBit ? 1023 : 255;
            for (int sharpness : sharpnessSettings) {
                D3D11MakoScaler scaler;
                require(scaler.initialize(gpu.device.Get(), tenBit, sharpness), "scaler shader load failed");
                for (const auto& size : sizes) {
                    for (int kind = 0; kind < 3; ++kind) {
                        const Image input = pattern(kind, size[0], size[1], levels);
                        const int dw = size[2], dh = size[3];
                        // pq only changes the dither depth: MAKO keeps the encoding
                        for (int mode = 0; mode < 3; ++mode) {
                            const bool dither = mode > 0, pq = mode == 2;
                            const float ditherLevels = pq ? 1023.f : 255.f;
                            const auto actual = gpu.draw(scaler, input, dw, dh, pq, dither, ditherLevels);
                            double error = 0;
                            for (int y = 0; y < dh; ++y) for (int x = 0; x < dw; ++x) {
                                const auto expected = reference(input, dw, dh, x, y, sharpness / 100.0);
                                const Pixel& got = actual[size_t(y) * dw + x];
                                require(got[3] == 1.0f, "alpha is not opaque");
                                for (int c = 0; c < 3; ++c) {
                                    double want = std::clamp(expected[c], 0.0, 1.0);
                                    if (dither) want = std::floor(want * ditherLevels + .5) / ditherLevels;
                                    require(std::isfinite(got[c]), "non-finite output");
                                    error = std::max(error, std::abs(double(got[c]) - want));
                                }
                            }
                            // Rounding can land one step away when the
                            // filtered value sits on a boundary
                            const double limit = dither ? 1.0 / ditherLevels + 1e-5 : 0.004;
                            if (qEnvironmentVariableIsSet("MAKO_TEST_VERBOSE")) {
                                std::printf("tenBit=%d sharpness=%d pattern=%d %dx%d->%dx%d mode=%d error=%.6f\n",
                                            tenBit, sharpness, kind, size[0], size[1], dw, dh, mode, error);
                            }
                            else if (error > limit) {
                                std::fprintf(stderr, "D3D11 tenBit=%d sharpness=%d pattern=%d %dx%d->%dx%d mode=%d error=%.6f\n",
                                             tenBit, sharpness, kind, size[0], size[1], dw, dh, mode, error);
                                require(false, "D3D11 differs from the CPU reference");
                            }
                            if (!dither) worstD3d11 = std::max(worstD3d11, error);
                            ++cases;
                        }
                    }
                }
                // Activation follows the shared enlargement rule
                require(scaler.configure(gpu.device.Get(), gpu.context.Get(), 32, 20, 0, 0, 32, 20, 1, 1) && !scaler.active(), "native size scaled");
                require(scaler.configure(gpu.device.Get(), gpu.context.Get(), 32, 20, 0, 0, 16, 10, 1, 1) && !scaler.active(), "reduction scaled");
                require(scaler.configure(gpu.device.Get(), gpu.context.Get(), 0, 0, 0, 0, 0, 0, 1, 1) && !scaler.active(), "zero size scaled");
                require(scaler.configure(gpu.device.Get(), gpu.context.Get(), 32, 20, 0, 0, 33, 20, 1, 1) && scaler.active(), "slight enlargement not scaled");
                ++cases;
            }
        }

        // The libplacebo user shader against the same reference. libplacebo
        // keeps the hook's images in half floats, whose step is 1/2048 near
        // 1.0, and sharpening amplifies the rounding of the input. 0.003 stays
        // under an 8-bit step, while a wrong tap or 2x2 neighborhood costs
        // 0.02 or more.
        for (int sharpness : sharpnessSettings) {
            const pl_hook* hook = gpu.loadHook(sharpness);
            for (const auto& size : sizes) {
                for (int kind = 0; kind < 3; ++kind) {
                    const Image input = pattern(kind, size[0], size[1], 1 << 20);
                    const int dw = size[2], dh = size[3];
                    const auto actual = gpu.placebo(input, dw, dh, hook);
                    double error = 0;
                    int worstX = 0, worstY = 0, worstC = 0;
                    for (int y = 0; y < dh; ++y) for (int x = 0; x < dw; ++x) {
                        const auto expected = reference(input, dw, dh, x, y, sharpness / 100.0);
                        for (int c = 0; c < 3; ++c) {
                            const double got = std::clamp(double(actual[size_t(y) * dw + x][c]), 0.0, 1.0);
                            const double difference = std::abs(got - std::clamp(expected[c], 0.0, 1.0));
                            if (difference > error) {
                                error = difference; worstX = x; worstY = y; worstC = c;
                            }
                        }
                    }
                    if (qEnvironmentVariableIsSet("MAKO_TEST_VERBOSE")) {
                        const auto expected = reference(input, dw, dh, worstX, worstY, sharpness / 100.0);
                        std::printf("libplacebo sharpness=%d pattern=%d %dx%d->%dx%d error=%.6f at (%d,%d) c%d got %.5f want %.5f\n",
                                    sharpness, kind, size[0], size[1], dw, dh, error, worstX, worstY, worstC,
                                    actual[size_t(worstY) * dw + worstX][worstC], expected[worstC]);
                    }
                    else if (error > 0.003) {
                        std::fprintf(stderr, "libplacebo sharpness=%d pattern=%d %dx%d->%dx%d error=%.6f\n",
                                     sharpness, kind, size[0], size[1], dw, dh, error);
                        require(false, "libplacebo hook differs from the CPU reference");
                    }
                    worstPlacebo = std::max(worstPlacebo, error);
                    ++cases;
                }
            }
            // The hook must not run when the output isn't larger
            const Image input = pattern(1, 24, 16, 1 << 20);
            const auto same = gpu.placebo(input, 24, 16, hook);
            for (size_t p = 0; p < same.size(); ++p) {
                for (int c = 0; c < 3; ++c) require(std::abs(same[p][c] - input.pixels[p][c]) < .002, "hook changed a native-size frame");
            }
            ++cases;
            pl_mpv_user_shader_destroy(&hook);
        }

        std::printf("PASS: %d MAKO Scaler cases. Largest difference from the CPU reference: D3D11 %.6f, libplacebo %.6f. D3D11 debug layer %s\n",
                    cases, worstD3d11, worstPlacebo, gpu.debug ? "enabled" : "unavailable");
        return 0;
    }
    catch (const std::exception& e) { std::fprintf(stderr, "FAIL: %s\n", e.what()); return 1; }
}
