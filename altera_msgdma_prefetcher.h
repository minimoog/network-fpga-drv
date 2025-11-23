/* SPDX-License-Identifier: GPL-2.0 */
/* MSGDMA Prefetcher driver for Altera ethernet devices
 *
 * Copyright (C) 2020 Intel Corporation. All rights reserved.
 * Author(s):
 *   Dalon Westergreen <dalon.westergreen@intel.com>
 */

#ifndef __ALTERA_PREF_MSGDMA_H__
#define __ALTERA_PREF_MSGDMA_H__

struct hub_dev;

void msgdma_pref_reset(struct hub_dev *priv);
void msgdma_pref_enable_txirq(struct hub_dev *priv);
void msgdma_pref_enable_rxirq(struct hub_dev *priv);
void msgdma_pref_disable_rxirq(struct hub_dev *priv);
void msgdma_pref_disable_txirq(struct hub_dev *priv);
void msgdma_pref_clear_rxirq(struct hub_dev *priv);
void msgdma_pref_clear_txirq(struct hub_dev *priv);
u32 msgdma_pref_tx_completions(struct hub_dev *priv);
void msgdma_pref_add_rx_desc(struct hub_dev *priv,
			     struct tse_buffer *buffer);
netdev_tx_t msgdma_pref_tx_buffer(struct hub_dev *priv,
				  struct tse_buffer *buffer);
u32 msgdma_pref_rx_status(struct hub_dev *priv);
int msgdma_pref_initialize(struct hub_dev *priv);
void msgdma_pref_uninitialize(struct hub_dev *priv);
void msgdma_pref_start_rxdma(struct hub_dev *priv);
void msgdma_pref_start_txdma(struct hub_dev *priv);

#endif /*  __ALTERA_PREF_MSGDMA_H__ */
