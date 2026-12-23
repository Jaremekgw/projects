/**
 * Sequential WS2815 output: one PIO state machine, one DMA channel, and
 * polled DMA/FIFO/reset transitions. Patterns and output share an RGB frame.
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
#include "ws2815_control_dma_seq.h"
#include "ws2815.pio.h"

#if NUM_CHANNELS != 3
#error "Sequential stairs output requires three RGB channels"
#endif
#if NUM_STRIPS == 0 || NUM_PIXELS == 0
#error "At least one strip and one pixel are required"
#endif

#define WS2815_BIT_RATE 800000.0f
// After FIFO empty, at most one eight-bit word remains in the OSR. Allow
// 10 us for that byte and at least 280 us reset low before switching pins.
#define WS2815_DRAIN_RESET_US 500u
#define WS2815_TRANSFER_TIMEOUT_US 100000u
#define DDP_COM_TIMEOUT_MS 2000u
#define PAT_AUTO 200u
#define PAT_ZERO 201u
#define PAT_IDLE 202u

typedef uint8_t strip_buffer_t[NUM_PIXELS][NUM_CHANNELS];
static strip_buffer_t framebuf[NUM_STRIPS];
// Hold a consistent frame for the entire sweep, even as patterns advance.
static strip_buffer_t sweep_frame[NUM_STRIPS];
// One byte per 32-bit FIFO word, in bits 31..24, MSB first.
static uint32_t dma_words[NUM_PIXELS * NUM_CHANNELS];

static PIO led_pio;
static uint led_sm;
static uint led_offset;
static uint led_dma;
static uint strip_index;
static uint64_t deadline_us;
static uint64_t startup_ready_us;
static bool startup_armed;
static uint32_t ddp_update_timeout;
static bool frame_pending;
static uint8_t pattern_index = PAT_IDLE;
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

// Preserve the existing telnet pattern indices.
static const pattern pattern_table[] = {
    pattern_snakes,
    pattern_random,
    pattern_sparkle,
    pattern_drop1,
    pattern_solid,
    pattern_jaremek,
};

static void start_strip(uint strip) {
    for (uint x = 0; x < NUM_PIXELS; ++x) {
        // Patterns store RGB; WS2815 expects G,R,B, as in the parallel driver.
        dma_words[x * NUM_CHANNELS] = (uint32_t)sweep_frame[strip][x][1] << 24u;
        dma_words[x * NUM_CHANNELS + 1u] = (uint32_t)sweep_frame[strip][x][0] << 24u;
        dma_words[x * NUM_CHANNELS + 2u] = (uint32_t)sweep_frame[strip][x][2] << 24u;
    }

    // The previous strip has completed its reset; its PIO output latch stays
    // low when side-set is reassigned to the next GPIO.
    uint pin = WS2815_PIN_BASE + strip;
    ws2815_program_init(led_pio, led_sm, led_offset, pin, WS2815_BIT_RATE);
    dma_channel_set_read_addr(led_dma, dma_words, false);
    deadline_us = time_us_64() + WS2815_TRANSFER_TIMEOUT_US;
    ++strips_started;
    output_state = OUTPUT_DMA;
    dma_channel_set_trans_count(led_dma, NUM_PIXELS * NUM_CHANNELS, true);
}

void ws2815_init(void) {
    bool ok = pio_claim_free_sm_and_add_program_for_gpio_range(
        &ws2815_program, &led_pio, &led_sm, &led_offset,
        WS2815_PIN_BASE, NUM_STRIPS, true);
    hard_assert(ok);
    int dma = dma_claim_unused_channel(false);
    hard_assert(dma >= 0);
    led_dma = (uint)dma;

    // Keep all not-yet-selected pins at the idle-low level.
    for (uint i = 0; i < NUM_STRIPS; ++i) {
        uint pin = WS2815_PIN_BASE + i;
        gpio_init(pin);
        gpio_put(pin, false);
        gpio_set_dir(pin, GPIO_OUT);
    }

    dma_channel_config cfg = dma_channel_get_default_config(led_dma);
    channel_config_set_transfer_data_size(&cfg, DMA_SIZE_32);
    channel_config_set_read_increment(&cfg, true);
    channel_config_set_write_increment(&cfg, false);
    channel_config_set_dreq(&cfg, pio_get_dreq(led_pio, led_sm, true));
    dma_channel_configure(led_dma, &cfg, &led_pio->txf[led_sm], dma_words,
                          NUM_PIXELS * NUM_CHANNELS, false);

    // The first poll follows OE enable in main; start the reset timer then.
    startup_armed = false;
    output_state = OUTPUT_IDLE;
    pattern_index = PAT_IDLE;
    frame_pending = true;
}

void ws2815_poll(void) {
    if (!startup_armed) {
        startup_ready_us = time_us_64() + WS2815_DRAIN_RESET_US;
        startup_armed = true;
        return;
    }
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
        deadline_us = time_us_64() + WS2815_TRANSFER_TIMEOUT_US;
        output_state = OUTPUT_DRAIN;
        break;
    case OUTPUT_DRAIN:
        if (pio_sm_is_tx_fifo_empty(led_pio, led_sm)) {
            deadline_us = time_us_64() + WS2815_DRAIN_RESET_US;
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
        // Keep the DMA buffer intact and do not start further strips. Other
        // services continue, and the frame diagnostic reports the fault.
        break;
    }
}

void ws2815_show(const uint8_t *frame) {
    if (!frame)
        return;
    memcpy(framebuf, frame, sizeof(framebuf));
    frame_pending = true;
    ddp_update_timeout = DDP_COM_TIMEOUT_MS;
}

uint8_t set_pattern_index(uint8_t index) {
    if (index == 0)
        pattern_index = PAT_ZERO;
    else if (index > count_of(pattern_table))
        pattern_index = PAT_AUTO;
    else
        pattern_index = index;
    return pattern_index;
}

uint8_t get_pattern_index(void) {
    return pattern_index;
}

void ws2815_pattern_loop(uint32_t period_ms) {
    static uint16_t loop_count;
    static uint pat;
    static uint8_t last_pattern;

    if (ddp_update_timeout) {
        ddp_update_timeout = ddp_update_timeout >= period_ms ? ddp_update_timeout - period_ms : 0;
        return;
    }
    if (pattern_index > 0 && pattern_index <= count_of(pattern_table)) {
        pat = pattern_index - 1u;
        if (last_pattern != pattern_index) {
            last_pattern = pattern_index;
            loop_count = 0;
        }
    } else if (pattern_index == PAT_AUTO) {
        if (++loop_count > 800) {
            loop_count = 0;
            pat = (uint)((unsigned)rand() % count_of(pattern_table));
            last_pattern = (uint8_t)(pat + 1u);
        }
    } else if (pattern_index != PAT_IDLE) {
        pattern_index = PAT_IDLE;
        memset(framebuf, 0, sizeof(framebuf));
        frame_pending = true;
        return;
    } else {
        return;
    }

    pattern_table[pat](&framebuf[0][0][0], NUM_STRIPS, NUM_PIXELS);
    frame_pending = true;
}

void ws2815_frame_diagnostics(char *buffer, size_t size) {
    if (!buffer || !size)
        return;
    static const char *const state_names[] = {"idle", "dma", "drain", "latch", "fault"};
    (void)snprintf(buffer, size,
        "Sequential %s strip %u; DMA strips started/completed %lu/%lu; "
        "sweeps %lu; errors %lu; pending %u\r\n",
        state_names[output_state], strip_index, (unsigned long)strips_started,
        (unsigned long)strips_dma_completed, (unsigned long)sweeps_completed,
        (unsigned long)output_errors, frame_pending ? 1u : 0u);
}
