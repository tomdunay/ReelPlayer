#include "ui/FastCurateWindow.h"
#include "core/StrUtil.h"
#include "core/TimeFormat.h"
#include "ui/Dialogs.h"
#include "win/WinInterop.h"
#include <dwmapi.h>
#include <shellapi.h>
#include <windowsx.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>

namespace fs = std::filesystem;

namespace reel {

namespace {
constexpr float kToolbarH = 48.0f;
constexpr float kGridPad = 10.0f;
constexpr float kTileGap = 8.0f;
constexpr float kTileHeaderH = 30.0f;

static inline D2D1_COLOR_F rgba(uint32_t hex, float a = 1.0f) {
    return D2D1::ColorF(
        ((hex >> 16) & 0xFF) / 255.0f,
        ((hex >> 8) & 0xFF) / 255.0f,
        (hex & 0xFF) / 255.0f,
        a);
}

static inline bool ptInRect(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

template <typename T>
static inline void safeRelease(T*& p) {
    if (p) { p->Release(); p = nullptr; }
}

static inline float dpiScaleFor(HWND hwnd) {
    UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 96;
    return dpi > 0 ? static_cast<float>(dpi) / 96.0f : 1.0f;
}

static bool recycleFileSilent(const std::wstring& path) {
    std::wstring doubleNull = path;
    doubleNull.push_back(L'\0');
    doubleNull.push_back(L'\0');

    for (int attempt = 0; attempt < 5; ++attempt) {
        SHFILEOPSTRUCTW op{};
        op.hwnd = nullptr;
        op.wFunc = FO_DELETE;
        op.pFrom = doubleNull.c_str();
        op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
        int res = SHFileOperationW(&op);
        if (res == 0 && !op.fAnyOperationsAborted) return true;
        std::error_code ec;
        if (!fs::exists(path, ec)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
    }
    return false;
}
} // namespace

FastCurateWindow::FastCurateWindow(HINSTANCE hInst, D2DContext& d2d, const AppSettings& settings, bool darkTheme)
    : _hInst(hInst),
      _d2d(d2d),
      _darkTheme(darkTheme),
      _hwDecodeMode(settings.hwDecodeMode),
      _hardwareDecoding(settings.hardwareDecoding),
      _fileCachingMs(std::clamp(settings.fileCachingMs, 50, 10000)),
      _initFolder(settings.lastFolder) {
    std::vector<int> dummyStart, dummyStop;
    _session.setSlotCount(settings.fastCurateCount, dummyStart, dummyStop);
}

FastCurateWindow::~FastCurateWindow() {
    closeNow();
    if (_worker.joinable()) {
        {
            std::lock_guard lk(_wMtx);
            _wStopping = true;
        }
        _wCv.notify_all();
        _worker.join();
    }
    releaseBarTarget();
    releaseTarget();
}

bool FastCurateWindow::create(HWND referenceOwner) {
    static bool registered = false;
    const wchar_t* cls = L"ReelFastCurateWindow";
    const wchar_t* vidCls = L"ReelFastCurateVideo";
    const wchar_t* barCls = L"ReelFastCurateTileBar";
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &FastCurateWindow::wndProc;
        wc.hInstance = _hInst;
        wc.hIcon = LoadIconW(_hInst, L"IDI_ICON1");
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = cls;
        RegisterClassExW(&wc);

        WNDCLASSEXW vwc{};
        vwc.cbSize = sizeof(vwc);
        vwc.lpfnWndProc = DefWindowProcW;
        vwc.hInstance = _hInst;
        vwc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        vwc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        vwc.lpszClassName = vidCls;
        RegisterClassExW(&vwc);

        WNDCLASSEXW bwc{};
        bwc.cbSize = sizeof(bwc);
        bwc.lpfnWndProc = &FastCurateWindow::tileBarWndProc;
        bwc.hInstance = _hInst;
        bwc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        bwc.lpszClassName = barCls;
        RegisterClassExW(&bwc);
        registered = true;
    }

    int w = 1280;
    int h = 800;
    int x = CW_USEDEFAULT;
    int y = CW_USEDEFAULT;
    HMONITOR mon = MonitorFromWindow(referenceOwner ? referenceOwner : GetDesktopWindow(), MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (GetMonitorInfoW(mon, &mi)) {
        int mw = mi.rcWork.right - mi.rcWork.left;
        int mh = mi.rcWork.bottom - mi.rcWork.top;
        w = std::min(w, std::max(720, mw - 80));
        h = std::min(h, std::max(520, mh - 80));
        x = mi.rcWork.left + (mw - w) / 2;
        y = mi.rcWork.top + (mh - h) / 2;
    }

    _hwnd = CreateWindowExW(
        0, cls, L"Fast Curate \u2014 Reel Player",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        x, y, w, h,
        nullptr, nullptr, _hInst, this);
    if (!_hwnd) return false;

    WinInterop::setDarkTitleBar(_hwnd, _darkTheme);
    _tileBarHwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        barCls, L"", WS_POPUP,
        0, 0, 200, 34,
        _hwnd, nullptr, _hInst, this);
    if (_tileBarHwnd) {
        SetLayeredWindowAttributes(_tileBarHwnd, 0, 238, LWA_ALPHA);
        WinInterop::setWindowRoundedAndBackdrop(_tileBarHwnd, true);
    }

    ensureTileWindows(_session.slotCount());
    startWorker();
    postWorker([this] { workerEnsureVlc(); });
    SetTimer(_hwnd, TimerHoverProgressId, 60, nullptr);
    return true;
}

void FastCurateWindow::showAndFocus() {
    if (!_hwnd) return;
    if (IsIconic(_hwnd)) ShowWindow(_hwnd, SW_RESTORE);
    else ShowWindow(_hwnd, SW_SHOW);
    SetForegroundWindow(_hwnd);
    redraw();
}

void FastCurateWindow::setDarkTheme(bool dark) {
    _darkTheme = dark;
    if (_hwnd) {
        WinInterop::setDarkTitleBar(_hwnd, _darkTheme);
        redraw();
    }
}

void FastCurateWindow::closeNow() {
    if (!_hwnd) return;
    if (!_closing) {
        beginAsyncClose();
    }
    // Pump messages briefly so libVLC stop never deadlocks on child HWND SendMessage during app shutdown.
    ULONGLONG start = GetTickCount64();
    MSG msg{};
    while (_hwnd && !_closeReady && GetTickCount64() - start < 2500) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (_hwnd && !_closeReady) Sleep(10);
    }
    if (_hwnd) {
        DestroyWindow(_hwnd);
        _hwnd = nullptr;
    }
}

void FastCurateWindow::beginAsyncClose() {
    if (_closing || !_hwnd) return;
    _closing = true;
    ++_generation;
    KillTimer(_hwnd, TimerMuteEnforceId);
    KillTimer(_hwnd, TimerStatusClearId);
    KillTimer(_hwnd, TimerHoverProgressId);
    hideTileBar();
    ShowWindow(_hwnd, SW_HIDE);

    HWND target = _hwnd;
    postWorker([this, target] {
        workerStopAll(true);
        if (target && IsWindow(target)) {
            PostMessageW(target, WM_APP_CLOSE_READY, 0, 0);
        }
    });
}

void FastCurateWindow::startWorker() {
    if (_worker.joinable()) return;
    _wStopping = false;
    _worker = std::thread([this] { workerLoop(); });
}

void FastCurateWindow::postWorker(std::function<void()> fn) {
    {
        std::lock_guard lk(_wMtx);
        if (_wStopping) return;
        _wQueue.push_back(std::move(fn));
    }
    _wCv.notify_one();
}

void FastCurateWindow::workerLoop() {
    while (true) {
        std::function<void()> task;
        {
            std::unique_lock lk(_wMtx);
            _wCv.wait(lk, [this] { return _wStopping || !_wQueue.empty(); });
            if (_wStopping && _wQueue.empty()) break;
            task = std::move(_wQueue.front());
            _wQueue.pop_front();
        }
        if (task) task();
    }
    workerStopAll(true);
}

void FastCurateWindow::workerEnsureVlc() {
    if (_vlc) return;
    std::string hw = "any";
    if (!_hardwareDecoding || _hwDecodeMode == L"Off") hw = "none";
    else if (_hwDecodeMode == L"D3D11") hw = "d3d11va";
    else if (_hwDecodeMode == L"DXVA2") hw = "dxva2";

    std::vector<std::string> opts = {
        "--no-video-title-show",
        "--no-snapshot-preview",
        "--no-stats",
        "--no-osd",
        "--no-sub-autodetect-file",
        // DirectSound gives each libvlc_media_player_t an independent audio stream & volume/mute,
        // whereas Windows MMDevice/WASAPI shares a single process-wide volume/mute across all players!
        "--aout=directsound",
        "--avcodec-hw=" + hw,
        "--avcodec-threads=0",
        "--avcodec-fast",
        "--file-caching=" + std::to_string(_fileCachingMs),
        "--quiet",
    };
    std::vector<const char*> argv;
    argv.reserve(opts.size());
    for (const auto& o : opts) argv.push_back(o.c_str());
    _vlc = libvlc_new(static_cast<int>(argv.size()), argv.data());
}

void FastCurateWindow::workerStopSlot(int slotIndex) {
    if (slotIndex < 0 || slotIndex >= static_cast<int>(_workerSlots.size())) return;
    auto& ws = _workerSlots[slotIndex];
    if (ws.mp) {
        libvlc_media_player_stop(ws.mp);
        libvlc_media_player_set_media(ws.mp, nullptr);
        libvlc_media_player_set_hwnd(ws.mp, nullptr);
        libvlc_media_player_release(ws.mp);
        ws.mp = nullptr;
    }
    if (ws.media) {
        libvlc_media_release(ws.media);
        ws.media = nullptr;
    }
}

void FastCurateWindow::workerPlaySlot(int slotIndex, HWND videoHwnd, const std::wstring& path, bool muted, bool paused) {
    workerEnsureVlc();
    if (!_vlc || slotIndex < 0) return;
    if (slotIndex >= static_cast<int>(_workerSlots.size())) {
        _workerSlots.resize(slotIndex + 1);
    }
    workerStopSlot(slotIndex);
    if (path.empty() || !videoHwnd || !IsWindow(videoHwnd)) return;

    std::string utf8Path = toUtf8(path);
    libvlc_media_t* m = libvlc_media_new_path(_vlc, utf8Path.c_str());
    if (!m) return;
    libvlc_media_add_option(m, ":input-repeat=65535");
    libvlc_media_add_option(m, ":no-sub-autodetect-file");

    libvlc_media_player_t* mp = libvlc_media_player_new_from_media(m);
    if (!mp) {
        libvlc_media_release(m);
        return;
    }

    libvlc_media_player_set_hwnd(mp, videoHwnd);
    libvlc_audio_set_mute(mp, muted ? 1 : 0);
    libvlc_audio_set_volume(mp, muted ? 0 : 80);
    libvlc_media_player_play(mp);
    libvlc_audio_set_mute(mp, muted ? 1 : 0);
    libvlc_audio_set_volume(mp, muted ? 0 : 80);
    if (paused) libvlc_media_player_set_pause(mp, 1);

    _workerSlots[slotIndex].mp = mp;
    _workerSlots[slotIndex].media = m;
}

void FastCurateWindow::workerStopAll(bool releaseInstance) {
    for (int i = 0; i < static_cast<int>(_workerSlots.size()); ++i) {
        workerStopSlot(i);
    }
    _workerSlots.clear();
    if (releaseInstance && _vlc) {
        libvlc_release(_vlc);
        _vlc = nullptr;
    }
}

void FastCurateWindow::ensureTileWindows(int count) {
    int clamped = FastCurateSession::clampSlotCount(count);
    // Pool child HWNDs (grow only, hide excess) so a video HWND is never destroyed while libVLC is stopping on it.
    while (static_cast<int>(_tiles.size()) < clamped) {
        TileUi t;
        t.videoHwnd = CreateWindowExW(
            0, L"ReelFastCurateVideo", L"",
            WS_CHILD | WS_CLIPSIBLINGS,
            0, 0, 1, 1, _hwnd, nullptr, _hInst, nullptr);
        _tiles.push_back(t);
    }
    for (int i = clamped; i < static_cast<int>(_tiles.size()); ++i) {
        _tiles[i].deleting = false;
        if (_tiles[i].videoHwnd) ShowWindow(_tiles[i].videoHwnd, SW_HIDE);
    }
}

void FastCurateWindow::ensureTarget() {
    if (_rt || !_hwnd || !_d2d.d2d) return;
    RECT rc{};
    GetClientRect(_hwnd, &rc);
    D2D1_SIZE_U sz = D2D1::SizeU(std::max<LONG>(1, rc.right), std::max<LONG>(1, rc.bottom));
    if (SUCCEEDED(_d2d.d2d->CreateHwndRenderTarget(
            D2D1::RenderTargetProperties(),
            D2D1::HwndRenderTargetProperties(_hwnd, sz),
            &_rt)) && _rt) {
        float dpi = dpiScaleFor(_hwnd) * 96.0f;
        _rt->SetDpi(dpi, dpi);
        _rt->CreateSolidColorBrush(rgba(0xFFFFFF), &_brush);
    }
}

void FastCurateWindow::releaseTarget() {
    safeRelease(_brush);
    safeRelease(_rt);
}

void FastCurateWindow::redraw() {
    if (_hwnd && IsWindowVisible(_hwnd)) InvalidateRect(_hwnd, nullptr, FALSE);
}

void FastCurateWindow::updateTitle() {
    if (!_hwnd) return;
    if (!_session.hasFolder()) {
        SetWindowTextW(_hwnd, L"Fast Curate \u2014 Reel Player");
        return;
    }
    std::wstring name = fs::path(_session.folder()).filename().wstring();
    if (name.empty()) name = _session.folder();
    SetWindowTextW(_hwnd, (L"Fast Curate \u2014 " + name + L" \u2014 Reel Player").c_str());
}

void FastCurateWindow::setStatusMessage(const std::wstring& msg, bool isError) {
    _statusMessage = msg;
    _statusIsError = isError;
    if (_hwnd) {
        KillTimer(_hwnd, TimerStatusClearId);
        if (!msg.empty()) SetTimer(_hwnd, TimerStatusClearId, 3500, nullptr);
    }
    redraw();
}

void FastCurateWindow::selectFolder() {
    std::wstring startDir = _session.hasFolder() ? _session.folder() : _initFolder;
    if (auto folder = Dialogs::openFolder(_hwnd, startDir, L"Select folder for Fast Curate")) {
        loadFolder(*folder);
    }
}

void FastCurateWindow::loadFolder(const std::wstring& folder) {
    _initFolder = folder;
    if (_cb.onFolderChanged) _cb.onFolderChanged(folder);

    ++_generation;
    auto videos = FastCurateSession::enumerateVideos(folder);
    int count = _session.slotCount();
    _session.load(folder, std::move(videos), count);
    ensureTileWindows(count);
    for (auto& t : _tiles) t.deleting = false;
    _pausedAll = false;

    // Stop any previous playback first
    postWorker([this] { workerStopAll(false); });

    RECT rc{};
    GetClientRect(_hwnd, &rc);
    float scale = dpiScaleFor(_hwnd);
    computeLayout(rc.right / scale, rc.bottom / scale);
    syncVideoChildWindows();

    // Start playing the first N videos simultaneously (all non-hovered slots muted)
    bool paused = _pausedAll;
    for (int i = 0; i < _session.slotCount(); ++i) {
        const auto& path = _session.slotPath(i);
        if (!path.empty()) {
            HWND vh = _tiles[i].videoHwnd;
            bool muted = shouldSlotBeMuted(i);
            postWorker([this, i, vh, path, muted, paused] {
                workerPlaySlot(i, vh, path, muted, paused);
            });
        }
    }

    scheduleAudioEnforce();
    if (_session.totalInitial() == 0) {
        setStatusMessage(L"No video files found in this folder", true);
    } else {
        setStatusMessage(L"Loaded " + std::to_wstring(_session.totalInitial()) + L" videos");
    }
    updateTitle();
    redraw();
}

void FastCurateWindow::changeSlotCount(int newCount) {
    int clamped = FastCurateSession::clampSlotCount(newCount);
    if (clamped == _session.slotCount()) return;

    std::vector<int> startSlots, stopSlots;
    _session.setSlotCount(clamped, startSlots, stopSlots);
    if (_cb.onCountChanged) _cb.onCountChanged(clamped);

    // Stop excess slots before destroying their child HWNDs
    for (int idx : stopSlots) {
        postWorker([this, idx] { workerStopSlot(idx); });
    }

    ensureTileWindows(clamped);
    RECT rc{};
    GetClientRect(_hwnd, &rc);
    float scale = dpiScaleFor(_hwnd);
    computeLayout(rc.right / scale, rc.bottom / scale);
    syncVideoChildWindows();

    bool paused = _pausedAll;
    for (int idx : startSlots) {
        const auto& path = _session.slotPath(idx);
        if (!path.empty() && idx < static_cast<int>(_tiles.size())) {
            _tiles[idx].deleting = false;
            HWND vh = _tiles[idx].videoHwnd;
            bool muted = shouldSlotBeMuted(idx);
            postWorker([this, idx, vh, path, muted, paused] {
                workerPlaySlot(idx, vh, path, muted, paused);
            });
        }
    }
    if (!startSlots.empty()) scheduleAudioEnforce();
    redraw();
}

void FastCurateWindow::promptSlotCount() {
    auto res = Dialogs::promptText(
        _hwnd,
        L"Fast Curate \u2014 Video Count",
        L"Number of simultaneous videos (1\u201316):",
        std::to_wstring(_session.slotCount()),
        false);
    if (!res) return;
    try {
        int val = std::stoi(*res);
        changeSlotCount(val);
    } catch (...) {
        setStatusMessage(L"Enter a number from 1 to 16", true);
    }
}

void FastCurateWindow::triggerDeleteSlot(int slotIndex) {
    if (slotIndex < 0 || slotIndex >= static_cast<int>(_tiles.size())) return;
    if (_tiles[slotIndex].deleting) return;
    const std::wstring path = _session.slotPath(slotIndex);
    if (path.empty()) return;

    _tiles[slotIndex].deleting = true;
    redraw();

    // Release file from main player too if it happens to be open there
    if (_cb.onBeforeDelete) _cb.onBeforeDelete(path);

    int gen = _generation;
    HWND target = _hwnd;
    postWorker([this, slotIndex, gen, path, target] {
        workerStopSlot(slotIndex);
        bool ok = recycleFileSilent(path);
        auto* msg = new DeleteResultMsg{ slotIndex, gen, path, ok };
        if (!target || !IsWindow(target) || !PostMessageW(target, WM_APP_DELETE_DONE, 0, reinterpret_cast<LPARAM>(msg))) {
            delete msg;
        }
    });
}

void FastCurateWindow::advanceOldestVideo() {
    if (!_session.hasFolder() || _session.activeCount() == 0) return;

    auto res = _session.advanceOldest([this](int idx) {
        return idx >= 0 && idx < static_cast<int>(_tiles.size()) && _tiles[idx].deleting;
    });
    if (res.slotIndex < 0 || res.slotIndex >= static_cast<int>(_tiles.size())) return;

    int idx = res.slotIndex;
    syncVideoChildWindows();
    if (!res.nextPath.empty()) {
        HWND vh = _tiles[idx].videoHwnd;
        std::wstring nextPath = res.nextPath;
        bool muted = shouldSlotBeMuted(idx);
        bool paused = _pausedAll;
        postWorker([this, idx, vh, nextPath, muted, paused] {
            workerPlaySlot(idx, vh, nextPath, muted, paused);
        });
        scheduleAudioEnforce();
    } else {
        postWorker([this, idx] { workerStopSlot(idx); });
    }

    setStatusMessage(L"Kept " + fs::path(res.removedPath).filename().wstring(), false);
    redraw();
}

void FastCurateWindow::advanceNextBatch() {
    if (!_session.hasFolder() || (_session.activeCount() == 0 && _session.queuedCount() == 0)) return;

    auto res = _session.advanceBatch([this](int idx) {
        return idx >= 0 && idx < static_cast<int>(_tiles.size()) && _tiles[idx].deleting;
    });

    hideTileBar();
    for (int idx : res.stopSlots) {
        postWorker([this, idx] { workerStopSlot(idx); });
    }

    syncVideoChildWindows();

    bool paused = _pausedAll;
    for (int idx : res.startSlots) {
        if (idx < 0 || idx >= static_cast<int>(_tiles.size())) continue;
        const std::wstring path = _session.slotPath(idx);
        if (path.empty()) continue;
        HWND vh = _tiles[idx].videoHwnd;
        bool muted = shouldSlotBeMuted(idx);
        postWorker([this, idx, vh, path, muted, paused] {
            workerPlaySlot(idx, vh, path, muted, paused);
        });
    }
    if (!res.startSlots.empty()) scheduleAudioEnforce();

    if (!res.startSlots.empty()) {
        int n = static_cast<int>(res.startSlots.size());
        setStatusMessage(L"Loaded next " + std::to_wstring(n) + (n == 1 ? L" video" : L" videos"), false);
    } else if (res.keptCount > 0) {
        setStatusMessage(L"Kept remaining videos (queue complete)", false);
    }
    redraw();
}

void FastCurateWindow::togglePauseAll() {
    _pausedAll = !_pausedAll;
    bool p = _pausedAll;
    postWorker([this, p] {
        for (auto& ws : _workerSlots) {
            if (ws.mp) libvlc_media_player_set_pause(ws.mp, p ? 1 : 0);
        }
    });
    redraw();
}

void FastCurateWindow::scheduleAudioEnforce() {
    if (!_hwnd) return;
    _muteEnforceLeft = 5;
    SetTimer(_hwnd, TimerMuteEnforceId, 180, nullptr);
}

void FastCurateWindow::syncSlotAudio() {
    bool mutedAll = _mutedAll;
    int activeSlot = _activeAudioSlot;
    postWorker([this, mutedAll, activeSlot] {
        for (int i = 0; i < static_cast<int>(_workerSlots.size()); ++i) {
            auto* mp = _workerSlots[i].mp;
            if (!mp) continue;
            bool m = mutedAll || (i != activeSlot);
            libvlc_audio_set_mute(mp, m ? 1 : 0);
            libvlc_audio_set_volume(mp, m ? 0 : 80);
        }
    });
}

void FastCurateWindow::toggleMuteAll() {
    _mutedAll = !_mutedAll;
    syncSlotAudio();
    redraw();
}

void FastCurateWindow::computeLayout(float w, float h) {
    // Top toolbar controls
    const float tbCy = kToolbarH * 0.5f;
    const float btnH = 28.0f;
    const float top = tbCy - btnH * 0.5f;
    const float bot = tbCy + btnH * 0.5f;

    float lx = 12.0f;
    _rcSelectFolder = D2D1::RectF(lx, top, lx + 124.0f, bot);
    lx += 134.0f;

    // Right cluster: [Videos: - 4 +]  [Keep & Next]  [Next N]  [Pause All]  [Mute]
    float rx = w - 12.0f;
    const float muteW = 74.0f;
    _rcMute = D2D1::RectF(rx - muteW, top, rx, bot);
    rx -= muteW + 8.0f;

    const float ppW = 84.0f;
    _rcPlayPause = D2D1::RectF(rx - ppW, top, rx, bot);
    rx -= ppW + 8.0f;

    const float nbW = 84.0f;
    _rcNextBatch = D2D1::RectF(rx - nbW, top, rx, bot);
    rx -= nbW + 8.0f;

    const float knW = 104.0f;
    _rcKeepNext = D2D1::RectF(rx - knW, top, rx, bot);
    rx -= knW + 12.0f;

    const float stepW = 26.0f;
    const float valW = 36.0f;
    _rcCountPlus = D2D1::RectF(rx - stepW, top, rx, bot);
    rx -= stepW + 2.0f;
    _rcCountValue = D2D1::RectF(rx - valW, top, rx, bot);
    rx -= valW + 2.0f;
    _rcCountMinus = D2D1::RectF(rx - stepW, top, rx, bot);
    rx -= stepW + 54.0f; // space for "Videos:" label

    _rcStatusArea = D2D1::RectF(lx, 0.0f, std::max(lx, rx - 8.0f), kToolbarH);

    // Empty state CTA button
    float cx = w * 0.5f;
    float cy = kToolbarH + (h - kToolbarH) * 0.5f;
    _rcEmptySelectFolder = D2D1::RectF(cx - 88.0f, cy + 22.0f, cx + 88.0f, cy + 60.0f);

    // Grid tile rects
    int n = std::min(_session.slotCount(), static_cast<int>(_tiles.size()));
    if (n <= 0) return;
    GridDimensions grid = FastCurateSession::computeGrid(n);
    float areaL = kGridPad;
    float areaT = kToolbarH + kGridPad;
    float areaW = std::max(40.0f, w - kGridPad * 2.0f);
    float areaH = std::max(40.0f, h - kToolbarH - kGridPad * 2.0f);

    float tileW = (areaW - kTileGap * static_cast<float>(grid.cols - 1)) / static_cast<float>(grid.cols);
    float tileH = (areaH - kTileGap * static_cast<float>(grid.rows - 1)) / static_cast<float>(grid.rows);
    tileW = std::max(60.0f, tileW);
    tileH = std::max(60.0f, tileH);

    for (int i = 0; i < n; ++i) {
        int col = i % grid.cols;
        int row = i / grid.cols;
        float tx = areaL + static_cast<float>(col) * (tileW + kTileGap);
        float ty = areaT + static_cast<float>(row) * (tileH + kTileGap);
        auto& t = _tiles[i];
        t.cardRect = D2D1::RectF(tx, ty, tx + tileW, ty + tileH);
        t.headerRect = D2D1::RectF(tx + 1.0f, ty + 1.0f, tx + tileW - 1.0f, ty + kTileHeaderH);
        t.videoRect = D2D1::RectF(tx + 1.0f, ty + kTileHeaderH, tx + tileW - 1.0f, ty + tileH - 1.0f);

        float delW = (tileW >= 210.0f) ? 74.0f : 30.0f;
        float delH = 22.0f;
        float delY = ty + (kTileHeaderH - delH) * 0.5f;
        t.deleteRect = D2D1::RectF(tx + tileW - delW - 5.0f, delY, tx + tileW - 5.0f, delY + delH);
    }
}

void FastCurateWindow::syncVideoChildWindows() {
    if (!_hwnd) return;
    float scale = dpiScaleFor(_hwnd);
    bool showGrid = _session.hasFolder();
    int activeSlots = _session.slotCount();
    for (int i = 0; i < static_cast<int>(_tiles.size()); ++i) {
        auto& t = _tiles[i];
        if (!t.videoHwnd) continue;
        bool hasVideo = showGrid && i < activeSlots && !_session.slotPath(i).empty();
        if (hasVideo) {
            int vx = static_cast<int>(std::lround(t.videoRect.left * scale));
            int vy = static_cast<int>(std::lround(t.videoRect.top * scale));
            int vw = std::max(1, static_cast<int>(std::lround((t.videoRect.right - t.videoRect.left) * scale)));
            int vh = std::max(1, static_cast<int>(std::lround((t.videoRect.bottom - t.videoRect.top) * scale)));
            SetWindowPos(t.videoHwnd, nullptr, vx, vy, vw, vh, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        } else {
            ShowWindow(t.videoHwnd, SW_HIDE);
        }
    }
}

void FastCurateWindow::hitTest(float x, float y, HoverTarget& outTarget, int& outTileIdx) const {
    outTarget = HoverTarget::None;
    outTileIdx = -1;
    if (ptInRect(_rcSelectFolder, x, y)) { outTarget = HoverTarget::SelectFolder; return; }
    if (ptInRect(_rcCountMinus, x, y)) { outTarget = HoverTarget::CountMinus; return; }
    if (ptInRect(_rcCountValue, x, y)) { outTarget = HoverTarget::CountValue; return; }
    if (ptInRect(_rcCountPlus, x, y)) { outTarget = HoverTarget::CountPlus; return; }
    if (_session.hasFolder() && _session.activeCount() > 0 && ptInRect(_rcKeepNext, x, y)) {
        outTarget = HoverTarget::KeepNext;
        return;
    }
    if (_session.hasFolder() && (_session.activeCount() > 0 || _session.queuedCount() > 0) && ptInRect(_rcNextBatch, x, y)) {
        outTarget = HoverTarget::NextBatch;
        return;
    }
    if (ptInRect(_rcPlayPause, x, y)) { outTarget = HoverTarget::PlayPauseAll; return; }
    if (ptInRect(_rcMute, x, y)) { outTarget = HoverTarget::MuteAll; return; }

    if (!_session.hasFolder()) {
        if (ptInRect(_rcEmptySelectFolder, x, y)) { outTarget = HoverTarget::EmptySelectFolder; return; }
        return;
    }

    int activeSlots = std::min(_session.slotCount(), static_cast<int>(_tiles.size()));
    for (int i = 0; i < activeSlots; ++i) {
        if (!_session.slotPath(i).empty() && !_tiles[i].deleting && ptInRect(_tiles[i].deleteRect, x, y)) {
            outTarget = HoverTarget::TileDelete;
            outTileIdx = i;
            return;
        }
    }
}

void FastCurateWindow::paint() {
    ensureTarget();
    if (!_rt) return;

    float dpi = dpiScaleFor(_hwnd) * 96.0f;
    _rt->SetDpi(dpi, dpi);
    D2D1_SIZE_F sz = _rt->GetSize();
    float w = sz.width;
    float h = sz.height;
    if (w < 10 || h < 10) return;

    computeLayout(w, h);

    _rt->BeginDraw();

    const bool dark = _darkTheme;
    const D2D1_COLOR_F bgColor = dark ? rgba(0x0D0D11) : rgba(0xE8EAEE);
    const D2D1_COLOR_F barBg = dark ? rgba(0x16161C) : rgba(0xF5F6F8);
    const D2D1_COLOR_F cardBg = dark ? rgba(0x14141A) : rgba(0xFFFFFF);
    const D2D1_COLOR_F emptySlotBg = dark ? rgba(0x111116) : rgba(0xDFE2E8);
    const D2D1_COLOR_F headerBg = dark ? rgba(0x1B1B23) : rgba(0xECEEF2);
    const D2D1_COLOR_F textColor = dark ? rgba(0xF4F4F6) : rgba(0x18181B);
    const D2D1_COLOR_F mutedText = dark ? rgba(0xA1A1AA) : rgba(0x52525B);
    const D2D1_COLOR_F borderCol = dark ? rgba(0xFFFFFF, 0.11f) : rgba(0x000000, 0.12f);
    const D2D1_COLOR_F btnBg = dark ? rgba(0xFFFFFF, 0.08f) : rgba(0x000000, 0.06f);
    const D2D1_COLOR_F btnHover = dark ? rgba(0xFFFFFF, 0.16f) : rgba(0x000000, 0.12f);
    const D2D1_COLOR_F teal = rgba(0x14B8A6);
    const D2D1_COLOR_F tealHover = rgba(0x2DD4BF);
    const D2D1_COLOR_F dangerSoft = rgba(0xEF4444, dark ? 0.22f : 0.16f);
    const D2D1_COLOR_F dangerHover = rgba(0xDC2626);
    const D2D1_COLOR_F dangerText = dark ? rgba(0xFCA5A5) : rgba(0xB91C1C);

    _rt->Clear(bgColor);
    ID2D1SolidColorBrush* br = _brush;
    if (!br) { _rt->EndDraw(); return; }

    // Toolbar background + bottom hairline
    br->SetColor(barBg);
    _rt->FillRectangle(D2D1::RectF(0, 0, w, kToolbarH), br);
    br->SetColor(borderCol);
    _rt->DrawLine(D2D1::Point2F(0, kToolbarH - 0.5f), D2D1::Point2F(w, kToolbarH - 0.5f), br, 1.0f);

    auto drawPillButton = [&](const D2D1_RECT_F& rc, const std::wstring& label, bool hovered, bool accent, bool active = false) {
        if (accent) {
            br->SetColor(hovered ? tealHover : teal);
        } else if (active) {
            br->SetColor(hovered ? rgba(0x14B8A6, 0.30f) : rgba(0x14B8A6, 0.18f));
        } else {
            br->SetColor(hovered ? btnHover : btnBg);
        }
        _rt->FillRoundedRectangle(D2D1::RoundedRect(rc, 6.0f, 6.0f), br);
        if (!accent) {
            br->SetColor(active ? rgba(0x14B8A6, 0.45f) : borderCol);
            _rt->DrawRoundedRectangle(D2D1::RoundedRect(rc, 6.0f, 6.0f), br, 1.0f);
        }
        br->SetColor(accent ? rgba(0x081012) : (active ? teal : textColor));
        auto* font = accent ? _d2d.fontUiBold : _d2d.fontSmall;
        font->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        _rt->DrawText(label.c_str(), static_cast<UINT32>(label.size()), font, rc, br);
        font->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    };

    drawPillButton(_rcSelectFolder, L"Select Folder...", _hoverTarget == HoverTarget::SelectFolder, !_session.hasFolder());

    // Status / folder summary
    if (_rcStatusArea.right - _rcStatusArea.left > 40.0f) {
        std::wstring summary;
        if (!_statusMessage.empty() && _statusIsError) {
            summary = _statusMessage;
        } else if (_session.hasFolder()) {
            std::wstring fname = fs::path(_session.folder()).filename().wstring();
            if (fname.empty()) fname = _session.folder();
            summary = fname + L"   \u00B7   " +
                      std::to_wstring(_session.activeCount()) + L" playing   \u00B7   " +
                      std::to_wstring(_session.remainingCount()) + L" left   \u00B7   " +
                      std::to_wstring(_session.keptCount()) + L" kept   \u00B7   " +
                      std::to_wstring(_session.deletedCount()) + L" deleted";
            if (!_statusMessage.empty()) summary += L"   \u00B7   " + _statusMessage;
        } else {
            summary = L"Select a folder and set how many videos to play simultaneously";
        }
        br->SetColor(_statusIsError ? dangerText : mutedText);
        _d2d.fontSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        _rt->DrawText(summary.c_str(), static_cast<UINT32>(summary.size()), _d2d.fontSmall, _rcStatusArea, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    // "Videos:" label + [-][N][+]
    br->SetColor(mutedText);
    _d2d.fontSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
    _rt->DrawText(L"Videos:", 7, _d2d.fontSmall,
                  D2D1::RectF(_rcCountMinus.left - 56.0f, 0.0f, _rcCountMinus.left - 6.0f, kToolbarH), br);
    _d2d.fontSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

    drawPillButton(_rcCountMinus, L"\u2212", _hoverTarget == HoverTarget::CountMinus, false);
    drawPillButton(_rcCountValue, std::to_wstring(_session.slotCount()), _hoverTarget == HoverTarget::CountValue, false);
    drawPillButton(_rcCountPlus, L"+", _hoverTarget == HoverTarget::CountPlus, false);

    bool canAdvance = _session.hasFolder() && _session.activeCount() > 0;
    bool canBatch = _session.hasFolder() && (_session.activeCount() > 0 || _session.queuedCount() > 0);
    drawPillButton(_rcKeepNext, L"Keep & Next", _hoverTarget == HoverTarget::KeepNext, false);
    drawPillButton(_rcNextBatch, L"Next " + std::to_wstring(_session.slotCount()) + L" \u2192", _hoverTarget == HoverTarget::NextBatch, canBatch);
    drawPillButton(_rcPlayPause, _pausedAll ? L"Play All" : L"Pause All", _hoverTarget == HoverTarget::PlayPauseAll, false, _pausedAll);
    drawPillButton(_rcMute, _mutedAll ? L"Muted" : L"Mute", _hoverTarget == HoverTarget::MuteAll, false, _mutedAll);
    (void)canAdvance;

    // Body: Empty state OR video grid
    if (!_session.hasFolder()) {
        float cy = kToolbarH + (h - kToolbarH) * 0.5f;
        br->SetColor(textColor);
        _d2d.fontTitle->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        _rt->DrawText(L"Fast Curate", 11, _d2d.fontTitle, D2D1::RectF(24.0f, cy - 68.0f, w - 24.0f, cy - 32.0f), br);

        std::wstring sub = L"Choose a folder to play " + std::to_wstring(_session.slotCount()) +
                           L" videos at once in alphabetical order. Delete any video straight to the Recycle Bin with one click.";
        br->SetColor(mutedText);
        _d2d.fontUi->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        _rt->DrawText(sub.c_str(), static_cast<UINT32>(sub.size()), _d2d.fontUi,
                      D2D1::RectF(40.0f, cy - 26.0f, w - 40.0f, cy + 12.0f), br);
        _d2d.fontUi->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

        drawPillButton(_rcEmptySelectFolder, L"Select Folder...", _hoverTarget == HoverTarget::EmptySelectFolder, true);
    } else {
        int activeSlots = std::min(_session.slotCount(), static_cast<int>(_tiles.size()));
        for (int i = 0; i < activeSlots; ++i) {
            const auto& t = _tiles[i];
            const auto& path = _session.slotPath(i);
            bool empty = path.empty();

            // Outer card
            br->SetColor(empty ? emptySlotBg : cardBg);
            _rt->FillRoundedRectangle(D2D1::RoundedRect(t.cardRect, 6.0f, 6.0f), br);
            br->SetColor(borderCol);
            _rt->DrawRoundedRectangle(D2D1::RoundedRect(t.cardRect, 6.0f, 6.0f), br, 1.0f);

            if (empty) {
                // Leave space cleanly blank when no more videos remain
                continue;
            }

            // Tile header bar
            br->SetColor(headerBg);
            _rt->FillRectangle(t.headerRect, br);
            br->SetColor(borderCol);
            _rt->DrawLine(D2D1::Point2F(t.headerRect.left, t.headerRect.bottom),
                          D2D1::Point2F(t.headerRect.right, t.headerRect.bottom), br, 1.0f);

            // Filename on left of header
            std::wstring name = fs::path(path).filename().wstring();
            if (t.deleting) name = L"Deleting " + name + L"...";
            br->SetColor(t.deleting ? mutedText : textColor);
            D2D1_RECT_F nameRc = D2D1::RectF(t.headerRect.left + 8.0f, t.headerRect.top,
                                             std::max(t.headerRect.left + 12.0f, t.deleteRect.left - 8.0f), t.headerRect.bottom);
            _d2d.fontSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            _rt->DrawText(name.c_str(), static_cast<UINT32>(name.size()), _d2d.fontSmall, nameRc, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);

            // Upper-right Delete button (immediate Recycle Bin)
            bool delHot = (_hoverTarget == HoverTarget::TileDelete && _hoverTile == i && !t.deleting);
            br->SetColor(t.deleting ? btnBg : (delHot ? dangerHover : dangerSoft));
            _rt->FillRoundedRectangle(D2D1::RoundedRect(t.deleteRect, 5.0f, 5.0f), br);

            if (!delHot && !t.deleting) {
                br->SetColor(rgba(0xEF4444, 0.35f));
                _rt->DrawRoundedRectangle(D2D1::RoundedRect(t.deleteRect, 5.0f, 5.0f), br, 1.0f);
            }

            br->SetColor(t.deleting ? mutedText : (delHot ? rgba(0xFFFFFF) : dangerText));
            float delW = t.deleteRect.right - t.deleteRect.left;
            if (delW >= 60.0f) {
                // Trash glyph + "Delete"
                D2D1_RECT_F icoRc = D2D1::RectF(t.deleteRect.left + 4.0f, t.deleteRect.top, t.deleteRect.left + 22.0f, t.deleteRect.bottom);
                _rt->DrawText(L"\uE74D", 1, _d2d.fontIconSmall, icoRc, br);
                D2D1_RECT_F txtRc = D2D1::RectF(t.deleteRect.left + 21.0f, t.deleteRect.top, t.deleteRect.right - 4.0f, t.deleteRect.bottom);
                _d2d.fontSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                _rt->DrawText(L"Delete", 6, _d2d.fontSmall, txtRc, br);
                _d2d.fontSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            } else {
                _rt->DrawText(L"\uE74D", 1, _d2d.fontIconSmall, t.deleteRect, br);
            }
        }
    }

    if (_rt->EndDraw() == D2DERR_RECREATE_TARGET) releaseTarget();
}

LRESULT CALLBACK FastCurateWindow::wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    FastCurateWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<FastCurateWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->_hwnd = hwnd;
    } else {
        self = reinterpret_cast<FastCurateWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->handleMsg(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT FastCurateWindow::handleMsg(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(_hwnd, &ps);
            paint();
            EndPaint(_hwnd, &ps);
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            mmi->ptMinTrackSize.x = 640;
            mmi->ptMinTrackSize.y = 420;
            return 0;
        }
        case WM_SIZE: {
            UINT pw = std::max<UINT>(1, LOWORD(lp));
            UINT ph = std::max<UINT>(1, HIWORD(lp));
            if (_rt) _rt->Resize(D2D1::SizeU(pw, ph));
            float scale = dpiScaleFor(_hwnd);
            computeLayout(pw / scale, ph / scale);
            syncVideoChildWindows();
            if (_barSlot >= 0) positionTileBar(_barSlot);
            redraw();
            return 0;
        }
        case WM_MOVE:
            if (_barSlot >= 0) positionTileBar(_barSlot);
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE && reinterpret_cast<HWND>(lp) != _tileBarHwnd) {
                hideTileBar();
            }
            return 0;
        case WM_DPICHANGED: {
            auto* suggested = reinterpret_cast<const RECT*>(lp);
            if (suggested) {
                SetWindowPos(_hwnd, nullptr, suggested->left, suggested->top,
                             suggested->right - suggested->left, suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            redraw();
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (!_mouseInside) {
                _mouseInside = true;
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, _hwnd, 0 };
                TrackMouseEvent(&tme);
            }
            float scale = dpiScaleFor(_hwnd);
            float x = static_cast<float>(GET_X_LPARAM(lp)) / scale;
            float y = static_cast<float>(GET_Y_LPARAM(lp)) / scale;
            HoverTarget nextTarget = HoverTarget::None;
            int nextTile = -1;
            hitTest(x, y, nextTarget, nextTile);
            if (nextTarget != _hoverTarget || nextTile != _hoverTile) {
                _hoverTarget = nextTarget;
                _hoverTile = nextTile;
                redraw();
            }
            SetCursor(LoadCursorW(nullptr, nextTarget != HoverTarget::None ? IDC_HAND : IDC_ARROW));
            return 0;
        }
        case WM_MOUSELEAVE:
            _mouseInside = false;
            if (_hoverTarget != HoverTarget::None || _hoverTile != -1) {
                _hoverTarget = HoverTarget::None;
                _hoverTile = -1;
                redraw();
            }
            return 0;
        case WM_LBUTTONDOWN: {
            float scale = dpiScaleFor(_hwnd);
            float x = static_cast<float>(GET_X_LPARAM(lp)) / scale;
            float y = static_cast<float>(GET_Y_LPARAM(lp)) / scale;
            HoverTarget tgt = HoverTarget::None;
            int tileIdx = -1;
            hitTest(x, y, tgt, tileIdx);
            switch (tgt) {
                case HoverTarget::SelectFolder:
                case HoverTarget::EmptySelectFolder:
                    selectFolder();
                    break;
                case HoverTarget::CountMinus:
                    changeSlotCount(_session.slotCount() - 1);
                    break;
                case HoverTarget::CountPlus:
                    changeSlotCount(_session.slotCount() + 1);
                    break;
                case HoverTarget::CountValue:
                    promptSlotCount();
                    break;
                case HoverTarget::KeepNext:
                    advanceOldestVideo();
                    break;
                case HoverTarget::NextBatch:
                    advanceNextBatch();
                    break;
                case HoverTarget::PlayPauseAll:
                    togglePauseAll();
                    break;
                case HoverTarget::MuteAll:
                    toggleMuteAll();
                    break;
                case HoverTarget::TileDelete:
                    triggerDeleteSlot(tileIdx);
                    break;
                case HoverTarget::None:
                    break;
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ScreenToClient(_hwnd, &pt);
            float scale = dpiScaleFor(_hwnd);
            float x = static_cast<float>(pt.x) / scale;
            float y = static_cast<float>(pt.y) / scale;
            if (ptInRect(_rcCountValue, x, y) || ptInRect(_rcCountMinus, x, y) || ptInRect(_rcCountPlus, x, y)) {
                int delta = GET_WHEEL_DELTA_WPARAM(wp);
                changeSlotCount(_session.slotCount() + (delta > 0 ? 1 : -1));
            }
            return 0;
        }
        case WM_KEYDOWN: {
            bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (wp == VK_SPACE) { togglePauseAll(); return 0; }
            if (wp == 'M') { toggleMuteAll(); return 0; }
            if (wp == VK_RIGHT || wp == 'N') { advanceOldestVideo(); return 0; }
            if (wp == VK_NEXT) { advanceNextBatch(); return 0; }
            if (ctrl && (wp == 'O' || wp == 'F')) { selectFolder(); return 0; }
            if (ctrl && wp == 'W') { beginAsyncClose(); return 0; }
            return 0;
        }
        case WM_TIMER:
            if (wp == TimerMuteEnforceId) {
                syncSlotAudio();
                if (--_muteEnforceLeft <= 0) {
                    KillTimer(_hwnd, TimerMuteEnforceId);
                }
                return 0;
            }
            if (wp == TimerStatusClearId) {
                KillTimer(_hwnd, TimerStatusClearId);
                _statusMessage.clear();
                _statusIsError = false;
                redraw();
                return 0;
            }
            if (wp == TimerHoverProgressId) {
                updateTileBarHover();
                return 0;
            }
            return 0;
        case WM_APP_TILE_PROGRESS: {
            auto* msg = reinterpret_cast<TileProgressMsg*>(lp);
            if (msg) {
                if (!_closing && msg->generation == _generation && msg->slotIndex == _barSlot) {
                    ULONGLONG now = GetTickCount64();
                    bool recentSeek = _barDragging || (now - _barLastSeekTick < 300);
                    if (!recentSeek) {
                        _barPosMs = std::max<int64_t>(0, msg->posMs);
                    }
                    _barLenMs = std::max<int64_t>(0, msg->lenMs);
                    _barPlaying = msg->playing;
                    _barStopped = msg->stopped;
                    redrawTileBar();
                }
                delete msg;
            }
            return 0;
        }
        case WM_APP_DELETE_DONE: {
            auto* res = reinterpret_cast<DeleteResultMsg*>(lp);
            if (res) {
                if (!_closing && res->generation == _generation &&
                    res->slotIndex >= 0 && res->slotIndex < static_cast<int>(_tiles.size())) {
                    _tiles[res->slotIndex].deleting = false;
                    if (res->success) {
                        _session.onSlotDeleted(res->slotIndex);
                        if (_barSlot == res->slotIndex) hideTileBar();
                        if (_cb.onFileDeleted) _cb.onFileDeleted(res->path);
                        syncVideoChildWindows();
                        setStatusMessage(L"Recycled " + fs::path(res->path).filename().wstring(), false);
                    } else {
                        // Restore playback on that slot if deletion failed (e.g., locked by another app)
                        int idx = res->slotIndex;
                        HWND vh = _tiles[idx].videoHwnd;
                        std::wstring curPath = _session.slotPath(idx);
                        bool muted = shouldSlotBeMuted(idx);
                        bool paused = _pausedAll;
                        if (!curPath.empty()) {
                            postWorker([this, idx, vh, curPath, muted, paused] {
                                workerPlaySlot(idx, vh, curPath, muted, paused);
                            });
                            scheduleAudioEnforce();
                        }
                        setStatusMessage(L"Could not delete " + fs::path(res->path).filename().wstring() + L" (in use)", true);
                    }
                    redraw();
                }
                delete res;
            }
            return 0;
        }
        case WM_APP_CLOSE_READY:
            _closeReady = true;
            if (_hwnd) DestroyWindow(_hwnd);
            return 0;
        case WM_CLOSE:
            beginAsyncClose();
            return 0;
        case WM_DESTROY:
            releaseBarTarget();
            if (_tileBarHwnd) { DestroyWindow(_tileBarHwnd); _tileBarHwnd = nullptr; }
            releaseTarget();
            _tiles.clear();
            _hwnd = nullptr;
            if (_cb.onClosed) _cb.onClosed();
            return 0;
    }
    return DefWindowProcW(_hwnd, msg, wp, lp);
}

// ============================================================================
// Floating per-tile hover control bar (Play/Pause, Stop, clickable seek bar)
// ============================================================================

void FastCurateWindow::ensureBarTarget() {
    if (_barRt || !_tileBarHwnd || !_d2d.d2d) return;
    RECT rc{};
    GetClientRect(_tileBarHwnd, &rc);
    D2D1_SIZE_U sz = D2D1::SizeU(std::max<LONG>(1, rc.right), std::max<LONG>(1, rc.bottom));
    if (SUCCEEDED(_d2d.d2d->CreateHwndRenderTarget(
            D2D1::RenderTargetProperties(),
            D2D1::HwndRenderTargetProperties(_tileBarHwnd, sz),
            &_barRt)) && _barRt) {
        float dpi = dpiScaleFor(_hwnd) * 96.0f;
        _barRt->SetDpi(dpi, dpi);
        _barRt->CreateSolidColorBrush(rgba(0xFFFFFF), &_barBrush);
    }
}

void FastCurateWindow::releaseBarTarget() {
    safeRelease(_barBrush);
    safeRelease(_barRt);
}

void FastCurateWindow::redrawTileBar() {
    if (_tileBarHwnd && IsWindowVisible(_tileBarHwnd)) {
        InvalidateRect(_tileBarHwnd, nullptr, FALSE);
    }
}

void FastCurateWindow::hideTileBar() {
    _barSlot = -1;
    _barHover = BarHover::None;
    if (_activeAudioSlot != -1) {
        _activeAudioSlot = -1;
        syncSlotAudio();
    }
    if (_barDragging) {
        _barDragging = false;
        if (GetCapture() == _tileBarHwnd) ReleaseCapture();
    }
    if (_tileBarHwnd && IsWindowVisible(_tileBarHwnd)) {
        ShowWindow(_tileBarHwnd, SW_HIDE);
    }
}

void FastCurateWindow::positionTileBar(int slotIndex) {
    if (!_tileBarHwnd || !_hwnd || slotIndex < 0 || slotIndex >= _session.slotCount() ||
        slotIndex >= static_cast<int>(_tiles.size()) || _session.slotPath(slotIndex).empty() ||
        _tiles[slotIndex].deleting || IsIconic(_hwnd) || !IsWindowVisible(_hwnd)) {
        hideTileBar();
        return;
    }

    const auto& vr = _tiles[slotIndex].videoRect;
    float vw = vr.right - vr.left;
    float vh = vr.bottom - vr.top;
    if (vw < 80.0f || vh < 40.0f) {
        hideTileBar();
        return;
    }

    float scale = dpiScaleFor(_hwnd);
    float inset = (vw >= 220.0f) ? 6.0f : 2.0f;
    float barH = 34.0f;
    float bxDip = vr.left + inset;
    float byDip = vr.bottom - barH - inset;
    float bwDip = std::max(72.0f, vw - inset * 2.0f);

    POINT tl = { static_cast<LONG>(std::lround(bxDip * scale)), static_cast<LONG>(std::lround(byDip * scale)) };
    ClientToScreen(_hwnd, &tl);
    int pw = std::max(1, static_cast<int>(std::lround(bwDip * scale)));
    int ph = std::max(1, static_cast<int>(std::lround(barH * scale)));

    SetWindowPos(_tileBarHwnd, HWND_TOP, tl.x, tl.y, pw, ph, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (_barRt) {
        _barRt->Resize(D2D1::SizeU(static_cast<UINT>(pw), static_cast<UINT>(ph)));
    }
    redrawTileBar();
}

void FastCurateWindow::requestTileProgress(int slotIndex) {
    if (slotIndex < 0 || _closing) return;
    int gen = _generation;
    HWND target = _hwnd;
    postWorker([this, slotIndex, gen, target] {
        int64_t pos = 0;
        int64_t len = 0;
        bool playing = false;
        bool stopped = true;
        if (slotIndex >= 0 && slotIndex < static_cast<int>(_workerSlots.size())) {
            if (auto* mp = _workerSlots[slotIndex].mp) {
                libvlc_state_t st = libvlc_media_player_get_state(mp);
                playing = (st == libvlc_Playing || st == libvlc_Buffering || st == libvlc_Opening);
                stopped = (st == libvlc_Stopped || st == libvlc_Ended || st == libvlc_NothingSpecial);
                if (!stopped) {
                    int64_t t = libvlc_media_player_get_time(mp);
                    if (t > 0) pos = t;
                }
                int64_t l = libvlc_media_player_get_length(mp);
                if (l > 0) len = l;
            }
        }
        auto* msg = new TileProgressMsg{ slotIndex, gen, pos, len, playing, stopped };
        if (!target || !IsWindow(target) || !PostMessageW(target, WM_APP_TILE_PROGRESS, 0, reinterpret_cast<LPARAM>(msg))) {
            delete msg;
        }
    });
}

void FastCurateWindow::updateTileBarHover() {
    if (_closing || !_hwnd || !IsWindowVisible(_hwnd) || IsIconic(_hwnd) || !_session.hasFolder()) {
        hideTileBar();
        return;
    }

    if (_barDragging && _barSlot >= 0) {
        if (_barSlot >= _session.slotCount() || _session.slotPath(_barSlot).empty() || _tiles[_barSlot].deleting) {
            hideTileBar();
        }
        return;
    }

    POINT screenPt{};
    if (!GetCursorPos(&screenPt)) { hideTileBar(); return; }

    // Only show hover controls when cursor is actually over FastCurateWindow (or its child video/bar)
    HWND under = WindowFromPoint(screenPt);
    bool ours = (under == _hwnd || under == _tileBarHwnd || (under && IsChild(_hwnd, under)));
    if (!ours) {
        hideTileBar();
        return;
    }

    POINT clientPt = screenPt;
    ScreenToClient(_hwnd, &clientPt);
    float scale = dpiScaleFor(_hwnd);
    float mx = static_cast<float>(clientPt.x) / scale;
    float my = static_cast<float>(clientPt.y) / scale;

    int foundSlot = -1;
    int activeSlots = std::min(_session.slotCount(), static_cast<int>(_tiles.size()));
    for (int i = 0; i < activeSlots; ++i) {
        if (!_session.slotPath(i).empty() && !_tiles[i].deleting && ptInRect(_tiles[i].videoRect, mx, my)) {
            foundSlot = i;
            break;
        }
    }

    if (foundSlot < 0) {
        hideTileBar();
        return;
    }

    bool slotChanged = (foundSlot != _barSlot);
    if (foundSlot != _activeAudioSlot) {
        _activeAudioSlot = foundSlot;
        syncSlotAudio();
    }
    if (slotChanged) {
        _barSlot = foundSlot;
        _barPosMs = 0;
        _barLenMs = 0;
        _barPlaying = !_pausedAll;
        _barStopped = false;
        _barHover = BarHover::None;
        _hoverTickCount = 0;
        positionTileBar(foundSlot);
        requestTileProgress(foundSlot);
    } else {
        ++_hoverTickCount;
        if (_hoverTickCount >= 3) { // ~180ms progress refresh while hovering
            _hoverTickCount = 0;
            requestTileProgress(foundSlot);
        }
    }
}

void FastCurateWindow::seekSlot(int slotIndex, float frac) {
    if (slotIndex < 0 || slotIndex >= _session.slotCount()) return;
    frac = std::clamp(frac, 0.0f, 1.0f);
    int64_t targetMs = (_barLenMs > 0) ? static_cast<int64_t>(frac * static_cast<double>(_barLenMs)) : -1;
    if (targetMs >= 0) _barPosMs = targetMs;
    _barStopped = false;
    _barLastSeekTick = GetTickCount64();
    redrawTileBar();

    bool muted = shouldSlotBeMuted(slotIndex);
    postWorker([this, slotIndex, frac, targetMs, muted] {
        if (slotIndex < 0 || slotIndex >= static_cast<int>(_workerSlots.size())) return;
        auto* mp = _workerSlots[slotIndex].mp;
        if (!mp) return;
        libvlc_state_t st = libvlc_media_player_get_state(mp);
        if (st == libvlc_Stopped || st == libvlc_Ended || st == libvlc_NothingSpecial) {
            libvlc_media_player_play(mp);
            libvlc_audio_set_mute(mp, muted ? 1 : 0);
            libvlc_audio_set_volume(mp, muted ? 0 : 80);
        }
        if (targetMs >= 0) {
            libvlc_media_player_set_time(mp, targetMs);
        } else {
            libvlc_media_player_set_position(mp, frac);
        }
    });
    scheduleAudioEnforce();
}

void FastCurateWindow::playSlotPlayback(int slotIndex) {
    if (slotIndex < 0 || slotIndex >= _session.slotCount()) return;
    _barPlaying = true;
    _barStopped = false;
    redrawTileBar();

    bool muted = shouldSlotBeMuted(slotIndex);
    postWorker([this, slotIndex, muted] {
        if (slotIndex < 0 || slotIndex >= static_cast<int>(_workerSlots.size())) return;
        auto* mp = _workerSlots[slotIndex].mp;
        if (!mp) return;
        libvlc_state_t st = libvlc_media_player_get_state(mp);
        if (st == libvlc_Paused) {
            libvlc_media_player_set_pause(mp, 0);
        } else if (st != libvlc_Playing) {
            libvlc_media_player_play(mp);
        }
        libvlc_audio_set_mute(mp, muted ? 1 : 0);
        libvlc_audio_set_volume(mp, muted ? 0 : 80);
    });
    scheduleAudioEnforce();
}

void FastCurateWindow::pauseSlotPlayback(int slotIndex) {
    if (slotIndex < 0 || slotIndex >= _session.slotCount()) return;
    _barPlaying = false;
    redrawTileBar();

    postWorker([this, slotIndex] {
        if (slotIndex < 0 || slotIndex >= static_cast<int>(_workerSlots.size())) return;
        if (auto* mp = _workerSlots[slotIndex].mp) {
            libvlc_media_player_set_pause(mp, 1);
        }
    });
}

void FastCurateWindow::stopSlotPlayback(int slotIndex) {
    if (slotIndex < 0 || slotIndex >= _session.slotCount()) return;
    _barPlaying = false;
    _barStopped = true;
    _barPosMs = 0;
    _barLastSeekTick = GetTickCount64();
    redrawTileBar();

    postWorker([this, slotIndex] {
        if (slotIndex < 0 || slotIndex >= static_cast<int>(_workerSlots.size())) return;
        if (auto* mp = _workerSlots[slotIndex].mp) {
            libvlc_media_player_stop(mp);
        }
    });
}

float FastCurateWindow::barFracFromX(float x) const {
    float trackL = _barSeekRect.left + 6.0f;
    float trackR = _barSeekRect.right - 6.0f;
    float usable = trackR - trackL;
    if (usable <= 1.0f) return 0.0f;
    return std::clamp((x - trackL) / usable, 0.0f, 1.0f);
}

void FastCurateWindow::paintTileBar() {
    ensureBarTarget();
    if (!_barRt) return;

    float dpi = dpiScaleFor(_hwnd) * 96.0f;
    _barRt->SetDpi(dpi, dpi);
    D2D1_SIZE_F sz = _barRt->GetSize();
    float w = sz.width;
    float h = sz.height;
    if (w < 10 || h < 10) return;

    const float cy = h * 0.5f;
    const float btnSize = 24.0f;
    float lx = 6.0f;
    _barPlayRect = D2D1::RectF(lx, cy - btnSize * 0.5f, lx + btnSize, cy + btnSize * 0.5f);
    lx += btnSize + 2.0f;
    _barPauseRect = D2D1::RectF(lx, cy - btnSize * 0.5f, lx + btnSize, cy + btnSize * 0.5f);
    lx += btnSize + 2.0f;
    _barStopRect = D2D1::RectF(lx, cy - btnSize * 0.5f, lx + btnSize, cy + btnSize * 0.5f);
    lx += btnSize + 6.0f;

    bool showFullTime = (w >= 290.0f);
    bool showShortTime = (!showFullTime && w >= 210.0f);
    float timeW = showFullTime ? 84.0f : (showShortTime ? 42.0f : 0.0f);
    float rx = w - 6.0f;
    if (timeW > 0.0f) {
        _barTimeRect = D2D1::RectF(rx - timeW, 0.0f, rx, h);
        rx -= timeW + 4.0f;
    } else {
        _barTimeRect = D2D1::RectF(-1, -1, -1, -1);
    }
    _barSeekRect = D2D1::RectF(lx, 2.0f, std::max(lx + 16.0f, rx), h - 2.0f);

    _barRt->BeginDraw();
    _barRt->Clear(rgba(0x121218));
    ID2D1SolidColorBrush* br = _barBrush;
    if (!br) { _barRt->EndDraw(); return; }

    const D2D1_COLOR_F teal = rgba(0x14B8A6);
    const D2D1_COLOR_F tealHover = rgba(0x2DD4BF);
    const D2D1_COLOR_F textColor = rgba(0xF4F4F6);
    const D2D1_COLOR_F mutedText = rgba(0xB4B4BE);

    // Subtle border
    br->SetColor(rgba(0xFFFFFF, 0.16f));
    _barRt->DrawRectangle(D2D1::RectF(0.5f, 0.5f, w - 0.5f, h - 0.5f), br, 1.0f);

    auto drawIconBtn = [&](const D2D1_RECT_F& rc, const wchar_t* glyph, bool hovered, bool active) {
        if (active) {
            br->SetColor(hovered ? tealHover : teal);
            _barRt->FillRoundedRectangle(D2D1::RoundedRect(rc, 5.0f, 5.0f), br);
            br->SetColor(rgba(0x0B0E11));
        } else {
            if (hovered) {
                br->SetColor(rgba(0xFFFFFF, 0.18f));
                _barRt->FillRoundedRectangle(D2D1::RoundedRect(rc, 5.0f, 5.0f), br);
            }
            br->SetColor(textColor);
        }
        _barRt->DrawText(glyph, 1, _d2d.fontIconSmall, rc, br);
    };

    bool isPlayingNow = (_barPlaying && !_barStopped);
    bool isPausedNow = (!_barPlaying && !_barStopped);
    drawIconBtn(_barPlayRect, L"\uE768", _barHover == BarHover::Play, isPlayingNow);
    drawIconBtn(_barPauseRect, L"\uE769", _barHover == BarHover::Pause, isPausedNow);
    drawIconBtn(_barStopRect, L"\uE71A", _barHover == BarHover::Stop, _barStopped);

    // Progress / seek bar
    bool seekHot = (_barHover == BarHover::Seek || _barDragging);
    float trackH = seekHot ? 6.0f : 4.0f;
    float trackL = _barSeekRect.left + 6.0f;
    float trackR = _barSeekRect.right - 6.0f;
    float usable = std::max(1.0f, trackR - trackL);
    float frac = (_barLenMs > 0) ? std::clamp(static_cast<float>(_barPosMs) / static_cast<float>(_barLenMs), 0.0f, 1.0f) : 0.0f;
    float fillX = trackL + frac * usable;

    br->SetColor(rgba(0xFFFFFF, 0.22f));
    _barRt->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(trackL, cy - trackH * 0.5f, trackR, cy + trackH * 0.5f), trackH * 0.5f, trackH * 0.5f), br);

    if (frac > 0.0f) {
        br->SetColor(seekHot ? tealHover : teal);
        _barRt->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(trackL, cy - trackH * 0.5f, fillX, cy + trackH * 0.5f), trackH * 0.5f, trackH * 0.5f), br);
    }

    float knobR = seekHot ? 6.0f : 4.5f;
    br->SetColor(rgba(0xFFFFFF));
    _barRt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fillX, cy), knobR, knobR), br);
    br->SetColor(seekHot ? tealHover : teal);
    _barRt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(fillX, cy), knobR, knobR), br, 1.8f);

    // Time label
    if (timeW > 0.0f) {
        std::wstring elapsed = (_barLenMs > 0 || _barPosMs > 0) ? TimeFormat::format(_barPosMs) : L"0:00";
        std::wstring label = showFullTime
            ? (elapsed + L" / " + (_barLenMs > 0 ? TimeFormat::format(_barLenMs) : L"--:--"))
            : elapsed;
        br->SetColor(mutedText);
        _d2d.fontSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        _barRt->DrawText(label.c_str(), static_cast<UINT32>(label.size()), _d2d.fontSmall, _barTimeRect, br);
        _d2d.fontSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    if (_barRt->EndDraw() == D2DERR_RECREATE_TARGET) releaseBarTarget();
}

LRESULT CALLBACK FastCurateWindow::tileBarWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    FastCurateWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<FastCurateWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->_tileBarHwnd = hwnd;
    } else {
        self = reinterpret_cast<FastCurateWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->handleTileBarMsg(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT FastCurateWindow::handleTileBarMsg(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(_tileBarHwnd, &ps);
            paintTileBar();
            EndPaint(_tileBarHwnd, &ps);
            return 0;
        }
        case WM_MOUSEMOVE: {
            float scale = dpiScaleFor(_hwnd);
            float x = static_cast<float>(GET_X_LPARAM(lp)) / scale;
            float y = static_cast<float>(GET_Y_LPARAM(lp)) / scale;

            if (_barDragging && _barSlot >= 0) {
                float frac = barFracFromX(x);
                if (_barLenMs > 0) _barPosMs = static_cast<int64_t>(frac * static_cast<double>(_barLenMs));
                ULONGLONG now = GetTickCount64();
                if (now - _barLastDragSeekTick > 60) {
                    _barLastDragSeekTick = now;
                    seekSlot(_barSlot, frac);
                } else {
                    redrawTileBar();
                }
                return 0;
            }

            BarHover next = BarHover::None;
            if (ptInRect(_barPlayRect, x, y)) next = BarHover::Play;
            else if (ptInRect(_barPauseRect, x, y)) next = BarHover::Pause;
            else if (ptInRect(_barStopRect, x, y)) next = BarHover::Stop;
            else if (ptInRect(_barSeekRect, x, y)) next = BarHover::Seek;
            if (next != _barHover) {
                _barHover = next;
                redrawTileBar();
            }
            SetCursor(LoadCursorW(nullptr, next != BarHover::None ? IDC_HAND : IDC_ARROW));
            return 0;
        }
        case WM_LBUTTONDOWN: {
            if (_barSlot < 0) return 0;
            float scale = dpiScaleFor(_hwnd);
            float x = static_cast<float>(GET_X_LPARAM(lp)) / scale;
            float y = static_cast<float>(GET_Y_LPARAM(lp)) / scale;
            if (ptInRect(_barPlayRect, x, y)) {
                playSlotPlayback(_barSlot);
            } else if (ptInRect(_barPauseRect, x, y)) {
                pauseSlotPlayback(_barSlot);
            } else if (ptInRect(_barStopRect, x, y)) {
                stopSlotPlayback(_barSlot);
            } else if (ptInRect(_barSeekRect, x, y)) {
                _barDragging = true;
                SetCapture(_tileBarHwnd);
                _barLastDragSeekTick = GetTickCount64();
                seekSlot(_barSlot, barFracFromX(x));
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (_barDragging) {
                _barDragging = false;
                if (GetCapture() == _tileBarHwnd) ReleaseCapture();
                if (_barSlot >= 0) {
                    float scale = dpiScaleFor(_hwnd);
                    float x = static_cast<float>(GET_X_LPARAM(lp)) / scale;
                    seekSlot(_barSlot, barFracFromX(x));
                }
            }
            return 0;
        }
        case WM_CAPTURECHANGED:
            _barDragging = false;
            return 0;
    }
    return DefWindowProcW(_tileBarHwnd, msg, wp, lp);
}

} // namespace reel
