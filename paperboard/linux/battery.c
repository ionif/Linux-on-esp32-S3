// battery - the PaperS3's battery: percent, millivolts, charging (../common/battery.h; measured by core 0
// every 30 s). Root only.
//   battery         e.g. "87% 4040 mV charging"
//   battery -r      also the raw ADC count, whether eFuse calibration was used, and the update count
#include <stdio.h>
#include <string.h>
#include "../common/battery.h"
int main(int argc, char** argv) {
    struct bat_record b;
    int r = bat_read(&b);
    if (r < 0) { perror("battery: /dev/mem"); return 1; }
    if (!r) { fprintf(stderr, "battery: no reading yet (core 0 measures 2 s after start, then every 30 s)\n"); return 1; }
    printf("%d%% %u mV%s", bat_percent_of((int)b.mv), b.mv, b.charging ? " charging" : "");
    if (argc > 1 && !strcmp(argv[1], "-r")) printf("  raw %u  %s  update %u", b.raw, b.cal ? "calibrated" : "uncalibrated", b.seq);
    putchar('\n');
    return 0;
}
