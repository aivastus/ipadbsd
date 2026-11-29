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

#include <dev/fdt/fdtvar.h>
#include <dev/usb/usb.h>
#include <dev/usb/usbdi.h>

#define	A5_DWC2_SIZE		0x10000
#define	A5_DWC2_MAX_FRAME	(ETHER_MAX_LEN + ETHER_VLAN_ENCAP_LEN)
#define	A5_DWC2_RX_MAX		2048
#define	A5_DWC2_EP0_MPS	64
#define	A5_DWC2_BULK_MPS	512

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
#define	GUSBCFG_USBTRDTIM_MASK	(0xfU << 10)
#define	GUSBCFG_USBTRDTIM(v)	((v) << 10)

/* GRSTCTL. */
#define	GRSTCTL_CSFTRST		(1U << 0)
#define	GRSTCTL_AHBIDLE		(1U << 31)

/* GAHBCFG. */
#define	GAHBCFG_GLBL_INTR_EN	(1U << 0)
#define	GAHBCFG_DMA_EN		(1U << 5)

/* GINTSTS. */
#define	GINTSTS_WKUPINT		(1U << 31)
#define	GINTSTS_USBSUSP		(1U << 11)
#define	GINTSTS_ERLYSUSP		(1U << 10)
#define	GINTSTS_ENUMDONE		(1U << 13)
#define	GINTSTS_USBRST		(1U << 12)
#define	GINTSTS_RXFLVL		(1U << 4)
#define	GINTSTS_IEPINT		(1U << 18)
#define	GINTSTS_OEPINT		(1U << 19)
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
	bool			sc_configured;
	uint8_t			sc_address;
	uint8_t			sc_config;
	uint8_t			sc_alt;

	uint8_t			sc_setup[8];
	uint8_t			sc_ep0_buf[128];
	size_t			sc_ep0_len;
	size_t			sc_ep0_off;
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

static void
apple_a5_udc_delay(u_int us)
{

	delay(us);
}

static void
apple_a5_udc_reset_ep0(struct apple_a5_udc_softc *sc)
{

	WR4(sc, DWC2_DIEPCTL(0), DXEPCTL_MPS(A5_DWC2_EP0_MPS));
	WR4(sc, DWC2_DOEPCTL(0), DXEPCTL_MPS(A5_DWC2_EP0_MPS));
	WR4(sc, DWC2_DOEPTSIZ(0),
	    DOEPTSIZ0_SUPCNT(3) | DXEPTSIZ_PKTCNT(1) |
	    DXEPTSIZ_XFERSIZE(A5_DWC2_EP0_MPS));
	SET4(sc, DWC2_DOEPCTL(0), DXEPCTL_EPENA | DXEPCTL_CNAK);
	sc->sc_ep0_state = UDC_EP0_IDLE;
	sc->sc_ep0_len = 0;
	sc->sc_ep0_off = 0;
}

static void
apple_a5_udc_ep0_send(struct apple_a5_udc_softc *sc, const void *data,
    size_t len)
{
	u_int packets;
	size_t i, words;

	if (len > sizeof(sc->sc_ep0_buf))
		len = sizeof(sc->sc_ep0_buf);
	memmove(sc->sc_ep0_buf, data, len);
	sc->sc_ep0_len = len;
	sc->sc_ep0_off = 0;
	sc->sc_ep0_state = UDC_EP0_DATA_IN;

	packets = howmany(len, A5_DWC2_EP0_MPS);
	if (packets == 0)
		packets = 1;
	WR4(sc, DWC2_DIEPTSIZ(0),
	    DXEPTSIZ_PKTCNT(packets) | DXEPTSIZ_XFERSIZE(len));
	words = howmany(len, 4);
	for (i = 0; i < words; i++) {
		uint32_t v = 0;
		const size_t n = MIN(4, len - i * 4);
		memcpy(&v, sc->sc_ep0_buf + i * 4, n);
		WR4(sc, DWC2_FIFO(0), v);
	}
	SET4(sc, DWC2_DIEPCTL(0), DXEPCTL_EPENA | DXEPCTL_CNAK);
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
}

static int
apple_a5_udc_string(struct apple_a5_udc_softc *sc, int index, uint8_t *buf,
    size_t bufsz)
{
	static const char *strings[] = {
		NULL,
		"NetBSD",
		"A5 CDC ECM",
		"A5-UDC",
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
 * One configuration, 88 bytes: IAD, CDC ECM control interface, CDC
 * header/union/Ethernet descriptors, notification endpoint, and a data
 * interface with alternate settings 0 and 1.
 */
static const uint8_t apple_a5_udc_config[] = {
	9, 2, 0x58, 0x00, 2, 1, 0, 0x80, 0x32,
	8, 0x0b, 0, 2, 0x02, 0x06, 0, 0,
	9, 4, 0, 0, 1, 0x02, 0x06, 0, 0,
	5, 0x24, 0x00, 0x10, 0x01,
	5, 0x24, 0x06, 0, 1,
	13, 0x24, 0x0f, 3, 0, 0, 0, 0,
	    0xea, 0x05, 0, 0, 0,
	7, 5, 0x81, 0x03, 0x10, 0x00, 0x10,
	9, 4, 1, 0, 0, 0x0a, 0, 0, 0,
	9, 4, 1, 1, 2, 0x0a, 0, 0, 0,
	7, 5, 0x02, 0x02, 0x00, 0x02, 0x00,
	7, 5, 0x83, 0x02, 0x00, 0x02, 0x00,
};

static const uint8_t apple_a5_udc_device[] = {
	18, 1, 0x00, 0x02, 0x02, 0, 0, 64,
	0x25, 0x05, 0xaa, 0xa4, 0x00, 0x01,
	1, 2, 3, 1,
};

static void
apple_a5_udc_configure_endpoints(struct apple_a5_udc_softc *sc)
{

	/* EP1: interrupt IN, one 16-byte notification packet. */
	WR4(sc, DWC2_DIEPCTL(1),
	    DXEPCTL_MPS(16) | DXEPCTL_EPTYPE_INT |
	    DXEPCTL_TXFNUM(1) | DXEPCTL_USBACTEP);

	/* EP2: bulk OUT, one 2048-byte transfer window. */
	WR4(sc, DWC2_DOEPCTL(2),
	    DXEPCTL_MPS(A5_DWC2_BULK_MPS) | DXEPCTL_EPTYPE_BULK |
	    DXEPCTL_USBACTEP);
	WR4(sc, DWC2_DOEPTSIZ(2),
	    DXEPTSIZ_PKTCNT(4) | DXEPTSIZ_XFERSIZE(A5_DWC2_RX_MAX));
	SET4(sc, DWC2_DOEPCTL(2), DXEPCTL_EPENA | DXEPCTL_CNAK);

	/* EP3: bulk IN, one frame at a time. */
	WR4(sc, DWC2_DIEPCTL(3),
	    DXEPCTL_MPS(A5_DWC2_BULK_MPS) | DXEPCTL_EPTYPE_BULK |
	    DXEPCTL_TXFNUM(3) | DXEPCTL_USBACTEP);
}

static void
apple_a5_udc_disable_endpoints(struct apple_a5_udc_softc *sc)
{

	CLR4(sc, DWC2_DOEPCTL(2), DXEPCTL_EPENA);
	CLR4(sc, DWC2_DIEPCTL(3), DXEPCTL_EPENA);
	WR4(sc, DWC2_DOEPCTL(2), 0);
	WR4(sc, DWC2_DIEPCTL(3), 0);
	sc->sc_configured = false;
	sc->sc_tx_busy = false;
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
	WR4(sc, DWC2_DIEPTSIZ(3),
	    DXEPTSIZ_PKTCNT(packets) | DXEPTSIZ_XFERSIZE(len));
	words = howmany(len, 4);
	for (i = 0; i < words; i++) {
		uint32_t v = 0;
		const size_t n = MIN(4, len - i * 4);
		memcpy(&v, sc->sc_tx_buf + i * 4, n);
		WR4(sc, DWC2_FIFO(3), v);
	}
	SET4(sc, DWC2_DIEPCTL(3), DXEPCTL_EPENA | DXEPCTL_CNAK);
	sc->sc_tx_busy = true;
	sc->sc_tx_packets++;
}

static void
apple_a5_udc_start(struct ifnet *ifp)
{
	struct apple_a5_udc_softc * const sc = ifp->if_softc;
	struct mbuf *m;

	if (!sc->sc_configured || sc->sc_tx_busy ||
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

	CLR4(sc, DWC2_DIEPCTL(0), DXEPCTL_STALL);
	CLR4(sc, DWC2_DOEPCTL(0), DXEPCTL_STALL);

	if ((type & 0x60) == 0) {
		switch (req) {
		case UR_GET_DESCRIPTOR:
			switch (value >> 8) {
			case UDESC_DEVICE:
				n = MIN(len, sizeof(apple_a5_udc_device));
				apple_a5_udc_ep0_send(sc,
				    apple_a5_udc_device, n);
				return;
			case UDESC_CONFIG:
				n = MIN(len, sizeof(apple_a5_udc_config));
				apple_a5_udc_ep0_send(sc,
				    apple_a5_udc_config, n);
				return;
			case UDESC_STRING:
				n = apple_a5_udc_string(sc, value & 0xff,
				    sc->sc_ep0_buf, sizeof(sc->sc_ep0_buf));
				if (n < 0) {
					apple_a5_udc_ep0_stall(sc);
					return;
				}
				n = MIN(len, n);
				apple_a5_udc_ep0_send(sc, sc->sc_ep0_buf, n);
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
			sc->sc_config = value & 0xff;
			if (sc->sc_config == 1) {
				sc->sc_configured = true;
				apple_a5_udc_configure_endpoints(sc);
			} else {
				apple_a5_udc_disable_endpoints(sc);
			}
			apple_a5_udc_ep0_status_in(sc);
			return;
		case UR_GET_CONFIG:
			reply[0] = sc->sc_config;
			apple_a5_udc_ep0_send(sc, reply, 1);
			return;
		case UR_GET_STATUS:
			apple_a5_udc_ep0_send(sc, reply, 2);
			return;
		case UR_SET_FEATURE:
		case UR_CLEAR_FEATURE:
			apple_a5_udc_ep0_status_in(sc);
			return;
		case UR_GET_INTERFACE:
			reply[0] = sc->sc_alt;
			apple_a5_udc_ep0_send(sc, reply, 1);
			return;
		case UR_SET_INTERFACE:
			sc->sc_alt = value & 0xff;
			if (sc->sc_config == 1)
				apple_a5_udc_configure_endpoints(sc);
			apple_a5_udc_ep0_status_in(sc);
			return;
		default:
			apple_a5_udc_ep0_stall(sc);
			return;
		}
	}

	if ((type & 0x60) == 0x20) {
		switch (req) {
		case CDC_SET_ETHERNET_MULTICAST_FILTERS:
		case CDC_SET_ETHERNET_PM_PATTERN_FILTER:
		case CDC_SET_ETHERNET_PACKET_FILTER:
			apple_a5_udc_ep0_status_in(sc);
			return;
		case CDC_GET_ETHERNET_PM_PATTERN_FILTER:
			apple_a5_udc_ep0_send(sc, reply, 1);
			return;
		case CDC_GET_ETHERNET_STATISTIC:
			apple_a5_udc_ep0_send(sc, reply, 4);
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
			apple_a5_udc_handle_setup(sc);
			break;
		case GRXSTS_PKTSTS_OUTRX:
			if (ep == 0) {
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
		for (ep = 0; ep < 4; ep++) {
			if ((daint & DAINT_INEP(ep)) == 0)
				continue;
			epint = RD4(sc, DWC2_DIEPINT(ep));
			WR4(sc, DWC2_DIEPINT(ep), epint);
			if (ep == 0 && (epint & DXEPINT_XFERCOMPL)) {
				if (sc->sc_ep0_state == UDC_EP0_DATA_IN)
					apple_a5_udc_ep0_status_out(sc);
				else
					sc->sc_ep0_state = UDC_EP0_IDLE;
			}
			if (ep == 3 && (epint & DXEPINT_XFERCOMPL)) {
				sc->sc_tx_busy = false;
				apple_a5_udc_start(&sc->sc_ec.ec_if);
			}
		}
	}

	if (st & GINTSTS_OEPINT) {
		daint = RD4(sc, DWC2_DAINT);
		for (ep = 0; ep < 4; ep++) {
			if ((daint & DAINT_OUTEP(ep)) == 0)
				continue;
			epint = RD4(sc, DWC2_DOEPINT(ep));
			WR4(sc, DWC2_DOEPINT(ep), epint);
			if (ep == 0 && (epint & DXEPINT_SETUP)) {
				WR4(sc, DWC2_DOEPTSIZ(0),
				    DOEPTSIZ0_SUPCNT(3) |
				    DXEPTSIZ_PKTCNT(1) |
				    DXEPTSIZ_XFERSIZE(A5_DWC2_EP0_MPS));
				SET4(sc, DWC2_DOEPCTL(0),
				    DXEPCTL_EPENA | DXEPCTL_CNAK);
			}
			if (ep == 0 && (epint & DXEPINT_XFERCOMPL))
				sc->sc_ep0_state = UDC_EP0_IDLE;
			if (ep == 2 && (epint & DXEPINT_XFERCOMPL)) {
				apple_a5_udc_rx_frame(sc);
				WR4(sc, DWC2_DOEPTSIZ(2),
				    DXEPTSIZ_PKTCNT(4) |
				    DXEPTSIZ_XFERSIZE(A5_DWC2_RX_MAX));
				SET4(sc, DWC2_DOEPCTL(2),
				    DXEPCTL_EPENA | DXEPCTL_CNAK);
			}
		}
	}

	WR4(sc, DWC2_GINTSTS, st);
	return 1;
}

static void
apple_a5_udc_reset(struct apple_a5_udc_softc *sc)
{
	int i;

	WR4(sc, DWC2_GINTMSK, 0);
	WR4(sc, DWC2_GAHBCFG, 0);

	SET4(sc, DWC2_GUSBCFG, GUSBCFG_FORCEDEVMODE |
	    GUSBCFG_USBTRDTIM(9));
	apple_a5_udc_delay(25000);

	SET4(sc, DWC2_GRSTCTL, GRSTCTL_CSFTRST);
	for (i = 0; i < 1000; i++) {
		if ((RD4(sc, DWC2_GRSTCTL) & GRSTCTL_CSFTRST) == 0)
			break;
		apple_a5_udc_delay(10);
	}
	apple_a5_udc_delay(1000);

	WR4(sc, DWC2_GINTSTS, 0xffffffff);
	WR4(sc, DWC2_GINTMSK, 0);
	WR4(sc, DWC2_GAHBCFG, GAHBCFG_GLBL_INTR_EN);

	/* Device address 0, high speed, soft-disconnected until powered. */
	WR4(sc, DWC2_DCFG, DCFG_DEVSPD_HS);
	WR4(sc, DWC2_DCTL, DCTL_SFTDISCON | DCTL_PWRONPRGDONE);

	/* RX FIFO 512 words, EP0 TX 128, EP1 TX 128, EP3 TX 128. */
	WR4(sc, DWC2_GRXFSIZ, 512);
	WR4(sc, DWC2_GNPTXFSIZ, (128 << 16) | 512);
	WR4(sc, DWC2_DIEPTXF(1), (128 << 16) | 640);
	WR4(sc, DWC2_DIEPTXF(3), (128 << 16) | 768);

	WR4(sc, DWC2_DIEPMSK,
	    DXEPINT_XFERCOMPL | DXEPINT_TIMEOUT | DXEPINT_AHBERR |
	    DXEPINT_EPDISBLD | DXEPINT_INTKNTXFEMP);
	WR4(sc, DWC2_DOEPMSK,
	    DXEPINT_XFERCOMPL | DXEPINT_SETUP | DXEPINT_AHBERR |
	    DXEPINT_EPDISBLD);
	WR4(sc, DWC2_DAINTMSK,
	    DAINT_INEP(0) | DAINT_INEP(1) | DAINT_INEP(3) |
	    DAINT_OUTEP(0) | DAINT_OUTEP(2));

	WR4(sc, DWC2_DVBUSDIS, 0x17d);
	WR4(sc, DWC2_DVBUSPULSE, 0x5b8);

	apple_a5_udc_reset_ep0(sc);

	WR4(sc, DWC2_GINTMSK,
	    GINTSTS_USBRST | GINTSTS_ENUMDONE | GINTSTS_IEPINT |
	    GINTSTS_OEPINT | GINTSTS_RXFLVL | GINTSTS_USBSUSP |
	    GINTSTS_ERLYSUSP | GINTSTS_WKUPINT);

	CLR4(sc, DWC2_DCTL, DCTL_SFTDISCON);
	SET4(sc, DWC2_DCTL, DCTL_CGOUTNAK | DCTL_CGNPINNAK);
	apple_a5_udc_delay(10000);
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

	sc->sc_tx_buf = kmem_alloc(2048, KM_SLEEP);
	sc->sc_rx_buf = kmem_alloc(A5_DWC2_RX_MAX, KM_SLEEP);

	sc->sc_mac[0] = 0x02; /* locally administered */
	sc->sc_mac[1] = 0x00;
	sc->sc_mac[2] = 0x00;
	sc->sc_mac[3] = 0x00;
	sc->sc_mac[4] = 0x00;
	sc->sc_mac[5] = 0x01;

	aprint_naive("\n");
	aprint_normal(": Apple A5 DWC2 (CDC-ECM gadget)\n");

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

	apple_a5_udc_reset(sc);
	apple_a5_udc_delay(100000);

	aprint_normal_dev(self, "Ethernet address %s\n",
	    ether_sprintf(sc->sc_mac));
	aprint_normal_dev(self, "interrupting on %s\n", intrstr);
}

CFATTACH_DECL_NEW(apple_a5_udc, sizeof(struct apple_a5_udc_softc),
    apple_a5_udc_match, apple_a5_udc_attach, NULL, NULL);
