PACKAGE=	tests

BHYVE=		${SRCTOP}/usr.sbin/bhyve

.PATH:		${BHYVE}

ATF_TESTS_C=	ufshci_test
ATF_TESTS_SH+=	bhyve_test

# The device model is compiled into the test, with fakes for the rest of bhyve.
SRCS.ufshci_test=	ufshci_test.c ufshci_test_env.c \
			config.c pci_ufshci.c pci_ufshci_dev.c \
			pci_ufshci_query.c pci_ufshci_scsi.c
LIBADD.ufshci_test=	md nv pthread
# t_hold() replaces this call from the controller to the device layer.
LDFLAGS.ufshci_test=	-Wl,--wrap=ufs_dev_submit
CFLAGS.ufshci_test=	-I${BHYVE} -I${SRCTOP}/sys

# As the bhyve Makefile does.
NO_WCAST_ALIGN=
NO_WTHREAD_SAFETY=

WARNS?=		6

.include <bsd.test.mk>
