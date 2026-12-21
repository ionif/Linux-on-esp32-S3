// battery - the PaperS3's battery: percent, millivolts, charging (../common/battery.h). Root only.
//   battery         e.g. "87% 4040 mV charging"
//   battery -r      also the raw ADC count (for calibrating BAT_MV_PER_COUNT)
#include <stdio.h>
#include <string.h>
#include "../common/battery.h"
int main(int argc, char** argv) {
    int raw = getenv("BATTERY_FAKE_MV") ? 0 : bat_adc_raw();
    if (raw < 0) { perror("battery: /dev/mem"); return 1; }
    int mv = bat_mv(), ch = bat_charging();
    printf("%d%% %d mV%s", bat_percent_of(mv), mv, ch == 1 ? " charging" : ch == 0 ? "" : " (charging unknown)");
    if (argc > 1 && !strcmp(argv[1], "-r")) printf("  raw %d", raw);
    putchar('\n');
    return 0;
}
