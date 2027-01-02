#include "../src/telemetry.c"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static double minima[MAX_FANS];
static double target_rpm[MAX_FANS];
static uint8_t modes[MAX_FANS];
static unsigned writes;
static int failed_fan = -1;
static bool bad_readback;
static double forced;
static unsigned checks;

static void check(bool condition) {
    checks++;
    if (!condition) { fprintf(stderr, "Hardware check %u failed.\n", checks); abort(); }
}

uint32_t smc_fourcc(const char *name) {
    return (uint32_t)(unsigned char)name[0] << 24 |
           (uint32_t)(unsigned char)name[1] << 16 |
           (uint32_t)(unsigned char)name[2] << 8 | (unsigned char)name[3];
}

bool smc_open(Smc *smc) { (void)smc; return false; }
void smc_close(Smc *smc) { (void)smc; }
bool smc_key(Smc *smc, const char *name, SmcKey *key) {
    (void)smc; (void)name; (void)key;
    return false;
}

bool smc_read(Smc *smc, const SmcKey *key, double *value) {
    (void)smc;
    if (!strcmp(key->name, "FS! ")) { *value = forced; return true; }
    unsigned index = (unsigned)(key->name[1] - '0');
    if (index >= MAX_FANS) return false;
    if (!strcmp(key->name + 2, "Md")) { *value = modes[index]; return true; }
    if (!strcmp(key->name + 2, "Tg")) {
        *value = target_rpm[index] + (bad_readback && writes ? 100 : 0);
        return true;
    }
    if (!strcmp(key->name + 2, "Mn")) {
        *value = minima[index] + (bad_readback && writes ? 100 : 0);
        return true;
    }
    return false;
}

bool smc_write(Smc *smc, const SmcKey *key, double value) {
    (void)smc;
    check(key->name[0] == 'F');
    int index = key->name[1] - '0';
    check(index >= 0 && index < MAX_FANS && isfinite(value));
    if (index == failed_fan) return false;
    if (!strcmp(key->name + 2, "Mn")) {
        check(value >= 2000 && value <= 6000);
        minima[index] = value;
    } else if (!strcmp(key->name + 2, "Md")) {
        check(value == 0 || value == 1);
        modes[index] = (uint8_t)value;
    } else if (!strcmp(key->name + 2, "Tg")) {
        check(value >= 2000 && value <= 6000);
        target_rpm[index] = value;
    } else {
        check(false);
        return false;
    }
    writes++;
    return true;
}

static Hardware fixture(void) {
    writes = 0;
    failed_fan = -1;
    bad_readback = false;
    forced = 0;
    Hardware h = {.fan_count = 2, .has_forced = true};
    memcpy(h.forced_key.name, "FS! ", 5);
    for (size_t i = 0; i < h.fan_count; i++) {
        minima[i] = 2000;
        h.fans[i].minimum = 2000;
        h.fans[i].maximum = 6000;
        snprintf(h.fans[i].minimum_key.name, 5, "F%zuMn", i);
    }
    return h;
}

static Hardware fixture_t2(void) {
    writes = 0;
    failed_fan = -1;
    bad_readback = false;
    Hardware h = {.fan_count = 2, .has_forced = false};
    for (size_t i = 0; i < h.fan_count; i++) {
        minima[i] = 2000;
        target_rpm[i] = 3000;
        modes[i] = 0;
        h.fans[i].minimum = 2000;
        h.fans[i].maximum = 6000;
        h.fans[i].applied = NAN;
        snprintf(h.fans[i].minimum_key.name, 5, "F%zuMn", i);
        snprintf(h.fans[i].target_key.name, 5, "F%zuTg", i);
        snprintf(h.fans[i].mode_key.name, 5, "F%zuMd", i);
    }
    return h;
}

int main(void) {
    bool known;
    check(dgpu_state(CFSTR("GFX0"), &known) && known);
    check(!dgpu_state(CFSTR("IGPU"), &known) && known);
    check(!dgpu_state(NULL, &known) && !known);
    check(!dgpu_state(CFSTR("unknown"), &known) && !known);
    check(!dgpu_state(kCFBooleanTrue, &known) && !known);
    CFMutableDictionaryRef stats = CFDictionaryCreateMutable(NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    double utilization = 0, activity = 100, relative = 85;
    CFNumberRef value = CFNumberCreate(NULL, kCFNumberDoubleType, &utilization);
    CFNumberRef busy = CFNumberCreate(NULL, kCFNumberDoubleType, &activity);
    CFNumberRef scaled = CFNumberCreate(NULL, kCFNumberDoubleType, &relative);
    CFDictionarySetValue(stats, CFSTR("Device Utilization %"), value);
    CFDictionarySetValue(stats, CFSTR("GPU Activity(%)"), busy);
    CFDictionarySetValue(stats, CFSTR("Device Utilization % at cur p-state"), scaled);
    check(gpu_utilization(stats) == 0);
    CFDictionaryRemoveValue(stats, CFSTR("Device Utilization %"));
    check(gpu_utilization(stats) == .85);
    CFDictionarySetValue(stats, CFSTR("Device Utilization %"), kCFBooleanTrue);
    check(gpu_utilization(stats) == .85);
    CFDictionaryRemoveValue(stats, CFSTR("Device Utilization % at cur p-state"));
    check(gpu_utilization(stats) == 1);
    CFDictionaryRemoveAllValues(stats);
    check(isnan(gpu_utilization(stats)));
    check(isnan(gpu_utilization(NULL)));
    check(isnan(gpu_utilization(CFSTR("invalid"))));
    CFRelease(value);
    CFRelease(busy);
    CFRelease(scaled);
    CFRelease(stats);
    Hardware h = fixture();
    double targets[] = {3000, 4000};
    check(hardware_automatic(&h));
    forced = 3;
    check(!hardware_automatic(&h));
    forced = 0;
    check(hardware_apply(&h, targets, false));
    check(minima[0] == 3000 && minima[1] == 4000 && writes == 2);
    check(hardware_apply(&h, targets, false) && writes == 2);
    targets[0] += 20;
    check(hardware_apply(&h, targets, false) && writes == 2);
    check(hardware_apply(&h, targets, true) && writes == 4);
    check(hardware_restore(&h) && minima[0] == 2000 && minima[1] == 2000);
    h = fixture();
    double invalid[] = {3000, NAN};
    check(!hardware_apply(&h, invalid, false) && writes == 0);
    invalid[1] = 1000;
    check(!hardware_apply(&h, invalid, false) && writes == 0);
    invalid[1] = 6001;
    check(!hardware_apply(&h, invalid, false) && writes == 0);
    failed_fan = 1;
    check(!hardware_apply(&h, targets, true) && minima[0] == 3020 && minima[1] == 2000);
    failed_fan = -1;
    check(hardware_restore(&h) && minima[0] == 2000 && minima[1] == 2000);
    h = fixture();
    bad_readback = true;
    check(!hardware_apply(&h, targets, true));
    bad_readback = false;
    check(hardware_restore(&h));
    failed_fan = 0;
    check(!hardware_restore(&h));
    h = fixture();
    targets[0] = targets[1] = 6000;
    check(hardware_apply(&h, targets, false) && minima[0] == 6000 && minima[1] == 6000);
    check(hardware_minimum(&h) && minima[0] == 2000 && minima[1] == 2000);
    targets[0] = targets[1] = 2000;
    check(hardware_apply(&h, targets, false) && minima[0] == 2000 && minima[1] == 2000);
    h = fixture_t2();
    check(hardware_automatic(&h));
    modes[0] = 1;
    check(!hardware_automatic(&h));
    modes[0] = 0;
    check(hardware_automatic(&h));
    double t2targets[] = {3200, 4200};
    check(hardware_apply(&h, t2targets, false));
    check(modes[0] == 1 && modes[1] == 1 &&
          target_rpm[0] == 3200 && target_rpm[1] == 4200 && writes == 4);
    check(!hardware_automatic(&h));
    check(hardware_apply(&h, t2targets, false) && writes == 4);
    t2targets[0] += 20;
    check(hardware_apply(&h, t2targets, false) && writes == 4);
    check(hardware_apply(&h, t2targets, true) && writes == 6 &&
          target_rpm[0] == 3220 && target_rpm[1] == 4200);
    check(hardware_restore(&h) && modes[0] == 0 && modes[1] == 0 && writes == 8);
    check(hardware_automatic(&h));
    h = fixture_t2();
    check(hardware_apply(&h, t2targets, false) && writes == 4);
    check(hardware_minimum(&h) && modes[0] == 1 && modes[1] == 1 &&
          target_rpm[0] == 2000 && target_rpm[1] == 2000 && writes == 6);
    check(!hardware_automatic(&h));
    h = fixture_t2();
    double invalid_t2[] = {3200, NAN};
    check(!hardware_apply(&h, invalid_t2, false) && writes == 0 && modes[0] == 0);
    invalid_t2[1] = 1000;
    check(!hardware_apply(&h, invalid_t2, false) && writes == 0);
    invalid_t2[1] = 6001;
    check(!hardware_apply(&h, invalid_t2, false) && writes == 0);
    h = fixture_t2();
    failed_fan = 1;
    check(!hardware_apply(&h, t2targets, true) &&
          modes[0] == 1 && target_rpm[0] == 3000 && modes[1] == 0);
    failed_fan = -1;
    check(hardware_restore(&h) && modes[0] == 0 && modes[1] == 0);
    h = fixture_t2();
    bad_readback = true;
    check(!hardware_apply(&h, t2targets, true));
    bad_readback = false;
    check(hardware_restore(&h) && modes[0] == 0 && modes[1] == 0);
    h = fixture_t2();
    failed_fan = 0;
    check(!hardware_restore(&h));
    printf("%u hardware checks passed.\n", checks);
    return 0;
}
