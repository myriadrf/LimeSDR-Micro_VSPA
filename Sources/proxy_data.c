#include "proxy_data.h"

#include "dma_common.h"
#include "host_config.h"
#include "l1-trace.h"

#include "chip.h"

#define PROXY_DMA_CHANNEL DDR_WR_DMA_CHANNEL_3

proxy_data_t proxy DMEM_LINE_TAIL;
bool proxy_dirty = false;

void proxy_clear(void) { memset16(&proxy, 0, sizeof(proxy)); }

void proxy_post(void) {
    TRACE_START_DURATION(t1);
    const uint32_t address = host_config.proxy_address; // read once, the host may write it at any time
    if (address == 0)
        return;

    if (!dmac_is_available(1 << PROXY_DMA_CHANNEL))
        return;

    dmac_enable(DMAC_WR | PROXY_DMA_CHANNEL, SIZEOF8(proxy), address, ADDR8(proxy));

    proxy_dirty = false;
    TRACE_DURATION(T_PROXY, DEFAULT_THREAD_ID, t1);
}
