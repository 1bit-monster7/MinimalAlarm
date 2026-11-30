#pragma once

#include <array>
#include <chrono>
#include <compare>
#include <cstdint>
#include <optional>
#include <string_view>

namespace alarm {

struct Date {
    int year = 0;
    int month = 0;
    int day = 0;
    auto operator<=>(const Date&) const = default;
};

struct Schedule {
    Date date;
    bool exact = false;
    int hour = 0;
    int minute = 0;
    int second = 0;
    bool operator==(const Schedule&) const = default;
};

constexpr std::chrono::year_month_day CalendarDate(Date date) {
    using namespace std::chrono;
    return year(date.year) / month(date.month) / day(date.day);
}

constexpr bool Valid(Date date) {
    return date.year >= 1601 && date.year <= 9999 && date.month >= 1 && date.month <= 12 &&
           date.day >= 1 && date.day <= 31 && CalendarDate(date).ok();
}

constexpr int DaysInMonth(int year, int month) {
    using namespace std::chrono;
    return static_cast<unsigned>(
        (std::chrono::year(year) / std::chrono::month(month) / last).day());
}

constexpr int MondayOffset(int year, int month) {
    using namespace std::chrono;
    const weekday first(sys_days{CalendarDate({year, month, 1})});
    return static_cast<int>(first.iso_encoding()) - 1;
}

constexpr Date MonthAfter(Date date, int distance) {
    using namespace std::chrono;
    const auto month = CalendarDate(date).year() / CalendarDate(date).month() + months(distance);
    return {static_cast<int>(month.year()), static_cast<int>(static_cast<unsigned>(month.month())), 1};
}

inline constexpr std::array<int, 3> kTimePartMax = {23, 59, 59};

constexpr std::optional<int> ReadTimePart(std::string_view text, int maximum) {
    if (text.empty() || text.size() > 2) {
        return std::nullopt;
    }
    int value = 0;
    for (const char digit : text) {
        if (digit < '0' || digit > '9') {
            return std::nullopt;
        }
        value = 10 * value + digit - '0';
    }
    return value <= maximum ? std::optional{value} : std::nullopt;
}

constexpr std::optional<int> NormalizeTimePart(std::string_view text, int index) {
    const auto value = ReadTimePart(text, 99);
    if (!value || *value <= kTimePartMax[index]) {
        return value;
    }
    return index == 0 ? 0 : kTimePartMax[index];
}

constexpr int StepTimePart(std::string_view text, int maximum, int steps) {
    const int value = ReadTimePart(text, 99).value_or(0);
    const auto range = static_cast<long long>(maximum) + 1;
    const auto wrapped = (static_cast<long long>(value) + steps) % range;
    return static_cast<int>(wrapped < 0 ? wrapped + range : wrapped);
}

constexpr bool ValidTime(Schedule value) {
    return value.hour >= 0 && value.hour <= kTimePartMax[0] &&
           value.minute >= 0 && value.minute <= kTimePartMax[1] &&
           value.second >= 0 && value.second <= kTimePartMax[2];
}

constexpr int Seconds(Schedule value) {
    return value.hour * 3600 + value.minute * 60 + value.second;
}

constexpr bool CanSave(Schedule value, Schedule now) {
    if (!Valid(value.date) || value.date < now.date) {
        return false;
    }
    return !value.exact ||
           (ValidTime(value) && (value.date > now.date || Seconds(value) >= Seconds(now)));
}

constexpr bool Due(const std::optional<Schedule>& value, Schedule now) {
    if (!value || value->date > now.date) {
        return false;
    }
    return value->date < now.date || !value->exact || Seconds(now) >= Seconds(*value);
}

constexpr std::uint64_t Encode(Schedule value) {
    const auto date = std::uint64_t(value.date.year) * 10000 + value.date.month * 100 + value.date.day;
    const auto time = value.exact ? 1000000 + value.hour * 10000 + value.minute * 100 + value.second : 0;
    return date * 2000000 + time;
}

constexpr std::optional<Schedule> Decode(std::uint64_t packed) {
    const auto date = packed / 2000000;
    const auto time = static_cast<int>(packed % 2000000);
    if (date > 99991231 || (time != 0 && time < 1000000)) {
        return std::nullopt;
    }
    Schedule value{
        {static_cast<int>(date / 10000), static_cast<int>(date / 100 % 100), static_cast<int>(date % 100)},
        time >= 1000000, time / 10000 % 100, time / 100 % 100, time % 100};
    if (!Valid(value.date) || !ValidTime(value)) {
        return std::nullopt;
    }
    return value;
}

}  // namespace alarm