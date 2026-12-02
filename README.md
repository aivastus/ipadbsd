# iPad BSD
*BSD on iPad*

## NetBSD bring-up

- [From-scratch build & bring-up guide](docs/from-scratch-netbsd-ipad2.md) —
  complete end-to-end instructions and hardware pitfalls catalog from a clean
  NetBSD 10.2 checkout to `ssh root@netbsd.local` over Wi-Fi on an iPad 2
- [Release notes](RELEASE-NOTES.md)
- [AIC1 and the A5 timer](docs/netbsd-a5-aic-and-timer.md) — what the interrupt
  controller and clock hardware actually are, and what NetBSD needed for them
- [A5 boot payload](docs/netbsd-a5-boot-payload.md) — flat kernel image, DTB and
  the load/entry contract a loader has to honour
- [iBEC and the A5 loader hand-off](docs/netbsd-a5-loader-handoff.md) — what
  iBEC and the bundle loader leave in the registers and caches
- [First boot on hardware](docs/netbsd-a5-hardware-bringup.md) — the probe
  first, then the NetBSD bundle, and how a hang comes back
- [A5 port provenance](docs/netbsd-a5-port-provenance.md) — the port's upstream
  base, the 29 recorded files and `tools/verify-a5-port.py`

## Background research

- [Hardware and bootchain](docs/hardware.md) — A5/K94AP peripherals and the
  jailbreak/chainload options
- [Linux on the A5](docs/linux-cascadia.md) — Project Cascadia status,
  `iPad2,2` specifics, Xorg and on-screen keyboard notes
- [NetBSD feasibility and multi-boot](docs/netbsd-and-multiboot.md) — driver
  gaps, USB gadget constraint, licensing and boot architecture
- [Bring-up log](docs/session-log.md) — sanitized host setup and milestones
