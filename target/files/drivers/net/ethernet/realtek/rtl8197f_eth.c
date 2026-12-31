// SPDX-License-Identifier: GPL-2.0-only
/*
 * Realtek RTL8197F on-SoC CPU network engine ("swNic") driver.
 *
 * Reimplemented from the RTL8197F SDK register-level facts (drivers/net/rtl819x):
 * a descriptor-ring DMA engine at CPU_IFACE_BASE 0x18010000 that hangs off the
 * on-chip 5-port switch. RX/TX run under NAPI driven by the switch-core
 * interrupt (a plain CPU IP -- see the ictl comment below), with a slow timer
 * as a safety net and a full polled fallback when the DT carries no interrupt.
 * AC10U RAM2, adapted from Putpocket/iptime-a2004mu-openwrt.
 * Dedicated DSA conduit. Keep the RGMII timing proven by Tenda TFTP.
 * Hardware NAT is taken from the same port and is used only when the firewall
 * asks for hardware flow offload. No raw register controls or packet logging.
 */

#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/inetdevice.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ip.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/platform_device.h>
#include <linux/dma-mapping.h>
#include <linux/timer.h>
#include <linux/if_ether.h>
#include <linux/regmap.h>
#include <net/dsa.h>
#include <net/flow_offload.h>
#include <net/pkt_cls.h>
#include "../../dsa/realtek/realtek.h"
#include "../../dsa/realtek/rtl8365mb_table.h"

/* CPU interface registers (offsets from the mapped base = phys 0x18010000). */
/* The swNic DMA engine wants descriptor-ring addresses in the uncached
 * window: SDK writes (ring | UNCACHE_MASK) to CPURPDCR/CPUTPDCR. */
#define UNCACHE_MASK	0x20000000
#define CPUICR		0x000	/* interface control */
#define CPURPDCR(i)	(0x004 + ((i) << 2))	/* Rx ring i base / cdp */
#define CPUTPDCR(i)	(0x020 + ((i) << 2))	/* Tx ring i base / cdp */
#define CPUIIMR		0x028	/* interrupt mask (SDK asicregs.h CPUIIMR) */
#define CPUIISR		0x02c	/* interrupt status (SDK asicregs.h CPUIISR) */

/*
 * CPUIIMR/CPUIISR share a bit layout. CPUIISR is write-1-to-clear, so an
 * interrupt is acked by writing the value just read back.
 */
#define II_RX_DONE_ALL		(0x3fu << 3)	/* Rx ring 0..5 packet done */
#define II_TX_DONE_ALL		(0x3u << 9)	/* Tx ring 0..1 packet done */
#define II_PKTHDR_RUNOUT_ALL	(0x3fu << 17)	/* Rx ring 0..5 descriptor runout */
#define II_NAPI_SOURCES		(II_RX_DONE_ALL | II_TX_DONE_ALL | \
				 II_PKTHDR_RUNOUT_ALL)
#define DMA_CR0		0x03c
#define DMA_CR1		0x040
#define TXRINGCR	0x078
#define DMA_CR4		0x0a0
#define CPUICR1		0x0a4

/* System register block @ phys 0x18000000 (KSEG1 0xb8000000). */
#define SYSREG_BASE_PHYS	0x18000000
#define SYSREG_SIZE		0x4000	/* covers SYS 0x800/0x850 + GPIO block @0x3500 */
#define CLK_MANAGE		0x010		/* 0xb8000010 */
#define CLK_MANAGE_SWITCH	(1u << 11)	/* switch/NIC core clock */
#define CLK_MANAGE_LX2_CLK	(1u << 19)
#define CLK_MANAGE_LX2_ARB	(1u << 20)

/*
 * SoC interrupt controller (ictl), phys 0x18003000 -- inside the sysreg
 * mapping above, at +0x3000. The Realtek BSP header (mach-rtl8197f/bspchip.h)
 * documents it as a router: GISR/GIMR hold one bit per source, and the IRRn
 * registers assign each source a CPU IP number in a 4-bit field. GISR bit 15
 * is SW_IP, the switch core (our NIC), and IRR1 covers sources [15:8] with
 * source 15 in the top nibble. The BSP routes the switch core to CPU IP4
 * (BSP_SWCORE_IRQ = BSP_IRQ_CPU_BASE + 4), so it never uses the ictl's own
 * cascade -- which is why this works while the cascade is still unwired. The
 * CP0 timer is set up the same way in arch/mips/rtl819x/setup.c (IRR5 -> IP7).
 */
#define ICTL_GIMR		0x3000
#define ICTL_IRR1		0x300c
#define ICTL_GIMR_SW_IE		(1u << 15)
#define SWCORE_CPU_IP		4		/* must match the DT interrupts = <4> */
#define ICTL_IRR1_SRC15_MASK	0xf0000000u
#define ICTL_IRR1_SRC15_IP	(SWCORE_CPU_IP << 28)

/* Switch core block @ phys 0x1b800000 (KSEG1 0xbb800000). */
#define SWCORE_BASE_PHYS	0x1b800000
#define SWCORE_SIZE		0x8000
#define SW_CVIDR		0x4200		/* SWMISC + 0x00: chip version id */
#define SW_SIRR			0x4204		/* SWMISC + 0x04: system init/reset */
#define SIRR_TRXRDY		(1u << 0)	/* start normal TX and RX */

/* Per-port config (within the swcore mapping). */
#define SW_PCRP(n)		(0x4104 + ((n) * 4))	/* PCRAM+0x4+n*4: port cfg */
#define PCR_ENABLE_PHYIF	(1u << 0)		/* enable PHY interface */
#define PCR_FORCE_DUPLEX	(1u << 18)
#define PCR_FORCE_SPEED_100	(1u << 19)
#define PCR_FORCE_LINK		(1u << 23)
#define PCR_EN_FORCE_MODE	(1u << 25)
#define PCR_FORCE_UP	(PCR_EN_FORCE_MODE | PCR_FORCE_LINK | \
			 PCR_FORCE_SPEED_100 | PCR_FORCE_DUPLEX)
#define BMCR_FORCE_100_FD	0x2100	/* 100M(13) full(8), autoneg off */

#define SW_PSRP(n)		(0x4128 + ((n) * 4))	/* PCRAM+0x28+n*4: port status */
#define SW_MIB_RXPKT(n)		(0x1000 + 0x84 + ((n) * 0x80))	/* per-port rx pkts */
#define SW_P0GMIICR		0x414c
#define P0GMIICR_CPU_TAG	(1u << 25)
#define P0GMIICR_TX_CPU_TAG	(1u << 26)

/* MDC/MDIO controller for the internal PHYs (SWMACCR @ swcore+0x4000). */
#define SW_MDCIOCR		0x4004		/* command */
#define SW_MDCIOSR		0x4008		/* status/result */
#define MDC_CMD_WRITE		(1u << 31)	/* 1=write, 0=read */
#define MDC_PHYADD_SH		24		/* PHY address [28:24] */
#define MDC_REGADD_SH		16		/* PHY register [20:16] */
#define MDC_STATUS_BUSY		(1u << 31)	/* MDCIOSR: 1=in progress */

#define MII_BMCR		0x00
#define MII_BMSR		0x01
#define MII_ADVERTISE		0x04
#define BMCR_RESET_ANEG		0x9000		/* BMCR reset(15) + aneg enable(12) */
#define BMCR_ANEG_RESTART	0x1200		/* aneg enable(12) + restart(9) */
#define ADVERTISE_10_100_PAUSE	0x0de1		/* 10/100 h/f + pause + CSMA */
#define BMSR_LINK		(1u << 2)
#define RTL_NPORTS		5

/*
 * Switch-core init registers (offsets from the swcore base 0x1b800000), matching
 * the clean-room hackpascal RE865X driver (lede-rtl8196c, branch realtek). The
 * rtl865x switch core is shared with the 8197F; register bases verified equal.
 */
#define SW_RESET		0x4204	/* MISC+0x04 (also SIRR): reset/trx-ready */
#define SW_RESET_FULL		(1u << 2)
#define SW_TRX_READY		(1u << 0)
#define SW_MIB_CONTROL		0x1000
#define SW_MIB_ALL_RESTART	0x0000ffff	/* restart all per-port counters */
#define SW_PORTCFG(p)		(0x4104 + ((p) * 4))	/* == SW_PCRP(p) */
#define SW_PORTCFG_PHYIF	(1u << 0)
#define SW_PORTCFG_MAC_RESET_L	(1u << 3)
#define SW_PORTCFG_EXTPHY_SH	26
#define SW_FRAME_FWD_CFG	0x4428	/* ALE+0x28 */
#define SW_UNICAST_TO_CPU	(1u << 1)
#define SW_MULTICAST_TO_CPU	(1u << 0)
#define SW_VLAN_CONTROL_0	0x4a00
#define SW_PORT_VLAN_CONTROL_0	0x4a08
#define SW_VLAN_INGRESS_ALL	0x1ff
#define SW_TABLE_CONTROL_0	0x4418	/* ALE+0x18 */
#define SW_TABLE_CONTROL_1	0x441c	/* ALE+0x1c */
#define SW_PORT_NETIF_MAP	0x4420	/* 3-bit netif index per port */
#define SW_LAN_DECISION_SH	16	/* [17:16], 0=by-vlan */
#define SW_LAN_DECISION_MASK	0x3
#define SW_UNKNOWN_VLAN_TO_CPU	(1u << 15)
#define SW_UNKNOWN_NAPT_TO_CPU	(1u << 14)
#define SW_TLU_STOP		(1u << 18)
#define SW_TLU_STOPPED		(1u << 19)
#define SW_ENHANCED_HASH1	(1u << 13)
#define SW_L4_4WAY_HASH		(1u << 9)
#define SW_MODULE_SW_CONTROL	0x4410	/* ALE+0x10 */
#define SW_L2_ENGINE_ENABLE	(1u << 0)
#define SW_L3_ENGINE_ENABLE	(1u << 1)
#define SW_L4_ENGINE_ENABLE	(1u << 2)
#define SW_MAC_CONFIG		0x4000	/* GLOBAL_PORT_CTRL+0x00 */
#define SW_CHECKSUM_CONTROL	0x4048
#define SW_L3_CHECKSUM_RECALC	BIT(4)
#define SW_L4_CHECKSUM_RECALC	BIT(5)
#define SW_MAC_CTRL1		0x5100	/* EXT_MAC: CPU-port MAC control */
#define SW_CMAC_CLK_SEL		(1u << 0)
#define SW_CMAC_LATPKT_EN	(1u << 5)
#define SW_CF_RXIPG_MASK	0xf	/* [3:0] */
#define SW_SELIPG_SH		18	/* [19:18] */
#define SW_SELIPG_MASK		0x3
#define SW_SELIPG_11		2
#define SW_PORTCFG_FORCED_MODE	(1u << 25)
/* Table access (VLAN LUT) */
#define SW_TBL_ACC_CONTROL	0x4d00
#define SW_TBL_ACC_ADDRESS	0x4d08
#define SW_TBL_ACC_DATA(i)	(0x4d20 + ((i) * 4))
#define SW_TBL_CMD_FORCE	(1u << 1)	/* cmd = force write */
#define SW_TBL_ACTION		(1u << 0)

#define RTL_TBL_L2		0
#define RTL_TBL_ARP		1
#define RTL_TBL_ROUTE		2
#define RTL_TBL_NETIF		4
#define RTL_TBL_EXTIP		5
#define RTL_TBL_VLAN		6
#define RTL_TBL_NAPT		9
#define RTL_TBL_NEXTHOP		13
#define RTL_TBL_ADDR(type, index)	(0xbb000000u | ((type) << 16) | \
					 ((index) << 5))
/* AC10U: RTL8367 ports 0..2 are LAN3..LAN1, port 3 is WAN. */
#define RTL_WAN_PORT		3
#define RTL_LAN_VID		9
#define RTL_WAN_VID		8

#define RTL_HWNAT_MAX_FLOWS	64
#define RTL_HWNAT_MAX_PENDING	32
#define RTL_HWNAT_MAX_SAVED	144
#define RTL_HWNAT_PENDING_TTL	(5 * HZ)
#define RTL_HS_WORDS		23

/* CPUICR bits */
#define TXCMD		(1u << 31)
#define RXCMD		(1u << 30)
#define BUSBURST_128W	(2u << 28)
#define MBUF_2048B	(4u << 24)
#define TXFD		(1u << 23)
#define CPUICR_ENABLE	(TXCMD | RXCMD | BUSBURST_128W | MBUF_2048B)

#define DMA_CR4_TX0_TAIL_AWARE	(1u << 0)
#define TX_RING0_EN		(1u << 0)
#define TX_RING1_EN		(1u << 1)
#define CPUICR1_TXRX_DIV_LX	(1u << 0)
#define CPUICR1_LITTLE_ENDIAN	(1u << 1)
#define CPUICR1_TSO_ID		(1u << 4)
#define CPUICR1_NEW_DESC	(1u << 8)

/* Descriptor opts1 bits */
#define D_OWN		(1u << 0)	/* owned by SWCORE (hw) */
#define D_WRAP		(1u << 1)	/* end of ring */
#define D_LS		(1u << 2)	/* last segment */
#define D_FS		(1u << 3)	/* first segment */
#define D_HWLKUP	(1u << 4)
#define D_BRIDGE	(1u << 5)
#define TD_TYPE_SH	29
#define TD_TYPE_IPV6	7
#define TD_TYPE_TCP	5
#define TD_TYPE_UDP	6
#define TD_PHLEN_SH	6		/* tx: packet length, [22:6] */
#define TD_PHLEN_MASK	0x1ffff
#define TD_MLEN_SH	15		/* tx opts2: mbuf length */
#define RD_LEN_MASK	0x3fff		/* rx opts2: received length (incl CRC) */
#define RD_EXTSIZE_SH	16		/* rx opts1: buffer size, [31:16] */
#define RD_SPA_SH	13		/* rx opts4: source port [15:13] */
#define RD_SPA_MASK	0x7
#define RD_IPV6		BIT(9)
#define RD_IPV4		BIT(8)
#define RD_L3CS_OK	BIT(31)
#define RD_L4CS_OK	BIT(30)
#define TD_L3CS		BIT(20)
#define TD_L4CS		BIT(19)
#define TD_IPV6		BIT(18)
#define TD_IPV4		BIT(17)
#define TD_IPV4_FIRST	BIT(16)

#define RTL8_4_TAG_LEN	8
#define RTL8_4_ETHERTYPE	0x8899
#define RTL8_4_PROTOCOL		0x04
#define RTL8_4_RX_MASK		0x07ff

#define RTL_RING_SIZE	128
#define RTL_AUX_RX_RING_SIZE	2
#define RTL_TX_RING1_SIZE	2
/* Largest frame is 1536 bytes, the stock driver uses the same order of size. */
#define RTL_BUF_SIZE	1600
#define RTL_TXCAP_SIZE	96
/*
 * The RTL8197F swNic has 6 hardware RX pkthdr rings (CPURPDCR0..5). The switch
 * delivers CPU-bound frames to whichever ring its priority/queue map selects,
 * so ALL six must point at valid buffers -- an unconfigured ring keeps the
 * bootloader's garbage base and the DMA engine then corrupts kernel memory when
 * a frame lands on it (observed as an unrelated-process maple-tree Oops).
 * Matches the SDK New_swNic_init loop over NEW_NIC_MAX_RX_DESC_RING.
 */
#define NUM_RX_RING	6
#define RTL_POLL_MS	1
/*
 * Safety-net poll used in interrupt mode. It only has to catch a lost
 * interrupt, so it is slow enough to cost nothing when the IRQ works.
 */
/*
 * Wait for more frames before unmasking. 200 us gave no gain at 90 Mbit/s;
 * more than 1 ms could overrun the 128 entry ring at gigabit speed.
 */
#define RTL_BATCH_NS	1000000
#define RTL_SAFETY_MS	1000

/* 6 x u32 = 24-byte hardware descriptor (opts1, addr, opts2..opts5). */
struct rtl_desc {
	u32 opts1;
	u32 addr;
	u32 opts2;
	u32 opts3;
	u32 opts4;
	u32 opts5;
};

static inline unsigned int rtl_rx_ring_size(unsigned int ring)
{
	return ring ? RTL_AUX_RX_RING_SIZE : RTL_RING_SIZE;
}

struct rtl_ft_rule {
	struct ethhdr eth;
	__be32 orig_src_addr;
	__be32 orig_dst_addr;
	__be32 src_addr;
	__be32 dst_addr;
	__be16 orig_src_port;
	__be16 orig_dst_port;
	__be16 src_port;
	__be16 dst_port;
	u8 ip_proto;
	u8 ingress_port;
	u8 egress_port;
	__be32 ingress_local_addr;
};

struct rtl_hwnat_pending {
	bool used;
	unsigned long cookie;
	unsigned long expires;
	struct rtl_ft_rule rule;
};

struct rtl_hwnat_flow {
	bool used;
	unsigned long cookie[2];
	u16 out_index;
	u16 in_index;
	u32 saved_out[8];
	u32 saved_in[8];
};

struct rtl_hwnat_saved {
	bool used;
	u8 type;
	u16 index;
	u32 data[8];
};

struct rtl_eth {
	void __iomem *base;
	void __iomem *sysreg;	/* 0x18000000: CLK_MANAGE */
	void __iomem *swcore;	/* 0x1b800000: SIRR/CVIDR */
	void __iomem *tbl;	/* 0x1b000000: direct ASIC table reads */
	struct net_device *ndev;
	struct device *dev;
	struct napi_struct napi;
	struct timer_list poll_timer;
	int irq;		/* swcore IRQ, or <0 when running polled */
	bool irq_mode;		/* true once the IRQ is claimed and unmasked */

	struct rtl_desc *rx_ring[NUM_RX_RING];
	dma_addr_t rx_ring_dma[NUM_RX_RING];
	struct sk_buff *rx_skb[NUM_RX_RING][RTL_RING_SIZE];
	dma_addr_t rx_buf_dma[NUM_RX_RING][RTL_RING_SIZE];
	unsigned int rx_head[NUM_RX_RING];

	struct rtl_desc *tx_ring;
	dma_addr_t tx_ring_dma;
	struct rtl_desc *tx_ring1;
	dma_addr_t tx_ring1_dma;
	struct sk_buff *tx_skb[RTL_RING_SIZE];
	dma_addr_t tx_buf_dma[RTL_RING_SIZE];
	unsigned int tx_head;	/* next to fill */
	unsigned int tx_tail;	/* next to reap */
	spinlock_t tx_lock;
	struct mutex tbl_lock;
	bool hwnat_prepared;
	u32 hwnat_saved_vlan[2][8];
	u32 hwnat_saved_netif[8];
	u16 hwnat_saved_ext_vlan[2][2];
	u16 hwnat_saved_ext_misc[5];
	bool hwnat_ext_saved;
	bool hwnat_active;
	u32 hwnat_saved_swtcr1;
	u32 hwnat_saved_swtcr0;
	u32 hwnat_saved_pvcr[4];
	u32 hwnat_saved_cscr;
	u32 hwnat_lan_net;
	__be32 hwnat_lan_ip;
	__be32 hwnat_ext_ip;
	u8 hwnat_wan_mac[ETH_ALEN];
	u8 hwnat_gateway_mac[ETH_ALEN];
	u8 hwnat_lan_mac[ETH_ALEN];
	unsigned int hwnat_flow_count;
	unsigned int hwnat_saved_count;
	struct rtl_hwnat_pending hwnat_pending[RTL_HWNAT_MAX_PENDING];
	struct rtl_hwnat_flow hwnat_flow[RTL_HWNAT_MAX_FLOWS];
	struct rtl_hwnat_saved hwnat_saved[RTL_HWNAT_MAX_SAVED];
	unsigned long ft_binds;
	unsigned long ft_unbinds;
	unsigned long ft_replace;
	unsigned long ft_destroy;
	unsigned long ft_stats;
	unsigned long ft_parsed;
	unsigned long ft_rejected;
	u32 rx_last_opts4;
	u32 rx_last_opts5;
	u8 rx_last_spa;
	unsigned long napi_polls;
	unsigned long napi_budget_exhausted;
	unsigned long rx_ring_packets[NUM_RX_RING];
	unsigned long rx_csum_good;
	unsigned long rx_csum_none;
	unsigned long tx_csum_good;
	unsigned long tx_csum_help;
	unsigned long tx_stops;
	unsigned long tx_wakes;
	bool dma_on;			/* CPU-NIC DMA engine enabled (runtime-gated) */
};

static inline u32 rtl_rd(struct rtl_eth *p, u32 reg)
{
	return readl(p->base + reg);
}

static inline void rtl_wr(struct rtl_eth *p, u32 reg, u32 val)
{
	writel(val, p->base + reg);
}

static int rtl_alloc_rx_buf(struct rtl_eth *p, unsigned int ring, unsigned int i)
{
	struct sk_buff *skb;
	dma_addr_t dma;

	/*
	 * The NIC accepts a buffer address with a 2 byte offset, the stock driver
	 * does the same. It puts the IP header on a word boundary. Without it every
	 * header access traps into the unaligned access emulation of the kernel.
	 */
	skb = netdev_alloc_skb_ip_align(p->ndev, RTL_BUF_SIZE);
	if (!skb)
		return -ENOMEM;

	dma = dma_map_single(p->dev, skb->data, RTL_BUF_SIZE, DMA_FROM_DEVICE);
	if (dma_mapping_error(p->dev, dma)) {
		dev_kfree_skb_any(skb);
		return -ENOMEM;
	}

	p->rx_skb[ring][i] = skb;
	p->rx_buf_dma[ring][i] = dma;
	p->rx_ring[ring][i].addr = (u32)dma;
	dma_wmb();
	p->rx_ring[ring][i].opts1 = D_OWN | (RTL_BUF_SIZE << RD_EXTSIZE_SH) |
			      (i == rtl_rx_ring_size(ring) - 1 ? D_WRAP : 0);
	return 0;
}

static void rtl_free_rings(struct rtl_eth *p)
{
	unsigned int r, i;

	for (r = 0; r < NUM_RX_RING; r++) {
		for (i = 0; i < rtl_rx_ring_size(r); i++) {
			if (p->rx_skb[r][i]) {
				dma_unmap_single(p->dev, p->rx_buf_dma[r][i],
						 RTL_BUF_SIZE, DMA_FROM_DEVICE);
				dev_kfree_skb_any(p->rx_skb[r][i]);
				p->rx_skb[r][i] = NULL;
			}
		}
	}
	for (i = 0; i < RTL_RING_SIZE; i++) {
		if (p->tx_skb[i]) {
			dma_unmap_single(p->dev, p->tx_buf_dma[i],
					 p->tx_skb[i]->len, DMA_TO_DEVICE);
			dev_kfree_skb_any(p->tx_skb[i]);
			p->tx_skb[i] = NULL;
		}
	}
}

static int rtl_init_rings(struct rtl_eth *p)
{
	unsigned int r, i;
	int ret;

	p->tx_head = 0;
	p->tx_tail = 0;

	memset(p->tx_ring, 0, RTL_RING_SIZE * sizeof(struct rtl_desc));
	p->tx_ring[RTL_RING_SIZE - 1].opts1 = D_WRAP;
	memset(p->tx_ring1, 0, RTL_TX_RING1_SIZE * sizeof(struct rtl_desc));
	p->tx_ring1[RTL_TX_RING1_SIZE - 1].opts1 = D_WRAP;

	for (r = 0; r < NUM_RX_RING; r++) {
		p->rx_head[r] = 0;
		memset(p->rx_ring[r], 0,
		       rtl_rx_ring_size(r) * sizeof(struct rtl_desc));
		for (i = 0; i < rtl_rx_ring_size(r); i++) {
			ret = rtl_alloc_rx_buf(p, r, i);
			if (ret) {
				rtl_free_rings(p);
				return ret;
			}
		}
	}

	/*
	 * Program the ring bases with UNCACHE_MASK (bit 29) set, exactly as the
	 * SDK's New_swNic_init does:
	 *   New_rxDescRing_base = ((u32)ring) | UNCACHE_MASK; REG32(CPURPDCR)=...
	 * The swNic DMA engine wants the uncached-window form of the descriptor
	 * ring address; writing the bare physical (bit 29 clear) makes the engine
	 * fetch descriptors from the wrong place -- it never clears our OWN bits,
	 * so RX never advances (rx_cdp stuck at the bare physical base, rx=0).
	 * All six RX rings must be armed (see NUM_RX_RING) or a frame delivered to
	 * an unconfigured ring corrupts memory.
	 */
	rtl_wr(p, CPUTPDCR(0), (u32)p->tx_ring_dma | UNCACHE_MASK);
	rtl_wr(p, CPUTPDCR(1), (u32)p->tx_ring1_dma | UNCACHE_MASK);
	for (r = 0; r < NUM_RX_RING; r++)
		rtl_wr(p, CPURPDCR(r), (u32)p->rx_ring_dma[r] | UNCACHE_MASK);
	rtl_wr(p, DMA_CR1, (RTL_RING_SIZE - 1) * sizeof(struct rtl_desc));
	rtl_wr(p, DMA_CR4, DMA_CR4_TX0_TAIL_AWARE);
	rtl_wr(p, TXRINGCR, TX_RING0_EN | TX_RING1_EN);
	return 0;
}

static void rtl_tx_reap(struct rtl_eth *p)
{
	spin_lock(&p->tx_lock);
	while (p->tx_tail != p->tx_head) {
		struct rtl_desc *d = &p->tx_ring[p->tx_tail];

		if (d->opts1 & D_OWN)	/* still owned by hw */
			break;
		if (p->tx_skb[p->tx_tail]) {
			dma_unmap_single(p->dev, p->tx_buf_dma[p->tx_tail],
					 p->tx_skb[p->tx_tail]->len,
					 DMA_TO_DEVICE);
			dev_consume_skb_any(p->tx_skb[p->tx_tail]);
			p->tx_skb[p->tx_tail] = NULL;
		}
		p->tx_tail = (p->tx_tail + 1) % RTL_RING_SIZE;
	}
	spin_unlock(&p->tx_lock);

	if (netif_queue_stopped(p->ndev)) {
		p->tx_wakes++;
		netif_wake_queue(p->ndev);
	}
}


static int rtl_rx_poll(struct napi_struct *napi, int budget)
{
	struct rtl_eth *p = container_of(napi, struct rtl_eth, napi);
	int done = 0;
	int r;

	p->napi_polls++;
	rtl_tx_reap(p);

	/*
	 * Drain the RX rings high->low, matching the SDK handler
	 * (for ring_idx = MAX-1 .. 0). CPU-bound frames land on whichever ring
	 * the switch's priority/queue map picked, so all six must be serviced.
	 */
	for (r = NUM_RX_RING - 1; r >= 0 && done < budget; r--) {
		while (done < budget) {
			unsigned int h = p->rx_head[r];
			struct rtl_desc *d = &p->rx_ring[r][h];
			struct sk_buff *skb = p->rx_skb[r][h];
			unsigned int len;
			u32 opts4, opts5;

			if (skb) {
				/* Armed slot: if hw still owns it, ring is drained. */
				if (d->opts1 & D_OWN)
					break;
				dma_rmb();
				len = (d->opts2 & RD_LEN_MASK);
				opts4 = d->opts4;
				opts5 = d->opts5;
				p->rx_last_opts4 = opts4;
				p->rx_last_opts5 = opts5;
				p->rx_last_spa = (d->opts4 >> RD_SPA_SH) &
						 RD_SPA_MASK;
				dma_unmap_single(p->dev, p->rx_buf_dma[r][h],
						 RTL_BUF_SIZE, DMA_FROM_DEVICE);
				if (len >= ETH_HLEN + ETH_FCS_LEN && len <= RTL_BUF_SIZE) {
					len -= 4;	/* strip CRC */
					skb_put(skb, len);
					/*
					 * RTL8197F CPU-tag hardware removes the native
					 * RTL8367 4-byte tag and reports its source port
					 * in opts4.SPA. Recreate the standard RTL8_4 RX
					 * tag expected by the DSA core.
					 */
					skb_push(skb, RTL8_4_TAG_LEN);
					memmove(skb->data, skb->data + RTL8_4_TAG_LEN,
						2 * ETH_ALEN);
					skb->data[12] = RTL8_4_ETHERTYPE >> 8;
					skb->data[13] = RTL8_4_ETHERTYPE & 0xff;
					skb->data[14] = RTL8_4_PROTOCOL;
					skb->data[15] = 0;
					skb->data[16] = 0;
					skb->data[17] = 0;
					skb->data[18] = 0;
					skb->data[19] = p->rx_last_spa;
					len += RTL8_4_TAG_LEN;
					skb->protocol = eth_type_trans(skb, p->ndev);
					if ((p->ndev->features & NETIF_F_RXCSUM) &&
					    (((opts4 & RD_IPV4) &&
					      (opts5 & (RD_L3CS_OK | RD_L4CS_OK)) ==
					      (RD_L3CS_OK | RD_L4CS_OK)) ||
					     ((opts4 & RD_IPV6) &&
					      (opts5 & RD_L4CS_OK)))) {
						skb->ip_summed = CHECKSUM_UNNECESSARY;
						p->rx_csum_good++;
					} else {
						p->rx_csum_none++;
					}
					p->ndev->stats.rx_packets++;
					p->ndev->stats.rx_bytes += len;
					p->rx_ring_packets[r]++;
					napi_gro_receive(napi, skb);
				} else {
					p->ndev->stats.rx_errors++;
					dev_kfree_skb_any(skb);
				}
				p->rx_skb[r][h] = NULL;
			}
			/*
			 * (Re)arm this slot. skb==NULL here means either we just
			 * consumed a packet or a previous refill failed; either way
			 * retry the allocation. On failure stop and retry next poll --
			 * never advance past an unarmed slot (that would desync
			 * rx_head from the hw and later deref a NULL skb).
			 */
			if (rtl_alloc_rx_buf(p, r, h)) {
				p->ndev->stats.rx_dropped++;
				break;
			}
			p->rx_head[r] = (h + 1) % rtl_rx_ring_size(r);
			done++;
		}
	}

	if (done < budget) {
		bool rearm = napi_complete_done(napi, done);

		if (p->irq_mode && !rearm) {
			/*
			 * The core polls again after gro_flush_timeout, so more
			 * frames arrive per poll. Keep the sources masked.
			 */
			mod_timer(&p->poll_timer,
				  jiffies + msecs_to_jiffies(RTL_SAFETY_MS));
		} else if (p->irq_mode) {
			/*
			 * Re-arm the NIC sources masked by the ISR. The safety
			 * timer below still runs, so a lost interrupt costs one
			 * extra second of latency rather than a stalled ring.
			 */
			rtl_wr(p, CPUIIMR, II_NAPI_SOURCES);
			mod_timer(&p->poll_timer,
				  jiffies + msecs_to_jiffies(RTL_SAFETY_MS));
		} else {
			mod_timer(&p->poll_timer,
				  jiffies + msecs_to_jiffies(RTL_POLL_MS));
		}
	} else {
		p->napi_budget_exhausted++;
	}
	return done;
}

/*
 * Switch-core interrupt (CPU IP4). Ack what is pending, mask the NIC sources
 * that NAPI owns, and let rtl_rx_poll() re-arm them when it drains the rings.
 */
static irqreturn_t rtl_isr(int irq, void *dev_id)
{
	struct rtl_eth *p = dev_id;
	u32 status = rtl_rd(p, CPUIISR);

	if (!status)
		return IRQ_NONE;

	rtl_wr(p, CPUIISR, status);	/* write-1-to-clear */
	rtl_wr(p, CPUIIMR, 0);
	napi_schedule(&p->napi);
	return IRQ_HANDLED;
}

/*
 * Silence the switch core at both the NIC mask and the ictl, and wait for any
 * in-flight handler. Must run before the rings are torn down, or a late
 * interrupt schedules NAPI against freed state.
 */
static void rtl_irq_mask(struct rtl_eth *p)
{
	if (!p->irq_mode)
		return;

	writel(readl(p->sysreg + ICTL_GIMR) & ~ICTL_GIMR_SW_IE,
	       p->sysreg + ICTL_GIMR);
	rtl_wr(p, CPUIIMR, 0);
	p->irq_mode = false;
	synchronize_irq(p->irq);
}

static void rtl_poll_timer(struct timer_list *t)
{
	struct rtl_eth *p = timer_container_of(p, t, poll_timer);

	napi_schedule(&p->napi);
}

static netdev_tx_t rtl_start_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct rtl_eth *p = netdev_priv(ndev);
	unsigned int idx, next, len;
	u16 port_mask = 0;
	u32 tx_opts1 = 0, tx_opts3 = 0;
	struct rtl_desc *d;
	dma_addr_t dma;

	if (!p->dma_on) {	/* engine runtime-gated off: drop, never poke ring */
		dev_kfree_skb_any(skb);
		ndev->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}

	/* Return BUSY before changing the skb. One TX queue, NAPI reaps. */
	spin_lock(&p->tx_lock);
	if ((p->tx_head + 1) % RTL_RING_SIZE == p->tx_tail) {
		p->tx_stops++;
		netif_stop_queue(ndev);
		spin_unlock(&p->tx_lock);
		return NETDEV_TX_BUSY;
	}
	spin_unlock(&p->tx_lock);

	/*
	 * DSA supplies an RTL8_4 tag containing the destination user-port mask.
	 * The vendor RTL8197F+RTL8367R path instead uses the swNic descriptor
	 * port mask and lets P0GMIICR TX CPU-tag hardware emit the native 4-byte
	 * wire tag. Preserve DSA's port selection, but remove its software tag
	 * before handing the frame to DMA.
	 */
	if (likely(skb->len >= ETH_HLEN + RTL8_4_TAG_LEN &&
		   skb->data[12] == (RTL8_4_ETHERTYPE >> 8) &&
		   skb->data[13] == (RTL8_4_ETHERTYPE & 0xff) &&
		   skb->data[14] == RTL8_4_PROTOCOL)) {
		port_mask = ((u16)skb->data[18] << 8) | skb->data[19];
		port_mask &= RTL8_4_RX_MASK;
		if (!port_mask) {
			dev_kfree_skb_any(skb);
			ndev->stats.tx_dropped++;
			return NETDEV_TX_OK;
		}

		memmove(skb->data + RTL8_4_TAG_LEN, skb->data, 2 * ETH_ALEN);
		skb_pull(skb, RTL8_4_TAG_LEN);
	} else {
		dev_kfree_skb_any(skb);
		ndev->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}

	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		unsigned int l3 = ETH_HLEN;
		u16 proto = 0;

		if (skb->len >= ETH_HLEN)
			proto = ((u16)skb->data[12] << 8) | skb->data[13];
		if ((proto == ETH_P_8021Q || proto == ETH_P_8021AD) &&
		    skb->len >= ETH_HLEN + VLAN_HLEN) {
			proto = ((u16)skb->data[16] << 8) | skb->data[17];
			l3 += VLAN_HLEN;
		}
		if (proto == ETH_P_IP && skb->len >= l3 + sizeof(struct iphdr) &&
		    (skb->data[l3 + 9] == IPPROTO_TCP ||
		     skb->data[l3 + 9] == IPPROTO_UDP)) {
			tx_opts1 = (skb->data[l3 + 9] == IPPROTO_TCP ?
				    TD_TYPE_TCP : TD_TYPE_UDP) << TD_TYPE_SH;
			tx_opts3 = TD_L3CS | TD_L4CS | TD_IPV4 | TD_IPV4_FIRST;
			p->tx_csum_good++;
		} else if (proto == ETH_P_IPV6) {
			tx_opts1 = TD_TYPE_IPV6 << TD_TYPE_SH;
			tx_opts3 = TD_L4CS | TD_IPV6;
			p->tx_csum_good++;
		} else {
			if (skb_checksum_help(skb)) {
				dev_kfree_skb_any(skb);
				ndev->stats.tx_dropped++;
				return NETDEV_TX_OK;
			}
			p->tx_csum_help++;
		}
	}

	len = skb->len;
	if (len < 60)
		len = 64;		/* min frame; hw pads */
	else
		len += 4;		/* + CRC */

	dma = dma_map_single(p->dev, skb->data, skb->len, DMA_TO_DEVICE);
	if (dma_mapping_error(p->dev, dma)) {
		dev_kfree_skb_any(skb);
		ndev->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}

	spin_lock(&p->tx_lock);
	idx = p->tx_head;
	next = (idx + 1) % RTL_RING_SIZE;

	d = &p->tx_ring[idx];
	p->tx_skb[idx] = skb;
	p->tx_buf_dma[idx] = dma;

	d->addr = (u32)dma;
	d->opts2 = (len & TD_PHLEN_MASK) << TD_MLEN_SH;
	d->opts3 = tx_opts3;
	d->opts4 = (u32)port_mask << 24;
	d->opts5 = 0;
	d->opts1 = (idx == RTL_RING_SIZE - 1 ? D_WRAP : 0) | D_FS | D_LS |
		   tx_opts1 | ((len & TD_PHLEN_MASK) << TD_PHLEN_SH);
	wmb();			/* fields visible before OWN handover */
	d->opts1 |= D_OWN;
	p->tx_head = next;
	spin_unlock(&p->tx_lock);

	rtl_wr(p, CPUICR, rtl_rd(p, CPUICR) | TXFD);	/* kick */

	ndev->stats.tx_packets++;
	ndev->stats.tx_bytes += len - ETH_FCS_LEN;
	return NETDEV_TX_OK;
}

static void rtl_dma_enable(struct rtl_eth *p);

/*
 * read-only diagnostic: dump the on-SoC switch port-config / GMIICR block + key
 * SYS/strap regs, to trace whether the bootloader configures port5(RGMII)/ext
 * ports and whether OpenWrt init later clears them. Called at the earliest
 * initcall (bootloader state) and around eth probe / rtl_open.
 */
static void rtl_regdump(const char *when, void __iomem *sw, void __iomem *sys)
{
	int i;

	pr_info("### a2004 regdump [%s] ###\n", when);
	for (i = 0x4104; i <= 0x4124; i += 4)
		pr_info("###  swcore %04x = 0x%08x%s\n", i, readl(sw + i),
			i == 0x4118 ? "  PCRP5(port5/MII)" :
			i == 0x411c ? "  PCRP6(extPort0/RGMII)" :
			i == 0x4120 ? "  PCRP7(extPort1/CPU)" : "");
	pr_info("###  P0GMIICR(414c)=0x%08x P5GMIICR(4150)=0x%08x MAC_CFG(4000)=0x%08x CVIDR(4200)=0x%08x\n",
		readl(sw + 0x414c), readl(sw + 0x4150),
		readl(sw + 0x4000), readl(sw + 0x4200));
	pr_info("###  SYS STRAP(0008)=0x%08x SYS0850=0x%08x CLK_MANAGE(0010)=0x%08x\n",
		readl(sys + 0x0008), readl(sys + 0x0850), readl(sys + 0x0010));
}

static int __init rtl_early_regdump(void)
{
	void __iomem *sw = ioremap(0x1b800000, 0x8000);
	void __iomem *sys = ioremap(0x18000000, 0x4000);

	if (sw && sys)
		rtl_regdump("EARLY-initcall (bootloader/pre-driver state)", sw, sys);
	if (sw)
		iounmap(sw);
	if (sys)
		iounmap(sys);
	return 0;
}
early_initcall(rtl_early_regdump);

static void rtl_apply_a(struct rtl_eth *p);
static void rtl_apply_fwd(struct rtl_eth *p);

static int rtl_open(struct net_device *ndev)
{
	struct rtl_eth *p = netdev_priv(ndev);

	rtl_regdump("OPEN-start (before clk/dma)", p->swcore, p->sysreg);
	napi_enable(&p->napi);

	/*
	 * Enable the switch/NIC core clock (bit 11 of CLK_MANAGE) -- idempotent;
	 * the bootloader already left it on because it uses the switch + external
	 * RTL8367 for its own LAN recovery.
	 *
	 * Deliberately DO NOT reset or reconfigure the on-SoC switch here: the
	 * bootloader has already set it up to bridge the CPU port <-> the RGMII
	 * port that the external RTL8367 sits behind, which is exactly the path
	 * DSA needs. Our old SW_RESET_FULL + GPHY-oriented rtl_switch_init tore
	 * that bridge down (frames reached the RTL8367 but never the CPU NIC).
	 */
	writel(readl(p->sysreg + CLK_MANAGE) | CLK_MANAGE_SWITCH,
	       p->sysreg + CLK_MANAGE);
	mdelay(10);

	rtl_apply_a(p);
	rtl_apply_fwd(p);

	netdev_info(ndev, "up: CVIDR=0x%08x FWD=0x%08x MSC=0x%08x\n",
		    readl(p->swcore + SW_CVIDR),
		    readl(p->swcore + SW_FRAME_FWD_CFG),
		    readl(p->swcore + SW_MODULE_SW_CONTROL));

	timer_setup(&p->poll_timer, rtl_poll_timer, 0);
	/* As the DSA conduit we must actually move frames: start the CPU-NIC
	 * DMA engine now (it is stable). RX/TX rings + poll timer come up here;
	 * the switch (on-SoC) bridges the CPU port to the RGMII port that the
	 * external RTL8367 (managed by the rtl8365mb DSA driver) sits behind. */
	rtl_dma_enable(p);
	if (!p->dma_on) {
		napi_disable(&p->napi);
		return -ENOMEM;
	}
	netif_start_queue(ndev);
	rtl_regdump("OPEN-end (after clk/dma)", p->swcore, p->sysreg);
	return 0;
}

static void rtl_hwnat_off(struct rtl_eth *p);

static int rtl_stop(struct net_device *ndev)
{
	struct rtl_eth *p = netdev_priv(ndev);

	netif_stop_queue(ndev);
	mutex_lock(&p->tbl_lock);
	rtl_hwnat_off(p);
	mutex_unlock(&p->tbl_lock);
	p->dma_on = false;
	rtl_irq_mask(p);
	timer_shutdown_sync(&p->poll_timer);
	napi_disable(&p->napi);
	rtl_wr(p, CPUICR, rtl_rd(p, CPUICR) & ~(TXCMD | RXCMD));
	rtl_free_rings(p);
	return 0;
}

static int rtl_hwnat_prepare(struct rtl_eth *p);
static int rtl_hwnat_replace(struct rtl_eth *p, unsigned long cookie,
			     const struct rtl_ft_rule *rule);
static int rtl_hwnat_destroy(struct rtl_eth *p, unsigned long cookie);
static int rtl_hwnat_stats(struct rtl_eth *p, struct flow_cls_offload *cls);

static LIST_HEAD(rtl_ft_block_cb_list);

static int rtl_ft_dsa_port(struct net_device *dev, struct net_device *conduit)
{
	struct dsa_port *dp;

	dp = dsa_port_from_netdev(dev);
	if (IS_ERR(dp) || dsa_port_to_conduit(dp) != conduit || dp->index >= RTL_NPORTS)
		return -EOPNOTSUPP;

	return dp->index;
}

static __be32 rtl_ft_local_addr(struct net_device *dev)
{
	struct in_ifaddr *ifa;
	struct in_device *in_dev;
	__be32 addr = 0;

	rcu_read_lock();
	dev = netdev_master_upper_dev_get_rcu(dev) ?: dev;
	in_dev = __in_dev_get_rcu(dev);
	if (in_dev)
		in_dev_for_each_ifa_rcu(ifa, in_dev) {
			addr = ifa->ifa_local;
			break;
		}
	rcu_read_unlock();
	return addr;
}

static int rtl_ft_mangle_ports(const struct flow_action_entry *act,
			       struct rtl_ft_rule *data)
{
	u32 val = ntohl(act->mangle.val);

	switch (act->mangle.offset) {
	case 0:
		if (act->mangle.mask == ~htonl(0xffff))
			data->dst_port = cpu_to_be16(val);
		else if (act->mangle.mask == ~htonl(0xffff0000))
			data->src_port = cpu_to_be16(val >> 16);
		else
			return -EOPNOTSUPP;
		break;
	case 2:
		if (act->mangle.mask != ~htonl(0xffff))
			return -EOPNOTSUPP;
		data->dst_port = cpu_to_be16(val);
		break;
	default:
		return -EOPNOTSUPP;
	}

	return 0;
}

static int rtl_ft_mangle_ipv4(const struct flow_action_entry *act,
			      struct rtl_ft_rule *data)
{
	__be32 *dest;

	switch (act->mangle.offset) {
	case offsetof(struct iphdr, saddr):
		dest = &data->src_addr;
		break;
	case offsetof(struct iphdr, daddr):
		dest = &data->dst_addr;
		break;
	default:
		return -EOPNOTSUPP;
	}
	memcpy(dest, &act->mangle.val, sizeof(*dest));
	return 0;
}

static int rtl_ft_mangle_eth(const struct flow_action_entry *act,
			     struct ethhdr *eth)
{
	void *dest = (u8 *)eth + act->mangle.offset;
	const void *src = &act->mangle.val;

	if (act->mangle.offset > 8)
		return -EOPNOTSUPP;
	if (act->mangle.mask == 0xffff) {
		src += 2;
		dest += 2;
	}
	memcpy(dest, src, act->mangle.mask ? 2 : 4);
	return 0;
}

static int rtl_ft_parse(struct rtl_eth *p, struct flow_cls_offload *cls,
			struct rtl_ft_rule *data)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(cls);
	struct flow_action_entry *act;
	struct flow_match_control control;
	struct flow_match_ipv4_addrs addrs;
	struct flow_match_basic basic;
	struct flow_match_ports ports;
	struct flow_match_meta meta;
	struct net_device *dev;
	int i, err;

	data->egress_port = RTL_NPORTS;

	if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_META) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CONTROL) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV4_ADDRS) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS))
		return -EOPNOTSUPP;

	flow_rule_match_control(rule, &control);
	if (control.key->addr_type != FLOW_DISSECTOR_KEY_IPV4_ADDRS ||
	    flow_rule_has_control_flags(control.mask->flags, cls->common.extack))
		return -EOPNOTSUPP;

	flow_rule_match_basic(rule, &basic);
	if (basic.key->ip_proto != IPPROTO_TCP &&
	    basic.key->ip_proto != IPPROTO_UDP)
		return -EOPNOTSUPP;
	data->ip_proto = basic.key->ip_proto;

	flow_rule_match_meta(rule, &meta);
	dev = __dev_get_by_index(&init_net, meta.key->ingress_ifindex);
	if (!dev)
		return -ENODEV;
	err = rtl_ft_dsa_port(dev, p->ndev);
	if (err < 0)
		return err;
	data->ingress_port = err;
	data->ingress_local_addr = rtl_ft_local_addr(dev);

	flow_rule_match_ipv4_addrs(rule, &addrs);
	data->orig_src_addr = data->src_addr = addrs.key->src;
	data->orig_dst_addr = data->dst_addr = addrs.key->dst;
	flow_rule_match_ports(rule, &ports);
	data->orig_src_port = data->src_port = ports.key->src;
	data->orig_dst_port = data->dst_port = ports.key->dst;

	flow_action_for_each(i, act, &rule->action) {
		switch (act->id) {
		case FLOW_ACTION_MANGLE:
			switch (act->mangle.htype) {
			case FLOW_ACT_MANGLE_HDR_TYPE_ETH:
				err = rtl_ft_mangle_eth(act, &data->eth);
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_IP4:
				err = rtl_ft_mangle_ipv4(act, data);
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_TCP:
				if (data->ip_proto != IPPROTO_TCP)
					return -EOPNOTSUPP;
				err = rtl_ft_mangle_ports(act, data);
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_UDP:
				if (data->ip_proto != IPPROTO_UDP)
					return -EOPNOTSUPP;
				err = rtl_ft_mangle_ports(act, data);
				break;
			default:
				err = -EOPNOTSUPP;
			}
			if (err)
				return err;
			break;
		case FLOW_ACTION_REDIRECT:
			err = rtl_ft_dsa_port(act->dev, p->ndev);
			if (err < 0)
				return err;
			data->egress_port = err;
			break;
		case FLOW_ACTION_CSUM:
			break;
		default:
			return -EOPNOTSUPP;
		}
	}

	if (data->egress_port >= RTL_NPORTS ||
	    !is_valid_ether_addr(data->eth.h_source) ||
	    !is_valid_ether_addr(data->eth.h_dest))
		return -EINVAL;

	return 0;
}

static int rtl_setup_ft_cb(enum tc_setup_type type, void *type_data,
			   void *cb_priv)
{
	struct net_device *ndev = cb_priv;
	struct rtl_eth *p = netdev_priv(ndev);
	struct flow_cls_offload *cls = type_data;

	if (type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;

	switch (cls->command) {
	case FLOW_CLS_REPLACE:
	{
		struct rtl_ft_rule rule = {};
		int err;

		p->ft_replace++;
		err = rtl_ft_parse(p, cls, &rule);
		if (err) {
			p->ft_rejected++;
			return err;
		}
		p->ft_parsed++;
		return rtl_hwnat_replace(p, cls->cookie, &rule);
	}
	case FLOW_CLS_DESTROY:
		p->ft_destroy++;
		return rtl_hwnat_destroy(p, cls->cookie);
	case FLOW_CLS_STATS:
		p->ft_stats++;
		return rtl_hwnat_stats(p, cls);
	default:
		return -EOPNOTSUPP;
	}
}

static int rtl_setup_tc(struct net_device *ndev, enum tc_setup_type type,
			void *type_data)
{
	struct rtl_eth *p = netdev_priv(ndev);
	struct flow_block_offload *f = type_data;
	struct flow_block_cb *block_cb;

	if (type != TC_SETUP_FT)
		return -EOPNOTSUPP;
	if (f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	f->driver_block_list = &rtl_ft_block_cb_list;
	switch (f->command) {
	case FLOW_BLOCK_BIND:
		block_cb = flow_block_cb_lookup(f->block, rtl_setup_ft_cb, ndev);
		if (block_cb) {
			flow_block_cb_incref(block_cb);
		} else {
			block_cb = flow_block_cb_alloc(rtl_setup_ft_cb, ndev, ndev,
						     NULL);
			if (IS_ERR(block_cb))
				return PTR_ERR(block_cb);
			flow_block_cb_incref(block_cb);
			flow_block_cb_add(block_cb, f);
			list_add_tail(&block_cb->driver_list,
				      &rtl_ft_block_cb_list);
		}
		p->ft_binds++;
		return 0;
	case FLOW_BLOCK_UNBIND:
		block_cb = flow_block_cb_lookup(f->block, rtl_setup_ft_cb, ndev);
		if (!block_cb)
			return -ENOENT;
		if (!flow_block_cb_decref(block_cb)) {
			flow_block_cb_remove(block_cb, f);
			list_del(&block_cb->driver_list);
		}
		p->ft_unbinds++;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static const struct net_device_ops rtl_netdev_ops = {
	.ndo_open = rtl_open,
	.ndo_stop = rtl_stop,
	.ndo_start_xmit = rtl_start_xmit,
	.ndo_setup_tc = rtl_setup_tc,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
};

static void rtl_dma_enable(struct rtl_eth *p)
{
	if (p->dma_on)
		return;

	/*
	 * RTL8197F splits NIC Tx/Rx over two Lexra buses when CPUICR1 bit 0 is
	 * set.  The vendor SDK enables the LX2 clock and arbiter before setting
	 * that bit; without them Rx works but Tx descriptors never complete.
	 */
	writel(readl(p->sysreg + CLK_MANAGE) |
	       CLK_MANAGE_LX2_CLK | CLK_MANAGE_LX2_ARB,
	       p->sysreg + CLK_MANAGE);
	writel(readl(p->swcore + SW_MAC_CTRL1) |
	       SW_CMAC_CLK_SEL | SW_CMAC_LATPKT_EN,
	       p->swcore + SW_MAC_CTRL1);

	if (rtl_init_rings(p)) {
		netdev_err(p->ndev, "DMA enable: ring alloc failed\n");
		return;
	}
	rtl_wr(p, CPUICR1, rtl_rd(p, CPUICR1) |
	       CPUICR1_TXRX_DIV_LX | CPUICR1_LITTLE_ENDIAN |
	       CPUICR1_TSO_ID | CPUICR1_NEW_DESC);
	rtl_wr(p, CPUICR, CPUICR_ENABLE);
	/*
	 * Updating CPUICR's burst-size field resets RTL8197F HiFifoMark to
	 * 0x57.  Match rtl865x_start() by restoring both marks afterwards.
	 */
	rtl_wr(p, DMA_CR0, (rtl_rd(p, DMA_CR0) & ~0xffffu) | 0xa0a0);
	/* start normal TX/RX in the switch core (SIRR TRXRDY). */
	writel(readl(p->swcore + SW_SIRR) | SIRR_TRXRDY, p->swcore + SW_SIRR);
	p->dma_on = true;

	/*
	 * Bring up interrupt-driven RX only once the rings are armed. The ictl
	 * source stays masked until the NIC's own mask is programmed, so a
	 * status bit left over from the bootloader cannot storm us on IP4.
	 */
	if (p->irq >= 0) {
		u32 irr1;

		rtl_wr(p, CPUIISR, rtl_rd(p, CPUIISR));
		rtl_wr(p, CPUIIMR, II_NAPI_SOURCES);

		irr1 = readl(p->sysreg + ICTL_IRR1);
		irr1 = (irr1 & ~ICTL_IRR1_SRC15_MASK) | ICTL_IRR1_SRC15_IP;
		writel(irr1, p->sysreg + ICTL_IRR1);
		writel(readl(p->sysreg + ICTL_GIMR) | ICTL_GIMR_SW_IE,
		       p->sysreg + ICTL_GIMR);
		p->irq_mode = true;
	}
	mod_timer(&p->poll_timer, jiffies + msecs_to_jiffies(p->irq_mode ?
							     RTL_SAFETY_MS :
							     RTL_POLL_MS));
	netdev_info(p->ndev,
		    "DMA ENABLED (%s): CPUICR=0x%08x rxbase=0x%08x txbase=0x%08x\n",
		    p->irq_mode ? "irq" : "polled",
		    rtl_rd(p, CPUICR), rtl_rd(p, CPURPDCR(0)),
		    rtl_rd(p, CPUTPDCR(0)));
}
static void rtl_apply_a(struct rtl_eth *p)
{
	void __iomem *sw = p->swcore, *sys = p->sysreg;
	u32 v;

	pr_info("### applyA BEFORE MACCR(4000)=0x%08x MACCR1(4058)=0x%08x PITCR(4100)=0x%08x PCRP0(4104)=0x%08x P0GMIICR(414c)=0x%08x SYS850=0x%08x\n",
		readl(sw + 0x4000), readl(sw + 0x4058), readl(sw + 0x4100),
		readl(sw + 0x4104), readl(sw + 0x414c), readl(sys + 0x850));

	/* 1. PCRP0 force-link 1000full (two-step RMW) */
	v = readl(sw + 0x4104); writel((v & 0x83ffdff6) | 0x14002009, sw + 0x4104);
	v = readl(sw + 0x4104); writel((v & 0xfd03ffff) | 0x02940000, sw + 0x4104);
	/* Boot monitor sets bits 4:0 to 0x15. Preserve its RGMII timing. */
	/* 3. Match the vendor RTL8197F+RTL8367R path: translate between the
	 * RTL8367 native 4-byte CPU tag and swNic descriptor port metadata.
	 */
	v = readl(sw + SW_P0GMIICR);
	writel(v | P0GMIICR_CPU_TAG | P0GMIICR_TX_CPU_TAG,
	       sw + SW_P0GMIICR);
	/* 4. MACCR1 PORT0_ROUTER_MODE (bit0) */
	v = readl(sw + 0x4058); writel(v | 0x1, sw + 0x4058);
	/* 5. PITCR Port0 external interface GMII/MII/RGMII (bit0) */
	v = readl(sw + 0x4100); writel(v | 0x1, sw + 0x4100);
	/* 6. MACCR bit12 (idempotent) */
	v = readl(sw + 0x4000); writel(v | 0x1000, sw + 0x4000);
	/* 7. P0GMIICR Conf_done (bit6) -- LAST, after all port0 config */
	v = readl(sw + 0x414c); writel(v | 0x40, sw + 0x414c);

	pr_info("### applyA AFTER  MACCR(4000)=0x%08x MACCR1(4058)=0x%08x PITCR(4100)=0x%08x PCRP0(4104)=0x%08x P0GMIICR(414c)=0x%08x SYS850=0x%08x\n",
		readl(sw + 0x4000), readl(sw + 0x4058), readl(sw + 0x4100),
		readl(sw + 0x4104), readl(sw + 0x414c), readl(sys + 0x850));
}

/* indirect ASIC table access (SWTAA=0x4d08 addr, data 0x4d20+, SWTACR=0x4d00
 * cmd; CMD_FORCE|ACTION_START=0x09 to write, 0x01 to read; poll ACTION_DONE=bit0;
 * SWTCR0=0x4418 STOP_TLU=bit18 held during programming). */
static int rtl_tbl_wait(void __iomem *sw)
{
	int i;

	for (i = 0; i < 2000 && (readl(sw + SW_TBL_ACC_CONTROL) & SW_TBL_ACTION); i++)
		udelay(1);

	return (readl(sw + SW_TBL_ACC_CONTROL) & SW_TBL_ACTION) ? -ETIMEDOUT : 0;
}

static int rtl_tbl_wr(void __iomem *sw, u32 swtaa, const u32 *d, int n)
{
	int i;

	for (i = 0; i < n; i++)
		writel(d[i], sw + SW_TBL_ACC_DATA(i));
	writel(swtaa, sw + SW_TBL_ACC_ADDRESS);
	writel(0x09, sw + SW_TBL_ACC_CONTROL);

	return rtl_tbl_wait(sw);
}

static int rtl_tbl_rd(void __iomem *tbl, u32 swtaa, u32 *d, int n)
{
	int i;
	for (i = 0; i < n; i++)
		d[i] = readl(tbl + (swtaa & 0xfffff) + i * 4);

	return 0;
}

static int rtl_tlu_stop(void __iomem *sw, u32 *saved)
{
	int i;

	*saved = readl(sw + SW_TABLE_CONTROL_0);
	writel(*saved | SW_TLU_STOP, sw + SW_TABLE_CONTROL_0);
	for (i = 0; i < 2000 &&
	     !(readl(sw + SW_TABLE_CONTROL_0) & SW_TLU_STOPPED); i++)
		udelay(1);

	return (readl(sw + SW_TABLE_CONTROL_0) & SW_TLU_STOPPED) ? 0 : -ETIMEDOUT;
}

static void rtl_tlu_start(void __iomem *sw, u32 saved)
{
	writel(saved, sw + SW_TABLE_CONTROL_0);
}

static void rtl_pack_netif(u32 *entry, u16 vid, const u8 *mac, bool route)
{
	u32 mac47_19, mac18_0;
	u16 mtu = 1536;

	memset(entry, 0, sizeof(u32) * 8);
	mac47_19 = ((u32)mac[0] << 21) | ((u32)mac[1] << 13) |
		    ((u32)mac[2] << 5) | ((u32)mac[3] >> 3);
	mac18_0 = ((u32)(mac[3] & 7) << 16) | ((u32)mac[4] << 8) | mac[5];
	entry[0] = 1 | ((u32)vid << 1) | (mac18_0 << 13);
	entry[1] = (mac47_19 & 0x1fffffff) | (route ? BIT(29) : 0);
	entry[2] = BIT(31);
	entry[3] = 3 | ((u32)mtu << 2) | ((u32)mtu << 17);
}

static void rtl_apply_fwd(struct rtl_eth *p)
{
	void __iomem *sw = p->swcore;
	const u8 *mac = p->ndev->dev_addr;
	u32 vlan[5] = { 0 }, netif[8] = { 0 };
	u32 swtcr0;
	void __iomem *tbl;
	u16 mtu = 1536;
	int err;

	/* member=BIT0|BIT8 (0x101), egressUntag=(BIT0|BIT8)<<9 (0x20200) */
	vlan[0] = 0x00020301;

	/* netif idx0: valid, vid=1, MAC=eth0, enHWRoute=0. */
	rtl_pack_netif(netif, 1, mac, false);

	/* STOP_TLU and WAIT for STOP_TLU_READY (bit19) before the first table access
	 * -- this was the bug: without the wait the first (VLAN) write was dropped. */
	mutex_lock(&p->tbl_lock);
	err = rtl_tlu_stop(sw, &swtcr0);
	if (err)
		goto out_unlock;
	err = rtl_tbl_wr(sw, RTL_TBL_ADDR(RTL_TBL_VLAN, 1), vlan, 3);
	if (!err)
		err = rtl_tbl_wr(sw, RTL_TBL_ADDR(RTL_TBL_NETIF, 0), netif, 5);
	rtl_tlu_start(sw, swtcr0);
out_unlock:
	mutex_unlock(&p->tbl_lock);
	if (err) {
		dev_err(p->dev, "applyFwd table access failed: %d\n", err);
		return;
	}

	/* Port0 PVID=1 (PVCR0 bits[11:0], port0 even) */
	writel((readl(sw + 0x4a08) & ~0xfffu) | 1u, sw + 0x4a08);
	/* Match the proven SDK-style ingress state: no per-port VLAN ingress
	 * filtering, and send multicast/broadcast traffic to the CPU path. */
	writel(0, sw + SW_VLAN_CONTROL_0);
	writel(readl(sw + SW_FRAME_FWD_CFG) | SW_MULTICAST_TO_CPU,
	       sw + SW_FRAME_FWD_CFG);

	/* ---- readback: tables are memory-mapped at SWTABLE 0x1b000000 (direct read) ---- */
	pr_info("### applyFwd MAC=%pM mtu=%u\n", mac, mtu);
	pr_info("### applyFwd WROTE vlan0=0x%08x netif=[0x%08x 0x%08x 0x%08x 0x%08x]\n",
		vlan[0], netif[0], netif[1], netif[2], netif[3]);
	tbl = ioremap(0x1b000000, 0x100000);
	if (tbl) {
		pr_info("### applyFwd RB VLAN vid1 w0=0x%08x (expect 0x20301)\n",
			readl(tbl + 0x60020));
		pr_info("### applyFwd RB NETIF idx0 = 0x%08x 0x%08x 0x%08x 0x%08x\n",
			readl(tbl + 0x40000), readl(tbl + 0x40004),
			readl(tbl + 0x40008), readl(tbl + 0x4000c));
		iounmap(tbl);
	}
	pr_info("### applyFwd PVCR0(4a08)=0x%08x FFCR(4428)=0x%08x SWTCR0(4418)=0x%08x PLITIMR(4420)=0x%08x\n",
		readl(sw + 0x4a08), readl(sw + 0x4428), readl(sw + 0x4418), readl(sw + 0x4420));
}

/* RTL8367RB behind the SoC. Use the DSA driver's locked register access. */
#define RTL8367_PORT_MISC(port)		(0x000e + ((port) << 5))
#define RTL8367_VLAN_EGRESS_MODE	0x0030

static struct realtek_priv *rtl_hwnat_ext(struct rtl_eth *p)
{
	struct dsa_port *cpu_dp = p->ndev->dsa_ptr;

	return cpu_dp ? cpu_dp->ds->priv : NULL;
}

static int rtl8367_vlan_access(struct realtek_priv *ext, u16 vid, u16 *data,
			       enum rtl8365mb_table_op op)
{
	return rtl8365mb_table_query(ext, RTL8365MB_TABLE_CVLAN, op, &vid,
				     0, 0, data, 2);
}

static void rtl_hwnat_ext_restore(struct rtl_eth *p)
{
	struct realtek_priv *ext = rtl_hwnat_ext(p);
	int port;

	if (!p->hwnat_ext_saved || !ext)
		return;
	mutex_lock(&ext->vlan_lock);
	rtl8367_vlan_access(ext, RTL_WAN_VID, p->hwnat_saved_ext_vlan[0],
			    RTL8365MB_TABLE_OP_WRITE);
	rtl8367_vlan_access(ext, RTL_LAN_VID, p->hwnat_saved_ext_vlan[1],
			    RTL8365MB_TABLE_OP_WRITE);
	for (port = 0; port <= RTL_WAN_PORT; port++)
		regmap_update_bits(ext->map, RTL8367_PORT_MISC(port),
				   RTL8367_VLAN_EGRESS_MODE,
				   p->hwnat_saved_ext_misc[port]);
	mutex_unlock(&ext->vlan_lock);
	p->hwnat_ext_saved = false;
}

static int rtl_hwnat_ext_prepare(struct rtl_eth *p)
{
	u16 vlan[2][2] = {
		{ 0x0848, 0x4001 }, /* VID8: CPU6 + WAN3, untag WAN3, FID1 */
		{ 0x0747, 0x4000 }, /* VID9: CPU6 + LAN0..2, untag LAN0..2 */
	};
	struct realtek_priv *ext = rtl_hwnat_ext(p);
	u16 check[2][2];
	u32 val;
	int port, err;

	if (!ext)
		return -ENODEV;
	mutex_lock(&ext->vlan_lock);
	err = rtl8367_vlan_access(ext, RTL_WAN_VID, p->hwnat_saved_ext_vlan[0],
				  RTL8365MB_TABLE_OP_READ);
	if (!err)
		err = rtl8367_vlan_access(ext, RTL_LAN_VID,
					  p->hwnat_saved_ext_vlan[1],
					  RTL8365MB_TABLE_OP_READ);
	for (port = 0; !err && port <= RTL_WAN_PORT; port++) {
		err = regmap_read(ext->map, RTL8367_PORT_MISC(port), &val);
		p->hwnat_saved_ext_misc[port] = val;
	}
	if (err)
		goto out;
	p->hwnat_ext_saved = true;

	err = rtl8367_vlan_access(ext, RTL_WAN_VID, vlan[0],
				  RTL8365MB_TABLE_OP_WRITE);
	if (!err)
		err = rtl8367_vlan_access(ext, RTL_LAN_VID, vlan[1],
					  RTL8365MB_TABLE_OP_WRITE);
	for (port = 0; !err && port <= RTL_WAN_PORT; port++)
		err = regmap_clear_bits(ext->map, RTL8367_PORT_MISC(port),
					RTL8367_VLAN_EGRESS_MODE);
	if (!err)
		err = rtl8367_vlan_access(ext, RTL_WAN_VID, check[0],
					  RTL8365MB_TABLE_OP_READ);
	if (!err)
		err = rtl8367_vlan_access(ext, RTL_LAN_VID, check[1],
					  RTL8365MB_TABLE_OP_READ);
	if (!err && memcmp(check, vlan, sizeof(check)))
		err = -EIO;
out:
	mutex_unlock(&ext->vlan_lock);
	if (err)
		rtl_hwnat_ext_restore(p);
	return err;
}

static u16 rtl_hwnat_hash(bool tcp, u32 src_addr, u16 src_port,
			  u32 dst_addr, u16 dst_port, bool verify)
{
	u8 proto = tcp | (verify ? 2 : 0);

	if (!dst_addr && !dst_port && !(proto & 2))
		return (src_addr & 0x3ff) ^ ((src_addr >> 10) & 0x3ff) ^
		       ((src_addr >> 20) & 0x3ff) ^ (src_port & 0x3ff) ^
		       (((proto & 1) << 8) | ((src_addr >> 24) & 0xc0) |
			((src_port >> 10) & 0x3f));

	return (src_port & 0x3ff) ^
	       (((src_port & 0xfc00) >> 10) | ((src_addr & 0xf) << 6)) ^
	       ((src_addr >> 4) & 0x3ff) ^ ((src_addr >> 14) & 0x3ff) ^
	       (((src_addr >> 24) & 0xff) | ((proto & 1) << 8) |
		((dst_port & 1) << 9)) ^ ((dst_port >> 1) & 0x3ff) ^
	       (((dst_port >> 11) & 0x1f) | ((dst_addr & 0x1f) << 5)) ^
	       ((dst_addr >> 5) & 0x3ff) ^ ((dst_addr >> 15) & 0x3ff) ^
	       ((dst_addr >> 25) & 0x7f);
}

static void rtl_hwnat_pack_l2(u32 *entry, const u8 *mac, u8 port, u8 fid)
{
	memset(entry, 0, sizeof(u32) * 8);
	entry[0] = ((u32)mac[1] << 24) | ((u32)mac[2] << 16) |
		   ((u32)mac[3] << 8) | mac[4];
	entry[1] = mac[0] | ((u32)BIT(port) << 8) | BIT(18) |
		   (3u << 19) | BIT(22) | ((u32)fid << 23);
}

static void rtl_hwnat_pack_cpu_route(u32 *entry, __be32 addr)
{
	memset(entry, 0, sizeof(u32) * 8);
	entry[0] = ntohl(addr);
	entry[1] = 31 | BIT(5) | (4u << 6) | BIT(9);
}

static void rtl_hwnat_pack_napt(u32 *entry, u32 int_ip, u16 int_port,
				u8 offset, u8 sel_ip, u16 sel_e,
				bool tcp, bool outbound)
{
	memset(entry, 0, sizeof(u32) * 8);
	entry[0] = int_ip;
	entry[1] = BIT(0) | BIT(1) | (30u << 2) | ((u32)offset << 8) |
		   BIT(14) | BIT(16) | ((u32)sel_ip << 17) |
		   ((u32)sel_e << 21);
	entry[2] = int_port | ((outbound ? 3u : 2u) << 16) |
		   ((u32)tcp << 19);
}

static bool rtl_hwnat_selftest(void)
{
	u32 entry[8];

	if (rtl_hwnat_hash(true, 0xc0a80164, 12345, 0x01010101,
			    443, false) != 692 ||
	    rtl_hwnat_hash(true, 0x01010101, 443, 0xcb007105,
			    40000, false) != 912 ||
	    rtl_hwnat_hash(true, 0x01010101, 443, 0, 0, true) != 238)
		return false;
	rtl_hwnat_pack_napt(entry, 0xc0a80164, 12345, 0x10, 0, 0x9c,
			      true, true);
	if (entry[0] != 0xc0a80164 || entry[1] != 0x1381507b ||
	    entry[2] != 0x000b3039)
		return false;
	rtl_hwnat_pack_cpu_route(entry, (__force __be32)0x0101a8c0);
	if (entry[0] != 0xc0a80101 || entry[1] != 0x0000033f)
		return false;
	return true;
}

static struct rtl_hwnat_saved *
rtl_hwnat_saved_find(struct rtl_eth *p, u8 type, u16 index)
{
	unsigned int i;

	for (i = 0; i < p->hwnat_saved_count; i++)
		if (p->hwnat_saved[i].used && p->hwnat_saved[i].type == type &&
		    p->hwnat_saved[i].index == index)
			return &p->hwnat_saved[i];
	return NULL;
}

/* Caller holds tbl_lock and has stopped the TLU. */
static int rtl_hwnat_base_write(struct rtl_eth *p, u8 type, u16 index,
				const u32 *entry)
{
	struct rtl_hwnat_saved *saved;
	u32 check[8];
	int err;

	saved = rtl_hwnat_saved_find(p, type, index);
	if (!saved) {
		if (p->hwnat_saved_count >= RTL_HWNAT_MAX_SAVED)
			return -ENOSPC;
		saved = &p->hwnat_saved[p->hwnat_saved_count++];
		saved->used = true;
		saved->type = type;
		saved->index = index;
		rtl_tbl_rd(p->tbl, RTL_TBL_ADDR(type, index), saved->data, 8);
	}

	err = rtl_tbl_wr(p->swcore, RTL_TBL_ADDR(type, index), entry, 8);
	if (err)
		return err;
	rtl_tbl_rd(p->tbl, RTL_TBL_ADDR(type, index), check, 8);
	return memcmp(check, entry, sizeof(check)) ? -EIO : 0;
}

static void rtl_hwnat_base_restore(struct rtl_eth *p)
{
	while (p->hwnat_saved_count) {
		struct rtl_hwnat_saved *saved =
			&p->hwnat_saved[--p->hwnat_saved_count];

		rtl_tbl_wr(p->swcore, RTL_TBL_ADDR(saved->type, saved->index),
			   saved->data, 8);
		memset(saved, 0, sizeof(*saved));
	}
}

static bool rtl_hwnat_l2_matches(const u32 *entry, const u8 *mac, u8 fid)
{
	return entry[0] == (((u32)mac[1] << 24) | ((u32)mac[2] << 16) |
			    ((u32)mac[3] << 8) | mac[4]) &&
	       (entry[1] & 0xff) == mac[0] && ((entry[1] >> 23) & 3) == fid;
}

static int rtl_hwnat_l2_add(struct rtl_eth *p, const u8 *mac, u8 port, u8 fid)
{
	static const u8 fid_hash[] = { 0x00, 0x0f, 0xf0, 0xff };
	u32 entry[8], old[8];
	u8 row = mac[0] ^ mac[1] ^ mac[2] ^ mac[3] ^ mac[4] ^ mac[5] ^
		 fid_hash[fid];
	int empty = -1, col, index, err;

	rtl_hwnat_pack_l2(entry, mac, port, fid);
	for (col = 0; col < 4; col++) {
		index = (row << 2) | col;
		rtl_tbl_rd(p->tbl, RTL_TBL_ADDR(RTL_TBL_L2, index), old, 8);
		if (rtl_hwnat_l2_matches(old, mac, fid))
			return rtl_hwnat_base_write(p, RTL_TBL_L2, index, entry) ?:
			       index;
		if (empty < 0 && !memchr_inv(old, 0, sizeof(old)))
			empty = index;
	}
	if (empty < 0)
		return -ENOSPC;
	err = rtl_hwnat_base_write(p, RTL_TBL_L2, empty, entry);
	return err ?: empty;
}

static int rtl_hwnat_base_start(struct rtl_eth *p,
				const struct rtl_ft_rule *out,
				const struct rtl_ft_rule *in)
{
	u32 netif[8], route[8] = {}, next_hop[8] = {}, extip[8] = {};
	u32 swtcr0, lan_net;
	int gateway, err;

	lan_net = ntohl(out->orig_src_addr) & 0xffffff00;
	if (!out->ingress_local_addr)
		return -EADDRNOTAVAIL;
	if (p->hwnat_active)
		return p->hwnat_lan_net == lan_net &&
		       p->hwnat_lan_ip == out->ingress_local_addr &&
		       p->hwnat_ext_ip == out->src_addr &&
		       ether_addr_equal(p->hwnat_wan_mac, out->eth.h_source) &&
		       ether_addr_equal(p->hwnat_gateway_mac, out->eth.h_dest) &&
		       ether_addr_equal(p->hwnat_lan_mac, in->eth.h_source) ? 0 :
		       -EOPNOTSUPP;

	err = rtl_hwnat_prepare(p);
	if (err)
		return err;
	err = rtl_tlu_stop(p->swcore, &swtcr0);
	if (err)
		return err;

	p->hwnat_saved_count = 0;
	p->hwnat_saved_swtcr0 = swtcr0;
	p->hwnat_saved_swtcr1 = readl(p->swcore + SW_TABLE_CONTROL_1);
	p->hwnat_saved_cscr = readl(p->swcore + SW_CHECKSUM_CONTROL);
	p->hwnat_saved_pvcr[0] = readl(p->swcore + SW_PORT_VLAN_CONTROL_0);
	p->hwnat_saved_pvcr[1] = readl(p->swcore + SW_PORT_VLAN_CONTROL_0 + 4);
	p->hwnat_saved_pvcr[2] = readl(p->swcore + SW_PORT_VLAN_CONTROL_0 + 8);
	p->hwnat_saved_pvcr[3] = readl(p->swcore + SW_PORT_VLAN_CONTROL_0 + 16);
	gateway = rtl_hwnat_l2_add(p, out->eth.h_dest, RTL_WAN_PORT, 1);
	if (gateway < 0) {
		err = gateway;
		goto rollback;
	}

	rtl_pack_netif(netif, RTL_LAN_VID, in->eth.h_source, true);
	err = rtl_hwnat_base_write(p, RTL_TBL_NETIF, 0, netif);
	if (err)
		goto rollback;
	rtl_pack_netif(netif, RTL_WAN_VID, out->eth.h_source, true);
	err = rtl_hwnat_base_write(p, RTL_TBL_NETIF, 1, netif);
	if (err)
		goto rollback;

	/* Routing entries are priority ordered, longest prefix first. Keep the
	 * router's own LAN address on the CPU before accelerating the subnet. */
	rtl_hwnat_pack_cpu_route(route, out->ingress_local_addr);
	err = rtl_hwnat_base_write(p, RTL_TBL_ROUTE, 0, route);
	if (err)
		goto rollback;
	memset(route, 0, sizeof(route));
	route[0] = lan_net;
	route[1] = 23 | BIT(5) | (2u << 6) | BIT(9) | (31u << 20);
	err = rtl_hwnat_base_write(p, RTL_TBL_ROUTE, 1, route);
	if (err)
		goto rollback;
	memset(route, 0, sizeof(route));
	route[1] = BIT(5) | (5u << 6);
	err = rtl_hwnat_base_write(p, RTL_TBL_ROUTE, 7, route);
	if (err)
		goto rollback;

	next_hop[0] = (1u << 5) | ((u32)gateway << 11);
	err = rtl_hwnat_base_write(p, RTL_TBL_NEXTHOP, 0, next_hop);
	if (!err)
		err = rtl_hwnat_base_write(p, RTL_TBL_NEXTHOP, 1, next_hop);
	if (err)
		goto rollback;

	extip[1] = ntohl(out->src_addr);
	extip[2] = BIT(0);
	err = rtl_hwnat_base_write(p, RTL_TBL_EXTIP, 0, extip);
	if (err)
		goto rollback;

	writel((p->hwnat_saved_swtcr1 | SW_ENHANCED_HASH1) &
	       ~SW_L4_4WAY_HASH, p->swcore + SW_TABLE_CONTROL_1);
	writel(p->hwnat_saved_cscr | SW_L3_CHECKSUM_RECALC |
	       SW_L4_CHECKSUM_RECALC, p->swcore + SW_CHECKSUM_CONTROL);
	p->hwnat_lan_net = lan_net;
	p->hwnat_lan_ip = out->ingress_local_addr;
	p->hwnat_ext_ip = out->src_addr;
	ether_addr_copy(p->hwnat_wan_mac, out->eth.h_source);
	ether_addr_copy(p->hwnat_gateway_mac, out->eth.h_dest);
	ether_addr_copy(p->hwnat_lan_mac, in->eth.h_source);
	writel((p->hwnat_saved_pvcr[0] & ~0x0fff0fffu) |
	       RTL_LAN_VID | (RTL_LAN_VID << 16),
	       p->swcore + SW_PORT_VLAN_CONTROL_0);
	writel((p->hwnat_saved_pvcr[1] & ~0x0fff0fffu) |
	       RTL_LAN_VID | (RTL_WAN_VID << 16),
	       p->swcore + SW_PORT_VLAN_CONTROL_0 + 4);
	writel((p->hwnat_saved_pvcr[3] & ~0xfffu) | RTL_LAN_VID,
	       p->swcore + SW_PORT_VLAN_CONTROL_0 + 16);
	p->hwnat_active = true;
	rtl_tlu_start(p->swcore,
		      swtcr0 & ~(SW_LAN_DECISION_MASK << SW_LAN_DECISION_SH));
	return 0;

rollback:
	rtl_hwnat_base_restore(p);
	writel(p->hwnat_saved_swtcr1, p->swcore + SW_TABLE_CONTROL_1);
	writel(p->hwnat_saved_cscr, p->swcore + SW_CHECKSUM_CONTROL);
	writel(p->hwnat_saved_pvcr[0], p->swcore + SW_PORT_VLAN_CONTROL_0);
	writel(p->hwnat_saved_pvcr[1], p->swcore + SW_PORT_VLAN_CONTROL_0 + 4);
	writel(p->hwnat_saved_pvcr[2], p->swcore + SW_PORT_VLAN_CONTROL_0 + 8);
	writel(p->hwnat_saved_pvcr[3], p->swcore + SW_PORT_VLAN_CONTROL_0 + 16);
	rtl_tlu_start(p->swcore, swtcr0);
	return err;
}

/* Caller holds tbl_lock and has stopped the TLU. */
static u32 rtl_hwnat_base_stop(struct rtl_eth *p)
{
	writel(readl(p->swcore + SW_MODULE_SW_CONTROL) &
	       ~(SW_L3_ENGINE_ENABLE | SW_L4_ENGINE_ENABLE),
	       p->swcore + SW_MODULE_SW_CONTROL);
	rtl_hwnat_base_restore(p);
	writel(p->hwnat_saved_swtcr1, p->swcore + SW_TABLE_CONTROL_1);
	writel(p->hwnat_saved_cscr, p->swcore + SW_CHECKSUM_CONTROL);
	writel(p->hwnat_saved_pvcr[0], p->swcore + SW_PORT_VLAN_CONTROL_0);
	writel(p->hwnat_saved_pvcr[1], p->swcore + SW_PORT_VLAN_CONTROL_0 + 4);
	writel(p->hwnat_saved_pvcr[2], p->swcore + SW_PORT_VLAN_CONTROL_0 + 8);
	writel(p->hwnat_saved_pvcr[3], p->swcore + SW_PORT_VLAN_CONTROL_0 + 16);
	p->hwnat_active = false;
	p->hwnat_flow_count = 0;
	return p->hwnat_saved_swtcr0;
}

static bool rtl_hwnat_is_outbound(const struct rtl_ft_rule *r)
{
	return r->ingress_port < RTL_WAN_PORT &&
	       r->egress_port == RTL_WAN_PORT &&
	       (r->orig_src_addr != r->src_addr ||
		r->orig_src_port != r->src_port) &&
	       r->orig_dst_addr == r->dst_addr &&
	       r->orig_dst_port == r->dst_port;
}

static bool rtl_hwnat_is_reply(const struct rtl_ft_rule *r)
{
	return r->ingress_port == RTL_WAN_PORT &&
	       r->egress_port < RTL_WAN_PORT &&
	       r->orig_src_addr == r->src_addr &&
	       r->orig_src_port == r->src_port &&
	       (r->orig_dst_addr != r->dst_addr ||
		r->orig_dst_port != r->dst_port);
}

static bool rtl_hwnat_pair(const struct rtl_ft_rule *out,
			   const struct rtl_ft_rule *in)
{
	return out->ip_proto == in->ip_proto &&
	       out->orig_dst_addr == in->orig_src_addr &&
	       out->orig_dst_port == in->orig_src_port &&
	       out->src_addr == in->orig_dst_addr &&
	       out->src_port == in->orig_dst_port &&
	       out->orig_src_addr == in->dst_addr &&
	       out->orig_src_port == in->dst_port &&
	       out->orig_dst_addr == in->src_addr &&
	       out->orig_dst_port == in->src_port;
}

static int rtl_hwnat_flow_install(struct rtl_eth *p, unsigned long out_cookie,
				  unsigned long in_cookie,
				  const struct rtl_ft_rule *out,
				  const struct rtl_ft_rule *in)
{
	struct rtl_hwnat_flow *flow = NULL;
	u32 out_entry[8], in_entry[8], check[8], arp[8] = {}, swtcr0;
	u32 int_ip = ntohl(out->orig_src_addr);
	u32 rem_ip = ntohl(out->orig_dst_addr);
	u32 ext_ip = ntohl(out->src_addr);
	u16 int_port = ntohs(out->orig_src_port);
	u16 rem_port = ntohs(out->orig_dst_port);
	u16 ext_port = ntohs(out->src_port);
	bool tcp = out->ip_proto == IPPROTO_TCP;
	u16 out_index, in_index, verify;
	unsigned int i, arp_index;
	bool wrote_out = false, wrote_in = false;
	int client, err;

	if (!int_port || !rem_port || !ext_port)
		return -EOPNOTSUPP;
	for (i = 0; i < RTL_HWNAT_MAX_FLOWS; i++)
		if (!p->hwnat_flow[i].used) {
			flow = &p->hwnat_flow[i];
			break;
		}
	if (!flow)
		return -ENOSPC;

	err = rtl_hwnat_base_start(p, out, in);
	if (err)
		return err;
	out_index = rtl_hwnat_hash(tcp, int_ip, int_port, rem_ip, rem_port,
				     false);
	in_index = rtl_hwnat_hash(tcp, rem_ip, rem_port, ext_ip, ext_port,
				    false);
	verify = rtl_hwnat_hash(tcp, rem_ip, rem_port, 0, 0, true);
	if (out_index == in_index) {
		err = -EADDRINUSE;
		goto stop_empty_base;
	}

	err = rtl_tlu_stop(p->swcore, &swtcr0);
	if (err)
		goto stop_empty_base;
	client = rtl_hwnat_l2_add(p, in->eth.h_dest, in->egress_port, 0);
	if (client < 0) {
		err = client;
		goto out_start;
	}
	arp_index = ntohl(out->orig_src_addr) & 0xff;
	arp[0] = BIT(0) | ((u32)client << 1) | (31u << 11);
	err = rtl_hwnat_base_write(p, RTL_TBL_ARP, arp_index, arp);
	if (err)
		goto out_start;

	rtl_tbl_rd(p->tbl, RTL_TBL_ADDR(RTL_TBL_NAPT, out_index),
		   flow->saved_out, 8);
	rtl_tbl_rd(p->tbl, RTL_TBL_ADDR(RTL_TBL_NAPT, in_index),
		   flow->saved_in, 8);
	if (memchr_inv(flow->saved_out, 0, sizeof(flow->saved_out)) ||
	    memchr_inv(flow->saved_in, 0, sizeof(flow->saved_in))) {
		err = -EADDRINUSE;
		goto out_start;
	}
	rtl_hwnat_pack_napt(out_entry, int_ip, int_port, ext_port >> 10, 0,
			      ext_port & 0x3ff, tcp, true);
	rtl_hwnat_pack_napt(in_entry, int_ip, int_port, ext_port & 0x3f,
			      (ext_port & 0x3ff) >> 6, verify, tcp, false);
	err = rtl_tbl_wr(p->swcore, RTL_TBL_ADDR(RTL_TBL_NAPT, out_index),
			 out_entry, 8);
	if (err)
		goto out_start;
	wrote_out = true;
	err = rtl_tbl_wr(p->swcore, RTL_TBL_ADDR(RTL_TBL_NAPT, in_index),
			 in_entry, 8);
	if (err)
		goto rollback;
	wrote_in = true;
	rtl_tbl_rd(p->tbl, RTL_TBL_ADDR(RTL_TBL_NAPT, out_index), check, 8);
	if (memcmp(check, out_entry, sizeof(check))) {
		err = -EIO;
		goto rollback;
	}
	rtl_tbl_rd(p->tbl, RTL_TBL_ADDR(RTL_TBL_NAPT, in_index), check, 8);
	if (memcmp(check, in_entry, sizeof(check))) {
		err = -EIO;
		goto rollback;
	}

	flow->used = true;
	flow->cookie[0] = out_cookie;
	flow->cookie[1] = in_cookie;
	flow->out_index = out_index;
	flow->in_index = in_index;
	p->hwnat_flow_count++;
	writel(readl(p->swcore + SW_MODULE_SW_CONTROL) |
	       SW_L2_ENGINE_ENABLE | SW_L3_ENGINE_ENABLE | SW_L4_ENGINE_ENABLE,
	       p->swcore + SW_MODULE_SW_CONTROL);
	rtl_tlu_start(p->swcore, swtcr0);
	return 0;

rollback:
	if (wrote_in)
		rtl_tbl_wr(p->swcore, RTL_TBL_ADDR(RTL_TBL_NAPT, in_index),
			   flow->saved_in, 8);
	if (wrote_out)
		rtl_tbl_wr(p->swcore, RTL_TBL_ADDR(RTL_TBL_NAPT, out_index),
			   flow->saved_out, 8);
out_start:
	if (!p->hwnat_flow_count)
		swtcr0 = rtl_hwnat_base_stop(p);
	rtl_tlu_start(p->swcore, swtcr0);
	return err;

stop_empty_base:
	if (!p->hwnat_flow_count && p->hwnat_active &&
	    !rtl_tlu_stop(p->swcore, &swtcr0)) {
		swtcr0 = rtl_hwnat_base_stop(p);
		rtl_tlu_start(p->swcore, swtcr0);
	}
	return err;
}

static int rtl_hwnat_replace(struct rtl_eth *p, unsigned long cookie,
			     const struct rtl_ft_rule *rule)
{
	struct rtl_hwnat_pending *free = NULL;
	unsigned int i;
	int err = -EOPNOTSUPP;

	mutex_lock(&p->tbl_lock);
	for (i = 0; i < RTL_HWNAT_MAX_PENDING; i++) {
		struct rtl_hwnat_pending *pending = &p->hwnat_pending[i];

		if (pending->used && time_after(jiffies, pending->expires))
			pending->used = false;
		if (!pending->used && !free)
			free = pending;
	}

	if (rtl_hwnat_is_outbound(rule)) {
		if (!free) {
			err = -ENOSPC;
			goto out;
		}
		free->used = true;
		free->cookie = cookie;
		free->expires = jiffies + RTL_HWNAT_PENDING_TTL;
		free->rule = *rule;
		goto out;
	}
	if (!rtl_hwnat_is_reply(rule))
		goto out;

	for (i = 0; i < RTL_HWNAT_MAX_PENDING; i++) {
		struct rtl_hwnat_pending *pending = &p->hwnat_pending[i];

		if (!pending->used || !rtl_hwnat_pair(&pending->rule, rule))
			continue;
		err = rtl_hwnat_flow_install(p, pending->cookie, cookie,
					      &pending->rule, rule);
		pending->used = false;
		break;
	}
out:
	mutex_unlock(&p->tbl_lock);
	return err;
}

static int rtl_hwnat_destroy(struct rtl_eth *p, unsigned long cookie)
{
	u32 swtcr0;
	unsigned int i;
	int ret = -EOPNOTSUPP;

	mutex_lock(&p->tbl_lock);
	for (i = 0; i < RTL_HWNAT_MAX_PENDING; i++)
		if (p->hwnat_pending[i].used &&
		    p->hwnat_pending[i].cookie == cookie) {
			p->hwnat_pending[i].used = false;
			ret = 0;
		}
	for (i = 0; i < RTL_HWNAT_MAX_FLOWS; i++) {
		struct rtl_hwnat_flow *flow = &p->hwnat_flow[i];

		if (!flow->used || (flow->cookie[0] != cookie &&
				   flow->cookie[1] != cookie))
			continue;
		if (rtl_tlu_stop(p->swcore, &swtcr0)) {
			ret = -ETIMEDOUT;
			break;
		}
		rtl_tbl_wr(p->swcore, RTL_TBL_ADDR(RTL_TBL_NAPT,
						     flow->out_index),
			   flow->saved_out, 8);
		rtl_tbl_wr(p->swcore, RTL_TBL_ADDR(RTL_TBL_NAPT,
						     flow->in_index),
			   flow->saved_in, 8);
		flow->used = false;
		p->hwnat_flow_count--;
		if (!p->hwnat_flow_count)
			swtcr0 = rtl_hwnat_base_stop(p);
		rtl_tlu_start(p->swcore, swtcr0);
		ret = 0;
		break;
	}
	mutex_unlock(&p->tbl_lock);
	return ret;
}

static int rtl_hwnat_stats(struct rtl_eth *p, struct flow_cls_offload *cls)
{
	u32 entry[8];
	unsigned int i;
	int ret = -EOPNOTSUPP;

	mutex_lock(&p->tbl_lock);
	for (i = 0; i < RTL_HWNAT_MAX_FLOWS; i++) {
		struct rtl_hwnat_flow *flow = &p->hwnat_flow[i];

		if (!flow->used || (flow->cookie[0] != cls->cookie &&
				   flow->cookie[1] != cls->cookie))
			continue;
		rtl_tbl_rd(p->tbl, RTL_TBL_ADDR(RTL_TBL_NAPT, flow->out_index),
			   entry, 8);
		if ((entry[1] & BIT(0)) && ((entry[1] >> 2) & 0x3f))
			flow_stats_update(&cls->stats, 0, 0, 0, jiffies,
					  FLOW_ACTION_HW_STATS_DELAYED);
		ret = 0;
		break;
	}
	mutex_unlock(&p->tbl_lock);
	return ret;
}

static int rtl_hwnat_prepare(struct rtl_eth *p)
{
	static const u32 vlan[2][8] = {
		{ 0x00060308 }, /* WAN: logical port3, untag on internal port0, FID1 */
		{ 0x00020f07 }, /* LAN: logical ports0..2 + CPU extension, FID0 */
	};
	u32 netif[8], check[8], swtcr0;
	int err;

	if (p->hwnat_prepared)
		return 0;

	/* Preparation is deliberately inert: enHWRoute and L3/L4 stay off. */
	rtl_pack_netif(netif, RTL_WAN_VID, p->ndev->dev_addr, false);
	err = rtl_hwnat_ext_prepare(p);
	if (err)
		return err;
	err = rtl_tlu_stop(p->swcore, &swtcr0);
	if (err)
		goto out_ext;
	err = rtl_tbl_rd(p->tbl, RTL_TBL_ADDR(RTL_TBL_VLAN, RTL_WAN_VID),
			 p->hwnat_saved_vlan[0], 8);
	if (!err)
		err = rtl_tbl_rd(p->tbl,
				 RTL_TBL_ADDR(RTL_TBL_VLAN, RTL_LAN_VID),
				 p->hwnat_saved_vlan[1], 8);
	if (!err)
		err = rtl_tbl_rd(p->tbl, RTL_TBL_ADDR(RTL_TBL_NETIF, 1),
				 p->hwnat_saved_netif, 8);
	if (!err)
		err = rtl_tbl_wr(p->swcore,
				 RTL_TBL_ADDR(RTL_TBL_VLAN, RTL_WAN_VID), vlan[0], 8);
	if (!err)
		err = rtl_tbl_wr(p->swcore,
				 RTL_TBL_ADDR(RTL_TBL_VLAN, RTL_LAN_VID), vlan[1], 8);
	if (!err)
		err = rtl_tbl_wr(p->swcore, RTL_TBL_ADDR(RTL_TBL_NETIF, 1),
				 netif, 8);
	if (!err)
		err = rtl_tbl_rd(p->tbl,
				 RTL_TBL_ADDR(RTL_TBL_VLAN, RTL_WAN_VID), check, 8);
	if (!err && memcmp(check, vlan[0], sizeof(check)))
		err = -EIO;
	if (!err)
		err = rtl_tbl_rd(p->tbl,
				 RTL_TBL_ADDR(RTL_TBL_VLAN, RTL_LAN_VID), check, 8);
	if (!err && memcmp(check, vlan[1], sizeof(check)))
		err = -EIO;
	if (!err)
		err = rtl_tbl_rd(p->tbl, RTL_TBL_ADDR(RTL_TBL_NETIF, 1),
				 check, 8);
	if (!err && memcmp(check, netif, sizeof(check)))
		err = -EIO;
	if (err) {
		rtl_tbl_wr(p->swcore, RTL_TBL_ADDR(RTL_TBL_VLAN, RTL_WAN_VID),
			   p->hwnat_saved_vlan[0], 8);
		rtl_tbl_wr(p->swcore, RTL_TBL_ADDR(RTL_TBL_VLAN, RTL_LAN_VID),
			   p->hwnat_saved_vlan[1], 8);
		rtl_tbl_wr(p->swcore, RTL_TBL_ADDR(RTL_TBL_NETIF, 1),
			   p->hwnat_saved_netif, 8);
	} else {
		p->hwnat_prepared = true;
	}
	rtl_tlu_start(p->swcore, swtcr0);
out_ext:
	if (err)
		rtl_hwnat_ext_restore(p);
	return err;
}

static void rtl_hwnat_off(struct rtl_eth *p)
{
	u32 swtcr0;
	unsigned int i;

	writel(readl(p->swcore + SW_MODULE_SW_CONTROL) &
	       ~(SW_L3_ENGINE_ENABLE | SW_L4_ENGINE_ENABLE),
	       p->swcore + SW_MODULE_SW_CONTROL);
	if ((!p->hwnat_prepared && !p->hwnat_active) ||
	    rtl_tlu_stop(p->swcore, &swtcr0))
		return;
	for (i = 0; i < RTL_HWNAT_MAX_FLOWS; i++) {
		struct rtl_hwnat_flow *flow = &p->hwnat_flow[i];

		if (!flow->used)
			continue;
		rtl_tbl_wr(p->swcore, RTL_TBL_ADDR(RTL_TBL_NAPT,
						     flow->out_index),
			   flow->saved_out, 8);
		rtl_tbl_wr(p->swcore, RTL_TBL_ADDR(RTL_TBL_NAPT,
						     flow->in_index),
			   flow->saved_in, 8);
		memset(flow, 0, sizeof(*flow));
	}
	if (p->hwnat_active)
		swtcr0 = rtl_hwnat_base_stop(p);
	rtl_tbl_wr(p->swcore, RTL_TBL_ADDR(RTL_TBL_VLAN, RTL_WAN_VID),
		   p->hwnat_saved_vlan[0], 8);
	rtl_tbl_wr(p->swcore, RTL_TBL_ADDR(RTL_TBL_VLAN, RTL_LAN_VID),
		   p->hwnat_saved_vlan[1], 8);
	rtl_tbl_wr(p->swcore, RTL_TBL_ADDR(RTL_TBL_NETIF, 1),
		   p->hwnat_saved_netif, 8);
	rtl_tlu_start(p->swcore, swtcr0);
	rtl_hwnat_ext_restore(p);
	p->hwnat_prepared = false;
	memset(p->hwnat_pending, 0, sizeof(p->hwnat_pending));
}

static ssize_t hwnat_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct net_device *ndev = dev_get_drvdata(dev);
	struct rtl_eth *p = netdev_priv(ndev);
	u32 mscr = readl(p->swcore + SW_MODULE_SW_CONTROL);

	return sysfs_emit(buf,
			  "prepared=%u active=%u flows=%u l2=%u l3=%u l4=%u replace=%lu parsed=%lu rejected=%lu destroy=%lu binds=%lu\n",
			  p->hwnat_prepared, p->hwnat_active,
			  p->hwnat_flow_count, !!(mscr & SW_L2_ENGINE_ENABLE),
			  !!(mscr & SW_L3_ENGINE_ENABLE),
			  !!(mscr & SW_L4_ENGINE_ENABLE), p->ft_replace,
			  p->ft_parsed, p->ft_rejected, p->ft_destroy,
			  p->ft_binds);
}

static ssize_t hwnat_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t len)
{
	struct net_device *ndev = dev_get_drvdata(dev);
	struct rtl_eth *p = netdev_priv(ndev);
	int err = 0;

	mutex_lock(&p->tbl_lock);
	if (sysfs_streq(buf, "prepare"))
		err = rtl_hwnat_prepare(p);
	else if (sysfs_streq(buf, "off"))
		rtl_hwnat_off(p);
	else
		err = -EINVAL;
	mutex_unlock(&p->tbl_lock);

	return err ?: len;
}
static DEVICE_ATTR_RW(hwnat);

static int rtl_eth_probe(struct platform_device *pdev)
{
	struct net_device *ndev;
	struct rtl_eth *p;
	int ret;
	unsigned int i;

	ndev = devm_alloc_etherdev(&pdev->dev, sizeof(*p));
	if (!ndev)
		return -ENOMEM;

	SET_NETDEV_DEV(ndev, &pdev->dev);
	platform_set_drvdata(pdev, ndev);

	p = netdev_priv(ndev);
	p->ndev = ndev;
	p->dev = &pdev->dev;
	/* the zeroed priv would read as IRQ 0; stay polled until one is claimed */
	p->irq = -1;
	spin_lock_init(&p->tx_lock);
	mutex_init(&p->tbl_lock);
	p->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(p->base))
		return PTR_ERR(p->base);

	/* Fixed SoC blocks needed to start the engine: the system register
	 * block (switch/NIC core clock gate) and the switch core (SIRR). */
	p->sysreg = devm_ioremap(&pdev->dev, SYSREG_BASE_PHYS, SYSREG_SIZE);
	p->swcore = devm_ioremap(&pdev->dev, SWCORE_BASE_PHYS, SWCORE_SIZE);
	p->tbl = devm_ioremap(&pdev->dev, 0x1b000000, 0x100000);
	if (!p->sysreg || !p->swcore || !p->tbl)
		return -ENOMEM;

	rtl_regdump("ETH-PROBE (before any eth switch access)", p->swcore, p->sysreg);

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	for (i = 0; i < NUM_RX_RING; i++) {
		p->rx_ring[i] = dmam_alloc_coherent(&pdev->dev,
					 rtl_rx_ring_size(i) * sizeof(struct rtl_desc),
					 &p->rx_ring_dma[i], GFP_KERNEL);
		if (!p->rx_ring[i])
			return -ENOMEM;
	}
	p->tx_ring = dmam_alloc_coherent(&pdev->dev,
					 RTL_RING_SIZE * sizeof(struct rtl_desc),
					 &p->tx_ring_dma, GFP_KERNEL);
	if (!p->tx_ring)
		return -ENOMEM;
	p->tx_ring1 = dmam_alloc_coherent(&pdev->dev,
					  RTL_TX_RING1_SIZE * sizeof(struct rtl_desc),
					  &p->tx_ring1_dma, GFP_KERNEL);
	if (!p->tx_ring1)
		return -ENOMEM;

	ret = of_get_ethdev_address(pdev->dev.of_node, ndev);
	if (ret == -EPROBE_DEFER)
		return ret;
	if (ret)
		eth_hw_addr_random(ndev);

	ndev->netdev_ops = &rtl_netdev_ops;
	/*
	 * Received checksums are verified by the NIC. On transmit only IPv4 is
	 * offloaded: on the AC10U the checksum inserted for TCP over IPv6 is
	 * wrong and the peer drops every segment (tested 2026-12-30).
	 */
	if (rtl_hwnat_selftest()) {
		ndev->hw_features |= NETIF_F_HW_TC;
		ndev->features |= NETIF_F_HW_TC;
	} else {
		dev_warn(&pdev->dev, "hardware NAT self-test failed, not offered\n");
	}
	ndev->hw_features |= NETIF_F_RXCSUM | NETIF_F_IP_CSUM;
	ndev->features |= NETIF_F_RXCSUM | NETIF_F_IP_CSUM;
	ndev->vlan_features |= NETIF_F_RXCSUM | NETIF_F_IP_CSUM;
	/* Allow the extra headroom DSA needs for its CPU tag (rtl8365mb uses an
	 * 8-byte RTL8_4 tag): as the DSA conduit we must accept MTU 1508. The
	 * RX buffers already hold it. */
	ndev->max_mtu = RTL_BUF_SIZE - ETH_HLEN - ETH_FCS_LEN;
	/* Default batching, adjustable in /sys/class/net/<dev>/ */
	ndev->gro_flush_timeout = RTL_BATCH_NS;
	ndev->napi_defer_hard_irqs = 1;
	netif_napi_add(ndev, &p->napi, rtl_rx_poll);
	/* Poll in a kernel thread: on this single core softirq polling left no
	 * time for programs under load, and the watchdog reset the router. */
	netif_threaded_enable(ndev);

	/*
	 * The switch core is wired straight to a CPU IP (see the ictl comment
	 * near ICTL_GIMR), so this is a plain cpuintc interrupt. Claim it here
	 * but leave it masked at the ictl until rtl_dma_enable() arms the rings;
	 * if the DT carries no interrupt we fall back to the old polled timer.
	 */
	p->irq = platform_get_irq_optional(pdev, 0);
	if (p->irq >= 0) {
		ret = devm_request_irq(&pdev->dev, p->irq, rtl_isr, 0,
				       dev_name(&pdev->dev), p);
		if (ret) {
			dev_warn(&pdev->dev,
				 "IRQ %d unavailable (%d), falling back to polling\n",
				 p->irq, ret);
			p->irq = -1;
		}
	}

	ret = devm_register_netdev(&pdev->dev, ndev);
	if (ret)
		return ret;
	device_create_file(&pdev->dev, &dev_attr_hwnat);

	dev_info(&pdev->dev, "Realtek RTL8197F CPU NIC at %pR (%s)\n",
		 platform_get_resource(pdev, IORESOURCE_MEM, 0),
		 p->irq >= 0 ? "irq" : "polled");
	return 0;
}

static const struct of_device_id rtl_eth_of_match[] = {
	{ .compatible = "realtek,rtl8197f-eth" },
	{ }
};
MODULE_DEVICE_TABLE(of, rtl_eth_of_match);

static struct platform_driver rtl_eth_driver = {
	.probe = rtl_eth_probe,
	.driver = {
		.name = "rtl8197f-eth",
		.of_match_table = rtl_eth_of_match,
	},
};
module_platform_driver(rtl_eth_driver);

MODULE_DESCRIPTION("Realtek RTL8197F CPU NIC (swNic) driver");
MODULE_LICENSE("GPL");
