/**
 * Copyright (c) 2020 Raspberry Pi (Trading) Ltd.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <stdio.h>
#include <stdlib.h>
#include "port_common.h"

#include "wizchip_conf.h"
#include "loopback.h"
#include "config.h"
#include "network.h"
#include "ws2815_control_dma_seq.h"
#include "wizchip_custom.h"
#include "led_pattern.h"
#include "efu_update.h"
#include "partition.h"
#include "flash_cfg.h"
#include "telnet.h"

static repeating_timer_t timer;
volatile uint32_t tmr_ms_tick = 0;

// Basic network configuration, can be overridden by config loaded from flash
const network_t default_network = {
    .ip  = NETINFO_IP,
    .sn  = NETINFO_SN,
    .gw  = NETINFO_GW,
    .dns = NETINFO_DNS
};

bool timer_callback() {
    tmr_ms_tick++;     // Increment every 1 ms
    return true;    // Return true to keep repeating
}

// DDP variables
//                            (NUM_STRIPS*NUM_PIXELS*NUM_CHANNELS)
#define DDP_DATA_BUF_SIZE     (NUM_PIXELS*NUM_CHANNELS)  // clamp to your RAM
uint8_t ddp_buf_frame[DDP_DATA_BUF_SIZE]; // buffer for receiving DDP packets
// uint8_t rx_fb[NUM_STRIPS*NUM_PIXELS*NUM_CHANNELS]; // flat rx buffer for UDP DDP packets

void run_periodically_ws2815_tasks(void) {
    static uint32_t last_tmr_patt = 0;
    uint32_t period_patt = 20;  // ms

    // Create pattern, in the loop every 20 ms
    if (tmr_ms_tick - last_tmr_patt >= period_patt) {
        last_tmr_patt += period_patt;
        ws2815_pattern_loop(period_patt);
    }
    // Poll each main-loop iteration for prompt DMA and latch transitions.
    ws2815_poll();
}


int main() {

    // --- MCU Init ---
    stdio_init_all(); // Initialize the main control peripheral. Sets up UART/USB for logging
    gpio_init(OE_PIN);
    gpio_set_dir(OE_PIN, GPIO_OUT);
    gpio_put(OE_PIN, OE_OFF);
    sleep_ms(2000);
    // sleep_ms(8000);

    // --- WIZnet init with network configuration ---
    wizchip_custom_init(&default_network);

    show_current_partition();

    // --- Eth-Fw-Upd server init ---
    efu_server_init(TCP_EFU_SOCKET, TCP_EFU_PORT);

    // --- Telnet CLI init ---
    telnet_init();

    // --- Open UDP socket for DDP ---
    udp_ddp_init(UDP_DDP_SOCKET, UDP_DDP_PORT, ddp_buf_frame, DDP_DATA_BUF_SIZE);

    // --- LED driver init ---
    ws2815_init(); // Initialize WS2815 LED control

    // Create repeating timer with 1 ms interval
    if (!add_repeating_timer_ms(1, timer_callback, NULL, &timer)) {
        printf("Failed to add timer\n");
        while (1);
    }

    // absolute_time_t last_log = get_absolute_time();
    // gpio_init(PIN_TEST_14);
    // gpio_init(PIN_TEST_15);
    // gpio_set_dir(PIN_TEST_14, GPIO_OUT);
    // gpio_set_dir(PIN_TEST_15, GPIO_OUT);
 
    gpio_put(OE_PIN, OE_ON);
    init_start_strips();
    // --- Main loop ---
    while (true) {
        // time_start = time_us_32();  // compare with get_absolute_time()
        // remove: loopback_loop(message_buf);

        // Poll the TCP CLI for telnet connections and commands
        tcp_cli_service();          // Socket 0 : CLI                       [5000]
        // http_server_service();   // TCP_HTTP_SOCKET : HTTP (future)      [80]

        // Poll the Eth-Fw-Upd server for incoming firmware update requests
        efu_server_poll();          // TCP_EFU_SOCKET  : Eth-Fw-Upd         [4243]

        // Poll the UDP socket
        ddp_loop();
  
        // Manage ws2815 loop control
        run_periodically_ws2815_tasks();

        tight_loop_contents(); // yield to SDK
    }
}


