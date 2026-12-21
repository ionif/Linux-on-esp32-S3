// battery.h - the PaperS3's battery from Linux: voltage and charging, without a kernel driver.
//
// The board measures the battery through a 1:2 divider on GPIO3, ADC1 channel 2, and its charger's
// status on GPIO4 (low while charging); M5Stack's M5Unified reads them the same way (Power_Class,
// board_M5PaperS3: ADC1_GPIO3_CHANNEL, ratio 2.0, 12 dB; CHG_STAT_PIN GPIO4) and maps 3300..4150 mV
// to 0..100 %. Linux has no ADC driver for the ESP32-S3, so this drives the SAR ADC's RTC controller
// directly through /dev/mem (the sequence of ESP-IDF's adc_oneshot for the ESP32-S3: clock on, power
// forced on, ADC1 to the RTC controller under software, the channel's attenuation, start, wait for
// done, read). Root only. ESP-IDF also loads a per-chip calibration from eFuse; this does not, so
// BAT_MV_PER_COUNT (and BAT_MV_OFFSET) are measured on a board against a meter or a full charge.
#ifndef PAPERBOARD_BATTERY_H
#define PAPERBOARD_BATTERY_H
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define BAT_RTC_PAGE 0x60008000u        // RTCIO (0x...8400) and SENS (0x...8800)
#define BAT_SENS(o) (0x800u + (o))
#define BAT_SAR_MEAS1_CTRL2 BAT_SENS(0x0C)   // data 15:0, done 16, start 17, start_force 18, en_pad 30:19, en_pad_force 31
#define BAT_SAR_MEAS1_MUX BAT_SENS(0x10)     // bit 31: digital controller (0: RTC)
#define BAT_SAR_ATTEN1 BAT_SENS(0x14)        // 2 bits a channel
#define BAT_SAR_POWER_XPD BAT_SENS(0x3C)     // force_xpd_sar 30:29 (3: on)
#define BAT_SAR_SLAVE_ADDR1 BAT_SENS(0x40)   // meas_status 29:22
#define BAT_SAR_CLK_GATE BAT_SENS(0x104)     // saradc_clk_en 30
#define BAT_GPIO_PAGE 0x60004000u
#define BAT_GPIO_IN 0x3C                     // GPIO_IN_REG: pins 0..31
#define BAT_IOMUX_PAGE 0x60009000u
#define BAT_IOMUX_GPIO4 0x14                 // fun_ie 9, mcu_sel 14:12
#define BAT_CHANNEL 2                        // GPIO3 = ADC1 channel 2
#ifndef BAT_MV_PER_COUNT
#define BAT_MV_PER_COUNT 0.75f               // at the pin; 12 dB spans about 0..3100 mV in 4096 counts
#endif
#ifndef BAT_MV_OFFSET
#define BAT_MV_OFFSET 0.0f
#endif

static volatile uint32_t* bat_map(int fd, uint32_t page) {
    void* p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)page);
    return p == MAP_FAILED ? NULL : (volatile uint32_t*)p;
}
#define BAT_REG(base, off) (*(volatile uint32_t*)((volatile char*)(base) + (off)))

// One ADC count (0..4095), -1 if /dev/mem is not open to us.
static int bat_adc_raw(void) {
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) return -1;
    volatile uint32_t* r = bat_map(fd, BAT_RTC_PAGE);
    if (!r) { close(fd); return -1; }
    BAT_REG(r, BAT_SAR_CLK_GATE) |= 1u << 30;
    BAT_REG(r, BAT_SAR_POWER_XPD) = (BAT_REG(r, BAT_SAR_POWER_XPD) & ~(3u << 29)) | (3u << 29);
    BAT_REG(r, BAT_SAR_MEAS1_MUX) &= ~(1u << 31);
    BAT_REG(r, BAT_SAR_ATTEN1) = (BAT_REG(r, BAT_SAR_ATTEN1) & ~(3u << (BAT_CHANNEL * 2))) | (3u << (BAT_CHANNEL * 2));
    uint32_t c = BAT_REG(r, BAT_SAR_MEAS1_CTRL2);
    c &= ~(0xfffu << 19); c |= (1u << BAT_CHANNEL) << 19;
    c |= (1u << 18) | (1u << 31);   // software starts it and picks the pad
    BAT_REG(r, BAT_SAR_MEAS1_CTRL2) = c;
    int sum = 0, n = 0;
    for (int k = 0; k < 8; ++k) {   // the mean of 8
        for (int w = 0; w < 10000 && (BAT_REG(r, BAT_SAR_SLAVE_ADDR1) >> 22 & 0xff); ++w) {}
        BAT_REG(r, BAT_SAR_MEAS1_CTRL2) &= ~(1u << 17);
        BAT_REG(r, BAT_SAR_MEAS1_CTRL2) |= 1u << 17;
        int w = 0;
        while (!(BAT_REG(r, BAT_SAR_MEAS1_CTRL2) & (1u << 16)) && ++w < 100000) {}
        if (w >= 100000) continue;
        sum += (int)(BAT_REG(r, BAT_SAR_MEAS1_CTRL2) & 0xfff); ++n;
    }
    BAT_REG(r, BAT_SAR_MEAS1_CTRL2) &= ~(0xfffu << 19);
    munmap((void*)r, 4096); close(fd);
    return n ? sum / n : -1;
}
// Battery millivolts (the divider undone), -1 if it cannot be read. BATTERY_FAKE_MV: testing.
static int bat_mv(void) {
    const char* f = getenv("BATTERY_FAKE_MV");
    if (f) return atoi(f);
    int raw = bat_adc_raw();
    if (raw < 0) return -1;
    return (int)((raw * BAT_MV_PER_COUNT + BAT_MV_OFFSET) * 2.0f + 0.5f);
}
// 0..100 as M5Unified does (3300 mV empty, 4150 mV full), -1 unknown.
static int bat_percent_of(int mv) {
    if (mv < 0) return -1;
    int p = (mv - 3300) * 100 / (4150 - 3350);
    return p < 0 ? 0 : p > 100 ? 100 : p;
}
// 1 charging, 0 not, -1 unknown (GPIO4 low = charging). BATTERY_FAKE_CHARGING: testing.
static int bat_charging(void) {
    const char* f = getenv("BATTERY_FAKE_CHARGING");
    if (f) return atoi(f);
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) return -1;
    volatile uint32_t* m = bat_map(fd, BAT_IOMUX_PAGE), * g = bat_map(fd, BAT_GPIO_PAGE);
    int st = -1;
    if (m && g) {
        uint32_t v = BAT_REG(m, BAT_IOMUX_GPIO4);
        if (!(v & (1u << 9)) || (v >> 12 & 7) != 1) BAT_REG(m, BAT_IOMUX_GPIO4) = (v & ~(7u << 12)) | (1u << 12) | (1u << 9);   // GPIO, input on
        st = !(BAT_REG(g, BAT_GPIO_IN) >> 4 & 1);
    }
    if (m) munmap((void*)m, 4096);
    if (g) munmap((void*)g, 4096);
    close(fd);
    return st;
}
#endif
