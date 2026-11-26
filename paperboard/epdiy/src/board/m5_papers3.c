// epdiy board definition for the M5Stack PaperS3 (SKU C139): ESP32-S3R8 + ED047TC1.
//
// Part of the PaperS3 port of Linux-on-esp32-S3. Licensed as the surrounding
// epdiy copy (LGPL-3.0, see ../../LICENSE).
//
// Hardware values (pin map, power/boost sequence and delays) per:
//   - PaperBoyS3 by Wenting Zhang, main/msg/msg.h and msg.c
//     https://gitlab.com/zephray/paperboy (MIT). Facts only; no code copied.
//   - M5Stack PaperS3 documentation and V1.0 schematic
//     https://docs.m5stack.com/en/core/PaperS3
//
// Differences from the epdiy V7 / Paperboard boards:
//   - 8-bit data bus, all control lines on native GPIOs.
//   - No TPS65185 PMIC and no I/O expander: panel power is a GPIO (45) and the
//     high-voltage boost is a GPIO (46). VCOM is fixed in hardware.
//   - Panel XOE and MODE are not connected on the PaperS3, so set_ctrl only
//     records state.
//   - No temperature sensor wired to the panel path; a fixed 20 C is reported.

#include <stdint.h>

#include "epd_board.h"
#include "epdiy.h"

#include "../output_lcd/lcd_driver.h"

#include <driver/gpio.h>
#include <esp_rom_sys.h>
#include <sdkconfig.h>

#ifndef CONFIG_IDF_TARGET_ESP32S3
#error "The M5Stack PaperS3 board definition requires an ESP32-S3 target"
#endif

/* Panel power: logic supply enable, then high-voltage boost enable. */
#define PAPERS3_EPD_PWR_EN GPIO_NUM_45
#define PAPERS3_EPD_BST_EN GPIO_NUM_46

/* Data bus (DB0..DB7). Note the non-sequential order. */
#define D0 GPIO_NUM_6
#define D1 GPIO_NUM_14
#define D2 GPIO_NUM_7
#define D3 GPIO_NUM_12
#define D4 GPIO_NUM_9
#define D5 GPIO_NUM_11
#define D6 GPIO_NUM_8
#define D7 GPIO_NUM_10

/* Source driver (horizontal) */
#define XSTL GPIO_NUM_13 /* start pulse, PaperBoy "SDCE" */
#define XLE GPIO_NUM_15  /* latch enable, PaperBoy "SDLE" */
#define XCL GPIO_NUM_16  /* pixel clock, PaperBoy "SDCK" */

/* Gate driver (vertical) */
#define SPV GPIO_NUM_17 /* gate start pulse, PaperBoy "GDSP" */
#define CKV GPIO_NUM_18 /* gate clock, PaperBoy "GDCK" */

/* Settle time after each power step, as in PaperBoy. */
#define PAPERS3_POWER_STEP_US 100

static lcd_bus_config_t lcd_config = {
    .clock = XCL,
    .ckv = CKV,
    .leh = XLE,
    .start_pulse = XSTL,
    .stv = SPV,
    .data[0] = D0,
    .data[1] = D1,
    .data[2] = D2,
    .data[3] = D3,
    .data[4] = D4,
    .data[5] = D5,
    .data[6] = D6,
    .data[7] = D7,
    /* data[8..15] unused: 8-bit bus */
};

static void papers3_power_pins_low(void) {
    gpio_set_level(PAPERS3_EPD_BST_EN, 0);
    gpio_set_level(PAPERS3_EPD_PWR_EN, 0);
}

static void epd_board_init(uint32_t epd_row_width) {
    (void)epd_row_width;

    /* Power and boost default to off; the boost must never be on while idle. */
    gpio_config_t pwr = {
        .pin_bit_mask = (1ull << PAPERS3_EPD_PWR_EN) | (1ull << PAPERS3_EPD_BST_EN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&pwr));
    papers3_power_pins_low();

    const EpdDisplay_t* display = epd_get_display();

    /* Timing values as used by sverio_paperboard_v1.c / epdiy V7 (LCD output). */
    LcdEpdConfig_t config = {
        .pixel_clock = display->bus_speed * 1000 * 1000,
        .ckv_high_time = 60,
        .line_front_porch = 4,
        .le_high_time = 4,
        .bus_width = display->bus_width,
        .bus = lcd_config,
    };
    epd_lcd_init(&config, display->width, display->height);
}

static void epd_board_deinit(void) {
    epd_lcd_deinit();
    papers3_power_pins_low();
}

static void epd_board_set_ctrl(epd_ctrl_state_t* state, const epd_ctrl_state_t* const mask) {
    /* XOE and MODE are not connected on the PaperS3; STH/STV/LE/CKV are owned
     * by the LCD driver. Nothing to drive here. */
    (void)state;
    (void)mask;
}

static void epd_board_poweron(epd_ctrl_state_t* state) {
    /* Order per PaperBoyS3: logic power, settle, boost, settle.
     * (PaperBoy then raises CKV and SPV; here the LCD driver owns those lines
     * and sets SPV high itself in epd_lcd_init.) */
    gpio_set_level(PAPERS3_EPD_PWR_EN, 1);
    esp_rom_delay_us(PAPERS3_POWER_STEP_US);
    gpio_set_level(PAPERS3_EPD_BST_EN, 1);
    esp_rom_delay_us(PAPERS3_POWER_STEP_US);

    state->ep_output_enable = true;
    state->ep_mode = true;
    state->ep_stv = true;
}

static void epd_board_poweroff(epd_ctrl_state_t* state) {
    /* Reverse order: boost off, settle, logic power off, settle. */
    gpio_set_level(PAPERS3_EPD_BST_EN, 0);
    esp_rom_delay_us(PAPERS3_POWER_STEP_US);
    gpio_set_level(PAPERS3_EPD_PWR_EN, 0);
    esp_rom_delay_us(PAPERS3_POWER_STEP_US);

    state->ep_output_enable = false;
    state->ep_mode = false;
    state->ep_stv = false;
}

static float epd_board_ambient_temperature(void) {
    return 20;
}

const EpdBoardDefinition m5_papers3 = {
    .init = epd_board_init,
    .deinit = epd_board_deinit,
    .set_ctrl = epd_board_set_ctrl,
    .poweron = epd_board_poweron,
    .poweroff = epd_board_poweroff,

    .get_temperature = epd_board_ambient_temperature,
    .set_vcom = NULL, /* VCOM fixed in hardware */

    .gpio_set_direction = NULL,
    .gpio_read = NULL,
    .gpio_write = NULL,
};
