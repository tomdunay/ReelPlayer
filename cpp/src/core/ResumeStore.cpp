#include "core/ResumeStore.h"
#include "core/Settings.h"
#include "core/StrUtil.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace reel {

static int64_t utcNowSec() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

ResumeStore::ResumeStore(const std::wstring& directory) {
    std::wstring dir = directory.empty() ? SettingsService::appDataDirectory() : directory;
    _filePath = (fs::path(dir) / L"resume.json").wstring();
    std::error_code ec;
    if (!fs::exists(_filePath, ec)) return;
    try {
        std::ifstream in(fs::path(_filePath), std::ios::binary);
        json j = json::parse(in);
        if (!j.is_object()) return;
        for (auto& [k, v] : j.items()) {
            if (!v.is_object()) continue;
            Entry e;
            if (v.contains("PositionMs") && v["PositionMs"].is_number_integer())
                e.positionMs = v["PositionMs"].get<int64_t>();
            if (v.contains("LengthMs") && v["LengthMs"].is_number_integer())
                e.lengthMs = v["LengthMs"].get<int64_t>();
            if (v.contains("Watched") && v["Watched"].is_boolean())
                e.watched = v["Watched"].get<bool>();
            if (v.contains("SavedEpochSec") && v["SavedEpochSec"].is_number_integer())
                e.savedEpochSec = v["SavedEpochSec"].get<int64_t>();
            else
                e.savedEpochSec = utcNowSec();
            std::wstring loc = toWide(k);
            _entries[toLower(loc)] = { loc, e };
        }
    } catch (...) {
        // start empty
    }
}

std::optional<int64_t> ResumeStore::get(const std::wstring& location) const {
    auto it = _entries.find(toLower(location));
    if (it == _entries.end()) return std::nullopt;
    const auto& e = it->second.second;
    if (e.watched || e.positionMs <= 0) return std::nullopt;
    return e.positionMs;
}

std::optional<ResumeStore::WatchProgress> ResumeStore::progressFor(const std::wstring& location) const {
    auto it = _entries.find(toLower(location));
    if (it == _entries.end()) return std::nullopt;
    const auto& e = it->second.second;
    if (e.watched) return WatchProgress{ 1.0f, true };
    if (e.positionMs > 0 && e.lengthMs > 0) {
        float frac = std::clamp(static_cast<float>(e.positionMs) / static_cast<float>(e.lengthMs), 0.01f, 0.99f);
        return WatchProgress{ frac, false };
    }
    if (e.positionMs > 0) {
        // Legacy resume.json entry without LengthMs: indicate started
        return WatchProgress{ 0.35f, false };
    }
    return std::nullopt;
}

void ResumeStore::update(const std::wstring& location, int64_t positionMs, int64_t lengthMs) {
    std::wstring key = toLower(location);
    bool completed = (lengthMs > 0) &&
                     (positionMs >= lengthMs - EndMarginMs ||
                      (lengthMs >= 10000 && positionMs >= (lengthMs * 92) / 100));
    if (isResumable(positionMs, lengthMs)) {
        _entries[key] = { location, Entry{ positionMs, lengthMs, utcNowSec(), false } };
    } else if (completed) {
        _entries[key] = { location, Entry{ 0, lengthMs, utcNowSec(), true } };
    } else {
        _entries.erase(key);
    }

    if (_entries.size() > MaxEntries) {
        std::vector<std::pair<std::wstring, int64_t>> all;
        all.reserve(_entries.size());
        for (const auto& [k, pair] : _entries) all.emplace_back(k, pair.second.savedEpochSec);
        std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
        size_t removeCount = _entries.size() - MaxEntries;
        for (size_t i = 0; i < removeCount; ++i) _entries.erase(all[i].first);
    }
}

void ResumeStore::forget(const std::wstring& location) {
    _entries.erase(toLower(location));
}

bool ResumeStore::save() const {
    try {
        std::error_code ec;
        fs::create_directories(fs::path(_filePath).parent_path(), ec);
        json j = json::object();
        for (const auto& [k, pair] : _entries) {
            j[toUtf8(pair.first)] = {
                { "PositionMs", pair.second.positionMs },
                { "LengthMs", pair.second.lengthMs },
                { "Watched", pair.second.watched },
                { "SavedEpochSec", pair.second.savedEpochSec }
            };
        }
        std::wstring tmp = _filePath + L".tmp";
        {
            std::ofstream out(fs::path(tmp), std::ios::binary | std::ios::trunc);
            if (!out) return false;
            std::string dump = j.dump();
            out.write(dump.data(), static_cast<std::streamsize>(dump.size()));
        }
        return MoveFileExW(tmp.c_str(), _filePath.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
    } catch (...) {
        return false;
    }
}

} // namespace reel
