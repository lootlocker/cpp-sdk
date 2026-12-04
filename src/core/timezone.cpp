#include <lootlocker/timezone.h>
#include "text.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#elif defined(__unix__) || defined(__APPLE__)
#  include <unistd.h>
#endif

namespace lootlocker {

const char* const kDefaultIanaTimezone = "Etc/UTC";

namespace {

struct TimezonePair {
    const char* windows;
    const char* iana;
};

// Generated from data/windows-to-iana.tsv by tools/generate_timezone_table.py.
const TimezonePair kWindowsToIana[] = {
#include "timezone_table.inc"
};

constexpr std::size_t kPairCount = sizeof(kWindowsToIana) / sizeof(kWindowsToIana[0]);

} // namespace

bool TryConvertWindowsToIana(const std::string& windows_name, std::string& out)
{
    if (windows_name.empty()) {
        return false;
    }
    for (std::size_t i = 0; i < kPairCount; ++i) {
        if (core::text::EqualsIgnoreCase(windows_name, kWindowsToIana[i].windows)) {
            out = kWindowsToIana[i].iana;
            return true;
        }
    }
    return false;
}

bool TryConvertIanaToWindows(const std::string& iana_name, std::string& out)
{
    if (iana_name.empty()) {
        return false;
    }
    // Many-to-one: several IANA names share a Windows name, so the first match wins. The
    // table is ordered so the canonical IANA name for each Windows zone comes first.
    for (std::size_t i = 0; i < kPairCount; ++i) {
        if (core::text::EqualsIgnoreCase(iana_name, kWindowsToIana[i].iana)) {
            out = kWindowsToIana[i].windows;
            return true;
        }
    }
    return false;
}

bool IsKnownIanaTimezone(const std::string& name)
{
    // Deliberately not "is it in the table". The table is a Windows mapping, not the IANA
    // database, so it holds one representative per Windows zone and misses real names like
    // America/Argentina/Buenos_Aires. Validating against it would reject a correct system
    // timezone and silently fall through to UTC.
    //
    // The shape check is what the API actually needs: a well-formed Area/Location path.
    // The server is the authority on whether the zone exists.
    if (name.empty() || name.size() > 64) {
        return false;
    }
    if (name[0] == '/' || name[name.size() - 1] == '/') {
        return false;
    }
    bool has_slash = false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        if (c == '/') {
            has_slash = true;
            continue;
        }
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '+' ||
                        c == '.';
        if (!ok) {
            return false;
        }
    }
    return has_slash;
}

bool IsKnownWindowsTimezone(const std::string& name)
{
    std::string ignored;
    return TryConvertWindowsToIana(name, ignored);
}

std::string UtcOffsetToIana(int utc_offset_hours)
{
    // Clamp to the range IANA defines for Etc/GMT zones.
    if (utc_offset_hours < -12) {
        utc_offset_hours = -12;
    }
    if (utc_offset_hours > 14) {
        utc_offset_hours = 14;
    }

    if (utc_offset_hours == 0) {
        return kDefaultIanaTimezone;
    }

    // Reversed sign: Etc/GMT+5 is UTC-5. This is an IANA convention, not a bug.
    const int magnitude = utc_offset_hours < 0 ? -utc_offset_hours : utc_offset_hours;
    const char* sign = utc_offset_hours < 0 ? "+" : "-";

    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "Etc/GMT%s%d", sign, magnitude);
    return std::string(buffer);
}

bool TryNormalizeToIana(const std::string& timezone, std::string& out)
{
    if (timezone.empty()) {
        out = kDefaultIanaTimezone;
        return false;
    }

    // A numeric UTC offset, e.g. "2" or "-5".
    {
        const char* begin = timezone.c_str();
        char* end = nullptr;
        const long parsed = std::strtol(begin, &end, 10);
        if (end != begin && *end == '\0') {
            // Clamp while still a `long`: casting first would make an out-of-range value
            // implementation-defined, and it could wrap to a small or negative offset.
            long hours = parsed;
            if (hours < -12) {
                hours = -12;
            }
            if (hours > 14) {
                hours = 14;
            }
            out = UtcOffsetToIana(static_cast<int>(hours));
            return true;
        }
    }

    // Already IANA: pass it through unchanged, preserving the caller's casing.
    if (IsKnownIanaTimezone(timezone)) {
        out = timezone;
        return true;
    }

    // A Windows name: convert.
    if (TryConvertWindowsToIana(timezone, out)) {
        return true;
    }

    out = kDefaultIanaTimezone;
    return false;
}

std::string SystemTimezoneProvider::GetTimezone()
{
#if defined(_WIN32)
    // GetTimeZoneInformation returns a Windows name, which the table converts.
    DYNAMIC_TIME_ZONE_INFORMATION tz;
    std::memset(&tz, 0, sizeof(tz));
    const DWORD result = GetDynamicTimeZoneInformation(&tz);
    if (result == TIME_ZONE_ID_INVALID) {
        return std::string();
    }

    // Prefer the dynamic key (the IANA-ish name on modern Windows), then the standard name.
    std::string iana;
    if (tz.TimeZoneKeyName[0] != L'\0') {
        char narrow[128];
        const int written = WideCharToMultiByte(CP_UTF8, 0, tz.TimeZoneKeyName, -1, narrow,
                                                sizeof(narrow), nullptr, nullptr);
        if (written > 0 && TryConvertWindowsToIana(narrow, iana)) {
            return iana;
        }
    }
    if (tz.StandardName[0] != L'\0') {
        char narrow[128];
        const int written = WideCharToMultiByte(CP_UTF8, 0, tz.StandardName, -1, narrow,
                                                sizeof(narrow), nullptr, nullptr);
        if (written > 0 && TryConvertWindowsToIana(narrow, iana)) {
            return iana;
        }
    }
    return std::string();
#elif defined(__unix__) || defined(__APPLE__)
    // POSIX: TZ first, then /etc/localtime, then give up and let the caller fall back.
    const char* tz_env = std::getenv("TZ");
    if (tz_env != nullptr && tz_env[0] != '\0') {
        std::string iana;
        if (TryNormalizeToIana(tz_env, iana)) {
            return iana;
        }
    }

    // /etc/localtime is usually a symlink into /usr/share/zoneinfo/<Area>/<City>.
    char link[512];
    const ssize_t len = readlink("/etc/localtime", link, sizeof(link) - 1);
    if (len > 0) {
        link[len] = '\0';
        const char* marker = "/zoneinfo/";
        const char* found = std::strstr(link, marker);
        if (found != nullptr) {
            const std::string candidate = found + std::strlen(marker);
            if (IsKnownIanaTimezone(candidate)) {
                return candidate;
            }
        }
    }

    return std::string();
#else
    // A platform we do not cover. The contract says UTC, so return nothing and let
    // ResolveTimezone fall through to kDefaultIanaTimezone.
    return std::string();
#endif
}

std::string ResolveTimezone(TimezoneProvider* provider, const std::string& override_value,
                            bool send)
{
    // An adopter who said "send nothing" meant it, and it outranks everything else.
    if (!send) {
        return std::string();
    }

    // An explicit override wins outright: an adopter who set it meant it.
    if (!override_value.empty()) {
        std::string iana;
        TryNormalizeToIana(override_value, iana);
        return iana;
    }

    // Then the injected provider, which knows more than the OS does.
    if (provider != nullptr) {
        const std::string from_provider = provider->GetTimezone();
        if (!from_provider.empty()) {
            std::string iana;
            if (TryNormalizeToIana(from_provider, iana)) {
                return iana;
            }
        }
    }

    // Then the OS.
    SystemTimezoneProvider system;
    const std::string from_system = system.GetTimezone();
    if (!from_system.empty()) {
        return from_system;
    }

    // Finally the documented default.
    return kDefaultIanaTimezone;
}

namespace {

// Reads exactly `count` digits at `at`, advancing it. Returns false on a non-digit.
bool ReadDigits(const std::string& text, std::size_t& at, std::size_t count, int& out)
{
    if (at + count > text.size()) {
        return false;
    }

    int value = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const char c = text[at + i];
        if (c < '0' || c > '9') {
            return false;
        }
        value = value * 10 + (c - '0');
    }

    at += count;
    out = value;
    return true;
}

// Days since the Unix epoch for a civil date, proleptic Gregorian.
//
// **Howard Hinnant's `days_from_civil`, not a hand-rolled leap-year loop.** The loop is the
// version that gets 1900 and 2100 wrong, and a session timestamp is not worth rediscovering
// that. The algorithm is exact for every year the calendar is defined for.
std::int64_t DaysFromCivil(int year, int month, int day)
{
    year -= month <= 2 ? 1 : 0;
    const std::int64_t era = (year >= 0 ? year : year - 399) / 400;
    const std::int64_t yoe = year - era * 400;                                    // [0, 399]
    const std::int64_t doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const std::int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;               // [0, 146096]
    return era * 146097 + doe - 719468;
}

} // namespace

bool TryParseRfc3339(const std::string& text, std::int64_t& out)
{
    // `YYYY-MM-DDTHH:MM:SS` is 19 characters, and the shortest legal form ends there plus a
    // `Z`. Anything shorter cannot be a timestamp, so it is rejected before indexing.
    if (text.size() < 20) {
        return false;
    }

    std::size_t at = 0;
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;

    if (!ReadDigits(text, at, 4, year) || text[at++] != '-' ||
        !ReadDigits(text, at, 2, month) || text[at++] != '-' ||
        !ReadDigits(text, at, 2, day)) {
        return false;
    }

    // The separator is `T` in RFC3339, but a lowercase `t` is legal and some servers send a
    // space. Accepting all three costs one comparison and avoids a decode failure that looks
    // like a corrupt record.
    if (text[at] != 'T' && text[at] != 't' && text[at] != ' ') {
        return false;
    }
    ++at;

    if (!ReadDigits(text, at, 2, hour) || text[at++] != ':' ||
        !ReadDigits(text, at, 2, minute) || text[at++] != ':' ||
        !ReadDigits(text, at, 2, second)) {
        return false;
    }

    // A fractional second is legal and is truncated rather than rounded: the SDK compares
    // whole seconds, and rounding up could make a token look one second younger than it is.
    if (at < text.size() && text[at] == '.') {
        ++at;
        const std::size_t start = at;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9') {
            ++at;
        }
        if (at == start) {
            return false;   // a '.' with no digits after it
        }
    }

    // The offset. `Z` is UTC; `+HH:MM`/`-HH:MM` is applied so the result is always UTC.
    std::int64_t offset_seconds = 0;
    if (at < text.size() && (text[at] == 'Z' || text[at] == 'z')) {
        ++at;
    } else if (at < text.size() && (text[at] == '+' || text[at] == '-')) {
        const bool negative = text[at] == '-';
        ++at;

        int offset_hour = 0, offset_minute = 0;
        if (!ReadDigits(text, at, 2, offset_hour) || text[at++] != ':' ||
            !ReadDigits(text, at, 2, offset_minute)) {
            return false;
        }

        // **The offset's own components are range-checked.** Without this `+99:99` is
        // accepted and produces a nonsensical epoch - a malformed timestamp that looks valid,
        // which is worse than a rejection.


        if (offset_hour > 23 || offset_minute > 59) {
            return false;
        }

        offset_seconds = static_cast<std::int64_t>(offset_hour) * 3600 +
                         static_cast<std::int64_t>(offset_minute) * 60;
        if (negative) {
            offset_seconds = -offset_seconds;
        }
    } else {
        return false;   // no offset: not RFC3339
    }

    // Trailing characters are a shape the API does not send, so they are a failure rather
    // than something to ignore - ignoring them would hide a contract change.
    if (at != text.size()) {
        return false;
    }

    // Range checks. A month of 13 or a day of 32 would otherwise roll over silently into the
    // next month, which is the kind of wrong answer that looks plausible.
    if (month < 1 || month > 12 || day < 1 || hour > 23 || minute > 59 || second > 60) {
        return false;
    }

    // **The day is checked against the month, not just against 31.** `2026-02-31` would
    // otherwise be accepted and `DaysFromCivil` would silently roll it into March - turning a
    // malformed server timestamp into a different valid epoch value, which is worse than a
    // rejection because nothing downstream can tell.
    static const int kDaysInMonth[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool is_leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
    const int  max_day = (month == 2 && is_leap) ? 29 : kDaysInMonth[month - 1];
    if (day > max_day) {
        return false;
    }


    const std::int64_t days = DaysFromCivil(year, month, day);
    out = days * 86400 + static_cast<std::int64_t>(hour) * 3600 +
          static_cast<std::int64_t>(minute) * 60 + second - offset_seconds;
    return true;
}

} // namespace lootlocker
