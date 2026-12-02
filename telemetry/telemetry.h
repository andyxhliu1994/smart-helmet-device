#ifndef HELMET_TELEMETRY_H
#define HELMET_TELEMETRY_H

#include <stdbool.h>

struct telemetry_snapshot {
    bool battery_valid;
    int battery_percent;
    bool charging_valid;
    bool charging;
    bool location_valid;
    double latitude;
    double longitude;
};

int init_telemetry(void);
void deinit_telemetry(void);
void telemetry_get_snapshot(struct telemetry_snapshot *snapshot);

#endif
