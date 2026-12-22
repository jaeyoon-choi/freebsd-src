PACKAGE=	tests

BHYVE=		${SRCTOP}/usr.sbin/bhyve

.PATH:		${BHYVE}

ATF_TESTS_C=	ufshci_test
ATF_TESTS_SH+=	bhyve_test

# The device model is compiled into the test, with fakes for the rest of bhyve.
SRCS.ufshci_test=	ufshci_test.c ufshci_test_env.c \
			config.c pci_ufshci.c
LIBADD.ufshci_test=	nv pthread
CFLAGS.ufshci_test=	-I${BHYVE} -I${SRCTOP}/sys

# As the bhyve Makefile does.
NO_WCAST_ALIGN=
NO_WTHREAD_SAFETY=

WARNS?=		6

.include <bsd.test.mk>
