/*
 ************************************************************************************
 * Copyright (c) [2025] ams-OSRAM AG                                                *
 *                                                                                  *
 * SPDX-License-Identifier: GPL-2.0 OR MIT                                          *
 *                                                                                  *
 * For the full license texts, see LICENSES-GPL-2.0.txt or LICENSES-MIT.TXT.        *
 ************************************************************************************
*/

#ifndef FFT_H
#define FFT_H

enum fft_size {
    FFT_256=256,
    FFT_512=512,
    FFT_1024=1024,
    FFT_2048=2048,
};
int ams_rfft(int16_t *data, enum fft_size size);
void ams_get_magnitude(int16_t *data, uint16_t *buffer, uint16_t size);

#endif /* FFT_H */
