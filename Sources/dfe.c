/* SPDX-License-Identifier: BSD-3-Clause */

/*
 * Copyright 2024 NXP
 */

#include "dfe.h"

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
