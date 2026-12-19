/** Sequential, polled WS2805 PIO/DMA output. */
#ifndef WS2805_CONTROL_DMA_H
#define WS2805_CONTROL_DMA_H

#include <stddef.h>
#include <stdint.h>

void ws2805_init(void);
void ws2805_pattern_loop(uint32_t period_ms);
// Call frequently from the main loop; no transfer or latch waits occur here.
void ws2805_poll(void);

// From the main-loop context, copy NUM_STRIPS * NUM_PIXELS * NUM_CHANNELS
// bytes in strip/pixel/RGB[WC] order. Later DDP packets can call this.
void ws2805_show(const uint8_t *frame);

uint8_t set_pattern_index(uint8_t index);
uint8_t get_pattern_index(void);

#endif
