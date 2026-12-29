/* SPDX-License-Identifier: BSD-3-Clause */

/*
 * Copyright 2024 NXP
 */

#ifndef DFE_H_
#define DFE_H_

#include "vcpu.h"
#include <stdint.h>
#include "txiqcomp.h"

#include "fw_config.h"
#include "vspa_memorymap.h"

// Per channel QEC parameters, written by host through the features map (VSPA_CHANNEL_RX/TX_QEC_ARRAY). Not DMEM line
// aligned: the kernel only reads the line aligned qec_work_params copy.
extern vspa_qec_params_t rx_qec_params[RX_CHANNEL_COUNT];
extern vspa_qec_params_t tx_qec_params[TX_CHANNEL_COUNT];

// Sets all channels' QEC to passthrough
void qec_init(void);

// txiqcomp loads the whole DMEM line holding its config and reads the parameters at fixed offsets from the line start,
// so the config must be DMEM line aligned. The per channel parameters share DMEM lines, so the channel's parameters are
// copied into this line aligned work config before each call. Also gives the kernel a consistent snapshot of them.
extern structTXIQCompParams qec_work_params _VSPA_VECTOR_ALIGN;

// Copies params into qec_work_params with all of them multiplied by 2^gain_log2, which scales the kernel's output by the
// same gain: the sample format conversion (12-bit samples <-> 16-bit full scale) rides on the QEC pass. txiqcomp computes
// in single precision and rounds and saturates only on output, so this is the same as scaling its output, with one
// rounding less.
structTXIQCompParams *qec_load(const vspa_qec_params_t *params, int16_t gain_log2);

// @param channel the channel streamed by the pipe whose samples are corrected
// @param gain_log2 output gain, power of 2 exponent
static inline void rx_qec_correction(uint16_t channel, cfixed16_t *dataOut, const cfixed16_t *dataIn, uint16_t dmem_lines_count,
                                     int16_t gain_log2) {
    txiqcomp((vspa_complex_fixed16 *)dataIn, (vspa_complex_fixed16 *)dataOut, qec_load(&rx_qec_params[channel], gain_log2),
             dmem_lines_count);
}

static inline void tx_qec_correction(uint16_t channel, cfixed16_t *dataOut, const cfixed16_t *dataIn, uint16_t dmem_lines_count,
                                     int16_t gain_log2) {
    txiqcomp((vspa_complex_fixed16 *)dataIn, (vspa_complex_fixed16 *)dataOut, qec_load(&tx_qec_params[channel], gain_log2),
             dmem_lines_count);
}

// Rx DC offset tracking (vspa_qec_params_t::dc_tracking_log2). Call with every ADC buffer after its rx_qec_correction().
// @param samples the corrected samples
// @param gain_log2 the gain given to rx_qec_correction()
void rx_dc_track(uint16_t pipe, uint16_t channel, const cfixed16_t *samples, uint16_t dmem_lines_count, int16_t gain_log2);
// The pipe's tracking starts over from the channel's dc_offset_i/q
void rx_dc_track_reset(uint16_t pipe);

#endif /* DFE_H_ */
