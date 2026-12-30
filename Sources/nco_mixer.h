// SPDX-License-Identifier: BSD-3-Clause
// Copyright 2026 Lime Microsystems

#ifndef NCO_MIXER_H
#define NCO_MIXER_H

#include "vcpu.h"

#include <cstdint>

// Shifts the spectrum of dmem_lines DMEM lines (32 samples each) of samples in place, which must be DMEM line aligned:
//   x[n] *= exp(j * 2pi * freq_ctrl_word * (sample_index + n) / 2^32)
// freq_ctrl_word / 2^32 is the shift as a fraction of the sample rate, positive is up. dmem_lines must not be 0.
// The phase depends only on the sample's index, there is no state to keep between the calls.
// A sample's I and Q can grow by up to sqrt(2), they saturate at full scale.
void nco_mix(cfixed16_t *samples, uint16_t dmem_lines, int32_t freq_ctrl_word, uint32_t sample_index);

#endif
