#!/usr/bin/env python3
"""Apply the small NetBSD changes needed by the A5 network drivers.

The changes are intentionally kept as a deterministic patch instead of a
fork of the NetBSD tree:

  * sdhcvar.h: SDHC_FLAG_FORCE_V2 and sc_vendor_data_reset
  * sdhc.c: force the 2.00 register model for the A5 host, and call the
    attachment hook after a DAT reset
  * if_bwfm_sdio.c: match the BCM4329 product, not just the firmware ID
  * bwfm.c: tolerate Apple's minioctl scan-time ioctls and retry
    wsec/auth/wpa_auth as the legacy ioctls
  * bwfmreg.h: add the legacy WPA_AUTH command IDs

The patcher is idempotent.  It refuses to guess if the expected upstream
text is missing, so an unrelated NetBSD update fails loudly instead of
silently producing a kernel without the quirks.
"""

import argparse
import pathlib
import sys


def replace_once(path: pathlib.Path, old: str, new: str, marker: str) -> bool:
    text = path.read_text()
    if marker in text:
        return False
    if old not in text:
        raise SystemExit(f"{path}: expected text not found:\n{old}")
    path.write_text(text.replace(old, new, 1))
    return True


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--src", default="/usr/src/netbsd",
                        help="NetBSD source tree (default /usr/src/netbsd)")
    args = parser.parse_args()
    src = pathlib.Path(args.src)
    sdmmc = src / "sys/dev/sdmmc"

    sdhcvar = sdmmc / "sdhcvar.h"
    sdhc = sdmmc / "sdhc.c"
    sdmmc_cis = sdmmc / "sdmmc_cis.c"
    sdmmc_io = sdmmc / "sdmmc_io.c"
    bwfm = sdmmc / "if_bwfm_sdio.c"
    bwfm_c = src / "sys/dev/ic/bwfm.c"
    bwfmreg = src / "sys/dev/ic/bwfmreg.h"
    simplefb = src / "sys/dev/fdt/simplefb.c"
    arm_simplefb = src / "sys/arch/arm/fdt/arm_simplefb.c"
    genfb = src / "sys/dev/wsfb/genfb.c"
    rasops = src / "sys/dev/rasops/rasops.c"
    exynos_uart = src / "sys/arch/arm/samsung/exynos_uart.c"
    for path in (sdhcvar, sdhc, sdmmc_cis, sdmmc_io, bwfm, bwfm_c, bwfmreg,
                 simplefb, arm_simplefb, genfb, rasops, exynos_uart):
        if not path.is_file():
            raise SystemExit(f"{path}: not found")

    changed = 0
    if replace_once(
        sdhcvar,
        "#define\tSDHC_FLAG_BROKEN_ADMA\t0x10000000 "
        "/* ADMA engine does not work */\n",
        "#define\tSDHC_FLAG_BROKEN_ADMA\t0x10000000 "
        "/* ADMA engine does not work */\n"
        "#define\tSDHC_FLAG_FORCE_V2\t0x20000000 "
        "/* force the 2.00 register model */\n",
        "SDHC_FLAG_FORCE_V2",
    ):
        changed += 1

    if "\tint (*sc_vendor_data_reset)(struct sdhc_softc *);\n" not in sdhcvar.read_text():
        if "\tvoid (*sc_vendor_data_reset)(struct sdhc_softc *);\n" in sdhcvar.read_text():
            if replace_once(
                sdhcvar,
                "\tvoid (*sc_vendor_data_reset)(struct sdhc_softc *);\n",
                "\tint (*sc_vendor_data_reset)(struct sdhc_softc *);\n",
                "int (*sc_vendor_data_reset)(struct sdhc_softc *)",
            ):
                changed += 1
        elif replace_once(
            sdhcvar,
            "\tvoid (*sc_vendor_hw_reset)(struct sdhc_softc *, "
            "struct sdhc_host *);\n",
            "\tvoid (*sc_vendor_hw_reset)(struct sdhc_softc *, "
            "struct sdhc_host *);\n"
            "\tint (*sc_vendor_data_reset)(struct sdhc_softc *);\n",
            "int (*sc_vendor_data_reset)(struct sdhc_softc *)",
        ):
            changed += 1

    if replace_once(
        sdhc,
        "\t} else {\n"
        "\t\tsdhcver = HREAD2(hp, SDHC_HOST_CTL_VERSION);\n"
        "\t}\n"
        "\taprint_normal_dev(sc->sc_dev, \"SDHC \");\n",
        "\t} else {\n"
        "\t\tsdhcver = HREAD2(hp, SDHC_HOST_CTL_VERSION);\n"
        "\t}\n"
        "\tif (ISSET(sc->sc_flags, SDHC_FLAG_FORCE_V2))\n"
        "\t\tsdhcver = (sdhcver & ~SDHC_SPEC_VERS_MASK) |\n"
        "\t\t    SDHC_SPEC_VERS_200;\n"
        "\taprint_normal_dev(sc->sc_dev, \"SDHC \");\n",
        "SDHC_FLAG_FORCE_V2",
    ):
        changed += 1

    # Remove any previous sdhc_soft_reset hook: calling CMD52/CMD53 inside
    # sdhc_soft_reset fires during initial card discovery (e.g. sdmmc_io_reset
    # CMD52 timeout before CMD5), which can wedge CMD_INHIBIT_CMD.  Instead,
    # run sc_vendor_data_reset only after a failed data transfer in
    # sdhc_exec_command().
    for old_hook in (
        "\n\tif (ISSET(mask, SDHC_RESET_DAT) && !ISSET(mask, SDHC_RESET_ALL) &&\n"
        "\t    hp->sc->sc_vendor_data_reset != NULL)\n"
        "\t\treturn hp->sc->sc_vendor_data_reset(hp->sc);\n",
        "\n\tif (mask == SDHC_RESET_DAT &&\n"
        "\t    hp->sc->sc_vendor_data_reset != NULL)\n"
        "\t\thp->sc->sc_vendor_data_reset(hp->sc);\n",
        "\n\tif (ISSET(mask, SDHC_RESET_DAT) &&\n"
        "\t    hp->sc->sc_vendor_data_reset != NULL)\n"
        "\t\thp->sc->sc_vendor_data_reset(hp->sc);\n",
    ):
        text = sdhc.read_text()
        if old_hook in text:
            sdhc.write_text(text.replace(old_hook, "", 1))
            changed += 1

    if replace_once(
        sdhc,
        "\t/*\n"
        "\t * Start the MMC command, or mark `cmd' as failed and return.\n"
        "\t */\n"
        "\terror = sdhc_start_command(hp, cmd);\n",
        "\t/*\n"
        "\t * Clear stale interrupt bits from any previous PIO transfer whose\n"
        "\t * fast path bypassed sdhc_wait_intr(SDHC_BUFFER_READ_READY).\n"
        "\t */\n"
        "\thp->intr_status = 0;\n"
        "\thp->intr_error_status = 0;\n"
        "\n"
        "\t/*\n"
        "\t * Start the MMC command, or mark `cmd' as failed and return.\n"
        "\t */\n"
        "\terror = sdhc_start_command(hp, cmd);\n",
        "hp->intr_status = 0;\n\thp->intr_error_status = 0;\n",
    ):
        changed += 1

    if replace_once(
        sdhc,
        "\tif (cmd->c_error == 0 && cmd->c_data != NULL)\n"
        "\t\tsdhc_transfer_data(hp, cmd);\n",
        "\tif (cmd->c_error == 0 && cmd->c_data != NULL) {\n"
        "\t\tsdhc_transfer_data(hp, cmd);\n"
        "\t\tif (cmd->c_error != 0 &&\n"
        "\t\t    hp->sc->sc_vendor_data_reset != NULL)\n"
        "\t\t\t(void)hp->sc->sc_vendor_data_reset(hp->sc);\n"
        "\t}\n",
        "if (cmd->c_error != 0 &&\n\t\t    hp->sc->sc_vendor_data_reset != NULL)",
    ):
        changed += 1

    if replace_once(
        sdhc,
        "\tcase SDMMC_SIGNAL_VOLTAGE_180:\n"
        "\t\tif (hp->sc->sc_vendor_signal_voltage != NULL) {\n"
        "\t\t\terror = hp->sc->sc_vendor_signal_voltage(hp->sc,\n"
        "\t\t\t    signal_voltage);\n"
        "\t\t\tif (error != 0)\n"
        "\t\t\t\tbreak;\n"
        "\t\t}\n"
        "\t\tif (!ISSET(hp->sc->sc_flags, SDHC_FLAG_USDHC))\n"
        "\t\t\tHSET2(hp, SDHC_HOST_CTL2, SDHC_1_8V_SIGNAL_EN);\n"
        "\t\tbreak;\n"
        "\tcase SDMMC_SIGNAL_VOLTAGE_330:\n"
        "\t\tif (!ISSET(hp->sc->sc_flags, SDHC_FLAG_USDHC))\n"
        "\t\t\tHCLR2(hp, SDHC_HOST_CTL2, SDHC_1_8V_SIGNAL_EN);\n",
        "\tcase SDMMC_SIGNAL_VOLTAGE_180:\n"
        "\t\tif (hp->sc->sc_vendor_signal_voltage != NULL) {\n"
        "\t\t\terror = hp->sc->sc_vendor_signal_voltage(hp->sc,\n"
        "\t\t\t    signal_voltage);\n"
        "\t\t\tif (error != 0)\n"
        "\t\t\t\tbreak;\n"
        "\t\t}\n"
        "\t\tif (hp->specver >= SDHC_SPEC_VERS_300 &&\n"
        "\t\t    !ISSET(hp->sc->sc_flags, SDHC_FLAG_USDHC))\n"
        "\t\t\tHSET2(hp, SDHC_HOST_CTL2, SDHC_1_8V_SIGNAL_EN);\n"
        "\t\tbreak;\n"
        "\tcase SDMMC_SIGNAL_VOLTAGE_330:\n"
        "\t\tif (hp->specver >= SDHC_SPEC_VERS_300 &&\n"
        "\t\t    !ISSET(hp->sc->sc_flags, SDHC_FLAG_USDHC))\n"
        "\t\t\tHCLR2(hp, SDHC_HOST_CTL2, SDHC_1_8V_SIGNAL_EN);\n",
        "if (hp->specver >= SDHC_SPEC_VERS_300 &&\n\t\t    !ISSET(hp->sc->sc_flags, SDHC_FLAG_USDHC))\n\t\t\tHCLR2(hp, SDHC_HOST_CTL2, SDHC_1_8V_SIGNAL_EN);",
    ):
        changed += 1

    if replace_once(
        simplefb,
        '\tprop_dictionary_set_bool(dict, "is_console", is_console);\n',
        '\tprop_dictionary_set_bool(dict, "is_console", is_console);\n'
        '\tif (of_hasprop(phandle, "rotate-cw"))\n'
        '\t\tprop_dictionary_set_bool(dict, "rotate-cw", true);\n',
        'of_hasprop(phandle, "rotate-cw")',
    ):
        changed += 1

    if replace_once(
        arm_simplefb,
        "\tbool\t\tsc_swapped;\n"
        "\tbool\t\tsc_10bit;\n",
        "\tbool\t\tsc_swapped;\n"
        "\tbool\t\tsc_10bit;\n"
        "\tbool\t\tsc_rotate_cw;\n",
        "sc_rotate_cw;",
    ):
        changed += 1

    if replace_once(
        arm_simplefb,
        "\tri->ri_flg = RI_CENTER | RI_FULLCLEAR | RI_CLEAR;\n",
        "\tri->ri_flg = RI_CENTER | RI_FULLCLEAR | RI_CLEAR;\n"
        "\tif (sc->sc_rotate_cw)\n"
        "\t\tri->ri_flg |= RI_ROTATE_CW;\n",
        "if (sc->sc_rotate_cw)\n\t\tri->ri_flg |= RI_ROTATE_CW;",
    ):
        changed += 1

    if replace_once(
        arm_simplefb,
        "\tsc->sc_swapped = swapped;\n"
        "\tsc->sc_10bit = is_10bit;\n",
        "\tsc->sc_swapped = swapped;\n"
        "\tsc->sc_10bit = is_10bit;\n"
        '\tsc->sc_rotate_cw = of_hasprop(phandle, "rotate-cw");\n',
        'sc->sc_rotate_cw = of_hasprop(phandle, "rotate-cw");',
    ):
        changed += 1

    if replace_once(
        genfb,
        "\tbool is_bgr, is_swapped, is_10bit;\n",
        "\tbool is_bgr, is_swapped, is_10bit, rotate_cw;\n",
        "is_10bit, rotate_cw;",
    ):
        changed += 1

    if replace_once(
        genfb,
        "\tri->ri_flg = RI_CENTER;\n"
        "\tif (scp->sc_want_clear)\n"
        "\t\tri->ri_flg |= RI_FULLCLEAR;\n",
        "\tri->ri_flg = RI_CENTER;\n"
        "\trotate_cw = false;\n"
        '\tprop_dictionary_get_bool(device_properties(sc->sc_dev),\n'
        '\t    "rotate-cw", &rotate_cw);\n'
        "\tif (rotate_cw)\n"
        "\t\tri->ri_flg |= RI_ROTATE_CW;\n"
        "\tif (scp->sc_want_clear)\n"
        "\t\tri->ri_flg |= RI_FULLCLEAR;\n",
        "if (rotate_cw)\n\t\tri->ri_flg |= RI_ROTATE_CW;",
    ):
        changed += 1

    if replace_once(
        rasops,
        "\tif ((attr & WSATTR_UNDERLINE) != 0) {\n"
        "\t\theight = ri->ri_font->fontheight;\n"
        "\n"
        "\t\trp = (uint16_t *)(ri->ri_bits + col * ri->ri_yscale +\n"
        "\t\t    (ri->ri_rows - row - 1) * ri->ri_xscale);\n"
        "\n"
        "\t\tfg = (uint16_t)ATTR_FG(ri, attr);\n"
        "\n"
        "\t\twhile (height--) {\n"
        "\t\t\t*rp = fg;\n"
        "\t\t\tDELTA(rp, ri->ri_stride, uint16_t *);\n"
        "\t\t}\n"
        "\t}\n",
        "\tif ((attr & WSATTR_UNDERLINE) != 0) {\n"
        "\t\theight = ri->ri_font->fontheight;\n"
        "\t\tif (ri->ri_depth == 32) {\n"
        "\t\t\tuint32_t fg32 = (uint32_t)ATTR_FG(ri, attr);\n"
        "\t\t\tuint32_t *rp32 = (uint32_t *)(ri->ri_bits +\n"
        "\t\t\t    col * ri->ri_yscale +\n"
        "\t\t\t    (ri->ri_rows - row - 1) * ri->ri_xscale);\n"
        "\t\t\twhile (height--) {\n"
        "\t\t\t\t*rp32 = fg32;\n"
        "\t\t\t\tDELTA(rp32, ri->ri_stride, uint32_t *);\n"
        "\t\t\t}\n"
        "\t\t} else {\n"
        "\t\t\trp = (uint16_t *)(ri->ri_bits + col * ri->ri_yscale +\n"
        "\t\t\t    (ri->ri_rows - row - 1) * ri->ri_xscale);\n"
        "\t\t\tfg = (uint16_t)ATTR_FG(ri, attr);\n"
        "\t\t\twhile (height--) {\n"
        "\t\t\t\t*rp = fg;\n"
        "\t\t\t\tDELTA(rp, ri->ri_stride, uint16_t *);\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n",
        "if (ri->ri_depth == 32) {\n\t\t\tuint32_t fg32",
    ):
        changed += 1

    if replace_once(
        rasops,
        "static void\n"
        "rasops_erasecols_rotated_cw(void *cookie, int row, int col, int num, long attr)\n"
        "{\n"
        "\tstruct rasops_info *ri = (struct rasops_info *)cookie;\n"
        "\tint i;\n"
        "\n"
        "\tfor (i = col; i < col + num; i++)\n"
        "\t\tri->ri_ops.putchar(cookie, row, i, ' ', attr);\n"
        "}\n",
        "static void\n"
        "rasops_erasecols_rotated_cw(void *cookie, int row, int col, int num, long attr)\n"
        "{\n"
        "\tstruct rasops_info *ri = (struct rasops_info *)cookie;\n"
        "\tvoid (*pc)(void *, int, int, u_int, long) =\n"
        "\t    (ri->ri_flg & RI_ROTATE_CW) ? rasops_putchar_rotated_cw :\n"
        "\t    rasops_putchar_rotated_ccw;\n"
        "\tint i;\n"
        "\n"
        "\tfor (i = col; i < col + num; i++)\n"
        "\t\tpc(cookie, row, i, ' ', attr);\n"
        "}\n",
        "pc(cookie, row, i, ' ', attr);",
    ):
        changed += 1

    if replace_once(
        rasops,
        "static void\n"
        "rasops_eraserows_rotated_cw(void *cookie, int row, int num, long attr)\n"
        "{\n"
        "\tstruct rasops_info *ri = (struct rasops_info *)cookie;\n"
        "\tint col, rn;\n"
        "\n"
        "\tfor (rn = row; rn < row + num; rn++)\n"
        "\t\tfor (col = 0; col < ri->ri_cols; col++)\n"
        "\t\t\tri->ri_ops.putchar(cookie, rn, col, ' ', attr);\n"
        "}\n",
        "static void\n"
        "rasops_eraserows_rotated_cw(void *cookie, int row, int num, long attr)\n"
        "{\n"
        "\tstruct rasops_info *ri = (struct rasops_info *)cookie;\n"
        "\tvoid (*pc)(void *, int, int, u_int, long) =\n"
        "\t    (ri->ri_flg & RI_ROTATE_CW) ? rasops_putchar_rotated_cw :\n"
        "\t    rasops_putchar_rotated_ccw;\n"
        "\tint col, rn;\n"
        "\n"
        "\tfor (rn = row; rn < row + num; rn++)\n"
        "\t\tfor (col = 0; col < ri->ri_cols; col++)\n"
        "\t\t\tpc(cookie, rn, col, ' ', attr);\n"
        "}\n",
        "pc(cookie, rn, col, ' ', attr);",
    ):
        changed += 1

    if replace_once(
        sdmmc_cis,
        "\t\tfor (i = 0; i < 4; i++) {\n"
        "\t\t\tsf->cis.cis1_info[i] = p;\n"
        "\t\t\tp += strlen(p) + 1;\n"
        "\t\t}\n"
        "\t}\n"
        "}\n",
        "\t\tfor (i = 0; i < 4; i++) {\n"
        "\t\t\tsf->cis.cis1_info[i] = p;\n"
        "\t\t\tp += strlen(p) + 1;\n"
        "\t\t}\n"
        "\t}\n"
        "\n"
        "\t/*\n"
        "\t * Apple's BCM4329 SDIO module omits CISTPL_FUNCE from its common\n"
        "\t * CIS, leaving tran_speed == 0.  Default to 25 MHz Default Speed\n"
        "\t * so sdmmc_io_init() does not shut off the bus clock.\n"
        "\t */\n"
        "\tif (sf->number == 0 &&\n"
        "\t    sf->cis.manufacturer == SDMMC_VENDOR_BROADCOM &&\n"
        "\t    sf->cis.product == SDMMC_PRODUCT_BROADCOM_BCM4329 &&\n"
        "\t    sf->csd.tran_speed == 0) {\n"
        "\t\tsf->csd.tran_speed = 25000;\n"
        "\t}\n"
        "}\n",
        "Apple's BCM4329 SDIO module omits CISTPL_FUNCE",
    ):
        changed += 1

    if replace_once(
        sdmmc_io,
        "\t\treg = sdmmc_io_read_1(sf, SD_IO_CCCR_HIGH_SPEED);\n"
        "\t\tif (reg & CCCR_HIGH_SPEED_SHS) {\n",
        "\t\treg = sdmmc_io_read_1(sf, SD_IO_CCCR_HIGH_SPEED);\n"
        "\t\tif ((reg & CCCR_HIGH_SPEED_SHS) &&\n"
        "\t\t    ISSET(sc->sc_caps, SMC_CAPS_SD_HIGHSPEED)) {\n",
        "if ((reg & CCCR_HIGH_SPEED_SHS) &&\n\t\t    ISSET(sc->sc_caps, SMC_CAPS_SD_HIGHSPEED))",
    ):
        changed += 1

    if replace_once(
        bwfm,
        "\t\tSDMMC_VENDOR_BROADCOM,\n"
        "\t\tSDMMC_PRODUCT_BROADCOM_BCM4330,\n"
        "\t\tSDMMC_CIS_BROADCOM_BCM4330\n",
        "\t\tSDMMC_VENDOR_BROADCOM,\n"
        "\t\tSDMMC_PRODUCT_BROADCOM_BCM4329,\n"
        "\t\tSDMMC_CIS_BROADCOM_BCM4329\n"
        "\t},\n"
        "\t{\n"
        "\t\tSDMMC_VENDOR_BROADCOM,\n"
        "\t\tSDMMC_PRODUCT_BROADCOM_BCM4330,\n"
        "\t\tSDMMC_CIS_BROADCOM_BCM4330\n",
        "SDMMC_PRODUCT_BROADCOM_BCM4329",
    ):
        changed += 1

    if replace_once(
        bwfm,
        "\tsdmmc_io_set_blocklen(sc->sc_sf[1], 64);\n"
        "\tsdmmc_io_set_blocklen(sc->sc_sf[2], 512);\n",
        "\tif (sdmmc_io_set_blocklen(sc->sc_sf[1], 64) != 0 ||\n"
        "\t    sdmmc_io_set_blocklen(sc->sc_sf[2],\n"
        "\t    saa->sf->sc->sc_fn0->cis.product ==\n"
        "\t    SDMMC_PRODUCT_BROADCOM_BCM4329 ? 128 : 512) != 0) {\n"
        "\t\taprint_error_dev(self, \"cannot set SDIO block length\\n\");\n"
        "\t\tgoto err;\n"
        "\t}\n",
        "SDMMC_PRODUCT_BROADCOM_BCM4329 ? 128 : 512",
    ):
        changed += 1

    if replace_once(
        bwfm,
        "\tbwfm_sdio_dev_write(sc, SDPCMD_HOSTINTMASK,\n"
        "\t    SDPCMD_INTSTATUS_HMB_SW_MASK | SDPCMD_INTSTATUS_CHIPACTIVE);\n",
        "\tif (bwfm->sc_chip.ch_chip == BRCM_CC_4329_CHIP_ID) {\n"
        "\t\tbwfm_sdio_dev_write(sc, BWFM_SDPCMD_INTSTATUS, 0xffffffffU);\n"
        "\t\tbwfm_sdio_dev_write(sc, SDPCMD_HOSTINTMASK,\n"
        "\t\t    SDPCMD_INTSTATUS_HMB_SW_MASK);\n"
        "\t} else {\n"
        "\t\tbwfm_sdio_dev_write(sc, SDPCMD_HOSTINTMASK,\n"
        "\t\t    SDPCMD_INTSTATUS_HMB_SW_MASK | SDPCMD_INTSTATUS_CHIPACTIVE);\n"
        "\t}\n",
        "if (bwfm->sc_chip.ch_chip == BRCM_CC_4329_CHIP_ID) {\n\t\tbwfm_sdio_dev_write(sc, BWFM_SDPCMD_INTSTATUS, 0xffffffffU);",
    ):
        changed += 1

    if replace_once(
        bwfm,
        "\tintstat = bwfm_sdio_dev_read(sc, BWFM_SDPCMD_INTSTATUS);\n"
        "\tDPRINTF((\"%s: intstat 0x%\" PRIx32 \"\\n\", DEVNAME(sc), intstat));\n",
        "\tintstat = bwfm_sdio_dev_read(sc, BWFM_SDPCMD_INTSTATUS);\n"
        "\tif (sc->sc_sc.sc_chip.ch_chip == BRCM_CC_4329_CHIP_ID)\n"
        "\t\tintstat &= ~SDPCMD_INTSTATUS_CHIPACTIVE;\n"
        "\tDPRINTF((\"%s: intstat 0x%\" PRIx32 \"\\n\", DEVNAME(sc), intstat));\n",
        "intstat &= ~SDPCMD_INTSTATUS_CHIPACTIVE;",
    ):
        changed += 1

    if replace_once(
        bwfm,
        "\tbwfm_sdio_write_1(sc, BWFM_SDIO_WATERMARK, 8);\n",
        "\tif (bwfm->sc_chip.ch_chip == BRCM_CC_4329_CHIP_ID) {\n"
        "\t\tbwfm_sdio_write_1(sc, BWFM_SDIO_WATERMARK, 48);\n"
        "\t\treg = bwfm_sdio_read_1(sc, BWFM_SDIO_DEVICE_CTL);\n"
        "\t\tbwfm_sdio_write_1(sc, BWFM_SDIO_DEVICE_CTL, reg | 0x10);\n"
        "\t\tbwfm_sdio_write_1(sc, BWFM_SDIO_FUNC1_MESBUSYCTRL, 80 | 0x80);\n"
        "\t} else {\n"
        "\t\tbwfm_sdio_write_1(sc, BWFM_SDIO_WATERMARK, 8);\n"
        "\t}\n",
        "BWFM_SDIO_FUNC1_MESBUSYCTRL, 80 | 0x80",
    ):
        changed += 1

    if replace_once(
        bwfm,
        "\t/* Zero-pad to either block-size or 4-byte alignment. */\n"
        "\tif (len > 512 && (len % 512) != 0)\n"
        "\t\troundto = 512;\n"
        "\telse\n"
        "\t\troundto = 4;\n"
        "\n"
        "\tKASSERT(roundup(len, roundto) <= sc->sc_bounce_size);\n"
        "\n"
        "\thwhdr = (void *)sc->sc_bounce_buf;\n"
        "\thwhdr->frmlen = htole16(len);\n"
        "\thwhdr->cksum = htole16(~len);\n"
        "\n"
        "\tswhdr = (void *)&hwhdr[1];\n"
        "\tswhdr->seqnr = sc->sc_tx_seq++;\n"
        "\tswhdr->chanflag = BWFM_SDIO_SWHDR_CHANNEL_CONTROL;\n",
        "\t/* Zero-pad to either block-size or 4-byte alignment. */\n"
        "\t{\n"
        "\t\tsize_t blklen = sc->sc_sf[2]->blklen ? sc->sc_sf[2]->blklen : 512;\n"
        "\t\tif (len > blklen && (len % blklen) != 0)\n"
        "\t\t\troundto = blklen;\n"
        "\t\telse\n"
        "\t\t\troundto = 4;\n"
        "\t}\n"
        "\n"
        "\tKASSERT(roundup(len, roundto) <= sc->sc_bounce_size);\n"
        "\n"
        "\thwhdr = (void *)sc->sc_bounce_buf;\n"
        "\thwhdr->frmlen = htole16(len);\n"
        "\thwhdr->cksum = htole16(~len);\n"
        "\n"
        "\tswhdr = (void *)&hwhdr[1];\n"
        "\tswhdr->seqnr = sc->sc_tx_seq++;\n"
        "\tswhdr->chanflag = BWFM_SDIO_SWHDR_CHANNEL_CONTROL;\n",
        "size_t blklen = sc->sc_sf[2]->blklen ? sc->sc_sf[2]->blklen : 512;\n\t\tif (len > blklen && (len % blklen) != 0)\n\t\t\troundto = blklen;\n\t\telse\n\t\t\troundto = 4;\n\t}\n\n\tKASSERT(roundup(len, roundto) <= sc->sc_bounce_size);\n\n\thwhdr = (void *)sc->sc_bounce_buf;\n\thwhdr->frmlen = htole16(len);\n\thwhdr->cksum = htole16(~len);\n\n\tswhdr = (void *)&hwhdr[1];\n\tswhdr->seqnr = sc->sc_tx_seq++;\n\tswhdr->chanflag = BWFM_SDIO_SWHDR_CHANNEL_CONTROL;",
    ):
        changed += 1

    if replace_once(
        bwfm,
        "\t/* Zero-pad to either block-size or 4-byte alignment. */\n"
        "\tif (len > 512 && (len % 512) != 0)\n"
        "\t\troundto = 512;\n"
        "\telse\n"
        "\t\troundto = 4;\n"
        "\n"
        "\tKASSERT(roundup(len, roundto) <= sc->sc_bounce_size);\n"
        "\n"
        "\thwhdr = (void *)sc->sc_bounce_buf;\n"
        "\thwhdr->frmlen = htole16(len);\n"
        "\thwhdr->cksum = htole16(~len);\n"
        "\n"
        "\tswhdr = (void *)&hwhdr[1];\n"
        "\tswhdr->seqnr = sc->sc_tx_seq++;\n"
        "\tswhdr->chanflag = BWFM_SDIO_SWHDR_CHANNEL_DATA;\n",
        "\t/* Zero-pad to either block-size or 4-byte alignment. */\n"
        "\t{\n"
        "\t\tsize_t blklen = sc->sc_sf[2]->blklen ? sc->sc_sf[2]->blklen : 512;\n"
        "\t\tif (len > blklen && (len % blklen) != 0)\n"
        "\t\t\troundto = blklen;\n"
        "\t\telse\n"
        "\t\t\troundto = 4;\n"
        "\t}\n"
        "\n"
        "\tKASSERT(roundup(len, roundto) <= sc->sc_bounce_size);\n"
        "\n"
        "\thwhdr = (void *)sc->sc_bounce_buf;\n"
        "\thwhdr->frmlen = htole16(len);\n"
        "\thwhdr->cksum = htole16(~len);\n"
        "\n"
        "\tswhdr = (void *)&hwhdr[1];\n"
        "\tswhdr->seqnr = sc->sc_tx_seq++;\n"
        "\tswhdr->chanflag = BWFM_SDIO_SWHDR_CHANNEL_DATA;\n",
        "size_t blklen = sc->sc_sf[2]->blklen ? sc->sc_sf[2]->blklen : 512;\n\t\tif (len > blklen && (len % blklen) != 0)\n\t\t\troundto = blklen;\n\t\telse\n\t\t\troundto = 4;\n\t}\n\n\tKASSERT(roundup(len, roundto) <= sc->sc_bounce_size);\n\n\thwhdr = (void *)sc->sc_bounce_buf;\n\thwhdr->frmlen = htole16(len);\n\thwhdr->cksum = htole16(~len);\n\n\tswhdr = (void *)&hwhdr[1];\n\tswhdr->seqnr = sc->sc_tx_seq++;\n\tswhdr->chanflag = BWFM_SDIO_SWHDR_CHANNEL_DATA;",
    ):
        changed += 1

    if replace_once(
        bwfm,
        "\tif (bwfm_nvram_convert(nvram, nvlen, &nvsize)) {\n"
        "\t\taprint_error_dev(bwfm->sc_dev,\n"
        "\t\t    \"unable to convert %s file\\n\",\n"
        "\t\t    bwfm_firmware_description(BWFM_FILETYPE_NVRAM));\n"
        "\t\tgoto err;\n"
        "\t}\n"
        "\n"
        "\tsc->sc_alp_only = true;\n"
        "\tif (bwfm_sdio_load_microcode(sc, ucode, ucsize, nvram, nvsize) != 0) {\n"
        "\t\taprint_error_dev(bwfm->sc_dev, \"could not load microcode\\n\");\n"
        "\t\tgoto err;\n"
        "\t}\n"
        "\tsc->sc_alp_only = false;\n",
        "\t{\n"
        "\t\t/*\n"
        "\t\t * bwfm_nvram_convert appends up to 4 bytes of NUL padding\n"
        "\t\t * plus a 4-byte length token in place.  Compact NVRAM files\n"
        "\t\t * with no comments (like Apple's BCM4329) need 8 bytes of\n"
        "\t\t * scratch headroom.\n"
        "\t\t */\n"
        "\t\tu_char *nvbuf;\n"
        "\t\tint ucerr;\n"
        "\t\tif (nvlen > 1024 * 1024) {\n"
        "\t\t\taprint_error_dev(bwfm->sc_dev,\n"
        "\t\t\t    \"%s file too large (%zu bytes)\\n\",\n"
        "\t\t\t    bwfm_firmware_description(BWFM_FILETYPE_NVRAM),\n"
        "\t\t\t    nvlen);\n"
        "\t\t\tgoto err;\n"
        "\t\t}\n"
        "\t\tnvbuf = kmem_alloc(nvlen + 8, KM_SLEEP);\n"
        "\t\tmemcpy(nvbuf, nvram, nvlen);\n"
        "\t\tmemset(nvbuf + nvlen, '\\n', 8);\n"
        "\t\tif (bwfm_nvram_convert(nvbuf, nvlen + 8, &nvsize)) {\n"
        "\t\t\tkmem_free(nvbuf, nvlen + 8);\n"
        "\t\t\taprint_error_dev(bwfm->sc_dev,\n"
        "\t\t\t    \"unable to convert %s file\\n\",\n"
        "\t\t\t    bwfm_firmware_description(BWFM_FILETYPE_NVRAM));\n"
        "\t\t\tgoto err;\n"
        "\t\t}\n"
        "\t\tsc->sc_alp_only = true;\n"
        "\t\tucerr = bwfm_sdio_load_microcode(sc, ucode, ucsize,\n"
        "\t\t    nvbuf, nvsize);\n"
        "\t\tkmem_free(nvbuf, nvlen + 8);\n"
        "\t\tsc->sc_alp_only = false;\n"
        "\t\tif (ucerr != 0) {\n"
        "\t\t\taprint_error_dev(bwfm->sc_dev,\n"
        "\t\t\t    \"could not load microcode\\n\");\n"
        "\t\t\tgoto err;\n"
        "\t\t}\n"
        "\t}\n",
        "nvbuf = kmem_alloc(nvlen + 8, KM_SLEEP);",
    ):
        changed += 1

    if replace_once(
        bwfm,
        "\t\tif (*src == '\\r' || *src == ' ')\n"
        "\t\t\tcontinue;\n",
        "\t\tif (*src == '\\r')\n"
        "\t\t\tcontinue;\n",
        "if (*src == '\\r')\n\t\t\tcontinue;",
    ):
        changed += 1

    if replace_once(
        bwfmreg,
        "/* Agent registers */\n",
        "/* Sonics Silicon Backplane (SB) configuration registers */\n"
        "#define BWFM_SB_IMSTATE\t\t\t\t0x0F90\n"
        "#define  BWFM_SB_IMSTATE_IBE\t\t\t\t0x00020000\n"
        "#define  BWFM_SB_IMSTATE_TO\t\t\t\t0x00040000\n"
        "#define  BWFM_SB_IMSTATE_BUSY\t\t\t\t0x01800000\n"
        "#define  BWFM_SB_IMSTATE_REJECT\t\t\t\t0x02000000\n"
        "#define BWFM_SB_TMSLOW\t\t\t\t0x0F98\n"
        "#define  BWFM_SB_TMSLOW_RESET\t\t\t\t0x00000001\n"
        "#define  BWFM_SB_TMSLOW_REJECT\t\t\t\t0x00000002\n"
        "#define  BWFM_SB_TMSLOW_REJECT_23\t\t\t0x00000004\n"
        "#define  BWFM_SB_TMSLOW_CLOCK\t\t\t\t0x00010000\n"
        "#define  BWFM_SB_TMSLOW_FGC\t\t\t\t0x00020000\n"
        "#define BWFM_SB_TMSHIGH\t\t\t\t0x0F9C\n"
        "#define  BWFM_SB_TMSHIGH_SERR\t\t\t\t0x00000001\n"
        "#define  BWFM_SB_TMSHIGH_BUSY\t\t\t\t0x00000004\n"
        "#define BWFM_SB_IDLOW\t\t\t\t0x0FF8\n"
        "#define  BWFM_SB_IDLOW_INITIATOR\t\t\t0x00000080\n"
        "#define BWFM_SB_IDHIGH\t\t\t\t0x0FFC\n"
        "#define  BWFM_SB_IDHIGH_RCLO\t\t\t\t0x0000000F\n"
        "#define  BWFM_SB_IDHIGH_RCHI\t\t\t\t0x00007000\n"
        "#define  BWFM_SB_IDHIGH_RCHI_SHIFT\t\t\t8\n"
        "\n"
        "/* Agent registers */\n",
        "BWFM_SB_TMSLOW",
    ):
        changed += 1

    if replace_once(
        bwfmreg,
        "#define BWFM_C_GET_WSEC\t\t\t\t133\n"
        "#define BWFM_C_SET_WSEC\t\t\t\t134\n",
        "#define BWFM_C_GET_WSEC\t\t\t\t133\n"
        "#define BWFM_C_SET_WSEC\t\t\t\t134\n"
        "#define BWFM_C_GET_WPA_AUTH\t\t\t164\n"
        "#define BWFM_C_SET_WPA_AUTH\t\t\t165\n",
        "BWFM_C_SET_WPA_AUTH",
    ):
        changed += 1

    if replace_once(
        bwfm_c,
        "int\t bwfm_chip_ai_isup(struct bwfm_softc *, struct bwfm_core *);\n",
        "int\t bwfm_chip_sb_isup(struct bwfm_softc *, struct bwfm_core *);\n"
        "void\t bwfm_chip_sb_disable(struct bwfm_softc *, struct bwfm_core *,\n"
        "\t     uint32_t, uint32_t);\n"
        "void\t bwfm_chip_sb_reset(struct bwfm_softc *, struct bwfm_core *,\n"
        "\t     uint32_t, uint32_t, uint32_t);\n"
        "int\t bwfm_chip_sb_add_core(struct bwfm_softc *, uint16_t, uint32_t);\n"
        "int\t bwfm_chip_ai_isup(struct bwfm_softc *, struct bwfm_core *);\n",
        "bwfm_chip_sb_isup(struct bwfm_softc *",
    ):
        changed += 1

    if replace_once(
        bwfm_c,
        "\tcase BWFM_CHIP_CHIPID_TYPE_SOCI_SB:\n"
        "\t\tprintf(\"%s: SoC interconnect SB not implemented\\n\",\n"
        "\t\t    DEVNAME(sc));\n"
        "\t\treturn 1;\n",
        "\tcase BWFM_CHIP_CHIPID_TYPE_SOCI_SB:\n"
        "\t\tif (sc->sc_chip.ch_chip != BRCM_CC_4329_CHIP_ID) {\n"
        "\t\t\tprintf(\"%s: SoC interconnect SB chip 0x%x not supported\\n\",\n"
        "\t\t\t    DEVNAME(sc), sc->sc_chip.ch_chip);\n"
        "\t\t\treturn 1;\n"
        "\t\t}\n"
        "\t\tsc->sc_chip.ch_core_isup = bwfm_chip_sb_isup;\n"
        "\t\tsc->sc_chip.ch_core_disable = bwfm_chip_sb_disable;\n"
        "\t\tsc->sc_chip.ch_core_reset = bwfm_chip_sb_reset;\n"
        "\t\tif (bwfm_chip_sb_add_core(sc, BWFM_AGENT_CORE_CHIPCOMMON,\n"
        "\t\t    BWFM_CHIP_BASE) != 0 ||\n"
        "\t\t    bwfm_chip_sb_add_core(sc, BWFM_AGENT_CORE_SDIO_DEV,\n"
        "\t\t    0x18011000) != 0 ||\n"
        "\t\t    bwfm_chip_sb_add_core(sc, BWFM_AGENT_INTERNAL_MEM,\n"
        "\t\t    0x18003000) != 0 ||\n"
        "\t\t    bwfm_chip_sb_add_core(sc, BWFM_AGENT_CORE_ARM_CM3,\n"
        "\t\t    0x18002000) != 0 ||\n"
        "\t\t    bwfm_chip_sb_add_core(sc, BWFM_AGENT_CORE_80211,\n"
        "\t\t    0x18001000) != 0)\n"
        "\t\t\treturn 1;\n"
        "\t\tbreak;\n",
        "sc->sc_chip.ch_core_isup = bwfm_chip_sb_isup;",
    ):
        changed += 1

    if replace_once(
        bwfm_c,
        "/* Functions for the AI interconnect */\n",
        "/* Functions for the SB interconnect (BCM4329) */\n"
        "int\n"
        "bwfm_chip_sb_add_core(struct bwfm_softc *sc, uint16_t id, uint32_t base)\n"
        "{\n"
        "\tstruct bwfm_core *core;\n"
        "\tuint32_t idhigh;\n"
        "\n"
        "\tidhigh = sc->sc_buscore_ops->bc_read(sc, base + BWFM_SB_IDHIGH);\n"
        "\tif (idhigh == 0xffffffffU) {\n"
        "\t\tprintf(\"%s: SB core 0x%x at 0x%x unreadable\\n\",\n"
        "\t\t    DEVNAME(sc), id, base);\n"
        "\t\treturn 1;\n"
        "\t}\n"
        "\tcore = kmem_alloc(sizeof(*core), KM_SLEEP);\n"
        "\tcore->co_id = id;\n"
        "\tcore->co_base = base;\n"
        "\tcore->co_wrapbase = 0;\n"
        "\tcore->co_rev = (((idhigh & BWFM_SB_IDHIGH_RCHI) >>\n"
        "\t    BWFM_SB_IDHIGH_RCHI_SHIFT) | (idhigh & BWFM_SB_IDHIGH_RCLO));\n"
        "\tLIST_INSERT_HEAD(&sc->sc_chip.ch_list, core, co_link);\n"
        "\treturn 0;\n"
        "}\n"
        "\n"
        "int\n"
        "bwfm_chip_sb_isup(struct bwfm_softc *sc, struct bwfm_core *core)\n"
        "{\n"
        "\tuint32_t reg;\n"
        "\n"
        "\treg = sc->sc_buscore_ops->bc_read(sc, core->co_base + BWFM_SB_TMSLOW);\n"
        "\treg &= BWFM_SB_TMSLOW_RESET | BWFM_SB_TMSLOW_REJECT |\n"
        "\t    BWFM_SB_TMSLOW_REJECT_23 | BWFM_SB_TMSLOW_CLOCK;\n"
        "\treturn reg == BWFM_SB_TMSLOW_CLOCK;\n"
        "}\n"
        "\n"
        "void\n"
        "bwfm_chip_sb_disable(struct bwfm_softc *sc, struct bwfm_core *core,\n"
        "    uint32_t prereset, uint32_t reset)\n"
        "{\n"
        "\tuint32_t base = core->co_base;\n"
        "\tuint32_t val;\n"
        "\tint i;\n"
        "\n"
        "\t(void)prereset;\n"
        "\t(void)reset;\n"
        "\n"
        "\tval = sc->sc_buscore_ops->bc_read(sc, base + BWFM_SB_TMSLOW);\n"
        "\tif (val & BWFM_SB_TMSLOW_RESET)\n"
        "\t\treturn;\n"
        "\n"
        "\tif ((val & BWFM_SB_TMSLOW_CLOCK) != 0) {\n"
        "\t\tsc->sc_buscore_ops->bc_write(sc, base + BWFM_SB_TMSLOW,\n"
        "\t\t    val | BWFM_SB_TMSLOW_REJECT);\n"
        "\t\t(void)sc->sc_buscore_ops->bc_read(sc, base + BWFM_SB_TMSLOW);\n"
        "\t\tdelay(1);\n"
        "\t\tfor (i = 10000; i > 0; i--) {\n"
        "\t\t\tif ((sc->sc_buscore_ops->bc_read(sc,\n"
        "\t\t\t    base + BWFM_SB_TMSHIGH) &\n"
        "\t\t\t    BWFM_SB_TMSHIGH_BUSY) == 0)\n"
        "\t\t\t\tbreak;\n"
        "\t\t\tdelay(10);\n"
        "\t\t}\n"
        "\t\tif (i == 0)\n"
        "\t\t\tprintf(\"%s: SB core 0x%x busy timeout\\n\",\n"
        "\t\t\t    DEVNAME(sc), core->co_id);\n"
        "\n"
        "\t\tval = sc->sc_buscore_ops->bc_read(sc, base + BWFM_SB_IDLOW);\n"
        "\t\tif (val & BWFM_SB_IDLOW_INITIATOR) {\n"
        "\t\t\tval = sc->sc_buscore_ops->bc_read(sc,\n"
        "\t\t\t    base + BWFM_SB_IMSTATE);\n"
        "\t\t\tval |= BWFM_SB_IMSTATE_REJECT;\n"
        "\t\t\tsc->sc_buscore_ops->bc_write(sc,\n"
        "\t\t\t    base + BWFM_SB_IMSTATE, val);\n"
        "\t\t\t(void)sc->sc_buscore_ops->bc_read(sc,\n"
        "\t\t\t    base + BWFM_SB_IMSTATE);\n"
        "\t\t\tdelay(1);\n"
        "\t\t\tfor (i = 10000; i > 0; i--) {\n"
        "\t\t\t\tif ((sc->sc_buscore_ops->bc_read(sc,\n"
        "\t\t\t\t    base + BWFM_SB_IMSTATE) &\n"
        "\t\t\t\t    BWFM_SB_IMSTATE_BUSY) == 0)\n"
        "\t\t\t\t\tbreak;\n"
        "\t\t\t\tdelay(10);\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\n"
        "\t\tval = BWFM_SB_TMSLOW_FGC | BWFM_SB_TMSLOW_CLOCK |\n"
        "\t\t    BWFM_SB_TMSLOW_REJECT | BWFM_SB_TMSLOW_RESET;\n"
        "\t\tsc->sc_buscore_ops->bc_write(sc, base + BWFM_SB_TMSLOW, val);\n"
        "\t\t(void)sc->sc_buscore_ops->bc_read(sc, base + BWFM_SB_TMSLOW);\n"
        "\t\tdelay(10);\n"
        "\n"
        "\t\tval = sc->sc_buscore_ops->bc_read(sc, base + BWFM_SB_IDLOW);\n"
        "\t\tif (val & BWFM_SB_IDLOW_INITIATOR) {\n"
        "\t\t\tval = sc->sc_buscore_ops->bc_read(sc,\n"
        "\t\t\t    base + BWFM_SB_IMSTATE);\n"
        "\t\t\tval &= ~BWFM_SB_IMSTATE_REJECT;\n"
        "\t\t\tsc->sc_buscore_ops->bc_write(sc,\n"
        "\t\t\t    base + BWFM_SB_IMSTATE, val);\n"
        "\t\t}\n"
        "\t}\n"
        "\n"
        "\tsc->sc_buscore_ops->bc_write(sc, base + BWFM_SB_TMSLOW,\n"
        "\t    BWFM_SB_TMSLOW_REJECT | BWFM_SB_TMSLOW_RESET);\n"
        "\tdelay(1);\n"
        "}\n"
        "\n"
        "void\n"
        "bwfm_chip_sb_reset(struct bwfm_softc *sc, struct bwfm_core *core,\n"
        "    uint32_t prereset, uint32_t reset, uint32_t postreset)\n"
        "{\n"
        "\tuint32_t base = core->co_base;\n"
        "\tuint32_t val;\n"
        "\n"
        "\t(void)prereset;\n"
        "\t(void)reset;\n"
        "\t(void)postreset;\n"
        "\n"
        "\tbwfm_chip_sb_disable(sc, core, 0, 0);\n"
        "\n"
        "\tsc->sc_buscore_ops->bc_write(sc, base + BWFM_SB_TMSLOW,\n"
        "\t    BWFM_SB_TMSLOW_FGC | BWFM_SB_TMSLOW_CLOCK |\n"
        "\t    BWFM_SB_TMSLOW_RESET);\n"
        "\t(void)sc->sc_buscore_ops->bc_read(sc, base + BWFM_SB_TMSLOW);\n"
        "\tdelay(1);\n"
        "\n"
        "\tval = sc->sc_buscore_ops->bc_read(sc, base + BWFM_SB_TMSHIGH);\n"
        "\tif (val & BWFM_SB_TMSHIGH_SERR)\n"
        "\t\tsc->sc_buscore_ops->bc_write(sc, base + BWFM_SB_TMSHIGH, 0);\n"
        "\n"
        "\tval = sc->sc_buscore_ops->bc_read(sc, base + BWFM_SB_IMSTATE);\n"
        "\tif (val & (BWFM_SB_IMSTATE_IBE | BWFM_SB_IMSTATE_TO)) {\n"
        "\t\tval &= ~(BWFM_SB_IMSTATE_IBE | BWFM_SB_IMSTATE_TO);\n"
        "\t\tsc->sc_buscore_ops->bc_write(sc, base + BWFM_SB_IMSTATE, val);\n"
        "\t}\n"
        "\n"
        "\tsc->sc_buscore_ops->bc_write(sc, base + BWFM_SB_TMSLOW,\n"
        "\t    BWFM_SB_TMSLOW_FGC | BWFM_SB_TMSLOW_CLOCK);\n"
        "\t(void)sc->sc_buscore_ops->bc_read(sc, base + BWFM_SB_TMSLOW);\n"
        "\tdelay(1);\n"
        "\n"
        "\tsc->sc_buscore_ops->bc_write(sc, base + BWFM_SB_TMSLOW,\n"
        "\t    BWFM_SB_TMSLOW_CLOCK);\n"
        "\t(void)sc->sc_buscore_ops->bc_read(sc, base + BWFM_SB_TMSLOW);\n"
        "\tdelay(1);\n"
        "}\n"
        "\n"
        "/* Functions for the AI interconnect */\n",
        "/* Functions for the SB interconnect (BCM4329) */",
    ):
        changed += 1

    if replace_once(
        bwfm_c,
        "\tcore = bwfm_chip_get_core(sc, BWFM_AGENT_CORE_CHIPCOMMON);\n"
        "\tsc->sc_chip.ch_cc_caps = sc->sc_buscore_ops->bc_read(sc,\n"
        "\t    core->co_base + BWFM_CHIP_REG_CAPABILITIES);\n"
        "\tsc->sc_chip.ch_cc_caps_ext = sc->sc_buscore_ops->bc_read(sc,\n"
        "\t    core->co_base + BWFM_CHIP_REG_CAPABILITIES_EXT);\n",
        "\tcore = bwfm_chip_get_core(sc, BWFM_AGENT_CORE_CHIPCOMMON);\n"
        "\tsc->sc_chip.ch_cc_caps = sc->sc_buscore_ops->bc_read(sc,\n"
        "\t    core->co_base + BWFM_CHIP_REG_CAPABILITIES);\n"
        "\tif (core->co_rev >= 35)\n"
        "\t\tsc->sc_chip.ch_cc_caps_ext = sc->sc_buscore_ops->bc_read(sc,\n"
        "\t\t    core->co_base + BWFM_CHIP_REG_CAPABILITIES_EXT);\n"
        "\telse\n"
        "\t\tsc->sc_chip.ch_cc_caps_ext = 0;\n",
        "if (core->co_rev >= 35)\n\t\tsc->sc_chip.ch_cc_caps_ext =",
    ):
        changed += 1

    if replace_once(
        bwfm_c,
        '\tif (bwfm_fwvar_var_set_data(sc, "join_pref", join_pref,\n'
        '\t    sizeof(join_pref))) {\n'
        '\t\tprintf("%s: could not set join pref\\n", DEVNAME(sc));\n'
        '\t\treturn EIO;\n'
        '\t}\n',
        '\tif (bwfm_fwvar_var_set_data(sc, "join_pref", join_pref,\n'
        '\t    sizeof(join_pref)))\n'
        '\t\tprintf("%s: join pref not set; firmware default kept\\n",\n'
        '\t\t    DEVNAME(sc));\n',
        "join pref not set; firmware default kept",
    ):
        changed += 1

    if replace_once(
        bwfm_c,
        "\tif (bwfm_fwvar_cmd_set_int(sc, BWFM_C_SET_SCAN_CHANNEL_TIME,\n"
        "\t    BWFM_DEFAULT_SCAN_CHANNEL_TIME)) {\n"
        "\t\tprintf(\"%s: could not set scan channel time\\n\", DEVNAME(sc));\n"
        "\t\treturn EIO;\n"
        "\t}\n"
        "\tif (bwfm_fwvar_cmd_set_int(sc, BWFM_C_SET_SCAN_UNASSOC_TIME,\n"
        "\t    BWFM_DEFAULT_SCAN_UNASSOC_TIME)) {\n"
        "\t\tprintf(\"%s: could not set scan unassoc time\\n\", DEVNAME(sc));\n"
        "\t\treturn EIO;\n"
        "\t}\n"
        "\tif (bwfm_fwvar_cmd_set_int(sc, BWFM_C_SET_SCAN_PASSIVE_TIME,\n"
        "\t    BWFM_DEFAULT_SCAN_PASSIVE_TIME)) {\n"
        "\t\tprintf(\"%s: could not set scan passive time\\n\", DEVNAME(sc));\n"
        "\t\treturn EIO;\n"
        "\t}\n",
        "\tif (bwfm_fwvar_cmd_set_int(sc, BWFM_C_SET_SCAN_CHANNEL_TIME,\n"
        "\t    BWFM_DEFAULT_SCAN_CHANNEL_TIME))\n"
        "\t\tDPRINTF((\"%s: scan channel time not set; firmware default kept\\n\",\n"
        "\t\t    DEVNAME(sc)));\n"
        "\tif (bwfm_fwvar_cmd_set_int(sc, BWFM_C_SET_SCAN_UNASSOC_TIME,\n"
        "\t    BWFM_DEFAULT_SCAN_UNASSOC_TIME))\n"
        "\t\tDPRINTF((\"%s: scan unassoc time not set; firmware default kept\\n\",\n"
        "\t\t    DEVNAME(sc)));\n"
        "\tif (bwfm_fwvar_cmd_set_int(sc, BWFM_C_SET_SCAN_PASSIVE_TIME,\n"
        "\t    BWFM_DEFAULT_SCAN_PASSIVE_TIME))\n"
        "\t\tDPRINTF((\"%s: scan passive time not set; firmware default kept\\n\",\n"
        "\t\t    DEVNAME(sc)));\n",
        "scan channel time not set; firmware default kept",
    ):
        changed += 1

    if replace_once(
        bwfm_c,
        "int\n"
        "bwfm_fwvar_cmd_set_int(struct bwfm_softc *sc, int cmd, uint32_t data)\n"
        "{\n"
        "\tdata = htole32(data);\n"
        "\treturn bwfm_fwvar_cmd_set_data(sc, cmd, &data, sizeof(data));\n"
        "}\n"
        "\n"
        "int\n"
        "bwfm_fwvar_var_get_data(struct bwfm_softc *sc, const char *name, "
        "void *data, size_t len)\n",
        "int\n"
        "bwfm_fwvar_cmd_set_int(struct bwfm_softc *sc, int cmd, uint32_t data)\n"
        "{\n"
        "\tdata = htole32(data);\n"
        "\treturn bwfm_fwvar_cmd_set_data(sc, cmd, &data, sizeof(data));\n"
        "}\n"
        "\n"
        "/*\n"
        " * Apple's BCM4329 firmware is a minioctl build: some settings that\n"
        " * newer firmware takes as iovars are accepted only as the ioctls\n"
        " * they started out as.  Try the ioctl when the iovar fails; other\n"
        " * iovars keep the original error.\n"
        " */\n"
        "static int\n"
        "bwfm_fwvar_legacy_cmd(struct bwfm_softc *sc, const char *name, "
        "void *data, size_t len, bool set)\n"
        "{\n"
        "\tint cmd;\n"
        "\n"
        "\tif (len != sizeof(uint32_t))\n"
        "\t\treturn EOPNOTSUPP;\n"
        "\n"
        "\tif (strcmp(name, \"wsec\") == 0)\n"
        "\t\tcmd = set ? BWFM_C_SET_WSEC : BWFM_C_GET_WSEC;\n"
        "\telse if (strcmp(name, \"auth\") == 0)\n"
        "\t\tcmd = set ? BWFM_C_SET_AUTH : BWFM_C_GET_AUTH;\n"
        "\telse if (strcmp(name, \"wpa_auth\") == 0)\n"
        "\t\tcmd = set ? BWFM_C_SET_WPA_AUTH : BWFM_C_GET_WPA_AUTH;\n"
        "\telse\n"
        "\t\treturn EOPNOTSUPP;\n"
        "\n"
        "\tif (set)\n"
        "\t\treturn bwfm_fwvar_cmd_set_data(sc, cmd, data, len);\n"
        "\treturn bwfm_fwvar_cmd_get_data(sc, cmd, data, len);\n"
        "}\n"
        "\n"
        "int\n"
        "bwfm_fwvar_var_get_data(struct bwfm_softc *sc, const char *name, "
        "void *data, size_t len)\n",
        "BWFM_C_SET_WPA_AUTH",
    ):
        changed += 1

    if replace_once(
        bwfm_c,
        "\tret = bwfm_fwvar_cmd_get_data(sc, BWFM_C_GET_VAR,\n"
        "\t    buf, strlen(name) + 1 + len);\n"
        "\tmemcpy(data, buf, len);\n"
        "\tkmem_free(buf, strlen(name) + 1 + len);\n"
        "\treturn ret;\n"
        "}\n",
        "\tret = bwfm_fwvar_cmd_get_data(sc, BWFM_C_GET_VAR,\n"
        "\t    buf, strlen(name) + 1 + len);\n"
        "\tif (ret == 0)\n"
        "\t\tmemcpy(data, buf, len);\n"
        "\telse if (bwfm_fwvar_legacy_cmd(sc, name, data, len, false) == 0)\n"
        "\t\tret = 0;\n"
        "\tkmem_free(buf, strlen(name) + 1 + len);\n"
        "\treturn ret;\n"
        "}\n",
        "bwfm_fwvar_legacy_cmd(sc, name, data, len, false)",
    ):
        changed += 1

    if replace_once(
        bwfm_c,
        "\tret = bwfm_fwvar_cmd_set_data(sc, BWFM_C_SET_VAR,\n"
        "\t    buf, strlen(name) + 1 + len);\n"
        "\tkmem_free(buf, strlen(name) + 1 + len);\n"
        "\treturn ret;\n"
        "}\n",
        "\tret = bwfm_fwvar_cmd_set_data(sc, BWFM_C_SET_VAR,\n"
        "\t    buf, strlen(name) + 1 + len);\n"
        "\tif (ret != 0 &&\n"
        "\t    bwfm_fwvar_legacy_cmd(sc, name, data, len, true) == 0)\n"
        "\t\tret = 0;\n"
        "\tkmem_free(buf, strlen(name) + 1 + len);\n"
        "\treturn ret;\n"
        "}\n",
        "bwfm_fwvar_legacy_cmd(sc, name, data, len, true)",
    ):
        changed += 1

    # exynos_uart.c: defer clock/IRQ establish to config_interrupts() so the
    # s5l UART attaches as console even before appleintc0 / fclock0 attach.
    if replace_once(
        exynos_uart,
        "static int\texynos_uart_intr(void *);\n",
        "static int\texynos_uart_intr(void *);\n"
        "static void exynos_uart_intr_establish(device_t);\n",
        "exynos_uart_intr_establish(device_t)",
    ):
        changed += 1

    if replace_once(
        exynos_uart,
        "\tvoid *sc_ih;\n"
        "\n"
        "\tbool sc_console;\n",
        "\tvoid *sc_ih;\n"
        "\tint sc_phandle;\n"
        "\n"
        "\tbool sc_console;\n",
        "int sc_phandle;",
    ):
        changed += 1

    if replace_once(
        exynos_uart,
        "\tchar intrstr[128];\n"
        "\tstruct clk *clk_uart, *clk_uart_baud0;\n"
        "\tstruct tty *tp;\n",
        "\tstruct tty *tp;\n",
        "config_interrupts(self, exynos_uart_intr_establish)",
    ):
        changed += 1

    if replace_once(
        exynos_uart,
        "\tif (!fdtbus_intr_str(phandle, 0, intrstr, sizeof(intrstr))) {\n"
        "\t\taprint_error(\": failed to decode interrupt\\n\");\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tclk_uart = fdtbus_clock_get(phandle, \"uart\");\n"
        "\tif (clk_uart == NULL || clk_enable(clk_uart) != 0) {\n"
        "\t\taprint_error(\": failed to enable uart clock\\n\");\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tclk_uart_baud0 = fdtbus_clock_get(phandle, \"clk_uart_baud0\");\n"
        "\tif (clk_uart_baud0 == NULL || clk_enable(clk_uart_baud0) != 0) {\n"
        "\t\taprint_error(\": failed to enable clk_uart_baud0 clock\\n\");\n"
        "\t\treturn;\n"
        "\t}\n",
        "",
        "config_interrupts(self, exynos_uart_intr_establish)",
    ):
        changed += 1

    if replace_once(
        exynos_uart,
        "\tsc->sc_conf = of_compatible_lookup(phandle, compat_data)->data;\n"
        "\tmutex_init(&sc->sc_lock, MUTEX_DEFAULT, IPL_HIGH);\n",
        "\tsc->sc_conf = of_compatible_lookup(phandle, compat_data)->data;\n"
        "\tsc->sc_phandle = phandle;\n"
        "\tmutex_init(&sc->sc_lock, MUTEX_DEFAULT, IPL_HIGH);\n",
        "sc->sc_phandle = phandle;",
    ):
        changed += 1

    if replace_once(
        exynos_uart,
        "\tsc->sc_freq = clk_get_rate(clk_uart_baud0);\n"
        "\n"
        "\tsc->sc_ih = fdtbus_intr_establish_xname(phandle, 0, IPL_SERIAL,\n"
        "\t    0, exynos_uart_intr, sc, device_xname(self));\n"
        "\tif (sc->sc_ih == NULL) {\n"
        "\t\taprint_error(\": failed to establish interrupt on %s\\n\",\n"
        "\t\t    intrstr);\n"
        "\t\treturn;\n"
        "\t}\n",
        "\t/*\n"
        "\t * The interrupt controller is another child of simplebus and may\n"
        "\t * not have attached yet, so decoding the interrupt here fails and\n"
        "\t * the tty would never attach.  Defer both to config_interrupts(),\n"
        "\t * which runs after autoconfiguration.\n"
        "\t */\n"
        "\tsc->sc_ih = NULL;\n"
        "\tconfig_interrupts(self, exynos_uart_intr_establish);\n",
        "config_interrupts(self, exynos_uart_intr_establish);",
    ):
        changed += 1

    if replace_once(
        exynos_uart,
        "\tucon = UCON_TOINT | UCON_ERRINT |\n"
        "\t    UCON_TXMODE_INT | UCON_RXMODE_INT;\n"
        "\tWR4(sc, SSCOM_UCON, ucon);\n",
        "\tucon = UCON_TOINT | UCON_ERRINT | UCON_TXMODE_INT;\n"
        "\tWR4(sc, SSCOM_UCON, ucon);\n",
        "ucon = UCON_TOINT | UCON_ERRINT | UCON_TXMODE_INT;\n\tWR4(sc, SSCOM_UCON, ucon);",
    ):
        changed += 1

    if replace_once(
        exynos_uart,
        "\taprint_normal_dev(self, \"interrupting on %s\\n\", intrstr);\n"
        "}\n"
        "\n"
        "static int\n"
        "exynos_uart_cngetc",
        "}\n"
        "\n"
        "static int\n"
        "exynos_uart_cngetc",
        "/* A handler exists now, so receive interrupts can be enabled. */",
    ):
        changed += 1

    if replace_once(
        exynos_uart,
        "static int\n"
        "exynos_uart_intr(void *priv)\n",
        "static void\n"
        "exynos_uart_intr_establish(device_t self)\n"
        "{\n"
        "\tstruct exynos_uart_softc * const sc = device_private(self);\n"
        "\tchar intrstr[128];\n"
        "\tuint32_t ucon;\n"
        "\n"
        "\tstruct clk *clk_uart, *clk_uart_baud0;\n"
        "\n"
        "\tclk_uart = fdtbus_clock_get(sc->sc_phandle, \"uart\");\n"
        "\tif (clk_uart == NULL || clk_enable(clk_uart) != 0) {\n"
        "\t\taprint_error_dev(self, \"failed to enable uart clock\\n\");\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tclk_uart_baud0 = fdtbus_clock_get(sc->sc_phandle, \"clk_uart_baud0\");\n"
        "\tif (clk_uart_baud0 == NULL || clk_enable(clk_uart_baud0) != 0) {\n"
        "\t\taprint_error_dev(self, \"failed to enable clk_uart_baud0 clock\\n\");\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tsc->sc_freq = clk_get_rate(clk_uart_baud0);\n"
        "\n"
        "\tif (!fdtbus_intr_str(sc->sc_phandle, 0, intrstr, sizeof(intrstr))) {\n"
        "\t\taprint_error_dev(self, \"failed to decode interrupt\\n\");\n"
        "\t\treturn;\n"
        "\t}\n"
        "\n"
        "\tsc->sc_ih = fdtbus_intr_establish_xname(sc->sc_phandle, 0, IPL_SERIAL,\n"
        "\t    0, exynos_uart_intr, sc, device_xname(self));\n"
        "\tif (sc->sc_ih == NULL) {\n"
        "\t\taprint_error_dev(self, \"failed to establish interrupt on %s\\n\",\n"
        "\t\t    intrstr);\n"
        "\t\treturn;\n"
        "\t}\n"
        "\n"
        "\t/* A handler exists now, so receive interrupts can be enabled. */\n"
        "\tucon = UCON_TOINT | UCON_ERRINT | UCON_TXMODE_INT | UCON_RXMODE_INT;\n"
        "\tif (sc->sc_conf->type == EXYNOS_UART_SAMSUNG)\n"
        "\t\tucon |= __SHIFTIN(3, UCON_RXTO);\n"
        "\tWR4(sc, SSCOM_UCON, ucon);\n"
        "\n"
        "\taprint_normal_dev(self, \"interrupting on %s\\n\", intrstr);\n"
        "}\n"
        "\n"
        "static int\n"
        "exynos_uart_intr(void *priv)\n",
        "exynos_uart_intr_establish(device_t self)",
    ):
        changed += 1

    print(f"apple-a5-net: {changed} file(s) changed under {sdmmc}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
