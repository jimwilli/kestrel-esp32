/*
 * 128x64 monochrome OLED on I2C (SSD1306 or SH1106 controller), drawn from
 * a frame buffer in RAM. Text uses a 5x7 font in 6x8 cells: 21 columns and
 * 8 rows, or half that at double size. Character 0x7f is a degree sign.
 */
#ifndef KESTREL_OLED_H
#define KESTREL_OLED_H

#include <stdbool.h>
#include <stdint.h>

#define OLED_W 128
#define OLED_H 64

/* Finds the display (0x3C, then 0x3D) and starts it. False if absent. */
bool oled_init(void);

void oled_clear(void);

/* Text at pixel column x, text row (0-7); scale 1 or 2 (2 uses two rows).
 * Clipped at the right edge. Returns the x after the text. */
int oled_text(int x, int row, const char *s, int scale);

/* Text centred on the row. */
void oled_text_center(int row, const char *s, int scale);

/* A horizontal line across the display at pixel row y. */
void oled_hline(int y);

/* Sends the rows (pages) that changed since the last call. */
void oled_show(void);

#endif
