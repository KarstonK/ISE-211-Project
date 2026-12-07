#pragma once

#include <chrono>
#include <ctime>
#include <string>

using TimePoint = std::chrono::system_clock::time_point;

struct SensorReading {
    TimePoint timestamp;
    float     temperature = 0.0f;
    float     humidity    = 0.0f;
    // False when the ESP failed to read the sensor. These are still sent to
    // the computer (so they get printed and acknowledged) but never saved.
    bool      valid       = true;
};

// "YYYY-MM-DD HH:MM:SS" in local time, for printing
inline std::string formatLocalTime(TimePoint tp) {
    const std::time_t t = std::chrono::system_clock::to_time_t(tp);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}
