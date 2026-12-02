/*
 ************************************************************************************
 * Copyright (c) [2025] ams-OSRAM AG                                                *
 *                                                                                  *
 * SPDX-License-Identifier: GPL-2.0 OR MIT                                          *
 *                                                                                  *
 * For the full license texts, see LICENSES-GPL-2.0.txt or LICENSES-MIT.TXT.        *
 ************************************************************************************
 *
 * NOTE: FFT implementation has been removed from this file due to licensing
 * restrictions. The original FFT code originated from the ARM CMSIS DSP library
 * which is licensed under Apache 2.0, incompatible with GPLv2.
 *
 * Flicker detection requires FFT processing which must now be performed in
 * user space. The driver provides raw FIFO data via the 'raw' binary attribute
 * under /sys/class/input/inputX/flicker/data/raw.
 *
 * User space implementation options:
 *   1. Use KissFFT (BSD licensed, GPL compatible)
 *   2. Use FFTW (GPL licensed)
 *   3. Implement custom FFT in user space
 *
 * The driver's SOFTWARE_RAW mode provides raw FIFO data for user space processing.
 * The SOFTWARE_FFT mode also provides raw data (FFT done in user space).
 * The SOFTWARE_HZ mode is not supported in kernel; frequency detection must be
 * done in user space after reading raw data and performing FFT.
*/

#include <linux/kernel.h>
#include "ams_fft.h"

int ams_rfft(int16_t *data, enum fft_size size)
{
    pr_warn("[AMS_FFT] FFT not implemented in kernel. Use user-space FFT instead.\n");
    return 0;
}

void ams_get_magnitude(int16_t *data, uint16_t *buffer, uint16_t size)
{
    pr_warn("[AMS_FFT] FFT not implemented in kernel. Use user-space FFT instead.\n");
}
