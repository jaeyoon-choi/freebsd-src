PACKAGE=	tests

BHYVE=		${SRCTOP}/usr.sbin/bhyve

.PATH:		${BHYVE}

ATF_TESTS_C=	ufshci_test
ATF_TESTS_C+=	ufshci_fuzz
ATF_TESTS_SH+=	bhyve_test

# The device model is compiled into the tests, with fakes for the rest of bhyve.
UFSHCI_SRCS=	ufshci_test_env.c \
		config.c pci_ufshci.c pci_ufshci_dev.c \
		pci_ufshci_query.c pci_ufshci_scsi.c
# ufshci_test_env.c checks the calls between the controller and the device
# layer, and the locks that are held in them.  Several threads can fail at once.
# --wrap changes only calls from other object files.  A wrapped function must
# stay in another file than the callers to check, or the check is lost.
UFSHCI_LDFLAGS=	-Wl,--wrap=atf_tc_fail_requirement \
		-Wl,--wrap=ufs_dev_submit \
		-Wl,--wrap=ufs_dev_task_mgmt \
		-Wl,--wrap=ufs_dev_cancel \
		-Wl,--wrap=ufs_dev_reset \
		-Wl,--wrap=ufshci_task_done \
		-Wl,--wrap=ufshci_tm_done \
		-Wl,--wrap=pthread_mutex_lock \
		-Wl,--wrap=pthread_mutex_unlock
.for t in ufshci_test ufshci_fuzz
SRCS.${t}=	${t}.c ${UFSHCI_SRCS}
LIBADD.${t}=	md nv pthread
LDFLAGS.${t}=	${UFSHCI_LDFLAGS}
.endfor
# Not for one program, because both use the same objects.
CFLAGS+=	-I${BHYVE} -I${SRCTOP}/sys

# As the bhyve Makefile does.
NO_WCAST_ALIGN=
NO_WTHREAD_SAFETY=

WARNS?=		6

.include <bsd.test.mk>
