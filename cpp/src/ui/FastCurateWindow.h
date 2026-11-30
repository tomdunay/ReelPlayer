#pragma once
#include "core/FastCurateSession.h"
#include "core/Settings.h"
#include "ui/D2DControls.h"
#include <vlc/vlc.h>
#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace reel {

struct FastCurateCallbacks {
    std::function<void(const std::wstring&)> onBeforeDelete;
    std::function<void(const std::wstring&)> onFileDeleted;
    std::function<void(int)> onCountChanged;
    std::function<void(const std::wstring&)> onFolderChanged;
    std::function<void()> onClosed;
};

/// Multi-video grid curation window: plays N videos simultaneously in alphabetical order
/// with one-click immediate Recycle Bin deletion in the upper-right of each video tile.
class FastCurateWindow {
public:
    FastCurateWindow(HINSTANCE hInst, D2DContext& d2d, const AppSettings& settings, bool darkTheme);
    ~FastCurateWindow();

    FastCurateWindow(const FastCurateWindow&) = delete;
    FastCurateWindow& operator=(const FastCurateWindow&) = delete;

    bool create(HWND referenceOwner);
    void showAndFocus();
    void openFolder(const std::wstring& folder) { loadFolder(folder); }
    void setDarkTheme(bool dark);
    void setCallbacks(FastCurateCallbacks cb) { _cb = std::move(cb); }
    void closeNow();
    bool isOpen() const { return _hwnd != nullptr && !_closing; }
    HWND hwnd() const { return _hwnd; }

private:
    static constexpr UINT WM_APP_DELETE_DONE = WM_APP + 61;
    static constexpr UINT WM_APP_CLOSE_READY = WM_APP + 62;
    static constexpr UINT WM_APP_TILE_PROGRESS = WM_APP + 63;
    static constexpr UINT_PTR TimerMuteEnforceId = 101;
    static constexpr UINT_PTR TimerStatusClearId = 102;
    static constexpr UINT_PTR TimerHoverProgressId = 103;

    struct DeleteResultMsg {
        int slotIndex = -1;
        int generation = 0;
        std::wstring path;
        bool success = false;
    };

    struct TileProgressMsg {
        int slotIndex = -1;
        int generation = 0;
        int64_t posMs = 0;
        int64_t lenMs = 0;
        bool playing = false;
        bool stopped = false;
    };

    struct TileUi {
        HWND videoHwnd = nullptr;
        D2D1_RECT_F cardRect{};
        D2D1_RECT_F headerRect{};
        D2D1_RECT_F videoRect{};
        D2D1_RECT_F deleteRect{};
        bool deleting = false;
    };

    struct WorkerSlot {
        libvlc_media_player_t* mp = nullptr;
        libvlc_media_t* media = nullptr;
    };

    enum class HoverTarget {
        None,
        SelectFolder,
        EmptySelectFolder,
        CountMinus,
        CountValue,
        CountPlus,
        KeepNext,
        NextBatch,
        PlayPauseAll,
        MuteAll,
        TileDelete,
    };

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK tileBarWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleMsg(UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleTileBarMsg(UINT msg, WPARAM wp, LPARAM lp);

    void ensureTarget();
    void releaseTarget();
    void ensureBarTarget();
    void releaseBarTarget();
    void redraw();
    void redrawTileBar();
    void updateTitle();
    void computeLayout(float w, float h);
    void syncVideoChildWindows();
    void paint();
    void paintTileBar();

    void updateTileBarHover();
    void positionTileBar(int slotIndex);
    void hideTileBar();
    void requestTileProgress(int slotIndex);
    void seekSlot(int slotIndex, float frac);
    void playSlotPlayback(int slotIndex);
    void pauseSlotPlayback(int slotIndex);
    void stopSlotPlayback(int slotIndex);
    float barFracFromX(float x) const;

    void selectFolder();
    void loadFolder(const std::wstring& folder);
    void changeSlotCount(int newCount);
    void promptSlotCount();
    void triggerDeleteSlot(int slotIndex);
    void advanceOldestVideo();
    void advanceNextBatch();
    void togglePauseAll();
    void toggleMuteAll();
    bool shouldSlotBeMuted(int slotIndex) const { return _mutedAll || slotIndex != _activeAudioSlot; }
    void syncSlotAudio();
    void scheduleAudioEnforce();
    void setStatusMessage(const std::wstring& msg, bool isError = false);

    // Worker thread (owns all libVLC handles and performs Recycle Bin operations)
    void startWorker();
    void postWorker(std::function<void()> fn);
    void workerLoop();
    void workerEnsureVlc();
    void workerStopSlot(int slotIndex);
    void workerPlaySlot(int slotIndex, HWND videoHwnd, const std::wstring& path, bool muted, bool paused);
    void workerStopAll(bool releaseInstance);

    void beginAsyncClose();
    void ensureTileWindows(int count);
    void hitTest(float x, float y, HoverTarget& outTarget, int& outTileIdx) const;

    HINSTANCE _hInst = nullptr;
    D2DContext& _d2d;
    bool _darkTheme = true;
    std::wstring _hwDecodeMode = L"Auto";
    bool _hardwareDecoding = true;
    int _fileCachingMs = 300;
    std::wstring _initFolder;

    HWND _hwnd = nullptr;
    ID2D1HwndRenderTarget* _rt = nullptr;
    ID2D1SolidColorBrush* _brush = nullptr;

    FastCurateSession _session;
    FastCurateCallbacks _cb;
    std::vector<TileUi> _tiles;
    int _generation = 0;
    bool _pausedAll = false;
    bool _mutedAll = false;
    int _activeAudioSlot = -1;
    int _muteEnforceLeft = 0;
    bool _closing = false;
    bool _closeReady = false;

    std::wstring _statusMessage;
    bool _statusIsError = false;

    // Toolbar & empty-state layout rects (in DIPs)
    D2D1_RECT_F _rcSelectFolder{};
    D2D1_RECT_F _rcEmptySelectFolder{};
    D2D1_RECT_F _rcCountMinus{};
    D2D1_RECT_F _rcCountValue{};
    D2D1_RECT_F _rcCountPlus{};
    D2D1_RECT_F _rcKeepNext{};
    D2D1_RECT_F _rcNextBatch{};
    D2D1_RECT_F _rcPlayPause{};
    D2D1_RECT_F _rcMute{};
    D2D1_RECT_F _rcStatusArea{};

    bool _mouseInside = false;
    HoverTarget _hoverTarget = HoverTarget::None;
    int _hoverTile = -1;

    // Floating per-tile hover control bar (Play, Pause, Stop, clickable/draggable progress bar)
    enum class BarHover { None, Play, Pause, Stop, Seek };
    HWND _tileBarHwnd = nullptr;
    ID2D1HwndRenderTarget* _barRt = nullptr;
    ID2D1SolidColorBrush* _barBrush = nullptr;
    int _barSlot = -1;
    int64_t _barPosMs = 0;
    int64_t _barLenMs = 0;
    bool _barPlaying = false;
    bool _barStopped = false;
    bool _barDragging = false;
    BarHover _barHover = BarHover::None;
    D2D1_RECT_F _barPlayRect{};
    D2D1_RECT_F _barPauseRect{};
    D2D1_RECT_F _barStopRect{};
    D2D1_RECT_F _barSeekRect{};
    D2D1_RECT_F _barTimeRect{};
    int _hoverTickCount = 0;
    ULONGLONG _barLastSeekTick = 0;
    ULONGLONG _barLastDragSeekTick = 0;

    // Worker thread state
    std::mutex _wMtx;
    std::condition_variable _wCv;
    std::deque<std::function<void()>> _wQueue;
    bool _wStopping = false;
    std::thread _worker;
    libvlc_instance_t* _vlc = nullptr;
    std::vector<WorkerSlot> _workerSlots;
};

} // namespace reel
