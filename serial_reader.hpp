#pragma once

#include "sensor_reading.hpp"

#include <windows.h>

#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <deque>
#include <expected>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace std;

// The serial protocol is described at the top of ISE-211_Project/ISE-211_Project.ino

class Reader {
public:
    virtual ~Reader() = default;
    // Wait for the next readings. Usually one, but after the computer was
    // disconnected the ESP sends the readings it buffered in batches.
    // Failed sensor reads are included with valid == false.
    virtual expected<vector<SensorReading>, string> read() = 0;
    // Call once the readings from the last read() are saved, so the ESP can
    // delete them. Anything not acknowledged gets sent again.
    virtual void acknowledge() {}
    // True once every reading the device had buffered has been received
    // (so the saved history is up to date). Devices without a buffer are
    // always synced.
    virtual bool synced() const { return true; }
};

class FakeReader : public Reader {
public:
    expected<vector<SensorReading>, string> read() override {
        Sleep(500);
        static float t = -5.0f, h = 15.0f;
        static int n = 0;
        t += 2.0f;
        h += 2.0f;
        if (t > 40.0f) t = -5.0f;
        if (h > 85.0f) h = 15.0f;
        SensorReading r{chrono::system_clock::now(), t, h};
        if (++n % 10 == 0) r.valid = false;  // Simulate a failed sensor read now and then
        return vector<SensorReading>{r};
    }
};

// One parsed "Data: " line
struct DataLine {
    struct Record {
        uint32_t seq         = 0;
        uint32_t ms          = 0;  // ESP millis() when the reading was taken
        float    temperature = 0.0f;
        float    humidity    = 0.0f;
        bool     valid       = false;
    };
    uint32_t       bootId  = 0;
    uint32_t       nowMs   = 0;    // ESP millis() when the line was sent
    uint32_t       pending = 0;    // Readings still buffered on the ESP after this line
    vector<Record> records;
};

namespace serial_detail {
inline vector<string_view> split(string_view s, char sep) {
    vector<string_view> parts;
    size_t start = 0;
    while (true) {
        size_t pos = s.find(sep, start);
        if (pos == string_view::npos) {
            parts.push_back(s.substr(start));
            return parts;
        }
        parts.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
}

inline bool parseU32(string_view s, uint32_t& out, int base = 10) {
    if (s.empty()) return false;
    auto [end, ec] = from_chars(s.data(), s.data() + s.size(), out, base);
    return ec == errc() && end == s.data() + s.size();
}

inline bool parseFloat(string_view s, float& out) {
    if (s.empty()) return false;
    auto [end, ec] = from_chars(s.data(), s.data() + s.size(), out);
    return ec == errc() && end == s.data() + s.size() && isfinite(out);
}
}  // namespace serial_detail

// Parse the text after "Data: "
inline expected<DataLine, string> parseDataLine(string_view body) {
    using namespace serial_detail;

    const size_t star = body.rfind('*');
    if (star == string_view::npos) return unexpected("missing checksum");
    const string_view payload = body.substr(0, star);
    uint32_t expectedSum = 0;
    if (!parseU32(body.substr(star + 1), expectedSum, 16)) return unexpected("bad checksum field");
    uint8_t sum = 0;
    for (char c : payload) sum ^= static_cast<uint8_t>(c);
    if (sum != expectedSum) return unexpected("checksum mismatch");

    const auto parts  = split(payload, ';');
    const auto header = split(parts[0], ',');
    DataLine line;
    if (header.size() != 3 || !parseU32(header[0], line.bootId, 16) || !parseU32(header[1], line.nowMs) ||
        !parseU32(header[2], line.pending))
        return unexpected("bad header");

    for (size_t i = 1; i < parts.size(); ++i) {
        const auto f = split(parts[i], ',');
        DataLine::Record r;
        if (f.size() != 4 || !parseU32(f[0], r.seq) || !parseU32(f[1], r.ms))
            return unexpected("bad reading '" + string(parts[i]) + "'");
        if (f[2] == "nan" || f[3] == "nan") {
            r.valid = false;  // The ESP failed to read the sensor
        } else if (parseFloat(f[2], r.temperature) && parseFloat(f[3], r.humidity)) {
            r.valid = true;
        } else {
            return unexpected("bad reading '" + string(parts[i]) + "'");
        }
        if (!line.records.empty() && r.seq != line.records.back().seq + 1)
            return unexpected("sequence numbers are not consecutive");
        line.records.push_back(r);
    }
    if (line.records.empty()) return unexpected("no readings");
    return line;
}

class SerialReader : public Reader {
private:
    using Clock = chrono::steady_clock;
    static constexpr auto PING_INTERVAL = chrono::seconds(1);

    string port_;
    DWORD  baud_;
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    string rx_;                               // Received bytes not yet split into lines
    deque<pair<string, TimePoint>> lines_;    // Complete lines + when they arrived
    Clock::time_point lastPing_{};

    // What has already been saved, so batches the ESP sends again are skipped
    optional<uint32_t> bootId_;
    uint32_t lastSavedSeq_      = 0;
    bool     lastSavedSeqKnown_ = false;

    // Whether the ESP's backlog has been received since connecting
    bool synced_ = false;

    // Boot id + last sequence number of the batch returned by read()
    optional<pair<uint32_t, uint32_t>> pendingAck_;

    bool reconnect();
    void disconnect();
    bool sendLine(const string& line);
    void splitLines(TimePoint arrived);
    vector<SensorReading> acceptData(const DataLine& d, TimePoint received);

public:
    SerialReader(string portName, DWORD baudRate) {
        port_ = move(portName);
        baud_ = baudRate;
    }

    ~SerialReader() { disconnect(); }

    expected<vector<SensorReading>, string> read() override;
    void acknowledge() override;
    bool synced() const override { return synced_; }
};

void SerialReader::disconnect() {
    if (handle_ == INVALID_HANDLE_VALUE) return;
    CloseHandle(handle_);
    handle_ = INVALID_HANDLE_VALUE;
}

bool SerialReader::reconnect() {
    disconnect();

    HANDLE h = CreateFileA(port_.c_str(), GENERIC_READ | GENERIC_WRITE,
                           0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    DCB dcb{};
    dcb.DCBlength = sizeof(dcb);
    if (!GetCommState(h, &dcb)) { CloseHandle(h); return false; }

    dcb.BaudRate    = baud_;
    dcb.ByteSize    = 8;
    dcb.Parity      = NOPARITY;
    dcb.StopBits    = ONESTOPBIT;
    dcb.fBinary     = TRUE;
    dcb.fParity     = FALSE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE;
    dcb.fRtsControl = RTS_CONTROL_ENABLE;

    if (!SetCommState(h, &dcb)) { CloseHandle(h); return false; }

    // Return from ReadFile after 200 ms with no data, so PINGs go out on time
    COMMTIMEOUTS to{};
    to.ReadIntervalTimeout         = 50;
    to.ReadTotalTimeoutMultiplier  = 0;
    to.ReadTotalTimeoutConstant    = 200;
    to.WriteTotalTimeoutMultiplier = 0;
    to.WriteTotalTimeoutConstant   = 500;
    if (!SetCommTimeouts(h, &to)) { CloseHandle(h); return false; }

    PurgeComm(h, PURGE_RXCLEAR | PURGE_TXCLEAR);
    handle_ = h;
    rx_.clear();
    lines_.clear();
    lastPing_ = {};  // PING right away so the ESP starts sending
    synced_ = false; // The ESP may have buffered readings while we were gone
    return true;
}

bool SerialReader::sendLine(const string& line) {
    if (handle_ == INVALID_HANDLE_VALUE) return false;
    const string msg = line + "\n";
    DWORD written = 0;
    BOOL ok = WriteFile(handle_, msg.data(), static_cast<DWORD>(msg.size()), &written, nullptr);
    return ok && written == msg.size();
}

void SerialReader::splitLines(TimePoint arrived) {
    size_t pos;
    while ((pos = rx_.find('\n')) != string::npos) {
        string line = rx_.substr(0, pos);
        rx_.erase(0, pos + 1);
        while (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) lines_.emplace_back(move(line), arrived);
    }
    // No newline in a long time: garbage, throw it away
    if (rx_.size() > 65536) rx_.clear();
}

vector<SensorReading> SerialReader::acceptData(const DataLine& d, TimePoint received) {
    if (bootId_ != d.bootId) {
        if (bootId_) {
            // ESP restarted: its sequence numbers start over from 1
            printf("[INFO] ESP restarted\n");
            lastSavedSeq_      = 0;
            lastSavedSeqKnown_ = true;
        } else {
            // First data since this program started: we don't know what was saved before
            lastSavedSeqKnown_ = false;
        }
        bootId_ = d.bootId;
    }

    vector<SensorReading> out;
    for (const auto& r : d.records) {
        // Already saved (the ESP sent this batch again)
        if (lastSavedSeqKnown_ && r.seq <= lastSavedSeq_) continue;

        if (out.empty() && lastSavedSeqKnown_ && r.seq > lastSavedSeq_ + 1) {
            printf("[WARN] %u readings lost: the ESP's buffer filled up while disconnected\n",
                   r.seq - lastSavedSeq_ - 1);
        }

        // How long ago the ESP took this reading. Unsigned subtraction stays
        // correct when millis() wraps around (every ~49 days).
        const uint32_t ageMs = d.nowMs - r.ms;
        SensorReading reading;
        reading.timestamp   = received - chrono::milliseconds(ageMs);
        reading.valid       = r.valid;
        reading.temperature = r.valid ? r.temperature : numeric_limits<float>::quiet_NaN();
        reading.humidity    = r.valid ? r.humidity    : numeric_limits<float>::quiet_NaN();
        out.push_back(reading);
    }
    pendingAck_ = make_pair(d.bootId, d.records.back().seq);
    if (d.pending == 0) synced_ = true;
    return out;
}

void SerialReader::acknowledge() {
    if (!pendingAck_) return;
    auto [boot, seq] = *pendingAck_;
    pendingAck_.reset();

    if (bootId_ == boot) {
        if (!lastSavedSeqKnown_ || seq > lastSavedSeq_) lastSavedSeq_ = seq;
        lastSavedSeqKnown_ = true;
        seq = lastSavedSeq_;
    }

    char msg[40];
    snprintf(msg, sizeof(msg), "ACK %08X %u", boot, seq);
    // If this fails, the ESP sends the batch again and the copies are skipped
    if (!sendLine(msg)) disconnect();
}

expected<vector<SensorReading>, string> SerialReader::read() {
    while (true) {
        // (Re)connect on demand
        if (handle_ == INVALID_HANDLE_VALUE) {
            if (!reconnect()) {
                Sleep(1000);
                return unexpected("Not connected to " + port_);
            }
            printf("Connected to %s @ %lu\n", port_.c_str(), (unsigned long)baud_);
        }

        // Handle lines that have already arrived
        while (!lines_.empty()) {
            auto [line, arrived] = move(lines_.front());
            lines_.pop_front();

            if (line.starts_with("Data: ")) {
                auto parsed = parseDataLine(string_view(line).substr(6));
                if (!parsed) {
                    // Not acknowledged, so the ESP will send it again
                    return unexpected("Bad data line (" + parsed.error() + ")");
                }
                auto readings = acceptData(*parsed, arrived);
                if (readings.empty()) {
                    acknowledge();  // All of them were already saved
                    continue;
                }
                return readings;
            } else if (line.starts_with("Info: ")) {
                printf("[INFO] %s\n", line.c_str() + 6);
            } else if (line.starts_with("Error: ")) {
                printf("[ERROR] %s\n", line.c_str() + 7);
            } else {
                printf("[????] %s\n", line.c_str());
            }
        }

        if (handle_ == INVALID_HANDLE_VALUE) continue;  // acknowledge() lost the port

        // Heartbeat: tells the ESP the computer is listening
        if (Clock::now() - lastPing_ >= PING_INTERVAL) {
            if (!sendLine("PING")) {
                disconnect();
                return unexpected("Port lost");
            }
            lastPing_ = Clock::now();
        }

        char buf[1024];
        DWORD got = 0;
        if (!ReadFile(handle_, buf, sizeof(buf), &got, nullptr)) {
            // USB unplugged
            // Leave handle invalid so the next read() attempt reconnects
            disconnect();
            return unexpected("Port lost");
        }
        if (got == 0) continue;  // No data yet, keep waiting

        rx_.append(buf, got);
        splitLines(chrono::system_clock::now());
    }
}
