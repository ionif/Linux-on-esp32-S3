// battery.h - the PaperS3's battery from Linux: voltage and charging.
//
// The board measures the battery through a 1:2 divider on GPIO3 (ADC1 channel 2) and shows its
// charger's status on GPIO4 (low while charging), as M5Stack's M5Unified reads them. Linux has no
// ADC driver for the ESP32-S3, and driving the ADC directly from Linux read full scale: the ADC needs
// the per-chip calibration ESP-IDF loads from eFuse over the internal I2C bus (ROM code). So core 0
// (ESP-IDF, paperboard/linux/pb_console.c: bat_measure) measures every 30 s with ESP-IDF's driver and
// calibration and leaves a record in RTC memory; this finds the record by its magic through /dev/mem.
// Root only. 3300..4150 mV map to 0..100 % as M5Unified does.
#ifndef PAPERBOARD_BATTERY_H
#define PAPERBOARD_BATTERY_H
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#define BAT_MAGIC 0x56424250u   // "PBBV"
struct bat_record { uint32_t magic, seq, mv, raw, charging, cal; };   // as PbBattery in pb_console.c

// The record (1 found, 0 not there yet, -1 /dev/mem not open to us). BATTERY_FAKE_MV / _CHARGING: testing.
static int bat_read(struct bat_record* out) {
    if (getenv("BATTERY_FAKE_MV")) {
        out->magic = BAT_MAGIC; out->seq = 1; out->mv = (uint32_t)atoi(getenv("BATTERY_FAKE_MV")); out->raw = 0; out->cal = 1;
        out->charging = getenv("BATTERY_FAKE_CHARGING") ? (uint32_t)atoi(getenv("BATTERY_FAKE_CHARGING")) : 0;
        return 1;
    }
    static const uint32_t regions[2] = { 0x50000000u, 0x600FE000u };   // RTC slow memory, RTC fast memory: 8 KB each
    int fd = open("/dev/mem", O_RDONLY | O_SYNC);
    if (fd < 0) return -1;
    int found = 0;
    for (int r = 0; r < 2 && !found; ++r) {
        void* p = mmap(NULL, 8192, PROT_READ, MAP_SHARED, fd, (off_t)regions[r]);
        if (p == MAP_FAILED) continue;
        const volatile uint32_t* w = (const volatile uint32_t*)p;
        for (int i = 0; i + 6 <= 8192 / 4; ++i)
            if (w[i] == BAT_MAGIC && w[i + 2] > 0 && w[i + 2] < 10000 && w[i + 3] < 4096 && w[i + 4] <= 1) {
                out->magic = w[i]; out->seq = w[i + 1]; out->mv = w[i + 2]; out->raw = w[i + 3]; out->charging = w[i + 4]; out->cal = w[i + 5];
                found = 1; break;
            }
        munmap(p, 8192);
    }
    close(fd);
    return found;
}
// Battery millivolts, -1 unknown.
__attribute__((unused)) static int bat_mv(void) { struct bat_record b; return bat_read(&b) == 1 ? (int)b.mv : -1; }
// 0..100 as M5Unified does (3300 mV empty, 4150 mV full), -1 unknown.
__attribute__((unused)) static int bat_percent_of(int mv) {
    if (mv < 0) return -1;
    int p = (mv - 3300) * 100 / (4150 - 3350);
    return p < 0 ? 0 : p > 100 ? 100 : p;
}
// 1 charging, 0 not, -1 unknown.
__attribute__((unused)) static int bat_charging(void) { struct bat_record b; return bat_read(&b) == 1 ? (int)b.charging : -1; }
#endif
