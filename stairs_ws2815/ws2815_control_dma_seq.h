/** Polled sequential WS2815 PIO/DMA output. */
#ifndef WS2815_CONTROL_DMA_SEQ_H
#define WS2815_CONTROL_DMA_SEQ_H

#include <stddef.h>
#include <stdint.h>

void ws2815_init(void);
void ws2815_pattern_loop(uint32_t period_ms);
// Call frequently from the main loop; never waits for DMA or latch timing.
void ws2815_poll(void);

// From the main-loop context, copy a complete framebuffer of
// NUM_STRIPS * NUM_PIXELS * NUM_CHANNELS bytes in strip/pixel/RGB order.
void ws2815_show(const uint8_t *frame);
uint8_t set_pattern_index(uint8_t index);
uint8_t get_pattern_index(void);
void ws2815_frame_diagnostics(char *buffer, size_t size);

#endif
