#ifndef FANPILOT_POWER_H
#define FANPILOT_POWER_H

#include <stdbool.h>

typedef struct {
    long capabilities;
    int lid_closed;
    int lid_sleeps;
} PowerState;

bool power_state_read(PowerState *state);
bool power_state_allows_control(const PowerState *state);
bool power_wake_ready(bool wake_notified, double awake_seconds, const PowerState *state);

#endif
