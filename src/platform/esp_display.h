/*
 * T-Deck panel output.
 *
 * The software rasteriser leaves the finished frame in gfx_output in the
 * format soft_pixel.h defines - RGB565 by default, which is exactly what the
 * ST7789 takes over SPI. esp_display_present() hands the frame to a task pinned
 * to core 0, which stages it and DMAs it to the panel while the main thread
 * goes on to the next frame.
 *
 * Only compiled into envs that define ENABLE_DISPLAY.
 */
#ifndef ESP_DISPLAY_H
#define ESP_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>

#include "soft_pixel.h"
#ifdef __cplusplus
extern "C" {
#endif

// Power up the panel and leave it showing black. Returns false if the panel
// did not initialise; the engine still runs without it.
bool esp_display_init(void);

// Hand the finished frame to the panel. Called from the window manager's
// swap_buffers_end(); queues frame N for the push task and returns, so the
// conversion and transfer overlap with frame N+1. `index` selects which of the
// two framebuffers was used, so the rasteriser can wait for the right one.
// width/height are the framebuffer's. For the lower-resolution envs without
// ESP_DISPLAY_SCALE only that corner of the panel is updated; with a scale the
// frame is nearest-neighbour expanded to fill width*scale x height*scale.
void esp_display_frame_begin(const soft_pixel_t *fb, int index, int width, int height);
// Block until the push task has finished converting from framebuffer `index`.
// The rasteriser calls this before drawing into a buffer it has just recycled.
void esp_display_frame_wait(int index);

// Synchronous fallback used when the push task could not be created. Prefer
// esp_display_frame_begin().
void esp_display_present(const soft_pixel_t *fb, int width, int height);

// Block until the panel is not being written. The rasteriser calls this before
// it starts drawing into the framebuffer, because the push reads that
// framebuffer while it converts. In steady state the wait is short; it is the
// cost of overlapping scanout with shading.
void esp_display_wait_idle(void);

// Read the last pushed frame back out of the panel's GRAM and compare it with
// what was sent. Run once after the timing loop: it is the only check that the
// whole transfer arrived intact (the 16x16 init test only proves the link
// works at all). Returns the number of mismatching pixels, or -1 if the panel
// could not be read.
int esp_display_verify(const soft_pixel_t *fb, int width, int height);

// Accumulated microseconds, for the frame report. conv is the staging copy
// (a straight memcpy on a 565 build, the ARGB->RGB565 pass on the A/B build),
// push is the SPI transfer, wait is the time the main thread spent blocked on
// a finished push, total is conv+push.
extern uint32_t esp_display_us;
extern uint32_t esp_display_conv_us;
extern uint32_t esp_display_push_us;
extern uint32_t esp_display_wait_us;

#ifdef __cplusplus
}
#endif

#endif
