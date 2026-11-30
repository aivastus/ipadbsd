/* $NetBSD$ */

/*-
 * Apple A5 (S5L8940X) PMGR clock gate.
 *
 * Each gated peripheral has one register in PMGR (0x3f100000); bits 3:0
 * hold the requested mode and bits 7:4 the actual mode, with 0xf in both
 * meaning "clock running".  The bits above are status, so a request is a
 * read-modify-write of the low nibble.
 *
 * The SDIO host is the first consumer: its gate is SDIO-WIFI at
 * 0x3f1010b8.  Without it the block at 0x30000000 reads all ones, which
 * is exactly what sdhc(4) now reports instead of attaching to.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/device.h>
#include <sys/kmem.h>
#include <sys/systm.h>

#include <dev/clk/clk_backend.h>
#include <dev/fdt/fdtvar.h>

#define	A5_PMGR_GATE_TARGET	0x0000000fU
#define	A5_PMGR_GATE_ACTUAL	0x000000f0U
#define	A5_PMGR_GATE_AUTO	0x00000100U
#define	A5_PMGR_GATE_ON		0x0000000fU
#define	A5_PMGR_GATE_POLLS	1000

struct apple_a5_clk_softc {
	device_t		sc_dev;
	int			sc_phandle;
	bus_space_tag_t		sc_bst;
	bus_space_handle_t	sc_bsh;
	struct clk_domain	sc_clkdom;
	struct clk		sc_clk;
};

static int	apple_a5_clk_match(device_t, cfdata_t, void *);
static void	apple_a5_clk_attach(device_t, device_t, void *);

static struct clk *apple_a5_clk_decode(device_t, int, const void *, size_t);

static const struct fdtbus_clock_controller_func apple_a5_clk_fdt_funcs = {
	.decode = apple_a5_clk_decode
};

static struct clk *apple_a5_clk_get(void *, const char *);
static void	apple_a5_clk_put(void *, struct clk *);
static u_int	apple_a5_clk_get_rate(void *, struct clk *);
static int	apple_a5_clk_enable(void *, struct clk *);
static int	apple_a5_clk_disable(void *, struct clk *);

static const struct clk_funcs apple_a5_clk_funcs = {
	.get = apple_a5_clk_get,
	.put = apple_a5_clk_put,
	.get_rate = apple_a5_clk_get_rate,
	.enable = apple_a5_clk_enable,
	.disable = apple_a5_clk_disable,
};

CFATTACH_DECL_NEW(apple_a5_clk, sizeof(struct apple_a5_clk_softc),
    apple_a5_clk_match, apple_a5_clk_attach, NULL, NULL);

static const struct device_compatible_entry compat_data[] = {
	{ .compat = "apple,s5l8940x-pmgr-clk-gate" },
	DEVICE_COMPAT_EOL
};

static int
apple_a5_clk_match(device_t parent, cfdata_t cf, void *aux)
{
	struct fdt_attach_args * const faa = aux;

	return of_compatible_match(faa->faa_phandle, compat_data);
}

static void
apple_a5_clk_attach(device_t parent, device_t self, void *aux)
{
	struct apple_a5_clk_softc * const sc = device_private(self);
	struct fdt_attach_args * const faa = aux;
	const int phandle = faa->faa_phandle;
	const char *name;
	bus_addr_t addr;
	bus_size_t size;
	uint32_t val;

	if (fdtbus_get_reg(phandle, 0, &addr, &size) != 0 || size < 4) {
		aprint_error(": couldn't get registers\n");
		return;
	}

	name = fdtbus_get_string(phandle, "clock-output-names");
	if (name == NULL)
		name = faa->faa_name;

	sc->sc_dev = self;
	sc->sc_phandle = phandle;
	sc->sc_bst = faa->faa_bst;
	if (bus_space_map(sc->sc_bst, addr, size, 0, &sc->sc_bsh) != 0) {
		aprint_error(": couldn't map registers\n");
		return;
	}

	sc->sc_clkdom.name = device_xname(self);
	sc->sc_clkdom.funcs = &apple_a5_clk_funcs;
	sc->sc_clkdom.priv = sc;
	sc->sc_clk.domain = &sc->sc_clkdom;
	sc->sc_clk.name = kmem_asprintf("%s", name);
	clk_attach(&sc->sc_clk);

	val = bus_space_read_4(sc->sc_bst, sc->sc_bsh, 0);

	aprint_naive("\n");
	aprint_normal(": PMGR clock gate %s (%s, %#x)\n", name,
	    val == 0xffffffffU ? "absent" :
	    (val & A5_PMGR_GATE_ACTUAL) == (A5_PMGR_GATE_ON << 4) ?
	    "on" : "off", val);

	fdtbus_register_clock_controller(self, phandle, &apple_a5_clk_fdt_funcs);
}

static struct clk *
apple_a5_clk_decode(device_t dev, int cc_phandle, const void *data,
    size_t len)
{
	struct apple_a5_clk_softc * const sc = device_private(dev);

	/* #clock-cells is 0: the gate has no index. */
	if (len != 0)
		return NULL;

	return &sc->sc_clk;
}

static struct clk *
apple_a5_clk_get(void *priv, const char *name)
{
	struct apple_a5_clk_softc * const sc = priv;

	if (strcmp(name, sc->sc_clk.name) != 0)
		return NULL;

	return &sc->sc_clk;
}

static void
apple_a5_clk_put(void *priv, struct clk *clk)
{
}

/*
 * A gate has no rate of its own; it passes the reference clock through.
 * The parent is looked up here rather than at attach because the fixed
 * clock node is a sibling that attaches after the soc bus children.
 */
static u_int
apple_a5_clk_get_rate(void *priv, struct clk *clk)
{
	struct apple_a5_clk_softc * const sc = priv;
	struct clk *parent;

	parent = fdtbus_clock_get_index(sc->sc_phandle, 0);

	return parent != NULL ? clk_get_rate(parent) : 0;
}

static int
apple_a5_clk_enable(void *priv, struct clk *clk)
{
	struct apple_a5_clk_softc * const sc = priv;
	uint32_t val;
	int i;

	const uint32_t on_mask =
	    A5_PMGR_GATE_TARGET | A5_PMGR_GATE_ACTUAL | A5_PMGR_GATE_AUTO;
	const uint32_t on_val = A5_PMGR_GATE_ON | (A5_PMGR_GATE_ON << 4);

	val = bus_space_read_4(sc->sc_bst, sc->sc_bsh, 0);
	if (val == 0xffffffffU)
		return ENXIO;
	if ((val & on_mask) == on_val)
		return 0;

	bus_space_write_4(sc->sc_bst, sc->sc_bsh, 0,
	    (val & ~(A5_PMGR_GATE_TARGET | A5_PMGR_GATE_AUTO)) |
	    A5_PMGR_GATE_ON);
	__asm volatile ("dsb" ::: "memory");

	for (i = 0; i < A5_PMGR_GATE_POLLS; i++) {
		val = bus_space_read_4(sc->sc_bst, sc->sc_bsh, 0);
		if (val == 0xffffffffU)
			return ENXIO;
		if ((val & on_mask) == on_val)
			return 0;
		delay(10);
	}

	return ETIMEDOUT;
}

static int
apple_a5_clk_disable(void *priv, struct clk *clk)
{
	struct apple_a5_clk_softc * const sc = priv;
	uint32_t val;
	int i;

	val = bus_space_read_4(sc->sc_bst, sc->sc_bsh, 0);
	bus_space_write_4(sc->sc_bst, sc->sc_bsh, 0,
	    (val & ~A5_PMGR_GATE_TARGET));
	__asm volatile ("dsb" ::: "memory");

	for (i = 0; i < A5_PMGR_GATE_POLLS; i++) {
		val = bus_space_read_4(sc->sc_bst, sc->sc_bsh, 0);
		if ((val & A5_PMGR_GATE_ACTUAL) == 0)
			return 0;
		delay(10);
	}

	return ETIMEDOUT;
}
