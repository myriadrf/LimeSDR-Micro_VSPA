#ifndef LIME_VSPA_FW_CONFIG_H
#define LIME_VSPA_FW_CONFIG_H

#include <stdint.h>

// VSPA_HIGH_RATE: the firmware build for sample rates above 122.88 MS/s (limesdr-micro-iqplayer-hr). It has no
// decimation and interpolation, which leaves PRAM for reading Tx samples from host memory on two DMA channels.
#ifdef VSPA_HIGH_RATE
#define MAX_DECIMATION_EXPONENT 0
#define MAX_INTERPOLATION_EXPONENT 0
#define TX_DDR_MAX_CHANNELS 4
#else
#define MAX_DECIMATION_EXPONENT 7
#define MAX_INTERPOLATION_EXPONENT 7
#define TX_DDR_MAX_CHANNELS 1
#endif

#define RX_CHANNEL_COUNT 4
// VSPA_RX_PACK12 (limesdr-micro-iqplayer-hr2rx, on top of VSPA_HIGH_RATE): two Rx pipes whose samples go to the host
// packed to 12 bits (comp16_12b, 3 bytes per IQ pair), for 2 Rx channels at rates whose 16-bit samples exceed the PCIe
// link (~900 MB/s, 2 x 112 MS/s). An ADC transfer is one compression block, 768 samples. Rx only: the DAC buffers
// (tone generator) take the Tx DDR ring's memory, so the build can't stream Tx.
#ifdef VSPA_RX_PACK12
#define RX_PIPE_COUNT 2
#define RX_PACK12 1
#else
#define RX_PIPE_COUNT 1
#define RX_PACK12 0
#endif

#define TX_CHANNEL_COUNT 1
#define TX_PIPE_COUNT 1

// The index of a pipe, constant when the build has a single one: the compiler then addresses the pipe's data directly,
// without computing the addresses, which takes much less PRAM and time. Functions that take a pipe start with
// pipe = RX_PIPE_INDEX(pipe), after checking its range if it comes from the host.
#define RX_PIPE_INDEX(pipe) (RX_PIPE_COUNT > 1 ? (pipe) : 0)
#define TX_PIPE_INDEX(pipe) (TX_PIPE_COUNT > 1 ? (pipe) : 0)

#define SAMPLES_IN_DMEM_LINE 32

// DMEM placement, see the .data section of LCF/la9310_iqplayer.lcf. The linker places objects in input order and does
// not sort them by alignment, so a DMEM line aligned object placed after unaligned data pads the rest of that line.
// Line aligned objects therefore go to dedicated sections that the LCF places before the unaligned data:
// - DMEM_LINES(_CONST): line aligned and a whole number of DMEM lines in size (a struct holding a line aligned member
//   always is). These are packed back to back without padding.
// - DMEM_LINE_HEAD(_CONST): line aligned but smaller than a line. Placed right after the DMEM_LINES(_CONST) objects, so
//   it starts a line, and the unaligned data placed after it fills the rest of that line. Only one object per section
//   comes for free, each further one pads the line before it.
// - DMEM_LINE_TAIL: a second line aligned object smaller than a line. Placed after all other data, so it only pads the
//   line before it.
#define DMEM_LINES __attribute__((section(".bss.dmem_lines"))) _VSPA_VECTOR_ALIGN
#define DMEM_LINES_CONST __attribute__((section(".rom.dmem_lines"))) _VSPA_VECTOR_ALIGN
#define DMEM_LINE_HEAD __attribute__((section(".bss.dmem_line_head"))) _VSPA_VECTOR_ALIGN
#define DMEM_LINE_HEAD_CONST __attribute__((section(".rom.dmem_line_head"))) _VSPA_VECTOR_ALIGN
#define DMEM_LINE_TAIL __attribute__((section(".bss.dmem_line_tail"))) _VSPA_VECTOR_ALIGN

#endif // LIME_VSPA_FW_CONFIG_H
