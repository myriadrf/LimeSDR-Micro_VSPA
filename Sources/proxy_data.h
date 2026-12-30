#ifndef LIME_POSTED_STATS_H
#define LIME_POSTED_STATS_H

#include "vcpu.h"
#include "fw_config.h"

#include <stdint.h>
#include <stdbool.h>

// time non critical data that's periodically posted to host memory
// Host could poll them from it's own memory without needlesly increasing load on AXI bus.
typedef struct Proxy_Data {
    uint32_t rx_dma_done;
    uint32_t tx_dma_done;
    uint16_t tx_udr;
    uint16_t tx_drop;
    uint16_t rx_ovr;
    uint16_t rx_drop;
} proxy_data_t;

extern proxy_data_t proxy DMEM_LINE_TAIL;
extern bool proxy_dirty;

// LA9310 address of the host buffer that proxy is posted to, 0 = none. Written by host through the features map
// (VSPA_MMAP_PROXY_ADDRESS).
extern volatile uint32_t proxy_address;

void proxy_clear(void);

#endif // LIME_POSTED_STATS_H
