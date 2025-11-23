#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/netdevice.h>
#include <linux/ethtool.h>
#include <linux/etherdevice.h>
#include <linux/phy.h>

#include "hub-drv.h"
#include "altera_msgdma_prefetcher.h"
#include "altera_tse.h"

#define HUB_DRV_PCI_VENDOR_ID 0x1172
#define HUB_DRV_PCI_DEVICE_ID 0xE004
#define PCI_BAR 0
#define MAX_BUF_SIZE	0x600

#define RX_DMA_CSR_OFFSET         0x0
#define RX_MSGDMA_PREF_CSR_OFSSET 0x20
#define TX_DMA_CSR_OFFSET         0x40
#define TX_MSGDMA_PREF_CSR_OFFSET 0x60

#define TX_TIMEOUT	(6000 * HZ / 1000)

/* Allow network stack to resume queueing packets after we've
 * finished transmitting at least 1/4 of the packets in the queue.
 */
#define TSE_TX_THRESH(x)    (x->tx_ring_size / 4)

#define TXQUEUESTOP_THRESHHOLD  2

static int debug = -1;
module_param(debug, int, 0644);
MODULE_PARM_DESC(debug, "Message Level (-1: default, 0: no output, 16: all)");

#define RX_DESCRIPTORS 64
static int dma_rx_num = RX_DESCRIPTORS;
module_param(dma_rx_num, int, 0644);
MODULE_PARM_DESC(dma_rx_num, "Number of descriptors in the RX list");

#define TX_DESCRIPTORS 64
static int dma_tx_num = TX_DESCRIPTORS;
module_param(dma_tx_num, int, 0644);
MODULE_PARM_DESC(dma_tx_num, "Number of descriptors in the TX list");

/* Make sure DMA buffer size is larger than the max frame size
 * plus some alignment offset and a VLAN header. If the max frame size is
 * 1518, a VLAN header would be additional 4 bytes and additional
 * headroom for alignment is 2 bytes, 2048 is just fine.
 */
#define ALTERA_RXDMABUFFER_SIZE	2048

static const u32 default_msg_level = (NETIF_MSG_DRV | NETIF_MSG_PROBE |
                    NETIF_MSG_LINK | NETIF_MSG_IFUP |
                    NETIF_MSG_IFDOWN);

static struct pci_device_id pci_ids[] = {
    { PCI_DEVICE(HUB_DRV_PCI_VENDOR_ID, HUB_DRV_PCI_DEVICE_ID) },
    { 0 }
};

static inline u32 tse_tx_avail(struct hub_dev *priv)
{
    return priv->tx_cons + priv->tx_ring_size - priv->tx_prod - 1;
}

static int tse_init_rx_buffer(struct hub_dev *priv, struct tse_buffer *rxbuffer, int len)
{
    struct pci_dev *pci_dev = priv->device;

    rxbuffer->skb = netdev_alloc_skb_ip_align(priv->dev, len);
    if (!rxbuffer->skb)
        return -ENOMEM;

    rxbuffer->dma_addr = dma_map_single(&pci_dev->dev,
                                        rxbuffer->skb->data,
                                        len,
                                        DMA_FROM_DEVICE);

    if (dma_mapping_error(&pci_dev->dev, rxbuffer->dma_addr)) {
        netdev_err(priv->dev, "%s: DMA mapping error\n", __func__);
        dev_kfree_skb_any(rxbuffer->skb);
        return -EINVAL;
    }

    rxbuffer->dma_addr &= (dma_addr_t)~3;
    rxbuffer->len = len;

    return 0;
}

/* Unmap and free Tx buffer resources
 */
static void tse_free_tx_buffer(struct hub_dev *priv, struct tse_buffer *buffer)
{
    struct pci_dev *pci_dev = priv->device;

    if (buffer->dma_addr) {
        if (buffer->mapped_as_page)
            dma_unmap_page(&pci_dev->dev, buffer->dma_addr, buffer->len, DMA_TO_DEVICE);
        else
            dma_unmap_single(&pci_dev->dev, buffer->dma_addr, buffer->len, DMA_TO_DEVICE);

        buffer->dma_addr = 0;
    }

    if (buffer->skb) {
        dev_kfree_skb_any(buffer->skb);
        buffer->skb = NULL;
    }
}

/* Reallocate the skb for the reception process
 */
static inline void tse_rx_refill(struct hub_dev *priv)
{
    unsigned int rxsize = priv->rx_ring_size;
    unsigned int entry;
    int ret;

    for (; priv->rx_cons - priv->rx_prod > 0; priv->rx_prod++) {
        entry = priv->rx_prod % rxsize;

        if (likely(priv->rx_ring[entry].skb == NULL)) {
            ret = tse_init_rx_buffer(priv, &priv->rx_ring[entry], priv->rx_dma_buf_sz);

            if (unlikely(ret != 0))
                break;

            msgdma_pref_add_rx_desc(priv, &priv->rx_ring[entry]);
        }
    }
}


/* Receive a packet: retrieve and pass over to upper levels
 */
static int tse_rx(struct hub_dev *priv, int limit)
{
    struct pci_dev *pci_dev = priv->device;
    unsigned int count = 0;
    unsigned int next_entry;
    struct sk_buff *skb;
    unsigned int entry = priv->rx_cons % priv->rx_ring_size;
    u32 rxstatus;
    u16 pktlength;
    u16 pktstatus;

    /* Check for count < limit first as get_rx_status is changing
    * the response-fifo so we must process the next packet
    * after calling get_rx_status if a response is pending.
    * (reading the last byte of the response pops the value from the fifo.)
    */
    while ((count < limit) && ((rxstatus = msgdma_pref_rx_status(priv)) != 0)) {
        pktstatus = rxstatus >> 16;
        pktlength = rxstatus & 0xffff;

        if ((pktstatus & 0xFF) || (pktlength == 0))
            netdev_err(priv->dev, "RCV pktstatus %08X pktlength %08X\n", pktstatus, pktlength);

        /* DMA trasfer from TSE starts with 2 aditional bytes for
         * IP payload alignment. Status returned by get_rx_status()
         * contains DMA transfer length. Packet is 2 bytes shorter.
         */
        pktlength -= 2;

        count++;
        next_entry = (++priv->rx_cons) % priv->rx_ring_size;

        skb = priv->rx_ring[entry].skb;

        if (unlikely(!skb)) {
            netdev_err(priv->dev, "%s: Inconsistent Rx descriptor chain\n", __func__);
            priv->dev->stats.rx_dropped++;
            break;
        }

        priv->rx_ring[entry].skb = NULL;

        skb_put(skb, pktlength);

        dma_unmap_single(&pci_dev->dev, priv->rx_ring[entry].dma_addr, priv->rx_ring[entry].len, DMA_FROM_DEVICE);

        if (netif_msg_pktdata(priv)) {
            netdev_info(priv->dev, "frame received %d bytes\n", pktlength);
            print_hex_dump(KERN_ERR, "data: ", DUMP_PREFIX_OFFSET, 16, 1, skb->data, pktlength, true);
        }

        //tse_rx_vlan(priv->dev, skb);

        skb->protocol = eth_type_trans(skb, priv->dev);
        skb_checksum_none_assert(skb);

        napi_gro_receive(&priv->napi, skb);

        priv->dev->stats.rx_packets++;
        priv->dev->stats.rx_bytes += pktlength;

        entry = next_entry;

        tse_rx_refill(priv);
    }

    return count;
}

/* Reclaim resources after transmission completes
 */
static int tse_tx_complete(struct hub_dev *priv)
{
    unsigned int txsize = priv->tx_ring_size;
    u32 ready;
    unsigned int entry;
    struct tse_buffer *tx_buff;
    int txcomplete = 0;

    spin_lock(&priv->tx_lock);

    ready = msgdma_pref_tx_completions(priv);

    /* Free sent buffers */
    while (ready && (priv->tx_cons != priv->tx_prod)) {
        entry = priv->tx_cons % txsize;
        tx_buff = &priv->tx_ring[entry];

        if (netif_msg_tx_done(priv))
            netdev_dbg(priv->dev, "%s: curr %d, dirty %d\n", __func__, priv->tx_prod, priv->tx_cons);

        if (likely(tx_buff->skb))
            priv->dev->stats.tx_packets++;

        tse_free_tx_buffer(priv, tx_buff);
        priv->tx_cons++;

        txcomplete++;
        ready--;
    }

    if (unlikely(netif_queue_stopped(priv->dev) && tse_tx_avail(priv) > TSE_TX_THRESH(priv))) {
        if (netif_queue_stopped(priv->dev) && tse_tx_avail(priv) > TSE_TX_THRESH(priv)) {
            if (netif_msg_tx_done(priv))
                netdev_dbg(priv->dev, "%s: restart transmit\n", __func__);

            netif_wake_queue(priv->dev);
        }
    }

    spin_unlock(&priv->tx_lock);

    return txcomplete;
}

/* NAPI polling function
 */
static int hub_poll(struct napi_struct *napi, int budget)
{
    struct hub_dev *priv = container_of(napi, struct hub_dev, napi);
    int rxcomplete = 0;
    int txcomplete = 0;
    unsigned long int flags;

    txcomplete = tse_tx_complete(priv);
    rxcomplete = tse_rx(priv, budget);

    if (rxcomplete < budget) {

        napi_complete_done(napi, rxcomplete);

        netdev_dbg(priv->dev, "NAPI Complete, did %d packets with budget %d\n", rxcomplete, budget);

        spin_lock_irqsave(&priv->rxdma_irq_lock, flags);
        msgdma_pref_enable_rxirq(priv);
        msgdma_pref_enable_txirq(priv);
        spin_unlock_irqrestore(&priv->rxdma_irq_lock, flags);
    }

    return rxcomplete;
}

/* DMA TX & RX FIFO interrupt routing
 */
static irqreturn_t hub_isr(int irq, void *dev_id)
{
    struct net_device *dev = dev_id;
    struct hub_dev *priv;

    if (unlikely(!dev)) {
        pr_err("%s: invalid dev pointer\n", __func__);
        return IRQ_NONE;
    }

    priv = netdev_priv(dev);

    spin_lock(&priv->rxdma_irq_lock);

    /* reset IRQs */
    msgdma_pref_clear_rxirq(priv);
    msgdma_pref_clear_txirq(priv);

    spin_unlock(&priv->rxdma_irq_lock);

    if (likely(napi_schedule_prep(&priv->napi))) {
        spin_lock(&priv->rxdma_irq_lock);

        msgdma_pref_disable_rxirq(priv);
        msgdma_pref_disable_txirq(priv);

        spin_unlock(&priv->rxdma_irq_lock);
        __napi_schedule(&priv->napi);
    }


    return IRQ_HANDLED;
}

static void tse_free_rx_buffer(struct hub_dev *priv, struct tse_buffer *rxbuffer)
{
    struct pci_dev *pci_dev = priv->device;

    struct sk_buff *skb = rxbuffer->skb;
    dma_addr_t dma_addr = rxbuffer->dma_addr;

    if (skb != NULL) {
        if (dma_addr)
            dma_unmap_single(&pci_dev->dev,
                             dma_addr,
                             rxbuffer->len,
                             DMA_FROM_DEVICE);

        dev_kfree_skb_any(skb);
        rxbuffer->skb = NULL;
        rxbuffer->dma_addr = 0;
    }
}

static int alloc_init_skbufs(struct hub_dev *priv)
{
    unsigned int rx_descs = priv->rx_ring_size;
    unsigned int tx_descs = priv->tx_ring_size;
    int ret = -ENOMEM;
    int i;

    /* Create Rx ring buffer */
    priv->rx_ring = kcalloc(rx_descs, sizeof(struct tse_buffer), GFP_KERNEL);
    if (!priv->rx_ring)
        goto err_rx_ring;

    /* Create Tx ring buffer */
    priv->tx_ring = kcalloc(tx_descs, sizeof(struct tse_buffer), GFP_KERNEL);
    if (!priv->tx_ring)
        goto err_tx_ring;

    priv->tx_cons = 0;
    priv->tx_prod = 0;

    /* Init Rx ring */
    for (i = 0; i < rx_descs; i++) {
        ret = tse_init_rx_buffer(priv, &priv->rx_ring[i], priv->rx_dma_buf_sz);

        if (ret)
            goto err_init_rx_buffers;
    }

    priv->rx_cons = 0;
    priv->rx_prod = 0;

    return 0;

err_init_rx_buffers:
    while (--i >= 0)
        tse_free_rx_buffer(priv, &priv->rx_ring[i]);
    kfree(priv->tx_ring);

err_tx_ring:
    kfree(priv->rx_ring);

err_rx_ring:
    return ret;
}

static void free_skbufs(struct net_device *dev)
{
    struct hub_dev *priv = netdev_priv(dev);
    unsigned int rx_descs = priv->rx_ring_size;
    unsigned int tx_descs = priv->tx_ring_size;
    int i;

    /* Release the DMA TX/RX socket buffers */
    for (i = 0; i < rx_descs; i++)
        tse_free_rx_buffer(priv, &priv->rx_ring[i]);

    for (i = 0; i < tx_descs; i++)
        tse_free_tx_buffer(priv, &priv->tx_ring[i]);


    kfree(priv->tx_ring);
}


static struct net_device_stats *hub_get_stats(struct net_device *net_dev)
{
    struct hub_dev *priv = netdev_priv(net_dev);

    pr_info("hub_get_stats dev:%px\n", priv);

    //stub
    net_dev->stats.rx_crc_errors = 0;
    net_dev->stats.multicast = 0;

    return &net_dev->stats;
}

static int hub_ioctl(struct net_device *dev, struct ifreq *rq, int cmd)
{
    struct hub_dev *priv = netdev_priv(dev);

    pr_info("hub_ioctl dev:%px\n", priv);

    //stub

    return 0;
}

static void hub_tx_timeout(struct net_device *dev, unsigned int txqueue)
{
    struct hub_dev *priv = netdev_priv(dev);
    
    pr_info("hub_tx_timeout\n");
    
    //stub
    //what to do here?
}

/* Transmit a packet (called by the kernel). Dispatches
 * either the SGDMA method for transmitting or the
 * MSGDMA method, assumes no scatter/gather support,
 * implying an assumption that there's only one
 * physically contiguous fragment starting at
 * skb->data, for length of skb_headlen(skb).
 */
static netdev_tx_t hub_start_xmit(struct sk_buff *skb, struct net_device *dev)
{
    struct hub_dev *priv = netdev_priv(dev);
    struct pci_dev *pci_dev = priv->device;
    unsigned int txsize = priv->tx_ring_size;
    unsigned int entry;
    struct tse_buffer *buffer = NULL;
    int nfrags = skb_shinfo(skb)->nr_frags;
    unsigned int nopaged_len = skb_headlen(skb);
    netdev_tx_t ret = NETDEV_TX_OK;
    dma_addr_t dma_addr;

    if (skb_put_padto(skb, ETH_ZLEN) < 0)
		return NETDEV_TX_OK;

    spin_lock_bh(&priv->tx_lock);

    if (unlikely(tse_tx_avail(priv) < nfrags + 1)) {
        if (!netif_queue_stopped(dev)) {
            netif_stop_queue(dev);
            netdev_err(priv->dev, "%s: Tx list full when queue awake\n", __func__);
        }
        ret = NETDEV_TX_BUSY;
        goto out;
    }

    /* Map the first skb fragment */
    entry = priv->tx_prod % txsize;
    buffer = &priv->tx_ring[entry];

    dma_addr = dma_map_single(&pci_dev->dev, skb->data, nopaged_len, DMA_TO_DEVICE);
    if (dma_mapping_error(&pci_dev->dev, dma_addr)) {
        netdev_err(priv->dev, "%s: DMA mapping error\n", __func__);
        ret = NETDEV_TX_OK;
        goto out;
    }

    buffer->skb = skb;
    buffer->dma_addr = dma_addr;
    buffer->len = nopaged_len;

    ret = msgdma_pref_tx_buffer(priv, buffer);
    if (ret)
        goto out;

    skb_tx_timestamp(skb);

    priv->tx_prod++;
    dev->stats.tx_bytes += skb->len;

    if (unlikely(tse_tx_avail(priv) <= TXQUEUESTOP_THRESHHOLD)) {
        if (netif_msg_hw(priv))
            netdev_dbg(priv->dev, "%s: stop transmitted packets\n", __func__);

        netif_stop_queue(dev);
    }

out:
    spin_unlock_bh(&priv->tx_lock);

    return ret;
}

static int hub_open(struct net_device *dev)
{
    struct hub_dev *priv = netdev_priv(dev);
    int ret = 0;
    int i;
    unsigned long int flags;

    /* set tx and rx ring size */
    priv->rx_ring_size = dma_rx_num;
    priv->tx_ring_size = dma_tx_num;

    /* Reset and configure TSE MAC and probe associated PHY */
    ret = msgdma_pref_initialize(priv);
    if (ret != 0) {
        netdev_err(dev, "Cannot initialize DMA\n");
        goto phy_error;
    }

    if (netif_msg_ifup(priv))
        netdev_warn(dev, "device MAC address %pM\n", dev->dev_addr);
    
    msgdma_pref_reset(priv);

    /* Create and initialize the TX/RX descriptors chains. */
    ret = alloc_init_skbufs(priv);
    if (ret) {
        netdev_err(dev, "DMA descriptors initialization failed\n");
        goto alloc_skbuf_error;
    }


    /* Register RX interrupt */
    ret = request_irq(priv->rx_irq, hub_isr, IRQF_SHARED, dev->name, dev);
    if (ret) {
        netdev_err(dev, "Unable to register RX interrupt %d\n", priv->rx_irq);
        goto init_error;
    }

    /* Register TX interrupt */
    ret = request_irq(priv->tx_irq, hub_isr, IRQF_SHARED, dev->name, dev);
    if (ret) {
        netdev_err(dev, "Unable to register TX interrupt %d\n", priv->tx_irq);
        goto tx_request_irq_error;
    }

    /* Enable DMA interrupts */
    spin_lock_irqsave(&priv->rxdma_irq_lock, flags);
    msgdma_pref_enable_txirq(priv);
    msgdma_pref_enable_rxirq(priv);

    /* Setup RX descriptor chain */
    for (i = 0; i < priv->rx_ring_size; i++)
        msgdma_pref_add_rx_desc(priv, &priv->rx_ring[i]);

    spin_unlock_irqrestore(&priv->rxdma_irq_lock, flags);

    napi_enable(&priv->napi);
    netif_start_queue(dev);

    msgdma_pref_start_rxdma(priv);
    msgdma_pref_start_txdma(priv);

    return 0;

tx_request_irq_error:
    free_irq(priv->rx_irq, dev);

init_error:
    free_skbufs(dev);

alloc_skbuf_error:
phy_error:
    return ret;
}

static int hub_close(struct net_device *dev)
{
    struct hub_dev *priv = netdev_priv(dev);
    unsigned long int flags;

    pr_info("hub_close \n");

    napi_disable(&priv->napi);
    netif_stop_queue(dev);
    netif_carrier_off(dev);

    /* Disable DMA interrupts */
	spin_lock_irqsave(&priv->rxdma_irq_lock, flags);
	msgdma_pref_disable_txirq(priv);
	msgdma_pref_disable_rxirq(priv);
	spin_unlock_irqrestore(&priv->rxdma_irq_lock, flags);
	
	/* Free the IRQ lines */
	free_irq(priv->rx_irq, dev);
	free_irq(priv->tx_irq, dev);
	
	spin_lock(&priv->tx_lock);
	msgdma_pref_reset(priv);
	free_skbufs(dev);
	spin_unlock(&priv->tx_lock);

    msgdma_pref_uninitialize(priv);

    return 0;
}

static void netdev_get_drvinfo(struct net_device *dev,
            struct ethtool_drvinfo *info)
{
    struct hub_dev *rp = netdev_priv(dev);
    strlcpy(info->driver, DRIVER_NAME, sizeof(info->driver));
    strlcpy(info->version, "0.1", sizeof(info->version));
    strlcpy(info->bus_info, pci_name(rp->device), sizeof(info->bus_info));
}

static const struct net_device_ops hub_netdev_ops = {
    .ndo_open		= hub_open,
    .ndo_stop		= hub_close,
    .ndo_start_xmit		= hub_start_xmit,
    .ndo_get_stats		= hub_get_stats,
    .ndo_validate_addr	= eth_validate_addr,
    .ndo_set_mac_address	= eth_mac_addr,
    .ndo_do_ioctl		= hub_ioctl,
    .ndo_tx_timeout     = hub_tx_timeout,
};

static const struct ethtool_ops netdev_ethtool_ops = {
    .get_drvinfo            = netdev_get_drvinfo,
    .get_link               = ethtool_op_get_link,
    .get_ts_info            = ethtool_op_get_ts_info,
    .get_link_ksettings     = phy_ethtool_get_link_ksettings,
    .set_link_ksettings     = phy_ethtool_set_link_ksettings,
};

static int __init hub_pci_probe(struct pci_dev *pci_dev,
                                const struct pci_device_id *id)
{
    struct device *dev = &pci_dev->dev;
    struct hub_dev *hub_dev;
    struct net_device *net_dev;
    void __iomem *regs;
    int ret;

    ret = pci_enable_device(pci_dev);
    if (ret)
        goto err_out;

    dev_info(dev, "PCI device enabled\n");

    //### TODO: check pci_resource_len

    pci_set_master(pci_dev);

    net_dev = alloc_etherdev(sizeof(struct hub_dev));
    if (!net_dev) {
        ret = -ENOMEM;
        goto err_out_disable_dev;
    }

    SET_NETDEV_DEV(net_dev, &pci_dev->dev);
    hub_dev = netdev_priv(net_dev);
    hub_dev->msg_enable = netif_msg_init(debug, default_msg_level);

    ret = pci_request_regions(pci_dev, DRIVER_NAME);
    if (ret)
        goto err_out_free_net_dev;

    dev_info(dev, "Request regions done\n");

    regs = pci_ioremap_bar(pci_dev, PCI_BAR);
    if (!regs) {
        ret = -ENOMEM;
        goto err_out_release_regions;
    }

    dev_info(dev, "Remapping BAR[%d] done\n", PCI_BAR);

    hub_dev->bar = regs;
    hub_dev->rx_pref_csr = regs + RX_MSGDMA_PREF_CSR_OFSSET;
    hub_dev->tx_pref_csr = regs + TX_MSGDMA_PREF_CSR_OFFSET;


    hub_dev->rx_poll_freq = 128;
    hub_dev->tx_poll_freq = 128;
    
    hub_dev->rx_dma_buf_sz = ALTERA_RXDMABUFFER_SIZE;

    if (!dma_set_mask(dev, DMA_BIT_MASK(64)))
        dma_set_coherent_mask(dev, DMA_BIT_MASK(64));
    else if (!dma_set_mask(dev, DMA_BIT_MASK(32)))
        dma_set_coherent_mask(dev, DMA_BIT_MASK(32));
    else
        goto err_out_napi_del;

    hub_dev->rx_dma_csr = regs + RX_DMA_CSR_OFFSET;
    hub_dev->tx_dma_csr = regs + TX_DMA_CSR_OFFSET;

    pci_set_drvdata(pci_dev, net_dev);

    eth_hw_addr_random(net_dev);

    hub_dev->device = pci_dev;
    hub_dev->dev = net_dev;

    net_dev->netdev_ops = &hub_netdev_ops;
    net_dev->ethtool_ops = &netdev_ethtool_ops;
    net_dev->watchdog_timeo = TX_TIMEOUT;

    netif_napi_add(net_dev, &hub_dev->napi, hub_poll, NAPI_POLL_WEIGHT);

    //netif_carrier_off(net_dev);
    ret = register_netdev(net_dev);
    if (ret) {
        dev_err(&pci_dev->dev, "Failed to register net device\n");
        goto err_out_napi_del;
    }

    ret = pci_alloc_irq_vectors(pci_dev, 1, 1, PCI_IRQ_MSI);
    
    if (ret < 0) {
        dev_info(&pci_dev->dev, "MSI enablement failed\n");
        goto err_out_napi_del;
    }

    hub_dev->rx_irq = pci_irq_vector(pci_dev, 0);
    hub_dev->tx_irq = pci_irq_vector(pci_dev, 0);    

    /* Scatter/gather IO is not supported,
     * so it is turned off
     */
    net_dev->hw_features &= ~NETIF_F_SG;
    net_dev->features |= net_dev->hw_features | NETIF_F_HIGHDMA;

    //ndev->features |= NETIF_F_HW_VLAN_CTAG_RX;

    spin_lock_init(&hub_dev->tx_lock);
    spin_lock_init(&hub_dev->rxdma_irq_lock);

    return 0;

    pci_free_irq_vectors(pci_dev);

err_out_napi_del:
    netif_napi_del(&hub_dev->napi);
    pci_iounmap(pci_dev, regs);

err_out_release_regions:
    pci_release_regions(pci_dev);

err_out_free_net_dev:
    free_netdev(net_dev);

err_out_disable_dev:
    pci_disable_device(pci_dev);

err_out:
    return ret;
}

static void __exit hub_pci_remove(struct pci_dev *pci_dev)
{
    struct net_device *net_dev = pci_get_drvdata(pci_dev);
    struct hub_dev *priv = netdev_priv(net_dev);

    pr_info("Hub-drv hub_pci_remove\n");

    unregister_netdev(net_dev);
    netif_napi_del(&priv->napi);
    free_netdev(net_dev);

    pci_free_irq_vectors(pci_dev);
    pci_iounmap(pci_dev, priv->bar);
    pci_release_regions(pci_dev);
    pci_disable_device(pci_dev);
}

static struct pci_driver hub_driver_ops = {
    .name		= DRIVER_NAME,
    .id_table	= pci_ids,
    .probe		= hub_pci_probe,
    .remove		= hub_pci_remove,
};

static int __init hub_drv_init(void)
{
    pr_info("Hub-drv init.\n");
    return pci_register_driver(&hub_driver_ops);
}

static void __exit hub_drv_exit(void)
{
    pr_info("Hub-drv exit.\n");
    pci_unregister_driver(&hub_driver_ops);
}

module_init(hub_drv_init);
module_exit(hub_drv_exit);

MODULE_AUTHOR("Toni Jovanoski");
MODULE_DESCRIPTION("Hub PCI driver");
MODULE_LICENSE("GPL v2");
MODULE_DEVICE_TABLE(pci, pci_ids);
