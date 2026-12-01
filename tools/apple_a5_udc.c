/* $NetBSD$ */

/*-
 * Apple A5 (S5L8940X) DWC2 device controller with CDC-ECM Ethernet and
 * CDC-ACM interactive TTY.
 *
 * NetBSD's imported dwctwo(4) driver is host-only.  This file drives the A5
 * DWC2 block in peripheral mode, answers standard and CDC control requests,
 * and exposes one multifunction configuration with two IAD-grouped functions:
 *
 *   EP0  control
 *   EP1  interrupt IN  (CDC-ECM NETWORK_CONNECTION notifications)
 *   EP2  bulk OUT      (CDC-ECM Ethernet RX)
 *   EP3  bulk IN       (CDC-ECM Ethernet TX)
 *   EP4  interrupt IN  (CDC-ACM notifications, NAKed)
 *   EP5  bulk IN       (CDC-ACM TTY TX -> /dev/ttyU0)
 *   EP6  bulk OUT      (CDC-ACM TTY RX <- /dev/ttyU0)
 *
 * No DMA is used.  Packets are copied through the DWC2 FIFOs under sc_lock
 * (IPL_USB), and all mbuf / network-stack and tty line-discipline callbacks
 * run deferred in SOFTINT_NET / SOFTINT_SERIAL handlers to avoid lock-order
 * inversions or allocations inside the hardware interrupt handler.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/device.h>
#include <sys/fcntl.h>
#include <sys/intr.h>
#include <sys/kauth.h>
#include <sys/kernel.h>
#include <sys/kmem.h>
#include <sys/mbuf.h>
#include <sys/mutex.h>
#include <sys/poll.h>
#include <sys/proc.h>
#include <sys/socket.h>
#include <sys/systm.h>
#include <sys/tty.h>

#include <net/bpf.h>
#include <net/if.h>
#include <net/if_ether.h>

#include <dev/fdt/fdtvar.h>
#include <dev/usb/usb.h>
#include <dev/usb/usbdi.h>

#include "ioconf.h"

#define	A5_DWC2_SIZE		0x10000
#define	A5_DWC2_MAX_FRAME	(ETHER_MAX_LEN + ETHER_VLAN_ENCAP_LEN)
#define	A5_DWC2_RX_MAX		2048
#define	A5_DWC2_RX_SLOTS	8
#define	A5_DWC2_EP0_MPS		64
#define	A5_DWC2_BULK_MPS	512
#define	A5_ACM_RX_MAX		2048
#define	A5_ACM_CMAJOR		113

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
#define	DWC2_DVBUSPULSE		0x82c
#define	DWC2_DIEPTXF(n)		(0x104 + ((n) - 1) * 4)

#define	DWC2_DIEPCTL(n)		(0x900 + ((n) * 0x20))
#define	DWC2_DIEPINT(n)		(0x908 + ((n) * 0x20))
#define	DWC2_DIEPTSIZ(n)	(0x910 + ((n) * 0x20))
#define	DWC2_DIEPDMA(n)		(0x914 + ((n) * 0x20))
#define	DWC2_DTXFSTS(n)		(0x918 + ((n) * 0x20))
#define	DWC2_DOEPCTL(n)		(0xb00 + ((n) * 0x20))
#define	DWC2_DOEPINT(n)		(0xb08 + ((n) * 0x20))
#define	DWC2_DOEPTSIZ(n)	(0xb10 + ((n) * 0x20))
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
#define	GINTSTS_ERLYSUSP	(1U << 10)
#define	GINTSTS_ENUMDONE	(1U << 13)
#define	GINTSTS_USBRST		(1U << 12)
#define	GINTSTS_RXFLVL		(1U << 4)
#define	GINTSTS_IEPINT		(1U << 18)
#define	GINTSTS_OEPINT		(1U << 19)
#define	GINTSTS_GOUTNAKEFF	(1U << 7)
#define	GINTSTS_SOF		(1U << 3)
#define	GINTSTS_MODEMIS		(1U << 1)
#define	GINTSTS_W1C_MASK	(GINTSTS_WKUPINT | GINTSTS_USBSUSP | \
				 GINTSTS_ERLYSUSP | GINTSTS_ENUMDONE | \
				 GINTSTS_USBRST | GINTSTS_SOF | GINTSTS_MODEMIS)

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
#define	DSTS_ENUMSPD_HS		0U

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
	kmutex_t		sc_lock;

	/* CDC-ECM Ethernet state */
	struct ethercom		sc_ec;
	uint8_t			sc_mac[ETHER_ADDR_LEN];
	uint8_t			*sc_tx_buf;
	uint8_t			*sc_rx_buf;
	uint8_t			*sc_rx_ring;
	size_t			sc_rx_ring_len[A5_DWC2_RX_SLOTS];
	u_int			sc_rx_ring_head;
	u_int			sc_rx_ring_tail;
	void			*sc_net_si;
	size_t			sc_rx_len;
	bool			sc_rx_overflow;
	bool			sc_tx_busy;
	bool			sc_tx_zlp;
	bool			sc_tx_kick;
	bool			sc_ecm_running;
	bool			sc_link_up;
	bool			sc_link_dirty;
	bool			sc_notify_busy;
	bool			sc_notify_dirty;
	bool			sc_notify_link;
	uint32_t		sc_ecm_gen;
	bool			sc_configured;
	u_int			sc_bulk_mps;
	uint8_t			sc_address;
	uint8_t			sc_config;
	uint8_t			sc_alt;

	/* CDC-ACM TTY state */
	struct tty		*sc_tty;
	void			*sc_acm_si;
	bool			sc_acm_ready;
	bool			sc_acm_reset;
	bool			sc_acm_rx_paused;
	bool			sc_acm_tx_busy;
	bool			sc_acm_tx_kick;
	uint8_t			sc_acm_rx[A5_ACM_RX_MAX];
	u_int			sc_acm_head;
	u_int			sc_acm_tail;
	uint8_t			sc_acm_tx_buf[512];
	uint8_t			sc_line_coding[7];

	/* EP0 control state */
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
static void	apple_a5_udc_net_softintr(void *);
static void	apple_a5_udc_acm_softintr(void *);
static void	apple_a5_udc_rx_fifo(struct apple_a5_udc_softc *, bool *);
static void	apple_a5_udc_notify_link_locked(struct apple_a5_udc_softc *,
		    bool);
static void	apple_a5_udc_sync_link_locked(struct apple_a5_udc_softc *,
		    bool *, bool);

static void	apple_a5_udc_tty_start(struct tty *);
static int	apple_a5_udc_tty_param(struct tty *, struct termios *);

static dev_type_open(apple_a5_udc_tty_open);
static dev_type_close(apple_a5_udc_tty_close);
static dev_type_read(apple_a5_udc_tty_read);
static dev_type_write(apple_a5_udc_tty_write);
static dev_type_ioctl(apple_a5_udc_tty_ioctl);
static dev_type_stop(apple_a5_udc_tty_stop);
static dev_type_tty(apple_a5_udc_tty_tty);
static dev_type_poll(apple_a5_udc_tty_poll);

static const struct cdevsw apple_a5_udc_cdevsw = {
	.d_open = apple_a5_udc_tty_open,
	.d_close = apple_a5_udc_tty_close,
	.d_read = apple_a5_udc_tty_read,
	.d_write = apple_a5_udc_tty_write,
	.d_ioctl = apple_a5_udc_tty_ioctl,
	.d_stop = apple_a5_udc_tty_stop,
	.d_tty = apple_a5_udc_tty_tty,
	.d_poll = apple_a5_udc_tty_poll,
	.d_mmap = nommap,
	.d_kqfilter = ttykqfilter,
	.d_discard = nodiscard,
	.d_flag = D_TTY
};

static int apple_a5_udc_cmajor = -1;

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

/* Build configuration descriptor matching the negotiated HS/FS bulk MPS. */
static void
apple_a5_udc_build_config(struct apple_a5_udc_softc *sc, uint8_t *dst)
{
	const u_int mps = sc->sc_bulk_mps;
	size_t off = 0;

	memcpy(dst, apple_a5_udc_config, sizeof(apple_a5_udc_config));
	while (off + 2 <= sizeof(apple_a5_udc_config)) {
		const uint8_t dlen = dst[off];
		const uint8_t dtype = dst[off + 1];

		if (dlen < 2 || off + dlen > sizeof(apple_a5_udc_config))
			break;
		if (dtype == UDESC_ENDPOINT && dlen >= 7 &&
		    (dst[off + 3] & 0x03) == 0x02) {
			dst[off + 4] = (uint8_t)(mps & 0xffU);
			dst[off + 5] = (uint8_t)((mps >> 8) & 0xffU);
		}
		off += dlen;
	}
}

/* Two IADs need the multifunction device class. */
static const uint8_t apple_a5_udc_device[] = {
	18, 1, 0x00, 0x02, 0xef, 0x02, 0x01, 64,
	0x25, 0x05, 0xaa, 0xa4, 0x00, 0x01,
	1, 2, 3, 1,
};

static void
apple_a5_udc_arm_ecm_out(struct apple_a5_udc_softc *sc)
{
	const u_int mps = sc->sc_bulk_mps;
	const u_int pkts = howmany(A5_DWC2_RX_MAX, mps);

	WR4(sc, DWC2_DOEPTSIZ(2),
	    DXEPTSIZ_PKTCNT(pkts) | DXEPTSIZ_XFERSIZE(A5_DWC2_RX_MAX));
	SET4(sc, DWC2_DOEPCTL(2), DXEPCTL_EPENA | DXEPCTL_CNAK);
}

static void
apple_a5_udc_arm_acm_out(struct apple_a5_udc_softc *sc)
{

	sc->sc_acm_rx_paused = false;
	WR4(sc, DWC2_DOEPTSIZ(6),
	    DXEPTSIZ_PKTCNT(1) | DXEPTSIZ_XFERSIZE(sc->sc_bulk_mps));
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

static int
apple_a5_udc_quiesce_in_ep(struct apple_a5_udc_softc *sc, u_int ep, u_int fifo)
{
	int i, error = 0;

	if ((RD4(sc, DWC2_DIEPCTL(ep)) & DXEPCTL_EPENA) != 0) {
		bool disabled = false;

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
			    DXEPINT_EPDISBLD) != 0) {
				disabled = true;
				break;
			}
			apple_a5_udc_delay(1);
		}
		if (!disabled && (RD4(sc, DWC2_DIEPCTL(ep)) & DXEPCTL_EPENA))
			error = ETIMEDOUT;
	}
	if (apple_a5_udc_flush_txfifo(sc, fifo) != 0 && error == 0)
		error = ETIMEDOUT;
	WR4(sc, DWC2_DIEPINT(ep), 0xffffffff);
	return error;
}

static int
apple_a5_udc_quiesce_out_ep(struct apple_a5_udc_softc *sc, u_int ep,
    bool *need_acm_si)
{
	bool got_nak = false, disabled = false;
	int i, error = 0;

	if ((RD4(sc, DWC2_DOEPCTL(ep)) & DXEPCTL_EPENA) != 0) {
		SET4(sc, DWC2_DCTL, DCTL_SGOUTNAK);
		for (i = 0; i < 1000; i++) {
			if ((RD4(sc, DWC2_GINTSTS) & GINTSTS_RXFLVL) != 0)
				apple_a5_udc_rx_fifo(sc, need_acm_si);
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
					apple_a5_udc_rx_fifo(sc, need_acm_si);
				if ((RD4(sc, DWC2_DOEPINT(ep)) &
				    DXEPINT_EPDISBLD) != 0) {
					disabled = true;
					break;
				}
				apple_a5_udc_delay(1);
			}
		}
		SET4(sc, DWC2_DCTL, DCTL_CGOUTNAK);
		if (!got_nak ||
		    (!disabled && (RD4(sc, DWC2_DOEPCTL(ep)) & DXEPCTL_EPENA)))
			error = ETIMEDOUT;
	}
	WR4(sc, DWC2_DOEPINT(ep), 0xffffffff);
	return error;
}

/*
 * Send a USB CDC-ECM NETWORK_CONNECTION notification on EP1 (interrupt IN).
 * Caller holds sc_lock.
 */
static void
apple_a5_udc_notify_link_locked(struct apple_a5_udc_softc *sc, bool up)
{
	uint32_t w0, w1;

	KASSERT(mutex_owned(&sc->sc_lock));

	sc->sc_notify_link = up;
	if (!sc->sc_configured)
		return;
	if (sc->sc_notify_busy ||
	    (RD4(sc, DWC2_DIEPCTL(1)) & DXEPCTL_EPENA) != 0) {
		sc->sc_notify_dirty = true;
		return;
	}
	if ((RD4(sc, DWC2_DTXFSTS(1)) & 0xffffU) < 2) {
		sc->sc_notify_dirty = true;
		return;
	}

	/*
	 * CDC-ECM 1.2 NETWORK_CONNECTION (0x00):
	 * bmRequestType=0xa1, bNotification=0x00, wValue=up?1:0,
	 * wIndex=0 (ECM control interface), wLength=0.
	 */
	w0 = 0x000000a1U | (up ? (1U << 16) : 0U);
	w1 = 0;
	sc->sc_notify_dirty = false;
	sc->sc_notify_busy = true;
	WR4(sc, DWC2_DIEPTSIZ(1), DXEPTSIZ_PKTCNT(1) | DXEPTSIZ_XFERSIZE(8));
	SET4(sc, DWC2_DIEPCTL(1), DXEPCTL_EPENA | DXEPCTL_CNAK);
	WR4(sc, DWC2_FIFO(1), w0);
	WR4(sc, DWC2_FIFO(1), w1);
}

/*
 * Synchronize both the local NetBSD interface link state and the USB host's
 * CDC-ECM NETWORK_CONNECTION state from (configured && alt == 1 && running).
 * Caller holds sc_lock.
 */
static void
apple_a5_udc_sync_link_locked(struct apple_a5_udc_softc *sc, bool *need_net_si,
    bool force_notify)
{
	const bool up = sc->sc_configured && sc->sc_alt == 1 &&
	    sc->sc_ecm_running;

	KASSERT(mutex_owned(&sc->sc_lock));

	if (up != sc->sc_link_up) {
		sc->sc_link_up = up;
		sc->sc_link_dirty = true;
		*need_net_si = true;
		apple_a5_udc_notify_link_locked(sc, up);
	} else if (force_notify && sc->sc_configured) {
		apple_a5_udc_notify_link_locked(sc, up);
	}
}

static int
apple_a5_udc_configure_ecm_data(struct apple_a5_udc_softc *sc,
    bool *need_net_si, bool *need_acm_si)
{
	int err2, err3;

	err2 = apple_a5_udc_quiesce_out_ep(sc, 2, need_acm_si);
	err3 = apple_a5_udc_quiesce_in_ep(sc, 3, 3);
	sc->sc_ecm_gen++;
	sc->sc_tx_busy = false;
	sc->sc_tx_zlp = false;
	sc->sc_rx_len = 0;
	sc->sc_rx_overflow = false;
	if (err2 != 0 || err3 != 0) {
		sc->sc_alt = 0;
		WR4(sc, DWC2_DOEPCTL(2), 0);
		WR4(sc, DWC2_DIEPCTL(3), 0);
		(void)apple_a5_udc_flush_rxfifo(sc);
		apple_a5_udc_sync_link_locked(sc, need_net_si, true);
		return ETIMEDOUT;
	}

	if (sc->sc_alt == 0) {
		WR4(sc, DWC2_DOEPCTL(2), 0);
		WR4(sc, DWC2_DIEPCTL(3), 0);
		apple_a5_udc_sync_link_locked(sc, need_net_si, true);
		return 0;
	}

	/* EP2: bulk OUT, one 2048-byte transfer window. */
	WR4(sc, DWC2_DOEPCTL(2),
	    DXEPCTL_MPS(sc->sc_bulk_mps) | DXEPCTL_EPTYPE_BULK |
	    DXEPCTL_USBACTEP | DXEPCTL_SETD0PID);
	apple_a5_udc_arm_ecm_out(sc);

	/* EP3: bulk IN, one frame at a time. */
	WR4(sc, DWC2_DIEPCTL(3),
	    DXEPCTL_MPS(sc->sc_bulk_mps) | DXEPCTL_EPTYPE_BULK |
	    DXEPCTL_TXFNUM(3) | DXEPCTL_USBACTEP | DXEPCTL_SETD0PID);

	apple_a5_udc_sync_link_locked(sc, need_net_si, true);
	return 0;
}

static int
apple_a5_udc_configure_endpoints(struct apple_a5_udc_softc *sc,
    bool *need_net_si, bool *need_acm_si)
{
	int err = 0;

	/* Quiesce any active non-control endpoints (e.g. repeated SET_CONFIG). */
	err |= apple_a5_udc_quiesce_in_ep(sc, 1, 1);
	err |= apple_a5_udc_quiesce_in_ep(sc, 4, 4);
	err |= apple_a5_udc_quiesce_in_ep(sc, 5, 5);
	err |= apple_a5_udc_quiesce_out_ep(sc, 6, need_acm_si);
	if (err != 0) {
		(void)apple_a5_udc_flush_rxfifo(sc);
		return ETIMEDOUT;
	}
	sc->sc_notify_busy = false;
	sc->sc_notify_dirty = false;
	sc->sc_acm_tx_busy = false;

	/* EP1: interrupt IN, 16-byte CDC-ECM notifications. */
	WR4(sc, DWC2_DIEPCTL(1),
	    DXEPCTL_MPS(16) | DXEPCTL_EPTYPE_INT |
	    DXEPCTL_TXFNUM(1) | DXEPCTL_USBACTEP | DXEPCTL_SETD0PID);

	/* EP4: interrupt IN, ACM notifications (NAKed). */
	WR4(sc, DWC2_DIEPCTL(4),
	    DXEPCTL_MPS(16) | DXEPCTL_EPTYPE_INT |
	    DXEPCTL_TXFNUM(4) | DXEPCTL_USBACTEP | DXEPCTL_SETD0PID);

	/* EP5: bulk IN, CDC-ACM TTY transmit path. */
	WR4(sc, DWC2_DIEPCTL(5),
	    DXEPCTL_MPS(sc->sc_bulk_mps) | DXEPCTL_EPTYPE_BULK |
	    DXEPCTL_TXFNUM(5) | DXEPCTL_USBACTEP | DXEPCTL_SETD0PID);

	/* EP6: bulk OUT, CDC-ACM TTY receive path. */
	WR4(sc, DWC2_DOEPCTL(6),
	    DXEPCTL_MPS(sc->sc_bulk_mps) | DXEPCTL_EPTYPE_BULK |
	    DXEPCTL_USBACTEP | DXEPCTL_SETD0PID);
	apple_a5_udc_arm_acm_out(sc);

	return apple_a5_udc_configure_ecm_data(sc, need_net_si, need_acm_si);
}

static void
apple_a5_udc_disable_endpoints(struct apple_a5_udc_softc *sc,
    bool *need_net_si, bool *need_acm_si)
{

	(void)apple_a5_udc_quiesce_in_ep(sc, 1, 1);
	(void)apple_a5_udc_quiesce_out_ep(sc, 2, need_acm_si);
	(void)apple_a5_udc_quiesce_in_ep(sc, 3, 3);
	(void)apple_a5_udc_quiesce_in_ep(sc, 4, 4);
	(void)apple_a5_udc_quiesce_in_ep(sc, 5, 5);
	(void)apple_a5_udc_quiesce_out_ep(sc, 6, need_acm_si);
	WR4(sc, DWC2_DIEPCTL(1), 0);
	WR4(sc, DWC2_DOEPCTL(2), 0);
	WR4(sc, DWC2_DIEPCTL(3), 0);
	WR4(sc, DWC2_DIEPCTL(4), 0);
	WR4(sc, DWC2_DIEPCTL(5), 0);
	WR4(sc, DWC2_DOEPCTL(6), 0);
	sc->sc_ecm_gen++;
	sc->sc_configured = false;
	sc->sc_alt = 0;
	sc->sc_notify_busy = false;
	sc->sc_notify_dirty = false;
	sc->sc_tx_busy = false;
	sc->sc_tx_zlp = false;
	sc->sc_rx_len = 0;
	sc->sc_rx_overflow = false;
	apple_a5_udc_sync_link_locked(sc, need_net_si, false);

	/* Discard stale ACM bytes and wake any waiting TTY writer/closer. */
	if (sc->sc_acm_ready || sc->sc_acm_tx_busy ||
	    sc->sc_acm_head != sc->sc_acm_tail) {
		sc->sc_acm_reset = true;
		*need_acm_si = true;
	}
	sc->sc_acm_ready = false;
	sc->sc_acm_tx_busy = false;
	sc->sc_acm_rx_paused = false;
	sc->sc_acm_head = 0;
	sc->sc_acm_tail = 0;
}

static void
apple_a5_udc_start(struct ifnet *ifp)
{
	struct apple_a5_udc_softc * const sc = ifp->if_softc;
	struct mbuf *m;
	uint32_t gen;
	size_t len, words;
	u_int packets, i;

	for (;;) {
		mutex_enter(&sc->sc_lock);
		if (!sc->sc_configured || sc->sc_alt == 0 || sc->sc_tx_busy ||
		    !sc->sc_ecm_running) {
			mutex_exit(&sc->sc_lock);
			return;
		}
		sc->sc_tx_busy = true;
		gen = sc->sc_ecm_gen;
		mutex_exit(&sc->sc_lock);

		IFQ_DEQUEUE(&ifp->if_snd, m);
		if (m == NULL) {
			mutex_enter(&sc->sc_lock);
			if (sc->sc_ecm_gen == gen)
				sc->sc_tx_busy = false;
			mutex_exit(&sc->sc_lock);
			return;
		}

		len = m_length(m);
		if (len > A5_DWC2_MAX_FRAME || len > 2048) {
			m_freem(m);
			mutex_enter(&sc->sc_lock);
			sc->sc_tx_errors++;
			if (sc->sc_ecm_gen == gen)
				sc->sc_tx_busy = false;
			mutex_exit(&sc->sc_lock);
			continue;
		}

		bpf_mtap(ifp, m, BPF_D_OUT);
		m_copydata(m, 0, len, sc->sc_tx_buf);
		m_freem(m);

		if (len < ETHER_MIN_LEN) {
			memset(sc->sc_tx_buf + len, 0, ETHER_MIN_LEN - len);
			len = ETHER_MIN_LEN;
		}

		mutex_enter(&sc->sc_lock);
		if (sc->sc_ecm_gen != gen || !sc->sc_configured ||
		    sc->sc_alt == 0 || !sc->sc_ecm_running) {
			if (sc->sc_ecm_gen == gen)
				sc->sc_tx_busy = false;
			mutex_exit(&sc->sc_lock);
			return;
		}

		packets = howmany(len, sc->sc_bulk_mps);
		words = howmany(len, 4);
		if ((RD4(sc, DWC2_DTXFSTS(3)) & 0xffffU) < words) {
			sc->sc_tx_errors++;
			sc->sc_tx_busy = false;
			mutex_exit(&sc->sc_lock);
			return;
		}
		sc->sc_tx_zlp = (len % sc->sc_bulk_mps) == 0;
		WR4(sc, DWC2_DIEPTSIZ(3),
		    DXEPTSIZ_PKTCNT(packets) | DXEPTSIZ_XFERSIZE(len));
		SET4(sc, DWC2_DIEPCTL(3), DXEPCTL_EPENA | DXEPCTL_CNAK);
		for (i = 0; i < words; i++) {
			uint32_t v = 0;
			const size_t n = MIN(4, len - i * 4);
			memcpy(&v, sc->sc_tx_buf + i * 4, n);
			WR4(sc, DWC2_FIFO(3), v);
		}
		sc->sc_tx_packets++;
		mutex_exit(&sc->sc_lock);
		return;
	}
}

static int
apple_a5_udc_init(struct ifnet *ifp)
{
	struct apple_a5_udc_softc * const sc = ifp->if_softc;
	bool need_net_si = false;

	ifp->if_flags |= IFF_RUNNING;
	mutex_enter(&sc->sc_lock);
	sc->sc_ecm_running = true;
	apple_a5_udc_sync_link_locked(sc, &need_net_si, true);
	mutex_exit(&sc->sc_lock);
	if (need_net_si && sc->sc_net_si != NULL)
		softint_schedule(sc->sc_net_si);
	apple_a5_udc_start(ifp);
	return 0;
}

static void
apple_a5_udc_stop(struct ifnet *ifp, int disable)
{
	struct apple_a5_udc_softc * const sc = ifp->if_softc;
	bool need_net_si = false;

	(void)disable;
	ifp->if_flags &= ~IFF_RUNNING;
	mutex_enter(&sc->sc_lock);
	sc->sc_ecm_running = false;
	apple_a5_udc_sync_link_locked(sc, &need_net_si, true);
	mutex_exit(&sc->sc_lock);
	if (need_net_si && sc->sc_net_si != NULL)
		softint_schedule(sc->sc_net_si);
}

static int
apple_a5_udc_ioctl(struct ifnet *ifp, u_long cmd, void *data)
{

	return ether_ioctl(ifp, cmd, data);
}

/*
 * Queue a completed CDC-ECM frame from the ISR into sc_rx_ring for deferred
 * delivery in SOFTINT_NET.  Caller holds sc_lock.
 */
static void
apple_a5_udc_rx_frame_locked(struct apple_a5_udc_softc *sc, bool *need_net_si)
{
	u_int slot;

	KASSERT(mutex_owned(&sc->sc_lock));

	if (sc->sc_rx_overflow || sc->sc_rx_len < ETHER_HDR_LEN ||
	    sc->sc_rx_len > A5_DWC2_MAX_FRAME) {
		if (sc->sc_rx_overflow || sc->sc_rx_len > 0)
			sc->sc_rx_errors++;
		sc->sc_rx_len = 0;
		sc->sc_rx_overflow = false;
		return;
	}

	if (sc->sc_rx_ring_head - sc->sc_rx_ring_tail >= A5_DWC2_RX_SLOTS) {
		sc->sc_rx_errors++;
		sc->sc_rx_len = 0;
		return;
	}

	slot = sc->sc_rx_ring_head % A5_DWC2_RX_SLOTS;
	memcpy(sc->sc_rx_ring + slot * A5_DWC2_RX_MAX, sc->sc_rx_buf,
	    sc->sc_rx_len);
	sc->sc_rx_ring_len[slot] = sc->sc_rx_len;
	sc->sc_rx_ring_head++;
	sc->sc_rx_len = 0;
	sc->sc_rx_packets++;
	*need_net_si = true;
}

static void
apple_a5_udc_net_softintr(void *arg)
{
	struct apple_a5_udc_softc * const sc = arg;
	struct ifnet * const ifp = &sc->sc_ec.ec_if;
	struct mbuf *m;
	size_t len;
	u_int slot;
	bool tx_kick, link_dirty, link_up;

	for (;;) {
		/* Allocate before locking so slot selection + pop is atomic. */
		m = m_getcl(M_NOWAIT, MT_DATA, M_PKTHDR);

		mutex_enter(&sc->sc_lock);
		if (sc->sc_rx_ring_tail == sc->sc_rx_ring_head) {
			mutex_exit(&sc->sc_lock);
			if (m != NULL)
				m_freem(m);
			break;
		}
		slot = sc->sc_rx_ring_tail % A5_DWC2_RX_SLOTS;
		len = sc->sc_rx_ring_len[slot];
		if (m != NULL) {
			memcpy(mtod(m, void *),
			    sc->sc_rx_ring + slot * A5_DWC2_RX_MAX, len);
		} else {
			sc->sc_rx_errors++;
		}
		sc->sc_rx_ring_tail++;
		mutex_exit(&sc->sc_lock);

		if (m != NULL) {
			m->m_pkthdr.len = m->m_len = (int)len;
			m_set_rcvif(m, ifp);
			if_percpuq_enqueue(ifp->if_percpuq, m);
		}
	}

	mutex_enter(&sc->sc_lock);
	tx_kick = sc->sc_tx_kick;
	sc->sc_tx_kick = false;
	link_dirty = sc->sc_link_dirty;
	link_up = sc->sc_link_up;
	sc->sc_link_dirty = false;
	mutex_exit(&sc->sc_lock);

	if (link_dirty)
		if_link_state_change(ifp,
		    link_up ? LINK_STATE_UP : LINK_STATE_DOWN);
	if (tx_kick)
		if_schedule_deferred_start(ifp);
}

static void
apple_a5_udc_acm_softintr(void *arg)
{
	struct apple_a5_udc_softc * const sc = arg;
	struct tty * const tp = sc->sc_tty;
	uint8_t buf[256];
	size_t n, i;
	bool acm_reset, tx_kick, tx_busy;

	if (tp == NULL)
		return;

	mutex_enter(&sc->sc_lock);
	acm_reset = sc->sc_acm_reset;
	sc->sc_acm_reset = false;
	mutex_exit(&sc->sc_lock);

	if (acm_reset) {
		ttylock(tp);
		CLR(tp->t_state, TS_BUSY);
		ttyflush(tp, FREAD | FWRITE);
		ttwakeup(tp);
		ttyunlock(tp);
	}

	/* Drain received CDC-ACM bytes into the tty line discipline. */
	for (;;) {
		n = 0;
		mutex_enter(&sc->sc_lock);
		while (sc->sc_acm_tail != sc->sc_acm_head && n < sizeof(buf)) {
			buf[n++] = sc->sc_acm_rx[sc->sc_acm_tail %
			    A5_ACM_RX_MAX];
			sc->sc_acm_tail++;
		}
		/* Resume EP6 OUT once buffer has room for a full packet. */
		if (sc->sc_acm_rx_paused && sc->sc_configured &&
		    (A5_ACM_RX_MAX - (sc->sc_acm_head - sc->sc_acm_tail)) >=
		    sc->sc_bulk_mps)
			apple_a5_udc_arm_acm_out(sc);
		mutex_exit(&sc->sc_lock);
		if (n == 0)
			break;
		if (!ISSET(tp->t_state, TS_ISOPEN))
			continue;
		for (i = 0; i < n; i++)
			(*tp->t_linesw->l_rint)(buf[i], tp);
	}

	/* Resume pending TTY transmit if EP5 finished or ACM became ready. */
	mutex_enter(&sc->sc_lock);
	tx_kick = sc->sc_acm_tx_kick;
	sc->sc_acm_tx_kick = false;
	tx_busy = sc->sc_acm_tx_busy;
	mutex_exit(&sc->sc_lock);

	if (tx_kick && !tx_busy) {
		ttylock(tp);
		CLR(tp->t_state, TS_BUSY);
		(*tp->t_linesw->l_start)(tp);
		ttwakeup(tp);
		ttyunlock(tp);
	}
}

static void
apple_a5_udc_handle_setup(struct apple_a5_udc_softc *sc, bool *need_net_si,
    bool *need_acm_si)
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
		(void)apple_a5_udc_quiesce_in_ep(sc, 0, 0);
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
				apple_a5_udc_build_config(sc, sc->sc_ep0_buf);
				apple_a5_udc_ep0_send(sc, sc->sc_ep0_buf,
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
				if (apple_a5_udc_configure_endpoints(sc,
				    need_net_si, need_acm_si) != 0) {
					sc->sc_config = 0;
					apple_a5_udc_disable_endpoints(sc,
					    need_net_si, need_acm_si);
					apple_a5_udc_ep0_stall(sc);
					return;
				}
				sc->sc_acm_ready = true;
				sc->sc_acm_tx_kick = true;
				*need_acm_si = true;
			} else {
				apple_a5_udc_disable_endpoints(sc,
				    need_net_si, need_acm_si);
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
				if (apple_a5_udc_configure_ecm_data(sc,
				    need_net_si, need_acm_si) != 0) {
					apple_a5_udc_ep0_stall(sc);
					return;
				}
				if (sc->sc_alt == 1) {
					sc->sc_tx_kick = true;
					*need_net_si = true;
				}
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
			if (sc->sc_acm_ready) {
				sc->sc_acm_tx_kick = true;
				*need_acm_si = true;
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
			apple_a5_udc_sync_link_locked(sc, need_net_si, true);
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

	apple_a5_udc_ep0_stall(sc);
}

static void
apple_a5_udc_rx_fifo(struct apple_a5_udc_softc *sc, bool *need_acm_si)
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
					if (!sc->sc_rx_overflow &&
					    sc->sc_rx_len + i + n <=
					    A5_DWC2_RX_MAX)
						memcpy(sc->sc_rx_buf +
						    sc->sc_rx_len + i, &v, n);
				}
				if (!sc->sc_rx_overflow &&
				    sc->sc_rx_len + len <= A5_DWC2_RX_MAX) {
					sc->sc_rx_len += len;
				} else {
					sc->sc_rx_overflow = true;
					sc->sc_rx_len = 0;
				}
			} else if (ep == 6) {
				for (i = 0; i < len; i += 4) {
					const uint32_t v = RD4(sc, DWC2_FIFO(0));
					const size_t n = MIN(4, len - i);
					size_t k;

					for (k = 0; k < n; k++) {
						if (sc->sc_acm_head -
						    sc->sc_acm_tail >=
						    A5_ACM_RX_MAX)
							break;
						sc->sc_acm_rx[sc->sc_acm_head %
						    A5_ACM_RX_MAX] =
						    ((const uint8_t *)&v)[k];
						sc->sc_acm_head++;
					}
				}
				if (len > 0)
					*need_acm_si = true;
			} else {
				/* Drain unexpected endpoint data to unblock FIFO. */
				for (i = 0; i < len; i += 4)
					(void)RD4(sc, DWC2_FIFO(0));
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
	bool need_net_si = false;
	bool need_acm_si = false;

	mutex_enter(&sc->sc_lock);

	st = RD4(sc, DWC2_GINTSTS);
	if (st == 0) {
		mutex_exit(&sc->sc_lock);
		return 0;
	}
	if (st == 0xffffffffU) {
		WR4(sc, DWC2_GINTMSK, 0);
		WR4(sc, DWC2_GAHBCFG, 0);
		mutex_exit(&sc->sc_lock);
		return 0;
	}

	if (st & GINTSTS_USBRST) {
		sc->sc_address = 0;
		sc->sc_config = 0;
		sc->sc_alt = 0;
		apple_a5_udc_disable_endpoints(sc, &need_net_si, &need_acm_si);
		WR4(sc, DWC2_DCFG,
		    RD4(sc, DWC2_DCFG) & ~DCFG_DEVADDR_MASK);
		apple_a5_udc_reset_ep0(sc);
	}

	if (st & GINTSTS_ENUMDONE) {
		const uint32_t dsts = RD4(sc, DWC2_DSTS);
		const bool hs = (dsts & DSTS_ENUMSPD_MASK) == DSTS_ENUMSPD_HS;
		sc->sc_bulk_mps = hs ? A5_DWC2_BULK_MPS : 64;
		WR4(sc, DWC2_DCFG,
		    (RD4(sc, DWC2_DCFG) & ~DCFG_DEVSPD_MASK) |
		    (hs ? DCFG_DEVSPD_HS : DCFG_DEVSPD_FS));
	}

	if (st & GINTSTS_RXFLVL)
		apple_a5_udc_rx_fifo(sc, &need_acm_si);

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
			if (ep == 1 && (epint & DXEPINT_XFERCOMPL)) {
				sc->sc_notify_busy = false;
				if (sc->sc_notify_dirty && sc->sc_configured)
					apple_a5_udc_notify_link_locked(sc,
					    sc->sc_notify_link);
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
					sc->sc_tx_kick = true;
					need_net_si = true;
				}
			}
			if (ep == 5 && (epint & DXEPINT_XFERCOMPL)) {
				sc->sc_acm_tx_busy = false;
				sc->sc_acm_tx_kick = true;
				need_acm_si = true;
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
					apple_a5_udc_handle_setup(sc,
					    &need_net_si, &need_acm_si);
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
					}
				} else if (sc->sc_ep0_state ==
				    UDC_EP0_STATUS_OUT) {
					sc->sc_ep0_state = UDC_EP0_IDLE;
					apple_a5_udc_ep0_arm_setup(sc);
				}
			}
			if (ep == 2 && (epint & DXEPINT_XFERCOMPL)) {
				apple_a5_udc_rx_frame_locked(sc, &need_net_si);
				if (sc->sc_configured && sc->sc_alt == 1)
					apple_a5_udc_arm_ecm_out(sc);
			}
			if (ep == 6 && (epint & DXEPINT_XFERCOMPL)) {
				if (sc->sc_configured) {
					if ((A5_ACM_RX_MAX - (sc->sc_acm_head -
					    sc->sc_acm_tail)) >=
					    sc->sc_bulk_mps)
						apple_a5_udc_arm_acm_out(sc);
					else
						sc->sc_acm_rx_paused = true;
				}
			}
		}
	}

	WR4(sc, DWC2_GINTSTS, st & GINTSTS_W1C_MASK);
	mutex_exit(&sc->sc_lock);

	if (need_net_si && sc->sc_net_si != NULL)
		softint_schedule(sc->sc_net_si);
	if (need_acm_si && sc->sc_acm_si != NULL)
		softint_schedule(sc->sc_acm_si);
	return 1;
}

/*
 * CDC-ACM TTY character device interface (/dev/ttyU0, char major 113).
 */
static int
apple_a5_udc_tty_open(dev_t dev, int flag, int mode, lwp_t *l)
{
	struct apple_a5_udc_softc *sc;
	struct tty *tp;

	sc = device_lookup_private(&applea5udc_cd, minor(dev));
	if (sc == NULL || sc->sc_tty == NULL)
		return ENXIO;
	tp = sc->sc_tty;

	if (kauth_authorize_device_tty(l->l_cred,
	    KAUTH_DEVICE_TTY_OPEN, tp) != 0)
		return EBUSY;

	ttylock(tp);
	if (!ISSET(tp->t_state, TS_ISOPEN) && tp->t_wopen == 0) {
		tp->t_dev = dev;
		ttychars(tp);
		tp->t_iflag = TTYDEF_IFLAG;
		tp->t_oflag = TTYDEF_OFLAG;
		tp->t_lflag = TTYDEF_LFLAG;
		tp->t_cflag = TTYDEF_CFLAG | CLOCAL;
		tp->t_ispeed = tp->t_ospeed = 115200;
		ttsetwater(tp);
	}
	SET(tp->t_state, TS_CARR_ON);
	ttyunlock(tp);

	return (*tp->t_linesw->l_open)(dev, tp);
}

static int
apple_a5_udc_tty_close(dev_t dev, int flag, int mode, lwp_t *l)
{
	struct apple_a5_udc_softc *sc;
	struct tty *tp;

	sc = device_lookup_private(&applea5udc_cd, minor(dev));
	if (sc == NULL || sc->sc_tty == NULL)
		return ENXIO;
	tp = sc->sc_tty;

	ttylock(tp);
	mutex_enter(&sc->sc_lock);
	if (!sc->sc_acm_ready) {
		CLR(tp->t_state, TS_BUSY);
		mutex_exit(&sc->sc_lock);
		ttyflush(tp, FWRITE);
	} else {
		mutex_exit(&sc->sc_lock);
	}
	ttyunlock(tp);

	(*tp->t_linesw->l_close)(tp, flag);
	ttyclose(tp);
	return 0;
}

static int
apple_a5_udc_tty_read(dev_t dev, struct uio *uio, int flag)
{
	struct apple_a5_udc_softc *sc;
	struct tty *tp;

	sc = device_lookup_private(&applea5udc_cd, minor(dev));
	if (sc == NULL || sc->sc_tty == NULL)
		return ENXIO;
	tp = sc->sc_tty;
	return (*tp->t_linesw->l_read)(tp, uio, flag);
}

static int
apple_a5_udc_tty_write(dev_t dev, struct uio *uio, int flag)
{
	struct apple_a5_udc_softc *sc;
	struct tty *tp;

	sc = device_lookup_private(&applea5udc_cd, minor(dev));
	if (sc == NULL || sc->sc_tty == NULL)
		return ENXIO;
	tp = sc->sc_tty;
	return (*tp->t_linesw->l_write)(tp, uio, flag);
}

static int
apple_a5_udc_tty_poll(dev_t dev, int events, lwp_t *l)
{
	struct apple_a5_udc_softc *sc;
	struct tty *tp;

	sc = device_lookup_private(&applea5udc_cd, minor(dev));
	if (sc == NULL || sc->sc_tty == NULL)
		return POLLNVAL;
	tp = sc->sc_tty;
	return (*tp->t_linesw->l_poll)(tp, events, l);
}

static int
apple_a5_udc_tty_ioctl(dev_t dev, u_long cmd, void *data, int flag, lwp_t *l)
{
	struct apple_a5_udc_softc *sc;
	struct tty *tp;
	int error;

	sc = device_lookup_private(&applea5udc_cd, minor(dev));
	if (sc == NULL || sc->sc_tty == NULL)
		return ENXIO;
	tp = sc->sc_tty;

	error = (*tp->t_linesw->l_ioctl)(tp, cmd, data, flag, l);
	if (error != EPASSTHROUGH)
		return error;

	return ttioctl(tp, cmd, data, flag, l);
}

static struct tty *
apple_a5_udc_tty_tty(dev_t dev)
{
	struct apple_a5_udc_softc *sc;

	sc = device_lookup_private(&applea5udc_cd, minor(dev));
	return sc != NULL ? sc->sc_tty : NULL;
}

static void
apple_a5_udc_tty_stop(struct tty *tp, int flag)
{

	(void)tp;
	(void)flag;
}

static int
apple_a5_udc_tty_param(struct tty *tp, struct termios *t)
{

	tp->t_ispeed = t->c_ispeed;
	tp->t_ospeed = t->c_ospeed;
	tp->t_cflag = t->c_cflag;
	return 0;
}

/*
 * Transmit one short packet (< MPS) from tp->t_outq over EP5 (bulk IN).
 * Called with tty_lock held.  Lock ordering is strictly tty_lock -> sc_lock.
 */
static void
apple_a5_udc_tty_start(struct tty *tp)
{
	struct apple_a5_udc_softc * const sc = tp->t_sc;
	size_t maxchunk, avail, words, i;
	int cnt;

	if (ISSET(tp->t_state, TS_TTSTOP | TS_BUSY | TS_TIMEOUT))
		return;
	if (!ttypull(tp))
		return;

	mutex_enter(&sc->sc_lock);
	if (!sc->sc_acm_ready || sc->sc_acm_tx_busy) {
		SET(tp->t_state, TS_BUSY);
		mutex_exit(&sc->sc_lock);
		return;
	}

	/* Keep every transfer strictly below MPS so no ZLP is ever needed. */
	maxchunk = (sc->sc_bulk_mps > 64) ? 256 : 63;
	avail = (RD4(sc, DWC2_DTXFSTS(5)) & 0xffffU) * 4U;
	if (avail < 4) {
		mutex_exit(&sc->sc_lock);
		SET(tp->t_state, TS_TIMEOUT);
		callout_schedule(&tp->t_rstrt_ch, 1);
		return;
	}
	if (maxchunk > avail)
		maxchunk = avail & ~3U;

	cnt = q_to_b(&tp->t_outq, sc->sc_acm_tx_buf, (int)maxchunk);
	if (cnt <= 0) {
		mutex_exit(&sc->sc_lock);
		return;
	}

	words = howmany((size_t)cnt, 4);
	WR4(sc, DWC2_DIEPTSIZ(5),
	    DXEPTSIZ_PKTCNT(1) | DXEPTSIZ_XFERSIZE((u_int)cnt));
	SET4(sc, DWC2_DIEPCTL(5), DXEPCTL_EPENA | DXEPCTL_CNAK);
	for (i = 0; i < words; i++) {
		uint32_t v = 0;
		const size_t n = MIN(4, (size_t)cnt - i * 4);
		memcpy(&v, sc->sc_acm_tx_buf + i * 4, n);
		WR4(sc, DWC2_FIFO(5), v);
	}
	sc->sc_acm_tx_busy = true;
	SET(tp->t_state, TS_BUSY);
	mutex_exit(&sc->sc_lock);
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
	 *   EP5  128 words @ 1248 (ACM TTY TX)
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
	struct tty *tp;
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
	sc->sc_bulk_mps = A5_DWC2_BULK_MPS;
	if (bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh) != 0) {
		aprint_error(": couldn't map registers\n");
		return;
	}
	sc->sc_bsz = size;

	aprint_naive("\n");
	aprint_normal(": Apple A5 DWC2 (CDC-ECM + CDC-ACM tty)\n");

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

	mutex_init(&sc->sc_lock, MUTEX_DEFAULT, IPL_USB);
	sc->sc_tx_buf = kmem_alloc(2048, KM_SLEEP);
	sc->sc_rx_buf = kmem_alloc(A5_DWC2_RX_MAX, KM_SLEEP);
	sc->sc_rx_ring = kmem_alloc(A5_DWC2_RX_SLOTS * A5_DWC2_RX_MAX,
	    KM_SLEEP);
	sc->sc_net_si = softint_establish(SOFTINT_NET | SOFTINT_MPSAFE,
	    apple_a5_udc_net_softintr, sc);
	sc->sc_acm_si = softint_establish(SOFTINT_SERIAL,
	    apple_a5_udc_acm_softintr, sc);
	if (sc->sc_net_si == NULL || sc->sc_acm_si == NULL) {
		aprint_error_dev(self, "couldn't establish softints\n");
		goto err_cleanup;
	}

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
		goto err_cleanup;
	}

	/* Register CDC-ACM TTY character device at fixed char major 113. */
	if (apple_a5_udc_cmajor == -1) {
		devmajor_t bmajor = NODEVMAJOR;
		devmajor_t cmajor = A5_ACM_CMAJOR;
		error = devsw_attach("a5acm", NULL, &bmajor,
		    &apple_a5_udc_cdevsw, &cmajor);
		if (error != 0) {
			aprint_error_dev(self,
			    "couldn't attach ACM cdevsw major %d (%d)\n",
			    A5_ACM_CMAJOR, error);
			goto err_cleanup;
		}
		apple_a5_udc_cmajor = cmajor;
	}
	tp = sc->sc_tty = tty_alloc();
	tp->t_oproc = apple_a5_udc_tty_start;
	tp->t_param = apple_a5_udc_tty_param;
	tp->t_dev = makedev(apple_a5_udc_cmajor, device_unit(self));
	tp->t_sc = sc;
	tty_attach(tp);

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
	if_deferred_start_init(ifp, NULL);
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

	aprint_normal_dev(self,
	    "DWC2 core %#x, Ethernet address %s, ACM tty major %d\n",
	    snpsid, ether_sprintf(sc->sc_mac), apple_a5_udc_cmajor);
	aprint_normal_dev(self, "interrupting on %s\n", intrstr);
	return;

err_cleanup:
	if (sc->sc_acm_si != NULL)
		softint_disestablish(sc->sc_acm_si);
	if (sc->sc_net_si != NULL)
		softint_disestablish(sc->sc_net_si);
	kmem_free(sc->sc_rx_ring, A5_DWC2_RX_SLOTS * A5_DWC2_RX_MAX);
	kmem_free(sc->sc_rx_buf, A5_DWC2_RX_MAX);
	kmem_free(sc->sc_tx_buf, 2048);
	mutex_destroy(&sc->sc_lock);
	bus_space_unmap(sc->sc_bst, sc->sc_bsh, sc->sc_bsz);
}

CFATTACH_DECL_NEW(apple_a5_udc, sizeof(struct apple_a5_udc_softc),
    apple_a5_udc_match, apple_a5_udc_attach, NULL, NULL);
