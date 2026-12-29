/* SPDX-License-Identifier: BSD-3-Clause */

/*
 * Copyright 2024 NXP
 */

#include "dfe.h"
#include "nco_correlator.h"

vspa_qec_params_t rx_qec_params[RX_CHANNEL_COUNT];
vspa_qec_params_t tx_qec_params[TX_CHANNEL_COUNT];
structTXIQCompParams qec_work_params DMEM_LINE_HEAD;

static void qec_params_reset(vspa_qec_params_t *params) {
    // ftaps {0, 0, 1, 1}: static IQ imbalance correction is passthrough
    params->dc_offset_i = 0.0;
    params->dc_offset_q = 0.0;
    params->ftaps[0] = 0.0;
    params->ftaps[1] = 0.0;
    params->ftaps[2] = 1.0;
    params->ftaps[3] = 1.0;
}

structTXIQCompParams *qec_load(const vspa_qec_params_t *params, int16_t gain_log2) {
    // Exact power of 2 scaling by adding to the float exponents, without float arithmetic on the VCPU. Zeros stay zero;
    // gains are small (+-4) and the parameters near 1, so the exponents do not overflow or underflow.
    const uint32_t *const src = (const uint32_t *)params;
    uint32_t *const dst = (uint32_t *)&qec_work_params;
    const uint32_t exponent_delta = (uint32_t)(int32_t)gain_log2 << 23;
    for (uint16_t i = 0; i < sizeof(structTXIQCompParams) / sizeof(uint32_t); ++i) {
        const uint32_t bits = src[i];
        dst[i] = (bits << 1) ? bits + exponent_delta : bits;
    }
    return &qec_work_params;
}

void qec_init(void) {
    for (uint16_t channel = 0; channel < RX_CHANNEL_COUNT; ++channel)
        qec_params_reset(&rx_qec_params[channel]);
    for (uint16_t channel = 0; channel < TX_CHANNEL_COUNT; ++channel)
        qec_params_reset(&tx_qec_params[channel]);
}

// The loop's integrator. nco_correlate() at frequency 0 adds the buffer's samples to it.
static struct {
    nco_correlator_t integrator;
    int16_t scale_log2; // dc_offset = -integrator.sum / 2^scale_log2, 0: not started
} rx_dc[RX_PIPE_COUNT];

// dst = -src * 2^log2 of a complex float, on the exponents as in qec_load(): the VCPU has no float arithmetic
static __noinline void negate_scale(uint32_t *dst, const uint32_t *src, int16_t log2) {
    const uint32_t delta = ((uint32_t)(int32_t)log2 << 23) + 0x80000000u;
    for (uint16_t i = 0; i < 2; ++i) {
        const uint32_t bits = src[i];
        dst[i] = (bits << 1) ? bits + delta : bits;
    }
}

void rx_dc_track_reset(uint16_t pipe) { rx_dc[pipe].scale_log2 = 0; }

void rx_dc_track(uint16_t pipe, uint16_t channel, const cfixed16_t *samples, uint16_t dmem_lines_count, int16_t gain_log2) {
    const uint16_t window_log2 = rx_qec_params[channel].dc_tracking_log2; // read once, the host may write it at any time
    if (window_log2 == 0) {
        rx_dc_track_reset(pipe);
        return;
    }
    uint32_t *const dc_offset = (uint32_t *)&rx_qec_params[channel].dc_offset_i;
    uint32_t *const sum = (uint32_t *)&rx_dc[pipe].integrator.sum;
    // The samples are scaled by the sample format's gain, dc_offset is not
    const int16_t scale_log2 = window_log2 + gain_log2;
    if (rx_dc[pipe].scale_log2 != scale_log2) { // started, or the window has changed
        rx_dc[pipe].scale_log2 = scale_log2;
        negate_scale(sum, dc_offset, scale_log2);
    }
    nco_correlate(samples, dmem_lines_count, 0, &rx_dc[pipe].integrator);
    negate_scale(dc_offset, sum, -scale_log2);
}
