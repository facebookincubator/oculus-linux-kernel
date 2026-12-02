/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) Meta Platforms, Inc. and affiliates. */

#ifndef _SDE_DISP_PWR_SYNC_H_
#define _SDE_DISP_PWR_SYNC_H_

#include <linux/types.h>

struct device;
struct sde_disp_pwr_sync;

struct sde_disp_pwr_sync *sde_disp_pwr_sync_get(struct device *consumer);
int sde_disp_pwr_sync_begin(struct sde_disp_pwr_sync *sync, u64 *token);
void sde_disp_pwr_sync_end(struct sde_disp_pwr_sync *sync, u64 token);
void sde_disp_pwr_sync_dcp_ssr_start(struct sde_disp_pwr_sync *sync);
void sde_disp_pwr_sync_dcp_ssr_end(struct sde_disp_pwr_sync *sync);

int sde_disp_pwr_sync_register(void);
void sde_disp_pwr_sync_unregister(void);

#endif /* _SDE_DISP_PWR_SYNC_H_ */
