#include "vspa_memorymap.h"

#include "l1-trace.h"
#include "receiver.h"
#include "transmitter.h"
#include "vspa_iqstream.h"
#include "fw_config.h"
#include "tdd.h"
#include "dfe.h"
#include "host_config.h"

extern struct ADC_lane rx_adc[];
extern struct PipeStats rx_stats[];
extern struct PipeStats tx_stats;
extern struct VSPA_Stats vspa_core_stats;
extern struct phytimer_ctrl_m4 m4_phytime_args;
extern tx_tdd_config_t tx_tdd;
extern uint32_t stream_origin_phyticks;

const fw_config_t fw_info = {
    .rx_pipe_count = RX_PIPE_COUNT,
    .tx_pipe_count = TX_PIPE_COUNT,
    .tx_idle_zero = 1,
    .max_decimation_exponent = MAX_DECIMATION_EXPONENT,
    .max_interpolation_exponent = MAX_INTERPOLATION_EXPONENT,
    .channel_delay = 1,
    .half_duplex = 1,
    .tx_ddr_max_channels = TX_DDR_MAX_CHANNELS,
    .rx_packed12 = RX_PACK12,
    .rx_dc_tracking = 1,
    .pipe_config = 1,
    .rx_channel_count = RX_CHANNEL_COUNT,
    .tx_channel_count = TX_CHANNEL_COUNT,
    .nco = 1,
};

volatile vspa_host_config_t host_config = {
    .rx_pipe = { { .channel = VSPA_RX0 }, { .channel = VSPA_RX1 } },
};
#if RX_PIPE_COUNT > VSPA_HOST_CONFIG_RX_PIPES
#error "vspa_host_config_t has too few Rx pipes"
#endif
#if RX_CHANNEL_COUNT > VSPA_HOST_CONFIG_RX_CHANNELS || TX_CHANNEL_COUNT > VSPA_HOST_CONFIG_TX_CHANNELS
#error "vspa_host_config_t has too few channels"
#endif

// table of memory locations that can be discovered by software and interacted directly
// Its 16 entries fill a DMEM line, one more takes a whole line (128 bytes) from the stack.
const vspa_feature_t features_map[] __attribute__((section(".mmap_entry"))) = {
#if TRACE_ENABLED
    { VSPA_MMAP_L1_TRACE, (uint32_t)&trace_hif },
#endif
    { VSPA_MMAP_STATS, (uint32_t)&rx_stats[0] },
    { VSPA_MMAP_STATS2, (uint32_t)&tx_stats },
    { VSPA_MMAP_TX_TONE_LANE0, (uint32_t)&tx_tone_state[0] },
    { VSPA_MMAP_VSPA_CORE_STATS, (uint32_t)&vspa_core_stats },
    { VSPA_MMAP_TX_TDD_CONFIG, (uint32_t)&tx_tdd },
    { VSPA_MMAP_FW_INFO, (uint32_t)&fw_info },
#if PHYTIMERS_THROUGH_M4
    { VSPA_MMAP_PHYTIME_SCHED, (uint32_t)&phytimer_data.m4_args },
#endif
    { VSPA_PIPE_RX_DMA_ARRAY, (uint32_t)&rx_hdma },
    { VSPA_PIPE_TX_DMA_ARRAY, (uint32_t)&tx_hdma },
    { VSPA_PIPE_RX_OUTPUT_ARRAY, (uint32_t)&rx_output_blocks },
    { VSPA_CHANNEL_RX_QEC_ARRAY, (uint32_t)&rx_qec_params },
    { VSPA_CHANNEL_TX_QEC_ARRAY, (uint32_t)&tx_qec_params },
    { VSPA_CHANNEL_RX_CONFIG_ARRAY, (uint32_t)&rx_channel_cfg },
    { VSPA_CHANNEL_TX_CONFIG_ARRAY, (uint32_t)&tx_channel_cfg },
    { VSPA_MMAP_STREAM_ORIGIN, (uint32_t)&stream_origin_phyticks },
    { VSPA_MMAP_HOST_CONFIG, (uint32_t)&host_config },
    { VSPA_MMAP_NONE, 0 }
};
