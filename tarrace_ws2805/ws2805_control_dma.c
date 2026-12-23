/**
 * Sequential WS2805 output using one PIO state machine and one DMA channel.
 * All transfer progress, FIFO draining and latch delays are polled; neither
 * the output loop nor the pattern loop waits for the hardware.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/pio.h"
#include "hardware/regs/dma.h"

#include "config.h"
#include "led_pattern.h"
#include "ws2805_control_dma.h"
#include "ws2815.pio.h"

#if NUM_CHANNELS < 3 || NUM_CHANNELS > 5
#error "Sequential WS2805 output requires 3, 4, or 5 channels"
#endif
#if NUM_STRIPS == 0 || NUM_PIXELS == 0
#error "At least one strip and one pixel are required"
#endif

#define WS2805_BIT_RATE 800000.0f
// Once the FIFO is empty, at most one eight-bit word remains in the OSR.
// 500 us allows at least 10 us to emit it and >280 us reset-low afterwards.
#define WS2805_DRAIN_RESET_US 500u
#define WS2805_TRANSFER_TIMEOUT_US 100000u
#define DDP_COM_TIMEOUT_MS 2000u
#define PAT_AUTO 200u
#define PAT_ZERO 201u
#define PAT_IDLE 202u

typedef uint8_t strip_buffer_t[NUM_PIXELS][NUM_CHANNELS];
static strip_buffer_t framebuf[NUM_STRIPS];
// A sweep must use one coherent frame even if patterns or DDP update framebuf.
static strip_buffer_t sweep_frame[NUM_STRIPS];
// One channel per 32-bit FIFO word, in the most significant byte. PIO pulls
// after eight bits, so no pixel needs to fit into a 32-bit word.
static uint32_t dma_words[NUM_PIXELS * NUM_CHANNELS];
static const uint8_t channel_wire_order[NUM_CHANNELS] = CHANNEL_WIRE_ORDER;

static PIO led_pio;
static uint led_sm;
static uint led_offset;
static uint led_dma;
static uint strip_index;
static uint64_t deadline_us;
static uint64_t startup_ready_us;
static uint32_t ddp_update_timeout;
static bool frame_pending;
static uint8_t pattern_index = PAT_IDLE;
static uint8_t pattern_last_index;
static uint32_t strips_started;
static uint32_t strips_dma_completed;
static uint32_t sweeps_completed;
static uint32_t output_errors;

typedef enum {
    OUTPUT_IDLE,
    OUTPUT_DMA,
    OUTPUT_DRAIN,
    OUTPUT_LATCH,
    OUTPUT_FAULT
} output_state_t;
static output_state_t output_state = OUTPUT_IDLE;

static const struct {
    pattern pat;
    const char *name;
    bool one_shot;
} pattern_table[] = {
    {pattern_snakes, "Snakes!", false},
    {pattern_random, "Random data", false},
    {pattern_sparkle, "Sparkles", false},
    {pattern_drop1, "Drop_1", false},
    {pattern_solid, "Solid!", false},
    {pattern_jaremek, "Jaremek", false},
#if NUM_CHANNELS == 5
    {pattern_white_crossfade, "White crossfade", false},
    {pattern_colour_tide, "Colour tide", false},
    {pattern_soft_comet, "Soft comet", false},
    {pattern_fireflies, "Fireflies", false},
    {pattern_candlelight, "Candlelight", false},
    {pattern_sunset, "Sunset", false},
    {pattern_slow_rain, "Slow rain", false},

#endif
//     {pattern_red, "Red", true},
//     {pattern_green, "Green", true},
//     {pattern_blue, "Blue", true},
// #if NUM_CHANNELS >= 4
//     {pattern_warm, "White Warm", true},
// #endif
// #if NUM_CHANNELS >= 5
//     {pattern_cold, "White Cold", true},
// #endif
};

static void start_strip(uint strip) {
    for (uint x = 0; x < NUM_PIXELS; ++x) {
        for (uint c = 0; c < NUM_CHANNELS; ++c) {
            uint wire = x * NUM_CHANNELS + channel_wire_order[c];
            dma_words[wire] = (uint32_t)sweep_frame[strip][x][c] << 24u;
        }
    }

    // The previous strip has already finished its reset-low period. The PIO
    // output latch for that pin remains low when side-set moves to the next.
    uint pin = WS2815_PIN_BASE + strip;
    ws2815_program_init(led_pio, led_sm, led_offset, pin, WS2805_BIT_RATE, NUM_CHANNELS);
#if DATA_INVERT
    // pio_gpio_init() clears GPIO overrides, so restore this for each pin.
    gpio_set_outover(pin, GPIO_OVERRIDE_INVERT);
#endif
    dma_channel_set_read_addr(led_dma, dma_words, false);
    deadline_us = time_us_64() + WS2805_TRANSFER_TIMEOUT_US;
    ++strips_started;
    output_state = OUTPUT_DMA;
    dma_channel_set_trans_count(led_dma, NUM_PIXELS * NUM_CHANNELS, true);
}

void ws2805_init(void) {
    bool ok = pio_claim_free_sm_and_add_program_for_gpio_range(
        &ws2815_program, &led_pio, &led_sm, &led_offset,
        WS2815_PIN_BASE, NUM_STRIPS, true);
    hard_assert(ok);
    int dma = dma_claim_unused_channel(false);
    hard_assert(dma >= 0);
    led_dma = (uint)dma;

    // Keep every not-yet-selected data line at the physical idle level.
    for (uint i = 0; i < NUM_STRIPS; ++i) {
        uint pin = WS2815_PIN_BASE + i;
        gpio_init(pin);
        gpio_set_drive_strength(pin, GPIO_DRIVE_STRENGTH_12MA);
        gpio_put(pin, DATA_INVERT != 0);
        gpio_set_dir(pin, GPIO_OUT);
    }

    dma_channel_config cfg = dma_channel_get_default_config(led_dma);
    channel_config_set_transfer_data_size(&cfg, DMA_SIZE_32);
    channel_config_set_read_increment(&cfg, true);
    channel_config_set_write_increment(&cfg, false);
    channel_config_set_dreq(&cfg, pio_get_dreq(led_pio, led_sm, true));
    dma_channel_configure(led_dma, &cfg, &led_pio->txf[led_sm], dma_words,
                          NUM_PIXELS * NUM_CHANNELS, false);

    // Guarantee reset-low even on the very first frame after startup.
    startup_ready_us = time_us_64() + WS2805_DRAIN_RESET_US;
    // Static framebuf starts black; send it once on all strips.
    output_state = OUTPUT_IDLE;
    pattern_index = PAT_IDLE;
    frame_pending = true;
}

void ws2805_poll(void) {
    switch (output_state) {
    case OUTPUT_IDLE:
        if (frame_pending && time_us_64() >= startup_ready_us) {
            memcpy(sweep_frame, framebuf, sizeof(sweep_frame));
            frame_pending = false;
            strip_index = 0;
            start_strip(strip_index);
        }
        break;
    case OUTPUT_DMA:
        if (dma_channel_is_busy(led_dma)) {
            if (time_us_64() >= deadline_us) {
                ++output_errors;
                output_state = OUTPUT_FAULT;
            }
            break;
        }
        if (dma_channel_hw_addr(led_dma)->ctrl_trig & DMA_CH0_CTRL_TRIG_AHB_ERROR_BITS) {
            ++output_errors;
            output_state = OUTPUT_FAULT;
            break;
        }
        ++strips_dma_completed;
        deadline_us = time_us_64() + WS2805_TRANSFER_TIMEOUT_US;
        output_state = OUTPUT_DRAIN;
        break;
    case OUTPUT_DRAIN:
        if (pio_sm_is_tx_fifo_empty(led_pio, led_sm)) {
            deadline_us = time_us_64() + WS2805_DRAIN_RESET_US;
            output_state = OUTPUT_LATCH;
        } else if (time_us_64() >= deadline_us) {
            ++output_errors;
            output_state = OUTPUT_FAULT;
        }
        break;
    case OUTPUT_LATCH:
        if (time_us_64() < deadline_us)
            break;
        if (++strip_index < NUM_STRIPS) {
            start_strip(strip_index);
        } else {
            ++sweeps_completed;
            output_state = OUTPUT_IDLE;
        }
        break;
    case OUTPUT_FAULT:
        // Do not reuse the DMA buffer or start another strip after a fault.
        // Other services keep running; diagnostics expose the error.
        break;
    }
}

void ws2805_show(const uint8_t *frame) {
    if (!frame)
        return;
    memcpy(framebuf, frame, sizeof(framebuf));
    frame_pending = true;
    ddp_update_timeout = DDP_COM_TIMEOUT_MS;
}

/**
 * Set pattern from telnet, commands in table pattern_table[]
 * 
 */
uint8_t set_pattern_index(uint8_t index) {
    if (index == 0) {
        pattern_index = PAT_ZERO;
    } else if (index > count_of(pattern_table)) {
        pattern_index = PAT_AUTO;
    } else {
        pattern_index = index;
        if (pattern_table[index - 1u].one_shot) {
            ddp_update_timeout = 0;
            pattern_table[index - 1u].pat(&framebuf[0][0][0], NUM_STRIPS, NUM_PIXELS);
            frame_pending = true;
        }
    }
    return pattern_index;
}

/**
 * Used only in telnet
 */
uint8_t get_pattern_index(void) {
    return pattern_index;
}

/**
 * Called from main loop every period_patt (default 20ms)
 */
void ws2805_pattern_loop(uint32_t period_ms) {
    static uint16_t loop_count;
    static uint pat;

    if (ddp_update_timeout) {
        ddp_update_timeout = ddp_update_timeout >= period_ms ? ddp_update_timeout - period_ms : 0;
        return;
    }
    if (pattern_index > 0 && pattern_index <= count_of(pattern_table) &&
        pattern_table[pattern_index - 1u].one_shot)
        return;

    if (pattern_index > 0 && pattern_index <= count_of(pattern_table)) {
        pat = pattern_index - 1u;
        if (pattern_last_index != pattern_index) {
            pattern_last_index = pattern_index;
            loop_count = 0;
        }
    } else if (pattern_index == PAT_AUTO) {
        if (pattern_table[pat].one_shot) {
            for (pat = 0; pat < count_of(pattern_table); ++pat)
                if (!pattern_table[pat].one_shot)
                    break;
            loop_count = 0;
        }
        if (++loop_count > 800) {
            loop_count = 0;
            do {
                pat = (uint)((unsigned)rand() % count_of(pattern_table));
            } while (pattern_table[pat].one_shot);
            pattern_last_index = (uint8_t)(pat + 1u);
        }
    } else if (pattern_index != PAT_IDLE) {
        pattern_index = PAT_IDLE;
        memset(framebuf, 0, sizeof(framebuf));
        frame_pending = true;
        return;
    } else {
        return;
    }

    pattern_table[pat].pat(&framebuf[0][0][0], NUM_STRIPS, NUM_PIXELS);
    frame_pending = true;
}
