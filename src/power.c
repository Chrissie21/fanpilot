#include "power.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/pwr_mgt/IOPM.h>

static long registry_long(io_registry_entry_t entry, CFStringRef key) {
    CFTypeRef value = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    long result = -1;
    if (value) {
        if (CFGetTypeID(value) == CFNumberGetTypeID())
            CFNumberGetValue((CFNumberRef)value, kCFNumberLongType, &result);
        else if (CFGetTypeID(value) == CFBooleanGetTypeID())
            result = CFBooleanGetValue((CFBooleanRef)value) ? 1 : 0;
        CFRelease(value);
    }
    return result;
}

bool power_state_read(PowerState *state) {
    state->capabilities = -1;
    state->lid_closed = -1;
    state->lid_sleeps = -1;
    io_service_t root = IOServiceGetMatchingService(kIOMainPortDefault,
                                                    IOServiceMatching("IOPMrootDomain"));
    if (root == IO_OBJECT_NULL) return false;
    state->capabilities = registry_long(root, CFSTR("System Capabilities"));
    state->lid_closed = (int)registry_long(root, CFSTR("AppleClamshellState"));
    state->lid_sleeps = (int)registry_long(root, CFSTR("AppleClamshellCausesSleep"));
    IOObjectRelease(root);
    return true;
}

bool power_state_allows_control(const PowerState *state) {
    if (state->lid_closed == 1 && state->lid_sleeps == 1) return false;
    if (state->capabilities < 0) return true;
    return (state->capabilities & kIOPMSystemCapabilityGraphics) != 0;
}

bool power_wake_ready(bool wake_notified, double awake_seconds, const PowerState *state) {
    if (!wake_notified && !(awake_seconds >= 30)) return false;
    return power_state_allows_control(state);
}
