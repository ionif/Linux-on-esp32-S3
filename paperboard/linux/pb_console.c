// ESP-IDF side of the Paperboard text console. All renderer work stays on core 0.
//
// Two renderers:
//  * boot/fallback: epdiy procedural DU updates, landscape (the original Paperboard path);
//  * engine (default, takes over at boot before Linux starts): PaperBoy-style continuous scan with
//    push state, portrait 68x27 console in a 480x432 window. See "Fast e-ink engine" below.
#include "esp_system.h"
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "esp_lcd_panel_io.h"
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"
#include "soc/gpio_reg.h"
#include "esp_cpu.h"
#include "hal/dma_types.h"
#include "soc/gdma_struct.h"
#include "soc/lcd_cam_struct.h"
#if CONFIG_HEAP_TASK_TRACKING
#include "esp_heap_task_info.h"
#endif
#include "epd_procedural.h"
#include "terminal.h"
#include "driver/gpio.h"
#include "driver/i2c.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include <stdlib.h>
#include "interface.h"   // esp-hosted: interface_buffer_handle_t
#include "adapter.h"     // esp-hosted: ESP_EPD_IF, PRIO_Q_MID
extern QueueHandle_t to_host_queue[MAX_PRIORITY_QUEUES];
#define PB_FONT_STORAGE   // second copy of the 8x8 font stays in flash (terminal.c keeps one in DRAM)
#include "font8x8_basic.h"
#include "kblayout.h"   // ../common/kblayout.h: the keys, shared with browse and chat
#include "pb_grey.h"

static PbTerminal current,shown;
static bool dirty[PB_HEIGHT], batch[PB_HEIGHT];
static QueueHandle_t queue;
struct chunk { unsigned len; uint8_t bytes[128]; };
void pb_console_write(const uint8_t* data,size_t len);

// ---- Runtime controls, written by Linux straight to /dev/epd (never reach the terminal) ------
//   ESC ] pbclk=N BEL   pixel clock in MHz (1..40); engine: rebuilds the bus between frames
//   ESC ] pbdownload BEL  restart into the ROM's USB download mode (for flashing)
//   ESC ] pbmem BEL     print core-0 SRAM, renderer and engine stats on the panel
//   ESC ] pbrot=N BEL   engine: bit0 flips the window's row axis, bit1 its column axis
//   ESC ] pbwin=N BEL   engine: window start column on the panel (multiple of 8, 0..528)
//   ESC ] pbswap=N BEL  engine: bit0 swaps black/white push codes, bit1 reverses pixel order in a byte
//   ESC ] pbclear BEL   engine: flashing clean refresh of the window, then redraw
//   ESC ] pbclear=N BEL  the same, N frames per phase (1..8), keyboard left alone
//   ESC ] pbrefresh BEL  pixel mode: one full push of every pixel toward its colour, changed or not -
//                       clears most ghosting without a flash (films at scene cuts)
//   ESC ] pbeng=N BEL   0 keeps the epdiy renderer (only before the engine has started)
//   ESC ] pbcols=N BEL  terminal width 77 (7-px cells) or 90 (6-px cells, 5x7 font); see termwidth
//   ESC ] pbpoweroff BEL  finish drawing, power the panel down, pulse the PaperS3 power-hold pin
//   ESC ] pbgfx=N BEL   engine: 1 = pixel mode (ESC _ px packets draw the 480x432 window), 2 = pixel
//                       mode 540x432 (whole width), 3 = full screen 540x960 (no keyboard; a tap types
//                       q; needs a kernel reserving 256 KB core0-mem, else as 2), 0 = terminal
//   ESC ] pbsync BEL    engine, pixel mode: end of frame; shown once the previous frame has settled
//   ESC ] pbgrey=N BEL  engine, full screen: 4-level grey (Caster's "fast grey", see e_row_pix_grey);
//                       N = grey push length in counts (1..3), 0 = off. Needs a kernel reserving
//                       384 KB core0-mem. Then ESC _ pg packets carry two bits per pixel.
//   ESC ] pbgfxframes=N BEL  engine, pixel mode: pushes per change (default 6; terminal uses pbframes)
//   ESC ] pbgfxpix=N BEL  engine, pixel mode: 2 = per-pixel push counters, a pixel turns round at
//                         once when its target flips (default); 1 = it finishes first; 0 = per row
//   ESC ] pbgfxack=N BEL  engine, pixel mode: 1 = report each shown frame as ESC G ! / ESC G . on input
//   ESC ] pbpad=N BEL   engine, pixel mode: 1 = game-pad buttons in the keyboard area (see pad_names)
//   ESC ] pbfast=N BEL  engine speed tests, see e_send (bit 0 direct row start from IRAM, bit 1 skip zero rows)
//   ESC ] pbkeepon=N BEL  engine: 1 = keep the panel powered while idle (test: does a static image
//                         fade because of power-down?); 0 = power down after 1 s idle (default)
//   ESC ] pbsettle=N BEL  engine: after drawing, scan N neutral frames before the panel may power
//                         down (PaperBoy keeps scanning neutral frames while idle); default 0
//   ESC ] pbscan=N BEL    engine: 1 = scan neutral frames all the time while idle (PaperBoy; costs power)
//   ESC ] pbtidyframes=N BEL  engine: length of the tidy pass, 1..30 frames (default 4: half opposite)
//   ESC ] pbbalance=N BEL  engine, per-pixel drive: a pixel starting a change is first pushed the
//                         opposite way for N frames (0..2), then toward its target (M5GFX does this:
//                         one-way drive leaves charge that drifts the image grey within minutes)
static volatile int req_clk, req_clk_msg, req_rot=-1, req_win=-1, req_swap=-1, req_cols=-1;
static volatile bool req_mem, req_clear, eng_wanted=true, req_poweroff, req_download;
static volatile int64_t req_poweroff_at;
// PaperS3 power off, as M5Unified does it (Power_Class.inl, POWER_HOLD = GPIO44 for the PaperS3):
// a single low level is not enough on this board, so pulse it 5 x (low 50 ms, high 50 ms). The power
// controller then cuts power; a click on the side button turns the board on again. GPIO44 is also
// UART0 RX (Linux ttyS0, unconnected on the PaperS3); taking it over at shutdown is harmless.
#define PB_POWER_HOLD 44
static void pb_power_off_pulse(void) {
    gpio_config_t io={.pin_bit_mask=1ULL<<PB_POWER_HOLD,.mode=GPIO_MODE_OUTPUT};
    gpio_config(&io);
    for(int i=0;i<5;++i) {
        gpio_set_level(PB_POWER_HOLD,0);vTaskDelay(pdMS_TO_TICKS(50));
        gpio_set_level(PB_POWER_HOLD,1);vTaskDelay(pdMS_TO_TICKS(50));
    }
}
// ESC]pbdownload BEL (Linux: download-mode): restart into the ROM's USB download mode, like holding
// the side button, so the host can flash without touching the board. The force-download flag lives
// in an RTC register that survives the reset; esptool clears it when it resets the chip afterwards.
// No shutdown handlers (esp_restart would stop Wi-Fi with Linux still using it): a plain system reset.
static void pb_download_reset(void) {
    REG_WRITE(RTC_CNTL_OPTION1_REG,RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    esp_rom_software_reset_system();
}
static const char pb_still_on[]="[power] still on after the power-off pulse (running from USB?)\r\n";
static int cur_clk=5, fail_clk, last_err;
static unsigned last_rows, err_count, dropped_chunks;
static int64_t last_update_us;

// ---- Fast e-ink engine ------------------------------------------------------------------------
// Adapted from PaperBoyS3 main/msg/msg.c (frame/gate sequence, 8-bit i80 bus setup, power
// sequence, push codes, 4-frame per-pixel push state machine, 480x432 window placement):
//   Copyright 2026 Wenting Zhang
//   Permission is hereby granted, free of charge, to any person obtaining a copy of this software
//   and associated documentation files (the "Software"), to deal in the Software without
//   restriction, including without limitation the rights to use, copy, modify, merge, publish,
//   distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the
//   Software is furnished to do so, subject to the following conditions: The above copyright
//   notice and this permission notice shall be included in all copies or substantial portions of
//   the Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
//   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A
//   PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE
//   LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
//   OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
//   DEALINGS IN THE SOFTWARE.
// Differences: state lives in two bit planes (32 pixels per word op) in core-0 internal SRAM,
// only rows with pending changes are computed, frames run only while something changes.
#define E_PWR 45
#define E_BST 46
#define E_SDCE 13
#define E_SDLE 15
#define E_SDCK 16
#define E_GDSP 17
#define E_GDCK 18
static const int e_data_pins[8]={6,14,7,12,9,11,8,10};
#define E_ROW_BYTES (960/4+16)        // 240 bytes of 2-bit codes + PaperBoy's EPD_LINE_PAD
#define E_WROWS 540                    // window: all 540 panel rows (portrait width; was 30..509)
// Frame layout: 2 bare gate pulses, E_PRE zero rows, the window's rows, E_POST zero rows (544 in all;
// PaperBoy's is 2 + 28 + 480 + 33 for its rows 30..509). Each e_send latches the row shifted by the
// one before, so E_POST must be at least 2: the first latches the window's last row, the second
// latches zeros. With 1, the last row stayed latched and the next frame's bare gate pulses pushed it
// again onto two more rows (two streaks through the prompt, whose '#' is on that edge).
#define E_PRE 0
#define E_POST 2
// Edge alignment knobs (user's photo, 2026-12-21: a ~4 px strip at one edge and a line at another keep
// what epdiy drew at boot, so the engine never drives them). epdiy sends a dummy byte before each row in
// 8-bit mode. ESC]pbshift=N: each row starts N bytes (4 px each) earlier (N<0) or later (N>0), -4..4;
// the row buffers have zero margins for it. ESC]pbgates=N: bare gate pulses at frame start (1..3).
static volatile int e_shift=0, e_gates=2;
// ESC]pbstl=N, fast path only: the source driver's start pulse (XSTL, GPIO13) is the i80 bus's
// chip-select (0, low while a row's bytes go out). epdiy drives it from the LCD data-enable signal
// (high during the data). 1: a plain GPIO, high during each row's bytes; 2: low during them, high
// between rows. The band at the top edge (the first bytes of each row are never taken) may be this.
static volatile int e_stl=0;
static uint32_t e_stl_cs_sel;   // GPIO13's output select as esp_lcd left it (the CS signal)
static int e_stl_now=-1;
#define E_MARGIN 16
// Pixel mode: pbgfx=1 keeps PaperBoy's 480-px window, centered, so programs drawing 480 px wide are
// unchanged; pbgfx=2 takes all 540 px (same planes, no extra memory).
#define GFX_W 480
static int gfx_w=GFX_W, gfx_x0=(E_WROWS-GFX_W)/2;
#define E_WCOLS 432                    // window: 432 panel columns (portrait height); col 0 = top edge with USB down
#define E_SW 14                        // plane words per row (432 bits -> 54 bytes, padded to 56)
#define E_PLANE (E_WROWS*E_SW)
// Planes live in core-0 internal SRAM (3 x 26,880 B): with BLE off there is ~147 KB free, and
// taking PSRAM from Linux broke its boot (Wi-Fi start-up peak ran out of contiguous memory).
static int e_push_frames=4;            // PaperBoy: push a changed pixel for 4 frames (ESC]pbframes=N)
// Pixel mode drives longer (ESC]pbgfxframes=N): panel tests with paced frames - 4 leaves grey ghosts
// where black turns white, 6 looked good (~7 shown frames/s), 8 cleanest (~5.5/s).
static int e_gfx_push_frames=6;
static volatile bool e_gfx;            // pixel mode (see pb_pixels)
// Per-pixel drive in pixel mode (ESC]pbgfxpix=1; 2, the default, is below): every pixel has its own push counter,
// so a pixel that is idle starts toward a new frame's color on the next even push, while pixels still
// moving finish their pushes first (the smear rule holds per pixel: no drive is cut short or
// reversed). New frames are taken at once instead of waiting for the whole previous frame to settle.
// No extra SRAM (two more planes did not fit): packets go straight into eT, so the staging plane eP
// is free and holds counter bit 1, eM bit 0 (bit-sliced, 32 pixels per word op). Two bits count to
// 3, so one count = two pushes: pixels start on even pushes and are driven 2*ceil(gfxframes/2)
// pushes. eC = color a pixel is driven toward / holds. pbgfxpix=0 (or no eP): row counters below.
// ESC]pbgfxpix=2 (default): a moving pixel whose target flips turns round with a full count toward
// the new color (no tail behind moving things; fast movers may not reach full black on the way).
static volatile int e_pix_wanted=2;   // user: turning round looked better than finishing first (box test)
static volatile bool gfx_pix;          // this pixel-mode session uses per-pixel drive (set by pb_gfx)
static bool e_pix, e_pix_even;         // engine task: per-pixel counters in use; push parity
static uint32_t* eP;                   // pixel mode: staging plane (row mode) or counter bit 1
// Non-flashing tidy-up against ghosting: once the window has been still for e_tidy_ms, push every
// pixel the opposite way and then toward its current color, e_tidy_frames frames in all
// (ESC]pbtidy=MS, 0 disables).
static int e_tidy_ms=600, e_tidy_frames=4;   // 2 opposite + 2 toward (see e_frame)
static volatile bool e_keep_on;       // ESC]pbkeepon=1: never power down while idle
static volatile int e_settle_frames;  // ESC]pbsettle=N: neutral frames after drawing, before power-down
static int e_settle_left;
static volatile bool e_scan_idle;     // ESC]pbscan=1: neutral frames all the time while idle
static unsigned e_neutral_frames;
static volatile int e_balance=2;      // ESC]pbbalance=N: opposite frames at the start of a change
// Opposite frames for an n-frame push: e_balance, but always fewer than half of n.
// ESC]pbgfxbalance=N: the same for per-pixel drive (pixel mode), off by default. With the kick,
// moving pictures ghosted (only 4 of a pixel's 6 scans went toward the new colour). Pixels there
// keep flipping both ways, so they get about equal drive each way without it.
static volatile int e_gfx_balance=0;
// ESC]pbgfxhold=N: the per-pixel counters count down on every Nth push pair only, so a change gets
// up to 6*N scans. With fast rows 6 scans are ~40 ms, too short: trails stayed behind moving things.
// (pbgfxbalance=2's second kick frame needs N=1.)
static volatile int e_gfx_hold=3;
static int e_pix_pair;                 // engine task: push pairs since the last count-down
static int e_kick_frames(int n){int b=e_balance;while(b>0&&n<2*b+1)--b;return b;}
static uint8_t e_tidycnt[E_WROWS];
static bool e_untidy;
// What changed since the last tidy: a bit per row and the outermost words, so the tidy covers only that
// box (a clock ticking each second used to make the whole screen flicker 0.6 s later). 70 bytes.
// e_tlo..e_thi: the words the running tidy covers.
static uint8_t e_chg_rows[(E_WROWS+7)/8];
static uint8_t e_clo=255,e_chi,e_tlo,e_thi=255;
static inline void e_mark(int r,int w){e_chg_rows[r>>3]|=(uint8_t)(1u<<(r&7));if(w<e_clo)e_clo=(uint8_t)w;if(w>e_chi)e_chi=(uint8_t)w;}
static int64_t e_last_change;
static unsigned e_tidies;
static uint32_t *eT,*eC,*eM;           // target, image the panel holds (1 = black), pixels in motion
// Full-screen pixel mode (ESC]pbgfx=3): 540x960 portrait, the keyboard area too. Its four planes
// (4 x 64,800 B) fill the 256 KB core0-mem slice that newer kernels reserve (flag from linux_mmu.c);
// they overlap eP and the keyboard copies, which full screen doesn't use (both are reset on the way back).
#define F_WCOLS 960
#define F_SW 30
#define F_PLANE (E_WROWS*F_SW)
#define CORE0_FULL_BASE 0x3dfc0000u
#define CORE0_FULL_SIZE 0x40000u
_Static_assert(4*F_PLANE*4<=CORE0_FULL_SIZE,"full-screen planes must fit in core0-mem");
extern bool g_linux_core0_full;
// 4-level grey (ESC]pbgrey=N, full screen only): two more planes below the full-screen ones, in the
// 384 KB core0-mem that newer kernels reserve. pGT = target is grey, pGC = pixel is grey (or being
// pushed to grey). With pT/pC (1 = black side) a pixel's level is: black (1,0), dark grey (1,1),
// light grey (0,1), white (0,0). Each plane gets its own 64 KB of the slice.
#define CORE0_GREY_BASE 0x3dfa0000u
#define GREY_SLOT_WORDS (0x10000u/4)
_Static_assert(F_PLANE*4<=0x10000u && CORE0_GREY_BASE+0x20000u==CORE0_FULL_BASE,"grey planes fit below the full-screen ones");
extern bool g_linux_core0_grey;
static uint32_t *pGT,*pGC;
static volatile int req_grey=-1;       // pbgrey=N -> engine task
static int e_grey;                      // engine: grey push length in scans, 0 = grey off
// ESC]pbgreyhold=H: scans to wait before a grey push (Caster waits a frame); grey+hold <= 3.
static volatile int e_grey_hold=1;
// ESC]pbgreyside=N: scans of the push to white before a grey (1..4 or 6); see pb_grey.h. On the
// panel (moving square over light grey): 3 left it darker than light grey, 6 almost white.
static volatile int e_grey_side=4;
// ESC]pbrowus=N: in grey mode, latch row r of every scan at a fixed time, N us apart, and start scans
// a fixed period apart (0 = off). Each row holds its drive until the next scan reaches it, so the drive
// time is the scan period. Unpaced, scans took 10.9-13.7 ms with the same 140 rows busy (Linux drawing
// the moving square at the same time): a 1-scan grey push varied ~25%, and the square's path came out
// in stripes of different greys.
static volatile int e_row_us=26;
static uint32_t e_pace_next;            // engine task: cycle count at which the next scan starts
// The planes and row geometry the engine draws from: eT/eC/eM/eP and the 432-column window normally,
// the full-screen planes while pbgfx=3 is on. Only the engine task switches them, between frames;
// the terminal keeps drawing into eT (with E_SW) either way.
static uint32_t *pT,*pC,*pM,*pP;
static int p_sw=E_SW, p_wcols=E_WCOLS;
static volatile bool e_full;            // engine: full-screen planes in use
static volatile int req_full=-1;        // pb_gfx -> engine: 1 = to full screen, 0 = back
static volatile bool full_tap;          // touch -> engine: a tap in full screen (typed as 'q')
static bool e_clear_wide;               // the next W/B/W clean covers all 960 columns
static volatile int e_clear_frames;     // pbclear=N: the next clean is N frames per phase (0 = 8)
static volatile bool req_refresh;       // pbrefresh: drive every pixel toward its colour once (pixel mode)
static volatile int e_clear_cycles;     // black/white cycles in the next clean (0 = 1)
static int64_t gfx_since;               // pixel mode entered (long sessions get a longer clean)
static bool kb_saved_enabled;
static void e_planes_normal(void){pT=eT;pC=eC;pM=eM;pP=eP;p_sw=E_SW;p_wcols=E_WCOLS;}
static uint8_t *e_buf[2], *e_zero;
static volatile bool e_dma_done=true;
static esp_lcd_i80_bus_handle_t e_bus;
static esp_lcd_panel_io_handle_t e_io;
static volatile uint8_t e_dirty[E_WROWS];
static uint8_t e_rowcnt[E_WROWS];      // frames of pushing left per row
static uint16_t e_lutb[256], e_lutw[256];
static bool e_on, e_tried, e_powered;
static int e_col0=0, e_rot=1, e_swap=0, e_clk=12, e_dc=-2;   // rot=1: un-mirrors text on the PaperS3 (user, first boot)
static TaskHandle_t e_task;
static unsigned e_frames, e_rows_last;
static int64_t e_frame_us;
static PbCell e_shown[PB_ROWS][PB_MAX_COLS];
static bool e_shown_valid;
// Crash breadcrumbs: survive a software reset. A handover that never reached "stable" disables the
// engine on the next boot (no boot loop) and the banner reports the step and reset reason.
#define E_CRUMB_MAGIC 0x45504443u
RTC_NOINIT_ATTR static uint32_t e_crumb_magic, e_crumb_step;
static int64_t e_started_us;
static void e_crumb(uint32_t step){e_crumb_magic=E_CRUMB_MAGIC;e_crumb_step=step;}

static void e_build_luts(void) {
    for(int v=0;v<256;++v) {
        uint16_t b=0,w=0;
        for(int k=0;k<8;++k) if((v>>k)&1) {
            int pos=(e_swap&2)?(k&3):(3-(k&3));          // PaperBoy: leftmost pixel in the top bits
            int sh=8*(k>>2)+2*pos;
            b|=(uint16_t)((e_swap&1)?2:1)<<sh;            // 01 pushes black, 10 pushes white
            w|=(uint16_t)((e_swap&1)?1:2)<<sh;
        }
        e_lutb[v]=b;e_lutw[v]=w;
    }
}
static IRAM_ATTR bool e_trans_done(esp_lcd_panel_io_handle_t io,esp_lcd_panel_io_event_data_t* ed,void* ctx) {
    (void)io;(void)ed;(void)ctx;e_dma_done=true;return false;
}
// Row timing (pbmem "[row]"): CPU cycles waiting for the previous row's DMA, starting this one, and
// rows sent / skipped since the last report. Speed tests (ESC]pbfast=N, default 0):
//   bit 0: direct row start. ESP-IDF's tx_color costs ~65 us a row (queue, interrupt, descriptor
//          setup, mostly running from flash, whose cache Linux on core 1 keeps evicting). This path
//          runs from IRAM, sets CKV/LE by register writes, reuses a fixed DMA descriptor per row
//          buffer, and starts the GDMA channel and LCD_CAM itself, polling the LCD's trans-done bit.
//          The esp_lcd interrupt stays out of it (it disables itself after its last transaction).
//   bit 1: skip the DMA of an all-zero row when the source drivers already hold zeros (the previous
//          row shifted was zero too). Shortens how long blank rows are driven; off by default.
static volatile int e_fast;
static int e_mode;                     // e_fast latched at frame start (bit 0 only if the channel is known)
static int e_dma_ch=-1;                // GDMA TX channel wired to LCD_CAM (found by its peripheral select)
static DRAM_ATTR dma_descriptor_t e_dsc[3];   // e_buf[0], e_buf[1], e_zero
static bool e_shifted_zero;
static uint32_t e_cyc_wait, e_cyc_tx, e_rows_sent, e_rows_skipped;
static int e_find_lcd_dma(void) {
    for(int ch=0;ch<5;++ch) if(GDMA.channel[ch].out.peri_sel.sel==5) return ch;   // 5: LCD_CAM
    return -1;
}
static IRAM_ATTR void e_wait_dma(void) {
    if(e_mode&1){
        while(!(LCD_CAM.lc_dma_int_raw.val&2)){}   // bit 1: lcd_trans_done
        if(e_stl==1)REG_WRITE(GPIO_OUT_W1TC_REG,1u<<E_SDCE);   // the row's bytes are out: end the pulse
        else if(e_stl==2)REG_WRITE(GPIO_OUT_W1TS_REG,1u<<E_SDCE);
    }
    else{while(!e_dma_done){}}
}
static IRAM_ATTR void e_send(const uint8_t* row) {
    uint32_t c0=esp_cpu_get_cycle_count();
    e_wait_dma();
    uint32_t c1=esp_cpu_get_cycle_count();
    bool zero=row==e_zero;
    e_cyc_wait+=c1-c0;
    if(e_mode&1) {
        REG_WRITE(GPIO_OUT_W1TC_REG,1u<<E_GDCK);REG_WRITE(GPIO_OUT_W1TS_REG,1u<<E_SDLE);
        REG_WRITE(GPIO_OUT_W1TC_REG,1u<<E_SDLE);REG_WRITE(GPIO_OUT_W1TS_REG,1u<<E_GDCK);
        if(zero && e_shifted_zero && (e_mode&2)){++e_rows_skipped;return;}
        dma_descriptor_t* d=&e_dsc[zero?2:row==e_buf[0]?0:1];
        d->dw0.owner=DMA_DESCRIPTOR_BUFFER_OWNER_DMA;
        if(!zero)d->buffer=(void*)(row-e_shift);
        if(e_stl!=e_stl_now) {   // route GPIO13: the CS signal back, or a plain output
            volatile uint32_t* sel=(volatile uint32_t*)(GPIO_FUNC0_OUT_SEL_CFG_REG+4*E_SDCE);
            if(e_stl_now<=0)e_stl_cs_sel=*sel;
            *sel=e_stl?0x100u:e_stl_cs_sel;   // 0x100: SIG_GPIO_OUT_IDX
            e_stl_now=e_stl;
        }
        if(e_stl==1)REG_WRITE(GPIO_OUT_W1TS_REG,1u<<E_SDCE);
        else if(e_stl==2)REG_WRITE(GPIO_OUT_W1TC_REG,1u<<E_SDCE);
        LCD_CAM.lc_dma_int_clr.val=2;
        GDMA.channel[e_dma_ch].out.link.addr=(uint32_t)d;
        GDMA.channel[e_dma_ch].out.link.start=1;
        esp_rom_delay_us(1);                 // as esp_lcd: let the DMA reach the LCD FIFO
        LCD_CAM.lcd_user.lcd_update=1;LCD_CAM.lcd_user.lcd_start=1;
    } else {
        gpio_set_level(E_GDCK,0);gpio_set_level(E_SDLE,1);gpio_set_level(E_SDLE,0);gpio_set_level(E_GDCK,1);
        if(zero && e_shifted_zero && (e_mode&2)){++e_rows_skipped;return;}
        e_dma_done=false;
        esp_lcd_panel_io_tx_color(e_io,-1,row==e_zero?row:row-e_shift,E_ROW_BYTES);
    }
    e_shifted_zero=zero;
    e_cyc_tx+=esp_cpu_get_cycle_count()-c1;++e_rows_sent;
}
// Called at frame start: pick the path for this frame. Switching back to esp_lcd needs its done flag
// set (the last direct row finished at the previous frame end).
static void e_pick_mode(void) {
    int m=e_fast;
    if(m&1) {
        if(e_dma_ch<0 || GDMA.channel[e_dma_ch].out.peri_sel.sel!=5)e_dma_ch=e_find_lcd_dma();
        if(e_dma_ch<0)m&=~1;
        else if(!(e_mode&1)) {   // entering: let esp_lcd finish, then fix the descriptors
            while(!e_dma_done){}
            const uint8_t* bufs[3]={e_buf[0],e_buf[1],e_zero};
            for(int i=0;i<3;++i){
                e_dsc[i].dw0.size=E_ROW_BYTES;e_dsc[i].dw0.length=E_ROW_BYTES;e_dsc[i].dw0.suc_eof=1;
                e_dsc[i].dw0.owner=DMA_DESCRIPTOR_BUFFER_OWNER_DMA;e_dsc[i].buffer=(void*)bufs[i];e_dsc[i].next=NULL;
            }
            LCD_CAM.lcd_user.lcd_cmd=0;LCD_CAM.lcd_user.lcd_dummy=0;LCD_CAM.lcd_user.lcd_dout=1;
        }
    } else if(e_mode&1) e_dma_done=true;
    e_mode=m;
}
static void e_power(bool on) {
    if(on==e_powered)return;
    if(on) {
        e_shifted_zero=false;   // source driver contents unknown after power-up
        gpio_set_level(E_PWR,1);esp_rom_delay_us(100);gpio_set_level(E_BST,1);esp_rom_delay_us(100);
        gpio_set_level(E_GDCK,1);gpio_set_level(E_GDSP,1);vTaskDelay(1);
    } else {
        gpio_set_level(E_GDCK,0);gpio_set_level(E_GDSP,0);
        gpio_set_level(E_BST,0);esp_rom_delay_us(100);gpio_set_level(E_PWR,0);esp_rom_delay_us(100);
    }
    e_powered=on;
}
static esp_err_t e_io_init(void) {
    esp_lcd_panel_io_i80_config_t ic={
        .cs_gpio_num=E_SDCE,.pclk_hz=e_clk*1000000,.trans_queue_depth=4,
        .on_color_trans_done=e_trans_done,.lcd_cmd_bits=8,.lcd_param_bits=8,
        .dc_levels={.dc_idle_level=0,.dc_cmd_level=0,.dc_dummy_level=0,.dc_data_level=1},
    };
    return esp_lcd_new_panel_io_i80(e_bus,&ic,&e_io);
}
// Change the pixel clock in place: the 80 MHz LCD clock divided by an integer, as esp_lcd does
// (12 -> 13.3 MHz, 16 -> 16, 20 -> 20, 24 -> 26.7). Don't delete and re-create the panel IO for
// this: ESP-IDF 5.1 keeps the bus's pointer to the deleted IO, so a new one at the same address
// never gets its CS pin or clock set up, and the panel stops updating.
static void e_set_pclk(int mhz) {
    int n=80/mhz;
    n=n<2?2:n>64?64:n;
    LCD_CAM.lcd_clock.lcd_clk_equ_sysclk=0;
    LCD_CAM.lcd_clock.lcd_clkcnt_n=n-1;
    LCD_CAM.lcd_user.lcd_update=1;
}
static esp_err_t e_bus_init(void) {
    gpio_config_t cfg={.mode=GPIO_MODE_OUTPUT,
        .pin_bit_mask=(1ULL<<E_PWR)|(1ULL<<E_BST)|(1ULL<<E_SDCE)|(1ULL<<E_SDLE)|(1ULL<<E_SDCK)|
                      (1ULL<<E_GDSP)|(1ULL<<E_GDCK)};
    gpio_config(&cfg);
    gpio_set_level(E_PWR,0);gpio_set_level(E_BST,0);gpio_set_level(E_GDCK,0);gpio_set_level(E_GDSP,0);
    // The i80 bus wants a DC pin the panel doesn't have. PaperBoy passes 49, which doesn't exist on
    // the S3: older ESP-IDF indexes GPIO_PIN_MUX_REG[49] without a range check and writes to a stray
    // register (suspected boot-loop cause). GPIO2 goes only to the HC1.25 expansion port (PORT.CUSTOM
    // yellow/white = G1/G2); GPIO47 used to be borrowed here but is the microSD chip select, which
    // Linux now drives (SPI2 through the GPIO matrix, patches/linux/10-papers3-microsd.patch).
    static const int dcs[]={2};
    esp_err_t err=ESP_FAIL;
    for(unsigned i=0;i<sizeof(dcs)/sizeof(dcs[0]) && err!=ESP_OK;++i) {
        esp_lcd_i80_bus_config_t bc={
            .dc_gpio_num=dcs[i],.wr_gpio_num=E_SDCK,.clk_src=LCD_CLK_SRC_PLL160M,
            .bus_width=8,.max_transfer_bytes=E_ROW_BYTES,
        };
        for(int d=0;d<8;++d)bc.data_gpio_nums[d]=e_data_pins[d];
        err=esp_lcd_new_i80_bus(&bc,&e_bus);
        if(err==ESP_OK)e_dc=dcs[i];
    }
    if(err!=ESP_OK)return err;
    if((err=e_io_init())!=ESP_OK)return err;
    for(int i=0;i<2;++i) {
        uint8_t* raw=heap_caps_aligned_calloc(16,1,E_MARGIN+E_ROW_BYTES+16+E_MARGIN,MALLOC_CAP_DMA);   // zero margins: pbshift
        if(!raw)return ESP_ERR_NO_MEM;
        e_buf[i]=raw+E_MARGIN;
    }
    e_zero=heap_caps_aligned_calloc(16,1,E_ROW_BYTES+16,MALLOC_CAP_DMA);
    return e_zero?ESP_OK:ESP_ERR_NO_MEM;
}
// One window row: push the pixels where the target differs from what the panel holds (PaperBoy's
// rule at row granularity: a changed row gets e_push_frames frames, then the panel is assumed to
// hold the target). Two bit planes instead of per-pixel counters keep the state at 54 KB.
// full: tidy pass, push every pixel toward its current color (black stays black, white stays white);
// with kick, the opposite way (the tidy pass's first half).
// eM keeps a pixel moving for the rest of its row's push even if its target flips back to what the
// panel held (type-then-delete): without it such pixels stopped half-way and left gray marks.
static void e_row(int r,uint8_t* out,bool last,bool full,bool kick) {
    const int sw=p_sw, lastb=p_wcols-32*(sw-1);   // valid bits in the last word (16 or 32)
    uint32_t *t=pT+r*sw,*c=pC+r*sw,*m=pM+r*sw;
    for(int w=0;w<sw;++w) {
        uint32_t tv=t[w], drv;
        if(full) drv=(w<e_tlo||w>e_thi)?0:(w==sw-1 && lastb<32)?(1u<<lastb)-1u:0xffffffffu;
        else {drv=m[w]|(tv^c[w]);m[w]=last?0:drv;if(drv)e_mark(r,w);}
        uint32_t blk=drv&tv, wht=drv&~tv;
        if(kick){uint32_t x=blk;blk=wht;wht=x;}   // balance: opposite first
        if(last)c[w]=tv;
        int nbytes=(w==sw-1)?lastb/8:4;
        for(int j=0;j<nbytes;++j) {
            uint16_t v=e_lutb[(blk>>(8*j))&255]|e_lutw[(wht>>(8*j))&255];
            *out++=(uint8_t)v;*out++=(uint8_t)(v>>8);
        }
    }
}
// Per-pixel drive of one window row; returns whether any pixel of the row is moving or waiting.
static bool e_pix_all;   // this frame starts every idle pixel toward its colour (pbrefresh)
static bool e_row_pix(int r,uint8_t* out,bool even) {
    const int sw=p_sw, lastb=p_wcols-32*(sw-1);
    uint32_t *t=pT+r*sw,*c=pC+r*sw,*q0=pM+r*sw,*q1=pP+r*sw;
    int k=(e_gfx_push_frames+1)/2;k=k<1?1:k>3?3:k;
    const bool turn=e_pix_wanted==2;
    uint32_t left=0;
    for(int w=0;w<sw;++w) {
        uint32_t a0=q0[w],a1=q1[w],act=a0|a1,st=0;
        if(even) {   // idle (or turning round) and wrong: start toward the target with count k
            st=(turn?~0u:~act)&(e_pix_all?~0u:(t[w]^c[w]));
            if(st)e_mark(r,w);
            c[w]=(c[w]&~st)|(t[w]&st);
            a0&=~st;a1&=~st;act&=~st;
            if(k&1)a0|=st;
            if(k&2)a1|=st;
        }
        // Balance (pbbalance): just-started pixels are kicked the opposite way first - on the start
        // (even) frame, and with 2 also on the odd frame after it, where the counter still holds k.
        uint32_t kick=0;
        if(e_gfx_balance>=1 && even)kick=st;
        else if(e_gfx_balance>=2 && e_gfx_hold==1 && !even && k>=2)kick=act&((k&1)?a0:~a0)&((k&2)?a1:~a1);
        uint32_t drv=act|st, blk=drv&c[w], wht=drv&~c[w];
        if(kick){blk=(blk&~kick)|(kick&~c[w]);wht=(wht&~kick)|(kick&c[w]);}
        if(!even && !e_pix_pair){uint32_t b1=act&~a0;a0^=act;a1^=b1;}   // after an odd push: count - 1
        q0[w]=a0;q1[w]=a1;
        left|=a0|a1|(t[w]^c[w]);
        int nbytes=(w==sw-1)?lastb/8:4;
        for(int j=0;j<nbytes;++j) {
            uint16_t v=e_lutb[(blk>>(8*j))&255]|e_lutw[(wht>>(8*j))&255];
            *out++=(uint8_t)v;*out++=(uint8_t)(v>>8);
        }
    }
    return left!=0;
}
// Per-pixel drive with 4-level grey (pbgrey=N; the logic is pb_grey_word in pb_grey.h), after Caster's fast-grey mode (Wenting Zhang,
// github.com/Modos-Labs/Caster, rtl/pixel_processing.v; ideas only, written afresh here): a pixel
// whose side (black half / white half) is wrong is pushed all the way to that side like the binary
// mode (count k, turning round at once with pbgfxpix=2); once there, if its target is grey, it gets a
// short push the other way (count N) and is left alone - dark grey from black, light grey from white.
// A grey pixel whose target is the saturated colour of its own side gets the full push again. The
// grey push is not cut short (Caster: non-cancellable), except by a side change.
// Planes as in e_row_pix, plus pGT/pGC. Drive direction: toward pC, or away from it while pushing grey.
static bool e_row_pix_grey(int r,uint8_t* out,bool even) {
    const int sw=p_sw, lastb=p_wcols-32*(sw-1);
    uint32_t *t=pT+r*sw,*c=pC+r*sw,*q0=pM+r*sw,*q1=pP+r*sw,*gt=pGT+r*sw,*gc=pGC+r*sw;
    int k=(e_gfx_push_frames+1)/2;k=k<1?1:k>3?3:k;
    const bool turn=e_pix_wanted==2, down=!even && !e_pix_pair;
    // Start pushes only on the even scan right after a count-down, so a push of n counts lasts exactly
    // n*2*pbgfxhold scans. Started at any even scan, a 1-count push lasted 2..6 scans (pbgfxhold 3):
    // a moving square left stripes of different greys behind it.
    const bool start=even && e_pix_pair==(e_gfx_hold>1?1:0);
    // Push to white before a grey: up to 3 scans counts every scan; 4 or 6 count every odd scan.
    const int side=e_grey_side, kg=side<=3?side:side/2;
    const bool kg_tick=side<=3 || !even;
    uint32_t left=0;
    for(int w=0;w<sw;++w) {
        uint32_t blk,wht;
        pb_grey_word(t[w],gt[w],&c[w],&gc[w],&q0[w],&q1[w],start,turn,e_pix_all,down,k,kg,kg_tick,e_grey,e_grey_hold,&blk,&wht);
        left|=q0[w]|q1[w]|(t[w]^c[w])|(gt[w]^gc[w]);
        int nbytes=(w==sw-1)?lastb/8:4;
        for(int j=0;j<nbytes;++j) {
            uint16_t v=e_lutb[(blk>>(8*j))&255]|e_lutw[(wht>>(8*j))&255];
            *out++=(uint8_t)v;*out++=(uint8_t)(v>>8);
        }
    }
    return left!=0;
}
static void e_frame_start(void) {
    e_pick_mode();
    gpio_set_level(E_GDCK,1);esp_rom_delay_us(7);gpio_set_level(E_GDSP,0);esp_rom_delay_us(10);
    gpio_set_level(E_GDCK,0);gpio_set_level(E_GDCK,1);esp_rom_delay_us(8);gpio_set_level(E_GDSP,1);
    esp_rom_delay_us(10);gpio_set_level(E_GDCK,0);
    for(int i=0;i<e_gates;++i){gpio_set_level(E_GDCK,1);gpio_set_level(E_GDCK,0);}
    for(int i=0;i<E_PRE;++i)e_send(e_zero);
}
static void e_frame_end(void) {
    for(int i=0;i<E_POST;++i)e_send(e_zero);
    e_wait_dma();
}
// A frame where every pixel gets "no change": each row's storage capacitors are refreshed at zero drive
// (PaperBoy scans these whenever it has nothing to draw, so pixels are held instead of drifting).
static void e_neutral_frame(void) {
    e_frame_start();
    for(int r=0;r<E_WROWS;++r)e_send(e_zero);
    e_frame_end();
    ++e_neutral_frames;
}
// ---- On-screen keyboard ------------------------------------------------------------------------
// Below the terminal: portrait x 0..539 (the window's rows), y 432..959 (panel columns 432..959).
// GT911 reports portrait coordinates directly (USB down: x 0..539 left->right, y 0..959 top->bottom).
// The image is kept at half resolution (9 KB) and doubled when pushed; it is drawn once and only
// re-pushed for a pressed key (inverted for ~150 ms) or a layer/modifier change. Only the engine
// task touches it; the touch task posts key presses.
#define KB_X0 0
#define KB_Y0 432
#define KB_W 540
// Layouts are written on the original 480-px grid (48-px keys) and scaled by KB_W/480 = 9/8, which
// keeps every key edge on a whole pixel (48 -> 54).
#define KB_SX(v) ((v)*KB_W/480)
#define KB_H 528
#define KB_HW (KB_W/2)
#define KB_HB (KB_H/2/8)
#define KB_TOP 24
#define KB_ROW_H 120                 // four rows of kblayout.h (24 px above, 24 below)
#define KB_DRAW_FRAMES 10   // balanced: the first half opposite (see kb_row)
#define KB_KEY_FRAMES 4
// Switching between the keyboard and the game pad first flashes the keyboard area white, black,
// white (KB_FLASH_FRAMES each): the pad's large black buttons are not cleared by the
// KB_DRAW_FRAMES white pushes of a normal redraw and left the keyboard gray.
#define KB_FLASH_FRAMES 8
static uint8_t kb_bmp[KB_HW][KB_HB];          // 1 = black; [portrait x/2][portrait y/2 as bits]
enum { K_CHAR, K_SHIFT, K_CTRL, K_SYM, K_BKSP, K_ENTER, K_TAB, K_ESC, K_SPACE, K_LEFT, K_DOWN, K_UP, K_RIGHT, K_PAD };
typedef struct { int16_t x,y,w,h; uint8_t kind,row,col; } KbKey;
static KbKey kb_keys[48];
static int kb_nkeys, kb_layer;               // KBL_ABC, KBL_UPPER (one-shot Shift), KBL_123, KBL_SYM
static bool kb_ctrl, kb_enabled;
// Game pad (ESC]pbpad=1 BEL, pixel mode only): the keyboard area becomes held buttons. Each button
// sends ESC G <'a'+id> when a finger lands on it and ESC G <'A'+id> when the last finger leaves it;
// several fingers at once are fine (GT911 reports up to 5). Ids, for programs reading them:
//   0 up 1 down 2 left 3 right 4 fire 5 use 6 strafe-left 7 strafe-right 8 run 9 esc 10 enter
//   11 map 12 yes 13 next-weapon
static const char* const pad_names[]={"^","v","<",">","FIRE","USE","<<",">>","RUN","Esc","Ent","Map","Y","Wpn"};
static volatile bool kb_pad;                       // the pad layout is active
static volatile int req_pad=-1;              // layout switch requested (engine task applies it)
static volatile uint32_t pad_touch;          // buttons under fingers now (touch task)
static uint32_t pad_held;                    // buttons reported to Linux as held (engine task)
static volatile int kb_req_key=-1;
static int kb_hl=-1;
static int64_t kb_hl_until;
static int kb_full_frames, kb_rect_frames, kb_flash, kb_rx0, kb_rx1, kb_ry0, kb_ry1;
static uint8_t kb_dbl[16];
static void kb_add(int x,int y,int w,uint8_t kind,uint8_t row,uint8_t col) {   // x, w on the 480 grid
    if(kb_nkeys<(int)(sizeof(kb_keys)/sizeof(kb_keys[0])))
        kb_keys[kb_nkeys++]=(KbKey){(int16_t)KB_SX(x),(int16_t)y,(int16_t)(KB_SX(x+w)-KB_SX(x)),KB_ROW_H,kind,row,col};
}
static void kb_add_box(int x,int y,int w,int h,int id) {   // x, w on the 480 grid
    if(kb_nkeys<(int)(sizeof(kb_keys)/sizeof(kb_keys[0])))
        kb_keys[kb_nkeys++]=(KbKey){(int16_t)KB_SX(x),(int16_t)y,(int16_t)(KB_SX(x+w)-KB_SX(x)),(int16_t)h,(uint8_t)(K_PAD+id),0,0};
}
static void pad_layout(void) {   // portrait keyboard area 480 x 528 on the 480 grid (shown 540 wide)
    kb_nkeys=0;
    static const int top[]={9,10,11,12,13};
    for(int i=0;i<5;++i) kb_add_box(i*96,16,96,88,top[i]);
    kb_add_box(112,120,104,104,0);              // d-pad
    kb_add_box(8,224,104,104,2);
    kb_add_box(216,224,104,104,3);
    kb_add_box(112,328,104,104,1);
    kb_add_box(336,120,140,160,4);              // fire
    kb_add_box(336,288,140,144,5);              // use
    kb_add_box(8,440,152,80,6);
    kb_add_box(168,440,152,80,7);
    kb_add_box(328,440,148,80,8);               // run
}
static void kb_layout(void) {   // ../common/kblayout.h, the same keys as browse and chat
    static const uint8_t kinds[]={[KBK_CHAR]=K_CHAR,[KBK_SHIFT]=K_SHIFT,[KBK_BKSP]=K_BKSP,[KBK_LAYER]=K_SYM,
        [KBK_CTRL]=K_CTRL,[KBK_ESC]=K_ESC,[KBK_SPACE]=K_SPACE,[KBK_TAB]=K_TAB,[KBK_ENTER]=K_ENTER};
    kb_nkeys=0;
    for(int i=0;i<KBL_NKEYS;++i){const KblKey* k=&kbl_keys[i];kb_add(k->x,KB_TOP+k->row*KB_ROW_H,k->w,kinds[k->kind],k->row,k->col);}
    for(int v=0;v<16;++v){uint8_t d=0;for(int i=0;i<4;++i)if(v>>i&1)d|=(uint8_t)(3u<<(2*i));kb_dbl[v]=d;}
}
static void kb_set(int hx,int hy,int on) {
    if(hx<0||hx>=KB_HW||hy<0||hy>=KB_HB*8)return;
    uint8_t m=(uint8_t)(1u<<(hy&7));
    if(on)kb_bmp[hx][hy>>3]|=m;else kb_bmp[hx][hy>>3]&=(uint8_t)~m;
}
static const KblKey* kb_lk(const KbKey* k) {   // the kblayout.h key behind a keyboard key
    for(int i=0;i<KBL_NKEYS;++i)if(kbl_keys[i].row==k->row&&kbl_keys[i].col==k->col&&KB_SX(kbl_keys[i].x)==k->x)return &kbl_keys[i];
    return &kbl_keys[0];
}
static void kb_line(int x0,int y0,int x1,int y1,int on) {   // half resolution, 1 px (2 on the panel)
    int dx=x1>x0?x1-x0:x0-x1, dy=y1>y0?y0-y1:y1-y0, sx=x0<x1?1:-1, sy=y0<y1?1:-1, e=dx+dy;
    for(;;){kb_set(x0,y0,on);if(x0==x1&&y0==y1)break;int e2=2*e;if(e2>=dy){e+=dy;x0+=sx;}if(e2<=dx){e+=dx;y0+=sy;}}
}
// Draw one key at half resolution: 2-px gap, 1-px border with cut corners, the label centered (8x8
// glyphs, 16x16 on the panel; 7-px steps so "Ctrl" fits). Latched keys and Enter are filled.
static void kb_draw_key(int i,bool inv) {
    const KbKey* k=&kb_keys[i];
    int x0=k->x/2+1, y0=k->y/2+1, x1=(k->x+k->w)/2-1, y1=(k->y+k->h)/2-1;
    bool fill;
    if(k->kind>=K_PAD) fill=false;
    else fill=inv^(kbl_latched(kb_layer,kb_ctrl,kb_lk(k))||k->kind==K_ENTER);
    for(int hx=x0;hx<x1;++hx) for(int hy=y0;hy<y1;++hy) {
        int ex=hx-x0<x1-1-hx?hx-x0:x1-1-hx, ey=hy-y0<y1-1-hy?hy-y0:y1-1-hy;
        if(ex+ey<2)continue;                                  // the cut corners
        bool border=ex==0||ey==0||ex+ey==2;
        kb_set(hx,hy,border?1:fill);
    }
    int cx=(x0+x1)/2, cy=(y0+y1)/2, ink=!fill;
    const char* lab; char buf[2];
    if(k->kind>=K_PAD){lab=pad_names[k->kind-K_PAD];if(inv){ink=0;for(int hx=x0+1;hx<x1-1;++hx)for(int hy=y0+1;hy<y1-1;++hy)kb_set(hx,hy,1);}}
    else lab=kbl_label(kb_layer,kb_lk(k),buf);
    if(lab) {
        int n=(int)strlen(lab), adv=n>1?7:8, lx=cx-(n*adv)/2, ly=cy-4;
        for(int c=0;c<n;++c) {
            unsigned ch=(unsigned char)lab[c];if(ch>=128)ch='?';
            for(int gy=0;gy<8;++gy) for(int gx=0;gx<8;++gx)
                if((font8x8_basic[ch][gy]>>gx)&1) kb_set(lx+c*adv+gx,ly+gy,ink);
        }
    } else if(k->kind==K_SHIFT) {   // an up arrow
        kb_line(cx-6,cy,cx,cy-6,ink);kb_line(cx,cy-6,cx+6,cy,ink);kb_line(cx-6,cy,cx-3,cy,ink);kb_line(cx+3,cy,cx+6,cy,ink);
        kb_line(cx-3,cy,cx-3,cy+6,ink);kb_line(cx+3,cy,cx+3,cy+6,ink);kb_line(cx-3,cy+6,cx+3,cy+6,ink);
    } else if(k->kind==K_BKSP) {   // a tag with a cross
        kb_line(cx-9,cy,cx-4,cy-6,ink);kb_line(cx-9,cy,cx-4,cy+6,ink);kb_line(cx-4,cy-6,cx+8,cy-6,ink);
        kb_line(cx-4,cy+6,cx+8,cy+6,ink);kb_line(cx+8,cy-6,cx+8,cy+6,ink);kb_line(cx-1,cy-3,cx+5,cy+3,ink);kb_line(cx-1,cy+3,cx+5,cy-3,ink);
    } else if(k->kind==K_ENTER) {   // a return arrow
        kb_line(cx+7,cy-7,cx+7,cy+2,ink);kb_line(cx+7,cy+2,cx-7,cy+2,ink);kb_line(cx-7,cy+2,cx-3,cy-2,ink);kb_line(cx-7,cy+2,cx-3,cy+6,ink);
    } else {   // the 123 layer's arrows
        int a=kbl_chars[kb_layer][k->row][k->col], dx=a==KBA_LEFT?-1:a==KBA_RIGHT?1:0, dy=a==KBA_UP?-1:a==KBA_DOWN?1:0;
        kb_line(cx-6*dx,cy-6*dy,cx+6*dx,cy+6*dy,ink);
        kb_line(cx+6*dx,cy+6*dy,cx+6*dx-4*dx+4*dy,cy+6*dy-4*dy+4*dx,ink);
        kb_line(cx+6*dx,cy+6*dy,cx+6*dx-4*dx-4*dy,cy+6*dy-4*dy-4*dx,ink);
    }
}
// Changed-pixel redraws. kb_shown: what the panel holds (or is being pushed to); kb_drv: pixels still
// being pushed. Half resolution like kb_bmp, in Linux's PSRAM slice after eP (no internal SRAM). A
// redraw pushes only pixels that differ from kb_shown, for KB_KEY_FRAMES frames (the first ones the
// opposite way, as the terminal does); unchanged pixels get no drive, so they can't grey. A pixel whose
// target flips mid-push stays in kb_drv and restarts toward the new target. Until the slice exists
// (early boot, or an older kernel) and one full redraw has filled kb_shown, redraws are the balanced
// full ones (KB_DRAW_FRAMES).
static uint8_t (*kb_shown)[KB_HB], (*kb_drv)[KB_HB];
static bool kb_shown_valid, kb_chg;
static void kb_slices(void);
static bool kb_stage(void) {   // stage a changed-pixel push; false: use the full/rect push
    if(kb_full_frames>0)return false;   // a full redraw is running; it ends by setting kb_shown
    kb_slices();
    if(!kb_shown)return false;
    if(!kb_shown_valid){kb_full_frames=KB_DRAW_FRAMES;return true;}   // first: learn the panel's image
    if(kb_flash>0)memset(kb_shown,0,sizeof(kb_bmp));   // the flash leaves the area white
    int lo=KB_HW,hi=-1;
    for(int hx=0;hx<KB_HW;++hx) {
        uint8_t any=0;
        for(int j=0;j<KB_HB;++j) {
            uint8_t d=(uint8_t)(kb_bmp[hx][j]^kb_shown[hx][j]);
            if(d){kb_drv[hx][j]|=d;kb_shown[hx][j]=kb_bmp[hx][j];}
            any|=kb_drv[hx][j];
        }
        if(any){if(hx<lo)lo=hx;hi=hx;}
    }
    if(hi<0){kb_chg=false;kb_rect_frames=0;return true;}   // nothing to push
    kb_chg=true;kb_rx0=2*lo;kb_rx1=2*hi+2;kb_ry0=0;kb_ry1=KB_H;kb_rect_frames=KB_KEY_FRAMES;
    return true;
}
static void kb_push_done(bool full) {   // engine task, after the last frame of a push
    if(!kb_shown)return;
    if(full){memcpy(kb_shown,kb_bmp,sizeof(kb_bmp));kb_shown_valid=true;}
    memset(kb_drv,0,sizeof(kb_bmp));kb_chg=false;
}
// force: the balanced full redraw (after a clean, a window change, at start) instead of changed pixels.
static void kb_draw_all(bool force) {
    memset(kb_bmp,0,sizeof(kb_bmp));
    for(int i=0;i<kb_nkeys;++i) kb_draw_key(i,i==kb_hl);
    if(force || !kb_stage())kb_full_frames=KB_DRAW_FRAMES;
}
static void kb_push_rect(int x0,int y0,int x1,int y1) {   // portrait keyboard coords, [x0,x1) x [y0,y1)
    if(kb_stage())return;
    if(kb_rect_frames>0){x0=x0<kb_rx0?x0:kb_rx0;y0=y0<kb_ry0?y0:kb_ry0;x1=x1>kb_rx1?x1:kb_rx1;y1=y1>kb_ry1?y1:kb_ry1;}
    kb_rx0=x0;kb_ry0=y0;kb_rx1=x1;kb_ry1=y1;kb_rect_frames=KB_KEY_FRAMES;
}
static bool kb_row_active(int px) {
    if(!kb_enabled)return false;
    px-=KB_X0;if(px<0||px>=KB_W)return false;   // window row -> keyboard x
    return kb_flash>0 || kb_full_frames>0 || (kb_rect_frames>0 && px>=kb_rx0 && px<kb_rx1);
}
// Keyboard part of a panel row (panel columns 432..959 -> 132 bus bytes) for portrait x px.
static void kb_row(int px,uint8_t* out) {
    px-=KB_X0;   // window row -> keyboard x (kb_row_active checked the range)
    if(kb_flash>0) {   // white, black, white (counting down)
        bool blk=kb_flash<=2*KB_FLASH_FRAMES && kb_flash>KB_FLASH_FRAMES;
        uint16_t v=blk?e_lutb[0xff]:e_lutw[0xff];
        for(int j=0;j<KB_H/8;++j){*out++=(uint8_t)v;*out++=(uint8_t)(v>>8);}
        return;
    }
    const uint8_t* row=kb_bmp[px/2];
    bool full=kb_full_frames>0;
    const uint8_t* drv=(!full && kb_chg)?kb_drv[px/2]:NULL;   // changed-pixel push: only these pixels
    // Balance. A full redraw drives every keyboard pixel, changed or not, so with a short kick the
    // unchanged background still got a net push one way on every redraw and greyed. Half the frames
    // opposite, half toward the image: zero net drive on unchanged pixels; changed ones switch in the
    // second half. A key-tap redraw inverts the whole key (every pixel changes): a short kick.
    bool kick=full?(e_balance>0 && kb_full_frames>KB_DRAW_FRAMES/2)
                  :kb_rect_frames>KB_KEY_FRAMES-e_kick_frames(KB_KEY_FRAMES);
    for(int j=0;j<KB_H/8;++j) {               // 8 panel columns per step = 4 half-res bits
        uint8_t half=(uint8_t)((row[j>>1]>>((j&1)*4))&0x0f);
        uint8_t bits=kb_dbl[half];
        uint8_t mask=0xff;
        if(drv)mask=kb_dbl[(drv[j>>1]>>((j&1)*4))&0x0f];
        else if(!full) {
            int c0=j*8;mask=0;
            for(int b=0;b<8;++b){int c=c0+b;if(c>=kb_ry0&&c<kb_ry1)mask|=(uint8_t)(1u<<b);}
        }
        uint8_t blk=bits&mask, wht=(uint8_t)~bits&mask;
        if(kick){uint8_t x=blk;blk=wht;wht=x;}   // balance: opposite first
        uint16_t v=e_lutb[blk]|e_lutw[wht];
        *out++=(uint8_t)v;*out++=(uint8_t)(v>>8);
    }
}
// Key bytes go to Linux on the panel's own interface (ESP_EPD_IF); the /dev/epd driver queues them
// and epd-shell feeds them to the shell, which echoes them back to the panel like any typing.
static unsigned kb_dropped;
static void kb_emit(const char* s,size_t n) {
    if(!n || !to_host_queue[PRIO_Q_MID]){++kb_dropped;return;}
    uint8_t* buf=malloc(n);
    if(!buf){++kb_dropped;return;}
    memcpy(buf,s,n);
    interface_buffer_handle_t h;
    memset(&h,0,sizeof(h));
    h.if_type=ESP_EPD_IF;h.if_num=0;h.payload_len=(uint16_t)n;h.payload=buf;
    h.wlan_buf_handle=buf;h.free_buf_handle=free;
    if(xQueueSend(to_host_queue[PRIO_Q_MID],&h,pdMS_TO_TICKS(20))!=pdTRUE){free(buf);++kb_dropped;}
}
static void kb_press(int i) {
    const KbKey* k=&kb_keys[i];
    char out[4];size_t n=0;bool redraw=false;
    switch(k->kind) {
    case K_CHAR: {
        char c=kbl_chars[kb_layer][k->row][k->col];
        if(c>=KBA_LEFT&&c<=KBA_RIGHT){out[n++]=0x1b;out[n++]='[';out[n++]="DBAC"[c-KBA_LEFT];break;}   // 123's arrows
        if(kb_ctrl){c=(char)(c&0x1f);kb_ctrl=false;redraw=true;}
        out[n++]=c;
        if(kb_layer==KBL_UPPER){kb_layer=KBL_ABC;redraw=true;}
        break;
    }
    case K_SHIFT: case K_SYM: kb_layer=kbl_next_layer(kb_layer,kb_lk(k));redraw=true;break;
    case K_CTRL: kb_ctrl=!kb_ctrl;redraw=true;break;
    case K_BKSP: out[n++]=0x7f;break;
    case K_ENTER: out[n++]='\r';break;
    case K_TAB: out[n++]='\t';break;
    case K_ESC: out[n++]=0x1b;break;
    case K_SPACE: out[n++]=' ';break;
    default: out[n++]=0x1b;out[n++]='[';out[n++]="DBAC"[k->kind-K_LEFT];break;
    }
    if(n)kb_emit(out,n);
    if(redraw){kb_hl=-1;kb_draw_all(false);return;}
    if(kb_hl==i){kb_hl_until=esp_timer_get_time()+150000;return;}   // repeat / same key again: no redraw
    if(kb_hl>=0 && kb_hl!=i){const KbKey* o=&kb_keys[kb_hl];kb_draw_key(kb_hl,false);kb_push_rect(o->x,o->y,o->x+o->w,o->y+o->h);}
    kb_hl=i;kb_draw_key(i,true);kb_push_rect(k->x,k->y,k->x+k->w,k->y+k->h);
    kb_hl_until=esp_timer_get_time()+150000;
}
static void pad_service(void) {   // engine task: report held-button changes and show them
    uint32_t now=kb_pad?pad_touch:0, diff=now^pad_held;
    if(!diff)return;
    char out[3*14];size_t n=0;
    for(int id=0;id<14;++id) if(diff>>id&1) {
        out[n++]=0x1b;out[n++]='G';out[n++]=(char)((now>>id&1)?'a'+id:'A'+id);
    }
    kb_emit(out,n);
    pad_held=now;
    if(e_full)return;   // full screen: the program draws its own buttons
    for(int i=0;i<kb_nkeys;++i) {
        const KbKey* k=&kb_keys[i];
        if(k->kind<K_PAD || !(diff>>(k->kind-K_PAD)&1))continue;
        kb_draw_key(i,(now>>(k->kind-K_PAD))&1);kb_push_rect(k->x,k->y,k->x+k->w,k->y+k->h);
    }
}
static void kb_service(void) {    // engine task: apply presses and end highlights
    if(full_tap){full_tap=false;kb_emit("q",1);}
    if(req_pad>=0) {
        bool want=req_pad!=0;req_pad=-1;
        if(want!=kb_pad) {
            pad_touch=0;pad_held=0;   // no release bytes: the program that wanted them has left
            kb_pad=want;kb_hl=-1;
            if(kb_pad)pad_layout();else{kb_layout();kb_layer=0;kb_ctrl=false;}
            if(kb_enabled){kb_flash=3*KB_FLASH_FRAMES;kb_draw_all(false);}   // the redraw runs after the flash
        }
    }
    if(kb_pad){pad_service();return;}
    int i=kb_req_key;
    if(i>=0){kb_req_key=-1;if(kb_enabled&&i<kb_nkeys)kb_press(i);}
    if(kb_hl>=0 && esp_timer_get_time()>=kb_hl_until) {
        const KbKey* k=&kb_keys[kb_hl];kb_draw_key(kb_hl,false);kb_push_rect(k->x,k->y,k->x+k->w,k->y+k->h);kb_hl=-1;
    }
}
static int kb_hit(int tx,int ty) {   // touch (portrait) coordinates -> key index or -1
    int x=tx-KB_X0, y=ty-KB_Y0;
    if(x<0)x=0;
    if(x>=KB_W)x=KB_W-1;
    for(int i=0;i<kb_nkeys;++i){const KbKey* k=&kb_keys[i];if(x>=k->x&&x<k->x+k->w&&y>=k->y&&y<k->y+k->h)return i;}
    return -1;
}
static bool e_frame(void) {   // returns whether any row carried a real change
    int64_t t0=esp_timer_get_time();
    unsigned rows=0;int k=0;bool changed=false;
    e_pix_all=false;
    if(req_refresh && (!e_pix || e_pix_even)) {   // pbrefresh: a full push of every pixel, no flash
        req_refresh=false;
        if(e_pix){e_pix_all=true;for(int r=0;r<E_WROWS;++r)e_rowcnt[r]=1;}
    }
    const uint32_t tpu=esp_rom_get_cpu_ticks_per_us()?esp_rom_get_cpu_ticks_per_us():240;
    const uint32_t pace=(e_grey && e_pix && e_row_us>0)?(uint32_t)e_row_us*tpu:0;
    if(pace) {   // start scans a fixed period apart: rows + 2 ms for the gate start and the extra rows
        const uint32_t period=pace*E_WROWS+2000u*tpu;
        int32_t early=(int32_t)(e_pace_next-esp_cpu_get_cycle_count());
        if(early>0 && (uint32_t)early<=period)while((int32_t)(esp_cpu_get_cycle_count()-e_pace_next)<0){}
        else e_pace_next=esp_cpu_get_cycle_count();   // late or idle: start the schedule again from now
        e_pace_next+=period;
    }
    e_frame_start();
    const uint32_t pace0=esp_cpu_get_cycle_count();
#define E_PACE(r) do{if(pace){uint32_t due=pace0+(uint32_t)(r)*pace;while((int32_t)(esp_cpu_get_cycle_count()-due)<0){}}}while(0)
    for(int r=0;r<E_WROWS;++r) {
        if(e_dirty[r]) {
            // A tidy pass part-way through (its first half pushes the opposite way) must not be cut off:
            // rows stopped after the opposite half kept a net opposite push and showed as grey bands.
            // Give the row as many toward frames as it had opposite ones, then start the new push
            // (at most half the tidy, ~2 frames, later).
            int tc=e_tidycnt[r], tn=e_tidy_frames;
            if(e_balance>0 && tc>0 && tc<tn) {if(tc>(tn+1)/2)e_tidycnt[r]=(uint8_t)(tn-tc);}
            else {e_dirty[r]=0;e_rowcnt[r]=e_pix?1:(uint8_t)(e_gfx?e_gfx_push_frames:e_push_frames);e_tidycnt[r]=0;}   // (re)start the push
        }
        int px=(e_rot&1)?(E_WROWS-1-r):r;
        bool kb=kb_row_active(px);
        if(!e_rowcnt[r] && !e_tidycnt[r] && !kb){E_PACE(r);e_send(e_zero);continue;}
        uint8_t* b=e_buf[k];
        if(e_rowcnt[r] && e_pix) {e_rowcnt[r]=(e_grey?e_row_pix_grey:e_row_pix)(r,b+e_col0/4,e_pix_even)?1:0;changed=true;}
        else if(e_rowcnt[r]) {
            int n=e_gfx?e_gfx_push_frames:e_push_frames, rem=--e_rowcnt[r];
            e_row(r,b+e_col0/4,rem==0,false,rem>=n-e_kick_frames(n));changed=true;
        }
        else if(e_tidycnt[r]) {   // balanced like a full keyboard redraw: the first half of the frames push
            // the opposite way, so unchanged pixels get no net drive. One-way tidy pushes left charge that
            // greyed the white background within minutes once the window was full width.
            int rem=--e_tidycnt[r];
            e_row(r,b+e_col0/4,false,true,e_balance>0 && rem>=(e_tidy_frames+1)/2);
        }
        else memset(b+e_col0/4,0,(size_t)p_wcols/4);
        if(kb_enabled) {if(kb)kb_row(px,b+E_WCOLS/4);else memset(b+E_WCOLS/4,0,KB_H/4);}
        E_PACE(r);
        e_send(b);k^=1;++rows;
    }
#undef E_PACE
    e_frame_end();
    if(!e_pix_even && ++e_pix_pair>=e_gfx_hold)e_pix_pair=0;
    e_pix_even=!e_pix_even;
    if(kb_flash>0)--kb_flash;
    else {
        if(kb_full_frames>0 && !--kb_full_frames)kb_push_done(true);
        if(kb_rect_frames>0 && !--kb_rect_frames && kb_chg)kb_push_done(false);
    }
    e_frame_us=esp_timer_get_time()-t0;e_rows_last=rows;++e_frames;
    return changed;
}
// Push the whole window to one color for n frames (code 0x55 black, 0xAA white).
static void e_push(uint8_t code,int n) {   // all 960 columns in full screen or switching in/out of it
    const bool wide=e_clear_wide||e_full;
    for(int i=0;i<2;++i){memset(e_buf[i],0,E_ROW_BYTES);memset(e_buf[i]+(wide?0:e_col0/4),code,wide?F_WCOLS/4:E_WCOLS/4);}
    for(int f=0;f<n;++f){e_frame_start();for(int r=0;r<E_WROWS;++r)e_send(e_buf[r&1]);e_frame_end();}
    for(int i=0;i<2;++i)memset(e_buf[i],0,E_ROW_BYTES);
}
static void e_state_white(void) {   // panel window is white and settled
    const size_t ps=(size_t)E_WROWS*p_sw*4;
    memset(pC,0,ps);memset(pM,0,ps);
    if(e_pix && pP)memset(pP,0,ps);   // counter bit 1
    if(e_grey)memset(pGC,0,F_PLANE*4);   // all white: nothing is grey (targets stay, pushed again)
    memset(e_rowcnt,0,sizeof(e_rowcnt));memset(e_tidycnt,0,sizeof(e_tidycnt));for(int r=0;r<E_WROWS;++r)e_dirty[r]=1;
}
static void e_gfx_apply(void);   // pixel mode, below
static void e_task_fn(void* arg) {
    (void)arg;
    int64_t idle_since=esp_timer_get_time();
    unsigned burst=0;
    for(;;) {
        if(req_clk && !e_powered) {
            int v=req_clk;req_clk=0;
            if(v>=2&&v<=40){e_clk=v;e_set_pclk(v);}
            cur_clk=e_clk;
        }
        if(req_full>=0) {   // full screen on/off (pb_gfx waits for e_full to follow)
            bool want=req_full!=0;req_full=-1;
            if(want!=e_full) {
                if(want) {
                    uint32_t* f=(uint32_t*)CORE0_FULL_BASE;
                    memset(f,0,4*F_PLANE*4);
                    pT=f;pC=f+F_PLANE;pM=f+2*F_PLANE;pP=f+3*F_PLANE;p_sw=F_SW;p_wcols=F_WCOLS;
                    kb_saved_enabled=kb_enabled;kb_enabled=false;kb_hl=-1;
                } else {
                    // eP and the keyboard copies shared the slice: reset them.
                    e_planes_normal();
                    if(eP)memset(eP,0,E_PLANE*4);
                    memset(eM,0,E_PLANE*4);
                    if(kb_drv)memset(kb_drv,0,sizeof(kb_bmp));
                    kb_shown_valid=false;kb_enabled=kb_saved_enabled;
                }
                for(int r=0;r<E_WROWS;++r){e_rowcnt[r]=0;e_tidycnt[r]=0;e_dirty[r]=1;}
                e_grey=0;
                e_full=want;e_clear_wide=true;req_clear=true;   // clean the whole panel, both ways
            }
        }
        // pbgrey=N (between frames, so rows never see half-set planes). pbgfx=3 then pbgrey=N arrive
        // together, before per-pixel drive (switched on further down) has followed: keep the request
        // until it has, or it is silently dropped (greytest ran in black and white that way).
        if(req_grey>0 && e_gfx && gfx_pix && !e_pix){if(e_task)xTaskNotifyGive(e_task);}
        else if(req_grey>=0) {
            int v=req_grey;req_grey=-1;
            if(v && e_full && e_pix && g_linux_core0_grey) {
                if(!e_grey) {
                    pGT=(uint32_t*)CORE0_GREY_BASE;pGC=pGT+GREY_SLOT_WORDS;
                    memset(pGT,0,F_PLANE*4);memset(pGC,0,F_PLANE*4);
                }
                e_grey=v;
            } else if(!v && e_grey) {e_grey=0;req_refresh=true;}   // greys back to their black/white side
        }
        if(req_win>=0 && !e_powered) {
            e_col0=req_win;req_win=-1;for(int i=0;i<2;++i)memset(e_buf[i],0,E_ROW_BYTES);e_state_white();
            kb_enabled=e_col0==0;if(kb_enabled)kb_draw_all(true);   // the keyboard needs the window at the top
        }
        if(req_clear) {
            req_clear=false;e_power(true);
            const uint8_t B=(e_swap&1)?0xAA:0x55, W=(e_swap&1)?0x55:0xAA;
            int nf=e_clear_frames?e_clear_frames:8;   // pbclear=N (films, at scene cuts): N per phase
            int cycles=e_clear_cycles>1?e_clear_cycles:1;e_clear_cycles=0;
            for(int c=0;c<cycles;++c){e_push(W,nf);e_push(B,nf);}
            e_push(W,nf);e_clear_wide=false;e_state_white();
            if(kb_enabled && !e_clear_frames)kb_draw_all(true);   // a short clean leaves the keyboard alone
            e_clear_frames=0;
            idle_since=esp_timer_get_time();
        }
        {   // per-pixel drive on/off. Switch at once: waiting for every row to finish its push never
            // happened while frames kept arriving (each restarts rows). Rows mid-push are re-checked
            // from scratch; at worst a pixel caught mid-push is left a little gray, once.
            bool want=e_gfx && gfx_pix;
            if(want!=e_pix) {
                memset(pM,0,(size_t)E_WROWS*p_sw*4);if(pP)memset(pP,0,(size_t)E_WROWS*p_sw*4);
                for(int r=0;r<E_WROWS;++r){e_rowcnt[r]=0;e_dirty[r]=1;}
                e_pix=want;
            }
        }
        kb_service();
        e_gfx_apply();
        bool any=kb_flash>0||kb_full_frames>0||kb_rect_frames>0||req_refresh;
        for(int r=0;r<E_WROWS && !any;++r)any=e_dirty[r]||e_rowcnt[r]||e_tidycnt[r];
        if(req_download){e_power(false);pb_download_reset();}   // panel high voltage off first
        if(req_poweroff && (!any || esp_timer_get_time()-req_poweroff_at>3000000)) {
            // Drawing has finished (or 3 s passed): leave the panel unpowered, then cut power.
            req_poweroff=false;e_power(false);pb_power_off_pulse();
            pb_console_write((const uint8_t*)pb_still_on,sizeof(pb_still_on)-1);   // only if we survived
            continue;
        }
        if(!any) {
            int64_t now=esp_timer_get_time();
            if(e_crumb_magic==E_CRUMB_MAGIC && now-e_started_us>5000000)e_crumb_magic=0;
            if(e_untidy && e_tidy_ms>0 && !e_grey && now-e_last_change>=(int64_t)e_tidy_ms*1000) {
                e_untidy=false;++e_tidies;
                // Only the rows and words that changed (see e_mark); nothing marked: the whole window.
                bool none=e_clo>e_chi;
                e_tlo=none?0:e_clo;e_thi=none?255:e_chi;
                for(int r=0;r<E_WROWS;++r)if(none || e_chg_rows[r>>3]>>(r&7)&1)e_tidycnt[r]=(uint8_t)e_tidy_frames;
                memset(e_chg_rows,0,sizeof(e_chg_rows));e_clo=255;e_chi=0;
                continue;
            }
            if(e_powered && (e_settle_left>0 || e_scan_idle)) {   // settle / hold with neutral frames
                e_neutral_frame();
                if(e_settle_left>0)--e_settle_left;
                idle_since=esp_timer_get_time();
                if(++burst%8==0)vTaskDelay(1);
                continue;
            }
            if(e_powered && !e_keep_on && !(e_untidy && e_tidy_ms>0) && now-idle_since>1000000)e_power(false);
            burst=0;
            ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(50));
            continue;
        }
        if(e_crumb_magic==E_CRUMB_MAGIC && e_crumb_step<7)e_crumb(7);
        e_power(true);
        if(e_frame()){e_untidy=true;e_last_change=esp_timer_get_time();}
        e_settle_left=e_settle_frames;   // drawing (or tidy) happened: settle again afterwards
        if(e_crumb_magic==E_CRUMB_MAGIC && esp_timer_get_time()-e_started_us>5000000)e_crumb_magic=0;
        idle_since=esp_timer_get_time();
        if(++burst%8==0)vTaskDelay(1);   // let lower-priority core-0 tasks and IDLE run
    }
}
static void e_px(int r,int c,int on) {
    uint8_t* p=(uint8_t*)eT+r*E_SW*4+(c>>3);uint8_t m=(uint8_t)(1u<<(c&7));
    if(on)*p|=m;else *p&=(uint8_t)~m;
}
// Portrait cell (cx,cy): 7x16 px, the 8x8 font doubled vertically (bit 7 dropped: only '_' and '*'
// use it, losing one edge pixel). Portrait x runs along the
// window's 540 rows, portrait y along its 432 columns; pbrot flips either axis.
// 5x7 font for the 90-column mode: glyphs 0-127 of Adafruit-GFX src/glcdfont.c ("classic" font),
// column-major, 5 bytes per glyph, bit 0 = top row, 8 rows incl. descenders. License:
//   Software License Agreement (BSD License)
//
//   Copyright (c) 2012 Adafruit Industries.  All rights reserved.
//
//   Redistribution and use in source and binary forms, with or without
//   modification, are permitted provided that the following conditions are met:
//
//   - Redistributions of source code must retain the above copyright notice,
//     this list of conditions and the following disclaimer.
//   - Redistributions in binary form must reproduce the above copyright notice,
//     this list of conditions and the following disclaimer in the documentation
//     and/or other materials provided with the distribution.
//
//   THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
//   AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
//   IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
//   ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
//   LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
//   CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
//   SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
//   INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
//   CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
//   ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
//   POSSIBILITY OF SUCH DAMAGE.
static const uint8_t font5x7[128][5] = {
    {0x00,0x00,0x00,0x00,0x00},
    {0x3E,0x5B,0x4F,0x5B,0x3E},
    {0x3E,0x6B,0x4F,0x6B,0x3E},
    {0x1C,0x3E,0x7C,0x3E,0x1C},
    {0x18,0x3C,0x7E,0x3C,0x18},
    {0x1C,0x57,0x7D,0x57,0x1C},
    {0x1C,0x5E,0x7F,0x5E,0x1C},
    {0x00,0x18,0x3C,0x18,0x00},
    {0xFF,0xE7,0xC3,0xE7,0xFF},
    {0x00,0x18,0x24,0x18,0x00},
    {0xFF,0xE7,0xDB,0xE7,0xFF},
    {0x30,0x48,0x3A,0x06,0x0E},
    {0x26,0x29,0x79,0x29,0x26},
    {0x40,0x7F,0x05,0x05,0x07},
    {0x40,0x7F,0x05,0x25,0x3F},
    {0x5A,0x3C,0xE7,0x3C,0x5A},
    {0x7F,0x3E,0x1C,0x1C,0x08},
    {0x08,0x1C,0x1C,0x3E,0x7F},
    {0x14,0x22,0x7F,0x22,0x14},
    {0x5F,0x5F,0x00,0x5F,0x5F},
    {0x06,0x09,0x7F,0x01,0x7F},
    {0x00,0x66,0x89,0x95,0x6A},
    {0x60,0x60,0x60,0x60,0x60},
    {0x94,0xA2,0xFF,0xA2,0x94},
    {0x08,0x04,0x7E,0x04,0x08},
    {0x10,0x20,0x7E,0x20,0x10},
    {0x08,0x08,0x2A,0x1C,0x08},
    {0x08,0x1C,0x2A,0x08,0x08},
    {0x1E,0x10,0x10,0x10,0x10},
    {0x0C,0x1E,0x0C,0x1E,0x0C},
    {0x30,0x38,0x3E,0x38,0x30},
    {0x06,0x0E,0x3E,0x0E,0x06},
    {0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x5F,0x00,0x00},
    {0x00,0x07,0x00,0x07,0x00},
    {0x14,0x7F,0x14,0x7F,0x14},
    {0x24,0x2A,0x7F,0x2A,0x12},
    {0x23,0x13,0x08,0x64,0x62},
    {0x36,0x49,0x56,0x20,0x50},
    {0x00,0x08,0x07,0x03,0x00},
    {0x00,0x1C,0x22,0x41,0x00},
    {0x00,0x41,0x22,0x1C,0x00},
    {0x2A,0x1C,0x7F,0x1C,0x2A},
    {0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x80,0x70,0x30,0x00},
    {0x08,0x08,0x08,0x08,0x08},
    {0x00,0x00,0x60,0x60,0x00},
    {0x20,0x10,0x08,0x04,0x02},
    {0x3E,0x51,0x49,0x45,0x3E},
    {0x00,0x42,0x7F,0x40,0x00},
    {0x72,0x49,0x49,0x49,0x46},
    {0x21,0x41,0x49,0x4D,0x33},
    {0x18,0x14,0x12,0x7F,0x10},
    {0x27,0x45,0x45,0x45,0x39},
    {0x3C,0x4A,0x49,0x49,0x31},
    {0x41,0x21,0x11,0x09,0x07},
    {0x36,0x49,0x49,0x49,0x36},
    {0x46,0x49,0x49,0x29,0x1E},
    {0x00,0x00,0x14,0x00,0x00},
    {0x00,0x40,0x34,0x00,0x00},
    {0x00,0x08,0x14,0x22,0x41},
    {0x14,0x14,0x14,0x14,0x14},
    {0x00,0x41,0x22,0x14,0x08},
    {0x02,0x01,0x59,0x09,0x06},
    {0x3E,0x41,0x5D,0x59,0x4E},
    {0x7C,0x12,0x11,0x12,0x7C},
    {0x7F,0x49,0x49,0x49,0x36},
    {0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x41,0x3E},
    {0x7F,0x49,0x49,0x49,0x41},
    {0x7F,0x09,0x09,0x09,0x01},
    {0x3E,0x41,0x41,0x51,0x73},
    {0x7F,0x08,0x08,0x08,0x7F},
    {0x00,0x41,0x7F,0x41,0x00},
    {0x20,0x40,0x41,0x3F,0x01},
    {0x7F,0x08,0x14,0x22,0x41},
    {0x7F,0x40,0x40,0x40,0x40},
    {0x7F,0x02,0x1C,0x02,0x7F},
    {0x7F,0x04,0x08,0x10,0x7F},
    {0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06},
    {0x3E,0x41,0x51,0x21,0x5E},
    {0x7F,0x09,0x19,0x29,0x46},
    {0x26,0x49,0x49,0x49,0x32},
    {0x03,0x01,0x7F,0x01,0x03},
    {0x3F,0x40,0x40,0x40,0x3F},
    {0x1F,0x20,0x40,0x20,0x1F},
    {0x3F,0x40,0x38,0x40,0x3F},
    {0x63,0x14,0x08,0x14,0x63},
    {0x03,0x04,0x78,0x04,0x03},
    {0x61,0x59,0x49,0x4D,0x43},
    {0x00,0x7F,0x41,0x41,0x41},
    {0x02,0x04,0x08,0x10,0x20},
    {0x00,0x41,0x41,0x41,0x7F},
    {0x04,0x02,0x01,0x02,0x04},
    {0x40,0x40,0x40,0x40,0x40},
    {0x00,0x03,0x07,0x08,0x00},
    {0x20,0x54,0x54,0x78,0x40},
    {0x7F,0x28,0x44,0x44,0x38},
    {0x38,0x44,0x44,0x44,0x28},
    {0x38,0x44,0x44,0x28,0x7F},
    {0x38,0x54,0x54,0x54,0x18},
    {0x00,0x08,0x7E,0x09,0x02},
    {0x18,0xA4,0xA4,0x9C,0x78},
    {0x7F,0x08,0x04,0x04,0x78},
    {0x00,0x44,0x7D,0x40,0x00},
    {0x20,0x40,0x40,0x3D,0x00},
    {0x7F,0x10,0x28,0x44,0x00},
    {0x00,0x41,0x7F,0x40,0x00},
    {0x7C,0x04,0x78,0x04,0x78},
    {0x7C,0x08,0x04,0x04,0x78},
    {0x38,0x44,0x44,0x44,0x38},
    {0xFC,0x18,0x24,0x24,0x18},
    {0x18,0x24,0x24,0x18,0xFC},
    {0x7C,0x08,0x04,0x04,0x08},
    {0x48,0x54,0x54,0x54,0x24},
    {0x04,0x04,0x3F,0x44,0x24},
    {0x3C,0x40,0x40,0x20,0x7C},
    {0x1C,0x20,0x40,0x20,0x1C},
    {0x3C,0x40,0x30,0x40,0x3C},
    {0x44,0x28,0x10,0x28,0x44},
    {0x4C,0x90,0x90,0x90,0x7C},
    {0x44,0x64,0x54,0x4C,0x44},
    {0x00,0x08,0x36,0x41,0x00},
    {0x00,0x00,0x77,0x00,0x00},
    {0x00,0x41,0x36,0x08,0x00},
    {0x02,0x01,0x02,0x04,0x02},
    {0x3C,0x26,0x23,0x26,0x3C},
};
// 90 columns: 6-px cells with the 5x7 font (5 glyph columns + 1 spacing column), rows doubled.
static void e_cell(int cx,int cy,uint8_t ch,bool inv,unsigned cols) {
    unsigned c7=ch<128?ch:'?';
    bool narrow=cols>(E_WROWS/7);
    int cw=narrow?6:7;
    for(int gx=0;gx<cw;++gx) {
        int px=cx*cw+gx, r=(e_rot&1)?(E_WROWS-1-px):px;
        for(int gy=0;gy<16;++gy) {
            int py=cy*16+gy, c=(e_rot&2)?(E_WCOLS-1-py):py;
            int on=narrow?(gx<5?(font5x7[c7][gx]>>(gy>>1))&1:0):(font8x8_basic[c7][gy>>1]>>gx)&1;
            e_px(r,c,on^(inv?1:0));
        }
        e_dirty[r]=1;
    }
}
static void e_render(const PbTerminal* t) {
    unsigned cx=t->x<t->cols?t->x:t->cols-1, cy=t->y<PB_ROWS?t->y:PB_ROWS-1;
    bool changed=false;
    for(unsigned y=0;y<PB_ROWS;++y) for(unsigned x=0;x<t->cols;++x) {
        PbCell want=t->cells[y][x];
        if(t->cursor_visible && x==cx && y==cy)want.inverse=!want.inverse;
        want.inverse=want.inverse?1:0;
        if(e_shown_valid && e_shown[y][x].ch==want.ch && e_shown[y][x].inverse==want.inverse)continue;
        e_cell((int)x,(int)y,want.ch,want.inverse,t->cols);e_shown[y][x]=want;changed=true;
    }
    e_shown_valid=true;
    if(changed && e_task)xTaskNotifyGive(e_task);
}
// ---- pixel mode -----------------------------------------------------------------------------
// ESC ] pbgfx=1 BEL: pixels own the 480x432 portrait window, centered in the terminal's 540 px
// (white to start); the terminal keeps
// its text but stops drawing. ESC ] pbgfx=0 BEL: back to the terminal, redrawn in full.
// Pixel packet = one /dev/epd write: "ESC _ p x", u16 x0, u8 yb, u8 nb, u16 ncols (little endian),
// then ncols columns of nb bytes. Column i is portrait x = x0+i; bit k of its byte j is the pixel at
// portrait y = (yb+j)*8+k; 1 = black. A portrait column is one engine row.
// Packets draw into a staging plane (eP, same layout as eT). ESC ] pbsync BEL ends a frame: the
// engine copies the staged frame into eT once every row of the previous frame has finished its
// pushes, so the panel only shows settled frames (smear test: a frame interval shorter than the
// 4-push drive time smears; fewer pushes give faint blacks). Frames finished while one is still
// driving are merged: the newest wins. Without the staging plane (no SRAM) packets go to eT.
static volatile bool req_term_redraw, gfx_commit;
static unsigned gfx_pkts, gfx_cols, gfx_bad, gfx_syncs, gfx_shown;
static int64_t gfx_sync_at, gfx_wait_us, gfx_wait_max;   // finished frame -> shown (waiting for the last one)
// ESC ] pbgfxack=1 BEL: when a finished frame starts driving, send the program ESC G ! (rows
// changed: the panel is busy for gfxframes frames) or ESC G . (nothing changed: ready now), so it
// can time its next frame to arrive as this one settles. Off again with pbgfx=0.
static volatile bool gfx_ack;
// ESC ] pbtouch=1 BEL (pixel mode, full screen): send the program where the fingers are, and
// ESC ] pbtilt=1 BEL: send it accelerometer readings. Both off again with pbgfx=0. See touch_task.
static volatile bool tp_raw, tp_tilt;
static char imu_state[96]="not started";
static void e_px_in(uint32_t* plane,int r,int c,int on) {
    uint8_t* p=(uint8_t*)plane+r*p_sw*4+(c>>3);uint8_t m=(uint8_t)(1u<<(c&7));
    if(on)*p|=m;else *p&=(uint8_t)~m;
}
// Copy one packet column into a plane row; returns whether it changed. src NULL: clear those bits.
static bool e_col_in(uint32_t* plane,int r,unsigned yb,unsigned nb,const uint8_t* src) {
    uint8_t* row=(uint8_t*)plane+r*p_sw*4;
    if(!(e_rot&2)) {
        if(src?!memcmp(row+yb,src,nb):!memcmp(row+yb,e_zero,nb))return false;
        if(src)memcpy(row+yb,src,nb);else memset(row+yb,0,nb);
    } else {
        for(unsigned b=0;b<nb*8;++b)e_px_in(plane,r,p_wcols-1-(int)(yb*8+b),src?(src[b>>3]>>(b&7))&1:0);
    }
    return true;
}
// ESC _ px: one bit per pixel (1 = black). ESC _ pg (grey on): per column nb bytes of that bit, then
// nb bytes of the grey bit (see pGT); without grey only the first half is used.
static bool pb_pixels(const uint8_t* d,size_t n) {
    if(n<10 || d[0]!=0x1b || d[1]!='_' || d[2]!='p' || (d[3]!='x' && d[3]!='g'))return false;
    if(!e_on || !e_gfx){++gfx_bad;return true;}
    unsigned x0=d[4]|(unsigned)d[5]<<8, yb=d[6], nb=d[7], nc=d[8]|(unsigned)d[9]<<8;
    const uint8_t* p=d+10;
    const unsigned step=d[3]=='g'?2*nb:nb;
    if(!nb || n-10<(size_t)nc*step || (int)(yb+nb)*8>p_wcols || x0+nc>(unsigned)gfx_w){++gfx_bad;return true;}
    bool direct=!eP||gfx_pix;   // per-pixel drive (or no SRAM for staging): straight into eT
    uint32_t* plane=direct?pT:eP;   // full screen is always direct (per-pixel drive)
    uint32_t* gplane=e_grey && e_full?pGT:NULL;   // only the engine task changes these, between frames
    for(unsigned i=0;i<nc;++i,p+=step) {
        int px=gfx_x0+(int)(x0+i), r=(e_rot&1)?(E_WROWS-1-px):px;
        bool ch=e_col_in(plane,r,yb,nb,p);
        if(gplane && e_col_in(gplane,r,yb,nb,step>nb?p+nb:NULL))ch=true;
        if(!ch)continue;
        if(direct)e_dirty[r]=1;
        ++gfx_cols;
    }
    ++gfx_pkts;
    if(direct && e_task)xTaskNotifyGive(e_task);
    return true;
}
// Engine task: show the staged frame if one is complete and the previous one has settled.
static void e_gfx_apply(void) {
    if(!gfx_commit || !e_gfx || !eP)return;
    if(gfx_pix) {   // packets already went into eT: the frame is being taken; ready for the next one
        gfx_commit=false;
        if(gfx_ack)kb_emit("\033G.",3);
        ++gfx_shown;
        return;
    }
    for(int r=0;r<E_WROWS;++r)if(e_dirty[r]||e_rowcnt[r])return;
    gfx_commit=false;
    bool changed=false;
    for(int r=0;r<E_WROWS;++r) {
        uint32_t *src=eP+r*E_SW, *dst=eT+r*E_SW;
        if(memcmp(src,dst,E_SW*4)){memcpy(dst,src,E_SW*4);e_dirty[r]=1;changed=true;}
    }
    if(gfx_ack)kb_emit(changed?"\033G!":"\033G.",3);
    ++gfx_shown;
    int64_t w=esp_timer_get_time()-gfx_sync_at;gfx_wait_us+=w;if(w>gfx_wait_max)gfx_wait_max=w;
}
// Core 0's slice of Linux's PSRAM (DT reserved-memory core0-mem, 64 KB at 0x3dff0000): the pixel-mode
// plane eP (27 KB) lives there instead of internal SRAM, which it drove down to ~1 KB free. Same address
// on both cores (shared MMU and data cache). Used only once the running kernel's pool driver has said
// the reservation exists (linux_mmu.c, INFO request) - an older kernel would hand those pages to programs.
#define CORE0_MEM_BASE 0x3dff0000u
#define CORE0_MEM_SIZE 0x10000u
extern bool g_linux_core0_mem;
static unsigned e_planes_in_psram;
static uint32_t* e_core0_slice(void) {
    // Only Linux's word is needed: it runs, so its PSRAM mapping exists, and its DT reserves the slice.
    // (esp_mmu_vaddr_to_paddr() here, with Linux running, hung core 0 until the watchdog reset it;
    // linux_mmu.c only calls it while Linux is parked.)
    if(!g_linux_core0_mem)return NULL;
    _Static_assert(E_PLANE*4<=CORE0_MEM_SIZE,"eP must fit in core0-mem");
    e_planes_in_psram=1;
    return (uint32_t*)CORE0_MEM_BASE;
}
// The keyboard's shown/drive copies follow eP in the slice (see kb_stage).
#define KB_SLICE_OFF ((E_PLANE*4+63u)&~63u)
_Static_assert(KB_SLICE_OFF+2*sizeof(kb_bmp)<=CORE0_MEM_SIZE,"keyboard copies must fit in core0-mem");
static void kb_slices(void) {
    if(kb_shown || !g_linux_core0_mem)return;
    uint8_t* b=(uint8_t*)CORE0_MEM_BASE+KB_SLICE_OFF;
    kb_drv=(uint8_t(*)[KB_HB])(b+sizeof(kb_bmp));memset(kb_drv,0,sizeof(kb_bmp));
    kb_shown=(uint8_t(*)[KB_HB])b;kb_shown_valid=false;
}
// Full screen on/off: the engine task swaps the planes between frames; wait for it (up to 2 s).
static bool e_full_switch(bool on) {
    req_full=on;
    if(e_task)xTaskNotifyGive(e_task);
    for(int i=0;i<400 && e_full!=on;++i)vTaskDelay(pdMS_TO_TICKS(5));
    return e_full==on;
}
static void pb_gfx(int mode) {   // IPC task: same task as the pixel packets, so ordering holds
    bool on=mode!=0;
    if(!e_on || on==e_gfx)return;
    if(!on){req_pad=0;gfx_ack=false;tp_raw=false;tp_tilt=false;req_grey=0;}   // the pad, acks, touch and tilt belong to pixel mode
    if(on) {
        // Staging plane: allocated on first use and kept (freeing it could race the engine).
        if(!eP)eP=e_core0_slice();   // Linux's reserved PSRAM slice, else internal SRAM
        if(!eP)eP=heap_caps_aligned_calloc(4,1,E_PLANE*4,MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
        if(eP)memset(eP,0,E_PLANE*4);
        pP=eP;   // not in full screen here (e_gfx was off)
        gfx_commit=false;
        gfx_pix=e_pix_wanted && eP;
        // pbgfx=3: full screen needs per-pixel drive, the window at the top and the 256 KB slice;
        // otherwise it falls back to the 540x432 window.
        bool full=mode==3 && gfx_pix && e_col0==0 && g_linux_core0_full && eP==(uint32_t*)CORE0_MEM_BASE && e_full_switch(true);
        gfx_w=(full||mode>=2)?E_WROWS:GFX_W;gfx_x0=(E_WROWS-gfx_w)/2;
        if(!full){memset(eT,0,E_PLANE*4);for(int r=0;r<E_WROWS;++r)e_dirty[r]=1;}
    }
    if(on)gfx_since=esp_timer_get_time();
    // A long pixel-mode session (a film) leaves ghosts one W/B/W doesn't clear (user: three did).
    if(!on && esp_timer_get_time()-gfx_since>60000000)e_clear_cycles=3;
    if(!on && e_full)e_full_switch(false);
    e_gfx=on;
    // Back to the terminal: a full clean first (white, black, white). Pixel mode's fast-changing
    // dither leaves the window gray, which the terminal's 4-push redraw does not clear.
    if(!on){req_term_redraw=true;req_clear=true;}
    // Into a window: clean it too. Otherwise the terminal text is only overdrawn by the per-pixel
    // push, which with fast rows (pbfast=1) is too short to erase it. Full screen cleans in
    // e_full_switch.
    else if(!e_full){req_clear=true;if(e_task)xTaskNotifyGive(e_task);}
}
static void pb_gfx_sync(void) {
    if(!e_on || !e_gfx)return;
    ++gfx_syncs;
    if(!gfx_commit)gfx_sync_at=esp_timer_get_time();   // oldest unshown finished frame
    gfx_commit=true;
    if(e_task)xTaskNotifyGive(e_task);
}
static bool e_start(char* msg,size_t n,bool clean) {
    // Clean full refresh with epdiy (skipped right after boot, which just did one), then hand the
    // bus to the engine.
    e_crumb(1);if(clean){epd_poweron();epd_clear();epd_poweroff();}
    e_crumb(2);epd_deinit();
    e_crumb(3);esp_err_t err=e_bus_init();
    if(err!=ESP_OK) {
        epd_init(&m5_papers3,&ED047TC1,EPD_LUT_1K|EPD_FEED_QUEUE_32);epd_set_lcd_pixel_clock_MHz(cur_clk);
        snprintf(msg,n,"engine: bus init failed (%s); staying on epdiy\r\n",esp_err_to_name(err));
        e_crumb_magic=0;return false;
    }
    e_crumb(4);
    const uint32_t caps=MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT;   // after epd_deinit freed epdiy's buffers
    if(!eT)eT=heap_caps_aligned_calloc(4,1,E_PLANE*4,caps);
    if(!eC)eC=heap_caps_aligned_calloc(4,1,E_PLANE*4,caps);
    if(!eM)eM=heap_caps_aligned_calloc(4,1,E_PLANE*4,caps);
    if(!eT||!eC||!eM) {
        epd_init(&m5_papers3,&ED047TC1,EPD_LUT_1K|EPD_FEED_QUEUE_32);epd_set_lcd_pixel_clock_MHz(cur_clk);
        snprintf(msg,n,"engine: no internal SRAM for planes (%u free); staying on epdiy\r\n",
                 (unsigned)heap_caps_get_free_size(caps));
        e_crumb_magic=0;return false;
    }
    e_planes_normal();memset(eT,0,E_PLANE*4);e_state_white();
    kb_layout();kb_enabled=e_col0==0;if(kb_enabled)kb_draw_all(true);
    e_crumb(5);e_build_luts();cur_clk=e_clk;e_shown_valid=false;
    if(xTaskCreatePinnedToCore(e_task_fn,"epd-engine",4096,NULL,1,&e_task,0)!=pdPASS) {
        snprintf(msg,n,"engine: task create failed\r\n");return false;
    }
    e_on=true;e_crumb(6);e_started_us=esp_timer_get_time();
    snprintf(msg,n,"engine: on, portrait %ux%d, clk %dMHz, dc pin %d\r\n",current.cols,PB_ROWS,e_clk,e_dc);
    return true;
}

#if CONFIG_HEAP_TASK_TRACKING
// Diagnostic: core 0's internal heap low point and what was allocated then. Per-task totals came
// back as one unnamed entry (Wi-Fi allocates outside task context), so this records the sizes of
// all internal blocks at the low point, grouped by size, and the same at the first sample after
// boot settles (30 s) as a baseline. A high-priority watcher samples every tick. pbmem prints both.
#define HB_MAX 256
#define HG_MAX 10
typedef struct { uint32_t size, count; } hgrp_t;
static hgrp_t hg_low[HG_MAX], hg_base[HG_MAX];
static int hg_low_n, hg_base_n;
static unsigned hb_low_blocks, hb_base_blocks;
static size_t ht_low=SIZE_MAX, ht_base;
static int64_t ht_at;
static heap_task_block_t hb_blocks[HB_MAX];
static unsigned heap_groups(hgrp_t* g,int* gn) {   // snapshot internal blocks, group by size (top HG_MAX)
    static heap_task_totals_t totals[24];
    size_t n=0;
    heap_task_info_params_t p={0};
    p.caps[0]=MALLOC_CAP_INTERNAL;p.mask[0]=MALLOC_CAP_INTERNAL;
    p.totals=totals;p.num_totals=&n;p.max_totals=24;
    p.blocks=hb_blocks;p.max_blocks=HB_MAX;
    size_t nb=heap_caps_get_per_task_info(&p);
    if(nb>HB_MAX)nb=HB_MAX;
    static hgrp_t all[HB_MAX];
    int m=0;
    for(size_t i=0;i<nb;++i) {
        uint32_t sz=hb_blocks[i].size;int j=0;
        while(j<m && all[j].size!=sz)++j;
        if(j==m){all[m].size=sz;all[m].count=0;++m;}
        ++all[j].count;
    }
    for(int a=0;a<m;++a)for(int b=a+1;b<m;++b)
        if(all[b].size*all[b].count>all[a].size*all[a].count){hgrp_t t=all[a];all[a]=all[b];all[b]=t;}
    *gn=m<HG_MAX?m:HG_MAX;
    memcpy(g,all,sizeof(hgrp_t)*(size_t)*gn);
    return (unsigned)nb;
}
static void heap_watch_task(void* arg) {
    (void)arg;
    bool based=false;
    for(;;) {
        vTaskDelay(1);
        size_t f=heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        if(!based && esp_timer_get_time()>30000000){based=true;ht_base=f;hb_base_blocks=heap_groups(hg_base,&hg_base_n);}
        if(f>=ht_low)continue;
        ht_low=f;ht_at=esp_timer_get_time();
        hb_low_blocks=heap_groups(hg_low,&hg_low_n);
    }
}
static int heap_fmt(char* out,size_t n,const char* what,size_t free_b,unsigned blocks,const hgrp_t* g,int gn) {
    int len=snprintf(out,n,"%s free %u, %u blocks, size x count:",what,(unsigned)free_b,blocks);
    for(int i=0;i<gn && len>0 && (size_t)len<n;++i)len+=snprintf(out+len,n-len," %ux%u",(unsigned)g[i].size,(unsigned)g[i].count);
    if(len>0 && (size_t)len<n)len+=snprintf(out+len,n-len,"\r\n");
    return len;
}
static void pb_heap_line(char* out,size_t n) {
    char what[40];
    snprintf(what,sizeof(what),"[heap] low at %us:",(unsigned)(ht_at/1000000));
    int len=heap_fmt(out,n,what,ht_low,hb_low_blocks,hg_low,hg_low_n);
    if(len>0 && (size_t)len<n)heap_fmt(out+len,n-len,"[heap] at 30s:",ht_base,hb_base_blocks,hg_base,hg_base_n);
}
#else
static void pb_heap_line(char* out,size_t n){if(n)out[0]=0;}
#endif
static void pb_mem_line(char* out,size_t n) {
    const uint32_t in=MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT;
    int len=snprintf(out,n,"[mem] internal free=%u min=%u largest=%u dma free=%u largest=%u; pixel plane in %s; last reset %d\r\n",
             (unsigned)heap_caps_get_free_size(in),(unsigned)heap_caps_get_minimum_free_size(in),
             (unsigned)heap_caps_get_largest_free_block(in),(unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
             !eP?"-":e_planes_in_psram?"PSRAM":"SRAM",(int)esp_reset_reason());
    if(len<0||(size_t)len>=n)return;
    {   // MMU entries free in the hole Linux's boot leaves (0x100-0x17f) and in the page-pool window
        // (0x140-0x17f). esp_mm's own free count doesn't see init_linux_mmap's direct writes.
        void esp_linux_mmu_stats(unsigned* pool_free,unsigned* hole_free);
        unsigned pf=0,hf=0;
        esp_linux_mmu_stats(&pf,&hf);
        int l2=snprintf(out+len,n-len,"[mmu] hole 0x100-0x17f: %u/128 entries free, pool window 0x110-0x17f: %u/112 free\r\n",hf,pf);
        if(l2<0||(size_t)(len+l2)>=n)return;
        len+=l2;
    }
    {
        int l3=snprintf(out+len,n-len,"[imu] %s\r\n",imu_state);
        if(l3<0||(size_t)(len+l3)>=n)return;
        len+=l3;
    }
    if(e_on && e_grey && e_full) {   // grey debugging: pixels still being pushed, pixels grey, rows active
        unsigned act=0,grey=0,rows=0;
        for(int r=0;r<E_WROWS;++r) {
            if(e_rowcnt[r])++rows;
            for(int w=0;w<p_sw;++w){act+=__builtin_popcount(pM[r*p_sw+w]|pP[r*p_sw+w]);grey+=__builtin_popcount(pGC[r*p_sw+w]);}
        }
        int l4=snprintf(out+len,n-len,"[grey] pushing %u px, grey %u px, active rows %u, push %d scans, wait %d, side %d, gfxhold %d, row %d us\r\n",act,grey,rows,e_grey,e_grey_hold,e_grey_side,e_gfx_hold,e_row_us);
        if(l4>0 && (size_t)(len+l4)<n)len+=l4;
    }
    if(e_on){uint32_t tpu=esp_rom_get_cpu_ticks_per_us();if(!tpu)tpu=240;   // cycle count -> us
        snprintf(out+len,n-len,"[eng] clk=%dMHz frames=%u last %u rows %u us push=%d tidy=%dms/%u rot=%d win=%d dropped=%u keys-dropped=%u\r\n"
                     "[gfx] mode=%d pix=%d grey=%d/%s push=%d staged=%d packets=%u columns=%u rejected=%u frames %u sent %u shown, wait %u ms avg %u max\r\n"
                     "[row] cpu %uMHz fast=%d sent %u skipped %u, per sent row: wait %u.%u us, start %u.%u us\r\n",
                     e_clk,e_frames,e_rows_last,(unsigned)e_frame_us,e_push_frames,e_tidy_ms,e_tidies,e_rot,e_col0,dropped_chunks,kb_dropped,
                     e_gfx?1:0,e_pix?1:0,e_grey,g_linux_core0_grey?"384K":"no",e_gfx_push_frames,eP?1:0,gfx_pkts,gfx_cols,gfx_bad,gfx_syncs,gfx_shown,
                     (unsigned)(gfx_shown?gfx_wait_us/1000/gfx_shown:0),(unsigned)(gfx_wait_max/1000),
                     (unsigned)tpu,e_fast,(unsigned)e_rows_sent,(unsigned)e_rows_skipped,
                     (unsigned)(e_rows_sent?(uint64_t)e_cyc_wait*10u/tpu/e_rows_sent/10u:0),(unsigned)(e_rows_sent?(uint64_t)e_cyc_wait*10u/tpu/e_rows_sent%10u:0),
                     (unsigned)(e_rows_sent?(uint64_t)e_cyc_tx*10u/tpu/e_rows_sent/10u:0),(unsigned)(e_rows_sent?(uint64_t)e_cyc_tx*10u/tpu/e_rows_sent%10u:0));
        e_cyc_wait=e_cyc_tx=e_rows_sent=e_rows_skipped=0;   // per report
    }
    else snprintf(out+len,n-len,"[epd] clk=%dMHz last update %u rows in %u ms, draw errors=%u\r\n",
                  cur_clk,last_rows,(unsigned)(last_update_us/1000),err_count);
}
// ESC]pbmem BEL: the report goes on the panel and, as one "ESC P pb:" packet, to Linux, where
// epd-shell writes it to /tmp/pbmem.txt (readable over USB). Kept under 2 KB (one epd-shell read).
static void pb_mem_report(PbTerminal* t) {
    static char rep[1600];
    int len=snprintf(rep,sizeof(rep),"\033Ppb:");
    pb_mem_line(rep+len,sizeof(rep)-len);
    pb_feed(t,(const uint8_t*)rep+len,strlen(rep+len));
    len+=strlen(rep+len);
    if((size_t)len<sizeof(rep)-1) {
        pb_heap_line(rep+len,sizeof(rep)-len);
        pb_feed(t,(const uint8_t*)rep+len,strlen(rep+len));
        len+=strlen(rep+len);
    }
    kb_emit(rep,(size_t)len);
}
static int pb_num(const uint8_t* d,size_t i,size_t end) {
    int v=0;for(;i<end&&d[i]>='0'&&d[i]<='9';++i)v=v*10+d[i]-'0';return v;
}
static bool pb_control(const uint8_t* d,size_t n) {
    if(n<5 || d[0]!=0x1b || d[1]!=']' || d[2]!='p' || d[3]!='b' || d[n-1]!=0x07)return false;
    const uint8_t* p=d+4;size_t m=n-5;   // between "ESC]pb" and BEL
    if(m>4 && !memcmp(p,"clk=",4)){req_clk=pb_num(d,8,n-1);req_clk_msg=req_clk;}
    else if(m==3 && !memcmp(p,"mem",3))req_mem=true;
    else if(m>4 && !memcmp(p,"rot=",4))req_rot=pb_num(d,8,n-1)&3;
    else if(m>4 && !memcmp(p,"win=",4)){int v=pb_num(d,8,n-1)&~7;req_win=v>960-E_WCOLS?960-E_WCOLS:v;}
    else if(m>5 && !memcmp(p,"swap=",5))req_swap=pb_num(d,9,n-1)&3;
    else if(m==5 && !memcmp(p,"clear",5))req_clear=true;
    else if(m==7 && !memcmp(p,"refresh",7))req_refresh=true;
    else if(m>6 && !memcmp(p,"clear=",6)){int v=pb_num(d,10,n-1);e_clear_frames=v<1?1:v>8?8:v;req_clear=true;}
    else if(m==8 && !memcmp(p,"download",8)){req_download=true;if(e_task)xTaskNotifyGive(e_task);}
    else if(m==8 && !memcmp(p,"poweroff",8)){req_poweroff_at=esp_timer_get_time();req_poweroff=true;}
    else if(m>5 && !memcmp(p,"cols=",5)){int v=pb_num(d,9,n-1);if(v==PB_COLS||v==PB_MAX_COLS)req_cols=v;}
    else if(m>7 && !memcmp(p,"frames=",7)){int v=pb_num(d,11,n-1);if(v>=1&&v<=15)e_push_frames=v;}
    else if(m>10 && !memcmp(p,"gfxframes=",10)){int v=pb_num(d,14,n-1);if(v>=1&&v<=15)e_gfx_push_frames=v;}
    else if(m>5 && !memcmp(p,"tidy=",5)){int v=pb_num(d,9,n-1);e_tidy_ms=v>60000?60000:v;}
    else if(m>8 && !memcmp(p,"gfxhold=",8)){int v=pb_num(d,12,n-1);if(v>=1&&v<=15)e_gfx_hold=v;}
    else if(m>11 && !memcmp(p,"gfxbalance=",11)){int v=pb_num(d,15,n-1);e_gfx_balance=v<0?0:v>2?2:v;}
    else if(m>8 && !memcmp(p,"balance=",8)){int v=pb_num(d,12,n-1);e_balance=v<0?0:v>2?2:v;}
    else if(m>7 && !memcmp(p,"settle=",7)){int v=pb_num(d,11,n-1);e_settle_frames=v<0?0:v>1000?1000:v;}
    else if(m>5 && !memcmp(p,"scan=",5)){e_scan_idle=pb_num(d,9,n-1)!=0;if(e_task)xTaskNotifyGive(e_task);}
    else if(m>11 && !memcmp(p,"tidyframes=",11)){int v=pb_num(d,15,n-1);if(v>=1&&v<=30)e_tidy_frames=v;}
    else if(m>5 && !memcmp(p,"fast=",5)){e_fast=pb_num(d,9,n-1)&3;}
    else if(m>7 && !memcmp(p,"keepon=",7)){e_keep_on=pb_num(d,11,n-1)!=0;if(!e_keep_on && e_task)xTaskNotifyGive(e_task);}
    else if(m>4 && !memcmp(p,"gfx=",4))pb_gfx(pb_num(d,8,n-1));
    else if(m==4 && !memcmp(p,"sync",4))pb_gfx_sync();
    else if(m>7 && !memcmp(p,"gfxpix=",7))e_pix_wanted=pb_num(d,11,n-1);
    else if(m>6 && !memcmp(p,"rowus=",6)){int v=pb_num(d,10,n-1);if(v>=0&&v<=60)e_row_us=v;}
    else if(m>9 && !memcmp(p,"greyside=",9)){int v=pb_num(d,13,n-1);if(v>=1&&v<=6&&v!=5)e_grey_side=v;}
    else if(m>9 && !memcmp(p,"greyhold=",9)){int v=pb_num(d,13,n-1);if(v>=0&&v<=2)e_grey_hold=v;}
    else if(m>5 && !memcmp(p,"grey=",5)){if(e_gfx){int v=pb_num(d,9,n-1);req_grey=v<0?0:v>3?3:v;if(e_task)xTaskNotifyGive(e_task);
        for(int i=0;i<100 && req_grey>=0;++i)vTaskDelay(pdMS_TO_TICKS(2));}}   // packets after it see the planes
    else if(m>7 && !memcmp(p,"gfxack=",7)){if(e_gfx)gfx_ack=pb_num(d,11,n-1)!=0;}
    else if(m>4 && !memcmp(p,"pad=",4)){if(e_gfx||!pb_num(d,8,n-1))req_pad=pb_num(d,8,n-1)!=0;}
    else if(m>6 && !memcmp(p,"touch=",6)){if(e_gfx)tp_raw=pb_num(d,10,n-1)!=0;}
    else if(m>5 && !memcmp(p,"tilt=",5)){if(e_gfx)tp_tilt=pb_num(d,9,n-1)!=0;}
    else if(m>6 && !memcmp(p,"shift=",6)){bool neg=d[10]=='-';int v=pb_num(d,neg?11:10,n-1);v=neg?-v:v;if(v>=-4&&v<=4){e_shift=v;req_clear=true;if(e_task)xTaskNotifyGive(e_task);}}
    else if(m>4 && !memcmp(p,"stl=",4)){int v=pb_num(d,8,n-1);if(v>=0&&v<=2){e_stl=v;req_clear=true;if(e_task)xTaskNotifyGive(e_task);}}
    else if(m>6 && !memcmp(p,"gates=",6)){int v=pb_num(d,10,n-1);if(v>=1&&v<=3){e_gates=v;req_clear=true;if(e_task)xTaskNotifyGive(e_task);}}
    else if(m>4 && !memcmp(p,"eng=",4)){eng_wanted=pb_num(d,8,n-1)!=0;if(eng_wanted&&!e_on)e_tried=false;}
    return true;
}

static void console_task(void* arg) {
    (void)arg;
    TickType_t last=xTaskGetTickCount();
    bool pending=true,failed=false;
    unsigned updates=0;
    char msg[512];
    for(;;) {
        struct chunk c;
        if(xQueueReceive(queue,&c,pdMS_TO_TICKS(20))==pdTRUE) {
            pb_feed(&current,c.bytes,c.len);pending=true;
        }
        if(!e_on && !e_tried && eng_wanted) {   // retry after ESC]pbeng=1 BEL
            e_tried=true;
            if(e_start(msg,sizeof(msg),true))failed=false;
            pb_feed(&current,(const uint8_t*)msg,strlen(msg));pending=true;
        }
        if(e_on) {
            if(req_clk_msg) {
                snprintf(msg,sizeof(msg),"[eng] pixel clock -> %d MHz (applied when idle)\r\n",req_clk_msg);
                req_clk_msg=0;pb_feed(&current,(const uint8_t*)msg,strlen(msg));pending=true;
            }
            if(req_rot>=0){e_rot=req_rot;req_rot=-1;memset(eT,0,E_PLANE*4);e_shown_valid=false;pending=true;}
            if(req_cols>0){pb_set_cols(&current,(unsigned)req_cols);req_cols=-1;memset(eT,0,E_PLANE*4);e_shown_valid=false;pending=true;}
            if(req_swap>=0){e_swap=req_swap;req_swap=-1;e_build_luts();}
            if(req_mem){req_mem=false;pb_mem_report(&current);pending=true;}
            if(req_term_redraw){req_term_redraw=false;memset(eT,0,E_PLANE*4);e_shown_valid=false;pending=true;}
            if(pending && !e_gfx && uxQueueMessagesWaiting(queue)==0){e_render(&current);pending=false;}
            continue;
        }
        if(req_clk) {
            int v=req_clk;req_clk=0;req_clk_msg=0;
            if(v>=1 && v<=40) {
                epd_set_lcd_pixel_clock_MHz(v);
                if(failed)snprintf(msg,sizeof(msg),"[epd] draw failed at %dMHz (0x%x); now %dMHz\r\n",fail_clk,last_err,v);
                else snprintf(msg,sizeof(msg),"[epd] pixel clock %d -> %d MHz\r\n",cur_clk,v);
                cur_clk=v;failed=false;
            } else snprintf(msg,sizeof(msg),"[epd] pbclk=%d out of range (1..40)\r\n",v);
            pb_feed(&current,(const uint8_t*)msg,strlen(msg));pending=true;
        }
        if(req_cols>0){pb_set_cols(&current,(unsigned)req_cols);req_cols=-1;pending=true;}
        if(req_download){epd_poweroff();pb_download_reset();}
        if(req_poweroff && esp_timer_get_time()-req_poweroff_at>2000000) {
            req_poweroff=false;pb_power_off_pulse();
            pb_feed(&current,(const uint8_t*)pb_still_on,sizeof(pb_still_on)-1);pending=true;
        }
        if(req_mem){req_mem=false;pb_mem_report(&current);pending=true;}
        if(!pending || failed || xTaskGetTickCount()-last<pdMS_TO_TICKS(500))continue;
        int64_t t0=esp_timer_get_time();
        epd_poweron();
        if(updates && updates%100==0) {
            epd_clear();pb_init(&shown);shown.cursor_visible=false;
        }
        PbRaster r={&current,&shown};pb_dirty_lines(&r,dirty);
        enum EpdDrawError error=EPD_DRAW_SUCCESS;
        // At most 48 active rows fit entirely in the 64-slot internal ring.
        // Each batch completes all stock DU phases before advancing.
        unsigned count=0,rows=0;
        memset(batch,0,sizeof(batch));
        for (int y=0;y<PB_HEIGHT;++y) {
            if (dirty[y]) {batch[y]=true;++count;++rows;}
            if (count==48 || (y==PB_HEIGHT-1 && count)) {
                error=epd_draw_procedural(pb_raster_line,&r,batch,MODE_DU,25);
                if (error) break;
                memset(batch,0,sizeof(batch));count=0;
            }
        }
        epd_poweroff();
        last_update_us=esp_timer_get_time()-t0;last_rows=rows;
        if(error) {
            // Stops drawing until a pbclk= request (or reboot); that request reports the failure.
            ESP_LOGE("paperboard","draw failed 0x%x at %dMHz",error,cur_clk);
            failed=true;fail_clk=cur_clk;last_err=error;++err_count;
        } else {shown=current;++updates;}
        last=xTaskGetTickCount();pending=false;
    }
}
static void pb_queue_text(const uint8_t* data,size_t len) {
    while(len) {
        struct chunk c={.len=len>128?128:len};
        memcpy(c.bytes,data,c.len);
        // Never block the IPC receive task for long: a stalled core-0 console backs up Linux's
        // packets into kernel memory. Drop (and count) text instead.
        if(xQueueSend(queue,&c,pdMS_TO_TICKS(10))!=pdTRUE)++dropped_chunks;
        data+=c.len;len-=c.len;
    }
}
void pb_console_write(const uint8_t* data,size_t len) {
    if(!queue)return;
    if(pb_pixels(data,len))return;
    // Control sequences (ESC ] pb ... BEL) are taken wherever they are in the packet: epd-shell
    // forwards what one read of the PTY returns, so a sequence often shares a packet with the text
    // around it (printf '...'; echo x). Only a whole packet used to count, and those were dropped.
    const uint8_t* text=data;
    bool ctl=false;
    for(size_t i=0;i+4<len;) {
        if(data[i]==0x1b && data[i+1]==']' && data[i+2]=='p' && data[i+3]=='b') {
            const uint8_t* bel=memchr(data+i+4,0x07,len-i-4);
            if(bel && pb_control(data+i,(size_t)(bel-(data+i))+1)) {
                pb_queue_text(text,(size_t)(data+i-text));
                ctl=true;i=(size_t)(bel-data)+1;text=data+i;continue;
            }
        }
        ++i;
    }
    pb_queue_text(text,(size_t)(data+len-text));
    if(ctl && e_task)xTaskNotifyGive(e_task);
}
// ---- GT911 touch test (PaperS3) -------------------------------------------------------------
// Adapted from PaperBoyS3 main/touch.c by Wenting Zhang (MIT, as the rest of PaperBoy): pins,
// address probe, 0x814F point records, INT pull-up and bus-reset recovery. Ported to the legacy
// driver/i2c.h API. Test only: prints touches into the panel console; nothing goes to Linux.
#define TP_PORT I2C_NUM_1
#define TP_SDA 41
#define TP_SCL 42
#define TP_INT 48
#define TP_REG_ID 0x8140
#define TP_REG_STATUS 0x814E
#define TP_REG_POINT1 0x814F   // records start here, not 0x8150 (track id byte first)
static uint8_t tp_addr;
static esp_err_t tp_read(uint16_t reg,uint8_t* out,size_t len) {
    const uint8_t r[2]={(uint8_t)(reg>>8),(uint8_t)reg};
    return i2c_master_write_read_device(TP_PORT,tp_addr,r,2,out,len,pdMS_TO_TICKS(100));
}
static esp_err_t tp_write(uint16_t reg,uint8_t v) {
    const uint8_t b[3]={(uint8_t)(reg>>8),(uint8_t)reg,v};
    return i2c_master_write_to_device(TP_PORT,tp_addr,b,3,pdMS_TO_TICKS(100));
}
static void tp_say(const char* s){pb_console_write((const uint8_t*)s,strlen(s));}
// Auto-repeat: a held key repeats after KB_REPEAT_DELAY_US, every KB_REPEAT_US, while the finger stays
// on it. Only keys where repeating makes sense (not Shift/Ctrl/symbols, Enter, Tab, Esc).
#define KB_REPEAT_DELAY_US 500000
#define KB_REPEAT_US 70000
static bool kb_repeats(int key) {
    int kind=kb_keys[key].kind;
    return kind==K_CHAR||kind==K_BKSP||kind==K_SPACE||(kind>=K_LEFT&&kind<=K_RIGHT);
}
// Game pad in full screen (pbgfx=3 + pbpad=1), with the PaperS3 held sideways (960 x 540): a row
// of buttons along the top and an arrow cross at the bottom left. The program draws them; here they
// are only touch areas, reported with the same ids as the pad below the window. Landscape x =
// portrait y, landscape y = 539 - portrait x. paperboard/doom/doomgeneric_papers3.c has the same
// table (the top row's touch areas reach a little lower than the drawn buttons).
static int fullpad_hit(int tx,int ty) {
    static const struct { int16_t x0,y0,x1,y1; uint8_t id; } btn[]={
        {0,0,112,110,9},{112,0,224,110,10},{224,0,320,110,12},{320,0,432,110,11},{432,0,544,110,13},
        {544,0,720,110,5},{720,0,960,110,4},
        {98,174,188,264,0},{8,264,98,354,2},{188,264,278,354,3},{98,354,188,444,1}};
    const int x=ty, y=539-tx;
    for(unsigned i=0;i<sizeof(btn)/sizeof(btn[0]);++i)
        if(x>=btn[i].x0&&x<btn[i].x1&&y>=btn[i].y0&&y<btn[i].y1)return btn[i].id;
    return -1;
}
// ---- Motion sensor (BMI270, on the same I2C bus as touch) ---------------------------------------
// The BMI270 wants an 8 KB configuration file from Bosch loaded after every reset. It is not part of
// this repository unless bmi270_config.h is present; without it the accelerometer is still switched
// on, and used only if its readings look like gravity.
#define IMU_ADDR 0x68
#if __has_include("bmi270_config.h")
#include "bmi270_config.h"
#define IMU_HAVE_CONFIG 1
#else
#define IMU_HAVE_CONFIG 0
#endif
static bool imu_ok;
static esp_err_t imu_read(uint8_t reg,uint8_t* out,size_t len) {
    return i2c_master_write_read_device(TP_PORT,IMU_ADDR,&reg,1,out,len,pdMS_TO_TICKS(100));
}
static esp_err_t imu_write(uint8_t reg,uint8_t v) {
    const uint8_t b[2]={reg,v};
    return i2c_master_write_to_device(TP_PORT,IMU_ADDR,b,2,pdMS_TO_TICKS(100));
}
// Acceleration in 1/250 g.
static bool imu_accel(int a[3]) {
    uint8_t d[6];
    if(imu_read(0x0C,d,6)!=ESP_OK)return false;
    for(int i=0;i<3;++i)a[i]=(int16_t)(d[2*i]|d[2*i+1]<<8)*250/8192;   // range +-4 g
    return true;
}
static void imu_init(void) {
    uint8_t id=0,status=0;
    if(imu_read(0x00,&id,1)!=ESP_OK || id!=0x24) {
        snprintf(imu_state,sizeof(imu_state),"no BMI270 at 0x68 (id 0x%02X)",id);return;
    }
    imu_write(0x7E,0xB6);vTaskDelay(pdMS_TO_TICKS(10));   // soft reset
    imu_write(0x7C,0x00);vTaskDelay(pdMS_TO_TICKS(10));   // no advanced power save
#if IMU_HAVE_CONFIG
    imu_write(0x59,0x00);
    bool sent=true;
    for(unsigned off=0;off<sizeof(bmi270_config_file) && sent;off+=32) {
        uint8_t b[33];b[0]=0x5E;
        unsigned n=sizeof(bmi270_config_file)-off;if(n>32)n=32;
        memcpy(b+1,bmi270_config_file+off,n);
        const uint8_t at[3]={0x5B,(uint8_t)((off/2)&0x0F),(uint8_t)((off/2)>>4)};
        sent=i2c_master_write_to_device(TP_PORT,IMU_ADDR,at,3,pdMS_TO_TICKS(100))==ESP_OK &&
             i2c_master_write_to_device(TP_PORT,IMU_ADDR,b,n+1,pdMS_TO_TICKS(100))==ESP_OK;
    }
    imu_write(0x59,0x01);vTaskDelay(pdMS_TO_TICKS(150));
#endif
    imu_read(0x21,&status,1);
    imu_write(0x7D,0x04);   // accelerometer on
    imu_write(0x40,0xA8);   // 100 Hz
    imu_write(0x41,0x01);   // +-4 g
    vTaskDelay(pdMS_TO_TICKS(60));
    int a[3]={0,0,0};
    bool got=imu_accel(a);
    int mag=(int)(a[0]*a[0]+a[1]*a[1]+a[2]*a[2]);
    imu_ok=got && mag>150*150 && mag<400*400;   // about 1 g (the device may be moving)
    snprintf(imu_state,sizeof(imu_state),"BMI270 config file %s, status 0x%02X, accel %d %d %d (/250 g): %s",
             IMU_HAVE_CONFIG?"loaded":"absent",status,a[0],a[1],a[2],imu_ok?"working":"no readings");
}
// "ESC G g x y z", each value two characters of 6 bits from '0', 2048 = none.
static void put_two(char* out,int v) {
    if(v<0)v=0;
    if(v>4095)v=4095;
    out[0]=(char)('0'+(v>>6));out[1]=(char)('0'+(v&63));
}
static void tilt_poll(void) {   // touch task, every 100 ms: send a reading when it changes (or once a second)
    static int last[3];static unsigned quiet=100;
    int a[3];
    if(!imu_ok || !imu_accel(a))return;
    if(abs(a[0]-last[0])<8 && abs(a[1]-last[1])<8 && abs(a[2]-last[2])<8 && ++quiet<10)return;
    quiet=0;
    char out[9]={0x1b,'G','g'};
    for(int i=0;i<3;++i){last[i]=a[i];put_two(out+3+2*i,a[i]+2048);}
    kb_emit(out,sizeof(out));
}
// "ESC G T n" then n times x y (portrait coordinates): up to two fingers, whenever they move.
static void touch_send(const uint8_t* p,unsigned n) {
    static char last[12];static size_t last_len;
    char out[12]={0x1b,'G','T'};
    if(n>2)n=2;
    out[3]=(char)('0'+n);
    for(unsigned j=0;j<n;++j) {
        const uint8_t* q=p+8*j;
        put_two(out+4+4*j,q[1]|((q[2]&0x0F)<<8));
        put_two(out+6+4*j,q[3]|((q[4]&0x0F)<<8));
    }
    size_t len=4+4*n;
    if(len==last_len && !memcmp(out,last,len))return;
    memcpy(last,out,len);last_len=len;
    kb_emit(out,len);
}
// ---- battery, for Linux -----------------------------------------------------------------------
// The PaperS3 measures its battery through a 1:2 divider on GPIO3 (ADC1 channel 2) and shows charging
// on GPIO4 (low), as M5Unified reads them. Linux has no ADC driver, and driving the ADC from Linux
// gave full scale: it needs the per-chip calibration that ESP-IDF loads from eFuse over the internal
// I2C bus (ROM code). So core 0 measures here, every 30 s, with ESP-IDF's driver and curve-fitting
// calibration, and leaves the result in RTC memory, where Linux finds it by its magic through
// /dev/mem (paperboard/common/battery.h). Uncached, so Linux sees each write.
#define PB_BAT_MAGIC 0x56424250u   // "PBBV"
typedef struct { uint32_t magic, seq, mv, raw, charging, cal; } PbBattery;
RTC_NOINIT_ATTR static volatile PbBattery pb_bat;
static void bat_measure(void) {
    static adc_oneshot_unit_handle_t unit;static adc_cali_handle_t cal;static bool tried;
    if(!tried) {
        tried=true;
        adc_oneshot_unit_init_cfg_t ic={.unit_id=ADC_UNIT_1};
        if(adc_oneshot_new_unit(&ic,&unit)!=ESP_OK){unit=NULL;return;}
        adc_oneshot_chan_cfg_t cc={.atten=ADC_ATTEN_DB_11,.bitwidth=ADC_BITWIDTH_12};
        if(adc_oneshot_config_channel(unit,ADC_CHANNEL_2,&cc)!=ESP_OK){adc_oneshot_del_unit(unit);unit=NULL;return;}
        adc_cali_curve_fitting_config_t cf={.unit_id=ADC_UNIT_1,.chan=ADC_CHANNEL_2,.atten=ADC_ATTEN_DB_11,.bitwidth=ADC_BITWIDTH_12};
        if(adc_cali_create_scheme_curve_fitting(&cf,&cal)!=ESP_OK)cal=NULL;
        gpio_config_t g={.pin_bit_mask=1ULL<<4,.mode=GPIO_MODE_INPUT,.pull_up_en=GPIO_PULLUP_DISABLE,.pull_down_en=GPIO_PULLDOWN_DISABLE,.intr_type=GPIO_INTR_DISABLE};
        gpio_config(&g);
    }
    if(!unit)return;
    int sum=0,n=0,raw=0;
    for(int i=0;i<16;++i)if(adc_oneshot_read(unit,ADC_CHANNEL_2,&raw)==ESP_OK){sum+=raw;++n;}
    if(!n)return;
    raw=sum/n;
    int mv=0;
    if(!cal || adc_cali_raw_to_voltage(cal,raw,&mv)!=ESP_OK)mv=raw*3100/4095;
    pb_bat.raw=(uint32_t)raw;pb_bat.mv=(uint32_t)(mv*2);pb_bat.cal=cal!=NULL;
    pb_bat.charging=gpio_get_level(4)==0;
    pb_bat.seq=pb_bat.magic==PB_BAT_MAGIC?pb_bat.seq+1:1;
    pb_bat.magic=PB_BAT_MAGIC;
}

static void touch_task(void* arg) {
    (void)arg;
    imu_init();
    int64_t next_tilt=0,next_touch=0,next_bat=esp_timer_get_time()+2000000;
    bool down=false;
    int held=-1;int64_t next_repeat=0;
    for(;;) {
        vTaskDelay(pdMS_TO_TICKS(10));   // the GT911 reports at about 100 Hz
        if(tp_tilt && esp_timer_get_time()>=next_tilt){next_tilt=esp_timer_get_time()+100000;tilt_poll();}
        if(esp_timer_get_time()>=next_bat){next_bat=esp_timer_get_time()+30000000;bat_measure();}
        if(gpio_get_level(TP_INT)!=0 && !down)continue;   // INT low = new sample pending
        uint8_t st=0;
        if(tp_read(TP_REG_STATUS,&st,1)!=ESP_OK){vTaskDelay(pdMS_TO_TICKS(500));continue;}
        if(!(st&0x80))continue;
        unsigned n=st&0x0F;if(n>5)n=5;
        uint8_t p[40]={0};
        if(n && tp_read(TP_REG_POINT1,p,8*n)!=ESP_OK){tp_write(TP_REG_STATUS,0);continue;}
        tp_write(TP_REG_STATUS,0);
        if(e_full && tp_raw) {   // positions for the program; moves at most every 30 ms, lifts at once
            if(!n || !down || esp_timer_get_time()>=next_touch){next_touch=esp_timer_get_time()+30000;touch_send(p,n);}
            down=n>0;held=-1;
            continue;
        }
        if(e_full && kb_pad) {   // full screen with the pad: every finger on a button counts
            uint32_t m=0;
            for(unsigned j=0;j<n;++j) {
                const uint8_t* q=p+8*j;
                int id=fullpad_hit(q[1]|((q[2]&0x0F)<<8),q[3]|((q[4]&0x0F)<<8));
                if(id>=0)m|=1u<<id;
            }
            if(m!=pad_touch){pad_touch=m;if(e_task)xTaskNotifyGive(e_task);}
            down=n>0;held=-1;
            continue;
        }
        if(e_full) {   // full screen: no keyboard; a new touch types 'q' (pbfilm and gfxdemo quit on it)
            if(n && !down && e_task){full_tap=true;xTaskNotifyGive(e_task);}
            down=n>0;held=-1;
            continue;
        }
        if(kb_pad) {   // every finger counts while it stays down
            uint32_t m=0;
            for(unsigned j=0;j<n;++j) {
                const uint8_t* q=p+8*j;
                int key=kb_hit(q[1]|((q[2]&0x0F)<<8),q[3]|((q[4]&0x0F)<<8));
                if(key>=0 && kb_keys[key].kind>=K_PAD)m|=1u<<(kb_keys[key].kind-K_PAD);
            }
            if(m!=pad_touch){pad_touch=m;if(e_task)xTaskNotifyGive(e_task);}
            down=n>0;
            continue;
        }
        if(n) {
            int x=p[1]|((p[2]&0x0F)<<8), y=p[3]|((p[4]&0x0F)<<8);
            int key=kb_hit(x,y);
            int64_t now=esp_timer_get_time();
            if(!down) {   // a new touch: one key press, and maybe the start of a repeat
                if(key>=0 && e_task){kb_req_key=key;xTaskNotifyGive(e_task);}
                held=(key>=0 && kb_repeats(key))?key:-1;
                next_repeat=now+KB_REPEAT_DELAY_US;
            } else if(held>=0) {
                if(key!=held)held=-1;   // slid off the key: stop repeating
                else if(now>=next_repeat && e_task){kb_req_key=key;xTaskNotifyGive(e_task);next_repeat=now+KB_REPEAT_US;}
            }
            down=true;
        } else {down=false;held=-1;}
    }
}
static void touch_test_init(void) {
    gpio_config_t io={.pin_bit_mask=1ULL<<TP_INT,.mode=GPIO_MODE_INPUT,.pull_up_en=GPIO_PULLUP_ENABLE};
    gpio_config(&io);
    i2c_config_t c={.mode=I2C_MODE_MASTER,.sda_io_num=TP_SDA,.scl_io_num=TP_SCL,
        .sda_pullup_en=GPIO_PULLUP_DISABLE,.scl_pullup_en=GPIO_PULLUP_DISABLE,   // external pull-ups on PCB
        .master.clk_speed=400000};
    char line[64];
    if(i2c_param_config(TP_PORT,&c)!=ESP_OK || i2c_driver_install(TP_PORT,I2C_MODE_MASTER,0,0,0)!=ESP_OK){
        tp_say("touch: i2c init failed\r\n");return;
    }
    static const uint8_t addrs[]={0x5D,0x14};
    uint8_t id[5]={0};
    for(unsigned i=0;i<sizeof(addrs);++i){tp_addr=addrs[i];if(tp_read(TP_REG_ID,id,4)==ESP_OK)break;tp_addr=0;}
    if(!tp_addr){tp_say("touch: GT911 not found\r\n");i2c_driver_delete(TP_PORT);return;}
    for(int i=0;i<4;++i)if(id[i]<32||id[i]>126)id[i]=0;
    snprintf(line,sizeof(line),"touch: GT911 @0x%02X id %s\r\n",tp_addr,(char*)id);tp_say(line);
    configASSERT(xTaskCreatePinnedToCore(touch_task,"touch",4096,NULL,1,NULL,0)==pdPASS);
#if CONFIG_HEAP_TASK_TRACKING
    xTaskCreatePinnedToCore(heap_watch_task,"heapwatch",3072,NULL,23,NULL,0);   // diagnostic
#endif
}
void pb_console_init(void) {
    // Must run on core 0 BEFORE linux_boot takes over core 1. No external-RAM malloc.
    configASSERT(xPortGetCoreID()==0);
    // PaperS3: no software VCOM (fixed in hardware). Boot renderer at 5 MHz (Paperboard default);
    // the engine takes over right after this clean refresh, before Linux boots.
    epd_init(&m5_papers3,&ED047TC1,EPD_LUT_1K|EPD_FEED_QUEUE_32);
    epd_set_lcd_pixel_clock_MHz(5);
    // build/package-final.py checks for this marker (UART0 only; nothing is connected there).
    printf("paperboard v3: core=%d boot clock=5MHz engine=portrait %dx%d internal_free=%u\n",
           xPortGetCoreID(),PB_COLS,PB_ROWS,(unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    pb_init(&current);pb_init(&shown);shown.cursor_visible=false;
    epd_poweron();epd_clear();epd_poweroff();
    const char* banner="M5Stack PaperS3 / ED047TC1\r\nLinux console: run epd-shell over serial.\r\n\r\n";
    pb_feed(&current,(const uint8_t*)banner,strlen(banner));
    char mem[256];pb_mem_line(mem,sizeof(mem));pb_feed(&current,(const uint8_t*)mem,strlen(mem));
    if(e_crumb_magic==E_CRUMB_MAGIC) {
        static const char* steps[]={"?","epd_clear","epd_deinit","i80 bus init","plane alloc","task start","engine started","frames"};
        uint32_t st=e_crumb_step<8?e_crumb_step:0;
        snprintf(mem,sizeof(mem),"engine: previous boot crashed at step %u (%s), reset reason %d.\r\n"
                 "engine: disabled this boot; write ESC]pbeng=1 BEL to /dev/epd to retry.\r\n",
                 (unsigned)st,steps[st],(int)esp_reset_reason());
        pb_feed(&current,(const uint8_t*)mem,strlen(mem));
        eng_wanted=false;e_crumb_magic=0;
    }
    queue=xQueueCreate(32,sizeof(struct chunk));configASSERT(queue);
    if(eng_wanted) {   // hand over before Linux boots: the boot terminal is drawn by the engine
        e_tried=true;
        e_start(mem,sizeof(mem),false);
        pb_feed(&current,(const uint8_t*)mem,strlen(mem));
    }
    configASSERT(xTaskCreatePinnedToCore(console_task,"paperboard",6144,NULL,2,NULL,0)==pdPASS);
    touch_test_init();
}
