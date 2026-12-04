#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
// M5Stack PaperS3 / ED047TC1. Engine: portrait 540x432 window (the panel's full width), 7x16 cells
// -> 77x27 (the 8x8 font draws glyphs in its left 7 pixels), or 6x16 cells -> 90x27 (5x7 font).
// The epdiy boot/fallback renderer keeps landscape 16x24 cells and shows only the first 22 rows.
#define PB_COLS 77            // default width (pb_init); 90 is available at runtime (pb_set_cols)
#define PB_MAX_COLS 90
#define PB_ROWS 27
#define PB_WIDTH 960
#define PB_HEIGHT 540
#ifdef __cplusplus
extern "C" {
#endif
typedef struct { uint8_t ch, inverse; } PbCell;
typedef struct {
    PbCell cells[PB_ROWS][PB_MAX_COLS];
    unsigned cols;           // active width, PB_COLS or up to PB_MAX_COLS
    unsigned x, y, saved_x, saved_y, state, nparam, params[8];
    bool inverse, wrap_pending, cursor_visible, private_seq;
} PbTerminal;
void pb_init(PbTerminal* t);
void pb_feed(PbTerminal* t, const uint8_t* data, size_t len);
// Change the active width (1..PB_MAX_COLS); cells beyond it are blanked, the cursor is clamped.
void pb_set_cols(PbTerminal* t, unsigned cols);
// Callback generates one differential row: target in high nibble, previous low.
typedef struct { const PbTerminal *next, *shown; } PbRaster;
void pb_raster_line(void* context, int y, uint8_t* out);
void pb_dirty_lines(const PbRaster* r, bool dirty[PB_HEIGHT]);
#ifdef __cplusplus
}
#endif
