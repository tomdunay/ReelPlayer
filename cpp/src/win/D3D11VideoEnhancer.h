#pragma once
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace reel {

enum class VideoEnhancePreset : int {
    Off = 0,
    Clarity = 1,   // AMD FidelityFX CAS + Catmull-Rom Bicubic Upscale + gentle Deband
    Vivid = 2,     // CAS + Bicubic + Deband + Perceptual Vibrance + Micro-Contrast
    Cinema = 3,    // Strong Deband + Soft Adaptive Sharpen + Shadow/Highlight Clarity
    MaxDetail = 4, // Strong CAS + Bicubic + Deband + High Local Clarity
};

struct VideoEnhanceParams {
    VideoEnhancePreset preset = VideoEnhancePreset::Off;
    float strength = 0.75f; // 0.0 .. 1.0
    bool splitCompare = false;

    static const wchar_t* presetName(VideoEnhancePreset p);
    static VideoEnhancePreset clampPreset(int v);
    static float clampStrength(float s);
};

/// Real-time Direct3D 11 HLSL GPU video enhancer for MainWindow.
/// Receives decoded BGRA frames via libVLC vmem callbacks, uploads to a dynamic D3D11 texture,
/// and runs a multi-stage HLSL pixel shader (Catmull-Rom bicubic upscale, gradient debanding,
/// AMD FidelityFX CAS contrast-adaptive sharpening, micro-contrast, and perceptual vibrance)
/// directly on the GPU with instant, zero-stutter parameter updates.
class D3D11VideoEnhancer {
public:
    D3D11VideoEnhancer();
    ~D3D11VideoEnhancer();

    D3D11VideoEnhancer(const D3D11VideoEnhancer&) = delete;
    D3D11VideoEnhancer& operator=(const D3D11VideoEnhancer&) = delete;

    bool init(HWND targetHwnd);
    void shutdown();
    bool isInitialized() const { return _initialized.load(std::memory_order_acquire); }

    void setParams(const VideoEnhanceParams& params);
    VideoEnhanceParams params() const;
    void notifyResize();
    void clearScreen();

    // Static libVLC vmem callbacks (pass `this` as opaque)
    static unsigned vlcSetup(void** opaque, char* chroma, unsigned* width, unsigned* height,
                             unsigned* pitches, unsigned* lines);
    static void vlcCleanup(void* opaque);
    static void* vlcLock(void* opaque, void** planes);
    static void vlcUnlock(void* opaque, void* picture, void* const* planes);
    static void vlcDisplay(void* opaque, void* picture);

private:
    struct ShaderConstants {
        float srcSize[2];       // video width, height
        float invSrcSize[2];    // 1/width, 1/height
        float dstSize[2];       // swapchain width, height
        float sharpenAmount;    // 0..1 CAS strength
        float debandAmount;     // 0..1 deband strength
        float contrastAmount;   // 0..1 micro-contrast
        float vibranceAmount;   // 0..1 perceptual vibrance
        float splitCompare;     // 0 or 1
        float bicubicWeight;    // 0..1 Catmull-Rom upscale weight
        float uvRect[4];        // letterboxed rect in NDC/UV: left, top, width, height
    };

    bool initDeviceAndShaders(HWND hwnd);
    void releaseDevice();
    bool ensureSwapChainSize(UINT w, UINT h);
    bool ensureSourceTexture(UINT w, UINT h);
    void renderLoop();
    void renderFrame(bool uploadNewFrame, bool clearOnly);

    HWND _hwnd = nullptr;
    std::atomic<bool> _initialized{ false };
    std::atomic<bool> _stopping{ false };

    // Staging buffers shared between libVLC decode thread and D3D11 render thread
    mutable std::mutex _frameMtx;
    std::condition_variable _renderCv;
    std::vector<uint8_t> _staging[2];
    int _writeIdx = 0;
    int _readyIdx = 1;
    UINT _videoW = 0;
    UINT _videoH = 0;
    UINT _videoPitch = 0;
    uint64_t _frameSeq = 0;
    bool _hasFrame = false;
    bool _paramsDirty = false;
    bool _resizeDirty = false;
    bool _clearRequested = false;
    VideoEnhanceParams _params;

    // D3D11 objects (owned exclusively by _renderThread once started)
    ID3D11Device* _device = nullptr;
    ID3D11DeviceContext* _ctx = nullptr;
    IDXGISwapChain1* _swapChain = nullptr;
    ID3D11RenderTargetView* _rtv = nullptr;
    ID3D11VertexShader* _vs = nullptr;
    ID3D11PixelShader* _ps = nullptr;
    ID3D11Buffer* _cb = nullptr;
    ID3D11SamplerState* _samplerLinear = nullptr;
    ID3D11Texture2D* _srcTex = nullptr;
    ID3D11ShaderResourceView* _srcSrv = nullptr;
    UINT _swapW = 0;
    UINT _swapH = 0;
    UINT _texW = 0;
    UINT _texH = 0;

    std::thread _renderThread;
};

} // namespace reel
