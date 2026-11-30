#include "core/FastCurateSession.h"
#include "core/MediaFiles.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <filesystem>

namespace fs = std::filesystem;

namespace reel {

int FastCurateSession::clampSlotCount(int count) {
    return std::clamp(count, MinSlots, MaxSlots);
}

GridDimensions FastCurateSession::computeGrid(int slotCount) {
    int n = clampSlotCount(slotCount);
    int cols = static_cast<int>(std::ceil(std::sqrt(static_cast<double>(n))));
    int rows = (n + cols - 1) / cols;
    return { cols, rows };
}

std::vector<std::wstring> FastCurateSession::enumerateVideos(const std::wstring& folder) {
    std::vector<std::wstring> files;
    if (folder.empty()) return files;
    std::error_code ec;
    for (auto it = fs::directory_iterator(folder, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        std::wstring p = it->path().wstring();
        DWORD attr = GetFileAttributesW(p.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) continue;
        if (MediaFiles::isVideo(p)) files.push_back(std::move(p));
    }
    std::sort(files.begin(), files.end(), [](const std::wstring& a, const std::wstring& b) {
        std::wstring na = fs::path(a).filename().wstring();
        std::wstring nb = fs::path(b).filename().wstring();
        int c = MediaFiles::naturalCompare(na, nb);
        return c != 0 ? (c < 0) : MediaFiles::naturalLess(a, b);
    });
    return files;
}

void FastCurateSession::load(const std::wstring& folder, std::vector<std::wstring> videos, int slotCount) {
    _folder = folder;
    _slotCount = clampSlotCount(slotCount);
    _deletedCount = 0;
    _keptCount = 0;
    _totalInitial = static_cast<int>(videos.size());
    _slots.assign(_slotCount, L"");
    _slotSeq.assign(_slotCount, 0);
    _nextSeq = 0;
    _queue.clear();

    for (size_t i = 0; i < videos.size(); ++i) {
        if (static_cast<int>(i) < _slotCount) {
            _slots[i] = std::move(videos[i]);
            _slotSeq[i] = ++_nextSeq;
        } else {
            _queue.push_back(std::move(videos[i]));
        }
    }
}

void FastCurateSession::clear() {
    _folder.clear();
    _slots.assign(_slotCount, L"");
    _slotSeq.assign(_slotCount, 0);
    _nextSeq = 0;
    _queue.clear();
    _deletedCount = 0;
    _keptCount = 0;
    _totalInitial = 0;
}

void FastCurateSession::onSlotDeleted(int slotIndex) {
    if (slotIndex < 0 || slotIndex >= static_cast<int>(_slots.size())) return;
    if (_slots[slotIndex].empty()) return;

    ++_deletedCount;
    _slots[slotIndex].clear();
    _slotSeq[slotIndex] = 0;
}

BatchAdvanceResult FastCurateSession::advanceBatch(const std::function<bool(int)>& isSlotBusy) {
    BatchAdvanceResult res;
    for (int i = 0; i < static_cast<int>(_slots.size()); ++i) {
        if (isSlotBusy && isSlotBusy(i)) continue;
        bool hadVideo = !_slots[i].empty();
        if (hadVideo) {
            ++_keptCount;
            ++res.keptCount;
            _slots[i].clear();
            _slotSeq[i] = 0;
        }
        if (!_queue.empty()) {
            _slots[i] = std::move(_queue.front());
            _queue.pop_front();
            _slotSeq[i] = ++_nextSeq;
            res.startSlots.push_back(i);
        } else if (hadVideo) {
            res.stopSlots.push_back(i);
        }
    }
    return res;
}

AdvanceResult FastCurateSession::advanceOldest(const std::function<bool(int)>& isSlotBusy) {
    int oldest = -1;
    uint64_t bestSeq = UINT64_MAX;
    for (int i = 0; i < static_cast<int>(_slots.size()); ++i) {
        if (_slots[i].empty()) continue;
        if (isSlotBusy && isSlotBusy(i)) continue;
        if (_slotSeq[i] > 0 && _slotSeq[i] < bestSeq) {
            bestSeq = _slotSeq[i];
            oldest = i;
        }
    }
    if (oldest < 0) return {};

    AdvanceResult res;
    res.slotIndex = oldest;
    res.removedPath = std::move(_slots[oldest]);
    ++_keptCount;

    if (!_queue.empty()) {
        _slots[oldest] = std::move(_queue.front());
        _queue.pop_front();
        _slotSeq[oldest] = ++_nextSeq;
        res.nextPath = _slots[oldest];
    } else {
        _slots[oldest].clear();
        _slotSeq[oldest] = 0;
    }
    return res;
}

void FastCurateSession::setSlotCount(int newCount, std::vector<int>& outStartSlots, std::vector<int>& outStopSlots) {
    outStartSlots.clear();
    outStopSlots.clear();
    int clamped = clampSlotCount(newCount);
    if (clamped == _slotCount && static_cast<int>(_slots.size()) == clamped) return;

    int oldCount = static_cast<int>(_slots.size());
    if (clamped > oldCount) {
        _slots.resize(clamped);
        _slotSeq.resize(clamped, 0);
        for (int i = oldCount; i < clamped; ++i) {
            if (!_queue.empty()) {
                _slots[i] = std::move(_queue.front());
                _queue.pop_front();
                _slotSeq[i] = ++_nextSeq;
                outStartSlots.push_back(i);
            }
        }
    } else {
        for (int i = oldCount - 1; i >= clamped; --i) {
            if (!_slots[i].empty()) {
                _queue.push_front(std::move(_slots[i]));
                outStopSlots.push_back(i);
            }
        }
        _slots.resize(clamped);
        _slotSeq.resize(clamped);
    }
    _slotCount = clamped;
}

const std::wstring& FastCurateSession::slotPath(int index) const {
    static const std::wstring kEmpty;
    if (index < 0 || index >= static_cast<int>(_slots.size())) return kEmpty;
    return _slots[index];
}

int FastCurateSession::activeCount() const {
    int n = 0;
    for (const auto& s : _slots) {
        if (!s.empty()) ++n;
    }
    return n;
}

} // namespace reel
