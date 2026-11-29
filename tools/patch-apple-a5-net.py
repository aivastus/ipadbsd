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
    bwfm = sdmmc / "if_bwfm_sdio.c"
    bwfm_c = src / "sys/dev/ic/bwfm.c"
    bwfmreg = src / "sys/dev/ic/bwfmreg.h"
    for path in (sdhcvar, sdhc, bwfm, bwfm_c, bwfmreg):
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

    if replace_once(
        sdhcvar,
        "\tvoid (*sc_vendor_hw_reset)(struct sdhc_softc *, "
        "struct sdhc_host *);\n",
        "\tvoid (*sc_vendor_hw_reset)(struct sdhc_softc *, "
        "struct sdhc_host *);\n"
        "\tvoid (*sc_vendor_data_reset)(struct sdhc_softc *);\n",
        "sc_vendor_data_reset",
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

    if replace_once(
        sdhc,
        "\tif (ISSET(hp->sc->sc_flags, SDHC_FLAG_ENHANCED)) {\n"
        "\t\tHSET4(hp, SDHC_DMA_CTL, SDHC_DMA_SNOOP);\n"
        "\t}\n"
        "\n"
        "\treturn 0;\n"
        "}\n",
        "\tif (ISSET(hp->sc->sc_flags, SDHC_FLAG_ENHANCED)) {\n"
        "\t\tHSET4(hp, SDHC_DMA_CTL, SDHC_DMA_SNOOP);\n"
        "\t}\n"
        "\n"
        "\tif (ISSET(mask, SDHC_RESET_DAT) &&\n"
        "\t    hp->sc->sc_vendor_data_reset != NULL)\n"
        "\t\thp->sc->sc_vendor_data_reset(hp->sc);\n"
        "\n"
        "\treturn 0;\n"
        "}\n",
        "sc_vendor_data_reset(hp->sc)",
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
        "\t\tprintf(\"%s: scan channel time not set; firmware default kept\\n\",\n"
        "\t\t    DEVNAME(sc));\n"
        "\tif (bwfm_fwvar_cmd_set_int(sc, BWFM_C_SET_SCAN_UNASSOC_TIME,\n"
        "\t    BWFM_DEFAULT_SCAN_UNASSOC_TIME))\n"
        "\t\tprintf(\"%s: scan unassoc time not set; firmware default kept\\n\",\n"
        "\t\t    DEVNAME(sc));\n"
        "\tif (bwfm_fwvar_cmd_set_int(sc, BWFM_C_SET_SCAN_PASSIVE_TIME,\n"
        "\t    BWFM_DEFAULT_SCAN_PASSIVE_TIME))\n"
        "\t\tprintf(\"%s: scan passive time not set; firmware default kept\\n\",\n"
        "\t\t    DEVNAME(sc));\n",
        "firmware default kept",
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

    print(f"apple-a5-net: {changed} file(s) changed under {sdmmc}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
