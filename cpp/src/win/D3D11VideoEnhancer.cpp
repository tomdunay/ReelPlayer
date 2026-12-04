#include "win/D3D11VideoEnhancer.h"
#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace reel {

namespace {

template <typename T>
static inline void safeRelease(T*& p) {
    if (p) { p->Release(); p = nullptr; }
}

// Fullscreen triangle vertex shader (no vertex buffer required)
static constexpr const char* kVertexShaderHlsl = R"(
struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut main(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.uv = uv;
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}
)";

// High-quality GPU enhancement pixel shader:
//   1. Aspect-preserving letterboxing
//   2. 5-tap Catmull-Rom bicubic upscaling (sharp, ringing-free magnification)
//   3. Multi-tap thresholded gradient debanding (removes 8-bit MP4 blocking)
//   4. AMD FidelityFX CAS (Contrast-Adaptive Sharpening with halo suppression)
//   5. Subtle S-curve micro-contrast & perceptual vibrance (skin-tone friendly)
//   6. Optional live Before/After split-screen comparison
static constexpr const char* kPixelShaderHlsl = R"(
Texture2D<float4> srcTex : register(t0);
SamplerState sampLinear  : register(s0);

cbuffer EnhanceCB : register(b0) {
    float2 srcSize;
    float2 invSrcSize;
    float2 dstSize;
    float  sharpenAmount;
    float  debandAmount;
    float  contrastAmount;
    float  vibranceAmount;
    float  splitCompare;
    float  bicubicWeight;
    float4 uvRect; // left, top, width, height in [0..1]
};

float luma(float3 c) {
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

// Fast 5-tap Catmull-Rom bicubic filter (Jorge Jimenez / MJP)
float3 sampleCatmullRom(float2 uv) {
    float2 samplePos = uv * srcSize;
    float2 texPos1 = floor(samplePos - 0.5) + 0.5;
    float2 f = samplePos - texPos1;

    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);

    float2 w12 = w1 + w2;
    float2 offset12 = w2 / max(w12, 1e-5);

    float2 texPos0  = (texPos1 - 1.0) * invSrcSize;
    float2 texPos3  = (texPos1 + 2.0) * invSrcSize;
    float2 texPos12 = (texPos1 + offset12) * invSrcSize;

    float3 result = 0.0;
    result += srcTex.SampleLevel(sampLinear, float2(texPos12.x, texPos0.y),  0).rgb * (w12.x * w0.y);
    result += srcTex.SampleLevel(sampLinear, float2(texPos0.x,  texPos12.y), 0).rgb * (w0.x  * w12.y);
    result += srcTex.SampleLevel(sampLinear, float2(texPos12.x, texPos12.y), 0).rgb * (w12.x * w12.y);
    result += srcTex.SampleLevel(sampLinear, float2(texPos3.x,  texPos12.y), 0).rgb * (w3.x  * w12.y);
    result += srcTex.SampleLevel(sampLinear, float2(texPos12.x, texPos3.y),  0).rgb * (w12.x * w3.y);

    float weightSum = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return saturate(result / max(weightSum, 1e-5));
}

// Hash for subtle deband dithering
float hash12(float2 p) {
    float3 p3 = frac(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}

// Thresholded gradient debanding: smooths flat quantized bands while leaving edges untouched
float3 applyDeband(float3 center, float2 uv, float amount) {
    if (amount <= 0.001) return center;
    float angle = hash12(uv * dstSize) * 6.2831853;
    float2 dir = float2(cos(angle), sin(angle));
    float2 ortho = float2(-dir.y, dir.x);
    float2 rad = invSrcSize * (2.5 + 3.5 * amount);

    float3 s1 = srcTex.SampleLevel(sampLinear, uv + dir   * rad, 0).rgb;
    float3 s2 = srcTex.SampleLevel(sampLinear, uv - dir   * rad, 0).rgb;
    float3 s3 = srcTex.SampleLevel(sampLinear, uv + ortho * rad, 0).rgb;
    float3 s4 = srcTex.SampleLevel(sampLinear, uv - ortho * rad, 0).rgb;

    float3 avg = 0.25 * (s1 + s2 + s3 + s4);
    float3 diff = abs(center - avg);
    float maxDiff = max(diff.r, max(diff.g, diff.b));
    float threshold = 0.014 + 0.022 * amount;
    float blend = smoothstep(threshold, threshold * 0.25, maxDiff) * (0.65 * amount);
    float dither = (hash12(uv * dstSize + 17.3) - 0.5) * (1.0 / 255.0) * amount;
    return saturate(lerp(center, avg, blend) + dither);
}

// AMD FidelityFX CAS (Contrast-Adaptive Sharpening) in approximate linear light
float3 applyCAS(float3 center, float2 uv, float sharpness) {
    if (sharpness <= 0.001) return center;

    float3 a = srcTex.SampleLevel(sampLinear, uv + float2(-invSrcSize.x, -invSrcSize.y), 0).rgb;
    float3 b = srcTex.SampleLevel(sampLinear, uv + float2( 0.0,          -invSrcSize.y), 0).rgb;
    float3 c = srcTex.SampleLevel(sampLinear, uv + float2( invSrcSize.x, -invSrcSize.y), 0).rgb;
    float3 d = srcTex.SampleLevel(sampLinear, uv + float2(-invSrcSize.x,  0.0),          0).rgb;
    float3 e = center;
    float3 f = srcTex.SampleLevel(sampLinear, uv + float2( invSrcSize.x,  0.0),          0).rgb;
    float3 g = srcTex.SampleLevel(sampLinear, uv + float2(-invSrcSize.x,  invSrcSize.y), 0).rgb;
    float3 h = srcTex.SampleLevel(sampLinear, uv + float2( 0.0,           invSrcSize.y), 0).rgb;
    float3 i = srcTex.SampleLevel(sampLinear, uv + float2( invSrcSize.x,  invSrcSize.y), 0).rgb;

    // Approximate linear light (gamma 2.0) for cleaner sharpening without dark-edge crush
    a *= a; b *= b; c *= c; d *= d; e *= e; f *= f; g *= g; h *= h; i *= i;

    float3 mnRGB = min(min(min(d, e), min(f, b)), h);
    float3 mnRGB2 = min(mnRGB, min(min(a, c), min(g, i)));
    mnRGB += mnRGB2;

    float3 mxRGB = max(max(max(d, e), max(f, b)), h);
    float3 mxRGB2 = max(mxRGB, max(max(a, c), max(g, i)));
    mxRGB += mxRGB2;

    float3 rcpMRGB = rcp(max(mxRGB, 1e-5));
    float3 ampRGB = saturate(min(mnRGB, 2.0 - mxRGB) * rcpMRGB);
    ampRGB = sqrt(ampRGB);

    float peak = -rcp(lerp(8.0, 5.0, saturate(sharpness)));
    float3 wRGB = ampRGB * peak;
    float3 rcpWeightRGB = rcp(1.0 + 4.0 * wRGB);

    float3 outLinear = saturate(((b + d + f + h) * wRGB + e) * rcpWeightRGB);
    return sqrt(outLinear);
}

// Subtle perceptual micro-contrast + skin-tone-safe vibrance
float3 applyColorEnhance(float3 col, float contrastAmt, float vibranceAmt) {
    if (contrastAmt > 0.001) {
        // Gentle S-curve centered around midtones (preserves deep shadows and bright highlights)
        float3 sCurve = col * col * (3.0 - 2.0 * col);
        col = lerp(col, sCurve, contrastAmt * 0.28);
    }
    if (vibranceAmt > 0.001) {
        float lum = luma(col);
        float maxC = max(col.r, max(col.g, col.b));
        float minC = min(col.r, min(col.g, col.b));
        float sat = maxC - minC;
        // Boost muted colors more than already-saturated colors (prevents clipping/neon skin)
        float boost = vibranceAmt * 0.42 * (1.0 - sat);
        col = saturate(lerp(float3(lum, lum, lum), col, 1.0 + boost));
    }
    return col;
}

float4 main(float4 pos : SV_Position, float2 screenUv : TEXCOORD0) : SV_Target {
    // Letterbox / pillarbox outside video rect
    float2 vUv = (screenUv - uvRect.xy) / max(uvRect.zw, 1e-5);
    if (vUv.x < 0.0 || vUv.x > 1.0 || vUv.y < 0.0 || vUv.y > 1.0) {
        return float4(0.0, 0.0, 0.0, 1.0);
    }

    // Split-screen Before/After comparison mode
    if (splitCompare > 0.5) {
        float dividerDist = abs(screenUv.x - 0.5) * dstSize.x;
        if (dividerDist < 1.25) {
            return float4(0.08, 0.72, 0.65, 1.0); // ReelPlayer teal divider
        }
        if (screenUv.x < 0.5) {
            return float4(srcTex.SampleLevel(sampLinear, vUv, 0).rgb, 1.0);
        }
    }

    float3 raw = srcTex.SampleLevel(sampLinear, vUv, 0).rgb;
    float3 baseCol = (bicubicWeight > 0.001) ? lerp(raw, sampleCatmullRom(vUv), bicubicWeight) : raw;
    float3 col = applyDeband(baseCol, vUv, debandAmount);
    col = applyCAS(col, vUv, sharpenAmount);
    col = applyColorEnhance(col, contrastAmount, vibranceAmount);
    return float4(saturate(col), 1.0);
}
)";

} // namespace

const wchar_t* VideoEnhanceParams::presetName(VideoEnhancePreset p) {
    switch (p) {
        case VideoEnhancePreset::Clarity:   return L"Clarity (CAS + Bicubic)";
        case VideoEnhancePreset::Vivid:     return L"Vivid (CAS + Vibrance)";
        case VideoEnhancePreset::Cinema:    return L"Cinema (Deband + Soft CAS)";
        case VideoEnhancePreset::MaxDetail: return L"Max Detail (Strong CAS)";
        default:                            return L"Off";
    }
}

VideoEnhancePreset VideoEnhanceParams::clampPreset(int v) {
    if (v < 0 || v > static_cast<int>(VideoEnhancePreset::MaxDetail)) return VideoEnhancePreset::Off;
    return static_cast<VideoEnhancePreset>(v);
}

float VideoEnhanceParams::clampStrength(float s) {
    return std::clamp(s, 0.0f, 1.0f);
}

D3D11VideoEnhancer::D3D11VideoEnhancer() = default;

D3D11VideoEnhancer::~D3D11VideoEnhancer() {
    shutdown();
}

bool D3D11VideoEnhancer::init(HWND targetHwnd) {
    if (_initialized.load(std::memory_order_acquire)) return true;
    if (!targetHwnd || !IsWindow(targetHwnd)) return false;

    _hwnd = targetHwnd;
    _stopping.store(false, std::memory_order_release);

    if (!initDeviceAndShaders(targetHwnd)) {
        releaseDevice();
        return false;
    }

    _initialized.store(true, std::memory_order_release);
    _renderThread = std::thread([this] { renderLoop(); });
    return true;
}

void D3D11VideoEnhancer::shutdown() {
    if (!_initialized.exchange(false, std::memory_order_acq_rel)) return;
    _stopping.store(true, std::memory_order_release);
    _renderCv.notify_all();
    if (_renderThread.joinable()) _renderThread.join();
    releaseDevice();
    {
        std::lock_guard lk(_frameMtx);
        _staging[0].clear();
        _staging[1].clear();
        _hasFrame = false;
        _videoW = 0;
        _videoH = 0;
        _videoPitch = 0;
    }
    _hwnd = nullptr;
}

void D3D11VideoEnhancer::setParams(const VideoEnhanceParams& params) {
    {
        std::lock_guard lk(_frameMtx);
        _params = params;
        _params.strength = VideoEnhanceParams::clampStrength(_params.strength);
        _paramsDirty = true;
    }
    _renderCv.notify_one();
}

VideoEnhanceParams D3D11VideoEnhancer::params() const {
    std::lock_guard lk(_frameMtx);
    return _params;
}

void D3D11VideoEnhancer::notifyResize() {
    if (!_initialized.load(std::memory_order_acquire)) return;
    {
        std::lock_guard lk(_frameMtx);
        _resizeDirty = true;
    }
    _renderCv.notify_one();
}

void D3D11VideoEnhancer::clearScreen() {
    if (!_initialized.load(std::memory_order_acquire)) return;
    {
        std::lock_guard lk(_frameMtx);
        _hasFrame = false;
        _clearRequested = true;
    }
    _renderCv.notify_one();
}

bool D3D11VideoEnhancer::initDeviceAndShaders(HWND hwnd) {
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
    D3D_FEATURE_LEVEL chosen{};
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
        levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
        &_device, &chosen, &_ctx);
    if (FAILED(hr) || !_device || !_ctx) return false;

    IDXGIDevice* dxgiDev = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIFactory2* factory = nullptr;
    hr = _device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev));
    if (SUCCEEDED(hr) && dxgiDev) hr = dxgiDev->GetAdapter(&adapter);
    if (SUCCEEDED(hr) && adapter) hr = adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory));
    if (FAILED(hr) || !factory) {
        safeRelease(factory);
        safeRelease(adapter);
        safeRelease(dxgiDev);
        return false;
    }

    RECT rc{};
    GetClientRect(hwnd, &rc);
    UINT w = std::max<UINT>(1, static_cast<UINT>(rc.right - rc.left));
    UINT h = std::max<UINT>(1, static_cast<UINT>(rc.bottom - rc.top));

    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = w;
    scd.Height = h;
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.Scaling = DXGI_SCALING_STRETCH;
    scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

    hr = factory->CreateSwapChainForHwnd(_device, hwnd, &scd, nullptr, nullptr, &_swapChain);
    if (FAILED(hr)) {
        // Fallback for older drivers that don't support FLIP_DISCARD
        scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        scd.BufferCount = 1;
        hr = factory->CreateSwapChainForHwnd(_device, hwnd, &scd, nullptr, nullptr, &_swapChain);
    }
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    safeRelease(factory);
    safeRelease(adapter);
    safeRelease(dxgiDev);
    if (FAILED(hr) || !_swapChain) return false;

    _swapW = w;
    _swapH = h;
    if (!ensureSwapChainSize(w, h)) return false;

    // Compile HLSL shaders
    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    ID3DBlob* errBlob = nullptr;
    hr = D3DCompile(kVertexShaderHlsl, std::strlen(kVertexShaderHlsl), "ReelEnhanceVS", nullptr, nullptr,
                    "main", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &errBlob);
    safeRelease(errBlob);
    if (FAILED(hr) || !vsBlob) {
        safeRelease(vsBlob);
        return false;
    }
    hr = _device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &_vs);
    safeRelease(vsBlob);
    if (FAILED(hr) || !_vs) return false;

    hr = D3DCompile(kPixelShaderHlsl, std::strlen(kPixelShaderHlsl), "ReelEnhancePS", nullptr, nullptr,
                    "main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob, &errBlob);
    safeRelease(errBlob);
    if (FAILED(hr) || !psBlob) {
        safeRelease(psBlob);
        return false;
    }
    hr = _device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &_ps);
    safeRelease(psBlob);
    if (FAILED(hr) || !_ps) return false;

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(ShaderConstants);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(_device->CreateBuffer(&cbd, nullptr, &_cb)) || !_cb) return false;

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(_device->CreateSamplerState(&sd, &_samplerLinear)) || !_samplerLinear) return false;

    return true;
}

void D3D11VideoEnhancer::releaseDevice() {
    safeRelease(_srcSrv);
    safeRelease(_srcTex);
    safeRelease(_samplerLinear);
    safeRelease(_cb);
    safeRelease(_ps);
    safeRelease(_vs);
    safeRelease(_rtv);
    safeRelease(_swapChain);
    safeRelease(_ctx);
    safeRelease(_device);
    _swapW = _swapH = _texW = _texH = 0;
}

bool D3D11VideoEnhancer::ensureSwapChainSize(UINT w, UINT h) {
    if (!_swapChain || !_device) return false;
    w = std::max<UINT>(1, w);
    h = std::max<UINT>(1, h);
    if (!_rtv || w != _swapW || h != _swapH) {
        safeRelease(_rtv);
        if (w != _swapW || h != _swapH) {
            HRESULT hr = _swapChain->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0);
            if (FAILED(hr)) return false;
            _swapW = w;
            _swapH = h;
        }
        ID3D11Texture2D* backBuf = nullptr;
        if (FAILED(_swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuf))) || !backBuf) {
            return false;
        }
        HRESULT hr = _device->CreateRenderTargetView(backBuf, nullptr, &_rtv);
        backBuf->Release();
        if (FAILED(hr) || !_rtv) return false;
    }
    return true;
}

bool D3D11VideoEnhancer::ensureSourceTexture(UINT w, UINT h) {
    if (!_device || w == 0 || h == 0) return false;
    if (_srcTex && _srcSrv && w == _texW && h == _texH) return true;

    safeRelease(_srcSrv);
    safeRelease(_srcTex);

    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DYNAMIC;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    if (FAILED(_device->CreateTexture2D(&td, nullptr, &_srcTex)) || !_srcTex) return false;
    if (FAILED(_device->CreateShaderResourceView(_srcTex, nullptr, &_srcSrv)) || !_srcSrv) {
        safeRelease(_srcTex);
        return false;
    }
    _texW = w;
    _texH = h;
    return true;
}

void D3D11VideoEnhancer::renderLoop() {
    uint64_t lastRenderedSeq = 0;
    while (!_stopping.load(std::memory_order_acquire)) {
        bool doUpload = false;
        bool doRender = false;
        bool doClear = false;
        {
            std::unique_lock lk(_frameMtx);
            _renderCv.wait(lk, [this, lastRenderedSeq] {
                return _stopping.load(std::memory_order_acquire) ||
                       _frameSeq != lastRenderedSeq ||
                       _paramsDirty ||
                       _resizeDirty ||
                       _clearRequested;
            });
            if (_stopping.load(std::memory_order_acquire)) break;
            if (_clearRequested) {
                _clearRequested = false;
                doClear = true;
            }
            if (_frameSeq != lastRenderedSeq) {
                lastRenderedSeq = _frameSeq;
                doUpload = true;
                doRender = true;
            }
            if (_paramsDirty || _resizeDirty) {
                _paramsDirty = false;
                _resizeDirty = false;
                if (_hasFrame) doRender = true;
            }
        }
        if (doClear) {
            renderFrame(false, true);
        } else if (doRender) {
            renderFrame(doUpload, false);
        }
    }
}

void D3D11VideoEnhancer::renderFrame(bool uploadNewFrame, bool clearOnly) {
    if (!_ctx || !_swapChain || !_hwnd || !IsWindow(_hwnd)) return;

    RECT rc{};
    GetClientRect(_hwnd, &rc);
    UINT dstW = std::max<UINT>(1, static_cast<UINT>(rc.right - rc.left));
    UINT dstH = std::max<UINT>(1, static_cast<UINT>(rc.bottom - rc.top));
    if (!ensureSwapChainSize(dstW, dstH)) return;

    if (clearOnly) {
        float black[4] = { 0, 0, 0, 1 };
        _ctx->OMSetRenderTargets(1, &_rtv, nullptr);
        _ctx->ClearRenderTargetView(_rtv, black);
        _swapChain->Present(0, 0);
        return;
    }

    VideoEnhanceParams p;
    UINT vw = 0, vh = 0;
    {
        std::lock_guard lk(_frameMtx);
        if (!_hasFrame || _videoW == 0 || _videoH == 0) return;
        p = _params;
        vw = _videoW;
        vh = _videoH;
        if (uploadNewFrame) {
            const auto& buf = _staging[_readyIdx];
            if (buf.size() >= static_cast<size_t>(_videoPitch) * vh && ensureSourceTexture(vw, vh)) {
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (SUCCEEDED(_ctx->Map(_srcTex, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                    const uint8_t* src = buf.data();
                    uint8_t* dst = static_cast<uint8_t*>(mapped.pData);
                    UINT rowBytes = vw * 4;
                    if (mapped.RowPitch == _videoPitch) {
                        std::memcpy(dst, src, static_cast<size_t>(_videoPitch) * vh);
                    } else {
                        for (UINT y = 0; y < vh; ++y) {
                            std::memcpy(dst + static_cast<size_t>(y) * mapped.RowPitch,
                                        src + static_cast<size_t>(y) * _videoPitch,
                                        rowBytes);
                        }
                    }
                    _ctx->Unmap(_srcTex, 0);
                }
            }
        }
    }

    if (!_srcSrv) return;

    // Map preset + strength to shader parameters
    float s = VideoEnhanceParams::clampStrength(p.strength);
    float sharpen = 0.0f, deband = 0.0f, contrast = 0.0f, vibrance = 0.0f, bicubic = 0.0f;
    switch (p.preset) {
        case VideoEnhancePreset::Clarity:
            sharpen = 0.65f * s;
            deband = 0.35f * s;
            contrast = 0.12f * s;
            vibrance = 0.08f * s;
            bicubic = 1.0f;
            break;
        case VideoEnhancePreset::Vivid:
            sharpen = 0.72f * s;
            deband = 0.40f * s;
            contrast = 0.55f * s;
            vibrance = 0.78f * s;
            bicubic = 1.0f;
            break;
        case VideoEnhancePreset::Cinema:
            sharpen = 0.40f * s;
            deband = 0.85f * s;
            contrast = 0.30f * s;
            vibrance = 0.22f * s;
            bicubic = 1.0f;
            break;
        case VideoEnhancePreset::MaxDetail:
            sharpen = 1.00f * s;
            deband = 0.45f * s;
            contrast = 0.42f * s;
            vibrance = 0.28f * s;
            bicubic = 1.0f;
            break;
        case VideoEnhancePreset::Off:
        default:
            break;
    }

    // Only apply Catmull-Rom bicubic when actually upscaling (or close to 1:1)
    if (dstW < vw && dstH < vh) bicubic = 0.0f;

    // Compute aspect-preserving letterbox rect in [0..1] screen UV space
    float videoAspect = static_cast<float>(vw) / static_cast<float>(vh);
    float dstAspect = static_cast<float>(dstW) / static_cast<float>(dstH);
    float uvW = 1.0f, uvH = 1.0f, uvL = 0.0f, uvT = 0.0f;
    if (dstAspect > videoAspect) {
        uvW = videoAspect / dstAspect;
        uvL = (1.0f - uvW) * 0.5f;
    } else if (dstAspect < videoAspect) {
        uvH = dstAspect / videoAspect;
        uvT = (1.0f - uvH) * 0.5f;
    }

    ShaderConstants sc{};
    sc.srcSize[0] = static_cast<float>(vw);
    sc.srcSize[1] = static_cast<float>(vh);
    sc.invSrcSize[0] = 1.0f / static_cast<float>(vw);
    sc.invSrcSize[1] = 1.0f / static_cast<float>(vh);
    sc.dstSize[0] = static_cast<float>(dstW);
    sc.dstSize[1] = static_cast<float>(dstH);
    sc.sharpenAmount = sharpen;
    sc.debandAmount = deband;
    sc.contrastAmount = contrast;
    sc.vibranceAmount = vibrance;
    sc.splitCompare = p.splitCompare ? 1.0f : 0.0f;
    sc.bicubicWeight = bicubic;
    sc.uvRect[0] = uvL;
    sc.uvRect[1] = uvT;
    sc.uvRect[2] = uvW;
    sc.uvRect[3] = uvH;

    D3D11_MAPPED_SUBRESOURCE cbMap{};
    if (SUCCEEDED(_ctx->Map(_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &cbMap))) {
        std::memcpy(cbMap.pData, &sc, sizeof(sc));
        _ctx->Unmap(_cb, 0);
    }

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(dstW);
    vp.Height = static_cast<float>(dstH);
    vp.MaxDepth = 1.0f;

    _ctx->OMSetRenderTargets(1, &_rtv, nullptr);
    _ctx->RSSetViewports(1, &vp);
    _ctx->IASetInputLayout(nullptr);
    _ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    _ctx->VSSetShader(_vs, nullptr, 0);
    _ctx->PSSetShader(_ps, nullptr, 0);
    _ctx->PSSetConstantBuffers(0, 1, &_cb);
    _ctx->PSSetShaderResources(0, 1, &_srcSrv);
    _ctx->PSSetSamplers(0, 1, &_samplerLinear);
    _ctx->Draw(3, 0);

    ID3D11ShaderResourceView* nullSrv = nullptr;
    _ctx->PSSetShaderResources(0, 1, &nullSrv);
    _swapChain->Present(0, 0);
}

// ============================================================================
// libVLC vmem callbacks
// ============================================================================

unsigned D3D11VideoEnhancer::vlcSetup(void** opaque, char* chroma, unsigned* width, unsigned* height,
                                      unsigned* pitches, unsigned* lines) {
    auto* self = static_cast<D3D11VideoEnhancer*>(*opaque);
    if (!self || !width || !height || *width == 0 || *height == 0) return 0;

    std::memcpy(chroma, "RV32", 4);
    unsigned w = *width;
    unsigned h = *height;
    unsigned pitch = w * 4;
    pitches[0] = pitch;
    lines[0] = h;

    std::lock_guard lk(self->_frameMtx);
    self->_videoW = w;
    self->_videoH = h;
    self->_videoPitch = pitch;
    size_t bytes = static_cast<size_t>(pitch) * h;
    self->_staging[0].resize(bytes);
    self->_staging[1].resize(bytes);
    self->_writeIdx = 0;
    self->_readyIdx = 1;
    self->_hasFrame = false;
    return 1;
}

void D3D11VideoEnhancer::vlcCleanup(void* opaque) {
    auto* self = static_cast<D3D11VideoEnhancer*>(opaque);
    if (self) self->clearScreen();
}

void* D3D11VideoEnhancer::vlcLock(void* opaque, void** planes) {
    auto* self = static_cast<D3D11VideoEnhancer*>(opaque);
    if (!self) return nullptr;
    self->_frameMtx.lock();
    planes[0] = self->_staging[self->_writeIdx].data();
    return nullptr;
}

void D3D11VideoEnhancer::vlcUnlock(void* opaque, void* /*picture*/, void* const* /*planes*/) {
    auto* self = static_cast<D3D11VideoEnhancer*>(opaque);
    if (!self) return;
    self->_readyIdx = self->_writeIdx;
    self->_writeIdx ^= 1;
    self->_hasFrame = true;
    ++self->_frameSeq;
    self->_frameMtx.unlock();
}

void D3D11VideoEnhancer::vlcDisplay(void* opaque, void* /*picture*/) {
    auto* self = static_cast<D3D11VideoEnhancer*>(opaque);
    if (self) self->_renderCv.notify_one();
}

} // namespace reel
