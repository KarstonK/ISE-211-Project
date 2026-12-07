#include "serial_reader.hpp"
#include "json_things.hpp"
#include "sensors.hpp"

#include <cstdio>
#include <windows.h>

int main() {
    // printf writes UTF-8 bytes for the degree symbol below.
    SetConsoleOutputCP(CP_UTF8);
    // Read config file
    ConfigReader cfg("config.json");
    cfg.loadConfigOrCreateDefaults();

    // Create sensor objects
    Sensor tempSensor("Temperature", cfg.config().alarmTempLow, cfg.config().alarmTempHigh);
    Sensor humSensor("Humidity", cfg.config().alarmHumidityLow, cfg.config().alarmHumidityHigh);

    // Load sensor history
    SensorDataLogger logger("sensor_log.json");
    logger.loadHistory();

    // Create ESP's serial reader
    SerialReader reader(cfg.config().port, cfg.config().baud);
    //FakeReader reader;

    // Yesterday's average is printed once, after the readings the ESP buffered
    // while the computer was away have been saved (right away for FakeReader)
    bool averagePrinted = false;

    while (true) {
        if (!averagePrinted && reader.synced()) {
            auto avg = logger.averageLast(chrono::hours(24));
            printf("Yesterday's average: ");
            if (avg) {
                printf("Temperature: %.2f, Humidity: %.2f (%zu readings covering %.1f hours)\n",
                       avg.value().temperature, avg.value().humidity, avg.value().sampleCount,
                       avg.value().covered.count() / 3600.0);
            } else {
                printf("No data available\n");
            }
            averagePrinted = true;
        }

        // Read the sensor data
        auto result = reader.read();

        // Check if the read was successful
        if (!result) {
            printf("[ERROR] %s\n", result.error().c_str());
            continue;
        }

        // Usually one reading, more when the ESP sends what it buffered while disconnected
        const auto& readings = result.value();
        if (readings.size() > 1) {
            printf("[SYNC] Received %zu buffered readings\n", readings.size());
        }

        for (const auto& r : readings) {
            const string when = formatLocalTime(r.timestamp);

            // Failed sensor reads are reported, but not saved
            if (!r.valid) {
                printf("[ERROR] %s Sensor read failed (not saved)\n", when.c_str());
                continue;
            }

            printf("[DATA] %s Temperature: %.2f", when.c_str(), r.temperature);
            printf(", Humidity: %.2f\n", r.humidity);

            // Alert if any reading is out of range
            tempSensor.test(r.temperature);
            humSensor.test(r.humidity);
        }

        // Log and acknowledge the valid readings
        logger.addReadingsAndSave(readings);
        reader.acknowledge();
    }
}
