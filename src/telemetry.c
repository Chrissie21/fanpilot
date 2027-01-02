#include "telemetry.h"
#include <CoreFoundation/CoreFoundation.h>
#include <libproc.h>
#include <mach/host_info.h>
#include <mach/mach_host.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

double monotonic_seconds(void) {
    static mach_timebase_info_data_t scale;
    if (!scale.denom) mach_timebase_info(&scale);
    return (double)mach_continuous_time() * scale.numer / scale.denom / 1e9;
}

static bool discover_temperature(Smc *smc, const char *const *names, size_t count,
                                 SmcKey *key) {
    for (size_t i = 0; i < count; i++) {
        double value;
        if (smc_key(smc, names[i], key) && smc_read(smc, key, &value) &&
            value >= 5 && value <= 125) return true;
    }
    memset(key, 0, sizeof(*key));
    return false;
}

bool hardware_model(char *model, size_t size) {
    if (!model || !size) return false;
    size_t length = size;
    if (sysctlbyname("hw.model", model, &length, NULL, 0) || !length) return false;
    model[size - 1] = '\0';
    return model[0] != '\0';
}

bool hardware_open(Hardware *h) {
    memset(h, 0, sizeof(*h));
    if (!hardware_model(h->model, sizeof(h->model))) return false;
    if (!smc_open(&h->smc)) return false;
    SmcKey count_key;
    double count;
    if (!smc_key(&h->smc, "FNum", &count_key) ||
        !smc_read(&h->smc, &count_key, &count) || count < 1 ||
        count > MAX_FANS || count != floor(count)) goto fail;
    h->fan_count = (size_t)count;
    bool legacy = smc_key(&h->smc, "FS! ", &h->forced_key);
    h->has_forced = legacy;
    for (size_t i = 0; i < h->fan_count; i++) {
        Fan *f = &h->fans[i];
        char key[5] = "F0Mn";
        key[1] = (char)('0' + i);
        if (!smc_key(&h->smc, key, &f->minimum_key) ||
            (legacy && !(f->minimum_key.attributes & 0x40)) ||
            !smc_read(&h->smc, &f->minimum_key, &f->minimum)) goto fail;
        memcpy(key + 2, "Mx", 2);
        if (!smc_key(&h->smc, key, &f->maximum_key) ||
            !smc_read(&h->smc, &f->maximum_key, &f->maximum)) goto fail;
        memcpy(key + 2, "Ac", 2);
        if (!smc_key(&h->smc, key, &f->actual_key) ||
            !smc_read(&h->smc, &f->actual_key, &f->actual)) goto fail;
        if (f->minimum < 1000 || f->minimum > f->maximum || f->maximum > 12000 ||
            (f->minimum_key.type != smc_fourcc("fpe2") &&
             f->minimum_key.type != smc_fourcc("flt "))) goto fail;
        if (!legacy) {
            char mode_name[5] = "F0Md", target_name[5] = "F0Tg";
            mode_name[1] = target_name[1] = (char)('0' + i);
            uint8_t encoded[32];
            double mode;
            if (!smc_key(&h->smc, mode_name, &f->mode_key) ||
                f->mode_key.type != smc_fourcc("ui8 ") || f->mode_key.size != 1 ||
                !(f->mode_key.attributes & 0x40) ||
                !smc_key(&h->smc, target_name, &f->target_key) ||
                !(f->target_key.attributes & 0x40) ||
                !smc_encode(f->target_key.type, f->target_key.size, f->minimum, encoded) ||
                !smc_read(&h->smc, &f->mode_key, &mode)) goto fail;
        }
        f->applied = NAN;
    }
    const char *const cpu[] = {"TC0P", "TCXC", "TC0F", "TC0E", "TC0D"};
    const char *const die[] = {"TCXC", "TC0F", "TC0E", "TC0D", "TC0P"};
    const char *const gpu[] = {"TG0P", "TG0D", "TG0F", "TG0T"};
    const char *const gpu_die[] = {"TG0D", "TG0F", "TG0T", "TG0P"};
    if (!discover_temperature(&h->smc, cpu, 5, &h->cpu_key) ||
        !discover_temperature(&h->smc, die, 5, &h->die_key)) goto fail;
    h->has_gpu = discover_temperature(&h->smc, gpu, 4, &h->gpu_key);
    h->has_gpu_die = discover_temperature(&h->smc, gpu_die, 4, &h->gpu_die_key);
    h->has_forced = legacy;
    h->mux = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleMuxControl"));
    h->host = mach_host_self();
    return true;
fail:
    hardware_close(h);
    return false;
}

void hardware_close(Hardware *h) {
    for (size_t i = 0; i < h->gpu_count; i++) IOObjectRelease(h->gpus[i]);
    if (h->mux) IOObjectRelease(h->mux);
    h->mux = 0;
    if (h->host) mach_port_deallocate(mach_task_self(), h->host);
    smc_close(&h->smc);
    h->gpu_count = 0;
    h->host = 0;
}

static double cpu_usage(Hardware *h) {
    host_cpu_load_info_data_t info;
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    if (host_statistics(h->host, HOST_CPU_LOAD_INFO, (host_info_t)&info, &count) != KERN_SUCCESS)
        return NAN;
    uint64_t total = 0, idle = 0;
    for (unsigned i = 0; i < 4; i++) {
        uint32_t difference = info.cpu_ticks[i] - h->ticks[i];
        total += difference;
        if (i == CPU_STATE_IDLE) idle = difference;
        h->ticks[i] = info.cpu_ticks[i];
    }
    if (!h->ticks_valid) { h->ticks_valid = true; return NAN; }
    return total ? (double)(total - idle) / (double)total : 0;
}

static void refresh_gpus(Hardware *h, double now) {
    for (size_t i = 0; i < h->gpu_count; i++) IOObjectRelease(h->gpus[i]);
    h->gpu_count = 0;
    io_iterator_t iterator = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"),
                                    &iterator) == KERN_SUCCESS) {
        io_service_t service;
        while ((service = IOIteratorNext(iterator))) {
            if (h->gpu_count < MAX_GPUS) {
                size_t i = h->gpu_count++;
                h->gpus[i] = service;
                CFTypeRef vendor = IORegistryEntrySearchCFProperty(service, kIOServicePlane,
                    CFSTR("vendor-id"), NULL, kIORegistryIterateRecursively | kIORegistryIterateParents);
                h->gpu_discrete[i] = false;
                if (vendor && CFGetTypeID(vendor) == CFDataGetTypeID() && CFDataGetLength(vendor) >= 2) {
                    const UInt8 *bytes = CFDataGetBytePtr(vendor);
                    unsigned id = (unsigned)bytes[0] | (unsigned)bytes[1] << 8;
                    h->gpu_discrete[i] = id == 0x1002 || id == 0x10de;
                }
                if (vendor) CFRelease(vendor);
            }
            else IOObjectRelease(service);
        }
        IOObjectRelease(iterator);
    }
    h->gpu_refresh = now + 60;
}

static bool dgpu_state(CFTypeRef active, bool *known) {
    *known = active && CFGetTypeID(active) == CFStringGetTypeID() &&
        (CFEqual(active, CFSTR("GFX0")) || CFEqual(active, CFSTR("IGPU")));
    return *known && CFEqual(active, CFSTR("GFX0"));
}

static double gpu_utilization(CFTypeRef stats) {
    if (!stats || CFGetTypeID(stats) != CFDictionaryGetTypeID()) return NAN;
    const CFStringRef keys[] = {CFSTR("Device Utilization %"),
        CFSTR("Device Utilization % at cur p-state"), CFSTR("GPU Activity(%)")};
    for (size_t k = 0; k < sizeof(keys) / sizeof(*keys); k++) {
        CFTypeRef item = CFDictionaryGetValue(stats, keys[k]);
        double value;
        if (item && CFGetTypeID(item) == CFNumberGetTypeID() &&
            CFNumberGetValue(item, kCFNumberDoubleType, &value) &&
            isfinite(value) && value >= 0 && value <= 100) return value / 100;
    }
    return NAN;
}

static double gpu_usage(Hardware *h, Sample *s, double now) {
    CFTypeRef active = h->mux ? IORegistryEntryCreateCFProperty(h->mux,
        CFSTR("ActiveGPU"), NULL, 0) : NULL;
    s->dgpu_active = dgpu_state(active, &s->dgpu_state_known);
    if (active) CFRelease(active);
    if (now >= h->gpu_refresh) refresh_gpus(h, now);
    double highest = NAN;
    for (size_t i = 0; i < h->gpu_count; i++) {
        if (s->dgpu_state_known && h->gpu_discrete[i] != s->dgpu_active) continue;
        CFTypeRef stats = IORegistryEntryCreateCFProperty(h->gpus[i],
                                CFSTR("PerformanceStatistics"), NULL, 0);
        double value = gpu_utilization(stats);
        if (isfinite(value)) highest = isnan(highest) ? value : fmax(highest, value);
        if (stats) CFRelease(stats);
    }
    return highest;
}

static bool temperature(Hardware *h, SmcKey *key, double *value) {
    return smc_read(&h->smc, key, value) && *value >= 5 && *value <= 125;
}

bool hardware_sample(Hardware *h, Sample *s, double now) {
    double cpu = NAN, gpu = NAN, die = NAN, gpu_die = NAN;
    bool ok = temperature(h, &h->cpu_key, &cpu) && temperature(h, &h->die_key, &die);
    if (h->has_gpu) ok = temperature(h, &h->gpu_key, &gpu) && ok;
    if (h->has_gpu_die) ok = temperature(h, &h->gpu_die_key, &gpu_die) && ok;
    s->temperature = fmax(cpu, gpu);
    s->die_temperature = fmax(die, gpu_die);
    s->sensors_valid = ok;
    s->cpu = cpu_usage(h);
    s->gpu = gpu_usage(h, s, now);
    return ok;
}

static void pause_ms(unsigned milliseconds) {
    struct timespec wait = {.tv_sec = 0, .tv_nsec = (long)milliseconds * 1000000};
    nanosleep(&wait, NULL);
}

static bool read_until(Smc *smc, const SmcKey *key, double expected, double tolerance,
                       double *actual, double timeout) {
    double deadline = monotonic_seconds() + timeout;
    for (;;) {
        double value;
        if (smc_read(smc, key, &value)) {
            if (actual) *actual = value;
            if (fabs(value - expected) <= tolerance) return true;
        }
        if (monotonic_seconds() >= deadline) return false;
        pause_ms(10);
    }
}

bool hardware_automatic(Hardware *h) {
    if (h->has_forced) {
        double forced;
        return smc_read(&h->smc, &h->forced_key, &forced) && forced == 0;
    }
    for (size_t i = 0; i < h->fan_count; i++) {
        double mode;
        if (!smc_read(&h->smc, &h->fans[i].mode_key, &mode) || mode != 0) return false;
    }
    return h->fan_count > 0;
}

bool hardware_apply(Hardware *h, const double *targets, bool force) {
    for (size_t i = 0; i < h->fan_count; i++)
        if (!isfinite(targets[i]) || targets[i] < h->fans[i].minimum ||
            targets[i] > h->fans[i].maximum) return false;
    if (!h->has_forced) {
        bool mode_written[MAX_FANS] = {false}, target_written[MAX_FANS] = {false};
        for (size_t i = 0; i < h->fan_count; i++) {
            Fan *f = &h->fans[i];
            double mode;
            if (!smc_read(&h->smc, &f->mode_key, &mode)) return false;
            if (mode != 1) {
                if (!smc_write(&h->smc, &f->mode_key, 1)) return false;
                mode_written[i] = true;
            }
        }
        for (size_t i = 0; i < h->fan_count; i++) {
            if (!mode_written[i]) continue;
            double mode;
            if (!read_until(&h->smc, &h->fans[i].mode_key, 1, 0, &mode, 2)) return false;
        }
        for (size_t i = 0; i < h->fan_count; i++) {
            Fan *f = &h->fans[i];
            double requested = targets[i], existing;
            if (!smc_read(&h->smc, &f->target_key, &existing)) return false;
            if (force || fabs(existing - requested) >= 40 ||
                (requested == f->maximum && fabs(existing - requested) > .5) ||
                (requested == f->minimum && fabs(existing - requested) > .5)) {
                if (!smc_write(&h->smc, &f->target_key, requested)) return false;
                if (force) {
                    target_written[i] = true;
                    continue;
                }
                f->applied = requested;
            } else {
                f->applied = existing;
            }
        }
        for (size_t i = 0; i < h->fan_count; i++) {
            if (!target_written[i]) continue;
            double existing;
            if (!read_until(&h->smc, &h->fans[i].target_key, targets[i], 2, &existing, 2))
                return false;
            h->fans[i].applied = existing;
        }
        return true;
    }
    for (size_t i = 0; i < h->fan_count; i++) {
        Fan *f = &h->fans[i];
        double requested = targets[i], existing;
        if (!smc_read(&h->smc, &f->minimum_key, &existing)) return false;
        if (force || fabs(existing - requested) >= 40 ||
            (requested == f->maximum && fabs(existing - requested) > .5) ||
            (requested == f->minimum && fabs(existing - requested) > .5)) {
            if (!smc_write(&h->smc, &f->minimum_key, requested) ||
                !smc_read(&h->smc, &f->minimum_key, &existing) ||
                fabs(existing - requested) > 1) return false;
        }
        f->applied = existing;
    }
    return true;
}

bool hardware_minimum(Hardware *h) {
    double targets[MAX_FANS];
    for (size_t i = 0; i < h->fan_count; i++) targets[i] = h->fans[i].minimum;
    return hardware_apply(h, targets, true);
}

bool hardware_restore(Hardware *h) {
    bool ok = true;
    if (!h->has_forced) {
        bool written[MAX_FANS] = {false};
        for (size_t i = 0; i < h->fan_count; i++) {
            Fan *f = &h->fans[i];
            if (smc_write(&h->smc, &f->mode_key, 0)) written[i] = true;
            else ok = false;
            f->applied = NAN;
        }
        for (size_t i = 0; i < h->fan_count; i++) {
            if (!written[i]) continue;
            double mode;
            if (!read_until(&h->smc, &h->fans[i].mode_key, 0, 0, &mode, 2)) ok = false;
        }
        return ok;
    }
    for (size_t i = 0; i < h->fan_count; i++) {
        Fan *f = &h->fans[i];
        double value;
        if (!smc_write(&h->smc, &f->minimum_key, f->minimum) ||
            !smc_read(&h->smc, &f->minimum_key, &value) ||
            fabs(value - f->minimum) > 1) ok = false;
        f->applied = NAN;
    }
    return ok;
}

bool controller_conflict(char *name, size_t size) {
    pid_t pids[4096];
    int bytes = proc_listpids(PROC_ALL_PIDS, 0, pids, sizeof(pids));
    if (bytes <= 0 || (size_t)bytes >= sizeof(pids)) {
        snprintf(name, size, "process inventory unavailable");
        return true;
    }
    const char *const names[] = {"FanBar", "Macs Fan Control", "smcFanControl", "TG Pro"};
    for (size_t i = 0; i < (size_t)bytes / sizeof(pid_t); i++) {
        if (pids[i] <= 0 || pids[i] == getpid()) continue;
        char path[PROC_PIDPATHINFO_MAXSIZE];
        if (proc_pidpath(pids[i], path, sizeof(path)) <= 0) continue;
        const char *base = strrchr(path, '/');
        base = base ? base + 1 : path;
        for (size_t k = 0; k < sizeof(names) / sizeof(*names); k++)
            if (!strcmp(base, names[k])) { snprintf(name, size, "%s", base); return true; }
    }
    return false;
}
