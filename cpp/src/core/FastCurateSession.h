#pragma once
#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

namespace reel {

struct GridDimensions {
    int cols = 1;
    int rows = 1;
};

struct AdvanceResult {
    int slotIndex = -1;
    std::wstring removedPath;
    std::wstring nextPath;
};

/// Pure state manager for Fast Curate: alphabetical video queue, visible grid slots,
/// immediate slot replacement on deletion, and dynamic grid-size changes.
class FastCurateSession {
public:
    static constexpr int MinSlots = 1;
    static constexpr int MaxSlots = 16;

    static int clampSlotCount(int count);
    static GridDimensions computeGrid(int slotCount);

    /// Enumerates direct video files in `folder` sorted alphabetically (natural order by filename).
    static std::vector<std::wstring> enumerateVideos(const std::wstring& folder);

    void load(const std::wstring& folder, std::vector<std::wstring> videos, int slotCount);
    void clear();

    /// Marks `slotIndex` as deleted and replaces it with the next video in alphabetical order
    /// (or leaves it blank if the queue is exhausted). Returns the replacement path, or empty.
    std::wstring onSlotDeleted(int slotIndex);

    /// Keeps (removes from grid without deleting) the oldest video currently in the grid
    /// and fills its slot with the next video in alphabetical order (or leaves it blank if exhausted).
    AdvanceResult advanceOldest(const std::function<bool(int)>& isSlotBusy = nullptr);

    /// Dynamically resizes the number of visible grid slots.
    /// Expanding fills new slots from the queue (`outStartSlots`).
    /// Shrinking stops excess slots (`outStopSlots`) and returns their videos to the front of the queue.
    void setSlotCount(int newCount, std::vector<int>& outStartSlots, std::vector<int>& outStopSlots);

    const std::wstring& folder() const { return _folder; }
    bool hasFolder() const { return !_folder.empty(); }
    int slotCount() const { return _slotCount; }
    const std::vector<std::wstring>& slots() const { return _slots; }
    const std::wstring& slotPath(int index) const;
    int activeCount() const;
    int queuedCount() const { return static_cast<int>(_queue.size()); }
    int remainingCount() const { return activeCount() + queuedCount(); }
    int deletedCount() const { return _deletedCount; }
    int keptCount() const { return _keptCount; }
    int totalInitial() const { return _totalInitial; }

private:
    std::wstring _folder;
    int _slotCount = 4;
    std::vector<std::wstring> _slots;
    std::vector<uint64_t> _slotSeq;
    uint64_t _nextSeq = 0;
    std::deque<std::wstring> _queue;
    int _deletedCount = 0;
    int _keptCount = 0;
    int _totalInitial = 0;
};

} // namespace reel
