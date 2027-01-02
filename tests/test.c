#include "config.h"
#include "power.h"
#include "smc.h"
#include <assert.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static unsigned checks;

static void check(bool condition) {
    checks++;
    if (!condition) { fprintf(stderr, "Check %u failed.\n", checks); abort(); }
}

static Sample sample(double temperature, double load) {
    return (Sample){.temperature = temperature, .die_temperature = temperature + 10,
                    .cpu = load, .gpu = 0, .elapsed = 2, .sensors_valid = true};
}

static void legacy_defaults(Config *c) {
    config_defaults_for_model(c, "MacBookPro14,3");
}

static void curves(void) {
    Config c;
    legacy_defaults(&c);
    check(config_valid(&c));
    for (unsigned k = 0; k < 3; k++) {
        Curve *curve = &c.curves[k];
        for (size_t i = 0; i < curve->count; i++)
            check(fabs(curve_value(curve, curve->points[i].temperature) -
                       curve->points[i].fraction) < 1e-12);
        double previous = 0;
        for (double t = 0; t <= 130; t += .05) {
            double value = curve_value(curve, t);
            check(value >= 0 && value <= 1 && value >= previous - 1e-12);
            previous = value;
        }
        check(curve_value(curve, NAN) == 1);
    }
    check(fan_target(0, 2160, 5927) == 2160);
    check(fan_target(1, 2160, 5927) == 5927);
    check(fan_target(.75, 2000, 5489) == 4117);
    c.curves[0].points[1].temperature = 41;
    check(!config_valid(&c));
    legacy_defaults(&c);
    c.curves[2].points[4].fraction = .8;
    check(!config_valid(&c));
    legacy_defaults(&c);
    c.emergency_temperature = NAN;
    check(!config_valid(&c));
}

static void transitions(void) {
    Config c;
    legacy_defaults(&c);
    Policy p = {0};
    for (unsigned i = 0; i < 30; i++) policy_step(&p, &c, sample(45, .1));
    check(p.mode == BALANCED && !p.emergency);
    policy_step(&p, &c, sample(45, .6));
    check(p.mode == BALANCED);
    for (unsigned i = 0; i < 20; i++) policy_step(&p, &c, sample(45, .6));
    check(p.mode == PERFORMANCE);
    for (unsigned i = 0; i < 20; i++) policy_step(&p, &c, sample(55, .95));
    check(p.mode == EXTREME);
    for (unsigned i = 0; i < 100; i++) policy_step(&p, &c, sample(74, .05));
    check(p.mode == EXTREME);
    for (unsigned i = 0; i < 20; i++) policy_step(&p, &c, sample(50, .05));
    check(p.mode == EXTREME);
    for (unsigned i = 0; i < 100; i++) policy_step(&p, &c, sample(50, .05));
    check(p.mode == BALANCED);
    p = (Policy){0};
    Sample gpu = sample(45, .05);
    gpu.gpu = .95;
    for (unsigned i = 0; i < 15; i++) policy_step(&p, &c, gpu);
    check(p.mode == BALANCED);
    p = (Policy){0};
    gpu.temperature = 56;
    for (unsigned i = 0; i < 5; i++) policy_step(&p, &c, gpu);
    check(p.mode == EXTREME);
    check(p.gpu_active);
    gpu.temperature = 54;
    policy_step(&p, &c, gpu);
    check(p.gpu_active);
    gpu.temperature = 52;
    policy_step(&p, &c, gpu);
    check(!p.gpu_active);
    p = (Policy){0};
    policy_step(&p, &c, sample(66, .05));
    check(p.mode == PERFORMANCE);
    policy_step(&p, &c, sample(78, .05));
    check(p.mode == EXTREME);
    double held = p.fraction;
    policy_step(&p, &c, sample(77.5, .05));
    check(p.fraction >= held - c.ramp_down * 2 - 1e-12);
    Sample wake = sample(45, .01);
    wake.elapsed = 3600;
    policy_step(&p, &c, wake);
    check(p.mode == EXTREME && p.downgrade_seconds <= c.interval);
}

static void idle_noise(void) {
    Config c;
    legacy_defaults(&c);
    Policy p = {0};
    for (unsigned i = 0; i < 20; i++) policy_step(&p, &c, sample(55, .95));
    check(p.mode == EXTREME);
    for (unsigned i = 0; i < 130; i++)
        policy_step(&p, &c, sample(50 + ((i & 1) ? 1.2 : -1.2), .05));
    check(p.mode == BALANCED);
}

static void emergencies(void) {
    Config c;
    legacy_defaults(&c);
    Policy p = {0};
    check(policy_step(&p, &c, sample(85, .01)) == 1 && p.emergency);
    for (unsigned i = 0; i < 10; i++) policy_step(&p, &c, sample(65, .01));
    check(p.emergency && p.fraction == 1);
    policy_step(&p, &c, sample(84, .01));
    check(p.emergency && p.recovery_seconds == 0);
    for (unsigned i = 0; i < 15; i++) policy_step(&p, &c, sample(65, .01));
    check(!p.emergency && p.mode == EXTREME);
    Sample fault = sample(50, .01);
    fault.sensors_valid = false;
    check(policy_step(&p, &c, fault) == 1 && p.emergency);
    p = (Policy){0};
    fault = sample(50, .01);
    fault.die_temperature = 95;
    check(policy_step(&p, &c, fault) == 1 && p.emergency);
    fault = sample(NAN, .01);
    check(policy_step(&p, &c, fault) == 1);
    fault = sample(0, .01);
    check(policy_step(&p, &c, fault) == 1);
    p = (Policy){0};
    for (unsigned i = 0; i < 100; i++) {
        double before = p.fraction;
        double after = policy_step(&p, &c, sample(60, .6));
        check(after - before <= c.ramp_up * 2 + 1e-12);
        check(before - after <= c.ramp_down * 2 + 1e-12);
    }
}

static void encoding(void) {
    uint8_t bytes[32];
    check(smc_fourcc("F0Mn") == 0x46304d6e);
    for (double rpm = 0; rpm < 12000; rpm += .25) {
        check(smc_encode(smc_fourcc("fpe2"), 2, rpm, bytes));
        check(smc_decode(smc_fourcc("fpe2"), 2, bytes) == rpm);
    }
    check(!smc_encode(smc_fourcc("fpe2"), 2, NAN, bytes));
    check(!smc_encode(smc_fourcc("fpe2"), 2, 16384, bytes));
    check(!smc_encode(smc_fourcc("fpe2"), 2, -1, bytes));
    check(!smc_encode(smc_fourcc("ui16"), 2, 1, bytes));
    check(smc_encode(smc_fourcc("ui8 "), 1, 1, bytes) && bytes[0] == 1);
    check(!smc_encode(smc_fourcc("ui8 "), 1, 256, bytes));
    check(!smc_encode(smc_fourcc("ui8 "), 2, 1, bytes));
    check(smc_encode(smc_fourcc("flt "), 4, 5927, bytes));
    check(smc_decode(smc_fourcc("flt "), 4, bytes) == 5927);
    bytes[0] = 0xff; bytes[1] = 0x80;
    check(smc_decode(smc_fourcc("sp78"), 2, bytes) == -.5);
    check(isnan(smc_decode(smc_fourcc("xxxx"), 2, bytes)));
    check(isnan(smc_decode(smc_fourcc("ui32"), 32, bytes)));
}

static void configurations(void) {
    Config c;
    check(config_load_for_model("config/fanpilot.plist", &c, false, "MacBookPro14,3"));
    check(c.curves[0].points[0].temperature == 41);
    check(config_load_for_model("config/fanpilot.plist", &c, false, "MacBookPro16,1"));
    check(c.curves[0].points[0].temperature == 40);
    check(config_load_for_model("config/fanpilot.plist", &c, false, "Unsupported1,1"));
    check(c.curves[0].points[0].temperature == 41);
    char path[] = "/tmp/fanpilot-tests.XXXXXX";
    int fd = mkstemp(path);
    check(fd >= 0);
    close(fd);
    const char *invalid[] = {
        "<plist><array/></plist>",
        "<plist><dict><key>Typo</key><real>2</real></dict></plist>",
        "<plist><dict><key>Interval</key><real>0</real></dict></plist>",
        "<plist><dict><key>Interval</key><string>2</string></dict></plist>",
        "<plist><dict><key>DGPUMinimumFraction</key><real>1.1</real></dict></plist>",
        "<plist><dict><key>DGPUHoldSeconds</key><real>-1</real></dict></plist>",
        "<plist><dict><key>DGPUHoldSeconds</key><true/></dict></plist>",
        "<plist><dict><key>WorkloadLoad</key><real>0.1</real></dict></plist>",
        "<plist><dict><key>WorkloadMinimumFraction</key><real>1.1</real></dict></plist>",
        "<plist><dict><key>WorkloadHoldSeconds</key><real>0</real></dict></plist>",
        "<plist><dict><key>WorkloadLoad</key><true/></dict></plist>",
        "<plist><dict><key>Curves</key><array/></dict></plist>",
        "<plist><dict><key>Curves</key><array><string>x</string><array/><array/></array></dict></plist>",
        "not a plist"
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); i++) {
        FILE *file = fopen(path, "w");
        check(file != NULL);
        fputs(invalid[i], file);
        fclose(file);
        check(!config_load(path, &c, false));
    }
    CFMutableDictionaryRef dict = CFDictionaryCreateMutable(NULL, 0,
                        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    check(plist_write(path, dict, 0600));
    check(config_load(path, &c, false));
    check(c.dgpu_minimum_fraction == .51 && c.dgpu_hold_seconds == 90);
    check(c.workload_load == .6 && c.workload_minimum_fraction == .65 &&
          c.workload_hold_seconds == 30);
    double floor = .6, hold = 30;
    CFNumberRef floor_value = CFNumberCreate(NULL, kCFNumberDoubleType, &floor);
    CFNumberRef hold_value = CFNumberCreate(NULL, kCFNumberDoubleType, &hold);
    CFDictionarySetValue(dict, CFSTR("DGPUMinimumFraction"), floor_value);
    CFDictionarySetValue(dict, CFSTR("DGPUHoldSeconds"), hold_value);
    CFDictionarySetValue(dict, CFSTR("WorkloadLoad"), floor_value);
    CFDictionarySetValue(dict, CFSTR("WorkloadMinimumFraction"), floor_value);
    CFDictionarySetValue(dict, CFSTR("WorkloadHoldSeconds"), hold_value);
    check(plist_write(path, dict, 0600));
    check(config_load(path, &c, false));
    check(c.dgpu_minimum_fraction == .6 && c.dgpu_hold_seconds == 30);
    check(c.workload_load == .6 && c.workload_minimum_fraction == .6 &&
          c.workload_hold_seconds == 30);
    CFRelease(floor_value);
    CFRelease(hold_value);
    struct stat st;
    check(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600);
    chmod(path, 0666);
    check(!config_load(path, &c, true));
    unlink(path);
    check(symlink("config/fanpilot.plist", path) == 0);
    check(!config_load(path, &c, false));
    unlink(path);
    CFRelease(dict);
}

static void dgpu_cooling(void) {
    Config c;
    legacy_defaults(&c);
    Policy p = {0};
    Sample s = sample(40, .05);
    for (unsigned i = 0; i < 10; i++) policy_step(&p, &c, s);
    check(p.fraction == 0);
    s.dgpu_state_known = s.dgpu_active = true;
    for (unsigned i = 0; i < 3; i++) policy_step(&p, &c, s);
    check(p.mode == BALANCED && p.fraction == .51);
    check(fan_target(p.fraction, 2160, 5927) == 3023);
    check(fan_target(p.fraction, 2000, 5489) == 2799);
    s.dgpu_active = false;
    for (unsigned i = 0; i < 44; i++) policy_step(&p, &c, s);
    check(p.fraction == .51);
    policy_step(&p, &c, s);
    check(p.fraction < .51 && p.fraction >= .51 - c.ramp_down * 2);
    for (unsigned i = 0; i < 20; i++) policy_step(&p, &c, s);
    check(p.fraction == 0);
    s.dgpu_active = true;
    s.dgpu_state_known = false;
    policy_step(&p, &c, s);
    check(p.fraction == 0);
    s.dgpu_state_known = true;
    s.temperature = 78;
    for (unsigned i = 0; i < 10; i++) policy_step(&p, &c, s);
    check(p.fraction > .51 && p.mode == EXTREME);
    s.sensors_valid = false;
    check(policy_step(&p, &c, s) == 1 && p.emergency);
    p = (Policy){0};
    s = sample(40, .05);
    s.dgpu_state_known = s.dgpu_active = true;
    for (unsigned i = 0; i < 3; i++) policy_step(&p, &c, s);
    s.dgpu_active = false;
    s.elapsed = 3600;
    policy_step(&p, &c, s);
    check(p.dgpu_seconds == 0 && p.fraction < .51);
    c.dgpu_minimum_fraction = 0;
    p = (Policy){0};
    s.elapsed = 2;
    s.dgpu_active = true;
    for (unsigned i = 0; i < 3; i++) policy_step(&p, &c, s);
    check(p.fraction == 0);
    c.dgpu_minimum_fraction = NAN;
    check(!config_valid(&c));
    legacy_defaults(&c);
    c.dgpu_minimum_fraction = 1.01;
    check(!config_valid(&c));
    legacy_defaults(&c);
    c.dgpu_hold_seconds = -1;
    check(!config_valid(&c));
}

static void workload_cooling(void) {
    Config c;
    legacy_defaults(&c);
    Policy p = {0};
    Sample s = sample(40, .05);
    for (unsigned i = 0; i < 20; i++) policy_step(&p, &c, s);
    check(p.fraction == 0);
    s.cpu = .9;
    for (unsigned i = 0; i < 3; i++) policy_step(&p, &c, s);
    check(p.fraction == 0 && p.workload_hold == 0);
    s.cpu = .05;
    for (unsigned i = 0; i < 20; i++) policy_step(&p, &c, s);
    check(p.fraction == 0 && p.workload_seconds == 0);
    s.cpu = .65;
    for (unsigned i = 0; i < 7; i++) policy_step(&p, &c, s);
    check(p.fraction == .65 && p.workload_hold == 30);
    check(fan_target(p.fraction, 2160, 5927) == 3853);
    check(fan_target(p.fraction, 2000, 5489) == 3568);
    s.cpu = .05;
    for (unsigned i = 0; i < 14; i++) policy_step(&p, &c, s);
    check(p.fraction == .65 && p.workload_hold == 2);
    s.cpu = .5;
    policy_step(&p, &c, s);
    check(p.fraction == .65 && p.workload_hold == 30);
    s.cpu = .05;
    for (unsigned i = 0; i < 15; i++) policy_step(&p, &c, s);
    check(p.workload_hold == 0 && p.fraction < .65);
    check(p.fraction >= .65 - c.ramp_down * s.elapsed);
    for (unsigned i = 0; i < 100; i++) policy_step(&p, &c, s);
    check(p.fraction == 0);
    s.cpu = .5;
    for (unsigned i = 0; i < 20; i++) policy_step(&p, &c, s);
    check(p.fraction == 0 && p.workload_hold == 0);
    p = (Policy){0};
    s.cpu = .05;
    s.gpu = .95;
    for (unsigned i = 0; i < 10; i++) policy_step(&p, &c, s);
    check(p.fraction == 0 && p.workload_hold == 0);
    s.dgpu_state_known = s.dgpu_active = true;
    for (unsigned i = 0; i < 7; i++) policy_step(&p, &c, s);
    check(p.fraction == .65 && p.workload_hold == 30);
    Sample hot = s;
    hot.temperature = 78;
    for (unsigned i = 0; i < 10; i++) policy_step(&p, &c, hot);
    check(p.fraction > .65);
    s.elapsed = 3600;
    policy_step(&p, &c, s);
    check(p.workload_hold == 0 && p.workload_seconds == c.interval);
    s.elapsed = 2;
    s.sensors_valid = false;
    check(policy_step(&p, &c, s) == 1 && p.emergency);
    legacy_defaults(&c);
    c.workload_minimum_fraction = 0;
    p = (Policy){0};
    s = sample(40, .65);
    for (unsigned i = 0; i < 15; i++) policy_step(&p, &c, s);
    check(p.fraction == 0);
    c.workload_load = NAN;
    check(!config_valid(&c));
    legacy_defaults(&c);
    c.workload_minimum_fraction = INFINITY;
    check(!config_valid(&c));
    legacy_defaults(&c);
    c.workload_hold_seconds = NAN;
    check(!config_valid(&c));
}

static void die_cooling(void) {
    Config c;
    legacy_defaults(&c);
    Policy p = {0};
    Sample s = sample(40, .05);
    for (unsigned i = 0; i < 10; i++) policy_step(&p, &c, s);
    check(p.fraction == 0);
    s.die_temperature = 85;
    for (unsigned i = 0; i < 5; i++) policy_step(&p, &c, s);
    check(p.fraction == .75 && !p.emergency);
    s.die_temperature = 65;
    double before = p.fraction;
    policy_step(&p, &c, s);
    check(p.fraction < before && p.fraction >= before - c.ramp_down * s.elapsed);
    s.die_temperature = 95;
    check(policy_step(&p, &c, s) == 1 && p.emergency);
}

static void power_gating(void) {
    PowerState full = {.capabilities = 0x0f, .lid_closed = 0, .lid_sleeps = 1};
    check(power_state_allows_control(&full));
    PowerState dark = full;
    dark.capabilities = 0x09;
    check(!power_state_allows_control(&dark));
    PowerState closed = full;
    closed.lid_closed = 1;
    check(!power_state_allows_control(&closed));
    PowerState clamshell_external = closed;
    clamshell_external.lid_sleeps = 0;
    check(power_state_allows_control(&clamshell_external));
    PowerState desktop = full;
    desktop.lid_closed = -1;
    desktop.lid_sleeps = -1;
    check(power_state_allows_control(&desktop));
    PowerState unknown = {.capabilities = -1, .lid_closed = -1, .lid_sleeps = -1};
    check(power_state_allows_control(&unknown));
    check(!power_wake_ready(false, 29, &full));
    check(power_wake_ready(true, 1, &full));
    check(!power_wake_ready(true, 1, &dark));
    check(!power_wake_ready(false, 31, &closed));
    check(power_wake_ready(false, 31, &full));
}

static void model_profiles(void) {
    Config legacy, modern, unknown, host;
    legacy_defaults(&legacy);
    config_defaults_for_model(&modern, "MacBookPro16,1");
    config_defaults_for_model(&unknown, "FutureMac1,1");
    config_defaults(&host);
    check(config_valid(&legacy) && config_valid(&modern) &&
          config_valid(&unknown) && config_valid(&host));
    for (unsigned k = 0; k < 3; k++) {
        for (double t = 40; t <= 80; t += 5)
            check(curve_value(&modern.curves[k], t) >=
                  curve_value(&legacy.curves[k], t));
        check(curve_value(&modern.curves[k], 60) >
              curve_value(&legacy.curves[k], 60));
    }
    check(unknown.curves[0].points[0].temperature == legacy.curves[0].points[0].temperature &&
          unknown.curves[0].points[0].fraction == legacy.curves[0].points[0].fraction);
}

int main(void) {
    power_gating();
    model_profiles();
    curves();
    transitions();
    idle_noise();
    emergencies();
    encoding();
    configurations();
    dgpu_cooling();
    workload_cooling();
    die_cooling();
    printf("%u checks passed.\n", checks);
    return 0;
}
