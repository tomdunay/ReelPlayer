#include "ui/FileBrowserPanel.h"
#include "core/MediaFiles.h"
#include "core/StrUtil.h"
#include "ui/Dialogs.h"
#include <commctrl.h>
#include <shellapi.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <thread>

namespace fs = std::filesystem;

namespace reel {

namespace {
constexpr UINT_PTR TimerAnimId = 71;
constexpr UINT WM_APP_DRIVE_LABELS  = WM_APP + 51;
constexpr UINT WM_APP_MOVE_PROGRESS = WM_APP + 52;
constexpr UINT WM_APP_MOVE_DONE     = WM_APP + 53;

struct DriveLabelsMsg {
    uint64_t gen = 0;
    std::vector<std::pair<std::wstring, std::wstring>> labels; // (path, displayLabel)
};

struct MoveProgressMsg {
    std::wstring srcPath;
    float fraction = 0.0f;
};

struct MoveDoneMsg {
    std::wstring srcPath;
    std::wstring dstPath;
    std::wstring destDir;
    bool ok = false;
    std::wstring errMsg;
};

constexpr int BTN_UP         = 1;
constexpr int BTN_BROWSE     = 2;
constexpr int BTN_SORT       = 3;
constexpr int BTN_REFRESH    = 4;
constexpr int BTN_CLOSE      = 5;
constexpr int BTN_SEARCH     = 6;
constexpr int BTN_DUAL       = 7;
constexpr int BTN_NEW_FOLDER = 8;

constexpr UINT IDC_FILTER_EDIT      = 901;
constexpr UINT CTX_PLAY             = 601;
constexpr UINT CTX_DELETE           = 602;
constexpr UINT CTX_OPENROOT         = 603;
constexpr UINT CTX_REVEAL           = 604;
constexpr UINT CTX_MOVE_CHOOSE      = 605;
constexpr UINT CTX_RENAME           = 606;
constexpr UINT CTX_NEW_FOLDER       = 607;
constexpr UINT CTX_MOVE_RECENT_BASE = 620;

constexpr float kHeaderH = 48.0f;
constexpr float kFilterH = 34.0f;
constexpr float kRowH    = 32.0f;
constexpr float kIndent  = 18.0f;

inline D2D1_COLOR_F rgba(uint32_t hex, float a = 1.0f) {
    return D2D1::ColorF(
        ((hex >> 16) & 0xFF) / 255.0f,
        ((hex >> 8) & 0xFF) / 255.0f,
        (hex & 0xFF) / 255.0f,
        a);
}

inline bool ptInRect(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

float panelDpiScale(HWND hwnd) {
    UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 96;
    return dpi > 0 ? static_cast<float>(dpi) / 96.0f : 1.0f;
}

bool isSkippedSystemDir(const std::wstring& name) {
    if (name.empty() || name[0] == L'.') return true;
    return _wcsicmp(name.c_str(), L"$RECYCLE.BIN") == 0 ||
           _wcsicmp(name.c_str(), L"System Volume Information") == 0 ||
           _wcsicmp(name.c_str(), L"Recovery") == 0 ||
           _wcsicmp(name.c_str(), L"Config.Msi") == 0;
}

std::wstring makeExtBadge(const std::wstring& filename) {
    fs::path p(filename);
    std::wstring ext = p.extension().wstring();
    if (!ext.empty() && ext[0] == L'.') ext.erase(0, 1);
    for (auto& c : ext) c = static_cast<wchar_t>(towupper(c));
    if (ext.size() > 4) ext.resize(4);
    return ext;
}

std::wstring formatFileSize(uint64_t bytes) {
    wchar_t buf[32];
    constexpr double kKB = 1024.0;
    constexpr double kMB = 1024.0 * 1024.0;
    constexpr double kGB = 1024.0 * 1024.0 * 1024.0;
    if (bytes >= static_cast<uint64_t>(kGB)) {
        double gb = static_cast<double>(bytes) / kGB;
        std::swprintf(buf, 32, gb >= 100.0 ? L"%.0f GB" : L"%.1f GB", gb);
    } else if (bytes >= static_cast<uint64_t>(kMB)) {
        double mb = static_cast<double>(bytes) / kMB;
        std::swprintf(buf, 32, mb >= 100.0 ? L"%.0f MB" : L"%.1f MB", mb);
    } else if (bytes >= static_cast<uint64_t>(kKB)) {
        std::swprintf(buf, 32, L"%.0f KB", static_cast<double>(bytes) / kKB);
    } else {
        std::swprintf(buf, 32, L"%llu B", static_cast<unsigned long long>(bytes));
    }
    return buf;
}

std::wstring normalizeDirPath(const std::wstring& dir) {
    if (dir.empty()) return {};
    std::wstring norm = fs::path(dir).lexically_normal().wstring();
    while (norm.size() > 3 && (norm.back() == L'\\' || norm.back() == L'/')) {
        norm.pop_back();
    }
    return norm;
}

std::wstring escapeMenuAmpersands(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size() + 4);
    for (wchar_t c : s) {
        if (c == L'&') out.push_back(L'&');
        out.push_back(c);
    }
    return out;
}
} // namespace

FileBrowserPanel::FileBrowserPanel(D2DContext& ctx) : _ctx(ctx) {}

FileBrowserPanel::~FileBrowserPanel() {
    if (_hwnd && _animTimerActive) KillTimer(_hwnd, TimerAnimId);
    releaseTarget();
    if (_tipHwnd) DestroyWindow(_tipHwnd);
    if (_filterBgBrush) { DeleteObject(_filterBgBrush); _filterBgBrush = nullptr; }
    if (_filterFont) { DeleteObject(_filterFont); _filterFont = nullptr; }
    if (_hwnd) DestroyWindow(_hwnd);
}

static LRESULT CALLBACK filterEditSubProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* orig = reinterpret_cast<WNDPROC>(GetPropW(hwnd, L"ReelOrigProc"));
    if (msg == WM_KEYDOWN && wp == VK_ESCAPE) {
        SendMessageW(GetParent(hwnd), WM_COMMAND, MAKEWPARAM(IDC_FILTER_EDIT, 0x7FFF), reinterpret_cast<LPARAM>(hwnd));
        return 0;
    }
    return orig ? CallWindowProcW(orig, hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

bool FileBrowserPanel::create(HWND parent, HINSTANCE hInst) {
    _parent = parent;
    static bool registered = false;
    const wchar_t* cls = L"ReelD2DFileBrowser";
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = &FileBrowserPanel::wndProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = cls;
        RegisterClassExW(&wc);

        WNDCLASSEXW twc{};
        twc.cbSize = sizeof(twc);
        twc.lpfnWndProc = DefWindowProcW;
        twc.hInstance = hInst;
        twc.lpszClassName = L"ReelFileBrowserTip";
        RegisterClassExW(&twc);
        registered = true;
    }

    _hwnd = CreateWindowExW(0, cls, L"", WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
                            0, 0, 280, 500, parent, nullptr, hInst, this);
    if (_hwnd) {
        _tipHwnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
            L"ReelFileBrowserTip", L"", WS_POPUP, 0, 0, 1, 1, parent, nullptr, hInst, nullptr);
        _filterEdit = CreateWindowExW(0, L"EDIT", L"",
                                      WS_CHILD | ES_AUTOHSCROLL,
                                      12, 54, 200, 22, _hwnd,
                                      reinterpret_cast<HMENU>(static_cast<UINT_PTR>(IDC_FILTER_EDIT)), hInst, nullptr);
        if (_filterEdit) {
            float scale = panelDpiScale(_hwnd);
            _filterFont = CreateFontW(-static_cast<int>(std::lround(12.5f * scale)), 0, 0, 0, FW_NORMAL,
                                      FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                      CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
            if (_filterFont) SendMessageW(_filterEdit, WM_SETFONT, reinterpret_cast<WPARAM>(_filterFont), FALSE);
            SendMessageW(_filterEdit, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"Filter videos..."));
            _origFilterProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(_filterEdit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&filterEditSubProc)));
            SetPropW(_filterEdit, L"ReelOrigProc", reinterpret_cast<HANDLE>(_origFilterProc));
        }
        _filterBgBrush = CreateSolidBrush(_dark ? RGB(0x1E, 0x1E, 0x28) : RGB(0xFF, 0xFF, 0xFF));
    }
    return _hwnd != nullptr;
}

void FileBrowserPanel::setDarkTheme(bool dark) {
    _dark = dark;
    if (_filterBgBrush) DeleteObject(_filterBgBrush);
    _filterBgBrush = CreateSolidBrush(_dark ? RGB(0x1E, 0x1E, 0x28) : RGB(0xFF, 0xFF, 0xFF));
    if (_filterEdit) InvalidateRect(_filterEdit, nullptr, TRUE);
    redraw();
}

void FileBrowserPanel::setSort(FileSortMode mode, bool ascending) {
    _sortMode = mode;
    _sortAsc = ascending;
    if (_root) {
        sortNodeRecursive(_root.get());
        rebuildFlatRows();
        clampScroll();
        redraw();
    }
}

void FileBrowserPanel::sortNodeRecursive(Node* node) {
    if (!node || !node->isDir) return;
    // Don't reorder top-level drive letters (C:, D:, ...)
    if (node != _root.get() && !node->children.empty()) {
        std::sort(node->children.begin(), node->children.end(),
            [this](const std::unique_ptr<Node>& a, const std::unique_ptr<Node>& b) {
                if (a->isDir != b->isDir) return a->isDir > b->isDir; // folders always first
                if (a->isDir) {
                    if (_sortMode == FileSortMode::DateCreated && a->createdTime != b->createdTime)
                        return _sortAsc ? (a->createdTime < b->createdTime) : (a->createdTime > b->createdTime);
                    return MediaFiles::naturalLess(a->name, b->name);
                }
                if (_sortMode == FileSortMode::Size && a->sizeBytes != b->sizeBytes)
                    return _sortAsc ? (a->sizeBytes < b->sizeBytes) : (a->sizeBytes > b->sizeBytes);
                if (_sortMode == FileSortMode::DateCreated && a->createdTime != b->createdTime)
                    return _sortAsc ? (a->createdTime < b->createdTime) : (a->createdTime > b->createdTime);
                int cmp = MediaFiles::naturalCompare(a->name, b->name);
                return (_sortMode == FileSortMode::Name && !_sortAsc) ? (cmp > 0) : (cmp < 0);
            });
    }
    for (auto& ch : node->children) {
        if (ch->isDir && ch->loaded) sortNodeRecursive(ch.get());
    }
}

void FileBrowserPanel::showSortMenu(int screenX, int screenY) {
    constexpr UINT SORT_NAME = 701;
    constexpr UINT SORT_SIZE = 702;
    constexpr UINT SORT_DATE = 703;
    constexpr UINT SORT_ASC  = 704;
    constexpr UINT SORT_DESC = 705;

    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | (_sortMode == FileSortMode::Name ? MF_CHECKED : 0), SORT_NAME, L"Sort by Name");
    AppendMenuW(menu, MF_STRING | (_sortMode == FileSortMode::Size ? MF_CHECKED : 0), SORT_SIZE, L"Sort by Size");
    AppendMenuW(menu, MF_STRING | (_sortMode == FileSortMode::DateCreated ? MF_CHECKED : 0), SORT_DATE, L"Sort by Date Created");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (_sortAsc ? MF_CHECKED : 0), SORT_ASC, L"Ascending");
    AppendMenuW(menu, MF_STRING | (!_sortAsc ? MF_CHECKED : 0), SORT_DESC, L"Descending");

    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenX, screenY, 0, _hwnd, nullptr);
    DestroyMenu(menu);

    FileSortMode nextMode = _sortMode;
    bool nextAsc = _sortAsc;
    if (cmd == SORT_NAME) { nextMode = FileSortMode::Name; nextAsc = true; }
    else if (cmd == SORT_SIZE) { nextMode = FileSortMode::Size; nextAsc = false; }        // largest first by default
    else if (cmd == SORT_DATE) { nextMode = FileSortMode::DateCreated; nextAsc = false; } // newest first by default
    else if (cmd == SORT_ASC) nextAsc = true;
    else if (cmd == SORT_DESC) nextAsc = false;
    else return;

    setSort(nextMode, nextAsc);
    if (_cb.onSortChanged) _cb.onSortChanged(nextMode, nextAsc);
}

void FileBrowserPanel::setActiveFile(const std::wstring& path) {
    if (_activeFile == path) return;
    _activeFile = path;
    redraw();
}

void FileBrowserPanel::setDualPaneButtonVisible(bool visible) {
    _showDualPaneBtn = visible;
    redraw();
}

void FileBrowserPanel::setDualPaneMode(DualPaneArrow arrow, bool isTargetPane, std::function<std::wstring()> getTargetDir) {
    _dualArrow = arrow;
    _isTargetPane = isTargetPane;
    _getDualPaneTargetDir = std::move(getTargetDir);
    _hoverMoveArrow = false;
    redraw();
}

void FileBrowserPanel::highlightFile(const std::wstring& path) {
    _highlightPath = path;
    _highlightAlpha = 1.0f;
    if (!path.empty()) {
        if (Node* n = findNodeByPath(_root.get(), path)) {
            scrollToNode(n, 2.0f);
        }
        ensureAnimTimer();
    }
    redraw();
}

void FileBrowserPanel::reloadDirectoryNode(const std::wstring& dir) {
    if (!_root || dir.empty()) return;
    std::wstring norm = normalizeDirPath(dir);
    if (Node* n = findDirNode(_root.get(), norm)) {
        bool wasExpanded = n->expanded;
        n->loaded = false;
        loadChildren(n);
        n->expanded = wasExpanded;
        rebuildFlatRows();
        clampScroll();
        redraw();
    }
}

void FileBrowserPanel::removeFileNodeByPath(const std::wstring& filePath) {
    if (!_root || filePath.empty()) return;
    Node* n = findNodeByPath(_root.get(), filePath);
    if (!n || n->isDir) return;
    if (_selectedNode == n) _selectedNode = nullptr;
    if (Node* par = n->parent) {
        auto& v = par->children;
        v.erase(std::remove_if(v.begin(), v.end(), [n](const std::unique_ptr<Node>& p) { return p.get() == n; }), v.end());
    }
    rebuildFlatRows();
    clampScroll();
    redraw();
}

void FileBrowserPanel::ensureTarget() {
    if (_rt || !_hwnd || !_ctx.d2d) return;
    RECT rc{};
    GetClientRect(_hwnd, &rc);
    if (SUCCEEDED(_ctx.d2d->CreateHwndRenderTarget(
            D2D1::RenderTargetProperties(),
            D2D1::HwndRenderTargetProperties(_hwnd, D2D1::SizeU(std::max<LONG>(1, rc.right), std::max<LONG>(1, rc.bottom))),
            &_rt)) && _rt) {
        float dpi = panelDpiScale(_hwnd) * 96.0f;
        _rt->SetDpi(dpi, dpi);
        _rt->CreateSolidColorBrush(rgba(0xFFFFFF), &_brush);
    }
}

void FileBrowserPanel::releaseTarget() {
    if (_brush) { _brush->Release(); _brush = nullptr; }
    if (_rt) { _rt->Release(); _rt = nullptr; }
}

void FileBrowserPanel::redraw() {
    if (_hwnd && IsWindowVisible(_hwnd)) InvalidateRect(_hwnd, nullptr, FALSE);
}

void FileBrowserPanel::ensureAnimTimer() {
    if (!_qpcFreq) {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        _qpcFreq = f.QuadPart > 0 ? f.QuadPart : 10000000;
    }
    if (!_animTimerActive && _hwnd) {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        _lastAnimQpc = now.QuadPart;
        // 8ms interval avoids Windows 15.6ms timer quantization doubling 16ms -> 31.2ms (32 FPS)
        SetTimer(_hwnd, TimerAnimId, 8, nullptr);
        _animTimerActive = true;
    }
}

void FileBrowserPanel::tickAnimations() {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    float dt = (_lastAnimQpc > 0 && _qpcFreq > 0)
        ? static_cast<float>(now.QuadPart - _lastAnimQpc) / static_cast<float>(_qpcFreq)
        : (1.0f / 60.0f);
    _lastAnimQpc = now.QuadPart;
    dt = std::clamp(dt, 0.001f, 0.05f);

    bool active = false;
    bool treeChanged = false;

    // Frame-rate-independent smooth folder expand/collapse
    float folderFactor = 1.0f - std::exp(-16.0f * dt);
    std::function<void(Node*)> stepNode = [&](Node* n) {
        if (!n) return;
        float target = n->expanded ? 1.0f : 0.0f;
        float diff = target - n->expandAnim;
        if (std::abs(diff) > 0.004f) {
            n->expandAnim += diff * folderFactor;
            if (std::abs(target - n->expandAnim) <= 0.006f) n->expandAnim = target;
            else active = true;
            treeChanged = true;
        } else if (n->expandAnim != target) {
            n->expandAnim = target;
            treeChanged = true;
        }
        if (n->expandAnim > 0.001f || n->expanded) {
            for (auto& ch : n->children) stepNode(ch.get());
        }
    };
    if (_root) {
        for (auto& ch : _root->children) stepNode(ch.get());
    }

    // Frame-rate-independent silky smooth scroll easing
    float scrollFactor = 1.0f - std::exp(-18.0f * dt);
    float sdiff = _targetScrollY - _scrollY;
    if (std::abs(sdiff) > 0.15f) {
        _scrollY += sdiff * scrollFactor;
        if (std::abs(_targetScrollY - _scrollY) <= 0.2f) _scrollY = _targetScrollY;
        else active = true;
    } else {
        _scrollY = _targetScrollY;
    }

    // Smooth fade-out of newly arrived file highlight
    if (_highlightAlpha > 0.005f) {
        _highlightAlpha = std::max(0.0f, _highlightAlpha - dt * 0.85f);
        if (_highlightAlpha > 0.005f) active = true;
        else _highlightPath.clear();
    }

    if (treeChanged) rebuildFlatRows();
    clampScroll();
    // Present immediately so WM_PAINT isn't delayed behind other low-priority messages
    if (_hwnd && IsWindowVisible(_hwnd)) {
        RedrawWindow(_hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
    }

    if (!active && _animTimerActive && _hwnd) {
        KillTimer(_hwnd, TimerAnimId);
        _animTimerActive = false;
    }
}

void FileBrowserPanel::loadChildren(Node* dirNode) {
    if (!dirNode || !dirNode->isDir || dirNode->loaded) return;
    dirNode->loaded = true;
    dirNode->children.clear();

    std::wstring base = dirNode->path;
    if (!base.empty() && base.back() != L'\\' && base.back() != L'/') base.push_back(L'\\');
    std::wstring pattern = base + L"*";

    WIN32_FIND_DATAW fd{};
    HANDLE hf = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (hf == INVALID_HANDLE_VALUE) return;

    auto fileTimeToU64 = [](const FILETIME& ft) -> uint64_t {
        return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
    };

    do {
        std::wstring name(fd.cFileName);
        if (name == L"." || name == L"..") continue;
        bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (isDir) {
            if (isSkippedSystemDir(name)) continue;
            auto n = std::make_unique<Node>();
            n->name = name;
            n->path = base + name;
            n->isDir = true;
            n->createdTime = fileTimeToU64(fd.ftCreationTime);
            n->parent = dirNode;
            dirNode->children.push_back(std::move(n));
        } else if (MediaFiles::isVideo(name)) {
            uint64_t bytes = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | static_cast<uint64_t>(fd.nFileSizeLow);
            auto n = std::make_unique<Node>();
            n->name = name;
            n->path = base + name;
            n->extBadge = makeExtBadge(name);
            n->sizeBytes = bytes;
            if (bytes > 0) n->sizeText = formatFileSize(bytes);
            n->createdTime = fileTimeToU64(fd.ftCreationTime);
            n->isDir = false;
            n->loaded = true;
            n->parent = dirNode;
            dirNode->children.push_back(std::move(n));
        }
    } while (FindNextFileW(hf, &fd));
    FindClose(hf);

    sortNodeRecursive(dirNode);
}

void FileBrowserPanel::populateDrives() {
    _currentDir.clear();
    _currentDirNode = nullptr;
    _selectedNode = nullptr;
    _hoverRow = -1;
    _scrollY = _targetScrollY = 0.0f;

    _root = std::make_unique<Node>();
    _root->name = L"This PC";
    _root->isDir = true;
    _root->loaded = true;
    _root->expanded = true;
    _root->expandAnim = 1.0f;

    DWORD mask = GetLogicalDrives();
    std::vector<std::wstring> queryDrives;
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        wchar_t drv[4] = { static_cast<wchar_t>(L'A' + i), L':', L'\\', L'\0' };
        UINT type = GetDriveTypeW(drv);
        if (type == DRIVE_NO_ROOT_DIR || type == DRIVE_UNKNOWN) continue;
        auto n = std::make_unique<Node>();
        n->name = drv;
        n->path = drv;
        n->isDir = true;
        n->isDrive = true;
        n->parent = _root.get();
        _root->children.push_back(std::move(n));
        if (type == DRIVE_FIXED || type == DRIVE_REMOVABLE) {
            queryDrives.emplace_back(drv);
        }
    }
    rebuildFlatRows();
    redraw();

    // Fetch volume labels off the UI thread so sleeping USB/network drives never stall opening
    if (!queryDrives.empty() && _hwnd) {
        uint64_t gen = ++_driveLabelGen;
        HWND target = _hwnd;
        std::thread([target, gen, drives = std::move(queryDrives)]() {
            auto* msg = new DriveLabelsMsg{ gen, {} };
            for (const auto& drv : drives) {
                wchar_t volName[128] = {};
                if (GetVolumeInformationW(drv.c_str(), volName, 128, nullptr, nullptr, nullptr, nullptr, 0) && volName[0]) {
                    std::wstring label = std::wstring(volName) + L" (" + drv[0] + L":)";
                    msg->labels.emplace_back(drv, std::move(label));
                }
            }
            if (msg->labels.empty() || !PostMessageW(target, WM_APP_DRIVE_LABELS, 0, reinterpret_cast<LPARAM>(msg))) {
                delete msg;
            }
        }).detach();
    }
}

void FileBrowserPanel::scrollToNode(Node* target, float topPaddingRows) {
    if (!target) return;
    for (const auto& r : _rows) {
        if (r.node == target) {
            float desired = std::max(0.0f, r.y - topPaddingRows * kRowH);
            _scrollY = _targetScrollY = desired;
            clampScroll();
            return;
        }
    }
}

void FileBrowserPanel::expandPathInTree(const std::wstring& dir) {
    if (!_root) populateDrives();
    std::error_code ec;
    fs::path norm = fs::weakly_canonical(fs::path(dir), ec);
    if (ec || norm.empty()) norm = fs::path(dir).lexically_normal();

    // Collect ancestor chain from drive root down to target directory
    std::vector<fs::path> chain;
    for (fs::path cur = norm; !cur.empty(); ) {
        chain.push_back(cur);
        fs::path par = cur.parent_path();
        if (par == cur) break;
        cur = par;
    }
    std::reverse(chain.begin(), chain.end());

    Node* curNode = _root.get();
    for (const auto& step : chain) {
        std::wstring stepStr = step.wstring();
        Node* match = nullptr;
        for (auto& ch : curNode->children) {
            if (!ch->isDir) continue;
            // Compare paths case-insensitively (ignoring trailing backslash except drive root)
            std::wstring a = ch->path, b = stepStr;
            while (a.size() > 3 && (a.back() == L'\\' || a.back() == L'/')) a.pop_back();
            while (b.size() > 3 && (b.back() == L'\\' || b.back() == L'/')) b.pop_back();
            if (_wcsicmp(a.c_str(), b.c_str()) == 0) {
                match = ch.get();
                break;
            }
        }
        if (!match) break;
        if (!match->loaded) loadChildren(match);
        match->expanded = true;
        match->expandAnim = 1.0f;
        curNode = match;
    }

    _currentDir = curNode && curNode != _root.get() ? curNode->path : dir;
    _currentDirNode = (curNode && curNode != _root.get()) ? curNode : nullptr;
    _selectedNode = _currentDirNode;

    // Also select the currently playing video node if it's inside this folder
    Node* scrollTarget = _currentDirNode;
    if (_currentDirNode && !_activeFile.empty()) {
        for (auto& ch : _currentDirNode->children) {
            if (!ch->isDir && _wcsicmp(ch->path.c_str(), _activeFile.c_str()) == 0) {
                _selectedNode = ch.get();
                break;
            }
        }
    }

    rebuildFlatRows();
    // Scroll once viewport height is known so the opened movie folder sits cleanly near the top
    // with 2 parent tree rows visible above it.
    _pendingScrollNode = scrollTarget;
    scrollToNode(scrollTarget, 2.0f);
}

void FileBrowserPanel::openDirectory(const std::wstring& dir) {
    // Copy before populateDrives() clears _currentDir (prevents aliasing when called as openDirectory(_currentDir))
    std::wstring targetDir = dir;
    std::error_code ec;
    if (targetDir.empty() || !fs::exists(fs::path(targetDir), ec) || !fs::is_directory(fs::path(targetDir), ec)) {
        populateDrives();
        return;
    }
    populateDrives();
    expandPathInTree(targetDir);
    if (_cb.onDirectoryChanged && !_currentDir.empty()) _cb.onDirectoryChanged(_currentDir);
    redraw();
}

void FileBrowserPanel::refresh() {
    if (_currentDir.empty()) populateDrives();
    else openDirectory(_currentDir);
}

void FileBrowserPanel::navigateUp() {
    if (_currentDir.empty()) return;
    fs::path p(_currentDir);
    fs::path parent = p.parent_path();
    if (parent.empty() || parent == p) {
        populateDrives();
    } else {
        openDirectory(parent.wstring());
    }
}

void FileBrowserPanel::browseForFolder() {
    if (auto folder = Dialogs::openFolder(_parent ? _parent : _hwnd, _currentDir)) {
        openDirectory(*folder);
    }
}

float FileBrowserPanel::listTop() const {
    return _filterVisible ? (kHeaderH + kFilterH) : kHeaderH;
}

void FileBrowserPanel::focusSearch() {
    setFilterVisible(true, true);
}

void FileBrowserPanel::setFilterVisible(bool visible, bool focusEdit) {
    if (_filterVisible != visible) {
        _filterVisible = visible;
        if (!visible) {
            _filterText.clear();
            _filterLower.clear();
            if (_filterEdit) {
                SetWindowTextW(_filterEdit, L"");
                ShowWindow(_filterEdit, SW_HIDE);
            }
            rebuildFlatRows();
            clampScroll();
        } else {
            layoutFilterEdit();
            if (_filterEdit) ShowWindow(_filterEdit, SW_SHOW);
        }
        redraw();
    }
    if (visible && focusEdit && _filterEdit) {
        SetFocus(_filterEdit);
        SendMessageW(_filterEdit, EM_SETSEL, 0, -1);
    }
}

void FileBrowserPanel::layoutFilterEdit() {
    if (!_filterEdit || !_hwnd) return;
    RECT rc{};
    GetClientRect(_hwnd, &rc);
    float scale = panelDpiScale(_hwnd);
    float innerW = std::max(40.0f, static_cast<float>(rc.right - rc.left) / scale - static_cast<float>(SplitterDip));
    float left = 30.0f;
    float right = std::max(left + 20.0f, innerW - (_filterText.empty() ? 16.0f : 34.0f));
    float top = kHeaderH + 8.0f;
    float height = 18.0f;
    MoveWindow(_filterEdit,
               static_cast<int>(std::lround(left * scale)),
               static_cast<int>(std::lround(top * scale)),
               std::max(10, static_cast<int>(std::lround((right - left) * scale))),
               std::max(14, static_cast<int>(std::lround(height * scale))),
               TRUE);
    _filterClearRc = D2D1::RectF(innerW - 30.0f, kHeaderH + 6.0f, innerW - 10.0f, kHeaderH + kFilterH - 6.0f);
}

bool FileBrowserPanel::nodeMatchesFilter(const Node* node) const {
    if (!node || _filterLower.empty()) return true;
    if (!node->isDir) {
        return toLower(node->name).find(_filterLower) != std::wstring::npos;
    }
    for (const auto& ch : node->children) {
        if (nodeMatchesFilter(ch.get())) return true;
    }
    return false;
}

void FileBrowserPanel::flattenChildren(Node* parent, int depth, float scaleAlpha, float& y) {
    const bool filtering = !_filterLower.empty();
    for (auto& ch : parent->children) {
        if (filtering && !nodeMatchesFilter(ch.get())) continue;
        float h = kRowH * scaleAlpha;
        if (h >= 0.5f) {
            _rows.push_back(FlatRow{ ch.get(), depth, y, h, scaleAlpha });
            if (filtering && !ch->isDir) ++_filterMatchCount;
            y += h;
        }
        if (ch->isDir && !ch->children.empty()) {
            if (filtering) {
                flattenChildren(ch.get(), depth + 1, scaleAlpha, y);
            } else if (ch->expandAnim > 0.005f) {
                flattenChildren(ch.get(), depth + 1, scaleAlpha * ch->expandAnim, y);
            }
        }
    }
}

void FileBrowserPanel::rebuildFlatRows() {
    _rows.clear();
    _filterMatchCount = 0;
    float y = 6.0f;
    if (_root) flattenChildren(_root.get(), 0, 1.0f, y);
    _totalContentH = y + 8.0f;
}

void FileBrowserPanel::clampScroll() {
    float maxScroll = std::max(0.0f, _totalContentH - _lastViewH);
    _targetScrollY = std::clamp(_targetScrollY, 0.0f, maxScroll);
    _scrollY = std::clamp(_scrollY, 0.0f, maxScroll);
}

void FileBrowserPanel::toggleFolder(Node* node) {
    if (!node || !node->isDir) return;
    if (!node->expanded) {
        if (!node->loaded) loadChildren(node);
        node->expanded = true;
        _currentDir = node->path;
        _currentDirNode = node;
        if (_cb.onDirectoryChanged) _cb.onDirectoryChanged(node->path);
    } else {
        node->expanded = false;
    }
    ensureAnimTimer();
    rebuildFlatRows();
    redraw();
}

void FileBrowserPanel::deleteNode(Node* node, bool confirm) {
    if (!node || node->isDir) return;
    std::wstring path = node->path;
    std::wstring name = node->name;
    if (confirm) {
        std::wstring prompt = L"Move \"" + name + L"\" to the Recycle Bin?";
        if (MessageBoxW(_parent ? _parent : _hwnd, prompt.c_str(), L"Delete Video File",
                        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
            return;
        }
    }

    if (_cb.onBeforeDelete) _cb.onBeforeDelete(path);

    std::wstring doubleNull = path;
    doubleNull.push_back(L'\0');
    doubleNull.push_back(L'\0');

    SHFILEOPSTRUCTW op{};
    op.hwnd = _parent ? _parent : _hwnd;
    op.wFunc = FO_DELETE;
    op.pFrom = doubleNull.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT;
    int res = SHFileOperationW(&op);
    if (res == 0 && !op.fAnyOperationsAborted) {
        if (_selectedNode == node) _selectedNode = nullptr;
        if (Node* par = node->parent) {
            auto& v = par->children;
            v.erase(std::remove_if(v.begin(), v.end(), [node](const std::unique_ptr<Node>& p) { return p.get() == node; }), v.end());
        }
        rebuildFlatRows();
        clampScroll();
        redraw();
        if (_cb.onFileDeleted) _cb.onFileDeleted(path);
    } else {
        MessageBoxW(_parent ? _parent : _hwnd,
                    L"Could not delete the file. It may be in use by another program.",
                    L"Delete Video File", MB_OK | MB_ICONERROR);
    }
}

void FileBrowserPanel::renameNode(Node* node) {
    if (!node || node->isDir) return;
    HWND owner = _parent ? _parent : _hwnd;
    std::wstring oldPath = node->path;
    std::wstring oldName = node->name;

    auto newNameOpt = Dialogs::promptText(owner, L"Rename Video File", L"New file name:", oldName, true);
    if (!newNameOpt) return;
    std::wstring newName = *newNameOpt;
    if (newName.empty() || newName == oldName) return;

    // Validate filename characters
    for (wchar_t c : newName) {
        if (wcschr(L"<>:\"/\\|?*", c) != nullptr) {
            MessageBoxW(owner,
                        L"File names cannot contain any of the following characters: \\ / : * ? \" < > |",
                        L"Rename Video File", MB_OK | MB_ICONWARNING);
            return;
        }
    }

    fs::path oldFs(oldPath);
    fs::path newFs = oldFs.parent_path() / newName;
    std::wstring newPath = newFs.wstring();
    std::error_code ec;
    if (_wcsicmp(oldPath.c_str(), newPath.c_str()) != 0 && fs::exists(newFs, ec)) {
        MessageBoxW(owner,
                    L"A file with that name already exists in this folder.",
                    L"Rename Video File", MB_OK | MB_ICONWARNING);
        return;
    }

    if (_cb.onBeforeDelete) _cb.onBeforeDelete(oldPath);

    bool ok = MoveFileW(oldPath.c_str(), newPath.c_str()) != 0;
    if (!ok) {
        Sleep(150);
        ok = MoveFileW(oldPath.c_str(), newPath.c_str()) != 0;
    }
    if (ok) {
        node->name = newName;
        node->path = newPath;
        node->extBadge = makeExtBadge(newName);
        if (_wcsicmp(_activeFile.c_str(), oldPath.c_str()) == 0) _activeFile = newPath;
        if (node->parent) sortNodeRecursive(node->parent);
        rebuildFlatRows();
        clampScroll();
        redraw();
        if (_cb.onFileRenamed) _cb.onFileRenamed(oldPath, newPath);
    } else {
        MessageBoxW(owner,
                    L"Could not rename the file. It may be in use by another program.",
                    L"Rename Video File", MB_OK | MB_ICONERROR);
    }
}

void FileBrowserPanel::setRecentMoveDirs(const std::vector<std::wstring>& dirs) {
    _recentMoveDirs.clear();
    for (const auto& d : dirs) {
        std::wstring norm = normalizeDirPath(d);
        if (norm.empty()) continue;
        bool dup = false;
        for (const auto& existing : _recentMoveDirs) {
            if (_wcsicmp(existing.c_str(), norm.c_str()) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            _recentMoveDirs.push_back(std::move(norm));
            if (_recentMoveDirs.size() >= MaxRecentMoveDirs) break;
        }
    }
}

void FileBrowserPanel::rememberMoveDirectory(const std::wstring& dir) {
    std::wstring norm = normalizeDirPath(dir);
    if (norm.empty()) return;
    _recentMoveDirs.erase(
        std::remove_if(_recentMoveDirs.begin(), _recentMoveDirs.end(),
            [&norm](const std::wstring& existing) { return _wcsicmp(existing.c_str(), norm.c_str()) == 0; }),
        _recentMoveDirs.end());
    _recentMoveDirs.insert(_recentMoveDirs.begin(), std::move(norm));
    if (_recentMoveDirs.size() > MaxRecentMoveDirs) {
        _recentMoveDirs.resize(MaxRecentMoveDirs);
    }
    if (_cb.onRecentMoveDirsChanged) _cb.onRecentMoveDirsChanged(_recentMoveDirs);
}

FileBrowserPanel::Node* FileBrowserPanel::findDirNode(Node* cur, const std::wstring& normPath) {
    if (!cur) return nullptr;
    if (cur != _root.get() && cur->isDir) {
        if (_wcsicmp(normalizeDirPath(cur->path).c_str(), normPath.c_str()) == 0) return cur;
    }
    for (auto& ch : cur->children) {
        if (ch->isDir) {
            if (Node* found = findDirNode(ch.get(), normPath)) return found;
        }
    }
    return nullptr;
}

FileBrowserPanel::Node* FileBrowserPanel::findNodeByPath(Node* cur, const std::wstring& path) {
    if (!cur) return nullptr;
    if (cur != _root.get() && _wcsicmp(cur->path.c_str(), path.c_str()) == 0) return cur;
    for (auto& ch : cur->children) {
        if (Node* found = findNodeByPath(ch.get(), path)) return found;
    }
    return nullptr;
}

bool FileBrowserPanel::canQuickMoveNode(const Node* node, std::wstring* outTargetDir) const {
    if (!node || node->isDir || _dualArrow == DualPaneArrow::None || !_getDualPaneTargetDir) return false;
    std::wstring dest = normalizeDirPath(_getDualPaneTargetDir());
    if (dest.empty()) return false;
    std::wstring srcParent = normalizeDirPath(fs::path(node->path).parent_path().wstring());
    if (_wcsicmp(dest.c_str(), srcParent.c_str()) == 0) return false;
    if (outTargetDir) *outTargetDir = std::move(dest);
    return true;
}

void FileBrowserPanel::createNewFolder(const std::wstring& parentDir) {
    HWND owner = _parent ? _parent : _hwnd;
    std::wstring baseDir = normalizeDirPath(parentDir);
    if (baseDir.empty()) {
        MessageBoxW(owner, L"Open a drive or folder first before creating a new subfolder.",
                    L"New Folder", MB_OK | MB_ICONINFORMATION);
        return;
    }
    auto nameOpt = Dialogs::promptText(owner, L"New Folder", L"Folder name:", L"New Folder", false);
    if (!nameOpt || nameOpt->empty()) return;
    std::wstring folderName = *nameOpt;
    for (wchar_t c : folderName) {
        if (wcschr(L"<>:\"/\\|?*", c) != nullptr) {
            MessageBoxW(owner,
                        L"Folder names cannot contain any of the following characters: \\ / : * ? \" < > |",
                        L"New Folder", MB_OK | MB_ICONWARNING);
            return;
        }
    }
    fs::path newPath = fs::path(baseDir) / folderName;
    std::error_code ec;
    if (fs::exists(newPath, ec)) {
        MessageBoxW(owner, L"A folder with that name already exists here.",
                    L"New Folder", MB_OK | MB_ICONWARNING);
        return;
    }
    if (CreateDirectoryW(newPath.c_str(), nullptr)) {
        openDirectory(newPath.wstring());
    } else {
        MessageBoxW(owner, L"Could not create the folder. Check permissions for this location.",
                    L"New Folder", MB_OK | MB_ICONERROR);
    }
}

void FileBrowserPanel::moveNodeToDirectory(Node* node, const std::wstring& destDir) {
    if (!node || node->isDir || destDir.empty()) return;
    HWND owner = _parent ? _parent : _hwnd;
    std::wstring srcPath = node->path;
    std::wstring srcLower = toLower(srcPath);
    if (_activeMoves.find(srcLower) != _activeMoves.end()) return; // already moving

    std::wstring name = node->name;
    std::wstring normDest = normalizeDirPath(destDir);

    std::error_code ec;
    if (!fs::exists(fs::path(normDest), ec) || !fs::is_directory(fs::path(normDest), ec)) {
        MessageBoxW(owner,
                    L"The destination folder does not exist or is not accessible.",
                    L"Move Video File", MB_OK | MB_ICONERROR);
        return;
    }

    fs::path dstFsPath = fs::path(normDest) / fs::path(srcPath).filename();
    std::wstring dstPath = dstFsPath.wstring();

    if (_wcsicmp(srcPath.c_str(), dstPath.c_str()) == 0 ||
        (fs::exists(dstFsPath, ec) && fs::equivalent(fs::path(srcPath), dstFsPath, ec))) {
        return;
    }

    if (fs::exists(dstFsPath, ec)) {
        std::wstring prompt = L"\"" + name + L"\" already exists in \"" + normDest + L"\".\n\nReplace the existing file?";
        if (MessageBoxW(owner, prompt.c_str(), L"Move Video File",
                        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
            return;
        }
    }

    // Release file handle if this video is currently playing or being pre-warmed by ffmpeg
    if (_cb.onBeforeDelete) _cb.onBeforeDelete(srcPath);

    _activeMoves[srcLower] = 0.0f;
    redraw();

    HWND target = _hwnd;
    std::thread([target, srcPath, dstPath, normDest]() {
        // Wait briefly until Windows confirms exclusive delete access on the source file
        bool unlocked = false;
        for (int attempt = 0; attempt < 25; ++attempt) {
            HANDLE hTest = CreateFileW(srcPath.c_str(), DELETE | GENERIC_READ, 0, nullptr,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hTest != INVALID_HANDLE_VALUE) {
                CloseHandle(hTest);
                unlocked = true;
                break;
            }
            Sleep(30);
        }
        if (!unlocked) {
            auto* done = new MoveDoneMsg{ srcPath, dstPath, normDest, false,
                L"Could not move the file because it is currently in use by another program." };
            if (!PostMessageW(target, WM_APP_MOVE_DONE, 0, reinterpret_cast<LPARAM>(done))) delete done;
            return;
        }

        // Clear read-only attribute on source if set
        DWORD srcAttrs = GetFileAttributesW(srcPath.c_str());
        if (srcAttrs != INVALID_FILE_ATTRIBUTES && (srcAttrs & FILE_ATTRIBUTE_READONLY)) {
            SetFileAttributesW(srcPath.c_str(), srcAttrs & ~FILE_ATTRIBUTE_READONLY);
        }

        // 1. Try instant same-drive move first
        bool ok = MoveFileExW(srcPath.c_str(), dstPath.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
        std::wstring errMsg;

        if (!ok && GetLastError() == ERROR_NOT_SAME_DEVICE) {
            // 2. Cross-drive move: non-blocking CopyFileExW with live inline progress + delete source
            struct CopyCtx {
                HWND hwnd;
                std::wstring src;
                ULONGLONG lastTick = 0;
            } ctx{ target, srcPath, 0 };

            auto progressCb = [](LARGE_INTEGER totalSize, LARGE_INTEGER totalTransferred,
                                 LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD,
                                 HANDLE, HANDLE, LPVOID lpData) -> DWORD {
                auto* c = static_cast<CopyCtx*>(lpData);
                ULONGLONG now = GetTickCount64();
                if (now - c->lastTick >= 45 || totalTransferred.QuadPart >= totalSize.QuadPart) {
                    c->lastTick = now;
                    float frac = totalSize.QuadPart > 0
                        ? std::clamp(static_cast<float>(totalTransferred.QuadPart) / static_cast<float>(totalSize.QuadPart), 0.0f, 1.0f)
                        : 0.0f;
                    auto* p = new MoveProgressMsg{ c->src, frac };
                    if (!PostMessageW(c->hwnd, WM_APP_MOVE_PROGRESS, 0, reinterpret_cast<LPARAM>(p))) delete p;
                }
                return PROGRESS_CONTINUE;
            };

            BOOL cancelFlag = FALSE;
            if (CopyFileExW(srcPath.c_str(), dstPath.c_str(), progressCb, &ctx, &cancelFlag, 0)) {
                if (DeleteFileW(srcPath.c_str())) {
                    ok = true;
                } else {
                    errMsg = L"The file was copied to the destination, but the original file could not be deleted because it is in use.";
                }
            } else {
                errMsg = L"Could not copy the file to the destination. Check disk space and folder permissions.";
            }
        } else if (!ok) {
            errMsg = L"Could not move the file. It may be in use by another program or the destination may be read-only.";
        }

        auto* done = new MoveDoneMsg{ srcPath, dstPath, normDest, ok, std::move(errMsg) };
        if (!PostMessageW(target, WM_APP_MOVE_DONE, 0, reinterpret_cast<LPARAM>(done))) delete done;
    }).detach();
}

void FileBrowserPanel::showContextMenu(Node* node, int screenX, int screenY) {
    if (!node) return;
    HMENU menu = CreatePopupMenu();
    if (node->isDir) {
        AppendMenuW(menu, MF_STRING, CTX_OPENROOT, L"Open as Root Folder");
        AppendMenuW(menu, MF_STRING, CTX_NEW_FOLDER, L"New Folder...");
        AppendMenuW(menu, MF_STRING, CTX_REVEAL, L"Show in File Explorer");
    } else {
        AppendMenuW(menu, MF_STRING, CTX_PLAY, L"Play Video");
        AppendMenuW(menu, MF_STRING, CTX_REVEAL, L"Show in File Explorer");
        AppendMenuW(menu, MF_STRING, CTX_RENAME, L"Rename...\tF2");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        HMENU moveMenu = CreatePopupMenu();
        AppendMenuW(moveMenu, MF_STRING, CTX_MOVE_CHOOSE, L"Choose Folder...");
        if (!_recentMoveDirs.empty()) {
            AppendMenuW(moveMenu, MF_SEPARATOR, 0, nullptr);
            std::wstring parentDir = normalizeDirPath(fs::path(node->path).parent_path().wstring());
            for (size_t i = 0; i < _recentMoveDirs.size() && i < MaxRecentMoveDirs; ++i) {
                UINT flags = MF_STRING;
                if (_wcsicmp(normalizeDirPath(_recentMoveDirs[i]).c_str(), parentDir.c_str()) == 0) {
                    flags |= MF_GRAYED;
                }
                std::wstring label = escapeMenuAmpersands(_recentMoveDirs[i]);
                AppendMenuW(moveMenu, flags, CTX_MOVE_RECENT_BASE + static_cast<UINT>(i), label.c_str());
            }
        }
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(moveMenu), L"Move to");

        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, CTX_DELETE, L"Delete Video (Move to Recycle Bin)...\tDel");
    }
    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenX, screenY, 0, _hwnd, nullptr);
    DestroyMenu(menu);

    if (cmd == CTX_PLAY && !node->isDir) {
        if (_cb.onPlayFile) _cb.onPlayFile(node->path);
    } else if (cmd == CTX_OPENROOT && node->isDir) {
        openDirectory(node->path);
    } else if (cmd == CTX_NEW_FOLDER && node->isDir) {
        createNewFolder(node->path);
    } else if (cmd == CTX_REVEAL) {
        std::wstring arg = L"/select,\"" + node->path + L"\"";
        ShellExecuteW(_hwnd, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
    } else if (cmd == CTX_RENAME && !node->isDir) {
        renameNode(node);
    } else if (cmd == CTX_MOVE_CHOOSE && !node->isDir) {
        std::wstring initDir = fs::path(node->path).parent_path().wstring();
        if (initDir.empty()) initDir = _currentDir;
        if (auto folder = Dialogs::openFolder(_parent ? _parent : _hwnd, initDir, L"Move video to folder")) {
            moveNodeToDirectory(node, *folder);
        }
    } else if (cmd >= CTX_MOVE_RECENT_BASE && cmd < CTX_MOVE_RECENT_BASE + _recentMoveDirs.size() && !node->isDir) {
        std::wstring dest = _recentMoveDirs[cmd - CTX_MOVE_RECENT_BASE];
        moveNodeToDirectory(node, dest);
    } else if (cmd == CTX_DELETE && !node->isDir) {
        deleteNode(node);
    }
}

void FileBrowserPanel::computeHeaderLayout(float innerW) {
    _headerBtns.clear();
    const float btnSz = 22.0f;
    const float y = (kHeaderH - btnSz) * 0.5f;
    float rx = innerW - 6.0f;
    auto push = [&](int id, const wchar_t* glyph, const wchar_t* tip) {
        rx -= btnSz;
        _headerBtns.push_back({ D2D1::RectF(rx, y, rx + btnSz, y + btnSz), id, glyph, tip });
        rx -= 1.5f;
    };
    push(BTN_CLOSE,      L"\uE711", L"Close");
    if (_showDualPaneBtn) push(BTN_DUAL, L"", L"Toggle Second Pane");
    push(BTN_NEW_FOLDER, L"\uE8F4", L"New Folder");
    push(BTN_REFRESH,    L"\uE72C", L"Refresh");
    push(BTN_SORT,       L"\uE8CB", L"Sort");
    push(BTN_SEARCH,     L"\uE721", L"Filter (Ctrl+F)");
    push(BTN_BROWSE,     L"\uE8B7", L"Open Folder");
    push(BTN_UP,         L"\uE74A", L"Up");
}

void FileBrowserPanel::hideTooltip() {
    if (_tipHwnd && IsWindowVisible(_tipHwnd)) ShowWindow(_tipHwnd, SW_HIDE);
    _lastTipText.clear();
}

void FileBrowserPanel::showTooltip(int screenX, int screenY, const std::wstring& text) {
    if (!_tipHwnd || !_ctx.d2d || text.empty()) { hideTooltip(); return; }
    float scale = panelDpiScale(_hwnd);
    float dw = std::clamp(static_cast<float>(text.size()) * 6.5f + 18.0f, 48.0f, 300.0f);
    float dh = 24.0f;
    int pw = std::max(1, static_cast<int>(std::lround(dw * scale)));
    int ph = std::max(1, static_cast<int>(std::lround(dh * scale)));

    int px = screenX - pw / 2;
    int py = screenY;
    HMONITOR mon = MonitorFromWindow(_hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (GetMonitorInfoW(mon, &mi)) {
        px = std::clamp<int>(px, mi.rcWork.left + 4, mi.rcWork.right - pw - 4);
        py = std::clamp<int>(py, mi.rcWork.top + 4, mi.rcWork.bottom - ph - 4);
    }

    if (text == _lastTipText && IsWindowVisible(_tipHwnd)) {
        SetWindowPos(_tipHwnd, HWND_TOPMOST, px, py, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        return;
    }
    _lastTipText = text;

    HDC screenDc = GetDC(nullptr);
    HDC memDc = CreateCompatibleDC(screenDc);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = pw;
    bi.bmiHeader.biHeight = -ph;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screenDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ oldBmp = SelectObject(memDc, bmp);

    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ID2D1DCRenderTarget* rt = nullptr;
    if (SUCCEEDED(_ctx.d2d->CreateDCRenderTarget(&props, &rt)) && rt) {
        RECT sub = { 0, 0, pw, ph };
        rt->BindDC(memDc, &sub);
        rt->SetDpi(scale * 96.0f, scale * 96.0f);
        rt->BeginDraw();
        rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        ID2D1SolidColorBrush* br = nullptr;
        if (SUCCEEDED(rt->CreateSolidColorBrush(rgba(0x14141C, 0.96f), &br)) && br) {
            D2D1_RECT_F card = D2D1::RectF(0.5f, 0.5f, dw - 0.5f, dh - 0.5f);
            rt->FillRoundedRectangle(D2D1::RoundedRect(card, 5.0f, 5.0f), br);
            br->SetColor(rgba(0xFFFFFF, 0.18f));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(card, 5.0f, 5.0f), br, 1.0f);
            br->SetColor(rgba(0xF4F4F6));
            _ctx.fontSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            rt->DrawText(text.c_str(), static_cast<UINT32>(text.size()), _ctx.fontSmall,
                         D2D1::RectF(4.0f, 2.0f, dw - 4.0f, dh - 2.0f), br);
            _ctx.fontSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            br->Release();
        }
        rt->EndDraw();
        rt->Release();
    }

    POINT ptDst = { px, py };
    SIZE szWnd = { pw, ph };
    POINT ptSrc = { 0, 0 };
    BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    ShowWindow(_tipHwnd, SW_SHOWNOACTIVATE);
    UpdateLayeredWindow(_tipHwnd, screenDc, &ptDst, &szWnd, memDc, &ptSrc, 0, &bf, ULW_ALPHA);

    SelectObject(memDc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
}

void FileBrowserPanel::updateTooltip() {
    if (!_hwnd || !IsWindowVisible(_hwnd) || !_mouseInside) { hideTooltip(); return; }
    float scale = panelDpiScale(_hwnd);
    if (_hoverHeaderBtn >= 0 && _hoverHeaderBtn < static_cast<int>(_headerBtns.size())) {
        const auto& b = _headerBtns[_hoverHeaderBtn];
        POINT pt = { static_cast<LONG>(std::lround((b.rc.left + b.rc.right) * 0.5f * scale)),
                     static_cast<LONG>(std::lround((b.rc.bottom + 5.0f) * scale)) };
        ClientToScreen(_hwnd, &pt);
        showTooltip(pt.x, pt.y, b.tip);
        return;
    }
    if (_hoverMoveArrow && _hoverRow >= 0 && _hoverRow < static_cast<int>(_rows.size())) {
        const Node* n = _rows[_hoverRow].node;
        std::wstring dest;
        std::wstring tip;
        if (canQuickMoveNode(n, &dest)) {
            std::wstring folder = fs::path(dest).filename().wstring();
            if (folder.empty()) folder = dest;
            tip = L"Move to " + folder;
        } else {
            std::wstring raw = _getDualPaneTargetDir ? normalizeDirPath(_getDualPaneTargetDir()) : L"";
            tip = raw.empty() ? L"Open a folder in the other pane first" : L"Already in this folder";
        }
        D2D1_RECT_F rc = moveArrowRectForRow(_rows[_hoverRow], _lastInnerW);
        POINT pt = { static_cast<LONG>(std::lround((rc.left + rc.right) * 0.5f * scale)),
                     static_cast<LONG>(std::lround((rc.top - 28.0f) * scale)) };
        ClientToScreen(_hwnd, &pt);
        showTooltip(pt.x, pt.y, tip);
        return;
    }
    hideTooltip();
}

int FileBrowserPanel::hitTestRow(float y) const {
    float lt = listTop();
    if (y < lt) return -1;
    float cy = (y - lt) + _scrollY;
    for (int i = 0; i < static_cast<int>(_rows.size()); ++i) {
        if (cy >= _rows[i].y && cy < _rows[i].y + _rows[i].height) return i;
    }
    return -1;
}

D2D1_RECT_F FileBrowserPanel::moveArrowRectForRow(const FlatRow& row, float innerW) const {
    float top = listTop() + row.y - _scrollY;
    float cy = top + row.height * 0.5f;
    return D2D1::RectF(innerW - 32.0f, cy - 11.0f, innerW - 10.0f, cy + 11.0f);
}

D2D1_RECT_F FileBrowserPanel::deleteBtnRectForRow(const FlatRow& row, float innerW) const {
    float top = listTop() + row.y - _scrollY;
    float cy = top + row.height * 0.5f;
    float rx = (_dualArrow != DualPaneArrow::None) ? (innerW - 34.0f) : (innerW - 10.0f);
    return D2D1::RectF(rx - 22.0f, cy - 11.0f, rx, cy + 11.0f);
}

void FileBrowserPanel::drawChevron(ID2D1SolidColorBrush* br, float cx, float cy, float angleDeg, float alpha) {
    D2D1_MATRIX_3X2_F oldTf;
    _rt->GetTransform(&oldTf);
    _rt->SetTransform(D2D1::Matrix3x2F::Rotation(angleDeg, D2D1::Point2F(cx, cy)) * oldTf);
    br->SetColor(_dark ? rgba(0xA1A1AA, alpha) : rgba(0x52525B, alpha));
    _rt->DrawLine(D2D1::Point2F(cx - 2.0f, cy - 3.5f), D2D1::Point2F(cx + 2.0f, cy), br, 1.5f);
    _rt->DrawLine(D2D1::Point2F(cx + 2.0f, cy), D2D1::Point2F(cx - 2.0f, cy + 3.5f), br, 1.5f);
    _rt->SetTransform(oldTf);
}

void FileBrowserPanel::drawFolderIcon(ID2D1SolidColorBrush* br, float x, float y, bool expanded, bool isDrive, float alpha) {
    if (isDrive) {
        // Sleek drive badge
        br->SetColor(rgba(0x38BDF8, 0.90f * alpha));
        _rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y + 2.0f, x + 16.0f, y + 13.0f), 2.5f, 2.5f), br);
        br->SetColor(rgba(0x0F172A, 0.85f * alpha));
        _rt->FillRectangle(D2D1::RectF(x + 2.5f, y + 8.5f, x + 13.5f, y + 10.5f), br);
        br->SetColor(rgba(0x14B8A6, alpha));
        _rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 12.0f, y + 5.5f), 1.3f, 1.3f), br);
        return;
    }
    // Warm golden-amber rounded folder vector icon
    br->SetColor(rgba(expanded ? 0xFBBF24 : 0xF59E0B, 0.92f * alpha));
    _rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y + 1.0f, x + 7.5f, y + 5.0f), 1.5f, 1.5f), br);
    _rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y + 3.0f, x + 16.0f, y + 13.5f), 2.2f, 2.2f), br);
    if (expanded) {
        // Subtle open-flap highlight
        br->SetColor(rgba(0xFDE68A, 0.55f * alpha));
        _rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x + 1.2f, y + 5.5f, x + 14.8f, y + 12.5f), 1.5f, 1.5f), br);
    }
}

void FileBrowserPanel::drawVideoIcon(ID2D1SolidColorBrush* br, float x, float y, bool active, float alpha) {
    // Modern rounded teal/slate video frame badge with crisp play glyph
    br->SetColor(active ? rgba(0x14B8A6, alpha) : rgba(0x14B8A6, 0.22f * alpha));
    _rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y + 1.0f, x + 16.0f, y + 13.5f), 3.0f, 3.0f), br);
    br->SetColor(active ? rgba(0x2DD4BF, alpha) : rgba(0x14B8A6, 0.72f * alpha));
    _rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x + 0.5f, y + 1.5f, x + 15.5f, y + 13.0f), 2.8f, 2.8f), br, 1.0f);

    // Mini play triangle inside the video badge
    br->SetColor(active ? rgba(0x0B0E11, alpha) : rgba(0x2DD4BF, alpha));
    float cx = x + 6.5f, cy = y + 7.25f;
    _rt->DrawLine(D2D1::Point2F(cx, cy - 3.0f), D2D1::Point2F(cx, cy + 3.0f), br, 1.5f);
    _rt->DrawLine(D2D1::Point2F(cx, cy - 3.0f), D2D1::Point2F(cx + 4.5f, cy), br, 1.4f);
    _rt->DrawLine(D2D1::Point2F(cx, cy + 3.0f), D2D1::Point2F(cx + 4.5f, cy), br, 1.4f);
}

void FileBrowserPanel::paint() {
    ensureTarget();
    if (!_rt || !_brush) return;

    float dpi = panelDpiScale(_hwnd) * 96.0f;
    _rt->SetDpi(dpi, dpi);
    D2D1_SIZE_F sz = _rt->GetSize();
    float w = sz.width;
    float h = sz.height;
    if (w < 20.0f || h < 20.0f) return;

    float innerW = std::max(20.0f, w - static_cast<float>(SplitterDip));
    float lt = listTop();
    _lastInnerW = innerW;
    _lastViewH = std::max(1.0f, h - lt);
    if (_pendingScrollNode) {
        Node* target = _pendingScrollNode;
        _pendingScrollNode = nullptr;
        scrollToNode(target, 2.0f);
    }
    clampScroll();
    computeHeaderLayout(innerW);
    if (_filterVisible) layoutFilterEdit();

    _rt->BeginDraw();

    const D2D1_COLOR_F bgCol     = _dark ? rgba(0x131319) : rgba(0xF6F7F9);
    const D2D1_COLOR_F hdrCol    = _dark ? rgba(0x181820) : rgba(0xECEEF2);
    const D2D1_COLOR_F fgCol     = _dark ? rgba(0xF4F4F6) : rgba(0x18181B);
    const D2D1_COLOR_F mutedCol  = _dark ? rgba(0x8E8E9A) : rgba(0x64646E);
    const D2D1_COLOR_F hairline  = _dark ? rgba(0xFFFFFF, 0.08f) : rgba(0x000000, 0.10f);
    const D2D1_COLOR_F teal      = rgba(0x14B8A6);
    const D2D1_COLOR_F tealBright= rgba(0x2DD4BF);

    _rt->Clear(bgCol);
    ID2D1SolidColorBrush* br = _brush;

    // 1. Header surface
    br->SetColor(hdrCol);
    _rt->FillRectangle(D2D1::RectF(0, 0, innerW, kHeaderH), br);
    br->SetColor(hairline);
    _rt->DrawLine(D2D1::Point2F(0, kHeaderH - 0.5f), D2D1::Point2F(innerW, kHeaderH - 0.5f), br, 1.0f);

    // Header title + subtle video/folder subtitle
    std::wstring title = L"This PC";
    if (!_currentDir.empty()) {
        fs::path p(_currentDir);
        title = p.filename().wstring();
        if (title.empty()) title = _currentDir;
    }
    int vidCount = 0, dirCount = 0;
    Node* statsNode = _currentDirNode ? _currentDirNode : _root.get();
    if (statsNode) {
        for (const auto& ch : statsNode->children) {
            if (ch->isDir) ++dirCount;
            else ++vidCount;
        }
    }
    std::wstring sub;
    if (!_filterLower.empty()) {
        sub = std::to_wstring(_filterMatchCount) + (_filterMatchCount == 1 ? L" matching video" : L" matching videos");
    } else if (_currentDir.empty()) {
        sub = _isTargetPane ? L"Choose destination folder" : L"Select a drive or folder";
    } else {
        if (_isTargetPane) sub = L"\u2192 Target  \u00B7  ";
        sub += std::to_wstring(vidCount) + (vidCount == 1 ? L" video" : L" videos");
        if (dirCount > 0) sub += L"  \u00B7  " + std::to_wstring(dirCount) + (dirCount == 1 ? L" folder" : L" folders");
        if (_sortMode == FileSortMode::Size) sub += _sortAsc ? L"  \u00B7  Size \u2191" : L"  \u00B7  Size \u2193";
        else if (_sortMode == FileSortMode::DateCreated) sub += _sortAsc ? L"  \u00B7  Date \u2191" : L"  \u00B7  Date \u2193";
    }

    float titleRight = _headerBtns.empty() ? (innerW - 10.0f) : (_headerBtns.back().rc.left - 6.0f);
    _rt->PushAxisAlignedClip(D2D1::RectF(10.0f, 4.0f, std::max(12.0f, titleRight), kHeaderH - 4.0f), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    br->SetColor(fgCol);
    _ctx.fontUiBold->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    _rt->DrawText(title.c_str(), static_cast<UINT32>(title.size()), _ctx.fontUiBold,
                  D2D1::RectF(12.0f, 6.0f, std::max(14.0f, titleRight), 25.0f), br);
    br->SetColor(mutedCol);
    _ctx.fontSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    _rt->DrawText(sub.c_str(), static_cast<UINT32>(sub.size()), _ctx.fontSmall,
                  D2D1::RectF(12.0f, 25.0f, std::max(14.0f, titleRight), 42.0f), br);
    _rt->PopAxisAlignedClip();

    // Header icon buttons
    for (int i = 0; i < static_cast<int>(_headerBtns.size()); ++i) {
        const auto& b = _headerBtns[i];
        bool hov = (i == _hoverHeaderBtn);
        bool activeBtn = (b.id == BTN_SEARCH && _filterVisible) || (b.id == BTN_DUAL && _dualArrow != DualPaneArrow::None);
        if (hov || activeBtn) {
            br->SetColor(activeBtn ? rgba(0x14B8A6, hov ? 0.24f : 0.14f)
                                   : (_dark ? rgba(0xFFFFFF, 0.12f) : rgba(0x000000, 0.08f)));
            _rt->FillRoundedRectangle(D2D1::RoundedRect(b.rc, 5.0f, 5.0f), br);
        }
        br->SetColor(activeBtn ? tealBright : (hov ? fgCol : mutedCol));
        if (b.id == BTN_DUAL) {
            // Crisp vector dual-pane icon (two side-by-side panes; right pane fills when active)
            float cx = (b.rc.left + b.rc.right) * 0.5f;
            float cy = (b.rc.top + b.rc.bottom) * 0.5f;
            D2D1_RECT_F frame = D2D1::RectF(cx - 6.0f, cy - 4.5f, cx + 6.0f, cy + 4.5f);
            if (_dualArrow != DualPaneArrow::None) {
                _rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + 0.5f, frame.top + 0.5f, frame.right - 0.5f, frame.bottom - 0.5f), 1.3f, 1.3f), br);
                _rt->FillRectangle(D2D1::RectF(cx + 0.5f, frame.top + 0.5f, cx + 2.2f, frame.bottom - 0.5f), br);
            }
            _rt->DrawRoundedRectangle(D2D1::RoundedRect(frame, 1.6f, 1.6f), br, 1.2f);
            _rt->DrawLine(D2D1::Point2F(cx + 0.2f, frame.top + 0.4f), D2D1::Point2F(cx + 0.2f, frame.bottom - 0.4f), br, 1.15f);
        } else {
            _rt->DrawText(b.glyph, 1, _ctx.fontIconSmall, b.rc, br);
        }
    }

    // 1b. Inline Filter / Search Bar (when visible)
    if (_filterVisible) {
        br->SetColor(hdrCol);
        _rt->FillRectangle(D2D1::RectF(0, kHeaderH, innerW, lt), br);
        br->SetColor(hairline);
        _rt->DrawLine(D2D1::Point2F(0, lt - 0.5f), D2D1::Point2F(innerW, lt - 0.5f), br, 1.0f);

        D2D1_RECT_F box = D2D1::RectF(8.0f, kHeaderH + 4.0f, innerW - 8.0f, lt - 4.0f);
        br->SetColor(_dark ? rgba(0x1E1E28) : rgba(0xFFFFFF));
        _rt->FillRoundedRectangle(D2D1::RoundedRect(box, 6.0f, 6.0f), br);
        br->SetColor(_filterLower.empty() ? hairline : rgba(0x14B8A6, 0.55f));
        _rt->DrawRoundedRectangle(D2D1::RoundedRect(box, 6.0f, 6.0f), br, 1.0f);

        // Search icon inside pill
        br->SetColor(_filterLower.empty() ? mutedCol : tealBright);
        _rt->DrawText(L"\uE721", 1, _ctx.fontIconSmall,
                      D2D1::RectF(10.0f, kHeaderH + 4.0f, 28.0f, lt - 4.0f), br);

        // Clear button when filter has text
        if (!_filterText.empty()) {
            if (_hoverFilterClear) {
                br->SetColor(_dark ? rgba(0xFFFFFF, 0.12f) : rgba(0x000000, 0.08f));
                _rt->FillRoundedRectangle(D2D1::RoundedRect(_filterClearRc, 4.0f, 4.0f), br);
            }
            br->SetColor(_hoverFilterClear ? fgCol : mutedCol);
            _rt->DrawText(L"\uE711", 1, _ctx.fontIconSmall, _filterClearRc, br);
        }
    }

    // 2. Scrollable Tree Viewport
    _rt->PushAxisAlignedClip(D2D1::RectF(0, lt, innerW, h), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (_rows.empty()) {
        br->SetColor(mutedCol);
        _ctx.fontUi->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        const wchar_t* emptyMsg = !_filterLower.empty() ? L"No matching videos" : L"No video files in this folder";
        _rt->DrawText(emptyMsg, static_cast<UINT32>(wcslen(emptyMsg)), _ctx.fontUi,
                      D2D1::RectF(16.0f, lt + 40.0f, innerW - 16.0f, lt + 72.0f), br);
        _ctx.fontUi->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    for (int i = 0; i < static_cast<int>(_rows.size()); ++i) {
        const auto& row = _rows[i];
        float top = lt + row.y - _scrollY;
        float bot = top + row.height;
        if (bot < lt || top > h) continue;

        Node* n = row.node;
        float a = row.alpha;
        bool isPlaying = (!n->isDir && !_activeFile.empty() && _wcsicmp(n->path.c_str(), _activeFile.c_str()) == 0);
        bool isTargetDirRow = (_isTargetPane && n->isDir && n == _currentDirNode);
        bool isHighlighted = (!n->isDir && _highlightAlpha > 0.005f && !_highlightPath.empty() &&
                              _wcsicmp(n->path.c_str(), _highlightPath.c_str()) == 0);
        bool isSelected = (n == _selectedNode);
        bool isHovered = (i == _hoverRow);

        // Row background pill
        D2D1_RECT_F pill = D2D1::RectF(6.0f, top + 1.5f, innerW - 8.0f, bot - 1.5f);
        if (isHighlighted) {
            br->SetColor(rgba(0x14B8A6, 0.34f * _highlightAlpha * a));
            _rt->FillRoundedRectangle(D2D1::RoundedRect(pill, 6.0f, 6.0f), br);
        } else if (isPlaying) {
            br->SetColor(rgba(0x14B8A6, (isHovered ? 0.22f : 0.15f) * a));
            _rt->FillRoundedRectangle(D2D1::RoundedRect(pill, 6.0f, 6.0f), br);
            // Left teal active indicator bar
            br->SetColor(rgba(0x14B8A6, a));
            _rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(6.0f, top + 6.0f, 9.0f, bot - 6.0f), 1.5f, 1.5f), br);
        } else if (isTargetDirRow) {
            br->SetColor(rgba(0x14B8A6, (isHovered ? 0.18f : 0.11f) * a));
            _rt->FillRoundedRectangle(D2D1::RoundedRect(pill, 6.0f, 6.0f), br);
            br->SetColor(rgba(0x2DD4BF, 0.85f * a));
            _rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(6.0f, top + 6.0f, 8.5f, bot - 6.0f), 1.2f, 1.2f), br);
        } else if (isHovered) {
            br->SetColor(_dark ? rgba(0xFFFFFF, 0.08f * a) : rgba(0x000000, 0.06f * a));
            _rt->FillRoundedRectangle(D2D1::RoundedRect(pill, 6.0f, 6.0f), br);
        } else if (isSelected) {
            br->SetColor(rgba(0x14B8A6, 0.10f * a));
            _rt->FillRoundedRectangle(D2D1::RoundedRect(pill, 6.0f, 6.0f), br);
        }

        // Subtle vertical tree indent guide lines
        if (row.depth > 0) {
            br->SetColor(_dark ? rgba(0xFFFFFF, 0.06f * a) : rgba(0x000000, 0.08f * a));
            for (int d = 0; d < row.depth; ++d) {
                float gx = 17.0f + d * kIndent;
                _rt->DrawLine(D2D1::Point2F(gx, top), D2D1::Point2F(gx, bot), br, 1.0f);
            }
        }

        float x = 12.0f + row.depth * kIndent;
        float cy = (top + bot) * 0.5f;

        if (n->isDir) {
            drawChevron(br, x + 5.0f, cy, 90.0f * n->expandAnim, a);
            drawFolderIcon(br, x + 14.0f, cy - 7.2f, n->expanded, n->isDrive, a);
            float textX = x + 36.0f;
            float textR = innerW - 14.0f;
            br->SetColor(_dark ? rgba(0xEAEAF0, a) : rgba(0x18181B, a));
            _rt->PushAxisAlignedClip(D2D1::RectF(textX, top, std::max(textX + 2.0f, textR), bot), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            _rt->DrawText(n->name.c_str(), static_cast<UINT32>(n->name.size()), _ctx.fontUi,
                          D2D1::RectF(textX, top, std::max(textX + 4.0f, textR), bot), br);
            _rt->PopAxisAlignedClip();
        } else {
            drawVideoIcon(br, x + 12.0f, cy - 7.2f, isPlaying, a);
            // Subtle watched checkmark or in-progress bar from ResumeStore
            if (_cb.onQueryProgress) {
                if (auto prog = _cb.onQueryProgress(n->path)) {
                    if (*prog >= 0.999f) {
                        // Crisp teal watched badge on bottom-right of video icon
                        float bx = x + 26.5f, by = cy + 4.5f;
                        br->SetColor(bgCol);
                        _rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), 4.2f, 4.2f), br);
                        br->SetColor(rgba(0x14B8A6, a));
                        _rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), 3.3f, 3.3f), br);
                        br->SetColor(rgba(0x0B0E11, a));
                        _rt->DrawLine(D2D1::Point2F(bx - 1.6f, by + 0.1f), D2D1::Point2F(bx - 0.3f, by + 1.4f), br, 1.2f);
                        _rt->DrawLine(D2D1::Point2F(bx - 0.3f, by + 1.4f), D2D1::Point2F(bx + 1.8f, by - 1.2f), br, 1.2f);
                    } else if (*prog > 0.005f) {
                        // Discreet 2px teal progress bar directly under the video icon
                        float px0 = x + 12.0f, px1 = x + 28.0f, py0 = bot - 4.0f, py1 = bot - 2.0f;
                        br->SetColor(_dark ? rgba(0xFFFFFF, 0.16f * a) : rgba(0x000000, 0.14f * a));
                        _rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px0, py0, px1, py1), 1.0f, 1.0f), br);
                        float fillW = std::max(2.0f, (px1 - px0) * std::clamp(*prog, 0.0f, 1.0f));
                        br->SetColor(rgba(0x14B8A6, a));
                        _rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px0, py0, px0 + fillW, py1), 1.0f, 1.0f), br);
                    }
                }
            }
            float textX = x + 34.0f;
            float rightPad = innerW - 12.0f;

            // Check if this file is currently being moved in the background
            auto mvIt = _activeMoves.empty() ? _activeMoves.end() : _activeMoves.find(toLower(n->path));
            if (mvIt != _activeMoves.end()) {
                float frac = std::clamp(mvIt->second, 0.0f, 1.0f);
                // Inline teal progress bar along the bottom of the row pill
                float barL = pill.left + 6.0f;
                float barR = pill.right - 6.0f;
                br->SetColor(_dark ? rgba(0xFFFFFF, 0.12f) : rgba(0x000000, 0.10f));
                _rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(barL, bot - 4.0f, barR, bot - 1.5f), 1.2f, 1.2f), br);
                float fillW = std::max(4.0f, (barR - barL) * frac);
                br->SetColor(tealBright);
                _rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(barL, bot - 4.0f, barL + fillW, bot - 1.5f), 1.2f, 1.2f), br);

                std::wstring pct = std::to_wstring(static_cast<int>(std::lround(frac * 100.0f))) + L"%";
                D2D1_RECT_F pctRc = D2D1::RectF(innerW - 50.0f, top, innerW - 12.0f, bot);
                br->SetColor(tealBright);
                _ctx.fontSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                _rt->DrawText(pct.c_str(), static_cast<UINT32>(pct.size()), _ctx.fontSmall, pctRc, br);
                _ctx.fontSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                rightPad = pctRc.left - 6.0f;
            } else {
                // When dual-pane is open, draw a crisp -> (Pane 1) or <- (Pane 2) transfer arrow on every file
                if (_dualArrow != DualPaneArrow::None && row.height >= 20.0f) {
                    bool enabled = canQuickMoveNode(n);
                    D2D1_RECT_F arrRc = moveArrowRectForRow(row, innerW);
                    bool arrHov = enabled && isHovered && _hoverMoveArrow;
                    if (arrHov) {
                        br->SetColor(rgba(0x14B8A6, 0.28f * a));
                        _rt->FillRoundedRectangle(D2D1::RoundedRect(arrRc, 5.0f, 5.0f), br);
                    } else if (enabled) {
                        br->SetColor(_dark ? rgba(0xFFFFFF, 0.06f * a) : rgba(0x000000, 0.06f * a));
                        _rt->FillRoundedRectangle(D2D1::RoundedRect(arrRc, 5.0f, 5.0f), br);
                    }
                    br->SetColor(!enabled ? (_dark ? rgba(0xFFFFFF, 0.22f * a) : rgba(0x000000, 0.22f * a))
                                          : (arrHov ? tealBright : (_dark ? rgba(0x2DD4BF, 0.85f * a) : rgba(0x0D9488, 0.90f * a))));
                    float acx = (arrRc.left + arrRc.right) * 0.5f;
                    float acy = (arrRc.top + arrRc.bottom) * 0.5f;
                    if (_dualArrow == DualPaneArrow::Right) {
                        _rt->DrawLine(D2D1::Point2F(acx - 4.5f, acy), D2D1::Point2F(acx + 4.0f, acy), br, 1.5f);
                        _rt->DrawLine(D2D1::Point2F(acx + 0.8f, acy - 3.3f), D2D1::Point2F(acx + 4.3f, acy), br, 1.5f);
                        _rt->DrawLine(D2D1::Point2F(acx + 0.8f, acy + 3.3f), D2D1::Point2F(acx + 4.3f, acy), br, 1.5f);
                    } else {
                        _rt->DrawLine(D2D1::Point2F(acx + 4.5f, acy), D2D1::Point2F(acx - 4.0f, acy), br, 1.5f);
                        _rt->DrawLine(D2D1::Point2F(acx - 0.8f, acy - 3.3f), D2D1::Point2F(acx - 4.3f, acy), br, 1.5f);
                        _rt->DrawLine(D2D1::Point2F(acx - 0.8f, acy + 3.3f), D2D1::Point2F(acx - 4.3f, acy), br, 1.5f);
                    }
                    rightPad = arrRc.left - 4.0f;
                }

                // Show inline Delete icon button on hover, otherwise show crisp format badge (MP4 / MKV)
                if (isHovered && row.height >= 24.0f) {
                    D2D1_RECT_F delRc = deleteBtnRectForRow(row, innerW);
                    if (_hoverDeleteBtn) {
                        br->SetColor(rgba(0xEF4444, 0.25f * a));
                        _rt->FillRoundedRectangle(D2D1::RoundedRect(delRc, 5.0f, 5.0f), br);
                    }
                    br->SetColor(_hoverDeleteBtn ? rgba(0xF87171, a) : rgba(0xA1A1AA, a));
                    _rt->DrawText(L"\uE74D", 1, _ctx.fontIconSmall, delRc, br);
                    rightPad = delRc.left - 4.0f;
                } else if (!n->extBadge.empty() && rightPad - textX > 110.0f) {
                    float badgeW = 34.0f;
                    D2D1_RECT_F brc = D2D1::RectF(rightPad - badgeW, cy - 8.5f, rightPad, cy + 8.5f);
                    br->SetColor(isPlaying ? rgba(0x14B8A6, 0.28f * a) : (_dark ? rgba(0xFFFFFF, 0.06f * a) : rgba(0x000000, 0.06f * a)));
                    _rt->FillRoundedRectangle(D2D1::RoundedRect(brc, 4.0f, 4.0f), br);
                    br->SetColor(isPlaying ? tealBright : mutedCol);
                    _ctx.fontSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    _rt->DrawText(n->extBadge.c_str(), static_cast<UINT32>(n->extBadge.size()), _ctx.fontSmall, brc, br);
                    _ctx.fontSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                    rightPad = brc.left - 6.0f;
                }
            }

            // Discreet right-aligned file size next to the filename (e.g. "1.4 GB", "428 MB")
            if (!n->sizeText.empty() && rightPad - textX > 100.0f) {
                float sizeW = 50.0f;
                D2D1_RECT_F szRc = D2D1::RectF(rightPad - sizeW, top, rightPad, bot);
                br->SetColor(isPlaying ? rgba(0x99F6E4, 0.80f * a) : (_dark ? rgba(0x8E8E9A, 0.78f * a) : rgba(0x64646E, 0.80f * a)));
                _ctx.fontSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                _rt->DrawText(n->sizeText.c_str(), static_cast<UINT32>(n->sizeText.size()), _ctx.fontSmall, szRc, br);
                _ctx.fontSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                rightPad = szRc.left - 8.0f;
            }

            br->SetColor(isPlaying ? rgba(0xFFFFFF, a) : (_dark ? rgba(0xD4D4DC, a) : rgba(0x27272A, a)));
            IDWriteTextFormat* fmt = isPlaying ? _ctx.fontUiBold : _ctx.fontUi;
            _rt->PushAxisAlignedClip(D2D1::RectF(textX, top, std::max(textX + 2.0f, rightPad), bot), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            _rt->DrawText(n->name.c_str(), static_cast<UINT32>(n->name.size()), fmt,
                          D2D1::RectF(textX, top, std::max(textX + 4.0f, rightPad), bot), br);
            _rt->PopAxisAlignedClip();
        }
    }

    // 3. Sleek Overlay Scrollbar
    if (_totalContentH > _lastViewH + 1.0f) {
        float thumbH = std::max(28.0f, (_lastViewH / _totalContentH) * _lastViewH);
        float maxScroll = _totalContentH - _lastViewH;
        float thumbY = lt + (_scrollY / maxScroll) * (_lastViewH - thumbH);
        float sbW = (_draggingScroll || (_mouseInside && _mouseX >= innerW - 10.0f && _mouseX < innerW)) ? 6.0f : 3.5f;
        br->SetColor(_dark ? rgba(0xFFFFFF, _draggingScroll ? 0.40f : 0.22f) : rgba(0x000000, 0.25f));
        _rt->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(innerW - sbW - 2.0f, thumbY + 2.0f, innerW - 2.0f, thumbY + thumbH - 2.0f),
            sbW * 0.5f, sbW * 0.5f), br);
    }

    _rt->PopAxisAlignedClip();

    // 4. Right-edge Resizable Splitter
    br->SetColor((_splitterHover || _draggingSplitter) ? rgba(0x14B8A6, 0.55f) : (_dark ? rgba(0x1C1C24) : rgba(0xE2E4EA)));
    _rt->FillRectangle(D2D1::RectF(innerW, 0, w, h), br);
    br->SetColor((_splitterHover || _draggingSplitter) ? teal : hairline);
    _rt->DrawLine(D2D1::Point2F(innerW + 0.5f, 0), D2D1::Point2F(innerW + 0.5f, h), br, 1.0f);

    if (_rt->EndDraw() == D2DERR_RECREATE_TARGET) releaseTarget();
}

LRESULT CALLBACK FileBrowserPanel::wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    FileBrowserPanel* self = nullptr;
    if (msg == WM_NCCREATE) {
        self = static_cast<FileBrowserPanel*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->_hwnd = hwnd;
    } else {
        self = reinterpret_cast<FileBrowserPanel*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->handleMsg(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT FileBrowserPanel::handleMsg(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_SHOWWINDOW:
            if (!wp) { hideTooltip(); releaseTarget(); }
            return 0;
        case WM_APP_MOVE_PROGRESS: {
            auto* p = reinterpret_cast<MoveProgressMsg*>(lp);
            if (p) {
                auto it = _activeMoves.find(toLower(p->srcPath));
                if (it != _activeMoves.end()) {
                    it->second = p->fraction;
                    redraw();
                }
                delete p;
            }
            return 0;
        }
        case WM_APP_MOVE_DONE: {
            auto* d = reinterpret_cast<MoveDoneMsg*>(lp);
            if (d) {
                _activeMoves.erase(toLower(d->srcPath));
                if (d->ok) {
                    rememberMoveDirectory(d->destDir);
                    removeFileNodeByPath(d->srcPath);
                    if (Node* destNode = findDirNode(_root.get(), d->destDir); destNode && destNode->loaded) {
                        destNode->loaded = false;
                        loadChildren(destNode);
                        rebuildFlatRows();
                        clampScroll();
                    }
                    redraw();
                    if (_cb.onFileMoved) _cb.onFileMoved(d->srcPath, d->dstPath);
                } else {
                    redraw();
                    HWND owner = _parent ? _parent : _hwnd;
                    MessageBoxW(owner,
                                d->errMsg.empty() ? L"Could not move the file." : d->errMsg.c_str(),
                                L"Move Video File", MB_OK | MB_ICONERROR);
                }
                delete d;
            }
            return 0;
        }
        case WM_APP_DRIVE_LABELS: {
            auto* res = reinterpret_cast<DriveLabelsMsg*>(lp);
            if (res) {
                if (res->gen == _driveLabelGen && _root) {
                    bool changed = false;
                    for (const auto& [path, label] : res->labels) {
                        for (auto& ch : _root->children) {
                            if (ch->isDrive && _wcsicmp(ch->path.c_str(), path.c_str()) == 0) {
                                if (ch->name != label) { ch->name = label; changed = true; }
                                break;
                            }
                        }
                    }
                    if (changed) redraw();
                }
                delete res;
            }
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(_hwnd, &ps);
            paint();
            EndPaint(_hwnd, &ps);
            return 0;
        }
        case WM_SIZE:
            if (_rt) {
                _rt->Resize(D2D1::SizeU(std::max<UINT>(1, LOWORD(lp)), std::max<UINT>(1, HIWORD(lp))));
            }
            if (_filterVisible) layoutFilterEdit();
            redraw();
            return 0;
        case WM_CTLCOLOREDIT:
            if (reinterpret_cast<HWND>(lp) == _filterEdit) {
                HDC hdc = reinterpret_cast<HDC>(wp);
                SetTextColor(hdc, _dark ? RGB(0xF4, 0xF4, 0xF6) : RGB(0x18, 0x18, 0x1B));
                SetBkColor(hdc, _dark ? RGB(0x1E, 0x1E, 0x28) : RGB(0xFF, 0xFF, 0xFF));
                return reinterpret_cast<LRESULT>(_filterBgBrush);
            }
            break;
        case WM_COMMAND:
            if (LOWORD(wp) == IDC_FILTER_EDIT) {
                if (HIWORD(wp) == 0x7FFF) { // Escape pressed in filter edit
                    setFilterVisible(false);
                    if (_parent) SetFocus(_parent);
                    return 0;
                }
                if (HIWORD(wp) == EN_CHANGE && _filterEdit) {
                    wchar_t buf[256] = {};
                    GetWindowTextW(_filterEdit, buf, 256);
                    std::wstring next(buf);
                    if (next != _filterText) {
                        bool hadText = !_filterText.empty();
                        _filterText = std::move(next);
                        _filterLower = toLower(_filterText);
                        if (hadText != !_filterText.empty()) layoutFilterEdit();
                        _scrollY = _targetScrollY = 0.0f;
                        rebuildFlatRows();
                        clampScroll();
                        redraw();
                    }
                    return 0;
                }
            }
            break;
        case WM_TIMER:
            if (wp == TimerAnimId) { tickAnimations(); return 0; }
            break;
        case WM_MOUSEMOVE: {
            if (!_mouseInside) {
                _mouseInside = true;
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, _hwnd, 0 };
                TrackMouseEvent(&tme);
            }
            float scale = panelDpiScale(_hwnd);
            _mouseX = static_cast<float>(GET_X_LPARAM(lp)) / scale;
            _mouseY = static_cast<float>(GET_Y_LPARAM(lp)) / scale;

            if (_draggingSplitter) {
                POINT pt{};
                GetCursorPos(&pt);
                int newPx = _dragStartWidthPx + (pt.x - _dragStartScreenX);
                int newDip = std::clamp(static_cast<int>(std::lround(newPx / scale)), MinWidthDip, MaxWidthDip);
                if (_cb.onWidthChanged) _cb.onWidthChanged(newDip);
                return 0;
            }
            if (_draggingScroll && _totalContentH > _lastViewH) {
                float thumbH = std::max(28.0f, (_lastViewH / _totalContentH) * _lastViewH);
                float track = std::max(1.0f, _lastViewH - thumbH);
                float dy = _mouseY - _scrollDragStartY;
                _targetScrollY = _scrollDragStartOffset + (dy / track) * (_totalContentH - _lastViewH);
                _scrollY = _targetScrollY;
                clampScroll();
                redraw();
                return 0;
            }

            bool prevSplit = _splitterHover;
            _splitterHover = (_mouseX >= _lastInnerW - 2.0f);
            _hoverHeaderBtn = -1;
            _hoverRow = -1;
            _hoverDeleteBtn = false;
            _hoverMoveArrow = false;
            _hoverFilterClear = false;

            if (!_splitterHover) {
                if (_mouseY < kHeaderH) {
                    for (int i = 0; i < static_cast<int>(_headerBtns.size()); ++i) {
                        if (ptInRect(_headerBtns[i].rc, _mouseX, _mouseY)) { _hoverHeaderBtn = i; break; }
                    }
                } else if (_filterVisible && _mouseY < listTop()) {
                    _hoverFilterClear = !_filterText.empty() && ptInRect(_filterClearRc, _mouseX, _mouseY);
                } else {
                    _hoverRow = hitTestRow(_mouseY);
                    if (_hoverRow >= 0 && _hoverRow < static_cast<int>(_rows.size()) && !_rows[_hoverRow].node->isDir) {
                        if (_dualArrow != DualPaneArrow::None) {
                            _hoverMoveArrow = ptInRect(moveArrowRectForRow(_rows[_hoverRow], _lastInnerW), _mouseX, _mouseY);
                        }
                        if (!_hoverMoveArrow) {
                            _hoverDeleteBtn = ptInRect(deleteBtnRectForRow(_rows[_hoverRow], _lastInnerW), _mouseX, _mouseY);
                        }
                    }
                }
            }

            if (_splitterHover) SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
            else if (_hoverHeaderBtn >= 0 || _hoverFilterClear || _hoverRow >= 0) SetCursor(LoadCursorW(nullptr, IDC_HAND));
            else SetCursor(LoadCursorW(nullptr, IDC_ARROW));

            updateTooltip();
            if (prevSplit != _splitterHover || _hoverHeaderBtn >= 0 || _hoverFilterClear || _hoverRow >= 0) redraw();
            return 0;
        }
        case WM_MOUSELEAVE:
            hideTooltip();
            _mouseInside = false;
            _splitterHover = false;
            _hoverHeaderBtn = -1;
            _hoverRow = -1;
            _hoverDeleteBtn = false;
            _hoverMoveArrow = false;
            _hoverFilterClear = false;
            redraw();
            return 0;
        case WM_LBUTTONDOWN: {
            SetFocus(_hwnd);
            float scale = panelDpiScale(_hwnd);
            float x = static_cast<float>(GET_X_LPARAM(lp)) / scale;
            float y = static_cast<float>(GET_Y_LPARAM(lp)) / scale;

            if (x >= _lastInnerW - 2.0f) {
                _draggingSplitter = true;
                POINT pt{};
                GetCursorPos(&pt);
                _dragStartScreenX = pt.x;
                RECT rc{};
                GetClientRect(_hwnd, &rc);
                _dragStartWidthPx = rc.right - rc.left;
                SetCapture(_hwnd);
                return 0;
            }
            if (_filterVisible && !_filterText.empty() && ptInRect(_filterClearRc, x, y)) {
                if (_filterEdit) SetWindowTextW(_filterEdit, L"");
                if (_filterEdit) SetFocus(_filterEdit);
                return 0;
            }
            if (y >= listTop() && x >= _lastInnerW - 10.0f && _totalContentH > _lastViewH) {
                _draggingScroll = true;
                _scrollDragStartY = y;
                _scrollDragStartOffset = _scrollY;
                SetCapture(_hwnd);
                return 0;
            }
            if (y < kHeaderH) {
                hideTooltip();
                for (const auto& b : _headerBtns) {
                    if (ptInRect(b.rc, x, y)) {
                        if (b.id == BTN_UP) navigateUp();
                        else if (b.id == BTN_BROWSE) browseForFolder();
                        else if (b.id == BTN_NEW_FOLDER) createNewFolder(_currentDir);
                        else if (b.id == BTN_SEARCH) setFilterVisible(!_filterVisible, true);
                        else if (b.id == BTN_DUAL && _cb.onToggleDualPane) _cb.onToggleDualPane();
                        else if (b.id == BTN_SORT) {
                            POINT pt{ static_cast<LONG>(std::lround(b.rc.left * scale)),
                                      static_cast<LONG>(std::lround(b.rc.bottom * scale)) };
                            ClientToScreen(_hwnd, &pt);
                            showSortMenu(pt.x, pt.y);
                        }
                        else if (b.id == BTN_REFRESH) refresh();
                        else if (b.id == BTN_CLOSE && _cb.onCloseRequested) _cb.onCloseRequested();
                        return 0;
                    }
                }
                return 0;
            }
            int idx = hitTestRow(y);
            if (idx >= 0 && idx < static_cast<int>(_rows.size())) {
                Node* n = _rows[idx].node;
                _selectedNode = n;
                if (n->isDir) {
                    toggleFolder(n);
                } else {
                    if (_dualArrow != DualPaneArrow::None && ptInRect(moveArrowRectForRow(_rows[idx], _lastInnerW), x, y)) {
                        hideTooltip();
                        std::wstring destDir;
                        if (canQuickMoveNode(n, &destDir)) {
                            moveNodeToDirectory(n, destDir);
                        }
                        return 0;
                    }
                    if (ptInRect(deleteBtnRectForRow(_rows[idx], _lastInnerW), x, y)) {
                        deleteNode(n, false);
                        return 0;
                    }
                    fs::path p(n->path);
                    if (_cb.onDirectoryChanged && p.has_parent_path()) _cb.onDirectoryChanged(p.parent_path().wstring());
                    if (_cb.onPlayFile) _cb.onPlayFile(n->path);
                    redraw();
                }
            }
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            float scale = panelDpiScale(_hwnd);
            float y = static_cast<float>(GET_Y_LPARAM(lp)) / scale;
            int idx = hitTestRow(y);
            if (idx >= 0 && idx < static_cast<int>(_rows.size()) && _rows[idx].node->isDir) {
                openDirectory(_rows[idx].node->path);
            }
            return 0;
        }
        case WM_LBUTTONUP:
        case WM_CAPTURECHANGED:
            if (_draggingSplitter || _draggingScroll) {
                _draggingSplitter = false;
                _draggingScroll = false;
                if (msg == WM_LBUTTONUP) ReleaseCapture();
                redraw();
                return 0;
            }
            break;
        case WM_RBUTTONUP: {
            float scale = panelDpiScale(_hwnd);
            float y = static_cast<float>(GET_Y_LPARAM(lp)) / scale;
            int idx = hitTestRow(y);
            if (idx >= 0 && idx < static_cast<int>(_rows.size())) {
                _selectedNode = _rows[idx].node;
                redraw();
                POINT pt{};
                GetCursorPos(&pt);
                showContextMenu(_rows[idx].node, pt.x, pt.y);
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            _targetScrollY -= (static_cast<float>(delta) / 120.0f) * (kRowH * 3.0f);
            clampScroll();
            // Kick off immediate first eased frame so scroll response feels zero-latency
            _scrollY += (_targetScrollY - _scrollY) * 0.18f;
            ensureAnimTimer();
            if (_hwnd && IsWindowVisible(_hwnd)) {
                RedrawWindow(_hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
            }
            return 0;
        }
        case WM_KEYDOWN:
            if (wp == VK_DELETE && _selectedNode && !_selectedNode->isDir) {
                deleteNode(_selectedNode);
                return 0;
            }
            if (wp == VK_F2 && _selectedNode && !_selectedNode->isDir) {
                renameNode(_selectedNode);
                return 0;
            }
            if (wp == 'F' && (GetKeyState(VK_CONTROL) & 0x8000)) {
                focusSearch();
                return 0;
            }
            break;
    }
    return DefWindowProcW(_hwnd, msg, wp, lp);
}

} // namespace reel
