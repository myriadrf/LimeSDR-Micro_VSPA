// SPDX-License-Identifier: BSD-3-Clause
// Copyright 2026 Lime Microsystems

#ifndef TRANSMITTER_H
#define TRANSMITTER_H

#include "fw_config.h"

#include "iqplayer_commands.h"
#include "vcpu.h"
#include "vspa_dma_hif.h"
#include "tone_generator.h"
#include "afe_pipeline.h"
#include "ddr_pipeline.h"

#include <stdint.h>

typedef enum {
    VSPA_TX0,
} e_tx_channel;

typedef struct TxBufferMetaData {
    uint32_t phytime;
    uint32_t flags;
    // DDR buffer: samples the host provided, the rest of the buffer is zero padding.
    // DAC buffer: end of the span the DMA transfers (index past its last sample), DAC_XFER_SAMPLE_COUNT except in a
    // burst's last buffer
    uint16_t samples;
    uint16_t first; // DAC buffer: first sample the DMA transfers, non-zero when a late START skips the buffer's beginning
} tx_meta_t;

extern axiq_config_t tx_axiq_configs[TX_PIPE_COUNT];
extern vspa_channel_config_t tx_channel_cfg[TX_CHANNEL_COUNT];
extern vspa_dma_hif_t tx_hdma[TX_PIPE_COUNT];

// Tx DDR (host memory) read ring. The DAC needs a new 512-sample buffer every 16.7 us at 30.72 MS/s; with 2 ring
// buffers (33 us) a PCIe read latency spike, or a read rate a little below the sample rate during a long burst, leaves
// no DDR buffer ready inside the burst and the DAC timeline slips. 6 buffers (100 us), as in Lukas Brechtel's ring on
// the oai branch: at most MAX_DMA_ENQ reads are in flight on the DMA channel, the rest of the ring is read ahead as
// reads complete and refilled in the gap before the next burst. 6 is not a power of 2 and 2^32 is not a multiple of 6,
// so the ring slots are kept separately (enq_slot/cpl_slot/consumed_slot, as in Lukas's ring); the counters only count.
#if RX_PACK12
#define TX_DDR_RING 2 // the packed Rx build can't stream Tx: the ring's memory holds the DAC buffers (transmitter.c)
#else
#define TX_DDR_RING 6
#endif

// Host DDR reads go to up to TX_DDR_MAX_CHANNELS DMA channels (vspa_channel_config_t::tx_ddr_extra_channels, as far as
// the build has them, fw_config.h), DDR_RD_DMA_CHANNEL_1 and the next ones, each with at most MAX_DMA_ENQ reads queued.
// Each channel completes its reads in order, the channels complete them in any order.
#define TX_DDR_DMA_MASK (((1 << TX_DDR_MAX_CHANNELS) - 1) << DDR_RD_DMA_CHANNEL_1)

typedef struct TxDDR_channel {
    uint32_t count_enque;
    uint32_t count_complete;
    uint8_t slots[MAX_DMA_ENQ]; // ring slots of the reads in flight, indexed by their count & 1
} tx_ddr_channel_t;

typedef struct TxDDR_lane {
    // its meta[] and dma_channel are unused, Tx keeps its own meta ring and channels. count_dmac_complete counts the
    // reads completed in ring order: a read that completes before an earlier one on the other channel waits in
    // done_mask.
    ddr_pipeline_t ddr;
    tx_ddr_channel_t channels[TX_DDR_MAX_CHANNELS];
    uint8_t channel_count; // DMA channels in use, set at reset
    uint8_t next_channel; // the channel the next read prefers, they take turns
    uint8_t multi_burst_mask; // channels that read with multi-burst DMA, set at reset
    uint8_t done_mask; // ring slots whose reads completed out of ring order
    tx_meta_t meta[TX_DDR_RING];
    uint16_t ready_buffer_offset;
    uint8_t enq_slot; // ring slot of the next DDR read (count_dmac_enque mod ring_len)
    uint8_t cpl_slot; // ring slot of the next DDR read to complete (count_dmac_complete mod ring_len)
    uint8_t consumed_slot; // ring slot of the oldest ready buffer (buffers_consumed mod ring_len)
    uint8_t ring_len; // slots in use, TX_DDR_RING or less when the interpolator takes slots as its work memory
    // Interpolated outputs the burst still needs from its last DDR buffer: its samples' outputs plus the interpolator's
    // tail, which flushes the samples held in the filters' history. Non-zero from that buffer's first DAC buffer until its
    // last; while the outputs go on past the buffer's input, the buffer stays the current ready buffer, zeroed as input.
    uint32_t end_outputs_left;
} tx_ddr_pipeline_t;

static inline __attribute__((always_inline)) uint8_t tx_ddr_next_slot(const tx_ddr_pipeline_t *tx, uint8_t slot) {
    return slot + 1 == tx->ring_len ? 0 : slot + 1;
}

typedef struct DAC_lane {
    afe_pipeline_t afe;
    tx_meta_t meta[2];
    uint16_t channel;
    uint16_t tick_shift; // the channel's clock_divider_disabled, set at reset: a phytimer tick lasts 2^tick_shift DAC samples
    uint32_t next_phytime; // transmission without timestamps: phytime (from the stream origin) of its next DAC buffer
    uint32_t start_phytime; // phytime of the current transmission window's START
    uint32_t end_go_phytime; // phytime of the GO_1 event that closes the current transmission window
    bool end_scheduled;
    bool end_deferred; // END of a short burst: scheduled when its DAC buffer completes, after the START fired
    bool in_progress;
    bool force_start;
} dac_pipeline_t;

typedef struct TxPipeline {
    bool generate_tone;
} tx_pipeline_t;

extern tx_ddr_pipeline_t tx_ddr[TX_PIPE_COUNT];
extern tone_state_t tx_tone_state[TX_PIPE_COUNT];

// Only sets the pipe's channel, the pipe must be stopped (tx_lane_abort()). There is no init at boot: tx_lane_prime() and
// tx_tone_enable() reset what they use, one of them has to follow.
int tx_select_channel(uint16_t pipe, e_tx_channel channel);
int tx_set_sample_format(uint16_t lane, iq_sample_format_e format);

void tx_lane_prime(uint16_t lane);
void tx_lane_abort(uint16_t lane);

void dac_dma_complete(uint16_t lane);
void tx_ddr_complete(uint16_t lane);
void tx_lane_try_ddr_enqueue(uint16_t pipe, bool vcpu_trig);

int tx_tone_enable(uint16_t lane, bool enable);

void host_submitted_tx_tcd(uint16_t lane);
void tx_check_axiq_status(void);

// Rx half duplex: whether the phytime range [begin, end) overlaps a Tx transmission window, the current one (from the
// time its START is scheduled) or the last one that ended. Rx asks for its ADC buffers in order, shortly after each ends.
bool tx_window_overlaps(uint32_t begin, uint32_t end);
// Whether a Tx transmission window is scheduled or in progress (its START is scheduled and it has not ended yet)
bool tx_window_active(void);

void tx_external_trigger(void);

#endif /* IQMOS_RX_H_ */
