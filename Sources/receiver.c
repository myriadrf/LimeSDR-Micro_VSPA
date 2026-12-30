// SPDX-License-Identifier: BSD-3-Clause
// Copyright 2026 Lime Microsystems

#include "receiver.h"
#include "transmitter.h"

#include "dmac.h"
#include "dfe.h"
#include "tone_generator.h"
#include "l1-trace.h"

#include "dma_common.h"
#include "iqstream_signals.h"
#include "vspa_iqstream.h"
#include "phytimer.h"
#include "proxy_data.h"
#include "host_config.h"
#include "nco_correlator.h"
#include "nco_mixer.h"
#if MAX_DECIMATION_EXPONENT > 0
#include "decimation/decimation.h"
#else
#define DEC_INPUT_COUNT ADC_XFER_SAMPLES_COUNT // no decimation in this build
#endif

#include "ditfft.h"
#if RX_PACK12
#include "compression16_12b.h"
#endif

#include "opstatus.h"

#define ADC_XFER_SAMPLE_COUNT ADC_XFER_SAMPLES_COUNT
#if ADC_XFER_SAMPLE_COUNT != DEC_INPUT_COUNT
#error "decimation cascades are sized for a different ADC transfer size"
#endif
#define ADC_XFER_SIZE_BYTES (ADC_XFER_SAMPLE_COUNT * 4)
#define ADC_DMEM_LINES_COUNT (ADC_XFER_SIZE_BYTES / 128)

// samples in a DDR transfer, and its size: 4 bytes per sample, 3 when packed to 12 bits
#define DDR_XFER_SAMPLE_COUNT ADC_XFER_SAMPLE_COUNT
#if RX_PACK12
#if MAX_DECIMATION_EXPONENT > 0
#error "12-bit packed Rx has no decimation"
#endif
#if ADC_XFER_SAMPLE_COUNT * 4 != COMP16_12BIT_BLOCK_SIZE
#error "an ADC transfer must be one 12-bit packing block"
#endif
#define DDR_XFER_SIZE_BYTES (DDR_XFER_SAMPLE_COUNT * 3)
#define DDR_WRITE_DMA_FLAGS DMAC_WR // comp16_12b outputs 2's complement already
#else
#define DDR_XFER_SIZE_BYTES (DDR_XFER_SAMPLE_COUNT * 4)
#define DDR_WRITE_DMA_FLAGS DMAC_WRC
#endif
#if DDR_XFER_SIZE_BYTES > DDR_XFER_SAMPLES_COUNT * 4
#error "Rx DDR buffer stride too small"
#endif

// How far in the future sampling restart is scheduled, doubled on each failed attempt
#define RX_RESYNC_LEAD_TICKS 1024
#define RX_RESYNC_MAX_ATTEMPTS 6
// Lead of the restart after a Tx window (half duplex gating), doubled on each failed attempt too
#define RX_GATE_LEAD_TICKS 512

// DC offset tracking on hold for a Tx window also skips this much around it, for the PA and RF switch, which switch up to
// 128 ticks from the window's edges (tx_tdd_config_t), and the delays of the analog paths
#define RX_DC_HOLD_MARGIN_TICKS 256

#define RX_DFT_SIZE ADC_XFER_SAMPLE_COUNT // samples: one ADC buffer
#define RX_DFT_BIN_FCW ((uint32_t)(0x80000000u / (RX_DFT_SIZE >> 1))) // frequency offset of 1 DFT bin

static uint32_t rx_dft_fcw; // at the ADC sample rate
static bool rx_dft_pending; // the capture's buffer has not been measured yet

// The host reads the DFT result from .state.sum on. The correlator counts the mixer's phase from the time in
// phase_origin, so the host rotates sum by fcw * (the ADC sample index of phase_origin) to reference it to the PHY timer's
// origin instead: a tone coherent with the sample clock then keeps its phase from one DFT to the next.
static struct {
    nco_correlator_t state;
    uint32_t phase_origin; // phytime, RX_DFT_SIZE / 2 samples before the capture's start
} dft_result;

extern uint32_t stream_origin_phyticks;
// QEC output gain, power of 2 exponent: when user sample format is 12bit fullscale, downscale from ADC 16bit fullscale
static int16_t rx_format_gain_log2[RX_PIPE_COUNT];

cfixed16_t adc_buffer[RX_PIPE_COUNT][MAX_DMA_ENQ * ADC_XFER_SAMPLE_COUNT] __attribute__((section(".bss.ippu"))) _VSPA_VECTOR_ALIGN;
cfixed16_t ddr_write_buffer[RX_PIPE_COUNT][MAX_DMA_ENQ * DDR_XFER_SAMPLES_COUNT] DMEM_LINES;

// Decimation filter state

tone_state_t rx_generator[RX_PIPE_COUNT];

struct PipeStats rx_stats[RX_PIPE_COUNT];

dma_tcd_fifo_t rx_output_blocks[RX_PIPE_COUNT];
vspa_dma_hif_t rx_hdma[RX_PIPE_COUNT] = {
    { .htv_tcd_pending_flag_mask = HTV_SIGNAL_RXLANE0_TCD_PENDING, .vth_tcd_done_flag_mask = VTH_SIGNAL_RXLANE0_TCD_DONE },
#if RX_PIPE_COUNT > 1
    { .htv_tcd_pending_flag_mask = HTV_SIGNAL_RXLANE1_TCD_PENDING, .vth_tcd_done_flag_mask = VTH_SIGNAL_RXLANE1_TCD_DONE },
#endif
};
dma_tcd_t rx_wip_tcd[RX_PIPE_COUNT]; // working copy of input tcd, so the original could be recirculated.

ddr_pipeline_t rx_ddr[RX_PIPE_COUNT] = {
    { .base_buffer = ddr_write_buffer[0], .dma_channel = DDR_WR_DMA_CHANNEL_1 },
#if RX_PIPE_COUNT > 1
    { .base_buffer = ddr_write_buffer[1], .dma_channel = DDR_WR_DMA_CHANNEL_2 },
#endif
};
rx_pipeline_t rx_pipe[RX_PIPE_COUNT];
#if RX_PIPE_COUNT > 2
#error "add rx_axiq_configs[], rx_adc[], rx_ddr[] and rx_hdma[] initializers for the extra pipes"
#endif
// Set for the pipe's channel by rx_pipe_setup(). There is no init at boot, and the host aborts the lanes before it primes
// them, so the defaults have to be complete for axiq_pipe_reset().
axiq_config_t rx_axiq_configs[RX_PIPE_COUNT] = {
    AXIQ_CONFIG_RX(VSPA_RX0),
#if RX_PIPE_COUNT > 1
    AXIQ_CONFIG_RX(VSPA_RX1),
#endif
};
adc_pipeline_t rx_adc[RX_PIPE_COUNT] = {
    { .afe.base_buffer = adc_buffer[0], .afe.config = &rx_axiq_configs[0], .channel = VSPA_RX0 },
#if RX_PIPE_COUNT > 1
    { .afe.base_buffer = adc_buffer[1], .afe.config = &rx_axiq_configs[1], .channel = VSPA_RX1 },
#endif
};

// Written by host through the features map (VSPA_CHANNEL_RX_CONFIG_ARRAY)
vspa_channel_config_t rx_channel_cfg[RX_CHANNEL_COUNT];

static inline __attribute__((always_inline)) const vspa_channel_config_t *rx_pipe_cfg(uint16_t pipe) {
    return &rx_channel_cfg[rx_adc[RX_PIPE_INDEX(pipe)].channel];
}
// Decimation exponent, 0 in a build without decimation whatever the host set
static inline uint16_t rx_pipe_exponent(uint16_t pipe) {
    return MAX_DECIMATION_EXPONENT > 0 ? rx_pipe_cfg(pipe)->oversample_exponent : 0;
}

static inline void rx_decimation_clear(uint16_t pipe) {
    pipe = RX_PIPE_INDEX(pipe);
#if MAX_DECIMATION_EXPONENT > 0
    decimation_clear(&dec_pipe[pipe]);
#endif
}

// Converts ADC sample time (phytime ticks since stream origin) of a DDR buffer's end into the user facing timestamp
// (samples count after decimation) of its first sample.
// With the ADC clock divider disabled, one PHY timer tick is two ADC samples.
static inline counter64_t ddr_buffer_timestamp(const counter64_t *end_phyticks, uint32_t start_delay, uint16_t oversample_exponent,
                                               uint16_t clock_divider_disabled) {
    uint32_t lsb = end_phyticks->lsb;
    uint32_t msb = end_phyticks->msb;
    if (lsb < start_delay)
        --msb;
    lsb -= start_delay;
    if (clock_divider_disabled) {
        msb = (msb << 1) | (lsb >> 31);
        lsb <<= 1;
    }
    if (oversample_exponent) { // a shift by 32 is undefined
        lsb = (lsb >> oversample_exponent) | (msb << (32 - oversample_exponent));
        msb >>= oversample_exponent;
    }
    if (lsb < DDR_XFER_SAMPLE_COUNT)
        --msb;
    counter64_t timestamp;
    timestamp.lsb = lsb - DDR_XFER_SAMPLE_COUNT;
    timestamp.msb = msb;
    return timestamp;
}

// Not a struct assignment, which is expanded at each use
static __noinline void tcd_copy(dma_tcd_t *dst, const dma_tcd_t *src) {
    volatile uint32_t *const d = (volatile uint32_t *)dst;
    const volatile uint32_t *const s = (const volatile uint32_t *)src;
    for (uint16_t i = 0; i < sizeof(dma_tcd_t) / sizeof(uint32_t); ++i)
        d[i] = s[i];
}

static __noinline void rx_wip_tcd_load(uint16_t pipe) {
    pipe = RX_PIPE_INDEX(pipe);
    rx_pipeline_t *const rx = &rx_pipe[pipe];
    dma_tcd_fifo_t *const outputs = &rx_output_blocks[pipe];
    tcd_copy(&rx_wip_tcd[pipe], tcd_fifo_front(&rx_hdma[pipe].tcd_table));
    rx->wip_tcd_output = &outputs->items[(outputs->tail + rx->outputs_closed) & TCD_FIFO_SIZE_MASK];
    dma_tcd_reset(rx->wip_tcd_output);
}

// The TCD being filled gets no more samples: its host buffer is recirculated to the back of the host's FIFO (host
// buffers are reused continuously) and the next one is loaded right away. Its output block is published once its last
// DDR write completes (rx_output_publish()), the host must not read the buffer before. Nothing waits for the write:
// at high sample rates the DDR write channel is hardly ever idle, and an ADC buffer lasts only a few us.
static void rx_wip_tcd_close(uint16_t pipe, uint32_t extra_flags) {
    pipe = RX_PIPE_INDEX(pipe);
    // timestamp and size are filled in while the data transfers are enqueued
    rx_pipe[pipe].wip_tcd_output->flags |= extra_flags;
    ++rx_pipe[pipe].outputs_closed;

    tcd_copy(tcd_fifo_back(&rx_hdma[pipe].tcd_table), tcd_fifo_front(&rx_hdma[pipe].tcd_table));
    tcd_fifo_pop(&rx_hdma[pipe].tcd_table);
    tcd_fifo_push(&rx_hdma[pipe].tcd_table);
    rx_wip_tcd_load(pipe);
}

// Publishes the oldest closed TCD's output block: its samples are all in the host buffer. DDR writes complete in order,
// so closed TCDs complete in order too.
static void rx_output_publish(uint16_t pipe) {
    pipe = RX_PIPE_INDEX(pipe);
    if (rx_pipe[pipe].outputs_closed == 0)
        return; // should not happen
    --rx_pipe[pipe].outputs_closed;
    tcd_fifo_push(&rx_output_blocks[pipe]);
    ++rx_hdma[pipe].tcd_table.done;
    ++proxy.rx_dma_done;
    proxy_dirty = true;
    vspa_to_host_signal(rx_hdma[pipe].vth_tcd_done_flag_mask);
}

// Samples following the ones already written are lost. TCD buffer must contain only contiguous samples,
// so partially filled TCD is completed early: published when its last DDR write completes, or right away if it has
// none in flight.
// Not inlined into its four callers: it is off the per-buffer path, and PRAM is short.
static __noinline void rx_wip_tcd_discontinuity(uint16_t pipe, uint32_t flags) {
    pipe = RX_PIPE_INDEX(pipe);
    rx_pipeline_t *const rx = &rx_pipe[pipe];
    // nothing written into it yet
    if (!tcd_is_valid(&rx_wip_tcd[pipe]) || rx->wip_tcd_output->size == 0)
        return;
    ddr_pipeline_t *const ddr = &rx_ddr[pipe];
    if (ddr_xfer_in_flight(ddr) == 0) {
        rx_wip_tcd_close(pipe, flags);
        rx_output_publish(pipe);
        return;
    }
    // the last write in flight is this TCD's: the earlier TCDs' writes completed before its first one was enqueued
    ddr->meta[(ddr->count_dmac_enque - 1) & 0x1].flags |= IQSTREAM_DMA_TCD_END;
    rx_wip_tcd_close(pipe, flags);
}

#if RX_TX_GATING
// Rx gating during Tx windows (half duplex in the VSPA_HIGH_RATE build). Above 122.88 MS/s the Tx host reads need
// several multi-burst DMA channels, and the round robin of the three DMA read engines then starves the ADC (AXIQ
// overruns). So the ADC stops for each Tx window: when the ADC buffer being filled overlaps the window (or the one that
// completed does, if the window was scheduled late), its DMA is aborted and its FIFO disabled. Sampling restarts as
// after an overrun (rx_restart()), with rx_allowed raised at the window's end, scheduled as soon as the END is known
// (dac_schedule_end()), which keeps the timestamps exact. The gap is the window rounded out to whole ADC buffers plus
// the restart's lead, about 512 samples more than the burst at 153.6 MS/s. While the ADC samples, the Tx host reads go
// one at a time (tx_ddr_pick_channel()).
// Lowering rx_allowed alone does not do: with the FIFO enabled, the ADC DMA then keeps completing buffers, faster than
// the sample rate and without samples in them.
static bool rx_gated; // the ADC of pipe 0 is stopped for a Tx window

// Host-readable in DMEM (address in the .map)
struct RxGateStats {
    uint32_t stops; // ADC stopped for a Tx window
    uint32_t restarts; // ADC restarted after one
} rx_gate_stats;
#else
static const bool rx_gated = false;
#endif

static inline void rx_adc_pipe_reset(adc_pipeline_t *adc) {
#if RX_TX_GATING
    rx_gated = false;
#endif
    afe_pipe_reset(&adc->afe);
    adc->phyticks.lsb = 0;
    adc->phyticks.msb = 0;
    adc->sampling = false;
}

static inline void rx_ddr_pipe_reset(uint16_t pipe) {
    pipe = RX_PIPE_INDEX(pipe);
    ddr_pipeline_t *const ddr = &rx_ddr[pipe];
    ddr_pipe_reset(ddr);

    rx_wip_tcd[pipe].size = 0;
    rx_wip_tcd[pipe].flags = 0;
    rx_pipe[pipe].outputs_closed = 0;
    rx_pipe[pipe].in_gap = false;
    rx_pipe[pipe].gap_flag_pending = false;

    tcd_fifo_reset(&rx_hdma[pipe].tcd_table);
    tcd_fifo_reset(&rx_output_blocks[pipe]);
    rx_pipe[pipe].wip_tcd_output = tcd_fifo_back(&rx_output_blocks[pipe]);
    dma_tcd_reset(rx_pipe[pipe].wip_tcd_output);
    // memset16(ddr->meta, 0, sizeof(ddr->meta));

    const uint32_t dma_mask = (1 << ddr->dma_channel);
    dmac_abort(dma_mask);
    WAIT_FOR(!dmac_is_running(dma_mask), VSPA_DEFAULT_TIMEOUT);
    dma_clear_all_bits(dma_mask);
}

// Prime ADC AXIQ and DMA engine, the actual start is triggered by phytimer
static inline void initial_adc_enq(afe_pipeline_t *afe) {
    const axiq_config_t *const axiq = afe->config;

    axiq_pipe_enable(axiq);

    // enque two reads
    const uint32_t dma_ctrl = axiq->dmac_ctrl_flags | DMAC_TRIG_VCPU | DMAC_PEND_EXT;
    dmac_prep_a_s(ADC_XFER_SIZE_BYTES, axiq->axi_fifo_addr);
    dmac_enable_v_c(dma_ctrl, VCPU_ADDR_FOR_DMA(afe->base_buffer));
    TRACE_DMA_BEGIN(afe_dma_channel(afe), afe->count_dmac_enque & 1);
    // ++rx_stats[pipe].afe_enq;
    ++afe->count_dmac_enque;
    dmac_enable_v_c(dma_ctrl, VCPU_ADDR_FOR_DMA(&afe->base_buffer[ADC_XFER_SAMPLE_COUNT]));
    // TRACE_DMA_BEGIN(axiq->dma_channel, rx_stats[pipe].afe_enq & 1);
    // ++rx_stats[pipe].afe_enq;
    ++afe->count_dmac_enque;
}

// @param timestamp of the first sample in the buffer
static void rx_lane_try_ddr_enqueue(uint16_t pipe, const cfixed16_t *buffer, counter64_t timestamp) {
    pipe = RX_PIPE_INDEX(pipe);
    TRACE_START_DURATION(t1);
    rx_pipeline_t *const rx = &rx_pipe[pipe];
    ddr_pipeline_t *const ddr = &rx_ddr[pipe];
    if (!dmac_is_available(1 << ddr->dma_channel)) {
        // should not happen. DDR transfers should complete faster than ADC acquisition.
        // IF ddr is not available, then realtime work is not possible.
        ++rx_stats[pipe].dfe_ovr;
        ++proxy.rx_ovr;
        proxy_dirty = true;
        rx_wip_tcd_discontinuity(pipe, IQSTREAM_TRUNCATED);
        return;
    }

    if (!tcd_is_valid(&rx_wip_tcd[pipe])) {
        if (tcd_fifo_isempty(&rx_hdma[pipe].tcd_table)) {
            ++rx_stats[pipe].dfe_udr;
            rx_wip_tcd_discontinuity(pipe, IQSTREAM_TRUNCATED);
            return;
        }
        rx_wip_tcd_load(pipe);
    }

    volatile dma_tcd_t *const tcd = &rx_wip_tcd[pipe];
    const uint32_t xfer_size = tcd->size > DDR_XFER_SIZE_BYTES ? DDR_XFER_SIZE_BYTES : tcd->size;

    iowr(DMA_DMEM_PRAM_ADDR, VCPU_ADDR_FOR_DMA(buffer));
    iowr(DMA_AXI_ADDRESS, tcd->la9310_mem_address);
    iowr(DMA_AXI_BYTE_CNT, xfer_size);

    if (rx->wip_tcd_output->size == 0) {
        // first samples going into the TCD buffer
        if (rx->gap_flag_pending) {
            rx->wip_tcd_output->flags |= IQSTREAM_HALF_DUPLEX_GAP;
            rx->gap_flag_pending = false;
        }
        rx->wip_tcd_output->la9310_mem_address = tcd->la9310_mem_address;
        rx->wip_tcd_output->timestamp_lsb = timestamp.lsb;
        rx->wip_tcd_output->timestamp_msb = timestamp.msb;
    }

    tcd->la9310_mem_address += xfer_size;
    tcd->size -= xfer_size;
    rx->wip_tcd_output->size += xfer_size;

    meta_t *const ddr_meta = ddr_next_enq_meta(ddr);
    ddr_meta->flags = tcd->flags;

    // DDR writes complete faster than ADC reads, so no need for DMAC_TRIG_VCPU
    // VCPU will be triggered only by ADC transfers to maintain consistent pacing
    const uint32_t dma_ctrl = DDR_WRITE_DMA_FLAGS | ddr->dma_channel;
    iowr(DMA_XFR_CTRL, dma_ctrl);
    TRACE_DMA_BEGIN(ddr->dma_channel, ddr->count_dmac_enque & 1);
    ++ddr->count_dmac_enque;
    rx_stats[pipe].dfe_enq = ddr->count_dmac_enque;

    if (tcd->size == 0) {
        ddr_meta->flags |= IQSTREAM_DMA_TCD_END;
        rx_wip_tcd_close(pipe, 0);
    }

    TRACE_DURATION(T_DDR_WR_ENQ, DEFAULT_THREAD_ID, t1);
}

// Restarts sampling at a known phytime to reestablish samples timing. Samples that are still in the
// ADC path are dropped, already sent to DDR remain valid, as they were all received before the overrun.
// @param gate restart after a Tx window (half duplex gating), not after a loss
// @param not_before earliest phytime of the restart
static void rx_restart(uint16_t pipe, bool gate, uint32_t not_before) {
    pipe = RX_PIPE_INDEX(pipe);
    TRACE_START_DURATION(t1);
    adc_pipeline_t *const adc = &rx_adc[pipe];
    afe_pipeline_t *const afe = &rx_adc[pipe].afe;
    const axiq_config_t *const axiq = afe->config;

    // partially accumulated DDR block is dropped, filter history is not contiguous with restarted samples
    rx_decimation_clear(pipe);
    rx_wip_tcd_discontinuity(pipe, IQSTREAM_TRUNCATED);

    // keep restarted samples on the decimated samples grid, which is offset by the decimation delay
    const uint32_t align_mask = (1 << rx_pipe_exponent(pipe)) - 1;
    const uint32_t start_delay = rx_pipe[pipe].start_delay;
    // ADC sample time of the restart, if no samples would have been lost. Kept aside: resetting the pipe below zeroes it.
    const counter64_t phyticks = adc->phyticks;

    uint32_t start_phytime;
    // A restart after a Tx window follows a stopped ADC, there is nothing to resynchronise: only the comparator write
    // has to land in time.
    uint32_t lead = gate ? RX_GATE_LEAD_TICKS : RX_RESYNC_LEAD_TICKS;
    for (uint16_t attempt = 0;; ++attempt, lead <<= 1) {
        rx_adc_pipe_reset(adc);
        // The reset ends with rx_allowed going low, by a phytimer DMA write that may still be pending. Enabling the FIFO
        // before it lands left the AXIQ delivering at once without samples: every buffer completed early, overran, and
        // the resync repeated for ever (Rx never recovered from an overrun at high sample rates).
        timer_wait_done();
        initial_adc_enq(afe);

        if (attempt == RX_RESYNC_MAX_ATTEMPTS) {
            // Could not schedule in time, start immediately and estimate the time
            const uint32_t before_phytime = phytime_now();
            timer_trig_immediate_async(axiq->phytimer_id, ePhyTimerComparatorOut1);
            start_phytime = before_phytime + ((phytime_now() - before_phytime) >> 1);
            break;
        }

        uint32_t earliest = phytime_now() + lead;
#if RX_TX_GATING
        if ((int32_t)(not_before - earliest) > 0)
            earliest = not_before;
#else
        (void)not_before;
#endif
        const uint32_t start_offset =
            (((earliest - stream_origin_phyticks - start_delay) + align_mask) & ~align_mask) + start_delay;
        start_phytime = stream_origin_phyticks + start_offset;
        timer_trig_schedule_async(axiq->phytimer_id, ePhyTimerComparatorOut1, start_phytime);
        timer_wait_done();
        // Comparator triggers only on equality, if start time has already passed it might have been missed.
        if ((int32_t)(phytime_now() - start_phytime) < 0)
            break;
    }

    // The restart is within 2^31 ticks of the expected time, to either side of it
    const uint32_t start_phyticks = start_phytime - stream_origin_phyticks;
    const int32_t advance = (int32_t)(start_phyticks - phyticks.lsb);
    adc->phyticks.msb = phyticks.msb + (advance >> 31);
    if (start_phyticks < phyticks.lsb)
        ++adc->phyticks.msb;
    adc->phyticks.lsb = start_phyticks;
    adc->sampling = true;
    if (!gate)
        ++rx_stats[pipe].afe_drop;
    TRACE_DURATION(T_ADC_AXIQ_RST, DEFAULT_THREAD_ID, t1);
}

static void rx_resync(uint16_t pipe) { rx_restart(pipe, false, RX_TX_GATING ? phytime_now() : 0); }

// Whether the ADC buffer that starts at buffer_time (ADC sample time since the stream origin) overlaps a Tx transmission
// window widened by margin ticks at both ends
static bool rx_buffer_in_tx_window(uint16_t pipe, uint32_t buffer_time, uint32_t margin) {
    const uint32_t begin = stream_origin_phyticks + buffer_time;
    return tx_window_overlaps(begin - margin,
                              begin + (ADC_XFER_SAMPLE_COUNT >> rx_pipe_cfg(pipe)->clock_divider_disabled) + margin);
}

// DC offset tracking with an ADC buffer's corrected samples, unless it is on hold for a Tx window
static __noinline void rx_dc_update(uint16_t pipe, const cfixed16_t *samples, int16_t gain_log2, uint32_t buffer_time) {
    pipe = RX_PIPE_INDEX(pipe);
    const uint16_t channel = rx_adc[pipe].channel;
    const vspa_qec_params_t *const qec = &rx_qec_params[channel];
    if (qec->dc_tracking_log2 && qec->dc_tracking_tx_hold && rx_buffer_in_tx_window(pipe, buffer_time, RX_DC_HOLD_MARGIN_TICKS))
        return;
    rx_dc_track(pipe, channel, samples, ADC_DMEM_LINES_COUNT, gain_log2);
}

// Frequency shift of an ADC buffer's corrected samples, in place. Counts the mixer's samples from stream timestamp 0, so
// the phase needs no state and stays right over lost samples and gaps.
// @param buffer_time ADC sample time of the buffer's start, since the stream origin
static __noinline void rx_nco_mix(uint16_t pipe, cfixed16_t *samples, uint32_t buffer_time) {
    pipe = RX_PIPE_INDEX(pipe);
    const int32_t freq = host_config.rx_nco_freq[rx_adc[pipe].channel]; // read once, the host may write it at any time
    if (freq == 0)
        return;
    nco_mix(samples, ADC_DMEM_LINES_COUNT, freq,
            (buffer_time - rx_pipe[pipe].start_delay) << rx_pipe_cfg(pipe)->clock_divider_disabled);
}

// @param buffer ADC buffer, not QEC corrected yet
static void rx_work_to_ddr(uint16_t pipe, uint16_t channel, cfixed16_t *buffer, uint32_t buffer_time) {
    pipe = RX_PIPE_INDEX(pipe);
    rx_pipeline_t *const rx = &rx_pipe[pipe];
    ddr_pipeline_t *const ddr = &rx_ddr[pipe];
    cfixed16_t *const dest = ddr_next_enq_buffer(ddr);

    // read once, the host may write the config at any time
    const vspa_channel_config_t *const cfg = rx_pipe_cfg(pipe);
#if MAX_DECIMATION_EXPONENT > 0
    decimation_pipeline_t *const dec = &dec_pipe[pipe];
    const uint16_t exponent = cfg->oversample_exponent;

    // QEC also scales to the sample format: before decimation in place, otherwise straight into the DDR buffer
    cfixed16_t *const corrected = exponent ? buffer : dest;
    rx_qec_correction(channel, corrected, buffer, ADC_DMEM_LINES_COUNT, rx_format_gain_log2[pipe]);
    rx_dc_update(pipe, corrected, rx_format_gain_log2[pipe], buffer_time);
    rx_nco_mix(pipe, corrected, buffer_time);
    if (exponent)
        decimate_work(dec, exponent, dest + dec->samples_produced, buffer, ADC_XFER_SAMPLE_COUNT);
    else
        dec->samples_produced = DDR_XFER_SAMPLE_COUNT;
    const bool output_ready = dec->samples_produced >= DDR_XFER_SAMPLE_COUNT;
#elif RX_PACK12
    // 16-bit full scale QEC in place, then keep the top 12 bits of each sample (the host scales I12 itself)
    const uint16_t exponent = 0;
    rx_qec_correction(channel, buffer, buffer, ADC_DMEM_LINES_COUNT, 0);
    rx_dc_update(pipe, buffer, 0, buffer_time);
    rx_nco_mix(pipe, buffer, buffer_time);
    comp16_12b((unsigned short *)dest, (unsigned short *)buffer, 1);
    const bool output_ready = true;
#else
    const uint16_t exponent = 0;
    rx_qec_correction(channel, dest, buffer, ADC_DMEM_LINES_COUNT, rx_format_gain_log2[pipe]);
    rx_dc_update(pipe, dest, rx_format_gain_log2[pipe], buffer_time);
    rx_nco_mix(pipe, dest, buffer_time);
    const bool output_ready = true;
#endif

    if (output_ready) {
        if (dmac_is_complete(1 << ddr->dma_channel))
            rx_ddr_dma_complete(pipe);
        // The output buffer ends with the response to this ADC buffer's last samples. Timed from its end, as with two
        // decimation cascades the buffer's first output is produced several ADC buffers after its input arrived.
        // phyticks was already advanced to the end of this ADC buffer, by adc_dma_complete().
        const counter64_t timestamp =
            ddr_buffer_timestamp(&rx_adc[pipe].phyticks, rx->start_delay, exponent, cfg->clock_divider_disabled);
        rx_lane_try_ddr_enqueue(pipe, dest, timestamp);
#if MAX_DECIMATION_EXPONENT > 0
        decimate_output_consume(dec);
#endif
    }
}

// Measures the captured buffer, stops the lane and posts the result. The ADC transfer must not be enqueued again after
// it, or the ADC would keep running on the DFT path.
//
// The Hann window (coherent gain 1) is applied in the frequency domain, by summing DFTs at neighbouring bins:
//   w[n] = 1 - cos(2pi*n/N) = 1 + cos(2pi*m/N), m = n + N/2
//   sum(w[n] * x[n] * exp(-j*2pi*f*m)) = X(f) + (X(f - 1/N) + X(f + 1/N)) / 2
// With the mixer's phase counted from N/2 samples before the capture all the terms add up with the same sign, so one
// correlator accumulates them: X(f) twice, of samples scaled by 1/2.
static __noinline void rx_work_to_dft(uint16_t pipe, cfixed16_t *buffer) {
    pipe = RX_PIPE_INDEX(pipe);
    if (!rx_dft_pending)
        return; // a transfer that was already in flight when the DFT completed
    rx_dft_pending = false;

    rx_qec_correction(rx_adc[pipe].channel, buffer, buffer, ADC_DMEM_LINES_COUNT, -1);
    uint32_t fcw = rx_dft_fcw - RX_DFT_BIN_FCW;
    for (uint16_t i = 0; i < 4; ++i) { // bins -1, 0, 0, +1
        dft_result.state.phase = RX_DFT_SIZE / 2;
        nco_correlate(buffer, ADC_DMEM_LINES_COUNT, fcw, &dft_result.state);
        if (i != 1)
            fcw += RX_DFT_BIN_FCW;
    }

    rx_lane_stop(pipe);
    // Post the result. The words are written separately: MAKEDWORD() of a variable address puts it in both halves
    // (the host read 0x3408_3408), the LSB has to hold the status.
    iowr(VCPU_OUT_0_MSB, ADDR8(dft_result.state.sum));
    iowr(VCPU_OUT_0_LSB, (uint32_t)lime_Result_Success);
}

static inline void adc_dma_complete(uint16_t pipe) {
    pipe = RX_PIPE_INDEX(pipe);
    adc_pipeline_t *const adc = &rx_adc[pipe];
    afe_pipeline_t *const afe = &rx_adc[pipe].afe;

    TRACE_START_DURATION(t1);
    TRACE_DMA_END(afe_dma_channel(afe), afe->count_dmac_complete & 1);

    const uint16_t dma_mask = 1 << afe_dma_channel(afe);
    dmac_clear_complete(dma_mask); // don't care about complete, checking only event
    dmac_clear_event(dma_mask);

    ++afe->count_dmac_complete;
    ++rx_stats[pipe].afe_compl;
    const vspa_channel_config_t *const cfg = rx_pipe_cfg(pipe);
    const uint32_t buffer_ticks = ADC_XFER_SAMPLE_COUNT >> cfg->clock_divider_disabled;
    adc->phyticks.lsb += buffer_ticks;
    if (adc->phyticks.lsb < buffer_ticks) // carry
        ++adc->phyticks.msb;
    TRACE_DURATION(T_ADC_COMPLETE, DEFAULT_THREAD_ID, t1);
}

// Half duplex: whether the ADC buffer that starts at buffer_time (ADC sample time since the stream origin) overlaps a Tx
// transmission window. Gaps are whole ADC buffers, the ADC keeps sampling and its buffers keep their timing.
static inline bool rx_half_duplex_gap(uint16_t pipe, uint32_t buffer_time) {
    return rx_pipe_cfg(pipe)->half_duplex && rx_buffer_in_tx_window(pipe, buffer_time, 0);
}

#if RX_TX_GATING
// Stops the ADC for the current Tx window, until rx_gate_open(). Its buffers in flight are dropped.
// @return true if stopped
static bool rx_gate_stop(uint16_t pipe) {
    pipe = RX_PIPE_INDEX(pipe);
    if (pipe != 0 || !tx_window_active())
        return false;
    axiq_pipe_reset(&rx_adc[pipe].afe);
    rx_gated = true;
    ++rx_gate_stats.stops;
    return true;
}
#else
static inline bool rx_gate_stop(uint16_t pipe) {
    (void)pipe;
    return false;
}
#endif

// Drops an ADC buffer in a half duplex gap. At the gap's start the host buffer being filled is completed, the samples
// after the gap go into the next one with their own timestamp, flagged as following a gap, and the decimation filters
// restart.
static void rx_half_duplex_drop(uint16_t pipe) {
    pipe = RX_PIPE_INDEX(pipe);
    rx_pipeline_t *const rx = &rx_pipe[pipe];
    if (rx->in_gap)
        return;
    rx->in_gap = true;
    rx->gap_flag_pending = true;
    TRACE_EVENT(T_RX_HD_GAP, DEFAULT_THREAD_ID, 0);
    rx_decimation_clear(pipe);
    rx_wip_tcd_discontinuity(pipe, IQSTREAM_TRUNCATED);
}

void rx_pipe_process(uint16_t pipe) {
    pipe = RX_PIPE_INDEX(pipe);
    adc_pipeline_t *const adc = &rx_adc[pipe];
    afe_pipeline_t *const afe = &rx_adc[pipe].afe;

    // ADC buffers are ADC_XFER_SAMPLE_COUNT apart, not AXIQ_XFER_SAMPLES_COUNT like the DAC ones
    cfixed16_t *const completed_buffer = afe->base_buffer + (afe->count_dmac_complete & 0x1) * ADC_XFER_SAMPLE_COUNT;
    const uint32_t buffer_time = adc->phyticks.lsb;

    adc_dma_complete(pipe);
    if (axiq_fifo_errors(afe)) {
        // Unknown amount of samples were lost, completed buffer might already contain the gap.
        rx_resync(pipe);
        TRACE_DURATION(T_ADC_COMPLETE, DEFAULT_THREAD_ID, t1);
        return;
    }

    if (rx_pipe[pipe].work_path == RX_WORK_DDR && rx_half_duplex_gap(pipe, buffer_time)) {
        rx_half_duplex_drop(pipe);
        if (rx_gate_stop(pipe))
            return;
    } else {
        rx_pipe[pipe].in_gap = false;
        switch (rx_pipe[pipe].work_path) {
        case RX_WORK_DFT:
            rx_work_to_dft(pipe, completed_buffer);
            return; // lane stopped, don't enqueue the ADC again
        case RX_WORK_DDR:
        default:
            rx_work_to_ddr(pipe, adc->channel, completed_buffer, buffer_time);
            break;
        }
#if RX_TX_GATING
        // The buffer being filled overlaps the Tx window: stop before it, the gap starts at its first sample
        if (rx_pipe[pipe].work_path == RX_WORK_DDR && rx_half_duplex_gap(pipe, adc->phyticks.lsb)) {
            rx_half_duplex_drop(pipe);
            if (rx_gate_stop(pipe))
                return;
        }
#endif
    }

    // ADC self perpetuating, reenque new tranfer on each completion
    const axiq_config_t *const axiq = afe->config;
    dmac_enable(axiq->dmac_ctrl_flags | DMAC_TRIG_VCPU | DMAC_PEND_EXT, // flags
                ADC_XFER_SIZE_BYTES, // size
                axiq->axi_fifo_addr, // axi addr
                VCPU_ADDR_FOR_DMA(completed_buffer) // dmem addr
    );
    TRACE_DMA_BEGIN(afe_dma_channel(afe), afe->count_dmac_enque & 1);
    ++afe->count_dmac_enque;
    ++rx_stats[pipe].afe_enq;
}

// Writes that complete together set the channel's complete flag only once. Counting one write per flag would leave
// count_dmac_complete behind for good: every TCD end mark would then be seen one write late. So the flag is cleared
// first, then every write in flight is counted complete unless the channel is still running, in which case the last
// one is not. A write that completes after the clear sets the flag again.
void rx_ddr_dma_complete(uint16_t pipe) {
    pipe = RX_PIPE_INDEX(pipe);
    TRACE_START_DURATION(t1);
    ddr_pipeline_t *const ddr = &rx_ddr[pipe];
    const uint32_t dma_mask = 1 << ddr->dma_channel;
    dmac_clear_complete(dma_mask);
    dmac_clear_event(dma_mask);

    uint16_t completed = ddr_xfer_in_flight(ddr);
    if (completed > 1 && dmac_is_running(dma_mask))
        --completed;

    for (; completed > 0; --completed) {
        TRACE_DMA_END(ddr->dma_channel, ddr->count_dmac_complete & 1);
        const meta_t *const meta = ddr_next_complete_meta(ddr);
        ++ddr->count_dmac_complete;
        ++rx_stats[pipe].dfe_compl;

        if (meta->flags & IQSTREAM_DMA_TCD_END)
            rx_output_publish(pipe);
    }

    TRACE_DURATION(T_DDR_WR_COMPLETE, DEFAULT_THREAD_ID, t1);
}

// Sets the channel that the pipe streams and resets the pipe, which must be stopped (rx_lane_stop())
static __noinline void rx_pipe_setup(uint16_t pipe, uint16_t channel) {
    pipe = RX_PIPE_INDEX(pipe);
    rx_adc[pipe].channel = channel;
    rx_axiq_fill_config(&rx_axiq_configs[pipe], channel);
    rx_adc_pipe_reset(&rx_adc[pipe]);
    rx_ddr_pipe_reset(pipe);
    memset16(&rx_stats[pipe], 0, sizeof(struct PipeStats));
    rx_dc_track_reset(pipe);
    rx_decimation_clear(pipe);
}

void rx_lane_prime(uint16_t pipe) {
    pipe = RX_PIPE_INDEX(pipe);
    rx_format_gain_log2[pipe] = host_config.rx_pipe[pipe].sample_format == IQ_SAMPLE_FORMAT_I12 ? -4 : 0;
    rx_pipe_setup(pipe, host_config.rx_pipe[pipe].channel);
}

void rx_stream_start_delays(uint32_t rx_delay[]) {
    for (uint16_t i = 0; i < STREAM_RX_ALLOWED_COUNT; ++i)
        rx_delay[i] = 0;
    for (uint16_t pipe = 0; pipe < RX_PIPE_COUNT; ++pipe) {
        rx_pipe[pipe].start_delay = rx_pipe_cfg(pipe)->delay_phyticks;
        rx_delay[rx_axiq_configs[pipe].phytimer_id - PHY_TIMER_COMP_CH1_RX_ALLOWED] = rx_pipe[pipe].start_delay;
    }
}

// Stream start raises each Rx lane's rx_allowed at stream_origin_phyticks + its start_delay
void rx_stream_started(void) {
    for (int pipe = 0; pipe < RX_PIPE_COUNT; ++pipe) {
        rx_adc[pipe].phyticks.lsb = rx_pipe[pipe].start_delay;
        rx_adc[pipe].phyticks.msb = 0;
        rx_adc[pipe].sampling = true;
        rx_pipe[pipe].work_path = RX_WORK_DDR;
        rx_pipe[pipe].in_gap = false;
        rx_pipe[pipe].gap_flag_pending = false;
    }
}

#if RX_TX_GATING
bool rx_gate_sampling(void) { return rx_adc[0].sampling && !rx_gated && rx_pipe_cfg(0)->half_duplex; }

void rx_gate_open_at(uint32_t phytime) {
    if (!rx_gated)
        return;
    ++rx_gate_stats.restarts;
    rx_restart(0, true, phytime); // clears rx_gated
}
#endif

void rx_lane_stop(uint16_t pipe) {
    pipe = RX_PIPE_INDEX(pipe);
#if RX_TX_GATING
    rx_gated = false;
#endif
    axiq_pipe_reset(&rx_adc[pipe].afe);
    rx_adc[pipe].sampling = false;
}

int rx_dft_start(e_rx_channel channel, int32_t fcw) {
    const uint16_t pipe = 0;
    rx_lane_stop(pipe); // the channel it was streaming, the setup below only resets the new one
    rx_pipe_setup(pipe, channel);
    rx_pipe[pipe].work_path = RX_WORK_DFT;

    const vspa_channel_config_t *const cfg = rx_pipe_cfg(pipe);
    rx_dft_fcw = fcw >> cfg->oversample_exponent; // adjust for host side expected sample rate
    memset16(&dft_result, 0, sizeof(dft_result));
    rx_dft_pending = true;

    timer_wait_done(); // the reset's rx_allowed write has to land before the FIFO is enabled, see rx_restart()
    afe_pipeline_t *const afe = &rx_adc[pipe].afe;
    initial_adc_enq(afe);

    // give Rx enough delay, so that Tx samples would be transmitted with updated QEC values
    const uint32_t start_phytime = phytime_now() + (2 * RX_DFT_SIZE + 128);
    timer_trig_schedule_async(afe->config->phytimer_id, ePhyTimerComparatorOut1, start_phytime);
    dft_result.phase_origin = start_phytime - ((RX_DFT_SIZE / 2) >> cfg->clock_divider_disabled);

    return lime_Result_Success;
}

// On first TCD enqueues initial DMA transfers for further self triggering
void host_submitted_rx_tcd(uint16_t pipe) {
    pipe = RX_PIPE_INDEX(pipe);
    afe_pipeline_t *const afe = &rx_adc[pipe].afe;

    if (!tcd_is_valid(&rx_wip_tcd[pipe]) && !tcd_fifo_isempty(&rx_hdma[pipe].tcd_table))
        rx_wip_tcd_load(pipe);

    if (afe_buffers_in_flight(afe) >= MAX_DMA_ENQ || (pipe == 0 && rx_gated))
        return; // skip, all adc buffers busy, or the ADC is stopped for a Tx window

    // If rx_allowed is already active, FIFO would start receiving samples at unknown time.
    if (rx_adc[pipe].sampling && (int32_t)(phytime_now() - (stream_origin_phyticks + rx_pipe[pipe].start_delay)) >= 0)
        rx_resync(pipe);
    else
        initial_adc_enq(afe);
}