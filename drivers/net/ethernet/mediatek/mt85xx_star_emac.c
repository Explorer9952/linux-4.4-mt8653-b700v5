/*
 * MediaTek MT85xx / MT8653 Star EMAC Ethernet driver (ZTE ZXV10 B700V5)
 *
 * Register layout and clock/reset sequence verified from stock
 * Linux 2.6.35 kernel1.img disassembly:
 *   MAC base    : 0x70033000, IRQ 89
 *   CKGEN       : 0x70000314 (bit 19 reset toggle)
 *   PDWNC       : 0x70024000 (+0x30=0x85, +0x34=1)
 *   ETH PLL/RST : 0x7005c704/08, 0x70060004, 0x70090308/0c
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/phy.h>
#include <linux/platform_device.h>
#include <linux/skbuff.h>

#define STAR_DRV_NAME		"mt85xx-star-emac"

static char *macaddr;
module_param(macaddr, charp, 0444);
MODULE_PARM_DESC(macaddr, "MAC address (xx:xx:xx:xx:xx:xx)");

/* Star MAC registers (offset from 0x70033000) */
#define STAR_PHY_CTRL0		0x00
#define STAR_PHY_CTRL1		0x04
#define STAR_MAC_CFG		0x08
#define STAR_FC_CFG		0x0c
#define STAR_ARL_CFG		0x10
#define STAR_MY_MAC_H		0x14
#define STAR_MY_MAC_L		0x18
#define STAR_HASH_CTRL		0x1c
#define STAR_TEST1		0x2c
#define STAR_DMA_CFG		0x30
#define STAR_TX_DMA_CTRL	0x34
#define STAR_RX_DMA_CTRL	0x38
#define STAR_TX_DPTR		0x3c
#define STAR_RX_DPTR		0x40
#define STAR_TX_BASE_ADDR	0x44
#define STAR_RX_BASE_ADDR	0x48
#define STAR_INT_ST		0x50
#define STAR_INT_MASK		0x54
#define STAR_DLY_INT_CFG	0x5c
#define STAR_AHB_BURST		0x60
#define STAR_NIC_CFG		0x88

/* PHY_CTRL0 (MDIO) bits */
#define PHY_CTRL0_RW_OK		BIT(15)
#define PHY_CTRL0_RD_CMD	BIT(14)
#define PHY_CTRL0_WT_CMD	BIT(13)
#define PHY_CTRL0_REG_SHIFT	8
#define PHY_CTRL0_DATA_SHIFT	16

/* MAC_CFG bits */
#define MAC_CFG_NIC_PD		BIT(31)
#define MAC_CFG_RST_DONE	BIT(29)
#define MAC_CFG_INIT_VAL	0x02117c00U
#define FC_CFG_INIT_VAL		0x08000180U
#define AHB_BURST_INIT_VAL	0x04000000U

/* INT_ST / INT_MASK bits */
#define INT_RX_COMPLETE		BIT(6)
#define INT_RX_RING_EMPTY	BIT(5)
#define INT_TX_COMPLETE		BIT(4)
#define INT_PORT_ST_CHG		BIT(2)
#define INT_MASK_ALL		0x1ffU

/* Descriptor bits */
#define DESC_COWN		BIT(31)
#define DESC_EOR		BIT(30)
#define DESC_FS			BIT(29)
#define DESC_LS			BIT(28)
#define DESC_INT		BIT(27)
#define DESC_LEN_MASK		0xffffU

#define STAR_TX_DESC_NUM	8
#define STAR_RX_DESC_NUM	16
#define STAR_RX_BUF_SIZE	1536

/* SoC MMIO auxiliary virtual addresses (mapped by arch/arm/mach-mt85xx) */
#define MT85XX_IO_VIRT		0xfd000000UL
#define STAR_CKGEN_RST		IOMEM(MT85XX_IO_VIRT + 0x00314)
#define STAR_PDWNC_30		IOMEM(MT85XX_IO_VIRT + 0x24030)
#define STAR_PDWNC_34		IOMEM(MT85XX_IO_VIRT + 0x24034)
#define STAR_PLL_704		IOMEM(MT85XX_IO_VIRT + 0x5c704)
#define STAR_PLL_708		IOMEM(MT85XX_IO_VIRT + 0x5c708)
#define STAR_RST_60004		IOMEM(MT85XX_IO_VIRT + 0x60004)
#define STAR_ANA_90308		IOMEM(MT85XX_IO_VIRT + 0x90308)
#define STAR_ANA_9030C		IOMEM(MT85XX_IO_VIRT + 0x9030c)

struct star_desc {
	__le32 ctrl_stat;
	__le32 buffer;
	__le32 vtag;
	__le32 priv;
} __aligned(16);

struct star_priv {
	struct net_device *ndev;
	struct device *dev;
	void __iomem *base;
	struct napi_struct napi;
	spinlock_t lock;
	struct mutex mdio_lock;

	struct mii_bus *mii_bus;
	struct phy_device *phy_dev;
	int phy_addr;
	int link;
	int speed;
	int duplex;

	struct star_desc *tx_desc;
	struct star_desc *rx_desc;
	dma_addr_t tx_desc_dma;
	dma_addr_t rx_desc_dma;
	struct sk_buff *tx_skb[STAR_TX_DESC_NUM];
	struct sk_buff *rx_skb[STAR_RX_DESC_NUM];
	dma_addr_t rx_dma[STAR_RX_DESC_NUM];
	unsigned int tx_head;
	unsigned int tx_tail;
	unsigned int rx_idx;
};

static inline u32 star_rd(struct star_priv *priv, u32 off)
{
	return readl(priv->base + off);
}

static inline void star_wr(struct star_priv *priv, u32 off, u32 val)
{
	writel(val, priv->base + off);
}

static void star_reset_clock(void)
{
	u32 val;

	if (!readl(STAR_PDWNC_34)) {
		writel(0x00100001, STAR_PLL_704);
		msleep(2);
		writel(0x00000085, STAR_PDWNC_30);
		msleep(2);
		writel(0x00000001, STAR_PDWNC_34);
		msleep(2);
		writel(0x00000010, STAR_PLL_708);
		msleep(2);
		writel(0x00100a01, STAR_PLL_704);
		msleep(2);
		writel(0x18000827, STAR_ANA_90308);
		msleep(100);
		writel(0x02010823, STAR_ANA_9030C);
		msleep(100);
		writel(0xffffffff, STAR_RST_60004);
		msleep(100);
		writel(0x00000000, STAR_RST_60004);
		msleep(2);
		writel(0x00000000, STAR_PLL_708);
		writel(0x00100201, STAR_PLL_704);
		msleep(100);
	}

	val = readl(STAR_CKGEN_RST);
	writel(val & ~BIT(19), STAR_CKGEN_RST);
	msleep(100);
	writel(val | BIT(19), STAR_CKGEN_RST);
	msleep(20);
}

static int star_reset_mac(struct star_priv *priv)
{
	int i;
	u32 val;

	star_wr(priv, STAR_MAC_CFG, star_rd(priv, STAR_MAC_CFG) | MAC_CFG_NIC_PD);
	for (i = 0; i < 10000; i++) {
		if (star_rd(priv, STAR_TEST1) & BIT(0))
			break;
		udelay(10);
	}
	for (i = 0; i < 10000; i++) {
		val = star_rd(priv, STAR_MAC_CFG);
		if (val & MAC_CFG_RST_DONE)
			break;
		udelay(10);
	}
	star_wr(priv, STAR_NIC_CFG, star_rd(priv, STAR_NIC_CFG) & ~BIT(28));
	return 0;
}

static int star_mdio_read(struct mii_bus *bus, int phy_addr, int phy_reg)
{
	struct star_priv *priv = bus->priv;
	int timeout = 10000;
	u32 cmd;

	mutex_lock(&priv->mdio_lock);
	/* Clear sticky W1C RW_OK flag before issuing MDIO transaction */
	star_wr(priv, STAR_PHY_CTRL0, PHY_CTRL0_RW_OK);
	wmb();
	cmd = PHY_CTRL0_RD_CMD |
	      ((phy_reg & 0x1f) << PHY_CTRL0_REG_SHIFT) |
	      (phy_addr & 0x1f);
	star_wr(priv, STAR_PHY_CTRL0, cmd);

	while (--timeout > 0) {
		cmd = star_rd(priv, STAR_PHY_CTRL0);
		if (cmd & PHY_CTRL0_RW_OK)
			break;
		udelay(1);
	}
	mutex_unlock(&priv->mdio_lock);

	return (timeout > 0) ? ((cmd >> PHY_CTRL0_DATA_SHIFT) & 0xffff) : -ETIMEDOUT;
}

static int star_mdio_write(struct mii_bus *bus, int phy_addr, int phy_reg, u16 val)
{
	struct star_priv *priv = bus->priv;
	int timeout = 10000;
	u32 cmd;

	mutex_lock(&priv->mdio_lock);
	/* Clear sticky W1C RW_OK flag before issuing MDIO transaction */
	star_wr(priv, STAR_PHY_CTRL0, PHY_CTRL0_RW_OK);
	wmb();
	cmd = ((u32)val << PHY_CTRL0_DATA_SHIFT) |
	      PHY_CTRL0_WT_CMD |
	      ((phy_reg & 0x1f) << PHY_CTRL0_REG_SHIFT) |
	      (phy_addr & 0x1f);
	star_wr(priv, STAR_PHY_CTRL0, cmd);

	while (--timeout > 0) {
		if (star_rd(priv, STAR_PHY_CTRL0) & PHY_CTRL0_RW_OK)
			break;
		udelay(1);
	}
	mutex_unlock(&priv->mdio_lock);

	return (timeout > 0) ? 0 : -ETIMEDOUT;
}

static void star_set_mac_addr(struct star_priv *priv, const u8 *addr)
{
	star_wr(priv, STAR_MY_MAC_H, (addr[0] << 8) | addr[1]);
	star_wr(priv, STAR_MY_MAC_L,
		(addr[2] << 24) | (addr[3] << 16) | (addr[4] << 8) | addr[5]);
}

static struct sk_buff *star_alloc_rx_skb(struct net_device *ndev)
{
	struct sk_buff *skb;
	unsigned long off;

	skb = netdev_alloc_skb(ndev, STAR_RX_BUF_SIZE + 32);
	if (!skb)
		return NULL;

	/* Star EMAC requires 16-byte aligned RX buffer and inserts 2B pad */
	off = (unsigned long)skb->data & 15;
	if (off)
		skb_reserve(skb, 16 - off);
	skb_reserve(skb, 2);
	return skb;
}

static int star_init_rings(struct star_priv *priv)
{
	int i;
	struct sk_buff *skb;

	priv->tx_desc = dma_alloc_coherent(priv->dev,
					   (STAR_TX_DESC_NUM + STAR_RX_DESC_NUM) *
					   sizeof(struct star_desc),
					   &priv->tx_desc_dma, GFP_KERNEL);
	if (!priv->tx_desc)
		return -ENOMEM;

	priv->rx_desc = priv->tx_desc + STAR_TX_DESC_NUM;
	priv->rx_desc_dma = priv->tx_desc_dma +
			    STAR_TX_DESC_NUM * sizeof(struct star_desc);

	for (i = 0; i < STAR_TX_DESC_NUM; i++) {
		u32 ctrl = DESC_COWN | ((i == STAR_TX_DESC_NUM - 1) ? DESC_EOR : 0);
		priv->tx_desc[i].ctrl_stat = cpu_to_le32(ctrl);
		priv->tx_desc[i].buffer = 0;
		priv->tx_desc[i].vtag = 0;
		priv->tx_desc[i].priv = 0;
		priv->tx_skb[i] = NULL;
	}

	for (i = 0; i < STAR_RX_DESC_NUM; i++) {
		u32 ctrl = ((i == STAR_RX_DESC_NUM - 1) ? DESC_EOR : 0) | STAR_RX_BUF_SIZE;
		skb = star_alloc_rx_skb(priv->ndev);
		if (!skb)
			return -ENOMEM;
		priv->rx_skb[i] = skb;
		priv->rx_dma[i] = dma_map_single(priv->dev, skb->data - 2,
						 STAR_RX_BUF_SIZE, DMA_FROM_DEVICE);
		priv->rx_desc[i].buffer = cpu_to_le32(priv->rx_dma[i]);
		priv->rx_desc[i].vtag = 0;
		priv->rx_desc[i].priv = 0;
		wmb();
		priv->rx_desc[i].ctrl_stat = cpu_to_le32(ctrl);
	}

	priv->tx_head = 0;
	priv->tx_tail = 0;
	priv->rx_idx = 0;

	star_wr(priv, STAR_TX_BASE_ADDR, priv->tx_desc_dma);
	star_wr(priv, STAR_TX_DPTR, priv->tx_desc_dma);
	star_wr(priv, STAR_RX_BASE_ADDR, priv->rx_desc_dma);
	star_wr(priv, STAR_RX_DPTR, priv->rx_desc_dma);
	star_wr(priv, STAR_DMA_CFG, star_rd(priv, STAR_DMA_CFG) & ~BIT(16));
	return 0;
}

static void star_free_rings(struct star_priv *priv)
{
	int i;

	for (i = 0; i < STAR_TX_DESC_NUM; i++) {
		if (priv->tx_skb[i]) {
			dma_unmap_single(priv->dev,
					 le32_to_cpu(priv->tx_desc[i].buffer),
					 priv->tx_skb[i]->len, DMA_TO_DEVICE);
			dev_kfree_skb_any(priv->tx_skb[i]);
			priv->tx_skb[i] = NULL;
		}
	}
	for (i = 0; i < STAR_RX_DESC_NUM; i++) {
		if (priv->rx_skb[i]) {
			dma_unmap_single(priv->dev, priv->rx_dma[i],
					 STAR_RX_BUF_SIZE, DMA_FROM_DEVICE);
			dev_kfree_skb_any(priv->rx_skb[i]);
			priv->rx_skb[i] = NULL;
		}
	}
	if (priv->tx_desc) {
		dma_free_coherent(priv->dev,
				  (STAR_TX_DESC_NUM + STAR_RX_DESC_NUM) *
				  sizeof(struct star_desc),
				  priv->tx_desc, priv->tx_desc_dma);
		priv->tx_desc = NULL;
	}
}

static void star_tx_reclaim(struct star_priv *priv)
{
	while (priv->tx_tail != priv->tx_head) {
		unsigned int idx = priv->tx_tail;
		u32 ctrl = le32_to_cpu(priv->tx_desc[idx].ctrl_stat);

		if (!(ctrl & DESC_COWN))
			break;

		if (priv->tx_skb[idx]) {
			dma_unmap_single(priv->dev,
				 le32_to_cpu(priv->tx_desc[idx].buffer),
				 priv->tx_skb[idx]->len, DMA_TO_DEVICE);
			priv->ndev->stats.tx_packets++;
			priv->ndev->stats.tx_bytes += priv->tx_skb[idx]->len;
			dev_kfree_skb_any(priv->tx_skb[idx]);
			priv->tx_skb[idx] = NULL;
		}
		priv->tx_desc[idx].buffer = 0;
		priv->tx_desc[idx].vtag = 0;
		priv->tx_desc[idx].priv = 0;
		wmb();
		priv->tx_desc[idx].ctrl_stat =
			cpu_to_le32(DESC_COWN |
				    ((idx == STAR_TX_DESC_NUM - 1) ? DESC_EOR : 0));
		priv->tx_tail = (idx + 1) % STAR_TX_DESC_NUM;
	}

	if (netif_queue_stopped(priv->ndev))
		netif_wake_queue(priv->ndev);
}

static int star_poll(struct napi_struct *napi, int budget)
{
	struct star_priv *priv = container_of(napi, struct star_priv, napi);
	int work_done = 0;

	while (work_done < budget) {
		unsigned int idx = priv->rx_idx;
		struct star_desc *desc = &priv->rx_desc[idx];
		u32 ctrl = le32_to_cpu(desc->ctrl_stat);
		struct sk_buff *skb, *new_skb;
		unsigned int len;

		if (!(ctrl & DESC_COWN))
			break;

		skb = priv->rx_skb[idx];
		len = ctrl & DESC_LEN_MASK;

		dma_unmap_single(priv->dev, priv->rx_dma[idx],
				 STAR_RX_BUF_SIZE, DMA_FROM_DEVICE);

		new_skb = star_alloc_rx_skb(priv->ndev);
		if (likely(new_skb &&
			   (ctrl & (DESC_FS | DESC_LS)) == (DESC_FS | DESC_LS) &&
			   !(ctrl & (BIT(24) | BIT(25))) &&
			   len > 0 && len <= STAR_RX_BUF_SIZE)) {
			/* Hardware strips FCS (MAC_CFG_INIT_VAL=0x02117c00) */
			skb_put(skb, len);
			skb->protocol = eth_type_trans(skb, priv->ndev);
			priv->ndev->stats.rx_packets++;
			priv->ndev->stats.rx_bytes += len;
			netif_receive_skb(skb);
			priv->rx_skb[idx] = new_skb;
		} else {
			priv->ndev->stats.rx_dropped++;
			if (new_skb)
				dev_kfree_skb_any(new_skb);
		}

		priv->rx_dma[idx] = dma_map_single(priv->dev,
						   priv->rx_skb[idx]->data - 2,
						   STAR_RX_BUF_SIZE,
						   DMA_FROM_DEVICE);
		desc->buffer = cpu_to_le32(priv->rx_dma[idx]);
		desc->vtag = 0;
		desc->priv = 0;
		wmb();
		desc->ctrl_stat = cpu_to_le32(((idx == STAR_RX_DESC_NUM - 1) ?
					       DESC_EOR : 0) | STAR_RX_BUF_SIZE);
		priv->rx_idx = (idx + 1) % STAR_RX_DESC_NUM;
		work_done++;
	}

	if (work_done > 0)
		star_wr(priv, STAR_RX_DMA_CTRL,
			star_rd(priv, STAR_RX_DMA_CTRL) | BIT(2));

	star_tx_reclaim(priv);

	if (work_done < budget) {
		napi_complete(napi);
		star_wr(priv, STAR_INT_MASK,
			INT_MASK_ALL & ~(INT_RX_COMPLETE | INT_RX_RING_EMPTY |
					 INT_TX_COMPLETE));
	}
	return work_done;
}

static irqreturn_t star_isr(int irq, void *dev_id)
{
	struct net_device *ndev = dev_id;
	struct star_priv *priv = netdev_priv(ndev);
	u32 st = star_rd(priv, STAR_INT_ST);

	if (!st)
		return IRQ_NONE;

	star_wr(priv, STAR_INT_ST, st);

	if (st & (INT_RX_COMPLETE | INT_RX_RING_EMPTY | INT_TX_COMPLETE)) {
		star_wr(priv, STAR_INT_MASK, INT_MASK_ALL);
		napi_schedule(&priv->napi);
	}

	return IRQ_HANDLED;
}

static netdev_tx_t star_start_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct star_priv *priv = netdev_priv(ndev);
	unsigned int idx, next;
	struct star_desc *desc;
	dma_addr_t dma;
	unsigned long flags;
	u32 ctrl;

	spin_lock_irqsave(&priv->lock, flags);
	idx = priv->tx_head;
	next = (idx + 1) % STAR_TX_DESC_NUM;
	if (next == priv->tx_tail) {
		netif_stop_queue(ndev);
		spin_unlock_irqrestore(&priv->lock, flags);
		return NETDEV_TX_BUSY;
	}

	if (skb->len < ETH_ZLEN && skb_padto(skb, ETH_ZLEN)) {
		spin_unlock_irqrestore(&priv->lock, flags);
		return NETDEV_TX_OK;
	}

	desc = &priv->tx_desc[idx];
	dma = dma_map_single(priv->dev, skb->data, skb->len, DMA_TO_DEVICE);
	if (dma_mapping_error(priv->dev, dma)) {
		dev_kfree_skb_any(skb);
		spin_unlock_irqrestore(&priv->lock, flags);
		return NETDEV_TX_OK;
	}

	priv->tx_skb[idx] = skb;
	desc->buffer = cpu_to_le32(dma);
	desc->vtag = 0;
	desc->priv = 0;
	ctrl = DESC_FS | DESC_LS | DESC_INT | (max_t(unsigned int, skb->len, 60) & DESC_LEN_MASK);
	if (idx == STAR_TX_DESC_NUM - 1)
		ctrl |= DESC_EOR;
	/* Keep DESC_COWN set while filling descriptor, then hand off to HW */
	desc->ctrl_stat = cpu_to_le32(DESC_COWN | ctrl);
	wmb();
	desc->ctrl_stat = cpu_to_le32(ctrl);
	wmb();

	priv->tx_head = next;
	star_wr(priv, STAR_TX_DMA_CTRL, star_rd(priv, STAR_TX_DMA_CTRL) | BIT(2));
	spin_unlock_irqrestore(&priv->lock, flags);
	return NETDEV_TX_OK;
}

static void star_adjust_link(struct net_device *ndev)
{
	struct star_priv *priv = netdev_priv(ndev);
	struct phy_device *phydev = priv->phy_dev;

	if (phydev->link != priv->link) {
		priv->link = phydev->link;
		if (phydev->link) {
			netif_carrier_on(ndev);
			phy_print_status(phydev);
		} else {
			netif_carrier_off(ndev);
			phy_print_status(phydev);
		}
	}
}

static int star_open(struct net_device *ndev)
{
	struct star_priv *priv = netdev_priv(ndev);
	int ret;

	star_reset_mac(priv);
	star_set_mac_addr(priv, ndev->dev_addr);
	star_wr(priv, STAR_MAC_CFG, MAC_CFG_INIT_VAL);
	star_wr(priv, STAR_FC_CFG, FC_CFG_INIT_VAL);
	star_wr(priv, STAR_AHB_BURST, AHB_BURST_INIT_VAL);
	star_wr(priv, STAR_HASH_CTRL, star_rd(priv, STAR_HASH_CTRL) | BIT(31));
	star_wr(priv, STAR_ARL_CFG, star_rd(priv, STAR_ARL_CFG) & ~(BIT(4) | BIT(0)));

	ret = star_init_rings(priv);
	if (ret) {
		star_free_rings(priv);
		return ret;
	}

	ret = request_irq(ndev->irq, star_isr, 0, ndev->name, ndev);
	if (ret) {
		star_free_rings(priv);
		return ret;
	}

	if (priv->phy_dev) {
		star_wr(priv, STAR_PHY_CTRL1,
			((priv->phy_dev->addr & 0x1f) << 24) | 0x3b00);
		phy_start(priv->phy_dev);
	} else {
		star_wr(priv, STAR_PHY_CTRL1, BIT(31) | 0x3b00);
		netif_carrier_on(ndev);
	}

	napi_enable(&priv->napi);
	star_wr(priv, STAR_INT_MASK,
		INT_MASK_ALL & ~(INT_RX_COMPLETE | INT_RX_RING_EMPTY |
				 INT_TX_COMPLETE));
	star_wr(priv, STAR_TX_DMA_CTRL, star_rd(priv, STAR_TX_DMA_CTRL) | BIT(0));
	star_wr(priv, STAR_RX_DMA_CTRL, star_rd(priv, STAR_RX_DMA_CTRL) | BIT(0));
	netif_start_queue(ndev);
	return 0;
}

static int star_stop(struct net_device *ndev)
{
	struct star_priv *priv = netdev_priv(ndev);

	netif_stop_queue(ndev);
	napi_disable(&priv->napi);
	star_wr(priv, STAR_INT_MASK, INT_MASK_ALL);
	star_wr(priv, STAR_TX_DMA_CTRL, 0x2);
	star_wr(priv, STAR_RX_DMA_CTRL, 0x2);
	if (priv->phy_dev)
		phy_stop(priv->phy_dev);
	free_irq(ndev->irq, ndev);
	star_free_rings(priv);
	return 0;
}

static const struct net_device_ops star_netdev_ops = {
	.ndo_open		= star_open,
	.ndo_stop		= star_stop,
	.ndo_start_xmit		= star_start_xmit,
	.ndo_validate_addr	= eth_validate_addr,
	.ndo_set_mac_address	= eth_mac_addr,
};

static int star_probe(struct platform_device *pdev)
{
	struct net_device *ndev;
	struct star_priv *priv;
	struct resource *res;
	const u8 *mac;
	int irq, ret, i;

	ndev = alloc_etherdev(sizeof(*priv));
	if (!ndev)
		return -ENOMEM;

	priv = netdev_priv(ndev);
	priv->ndev = ndev;
	priv->dev = &pdev->dev;
	spin_lock_init(&priv->lock);
	mutex_init(&priv->mdio_lock);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	priv->base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(priv->base)) {
		ret = PTR_ERR(priv->base);
		goto err_free;
	}

	irq = platform_get_irq(pdev, 0);
	if (irq < 0) {
		ret = irq;
		goto err_free;
	}

	ndev->irq = irq;
	ndev->base_addr = res->start;
	ndev->netdev_ops = &star_netdev_ops;
	SET_NETDEV_DEV(ndev, &pdev->dev);

	{
		u8 param_mac[ETH_ALEN];
		if (macaddr && mac_pton(macaddr, param_mac) &&
		    is_valid_ether_addr(param_mac)) {
			ether_addr_copy(ndev->dev_addr, param_mac);
			goto mac_ready;
		}
	}

	mac = of_get_mac_address(pdev->dev.of_node);
	if (mac && is_valid_ether_addr(mac)) {
		ether_addr_copy(ndev->dev_addr, mac);
	} else {
		u32 mh = star_rd(priv, STAR_MY_MAC_H);
		u32 ml = star_rd(priv, STAR_MY_MAC_L);
		u8 hw_mac[ETH_ALEN] = {
			(mh >> 8) & 0xff, mh & 0xff,
			(ml >> 24) & 0xff, (ml >> 16) & 0xff,
			(ml >> 8) & 0xff, ml & 0xff,
		};
		if (is_valid_ether_addr(hw_mac))
			ether_addr_copy(ndev->dev_addr, hw_mac);
		else
			eth_hw_addr_random(ndev);
	}
mac_ready:

	star_reset_clock();
	star_reset_mac(priv);

	priv->mii_bus = mdiobus_alloc();
	if (!priv->mii_bus) {
		ret = -ENOMEM;
		goto err_free;
	}
	priv->mii_bus->name = "mt85xx-star-mii";
	priv->mii_bus->read = star_mdio_read;
	priv->mii_bus->write = star_mdio_write;
	priv->mii_bus->priv = priv;
	priv->mii_bus->parent = &pdev->dev;
	snprintf(priv->mii_bus->id, MII_BUS_ID_SIZE, "%s-%x",
		 pdev->name, (u32)res->start);
	priv->mii_bus->irq = devm_kcalloc(&pdev->dev, PHY_MAX_ADDR,
					  sizeof(int), GFP_KERNEL);
	for (i = 0; i < PHY_MAX_ADDR; i++)
		priv->mii_bus->irq[i] = PHY_POLL;

	ret = mdiobus_register(priv->mii_bus);
	if (ret) {
		dev_warn(&pdev->dev, "mdiobus_register failed: %d\n", ret);
		mdiobus_free(priv->mii_bus);
		priv->mii_bus = NULL;
	} else {
		priv->phy_dev = phy_find_first(priv->mii_bus);
		if (priv->phy_dev) {
			ret = phy_connect_direct(ndev, priv->phy_dev,
						 star_adjust_link,
						 PHY_INTERFACE_MODE_MII);
			if (ret)
				priv->phy_dev = NULL;
		}
	}

	netif_napi_add(ndev, &priv->napi, star_poll, 64);
	platform_set_drvdata(pdev, ndev);

	ret = register_netdev(ndev);
	if (ret)
		goto err_mdio;

	dev_info(&pdev->dev, "MT85xx Star EMAC at %pR (irq %d, mac %pM)\n",
		 res, irq, ndev->dev_addr);
	return 0;

err_mdio:
	if (priv->phy_dev)
		phy_disconnect(priv->phy_dev);
	if (priv->mii_bus) {
		mdiobus_unregister(priv->mii_bus);
		mdiobus_free(priv->mii_bus);
	}
err_free:
	free_netdev(ndev);
	return ret;
}

static int star_remove(struct platform_device *pdev)
{
	struct net_device *ndev = platform_get_drvdata(pdev);
	struct star_priv *priv = netdev_priv(ndev);

	unregister_netdev(ndev);
	if (priv->phy_dev)
		phy_disconnect(priv->phy_dev);
	if (priv->mii_bus) {
		mdiobus_unregister(priv->mii_bus);
		mdiobus_free(priv->mii_bus);
	}
	free_netdev(ndev);
	return 0;
}

static const struct of_device_id star_of_match[] = {
	{ .compatible = "mediatek,mt8653-star-emac" },
	{ .compatible = "mediatek,mt85xx-star-emac" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, star_of_match);

static struct platform_driver star_driver = {
	.probe	= star_probe,
	.remove	= star_remove,
	.driver	= {
		.name		= STAR_DRV_NAME,
		.of_match_table	= star_of_match,
	},
};
module_platform_driver(star_driver);

MODULE_DESCRIPTION("MediaTek MT85xx/MT8653 Star EMAC Ethernet driver");
MODULE_LICENSE("GPL v2");
