#pragma once

#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>

namespace cortrix::memory {

inline std::string FormatIso8601Utc(std::int64_t epoch_ms) {
    const auto seconds = epoch_ms / 1000 - (epoch_ms % 1000 < 0);
    const auto time = static_cast<std::time_t>(seconds);
    if (static_cast<std::int64_t>(time) != seconds) return {};

    std::tm utc{};
#if defined(_WIN32)
    if (gmtime_s(&utc, &time) != 0) return {};
#else
    if (gmtime_r(&time, &utc) == nullptr) return {};
#endif
    if (utc.tm_year < -1900 || utc.tm_year > 8099) return {};

    char timestamp[21];
    const int length = std::snprintf(timestamp, sizeof(timestamp), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                                     utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                                     utc.tm_hour, utc.tm_min, utc.tm_sec);
    if (length != 20) return {};
    return timestamp;
}

}  // namespace cortrix::memory
