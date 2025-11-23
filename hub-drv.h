#ifndef __HUBDRV_H__
#define __HUBDRV_H__

#include <linux/miscdevice.h>
#include <linux/netdevice.h>

#define DRIVER_NAME "hub-drv"

struct hub_dev {
	struct net_device *dev;
    struct pci_dev *device;
    void * __iomem bar;
    struct napi_struct napi;
    
    //altera stuff
    
    /* mSGDMA Rx Dispatcher address space */
	void __iomem *rx_dma_csr;
	
	/* mSGDMA Tx Dispatcher address space */
	void __iomem *tx_dma_csr;

    /* mSGDMA Rx Prefecher address space */
	void __iomem *rx_pref_csr;
	struct msgdma_pref_extended_desc *pref_rxdesc;
	dma_addr_t pref_rxdescphys;
	u32 pref_rx_prod;

	/* mSGDMA Tx Prefecher address space */
	void __iomem *tx_pref_csr;
	struct msgdma_pref_extended_desc *pref_txdesc;
	dma_addr_t pref_txdescphys;
	u32 rx_poll_freq;
	u32 tx_poll_freq;
	
	/* Rx buffers queue */
	struct tse_buffer *rx_ring;
	u32 rx_cons;
	u32 rx_prod;
	u32 rx_ring_size;
	u32 rx_dma_buf_sz;

	/* Tx ring buffer */
	struct tse_buffer *tx_ring;
	u32 tx_prod;
	u32 tx_cons;
	u32 tx_ring_size;

	/* Interrupts */
	u32 tx_irq;
	u32 rx_irq;
	
	/* Tx path protection */
	spinlock_t tx_lock;
	/* Rx DMA & interrupt control protection */
	spinlock_t rxdma_irq_lock;

	/* ethtool msglvl option */
	u32 msg_enable;
};

#endif // __HUBDRV_H__
