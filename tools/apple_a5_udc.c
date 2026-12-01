/* $NetBSD$ */

/*-
 * Apple A5 (S5L8940X) DWC2 device controller and CDC-ECM network
 * function.
 *
 * NetBSD's imported dwctwo(4) driver is host-only.  This file is the
 * missing peripheral side: it drives the A5 DWC2 block in device mode,
 * answers standard and CDC control requests, and exposes one Ethernet
 * interface over the two bulk endpoints.  The PHY is left in the state
 * iBoot configured for the USB boot; the K93 ADT's device tune values
 * are documented in docs/netbsd-a5-boot-payload.md.
 *
 * This is deliberately a small, self-contained function rather than a
 * general USB gadget stack.  It supports one configuration with:
 *
 *   EP0  control
 *   EP1  interrupt IN (CDC notifications, currently NAK)
 *   EP2  bulk OUT
 *   EP3  bulk IN
 *
 * No DMA is used.  Frames are copied through the DWC2 FIFOs, which is
 * slow but removes the cache-coherency and descriptor-ring work from
 * the first bring-up.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/device.h>
#include <sys/kernel.h>
#include <sys/kmem.h>
#include <sys/mbuf.h>
#include <sys/mutex.h>
#include <sys/socket.h>
#include <sys/systm.h>

#include <net/bpf.h>
#include <net/if.h>
#include <net/if_ether.h>

#include <dev/cons.h>
#include <dev/fdt/fdtvar.h>
#include <dev/usb/usb.h>
#include <dev/usb/usbdi.h>

#define	A5_DWC2_SIZE		0x10000
#define	A5_DWC2_MAX_FRAME	(ETHER_MAX_LEN + ETHER_VLAN_ENCAP_LEN)
#define	A5_DWC2_RX_MAX		2048
#define	A5_DWC2_EP0_MPS		64
#define	A5_DWC2_BULK_MPS	512
#define	A5_DWC2_ACM_MPS		64
#define	A5_ACM_RX_MAX		256

/* A5 PMGR USB power-state gates and OTG PHY (inside arm-io 0x30000000). */
#define	A5_PMGR_PA		0x3f100000
#define	A5_PMGR_SIZE		0x2000
#define	A5_PMGR_USB_AUX0	0x1080
#define	A5_PMGR_USB_OTG		0x1084
#define	A5_PMGR_USB_AUX1	0x1098
#define	A5_PMGR_GATE_ON		0x0000000fU
#define	A5_OTGPHY_PA		0x36000000
#define	A5_OTGPHY_SIZE		0x1000
#define	A5_OPHYPWR		0x00
#define	A5_OPHYCLK		0x04
#define	A5_ORSTCON		0x08
#define	A5_OPHYUNK1		0x1c
#define	A5_OPHYUNK2		0x44
#define	A5_OPHYUNK4		0x60
#define	A5_OPHYPWR_ON		0x6U
#define	A5_OPHYCLK_24MHZ	0x1U
#define	A5_ORSTCON_SWRESET	(1U << 0)

/* Global registers. */
#define	DWC2_GOTGCTL		0x000
#define	DWC2_GUSBCFG		0x00c
#define	DWC2_GRSTCTL		0x010
#define	DWC2_GINTSTS		0x014
#define	DWC2_GINTMSK		0x018
#define	DWC2_GRXSTSP		0x020
#define	DWC2_GRXFSIZ		0x024
#define	DWC2_GNPTXFSIZ		0x028
#define	DWC2_GAHBCFG		0x008
#define	DWC2_GSNPSID		0x040
#define	DWC2_DCFG		0x800
#define	DWC2_DCTL		0x804
#define	DWC2_DSTS		0x808
#define	DWC2_DIEPMSK		0x810
#define	DWC2_DOEPMSK		0x814
#define	DWC2_DAINT		0x818
#define	DWC2_DAINTMSK		0x81c
#define	DWC2_DVBUSDIS		0x828
#define	DWC2_DVBUSPULSE	0x82c
#define	DWC2_DIEPTXF(n)		(0x104 + ((n) - 1) * 4)

#define	DWC2_DIEPCTL(n)		(0x900 + ((n) * 0x20))
#define	DWC2_DIEPINT(n)		(0x908 + ((n) * 0x20))
#define	DWC2_DIEPTSIZ(n)		(0x910 + ((n) * 0x20))
#define	DWC2_DIEPDMA(n)		(0x914 + ((n) * 0x20))
#define	DWC2_DTXFSTS(n)		(0x918 + ((n) * 0x20))
#define	DWC2_DOEPCTL(n)		(0xb00 + ((n) * 0x20))
#define	DWC2_DOEPINT(n)		(0xb08 + ((n) * 0x20))
#define	DWC2_DOEPTSIZ(n)		(0xb10 + ((n) * 0x20))
#define	DWC2_DOEPDMA(n)		(0xb14 + ((n) * 0x20))
#define	DWC2_PCGCTL		0xe00
#define	DWC2_FIFO(n)		(0x1000 + ((n) * 0x1000))

/* GUSBCFG. */
#define	GUSBCFG_FORCEDEVMODE	(1U << 30)
#define	GUSBCFG_FORCEHSTMODE	(1U << 29)
#define	GUSBCFG_USBTRDTIM_MASK	(0xfU << 10)
#define	GUSBCFG_USBTRDTIM(v)	((v) << 10)
#define	GUSBCFG_PHYSEL		(1U << 6)
#define	GUSBCFG_ULPI_UTMI_SEL	(1U << 4)
#define	GUSBCFG_PHYIF16		(1U << 3)
#define	GUSBCFG_TOUTCAL_MASK	0x7U

/* GRSTCTL. */
#define	GRSTCTL_CSFTRST		(1U << 0)
#define	GRSTCTL_RXFFLSH		(1U << 4)
#define	GRSTCTL_TXFFLSH		(1U << 5)
#define	GRSTCTL_TXFNUM(v)	((v) << 6)
#define	GRSTCTL_AHBIDLE		(1U << 31)

/* GAHBCFG. */
#define	GAHBCFG_GLBL_INTR_EN	(1U << 0)
#define	GAHBCFG_DMA_EN		(1U << 5)

/* GINTSTS. */
#define	GINTSTS_CURMODE_HOST	(1U << 0)
#define	GINTSTS_WKUPINT		(1U << 31)
#define	GINTSTS_USBSUSP		(1U << 11)
#define	GINTSTS_ERLYSUSP		(1U << 10)
#define	GINTSTS_ENUMDONE		(1U << 13)
#define	GINTSTS_USBRST		(1U << 12)
#define	GINTSTS_RXFLVL		(1U << 4)
#define	GINTSTS_IEPINT		(1U << 18)
#define	GINTSTS_OEPINT		(1U << 19)
#define	GINTSTS_GOUTNAKEFF	(1U << 7)
#define	GINTSTS_SOF		(1U << 3)
#define	GINTSTS_MODEMIS		(1U << 1)

/* DCFG / DCTL / DSTS. */
#define	DCFG_DEVADDR_MASK	(0x7fU << 4)
#define	DCFG_DEVADDR(v)		((v) << 4)
#define	DCFG_DEVSPD_MASK	0x3U
#define	DCFG_DEVSPD_HS		0U
#define	DCFG_DEVSPD_FS		1U
#define	DCTL_PWRONPRGDONE	(1U << 11)
#define	DCTL_CGOUTNAK		(1U << 10)
#define	DCTL_SGOUTNAK		(1U << 9)
#define	DCTL_CGNPINNAK		(1U << 8)
#define	DCTL_SGNPINNAK		(1U << 7)
#define	DCTL_SFTDISCON		(1U << 1)
#define	DSTS_ENUMSPD_MASK	(0x3U << 1)
#define	DSTS_ENUMSPD_FS		(1U << 1)

/* DAINT / endpoint interrupts. */
#define	DAINT_INEP(n)		(1U << (n))
#define	DAINT_OUTEP(n)		(1U << ((n) + 16))
#define	DXEPINT_XFERCOMPL	(1U << 0)
#define	DXEPINT_EPDISBLD	(1U << 1)
#define	DXEPINT_AHBERR		(1U << 2)
#define	DXEPINT_SETUP		(1U << 3)
#define	DXEPINT_TIMEOUT		(1U << 3)
#define	DXEPINT_INTKNEPMIS	(1U << 5)
#define	DXEPINT_INTKNTXFEMP	(1U << 4)
#define	DXEPINT_INEPNAKEFF	(1U << 6)

/* Endpoint control. */
#define	DXEPCTL_EPENA		(1U << 31)
#define	DXEPCTL_EPDIS		(1U << 30)
#define	DXEPCTL_SETD0PID	(1U << 28)
#define	DXEPCTL_SNAK		(1U << 27)
#define	DXEPCTL_CNAK		(1U << 26)
#define	DXEPCTL_TXFNUM(v)	((v) << 22)
#define	DXEPCTL_STALL		(1U << 21)
#define	DXEPCTL_EPTYPE_BULK	(2U << 18)
#define	DXEPCTL_EPTYPE_INT	(3U << 18)
#define	DXEPCTL_USBACTEP	(1U << 15)
#define	DXEPCTL_MPS(v)		((v) << 0)
#define	DXEPCTL0_MPS_64		0U		/* EP0 2-bit encoding: 0 = 64 B */

/* Endpoint transfer size. */
#define	DXEPTSIZ_PKTCNT(v)	((v) << 19)
#define	DXEPTSIZ_XFERSIZE(v)	((v) << 0)
#define	DOEPTSIZ0_SUPCNT(v)	((v) << 29)

/* RX status packet status values. */
#define	GRXSTS_PKTSTS_OUTRX	2
#define	GRXSTS_PKTSTS_OUTDONE	3
#define	GRXSTS_PKTSTS_SETUPDONE	4
#define	GRXSTS_PKTSTS_SETUPRX	6

/* CDC requests. */
#define	CDC_SET_ETHERNET_MULTICAST_FILTERS	0x40
#define	CDC_SET_ETHERNET_PM_PATTERN_FILTER	0x41
#define	CDC_GET_ETHERNET_PM_PATTERN_FILTER	0x42
#define	CDC_SET_ETHERNET_PACKET_FILTER		0x43
#define	CDC_GET_ETHERNET_STATISTIC		0x44

#define	UDC_EP0_IDLE		0
#define	UDC_EP0_DATA_IN		1
#define	UDC_EP0_STATUS_IN	2
#define	UDC_EP0_STATUS_OUT	3
#define	UDC_EP0_DATA_OUT	4

/* CDC ACM class requests. */
#define	CDC_SET_LINE_CODING		0x20
#define	CDC_GET_LINE_CODING		0x21
#define	CDC_SET_CONTROL_LINE_STATE	0x22

struct apple_a5_udc_softc {
	device_t		sc_dev;
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;
	bus_size_t		sc_bsz;
	void			*sc_ih;
	int			sc_phandle;

	struct ethercom		sc_ec;
	uint8_t			sc_mac[ETHER_ADDR_LEN];
	uint8_t			*sc_tx_buf;
	uint8_t			*sc_rx_buf;
	size_t			sc_rx_len;
	bool			sc_tx_busy;
	bool			sc_tx_zlp;
	bool			sc_configured;
	uint8_t			sc_address;
	uint8_t			sc_config;
	uint8_t			sc_alt;

	bool			sc_acm_ready;
	uint8_t			sc_acm_rx[A5_ACM_RX_MAX];
	u_int			sc_acm_head;
	u_int			sc_acm_tail;
	uint8_t			sc_line_coding[7];

	uint8_t			sc_setup[8];
	bool			sc_setup_pending;
	uint8_t			sc_ep0_buf[256];
	size_t			sc_ep0_len;
	size_t			sc_ep0_off;
	size_t			sc_ep0_out_len;
	bool			sc_ep0_zlp;
	int			sc_ep0_state;

	u_int			sc_rx_packets;
	u_int			sc_tx_packets;
	u_int			sc_rx_errors;
	u_int			sc_tx_errors;
};

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "apple,s5l8940x-dwc2" },
	DEVICE_COMPAT_EOL
};

#define	RD4(sc, reg) \
	bus_space_read_4((sc)->sc_bst, (sc)->sc_bsh, (reg))
#define	WR4(sc, reg, val) \
	bus_space_write_4((sc)->sc_bst, (sc)->sc_bsh, (reg), (val))
#define	SET4(sc, reg, bits)	WR4(sc, reg, RD4(sc, reg) | (bits))
#define	CLR4(sc, reg, bits)	WR4(sc, reg, RD4(sc, reg) & ~(bits))

static void	apple_a5_udc_start(struct ifnet *);
static int	apple_a5_udc_init(struct ifnet *);
static void	apple_a5_udc_stop(struct ifnet *, int);
static int	apple_a5_udc_ioctl(struct ifnet *, u_long, void *);
static int	apple_a5_udc_intr(void *);
static void	apple_a5_udc_rx_fifo(struct apple_a5_udc_softc *);
static void	apple_a5_udc_console_install(struct apple_a5_udc_softc *);

static void
apple_a5_udc_delay(u_int us)
{

	delay(us);
}

static void
apple_a5_udc_ep0_arm_setup(struct apple_a5_udc_softc *sc)
{

	WR4(sc, DWC2_DOEPTSIZ(0),
	    DOEPTSIZ0_SUPCNT(3) | DXEPTSIZ_PKTCNT(1) |
	    DXEPTSIZ_XFERSIZE(A5_DWC2_EP0_MPS));
	SET4(sc, DWC2_DOEPCTL(0), DXEPCTL_EPENA | DXEPCTL_CNAK);
}

static void
apple_a5_udc_reset_ep0(struct apple_a5_udc_softc *sc)
{

	WR4(sc, DWC2_DIEPCTL(0), DXEPCTL0_MPS_64);
	WR4(sc, DWC2_DOEPCTL(0), DXEPCTL0_MPS_64);
	apple_a5_udc_ep0_arm_setup(sc);
	sc->sc_ep0_state = UDC_EP0_IDLE;
	sc->sc_setup_pending = false;
	sc->sc_ep0_len = 0;
	sc->sc_ep0_off = 0;
	sc->sc_ep0_out_len = 0;
	sc->sc_ep0_zlp = false;
}

static void
apple_a5_udc_ep0_tx_chunk(struct apple_a5_udc_softc *sc)
{
	const size_t remain = sc->sc_ep0_len - sc->sc_ep0_off;
	const size_t chunk = MIN(remain, A5_DWC2_EP0_MPS);
	size_t i, words;

	WR4(sc, DWC2_DIEPTSIZ(0),
	    DXEPTSIZ_PKTCNT(1) | DXEPTSIZ_XFERSIZE(chunk));
	SET4(sc, DWC2_DIEPCTL(0), DXEPCTL_EPENA | DXEPCTL_CNAK);
	words = howmany(chunk, 4);
	for (i = 0; i < words; i++) {
		uint32_t v = 0;
		const size_t n = MIN(4, chunk - i * 4);
		memcpy(&v, sc->sc_ep0_buf + sc->sc_ep0_off + i * 4, n);
		WR4(sc, DWC2_FIFO(0), v);
	}
	sc->sc_ep0_off += chunk;
}

static void	apple_a5_udc_ep0_status_in(struct apple_a5_udc_softc *);

static void
apple_a5_udc_ep0_send(struct apple_a5_udc_softc *sc, const void *data,
    size_t len, size_t req_len)
{

	if (len > req_len)
		len = req_len;
	if (len == 0) {
		apple_a5_udc_ep0_status_in(sc);
		return;
	}
	if (len > sizeof(sc->sc_ep0_buf))
		len = sizeof(sc->sc_ep0_buf);
	memmove(sc->sc_ep0_buf, data, len);
	sc->sc_ep0_len = len;
	sc->sc_ep0_off = 0;
	sc->sc_ep0_zlp = (len < req_len &&
	    (len % A5_DWC2_EP0_MPS) == 0);
	sc->sc_ep0_state = UDC_EP0_DATA_IN;

	apple_a5_udc_ep0_tx_chunk(sc);
}

static void
apple_a5_udc_ep0_status_in(struct apple_a5_udc_softc *sc)
{

	sc->sc_ep0_state = UDC_EP0_STATUS_IN;
	WR4(sc, DWC2_DIEPTSIZ(0), DXEPTSIZ_PKTCNT(1));
	SET4(sc, DWC2_DIEPCTL(0), DXEPCTL_EPENA | DXEPCTL_CNAK);
}

static void
apple_a5_udc_ep0_status_out(struct apple_a5_udc_softc *sc)
{

	sc->sc_ep0_state = UDC_EP0_STATUS_OUT;
	WR4(sc, DWC2_DOEPTSIZ(0),
	    DOEPTSIZ0_SUPCNT(1) | DXEPTSIZ_PKTCNT(1));
	SET4(sc, DWC2_DOEPCTL(0), DXEPCTL_EPENA | DXEPCTL_CNAK);
}

static void
apple_a5_udc_ep0_stall(struct apple_a5_udc_softc *sc)
{

	SET4(sc, DWC2_DIEPCTL(0), DXEPCTL_STALL);
	SET4(sc, DWC2_DOEPCTL(0), DXEPCTL_STALL);
	sc->sc_ep0_state = UDC_EP0_IDLE;
	apple_a5_udc_ep0_arm_setup(sc);
}

static int
apple_a5_udc_string(struct apple_a5_udc_softc *sc, int index, uint8_t *buf,
    size_t bufsz)
{
	static const char *strings[] = {
		NULL,
		"NetBSD",
		"A5 CDC ECM+ACM",
		"A5-UDC",
		"020000000002",	/* host-side CDC-ECM MAC (distinct from sc_mac) */
	};
	const char *s;
	size_t i, n;

	if (index == 0) {
		if (bufsz < 4)
			return 0;
		buf[0] = 4;
		buf[1] = 3;
		buf[2] = 0x09;
		buf[3] = 0x04;
		return 4;
	}
	if (index < 0 || index >= (int)__arraycount(strings))
		return -1;
	s = strings[index];
	n = strlen(s);
	if (n > (bufsz - 2) / 2)
		n = (bufsz - 2) / 2;
	buf[0] = 2 + n * 2;
	buf[1] = 3;
	for (i = 0; i < n; i++) {
		buf[2 + i * 2] = s[i];
		buf[3 + i * 2] = 0;
	}
	return 2 + n * 2;
}

/*
 * One configuration, 154 bytes, two IAD-grouped functions:
 *
 *   0/1  CDC ECM   control + data interfaces, EP1 notify, EP2/EP3 bulk
 *   2/3  CDC ACM   control + data interfaces, EP4 notify, EP5/EP6 bulk
 *
 * The ACM data endpoints carry the kernel console when a host is attached;
 * the interface is declared even when nothing is plugged in.
 */
static const uint8_t apple_a5_udc_config[] = {
	9, 2, 0x9a, 0x00, 4, 1, 0, 0x80, 0x32,
	/* CDC ECM */
	8, 0x0b, 0, 2, 0x02, 0x06, 0, 0,
	9, 4, 0, 0, 1, 0x02, 0x06, 0, 0,
	5, 0x24, 0x00, 0x10, 0x01,
	5, 0x24, 0x06, 0, 1,
	13, 0x24, 0x0f, 4, 0, 0, 0, 0,
	    0xea, 0x05, 0, 0, 0,
	7, 5, 0x81, 0x03, 0x10, 0x00, 0x10,
	9, 4, 1, 0, 0, 0x0a, 0, 0, 0,
	9, 4, 1, 1, 2, 0x0a, 0, 0, 0,
	7, 5, 0x02, 0x02, 0x00, 0x02, 0x00,
	7, 5, 0x83, 0x02, 0x00, 0x02, 0x00,
	/* CDC ACM */
	8, 0x0b, 2, 2, 0x02, 0x02, 0x01, 0,
	9, 4, 2, 0, 1, 0x02, 0x02, 0x01, 0,
	5, 0x24, 0x00, 0x10, 0x01,
	5, 0x24, 0x01, 0, 3,
	4, 0x24, 0x02, 0x02,
	5, 0x24, 0x06, 2, 3,
	7, 5, 0x84, 0x03, 0x10, 0x00, 0x10,
	9, 4, 3, 0, 2, 0x0a, 0, 0, 0,
	7, 5, 0x85, 0x02, 0x00, 0x02, 0x00,
	7, 5, 0x06, 0x02, 0x00, 0x02, 0x00,
};

CTASSERT(sizeof(apple_a5_udc_config) <=
    sizeof(((struct apple_a5_udc_softc *)0)->sc_ep0_buf));

/* Two IADs need the multifunction device class. */
static const uint8_t apple_a5_udc_device[] = {
	18, 1, 0x00, 0x02, 0xef, 0x02, 0x01, 64,
	0x25, 0x05, 0xaa, 0xa4, 0x00, 0x01,
	1, 2, 3, 1,
};

static void
apple_a5_udc_arm_acm_out(struct apple_a5_udc_softc *sc)
{

	WR4(sc, DWC2_DOEPTSIZ(6),
	    DXEPTSIZ_PKTCNT(1) | DXEPTSIZ_XFERSIZE(A5_DWC2_ACM_MPS));
	SET4(sc, DWC2_DOEPCTL(6), DXEPCTL_EPENA | DXEPCTL_CNAK);
}

static int
apple_a5_udc_flush_rxfifo(struct apple_a5_udc_softc *sc)
{
	int i;

	WR4(sc, DWC2_GRSTCTL, GRSTCTL_RXFFLSH);
	for (i = 0; i < 1000; i++) {
		if ((RD4(sc, DWC2_GRSTCTL) & GRSTCTL_RXFFLSH) == 0) {
			/* Allow >= 3 PHY clocks before accessing FIFO/registers. */
			apple_a5_udc_delay(1);
			return 0;
		}
		apple_a5_udc_delay(1);
	}
	return ETIMEDOUT;
}

static int
apple_a5_udc_flush_txfifo(struct apple_a5_udc_softc *sc, u_int fifo)
{
	int i;

	WR4(sc, DWC2_GRSTCTL, GRSTCTL_TXFNUM(fifo) | GRSTCTL_TXFFLSH);
	for (i = 0; i < 1000; i++) {
		if ((RD4(sc, DWC2_GRSTCTL) & GRSTCTL_TXFFLSH) == 0) {
			/* Allow >= 3 PHY clocks before accessing FIFO/registers. */
			apple_a5_udc_delay(1);
			return 0;
		}
		apple_a5_udc_delay(1);
	}
	return ETIMEDOUT;
}

static void
apple_a5_udc_quiesce_in_ep(struct apple_a5_udc_softc *sc, u_int ep, u_int fifo)
{
	int i;

	if ((RD4(sc, DWC2_DIEPCTL(ep)) & DXEPCTL_EPENA) != 0) {
		SET4(sc, DWC2_DIEPCTL(ep), DXEPCTL_SNAK);
		for (i = 0; i < 1000; i++) {
			if ((RD4(sc, DWC2_DIEPINT(ep)) &
			    DXEPINT_INEPNAKEFF) != 0)
				break;
			apple_a5_udc_delay(1);
		}
		SET4(sc, DWC2_DIEPCTL(ep), DXEPCTL_EPDIS | DXEPCTL_SNAK);
		for (i = 0; i < 1000; i++) {
			if ((RD4(sc, DWC2_DIEPINT(ep)) &
			    DXEPINT_EPDISBLD) != 0)
				break;
			apple_a5_udc_delay(1);
		}
	}
	apple_a5_udc_flush_txfifo(sc, fifo);
	WR4(sc, DWC2_DIEPINT(ep), 0xffffffff);
}

static void
apple_a5_udc_quiesce_out_ep(struct apple_a5_udc_softc *sc, u_int ep)
{
	bool got_nak = false;
	int i;

	if ((RD4(sc, DWC2_DOEPCTL(ep)) & DXEPCTL_EPENA) != 0) {
		SET4(sc, DWC2_DCTL, DCTL_SGOUTNAK);
		for (i = 0; i < 1000; i++) {
			if ((RD4(sc, DWC2_GINTSTS) & GINTSTS_RXFLVL) != 0)
				apple_a5_udc_rx_fifo(sc);
			if ((RD4(sc, DWC2_GINTSTS) & GINTSTS_GOUTNAKEFF) != 0) {
				got_nak = true;
				break;
			}
			apple_a5_udc_delay(1);
		}
		if (got_nak) {
			SET4(sc, DWC2_DOEPCTL(ep),
			    DXEPCTL_EPDIS | DXEPCTL_SNAK);
			for (i = 0; i < 1000; i++) {
				if ((RD4(sc, DWC2_GINTSTS) &
				    GINTSTS_RXFLVL) != 0)
					apple_a5_udc_rx_fifo(sc);
				if ((RD4(sc, DWC2_DOEPINT(ep)) &
				    DXEPINT_EPDISBLD) != 0)
					break;
				apple_a5_udc_delay(1);
			}
		}
		SET4(sc, DWC2_DCTL, DCTL_CGOUTNAK);
	}
	WR4(sc, DWC2_DOEPINT(ep), 0xffffffff);
}

static void
apple_a5_udc_configure_ecm_data(struct apple_a5_udc_softc *sc)
{

	apple_a5_udc_quiesce_out_ep(sc, 2);
	apple_a5_udc_quiesce_in_ep(sc, 3, 3);
	sc->sc_tx_busy = false;
	sc->sc_tx_zlp = false;
	sc->sc_rx_len = 0;

	if (sc->sc_alt == 0) {
		WR4(sc, DWC2_DOEPCTL(2), 0);
		WR4(sc, DWC2_DIEPCTL(3), 0);
		return;
	}

	/* EP2: bulk OUT, one 2048-byte transfer window. */
	WR4(sc, DWC2_DOEPCTL(2),
	    DXEPCTL_MPS(A5_DWC2_BULK_MPS) | DXEPCTL_EPTYPE_BULK |
	    DXEPCTL_USBACTEP | DXEPCTL_SETD0PID);
	WR4(sc, DWC2_DOEPTSIZ(2),
	    DXEPTSIZ_PKTCNT(4) | DXEPTSIZ_XFERSIZE(A5_DWC2_RX_MAX));
	SET4(sc, DWC2_DOEPCTL(2), DXEPCTL_EPENA | DXEPCTL_CNAK);

	/* EP3: bulk IN, one frame at a time. */
	WR4(sc, DWC2_DIEPCTL(3),
	    DXEPCTL_MPS(A5_DWC2_BULK_MPS) | DXEPCTL_EPTYPE_BULK |
	    DXEPCTL_TXFNUM(3) | DXEPCTL_USBACTEP | DXEPCTL_SETD0PID);
}

static void
apple_a5_udc_configure_endpoints(struct apple_a5_udc_softc *sc)
{

	/* Quiesce any active non-control endpoints (e.g. repeated SET_CONFIG). */
	apple_a5_udc_quiesce_in_ep(sc, 1, 1);
	apple_a5_udc_quiesce_in_ep(sc, 4, 4);
	apple_a5_udc_quiesce_in_ep(sc, 5, 5);
	apple_a5_udc_quiesce_out_ep(sc, 6);

	/* EP1: interrupt IN, one 16-byte notification packet. */
	WR4(sc, DWC2_DIEPCTL(1),
	    DXEPCTL_MPS(16) | DXEPCTL_EPTYPE_INT |
	    DXEPCTL_TXFNUM(1) | DXEPCTL_USBACTEP | DXEPCTL_SETD0PID);

	/* EP4: interrupt IN, ACM notifications (never sent, NAKed). */
	WR4(sc, DWC2_DIEPCTL(4),
	    DXEPCTL_MPS(16) | DXEPCTL_EPTYPE_INT |
	    DXEPCTL_TXFNUM(4) | DXEPCTL_USBACTEP | DXEPCTL_SETD0PID);

	/* EP5: bulk IN, the console's transmit path. */
	WR4(sc, DWC2_DIEPCTL(5),
	    DXEPCTL_MPS(A5_DWC2_BULK_MPS) | DXEPCTL_EPTYPE_BULK |
	    DXEPCTL_TXFNUM(5) | DXEPCTL_USBACTEP | DXEPCTL_SETD0PID);

	/* EP6: bulk OUT, the console's receive path. */
	WR4(sc, DWC2_DOEPCTL(6),
	    DXEPCTL_MPS(A5_DWC2_BULK_MPS) | DXEPCTL_EPTYPE_BULK |
	    DXEPCTL_USBACTEP | DXEPCTL_SETD0PID);
	apple_a5_udc_arm_acm_out(sc);

	apple_a5_udc_configure_ecm_data(sc);
}

static void
apple_a5_udc_disable_endpoints(struct apple_a5_udc_softc *sc)
{

	apple_a5_udc_quiesce_out_ep(sc, 2);
	apple_a5_udc_quiesce_in_ep(sc, 3, 3);
	apple_a5_udc_quiesce_in_ep(sc, 5, 5);
	apple_a5_udc_quiesce_out_ep(sc, 6);
	WR4(sc, DWC2_DIEPCTL(1), 0);
	WR4(sc, DWC2_DOEPCTL(2), 0);
	WR4(sc, DWC2_DIEPCTL(3), 0);
	WR4(sc, DWC2_DIEPCTL(4), 0);
	WR4(sc, DWC2_DIEPCTL(5), 0);
	WR4(sc, DWC2_DOEPCTL(6), 0);
	sc->sc_acm_ready = false;
	sc->sc_configured = false;
	sc->sc_tx_busy = false;
	sc->sc_tx_zlp = false;
	sc->sc_rx_len = 0;
}

static void
apple_a5_udc_tx(struct apple_a5_udc_softc *sc, struct mbuf *m)
{
	struct ifnet * const ifp = &sc->sc_ec.ec_if;
	size_t len, words;
	u_int packets, i;

	len = m_length(m);
	if (len > A5_DWC2_MAX_FRAME || len > 2048) {
		sc->sc_tx_errors++;
		m_freem(m);
		return;
	}

	bpf_mtap(ifp, m, BPF_D_OUT);
	m_copydata(m, 0, len, sc->sc_tx_buf);
	m_freem(m);

	if (len < ETHER_MIN_LEN) {
		memset(sc->sc_tx_buf + len, 0, ETHER_MIN_LEN - len);
		len = ETHER_MIN_LEN;
	}

	packets = howmany(len, A5_DWC2_BULK_MPS);
	words = howmany(len, 4);
	if ((RD4(sc, DWC2_DTXFSTS(3)) & 0xffffU) < words) {
		sc->sc_tx_errors++;
		return;
	}
	sc->sc_tx_zlp = (len % A5_DWC2_BULK_MPS) == 0;
	WR4(sc, DWC2_DIEPTSIZ(3),
	    DXEPTSIZ_PKTCNT(packets) | DXEPTSIZ_XFERSIZE(len));
	SET4(sc, DWC2_DIEPCTL(3), DXEPCTL_EPENA | DXEPCTL_CNAK);
	for (i = 0; i < words; i++) {
		uint32_t v = 0;
		const size_t n = MIN(4, len - i * 4);
		memcpy(&v, sc->sc_tx_buf + i * 4, n);
		WR4(sc, DWC2_FIFO(3), v);
	}
	sc->sc_tx_busy = true;
	sc->sc_tx_packets++;
}

static void
apple_a5_udc_start(struct ifnet *ifp)
{
	struct apple_a5_udc_softc * const sc = ifp->if_softc;
	struct mbuf *m;

	if (!sc->sc_configured || sc->sc_alt == 0 || sc->sc_tx_busy ||
	    (ifp->if_flags & IFF_RUNNING) == 0)
		return;

	for (;;) {
		IFQ_DEQUEUE(&ifp->if_snd, m);
		if (m == NULL)
			break;
		apple_a5_udc_tx(sc, m);
		if (sc->sc_tx_busy)
			break;
	}
}

static int
apple_a5_udc_init(struct ifnet *ifp)
{

	ifp->if_flags |= IFF_RUNNING;
	if_link_state_change(ifp, LINK_STATE_UP);
	apple_a5_udc_start(ifp);
	return 0;
}

static void
apple_a5_udc_stop(struct ifnet *ifp, int disable)
{

	(void)disable;
	ifp->if_flags &= ~IFF_RUNNING;
}

static int
apple_a5_udc_ioctl(struct ifnet *ifp, u_long cmd, void *data)
{

	return ether_ioctl(ifp, cmd, data);
}

static void
apple_a5_udc_rx_frame(struct apple_a5_udc_softc *sc)
{
	struct ifnet * const ifp = &sc->sc_ec.ec_if;
	struct mbuf *m;

	if (sc->sc_rx_len < ETHER_HDR_LEN || sc->sc_rx_len > A5_DWC2_MAX_FRAME) {
		sc->sc_rx_errors++;
		sc->sc_rx_len = 0;
		return;
	}

	m = m_getcl(M_NOWAIT, MT_DATA, M_PKTHDR);
	if (m == NULL) {
		sc->sc_rx_errors++;
		sc->sc_rx_len = 0;
		return;
	}
	memcpy(mtod(m, void *), sc->sc_rx_buf, sc->sc_rx_len);
	m->m_pkthdr.len = m->m_len = sc->sc_rx_len;
	sc->sc_rx_len = 0;
	sc->sc_rx_packets++;
	if_percpuq_enqueue(ifp->if_percpuq, m);
}

static void
apple_a5_udc_handle_setup(struct apple_a5_udc_softc *sc)
{
	const uint8_t *s = sc->sc_setup;
	uint8_t type = s[0], req = s[1];
	uint16_t value = s[2] | (s[3] << 8);
	uint16_t index = s[4] | (s[5] << 8);
	uint16_t len = s[6] | (s[7] << 8);
	uint8_t reply[4] = { 0, 0, 0, 0 };
	int n;

	if (sc->sc_ep0_state == UDC_EP0_DATA_IN ||
	    sc->sc_ep0_state == UDC_EP0_STATUS_IN)
		apple_a5_udc_quiesce_in_ep(sc, 0, 0);
	CLR4(sc, DWC2_DIEPCTL(0), DXEPCTL_STALL);
	CLR4(sc, DWC2_DOEPCTL(0), DXEPCTL_STALL);

	if ((type & 0x60) == 0) {
		switch (req) {
		case UR_GET_DESCRIPTOR:
			switch (value >> 8) {
			case UDESC_DEVICE:
				apple_a5_udc_ep0_send(sc, apple_a5_udc_device,
				    sizeof(apple_a5_udc_device), len);
				return;
			case UDESC_CONFIG:
				apple_a5_udc_ep0_send(sc, apple_a5_udc_config,
				    sizeof(apple_a5_udc_config), len);
				return;
			case UDESC_STRING:
				n = apple_a5_udc_string(sc, value & 0xff,
				    sc->sc_ep0_buf, sizeof(sc->sc_ep0_buf));
				if (n < 0) {
					apple_a5_udc_ep0_stall(sc);
					return;
				}
				apple_a5_udc_ep0_send(sc, sc->sc_ep0_buf,
				    (size_t)n, len);
				return;
			default:
				apple_a5_udc_ep0_stall(sc);
				return;
			}
		case UR_SET_ADDRESS:
			sc->sc_address = value & 0x7f;
			WR4(sc, DWC2_DCFG,
			    (RD4(sc, DWC2_DCFG) & ~DCFG_DEVADDR_MASK) |
			    DCFG_DEVADDR(sc->sc_address));
			apple_a5_udc_ep0_status_in(sc);
			return;
		case UR_SET_CONFIG:
			if (value > 1) {
				apple_a5_udc_ep0_stall(sc);
				return;
			}
			sc->sc_config = (uint8_t)value;
			sc->sc_alt = 0;
			if (sc->sc_config == 1) {
				sc->sc_acm_ready = false;
				sc->sc_configured = true;
				apple_a5_udc_configure_endpoints(sc);
				sc->sc_acm_ready = true;
				apple_a5_udc_console_install(sc);
			} else {
				apple_a5_udc_disable_endpoints(sc);
			}
			apple_a5_udc_ep0_status_in(sc);
			return;
		case UR_GET_CONFIG:
			reply[0] = sc->sc_config;
			apple_a5_udc_ep0_send(sc, reply, 1, len);
			return;
		case UR_GET_STATUS:
			if ((type & 0x1f) == 2) {
				const u_int ep = index & 0xf;
				const bool is_in = (index & 0x80) != 0;
				const uint32_t ctl = is_in ?
				    RD4(sc, DWC2_DIEPCTL(ep)) :
				    RD4(sc, DWC2_DOEPCTL(ep));
				if (ep > 6) {
					apple_a5_udc_ep0_stall(sc);
					return;
				}
				reply[0] = (ctl & DXEPCTL_STALL) != 0 ? 1 : 0;
			}
			apple_a5_udc_ep0_send(sc, reply, 2, len);
			return;
		case UR_SET_FEATURE:
		case UR_CLEAR_FEATURE:
			if ((type & 0x1f) == 2 && value == UF_ENDPOINT_HALT) {
				const u_int ep = index & 0xf;
				const bool is_in = (index & 0x80) != 0;
				if (ep == 0 || ep > 6) {
					apple_a5_udc_ep0_stall(sc);
					return;
				}
				if (req == UR_SET_FEATURE) {
					if (is_in)
						SET4(sc, DWC2_DIEPCTL(ep),
						    DXEPCTL_STALL);
					else
						SET4(sc, DWC2_DOEPCTL(ep),
						    DXEPCTL_STALL);
				} else {
					if (is_in) {
						WR4(sc, DWC2_DIEPCTL(ep),
						    (RD4(sc, DWC2_DIEPCTL(ep)) &
						     ~DXEPCTL_STALL) |
						    DXEPCTL_SETD0PID);
					} else {
						WR4(sc, DWC2_DOEPCTL(ep),
						    (RD4(sc, DWC2_DOEPCTL(ep)) &
						     ~DXEPCTL_STALL) |
						    DXEPCTL_SETD0PID);
					}
				}
				apple_a5_udc_ep0_status_in(sc);
				return;
			}
			apple_a5_udc_ep0_stall(sc);
			return;
		case UR_GET_INTERFACE:
			if (!sc->sc_configured || index >= 4) {
				apple_a5_udc_ep0_stall(sc);
				return;
			}
			reply[0] = (index == 1) ? sc->sc_alt : 0;
			apple_a5_udc_ep0_send(sc, reply, 1, len);
			return;
		case UR_SET_INTERFACE:
			if (!sc->sc_configured) {
				apple_a5_udc_ep0_stall(sc);
				return;
			}
			if (index == 1 && value <= 1) {
				sc->sc_alt = (uint8_t)value;
				apple_a5_udc_configure_ecm_data(sc);
				if (sc->sc_alt == 1)
					apple_a5_udc_start(&sc->sc_ec.ec_if);
				apple_a5_udc_ep0_status_in(sc);
			} else {
				/* USB 2.0 9.4.10: STALL single-alt interfaces. */
				apple_a5_udc_ep0_stall(sc);
			}
			return;
		default:
			apple_a5_udc_ep0_stall(sc);
			return;
		}
	}

	/* Class requests to the ACM control interface (wIndex == 2). */
	if ((type & 0x60) == 0x20 && (type & 0x1f) == 1 && index == 2) {
		switch (req) {
		case CDC_SET_LINE_CODING:
			if ((type & 0x80) != 0 ||
			    len != sizeof(sc->sc_line_coding)) {
				apple_a5_udc_ep0_stall(sc);
				return;
			}
			sc->sc_ep0_out_len = 0;
			WR4(sc, DWC2_DOEPTSIZ(0),
			    DOEPTSIZ0_SUPCNT(3) | DXEPTSIZ_PKTCNT(1) |
			    DXEPTSIZ_XFERSIZE(sizeof(sc->sc_line_coding)));
			SET4(sc, DWC2_DOEPCTL(0),
			    DXEPCTL_EPENA | DXEPCTL_CNAK);
			sc->sc_ep0_state = UDC_EP0_DATA_OUT;
			return;
		case CDC_GET_LINE_CODING:
			if ((type & 0x80) == 0) {
				apple_a5_udc_ep0_stall(sc);
				return;
			}
			apple_a5_udc_ep0_send(sc, sc->sc_line_coding,
			    sizeof(sc->sc_line_coding), len);
			return;
		case CDC_SET_CONTROL_LINE_STATE:
			if ((type & 0x80) != 0 || len != 0) {
				apple_a5_udc_ep0_stall(sc);
				return;
			}
			apple_a5_udc_ep0_status_in(sc);
			return;
		default:
			apple_a5_udc_ep0_stall(sc);
			return;
		}
	}

	/* Class requests to the ECM control interface (wIndex == 0). */
	if ((type & 0x60) == 0x20 && (type & 0x1f) == 1 && index == 0) {
		switch (req) {
		case CDC_SET_ETHERNET_PACKET_FILTER:
			if ((type & 0x80) != 0 || len != 0) {
				apple_a5_udc_ep0_stall(sc);
				return;
			}
			apple_a5_udc_ep0_status_in(sc);
			return;
		case CDC_GET_ETHERNET_PM_PATTERN_FILTER:
			apple_a5_udc_ep0_send(sc, reply, 1, len);
			return;
		case CDC_GET_ETHERNET_STATISTIC:
			apple_a5_udc_ep0_send(sc, reply, 4, len);
			return;
		default:
			apple_a5_udc_ep0_stall(sc);
			return;
		}
	}

	(void)index;
	apple_a5_udc_ep0_stall(sc);
}

static void
apple_a5_udc_rx_fifo(struct apple_a5_udc_softc *sc)
{
	uint32_t sts;
	u_int ep, len, pktsts, i;

	while ((RD4(sc, DWC2_GINTSTS) & GINTSTS_RXFLVL) != 0) {
		sts = RD4(sc, DWC2_GRXSTSP);
		ep = sts & 0xf;
		len = (sts >> 4) & 0x7ff;
		pktsts = (sts >> 17) & 0xf;

		switch (pktsts) {
		case GRXSTS_PKTSTS_SETUPRX:
			for (i = 0; i < 2; i++) {
				const uint32_t v = RD4(sc, DWC2_FIFO(0));
				memcpy(sc->sc_setup + i * 4, &v, 4);
			}
			/*
			 * Latch the SETUP bytes here and dispatch when
			 * DOEPINT(0).SETUP confirms SETUP stage completion
			 * so prior XFERCOMPL bits cannot collide with the
			 * newly armed data stage.
			 */
			sc->sc_setup_pending = true;
			break;
		case GRXSTS_PKTSTS_OUTRX:
			if (ep == 0) {
				sc->sc_ep0_out_len = MIN(len,
				    sizeof(sc->sc_ep0_buf));
				for (i = 0; i < len; i += 4) {
					const uint32_t v = RD4(sc, DWC2_FIFO(0));
					const size_t n = MIN(4, len - i);
					if (i + n <= sizeof(sc->sc_ep0_buf))
						memcpy(sc->sc_ep0_buf + i, &v, n);
				}
			} else if (ep == 2) {
				for (i = 0; i < len; i += 4) {
					const uint32_t v = RD4(sc, DWC2_FIFO(0));
					const size_t n = MIN(4, len - i);
					if (sc->sc_rx_len + i + n <=
					    A5_DWC2_RX_MAX)
						memcpy(sc->sc_rx_buf +
						    sc->sc_rx_len + i, &v, n);
				}
				if (sc->sc_rx_len + len <= A5_DWC2_RX_MAX)
					sc->sc_rx_len += len;
				else
					sc->sc_rx_len = 0;
			} else if (ep == 6) {
				/* Console input: keep the bytes for cngetc(). */
				for (i = 0; i < len; i += 4) {
					const uint32_t v = RD4(sc, DWC2_FIFO(0));
					const size_t n = MIN(4, len - i);
					size_t k;

					for (k = 0; k < n; k++) {
						if (sc->sc_acm_head - sc->sc_acm_tail >=
						    A5_ACM_RX_MAX)
							break;
						sc->sc_acm_rx[sc->sc_acm_head %
						    A5_ACM_RX_MAX] =
						    ((const uint8_t *)&v)[k];
						sc->sc_acm_head++;
					}
				}
			}
			break;
		case GRXSTS_PKTSTS_OUTDONE:
		case GRXSTS_PKTSTS_SETUPDONE:
		default:
			break;
		}
	}
}

static int
apple_a5_udc_intr(void *arg)
{
	struct apple_a5_udc_softc * const sc = arg;
	uint32_t st, daint, epint;
	u_int ep;

	st = RD4(sc, DWC2_GINTSTS);
	if (st == 0)
		return 0;
	if (st == 0xffffffffU) {
		WR4(sc, DWC2_GINTMSK, 0);
		WR4(sc, DWC2_GAHBCFG, 0);
		return 0;
	}

	if (st & GINTSTS_USBRST) {
		sc->sc_address = 0;
		sc->sc_config = 0;
		sc->sc_alt = 0;
		apple_a5_udc_disable_endpoints(sc);
		WR4(sc, DWC2_DCFG,
		    RD4(sc, DWC2_DCFG) & ~DCFG_DEVADDR_MASK);
		apple_a5_udc_reset_ep0(sc);
	}

	if (st & GINTSTS_ENUMDONE) {
		const uint32_t dsts = RD4(sc, DWC2_DSTS);
		WR4(sc, DWC2_DCFG,
		    (RD4(sc, DWC2_DCFG) & ~DCFG_DEVSPD_MASK) |
		    ((dsts & DSTS_ENUMSPD_MASK) == DSTS_ENUMSPD_FS ?
		     DCFG_DEVSPD_FS : DCFG_DEVSPD_HS));
	}

	if (st & GINTSTS_RXFLVL)
		apple_a5_udc_rx_fifo(sc);

	if (st & GINTSTS_IEPINT) {
		daint = RD4(sc, DWC2_DAINT);
		for (ep = 0; ep < 8; ep++) {
			if ((daint & DAINT_INEP(ep)) == 0)
				continue;
			epint = RD4(sc, DWC2_DIEPINT(ep));
			WR4(sc, DWC2_DIEPINT(ep), epint);
			if (ep == 0 && (epint & DXEPINT_XFERCOMPL) &&
			    !sc->sc_setup_pending) {
				if (sc->sc_ep0_state == UDC_EP0_DATA_IN) {
					if (sc->sc_ep0_off < sc->sc_ep0_len) {
						apple_a5_udc_ep0_tx_chunk(sc);
					} else if (sc->sc_ep0_zlp) {
						sc->sc_ep0_zlp = false;
						WR4(sc, DWC2_DIEPTSIZ(0),
						    DXEPTSIZ_PKTCNT(1));
						SET4(sc, DWC2_DIEPCTL(0),
						    DXEPCTL_EPENA |
						    DXEPCTL_CNAK);
					} else {
						apple_a5_udc_ep0_status_out(sc);
					}
				} else {
					sc->sc_ep0_state = UDC_EP0_IDLE;
					apple_a5_udc_ep0_arm_setup(sc);
				}
			}
			if (ep == 3 && (epint & DXEPINT_XFERCOMPL)) {
				if (sc->sc_tx_zlp) {
					sc->sc_tx_zlp = false;
					WR4(sc, DWC2_DIEPTSIZ(3),
					    DXEPTSIZ_PKTCNT(1));
					SET4(sc, DWC2_DIEPCTL(3),
					    DXEPCTL_EPENA | DXEPCTL_CNAK);
				} else {
					sc->sc_tx_busy = false;
					apple_a5_udc_start(&sc->sc_ec.ec_if);
				}
			}
		}
	}

	if (st & GINTSTS_OEPINT) {
		daint = RD4(sc, DWC2_DAINT);
		for (ep = 0; ep < 8; ep++) {
			if ((daint & DAINT_OUTEP(ep)) == 0)
				continue;
			epint = RD4(sc, DWC2_DOEPINT(ep));
			WR4(sc, DWC2_DOEPINT(ep), epint);
			if (ep == 0 && (epint & DXEPINT_SETUP)) {
				if (sc->sc_setup_pending) {
					sc->sc_setup_pending = false;
					apple_a5_udc_handle_setup(sc);
				} else if (sc->sc_ep0_state == UDC_EP0_IDLE) {
					apple_a5_udc_ep0_arm_setup(sc);
				}
			} else if (ep == 0 && (epint & DXEPINT_XFERCOMPL)) {
				if (sc->sc_ep0_state == UDC_EP0_DATA_OUT) {
					if (sc->sc_ep0_out_len ==
					    sizeof(sc->sc_line_coding)) {
						memcpy(sc->sc_line_coding,
						    sc->sc_ep0_buf,
						    sizeof(sc->sc_line_coding));
						apple_a5_udc_ep0_status_in(sc);
					} else {
						apple_a5_udc_ep0_stall(sc);
						apple_a5_udc_ep0_arm_setup(sc);
					}
				} else if (sc->sc_ep0_state ==
				    UDC_EP0_STATUS_OUT) {
					sc->sc_ep0_state = UDC_EP0_IDLE;
					apple_a5_udc_ep0_arm_setup(sc);
				}
			}
			if (ep == 2 && (epint & DXEPINT_XFERCOMPL)) {
				apple_a5_udc_rx_frame(sc);
				WR4(sc, DWC2_DOEPTSIZ(2),
				    DXEPTSIZ_PKTCNT(4) |
				    DXEPTSIZ_XFERSIZE(A5_DWC2_RX_MAX));
				SET4(sc, DWC2_DOEPCTL(2),
				    DXEPCTL_EPENA | DXEPCTL_CNAK);
			}
			if (ep == 6 && (epint & DXEPINT_XFERCOMPL))
				apple_a5_udc_arm_acm_out(sc);
		}
	}

	WR4(sc, DWC2_GINTSTS, st);
	return 1;
}

static int
apple_a5_pmgr_gate_on(bus_space_tag_t bst, bus_space_handle_t bsh,
    bus_size_t off)
{
	const uint32_t on_mask = 0x1ffU;
	const uint32_t on_val = A5_PMGR_GATE_ON | (A5_PMGR_GATE_ON << 4);
	uint32_t v;
	int i;

	v = bus_space_read_4(bst, bsh, off);
	if (v == 0xffffffffU)
		return ENXIO;
	if ((v & on_mask) == on_val)
		return 0;

	bus_space_write_4(bst, bsh, off,
	    (v & ~0x10fU) | A5_PMGR_GATE_ON);
	__asm volatile("dsb" ::: "memory");

	for (i = 0; i < 1000; i++) {
		v = bus_space_read_4(bst, bsh, off);
		if (v == 0xffffffffU)
			return ENXIO;
		if ((v & on_mask) == on_val)
			return 0;
		apple_a5_udc_delay(1);
	}
	return ETIMEDOUT;
}

/*
 * Bring up the A5 USB PMGR power-state gates and OTG PHY.  iBEC's upgrade
 * jump powers down USB before entering the bundle; matches Cascadia's
 * phy-apple-s5l-usb.c sequence and bails cleanly if unmodeled (QEMU).
 */
static int
apple_a5_udc_phy_init(struct apple_a5_udc_softc *sc)
{
	bus_space_handle_t pmgr_bsh, phy_bsh;
	int error;

	if (bus_space_map(sc->sc_bst, A5_PMGR_PA, A5_PMGR_SIZE, 0,
	    &pmgr_bsh) != 0)
		return ENXIO;

	error = apple_a5_pmgr_gate_on(sc->sc_bst, pmgr_bsh, A5_PMGR_USB_AUX0);
	if (error == 0)
		error = apple_a5_pmgr_gate_on(sc->sc_bst, pmgr_bsh,
		    A5_PMGR_USB_AUX1);
	if (error == 0)
		error = apple_a5_pmgr_gate_on(sc->sc_bst, pmgr_bsh,
		    A5_PMGR_USB_OTG);
	bus_space_unmap(sc->sc_bst, pmgr_bsh, A5_PMGR_SIZE);
	if (error != 0)
		return error;

	apple_a5_udc_delay(100);

	if (bus_space_map(sc->sc_bst, A5_OTGPHY_PA, A5_OTGPHY_SIZE, 0,
	    &phy_bsh) != 0)
		return ENXIO;

	if (bus_space_read_4(sc->sc_bst, phy_bsh, A5_OPHYPWR) !=
	    A5_OPHYPWR_ON) {
		bus_space_write_4(sc->sc_bst, phy_bsh, A5_OPHYCLK,
		    A5_OPHYCLK_24MHZ);
		bus_space_write_4(sc->sc_bst, phy_bsh, 0x14, 0xc);
		bus_space_write_4(sc->sc_bst, phy_bsh, A5_OPHYUNK1, 0x6);
		bus_space_write_4(sc->sc_bst, phy_bsh, 0x20, 0xc00);
		bus_space_write_4(sc->sc_bst, phy_bsh, 0x40, 0x549);
		bus_space_write_4(sc->sc_bst, phy_bsh, A5_OPHYUNK2, 0x2ff3);
		bus_space_write_4(sc->sc_bst, phy_bsh, A5_OPHYUNK4, 0x200);
		bus_space_write_4(sc->sc_bst, phy_bsh, A5_OPHYPWR,
		    A5_OPHYPWR_ON);
		apple_a5_udc_delay(100);
	}

	apple_a5_udc_delay(10);
	bus_space_write_4(sc->sc_bst, phy_bsh, A5_ORSTCON,
	    bus_space_read_4(sc->sc_bst, phy_bsh, A5_ORSTCON) |
	    A5_ORSTCON_SWRESET);
	apple_a5_udc_delay(20);
	bus_space_write_4(sc->sc_bst, phy_bsh, A5_ORSTCON,
	    bus_space_read_4(sc->sc_bst, phy_bsh, A5_ORSTCON) &
	    ~A5_ORSTCON_SWRESET);
	apple_a5_udc_delay(1000);

	bus_space_unmap(sc->sc_bst, phy_bsh, A5_OTGPHY_SIZE);
	return 0;
}

static int
apple_a5_udc_hw_init(struct apple_a5_udc_softc *sc)
{
	uint32_t gusbcfg;
	int error, i;

	WR4(sc, DWC2_PCGCTL, 0);
	WR4(sc, DWC2_GINTMSK, 0);
	WR4(sc, DWC2_GAHBCFG, 0);

	for (i = 0; i < 1000; i++) {
		if ((RD4(sc, DWC2_GRSTCTL) & GRSTCTL_AHBIDLE) != 0)
			break;
		apple_a5_udc_delay(10);
	}
	if (i == 1000)
		return ETIMEDOUT;

	/*
	 * Select 16-bit UTMI+ interface BEFORE core soft reset (DWC2
	 * requires CSFTRST after changing PHYSEL / ULPI_UTMI_SEL / PHYIF16),
	 * then apply the final turnaround timing and forced device mode
	 * after CSFTRST completes.  Live K94 value: 0x4000140f.
	 */
	gusbcfg = RD4(sc, DWC2_GUSBCFG);
	WR4(sc, DWC2_GUSBCFG,
	    (gusbcfg & ~(GUSBCFG_PHYSEL | GUSBCFG_ULPI_UTMI_SEL)) |
	    GUSBCFG_PHYIF16);

	SET4(sc, DWC2_GRSTCTL, GRSTCTL_CSFTRST);
	for (i = 0; i < 1000; i++) {
		if ((RD4(sc, DWC2_GRSTCTL) & GRSTCTL_CSFTRST) == 0)
			break;
		apple_a5_udc_delay(10);
	}
	if (i == 1000)
		return ETIMEDOUT;
	for (i = 0; i < 1000; i++) {
		if ((RD4(sc, DWC2_GRSTCTL) & GRSTCTL_AHBIDLE) != 0)
			break;
		apple_a5_udc_delay(10);
	}
	if (i == 1000)
		return ETIMEDOUT;
	apple_a5_udc_delay(1000);

	/*
	 * Apply final device-mode turnaround/timeout settings after reset
	 * without altering PHY interface selection again.
	 */
	gusbcfg = RD4(sc, DWC2_GUSBCFG);
	WR4(sc, DWC2_GUSBCFG,
	    (gusbcfg & ~(GUSBCFG_FORCEHSTMODE | GUSBCFG_USBTRDTIM_MASK |
	     GUSBCFG_TOUTCAL_MASK)) |
	    GUSBCFG_FORCEDEVMODE | GUSBCFG_USBTRDTIM(5) | 7U);
	for (i = 0; i < 200; i++) {
		if ((RD4(sc, DWC2_GINTSTS) & GINTSTS_CURMODE_HOST) == 0)
			break;
		apple_a5_udc_delay(1000);
	}
	if (i == 200)
		return ETIMEDOUT;

	WR4(sc, DWC2_GINTSTS, 0xffffffff);
	WR4(sc, DWC2_GINTMSK, 0);
	WR4(sc, DWC2_GAHBCFG, GAHBCFG_GLBL_INTR_EN);

	/* Device address 0, high speed, soft-disconnected until IRQ is wired. */
	WR4(sc, DWC2_DCFG, DCFG_DEVSPD_HS);
	WR4(sc, DWC2_DCTL, DCTL_SFTDISCON | DCTL_PWRONPRGDONE);

	/*
	 * FIFO layout (1376 words total, within A5's 2024-word SPRAM;
	 * DIEPTXF(2) is explicitly assigned so its reset default cannot
	 * overlap EP3):
	 *   RX   512 words @ 0
	 *   EP0  128 words @ 512
	 *   EP1   32 words @ 640  (16 B interrupt notify)
	 *   EP2   32 words @ 672  (unused IN slot)
	 *   EP3  512 words @ 704  (2048 B: full Ethernet frame)
	 *   EP4   32 words @ 1216 (16 B interrupt notify)
	 *   EP5  128 words @ 1248 (ACM console TX)
	 */
	WR4(sc, DWC2_GRXFSIZ, 512);
	WR4(sc, DWC2_GNPTXFSIZ, (128 << 16) | 512);
	WR4(sc, DWC2_DIEPTXF(1), (32 << 16) | 640);
	WR4(sc, DWC2_DIEPTXF(2), (32 << 16) | 672);
	WR4(sc, DWC2_DIEPTXF(3), (512 << 16) | 704);
	WR4(sc, DWC2_DIEPTXF(4), (32 << 16) | 1216);
	WR4(sc, DWC2_DIEPTXF(5), (128 << 16) | 1248);
	error = apple_a5_udc_flush_txfifo(sc, 0x10);
	if (error != 0)
		return error;
	error = apple_a5_udc_flush_rxfifo(sc);
	if (error != 0)
		return error;

	WR4(sc, DWC2_DIEPMSK,
	    DXEPINT_XFERCOMPL | DXEPINT_TIMEOUT | DXEPINT_AHBERR |
	    DXEPINT_EPDISBLD);
	WR4(sc, DWC2_DOEPMSK,
	    DXEPINT_XFERCOMPL | DXEPINT_SETUP | DXEPINT_AHBERR |
	    DXEPINT_EPDISBLD);
	WR4(sc, DWC2_DAINTMSK,
	    DAINT_INEP(0) | DAINT_INEP(1) | DAINT_INEP(3) |
	    DAINT_INEP(4) | DAINT_INEP(5) |
	    DAINT_OUTEP(0) | DAINT_OUTEP(2) | DAINT_OUTEP(6));

	WR4(sc, DWC2_DVBUSDIS, 0x17d);
	WR4(sc, DWC2_DVBUSPULSE, 0x5b8);

	apple_a5_udc_reset_ep0(sc);
	return 0;
}

static void
apple_a5_udc_connect(struct apple_a5_udc_softc *sc)
{

	WR4(sc, DWC2_GINTSTS, 0xffffffff);
	WR4(sc, DWC2_GINTMSK,
	    GINTSTS_USBRST | GINTSTS_ENUMDONE | GINTSTS_IEPINT |
	    GINTSTS_OEPINT | GINTSTS_RXFLVL | GINTSTS_USBSUSP |
	    GINTSTS_ERLYSUSP | GINTSTS_WKUPINT);

	CLR4(sc, DWC2_DCTL, DCTL_SFTDISCON);
	SET4(sc, DWC2_DCTL, DCTL_CGOUTNAK | DCTL_CGNPINNAK);
	apple_a5_udc_delay(10000);
}

/*
 * Console: a tee over whatever console is current.  Kernel output goes to
 * both the old console and the ACM bulk-IN endpoint, and cngetc() prefers
 * bytes the host typed into the ACM endpoint but falls back to the old
 * console.  cn_dev is inherited so /dev/console keeps opening the same
 * device -- the ACM interface is not a cdevsw of its own.
 */
static struct apple_a5_udc_softc *apple_a5_udc_console_sc;
static struct consdev *apple_a5_udc_prevcons;
static struct consdev apple_a5_udc_cons;

static void
apple_a5_udc_acm_putc(int c)
{
	struct apple_a5_udc_softc * const sc = apple_a5_udc_console_sc;
	u_int i;

	if (sc == NULL || !sc->sc_acm_ready)
		return;

	/* Wait (bounded) for the previous byte to leave EP5. */
	if ((RD4(sc, DWC2_DIEPCTL(5)) & DXEPCTL_EPENA) != 0) {
		for (i = 0; i < 20000; i++) {
			if ((RD4(sc, DWC2_DIEPINT(5)) & DXEPINT_XFERCOMPL) != 0)
				break;
			delay(1);
		}
		if ((RD4(sc, DWC2_DIEPCTL(5)) & DXEPCTL_EPENA) != 0)
			return;		/* still busy: drop */
	}
	WR4(sc, DWC2_DIEPINT(5), DXEPINT_XFERCOMPL);

	for (i = 0; i < 1000; i++) {
		if ((RD4(sc, DWC2_DTXFSTS(5)) & 0xffff) != 0)
			break;
		delay(1);
	}
	WR4(sc, DWC2_DIEPTSIZ(5), DXEPTSIZ_PKTCNT(1) | DXEPTSIZ_XFERSIZE(1));
	SET4(sc, DWC2_DIEPCTL(5), DXEPCTL_EPENA | DXEPCTL_CNAK);
	WR4(sc, DWC2_FIFO(5), (uint32_t)c);
}

static void
apple_a5_udc_cnputc(dev_t dev, int c)
{

	(void)dev;
	apple_a5_udc_acm_putc(c);
	if (apple_a5_udc_prevcons != NULL &&
	    apple_a5_udc_prevcons->cn_putc != NULL)
		apple_a5_udc_prevcons->cn_putc(apple_a5_udc_prevcons->cn_dev, c);
}

static int
apple_a5_udc_cngetc(dev_t dev)
{
	struct apple_a5_udc_softc * const sc = apple_a5_udc_console_sc;

	(void)dev;
	if (sc != NULL && sc->sc_acm_tail != sc->sc_acm_head) {
		const int c = sc->sc_acm_rx[sc->sc_acm_tail % A5_ACM_RX_MAX];
		sc->sc_acm_tail++;
		return c;
	}
	if (apple_a5_udc_prevcons != NULL &&
	    apple_a5_udc_prevcons->cn_getc != NULL)
		return apple_a5_udc_prevcons->cn_getc(apple_a5_udc_prevcons->cn_dev);
	return -1;
}

static void
apple_a5_udc_cnpollc(dev_t dev, int on)
{

	(void)dev;
	if (apple_a5_udc_prevcons != NULL &&
	    apple_a5_udc_prevcons->cn_pollc != NULL)
		apple_a5_udc_prevcons->cn_pollc(apple_a5_udc_prevcons->cn_dev, on);
}

static void
apple_a5_udc_cnflush(dev_t dev)
{

	(void)dev;
	if (apple_a5_udc_prevcons != NULL &&
	    apple_a5_udc_prevcons->cn_flush != NULL)
		apple_a5_udc_prevcons->cn_flush(apple_a5_udc_prevcons->cn_dev);
}

static void
apple_a5_udc_console_install(struct apple_a5_udc_softc *sc)
{
	struct consdev *prev;

	if (apple_a5_udc_cons.cn_putc != NULL)
		return;
	prev = cn_tab;
	apple_a5_udc_prevcons = prev;
	apple_a5_udc_console_sc = sc;

	memset(&apple_a5_udc_cons, 0, sizeof(apple_a5_udc_cons));
	apple_a5_udc_cons.cn_getc = apple_a5_udc_cngetc;
	apple_a5_udc_cons.cn_putc = apple_a5_udc_cnputc;
	apple_a5_udc_cons.cn_pollc = apple_a5_udc_cnpollc;
	apple_a5_udc_cons.cn_flush = apple_a5_udc_cnflush;
	apple_a5_udc_cons.cn_dev = prev != NULL ? prev->cn_dev : NODEV;
	apple_a5_udc_cons.cn_pri = prev != NULL ? prev->cn_pri : CN_NORMAL;
	apple_a5_udc_cons.cn_halt = prev != NULL ? prev->cn_halt : NULL;
	apple_a5_udc_cons.cn_bell = prev != NULL ? prev->cn_bell : NULL;
	cn_set_tab(&apple_a5_udc_cons);
}

static int
apple_a5_udc_match(device_t parent, cfdata_t cf, void *aux)
{
	struct fdt_attach_args * const faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

static void
apple_a5_udc_attach(device_t parent, device_t self, void *aux)
{
	struct apple_a5_udc_softc * const sc = device_private(self);
	struct fdt_attach_args * const faa = aux;
	const int phandle = faa->faa_phandle;
	char intrstr[128];
	struct ifnet *ifp;
	bus_addr_t addr;
	bus_size_t size;
	uint32_t snpsid;
	int error;

	if (fdtbus_get_reg(phandle, 0, &addr, &size) != 0) {
		aprint_error(": couldn't get registers\n");
		return;
	}
	if (size < A5_DWC2_SIZE)
		size = A5_DWC2_SIZE;

	sc->sc_dev = self;
	sc->sc_phandle = phandle;
	sc->sc_bst = faa->faa_bst;
	if (bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh) != 0) {
		aprint_error(": couldn't map registers\n");
		return;
	}
	sc->sc_bsz = size;

	aprint_naive("\n");
	aprint_normal(": Apple A5 DWC2 (CDC-ECM + CDC-ACM console)\n");

	error = apple_a5_udc_phy_init(sc);
	if (error != 0) {
		if (error == ENXIO)
			aprint_normal_dev(self,
			    "USB PMGR/PHY absent; not attaching\n");
		else
			aprint_error_dev(self,
			    "USB PMGR/PHY init failed (%d); not attaching\n",
			    error);
		bus_space_unmap(sc->sc_bst, sc->sc_bsh, sc->sc_bsz);
		return;
	}

	snpsid = RD4(sc, DWC2_GSNPSID);
	if (snpsid == 0 || snpsid == 0xffffffffU) {
		aprint_normal_dev(self,
		    "no DWC2 controller (GSNPSID=%#x); not attaching\n",
		    snpsid);
		bus_space_unmap(sc->sc_bst, sc->sc_bsh, sc->sc_bsz);
		return;
	}

	sc->sc_tx_buf = kmem_alloc(2048, KM_SLEEP);
	sc->sc_rx_buf = kmem_alloc(A5_DWC2_RX_MAX, KM_SLEEP);

	sc->sc_mac[0] = 0x02; /* locally administered */
	sc->sc_mac[1] = 0x00;
	sc->sc_mac[2] = 0x00;
	sc->sc_mac[3] = 0x00;
	sc->sc_mac[4] = 0x00;
	sc->sc_mac[5] = 0x01;

	/* CDC ACM line coding: 115200 8N1, until the host says otherwise. */
	sc->sc_line_coding[0] = 0x00;
	sc->sc_line_coding[1] = 0xc2;
	sc->sc_line_coding[2] = 0x01;
	sc->sc_line_coding[3] = 0x00;
	sc->sc_line_coding[4] = 0x00;
	sc->sc_line_coding[5] = 0x00;
	sc->sc_line_coding[6] = 8;

	error = apple_a5_udc_hw_init(sc);
	if (error != 0) {
		aprint_error_dev(self, "DWC2 core reset failed (%d)\n", error);
		kmem_free(sc->sc_tx_buf, 2048);
		kmem_free(sc->sc_rx_buf, A5_DWC2_RX_MAX);
		bus_space_unmap(sc->sc_bst, sc->sc_bsh, sc->sc_bsz);
		return;
	}

	ifp = &sc->sc_ec.ec_if;
	ifp->if_softc = sc;
	if_initname(ifp, "ue", device_unit(self));
	ifp->if_flags = IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST;
	ifp->if_start = apple_a5_udc_start;
	ifp->if_init = apple_a5_udc_init;
	ifp->if_stop = apple_a5_udc_stop;
	ifp->if_ioctl = apple_a5_udc_ioctl;
	ifp->if_baudrate = IF_Mbps(480);
	IFQ_SET_MAXLEN(&ifp->if_snd, IFQ_MAXLEN);
	IFQ_SET_READY(&ifp->if_snd);

	if_attach(ifp);
	ether_ifattach(ifp, sc->sc_mac);

	if (!fdtbus_intr_str(phandle, 0, intrstr, sizeof(intrstr))) {
		aprint_error_dev(self, "couldn't decode interrupt\n");
		return;
	}
	sc->sc_ih = fdtbus_intr_establish_xname(phandle, 0, IPL_USB,
	    FDT_INTR_MPSAFE, apple_a5_udc_intr, sc, device_xname(self));
	if (sc->sc_ih == NULL) {
		aprint_error_dev(self, "couldn't establish interrupt on %s\n",
		    intrstr);
		return;
	}

	apple_a5_udc_connect(sc);

	aprint_normal_dev(self, "DWC2 core %#x, Ethernet address %s\n",
	    snpsid, ether_sprintf(sc->sc_mac));
	aprint_normal_dev(self, "interrupting on %s\n", intrstr);
}

CFATTACH_DECL_NEW(apple_a5_udc, sizeof(struct apple_a5_udc_softc),
    apple_a5_udc_match, apple_a5_udc_attach, NULL, NULL);
