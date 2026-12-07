// Common
#pragma once
#include "sensor_reading.hpp"
#include <nlohmann/json.hpp>
#include <fstream>
#include <string>
#include <stdexcept>

// Extra for sensor logger
#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>
#include <optional>
#include <iomanip>
#include <sstream>
#include <ctime>

using namespace std;

class JsonFileBase {
public:
    explicit JsonFileBase(string path) : path_(move(path)) {}
    virtual ~JsonFileBase() = default;

    // Store memory to dist
    void save() const { writeJson(toJson()); }

    // Load disk to memory
    void load() { fromJson(readJson()); }

    bool exists() const {
        ifstream f(path_);
        return f.good();
    }

    const string& path() const { return path_; }

protected:
    virtual nlohmann::json toJson() const = 0;
    virtual void fromJson(const nlohmann::json& j) = 0;

    nlohmann::json readJson() const {
        ifstream f(path_);
        if (!f.is_open())
            throw runtime_error("JsonFileBase: cannot open '" + path_ + "' for reading");
        try {
            nlohmann::json j;
            f >> j;
            return j;
        } catch (const nlohmann::json::parse_error& e) {
            throw runtime_error("JsonFileBase: parse error in '" + path_ + "': " + e.what());
        }
    }

    void writeJson(const nlohmann::json& j) const {
        ofstream f(path_);
        if (!f.is_open())
            throw runtime_error("JsonFileBase: cannot open '" + path_ + "' for writing");
        f << j.dump(2) << '\n';  // 2-space indent for human inspection
    }

private:
    string path_;
};

class ConfigReader : public JsonFileBase {
public:
    struct Config {
        string port             = "\\\\.\\COM6";
        int    baud             = 115200;
        float  alarmTempLow     =  0.0f;
        float  alarmTempHigh    = 35.0f;
        float  alarmHumidityLow = 20.0f;
        float  alarmHumidityHigh= 80.0f;
    };

    explicit ConfigReader(string path) : JsonFileBase(move(path)) {}

    // Load the config file
    // Or create it with defaults if it doesn't exist
    void loadConfigOrCreateDefaults() {
        if (!exists()) { save(); return; }
        load();
    }

    const Config& config() const { return cfg_; }

protected:
    nlohmann::json toJson() const override {
        return {
            {"port",              cfg_.port},
            {"baud",              cfg_.baud},
            {"alarmTempLow",      cfg_.alarmTempLow},
            {"alarmTempHigh",     cfg_.alarmTempHigh},
            {"alarmHumidityLow",  cfg_.alarmHumidityLow},
            {"alarmHumidityHigh", cfg_.alarmHumidityHigh}
        };
    }

    void fromJson(const nlohmann::json& j) override {
        cfg_.port               = j.value("port",               cfg_.port);
        cfg_.baud               = j.value("baud",               cfg_.baud);
        cfg_.alarmTempLow       = j.value("alarmTempLow",       cfg_.alarmTempLow);
        cfg_.alarmTempHigh      = j.value("alarmTempHigh",      cfg_.alarmTempHigh);
        cfg_.alarmHumidityLow   = j.value("alarmHumidityLow",   cfg_.alarmHumidityLow);
        cfg_.alarmHumidityHigh  = j.value("alarmHumidityHigh",  cfg_.alarmHumidityHigh);
    }

private:
    Config cfg_;
};

class SensorDataLogger : public JsonFileBase {
public:
    struct Average {
        float           temperature;
        float           humidity;
        size_t          sampleCount;
        chrono::seconds covered;  // How much of the window the readings cover
    };

    // Readings further apart than this are treated as a gap with no data
    // (e.g. the ESP was off), rather than stretching the readings across it
    static constexpr chrono::minutes MAX_GAP{10};
    // Time a reading counts for when it has no neighbour within MAX_GAP
    static constexpr chrono::seconds LONE_READING_SPAN{60};

    explicit SensorDataLogger(string path) : JsonFileBase(move(path)) {}

    // Load the historical log at startup
    // no-op if file doesn't exist yet
    void loadHistory() {
        if (exists()) {
            load();
        }
    }

    // Receive a new live reading
    void addReading(float temperature, float humidity, TimePoint ts = chrono::system_clock::now()) {
        addReading(SensorReading{ts, temperature, humidity});
    }

    // Add a reading with its own timestamp, kept in time order.
    // Invalid readings (failed sensor reads) are skipped: they are never stored.
    void addReading(const SensorReading& r) {
        if (!r.valid || !isfinite(r.temperature) || !isfinite(r.humidity)) return;
        // Usually goes at the end; buffered readings from the ESP may be slightly older
        auto pos = upper_bound(readings_.begin(), readings_.end(), r.timestamp,
                               [](TimePoint t, const SensorReading& x) { return t < x.timestamp; });
        readings_.insert(pos, r);
    }

    // Add a batch of readings (e.g. the ESP's backlog) and save once
    void addReadingsAndSave(const vector<SensorReading>& batch) {
        for (const auto& r : batch) addReading(r);
        save();
    }

    // Add reading and immediately save to disk
    void addReadingAndSave(float temperature, float humidity, TimePoint ts = chrono::system_clock::now()) {
        addReading(temperature, humidity, ts);
        save();
    }

    // Time-weighted average over [from, to)
    // Readings are taken every 2 s while the computer is connected and every
    // 60 s while the ESP is buffering, so a plain mean would over-count the
    // connected periods. Instead each reading stands for the time from halfway
    // to the previous reading to halfway to the next one (clipped to the window).
    // Returns nullopt if there's no data.
    optional<Average> average(TimePoint from, TimePoint to) const {
        const auto byTime = [](const SensorReading& x, TimePoint t) { return x.timestamp < t; };
        const auto first = lower_bound(readings_.begin(), readings_.end(), from, byTime);
        const auto last  = lower_bound(readings_.begin(), readings_.end(), to,   byTime);
        if (first == last) {
            return nullopt;
        }

        double sumT = 0.0, sumH = 0.0, sumW = 0.0;
        for (auto it = first; it != last; ++it) {
            auto [start, end] = span(it);
            start = max(start, from);
            end   = min(end, to);
            const double w = max(0.0, chrono::duration<double>(end - start).count());
            sumT += it->temperature * w;
            sumH += it->humidity * w;
            sumW += w;
        }

        const size_t n = static_cast<size_t>(last - first);
        if (sumW <= 0.0) {
            // Only possible with identical timestamps: fall back to a plain mean
            sumT = sumH = 0.0;
            for (auto it = first; it != last; ++it) {
                sumT += it->temperature;
                sumH += it->humidity;
            }
            sumW = static_cast<double>(n);
        }
        return Average{
            static_cast<float>(sumT / sumW),
            static_cast<float>(sumH / sumW),
            n,
            chrono::duration_cast<chrono::seconds>(chrono::duration<double>(sumW))
        };
    }

    // Average over the last "window" before "end"
    optional<Average> averageLast(
        chrono::seconds window,
        TimePoint end = chrono::system_clock::now()) const {
        return average(end - window, end);
    }

    size_t size() const { return readings_.size(); }

protected:
    nlohmann::json toJson() const override {
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& r : readings_) {
            arr.push_back({
                {"timestamp",   toIso8601(r.timestamp)},
                {"temperature", r.temperature},
                {"humidity",    r.humidity}
            });
        }
        return {{"readings", arr}};
    }

    void fromJson(const nlohmann::json& j) override {
        readings_.clear();
        if (!j.contains("readings")) return;
        for (const auto& item : j.at("readings")) {
            SensorReading r;
            r.timestamp   = fromIso8601(item.at("timestamp").get<string>());
            r.temperature = item.value("temperature", 0.0f);
            r.humidity    = item.value("humidity",    0.0f);
            readings_.push_back(r);
        }
        stable_sort(readings_.begin(), readings_.end(),
                    [](const SensorReading& a, const SensorReading& b) { return a.timestamp < b.timestamp; });
    }

private:
    // The stretch of time a reading stands for (see average())
    pair<TimePoint, TimePoint> span(vector<SensorReading>::const_iterator it) const {
        using Dur = TimePoint::duration;
        // Half the gap to a neighbour, or nothing if the gap is too long
        const auto halfGap = [](TimePoint a, TimePoint b) -> optional<Dur> {
            const Dur gap = b - a;
            if (gap > MAX_GAP) return nullopt;
            return gap / 2;
        };

        optional<Dur> before, after;
        if (it != readings_.begin())       before = halfGap(prev(it)->timestamp, it->timestamp);
        if (next(it) != readings_.end())   after  = halfGap(it->timestamp, next(it)->timestamp);

        // At an edge (first/last reading, or next to a gap) assume the same
        // spacing as on the other side
        if (!before && !after) {
            before = after = chrono::duration_cast<Dur>(LONE_READING_SPAN) / 2;
        }
        if (!before) before = after;
        if (!after)  after  = before;
        return {it->timestamp - *before, it->timestamp + *after};
    }

    static string toIso8601(TimePoint tp) {
        const time_t t  = chrono::system_clock::to_time_t(tp);
        const auto ms = chrono::duration_cast<chrono::milliseconds>(tp.time_since_epoch()).count() % 1000;
        tm tm{};
#ifdef _WIN32
        gmtime_s(&tm, &t);
#else
        gmtime_r(&t, &tm);
#endif
        ostringstream os;
        os << put_time(&tm, "%Y-%m-%dT%H:%M:%S")
           << '.' << setfill('0') << setw(3) << ms << 'Z';
        return os.str();
    }

    static TimePoint fromIso8601(const string& s) {
        tm tm{};
        istringstream is(s);
        is >> get_time(&tm, "%Y-%m-%dT%H:%M:%S");
        int ms = 0;
        if (is.peek() == '.') { is.ignore(); is >> ms; }
#ifdef _WIN32
        time_t t = _mkgmtime(&tm);
#else
        time_t t = timegm(&tm);
#endif
        return chrono::system_clock::from_time_t(t)
             + chrono::milliseconds(ms);
    }

    vector<SensorReading> readings_;
};
