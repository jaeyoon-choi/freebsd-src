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
# ufshci_test_env.c checks the calls between the controller and the device
# layer.  --wrap changes only calls from other object files.  A wrapped function
# must stay in another file than the callers to check, or the check is lost.
LDFLAGS.ufshci_test=	-Wl,--wrap=ufs_dev_submit \
			-Wl,--wrap=ufs_dev_task_mgmt \
			-Wl,--wrap=ufs_dev_cancel \
			-Wl,--wrap=ufs_dev_reset \
			-Wl,--wrap=ufshci_task_done \
			-Wl,--wrap=ufshci_tm_done
CFLAGS.ufshci_test=	-I${BHYVE} -I${SRCTOP}/sys

# As the bhyve Makefile does.
NO_WCAST_ALIGN=
NO_WTHREAD_SAFETY=

WARNS?=		6

.include <bsd.test.mk>
