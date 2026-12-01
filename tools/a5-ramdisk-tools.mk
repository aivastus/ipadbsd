# $NetBSD$

NOLIBCSANITIZER=
NOSANITIZER=

.include <bsd.own.mk>
.include "${NETBSDSRCDIR}/distrib/common/Makefile.distrib"

CRUNCHBIN=	ramdisk-tools
SMALLPROG=	0
LISTS=		${.CURDIR}/list

.include "${DISTRIBDIR}/common/Makefile.crunch"
.include <bsd.prog.mk>

LIBS+=		-lkvm -lm -lutil -lprop -lipsec -ledit -lterminfo
