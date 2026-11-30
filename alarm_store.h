#pragma once

#include "alarm.h"

#include <algorithm>
#include <array>
#include <limits>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace alarm {

constexpr std::size_t kMaxNoteBytes = 1024;
using AlarmId = std::uint64_t;

struct AlarmItem {
    AlarmId id;
    Schedule schedule;
    std::string note;
    bool operator==(const AlarmItem&) const = default;
};

using Alarms = std::vector<AlarmItem>;

struct HistoryItem {
    Schedule scheduled;
    Schedule stoppedAt;
    std::string note;
    bool operator==(const HistoryItem&) const = default;
};

struct State {
    Alarms pending;
    std::vector<HistoryItem> history;
    bool operator==(const State&) const = default;
};

enum class UiSize : std::uint64_t { Small, Medium, Large };
constexpr UiSize kDefaultUiSize = UiSize::Medium;

constexpr UiSize ReadSize(std::uint64_t value) {
    return value <= static_cast<std::uint64_t>(UiSize::Large) ?
        static_cast<UiSize>(value) : kDefaultUiSize;
}

constexpr int ScalePercent(UiSize size) {
    return 100 + 25 * static_cast<int>(size);
}

inline auto OrderKey(const AlarmItem& item) {
    const auto& when = item.schedule;
    return std::tuple{when.date, when.exact ? Seconds(when) : 0, item.id};
}

inline void Sort(Alarms& entries) {
    std::ranges::sort(entries, {}, OrderKey);
}

inline Alarms FromLegacy(std::uint64_t value) {
    if (const auto schedule = Decode(value)) {
        return {{1, *schedule, {}}};
    }
    return {};
}

inline const AlarmItem* Find(const Alarms& entries, AlarmId id) {
    const auto item = std::ranges::find(entries, id, &AlarmItem::id);
    return item == entries.end() ? nullptr : &*item;
}

inline const AlarmItem* NextDue(const Alarms& entries, Schedule now) {
    if (!entries.empty() && Due(entries.front().schedule, now)) {
        return &entries.front();
    }
    return nullptr;
}

inline bool Upsert(Alarms& entries, AlarmId id, Schedule schedule, std::string note) {
    if (!Valid(schedule.date) || (schedule.exact && !ValidTime(schedule)) ||
        note.size() > kMaxNoteBytes || note.find('\0') != std::string::npos) {
        return false;
    }

    if (!schedule.exact) {
        schedule.hour = schedule.minute = schedule.second = 0;
    }
    if (id == 0) {
        if (!entries.empty()) {
            const auto last = std::ranges::max_element(entries, {}, &AlarmItem::id);
            if (last->id == std::numeric_limits<AlarmId>::max()) {
                return false;
            }
            id = last->id;
        }
        entries.push_back({id + 1, schedule, std::move(note)});
    } else {
        const auto item = std::ranges::find(entries, id, &AlarmItem::id);
        if (item == entries.end()) {
            return false;
        }
        item->schedule = schedule;
        item->note = std::move(note);
    }
    Sort(entries);
    return true;
}

inline bool Remove(Alarms& entries, AlarmId id) {
    return std::erase_if(entries, [id](const auto& item) { return item.id == id; }) != 0;
}

inline bool Complete(State& state, AlarmId id, Schedule stoppedAt) {
    const auto* item = Find(state.pending, id);
    if (!item || !stoppedAt.exact || !Valid(stoppedAt.date) || !ValidTime(stoppedAt)) {
        return false;
    }
    state.history.push_back({item->schedule, stoppedAt, item->note});
    return Remove(state.pending, id);
}

inline bool RemoveHistory(State& state, std::size_t index) {
    if (index >= state.history.size()) {
        return false;
    }
    state.history.erase(state.history.begin() + static_cast<std::ptrdiff_t>(index));
    return true;
}

namespace storage {

constexpr std::array<std::uint8_t, 4> kPendingHeader{'M', 'A', 'L', 1};
constexpr std::array<std::uint8_t, 4> kHeader{'M', 'A', 'L', 2};
constexpr std::size_t kRecordSize = 2 * sizeof(std::uint64_t) + sizeof(std::uint32_t);

template<typename UInt>
void Append(std::vector<std::uint8_t>& bytes, UInt value) {
    for (std::size_t index = 0; index < sizeof(value); ++index) {
        bytes.push_back(static_cast<std::uint8_t>(value >> (index * 8)));
    }
}

template<typename UInt>
bool Read(std::span<const std::uint8_t>& bytes, UInt& value) {
    if (bytes.size() < sizeof(value)) {
        return false;
    }
    value = 0;
    for (std::size_t index = 0; index < sizeof(value); ++index) {
        value |= static_cast<UInt>(bytes[index]) << (index * 8);
    }
    bytes = bytes.subspan(sizeof(value));
    return true;
}

inline void WriteNote(std::vector<std::uint8_t>& bytes, const std::string& note) {
    Append(bytes, static_cast<std::uint32_t>(note.size()));
    bytes.insert(bytes.end(), note.begin(), note.end());
}

inline bool ReadNote(std::span<const std::uint8_t>& bytes, std::string& note) {
    std::uint32_t length = 0;
    if (!Read(bytes, length) || length > kMaxNoteBytes || length > bytes.size()) {
        return false;
    }
    note.assign(reinterpret_cast<const char*>(bytes.data()), length);
    bytes = bytes.subspan(length);
    return note.find('\0') == std::string::npos;
}

inline bool ReadCount(std::span<const std::uint8_t>& bytes, std::uint32_t& count) {
    return Read(bytes, count) && count <= bytes.size() / kRecordSize;
}

inline std::optional<Schedule> ReadSchedule(std::span<const std::uint8_t>& bytes) {
    std::uint64_t packed = 0;
    return Read(bytes, packed) ? Decode(packed) : std::nullopt;
}

inline bool ReadPending(std::span<const std::uint8_t>& bytes, Alarms& entries) {
    std::uint32_t count = 0;
    if (!ReadCount(bytes, count)) {
        return false;
    }
    entries.reserve(count);
    std::vector<AlarmId> ids;
    ids.reserve(count);
    for (std::uint32_t index = 0; index < count; ++index) {
        AlarmId id = 0;
        if (!Read(bytes, id) || !id) {
            return false;
        }
        const auto schedule = ReadSchedule(bytes);
        std::string note;
        if (!schedule || !ReadNote(bytes, note)) {
            return false;
        }
        entries.push_back({id, *schedule, std::move(note)});
        ids.push_back(id);
    }
    std::ranges::sort(ids);
    if (std::adjacent_find(ids.begin(), ids.end()) != ids.end()) {
        return false;
    }
    Sort(entries);
    return true;
}

inline bool ReadHistory(std::span<const std::uint8_t>& bytes, std::vector<HistoryItem>& history) {
    std::uint32_t count = 0;
    if (!ReadCount(bytes, count)) {
        return false;
    }
    history.reserve(count);
    for (std::uint32_t index = 0; index < count; ++index) {
        const auto scheduled = ReadSchedule(bytes);
        const auto stoppedAt = ReadSchedule(bytes);
        std::string note;
        if (!scheduled || !stoppedAt || !stoppedAt->exact || !ReadNote(bytes, note)) {
            return false;
        }
        history.push_back({*scheduled, *stoppedAt, std::move(note)});
    }
    return true;
}

}  // namespace storage

inline std::vector<std::uint8_t> Serialize(const State& state) {
    std::vector<std::uint8_t> bytes(storage::kHeader.begin(), storage::kHeader.end());
    storage::Append(bytes, static_cast<std::uint32_t>(state.pending.size()));
    for (const auto& item : state.pending) {
        storage::Append(bytes, item.id);
        storage::Append(bytes, Encode(item.schedule));
        storage::WriteNote(bytes, item.note);
    }
    storage::Append(bytes, static_cast<std::uint32_t>(state.history.size()));
    for (const auto& item : state.history) {
        storage::Append(bytes, Encode(item.scheduled));
        storage::Append(bytes, Encode(item.stoppedAt));
        storage::WriteNote(bytes, item.note);
    }
    return bytes;
}

inline std::optional<State> Deserialize(std::span<const std::uint8_t> bytes) {
    const std::size_t headerSize = storage::kHeader.size();
    if (bytes.size() < headerSize) {
        return std::nullopt;
    }

    const auto header = bytes.first(headerSize);
    const bool legacy = std::ranges::equal(header, storage::kPendingHeader);
    if (!legacy && !std::ranges::equal(header, storage::kHeader)) {
        return std::nullopt;
    }

    bytes = bytes.subspan(headerSize);
    State state;
    if (!storage::ReadPending(bytes, state.pending) ||
        (!legacy && !storage::ReadHistory(bytes, state.history)) || !bytes.empty()) {
        return std::nullopt;
    }
    return state;
}

}  // namespace alarm
