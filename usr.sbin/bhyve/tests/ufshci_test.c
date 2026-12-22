/*-
 * Copyright (c) 2026 Samsung Electronics Co., Ltd.
 * Written by Jaeyoon Choi
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * Tests of the ufshci device model.  They use the register offsets and bits of
 * the standard as numbers, without the names in ufshci_reg.h.  The model uses
 * this header, so the tests can also find a mistake in it.  The structures and
 * codes in ufshci.h are shared with the model, so a wrong value there can stay
 * hidden.
 */

#include <sys/param.h>
#include <sys/endian.h>

#include <atf-c.h>
#include <pthread.h>
#include <pthread_np.h>
#include <string.h>
#include <time.h>

#include "ufshci_test_env.h"

ATF_TC_WITHOUT_HEAD(pci_identity);
ATF_TC_BODY(pci_identity, tc)
{
	struct pci_devinst *pi;
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	pi = t->pi;

	ATF_CHECK_EQ(0xFB5D, pci_get_cfgdata16(pi, PCIR_VENDOR));
	ATF_CHECK_EQ(0x0F50, pci_get_cfgdata16(pi, PCIR_DEVICE));
	ATF_CHECK_EQ(0x01, pci_get_cfgdata8(pi, PCIR_CLASS));
	ATF_CHECK_EQ(0x09, pci_get_cfgdata8(pi, PCIR_SUBCLASS));
	ATF_CHECK_EQ(0x01, pci_get_cfgdata8(pi, PCIR_PROGIF));
	ATF_CHECK_EQ(65536, t_bar_size(t, 0));
	ATF_CHECK_EQ(PCIBAR_MEM64, pi->pi_bar[0].type);
	ATF_CHECK_EQ(4, pci_msix_table_bar(pi));
	ATF_CHECK_EQ(1, pi->pi_msix.table_count);
	ATF_CHECK_EQ(1, pi->pi_msi.maxmsgnum);
	ATF_CHECK_EQ(1, pci_get_cfgdata8(pi, PCIR_INTPIN));
}

ATF_TC_WITHOUT_HEAD(reg_reset_values);
ATF_TC_BODY(reg_reset_values, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);

	ATF_CHECK_EQ(0x01871F1F, t_rd(t, 0x00));	/* CAP */
	ATF_CHECK_EQ(0, t_rd(t, 0x04));			/* MCQCAP */
	ATF_CHECK_EQ(0x00000410, t_rd(t, 0x08));	/* VER 4.1 */
	ATF_CHECK_EQ(0, t_rd(t, 0x20));			/* IS */
	ATF_CHECK_EQ(0, t_rd(t, 0x30));			/* HCS */
	ATF_CHECK_EQ(0, t_rd(t, 0x34));			/* HCE */
}

/* The model supports only 4-byte aligned accesses. */
ATF_TC_WITHOUT_HEAD(reg_access_size);
ATF_TC_BODY(reg_access_size, tc)
{
	struct pci_devinst *pi;
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	pi = t->pi;

	pi->pi_d->pe_barwrite(pi, 0, 0x18, 2, 0xffff);
	ATF_CHECK_EQ(0, t_rd(t, 0x18));			/* AHIT unchanged */
	ATF_CHECK_EQ(0, pi->pi_d->pe_barread(pi, 0, 0x08, 2));
	ATF_CHECK_EQ(0, pi->pi_d->pe_barread(pi, 0, 0x02, 4));	/* in CAP */
	/* 1Ah is in the same dword slot as AHIT. */
	pi->pi_d->pe_barwrite(pi, 0, 0x1a, 4, 0xffffffff);
	ATF_CHECK_EQ(0, t_rd(t, 0x18));

	t_wr(t, 0x18, 0x1c01);
	ATF_CHECK_EQ(0x1c01, t_rd(t, 0x18));
}

ATF_TC_WITHOUT_HEAD(reg_read_only);
ATF_TC_BODY(reg_read_only, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);

	t_wr(t, 0x00, 0);
	ATF_CHECK_EQ(0x01871F1F, t_rd(t, 0x00));
	t_wr(t, 0x300, 0xffffffff);
	ATF_CHECK_EQ(0x4, t_rd(t, 0x300));		/* 2DWPRDTEN */
	t_wr(t, 0x18, 0xffffffff);
	ATF_CHECK_EQ(0x1fff, t_rd(t, 0x18));		/* AHIT */
}

ATF_TC_WITHOUT_HEAD(pcireg_override);
ATF_TC_BODY(pcireg_override, tc)
{
	struct tctx *t;

	t = t_new("pcireg.vendor=0x144d,pcireg.device=0xc00c");
	ATF_REQUIRE(t != NULL);

	ATF_CHECK_EQ(0x144d, pci_get_cfgdata16(t->pi, PCIR_VENDOR));
	ATF_CHECK_EQ(0xc00c, pci_get_cfgdata16(t->pi, PCIR_DEVICE));
}

/* UFSHCI 5.3.4, 5.3.5 and 7.1.1 */
ATF_TC_WITHOUT_HEAD(hce_enable);
ATF_TC_BODY(hce_enable, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);

	/* No UIC command is taken while the controller is disabled. */
	t_wr(t, 0x90, 0x16);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_rd(t, 0x30));

	t_wr(t, 0x34, 1);
	ATF_CHECK_EQ(1, t_rd(t, 0x34));
	ATF_CHECK_EQ(0x8, t_rd(t, 0x30));		/* UCRDY */

	t_wr(t, 0x24, 0xffffffff);
	ATF_CHECK_EQ(0x003f1fff, t_rd(t, 0x24));	/* reserved bits */
	t_wr(t, 0x24, 1u << 10);
	t_wr(t, 0x18, 0x1c01);
	t_wr(t, 0x90, 0x16);
	/* Writing 1 again has no effect. */
	t_wr(t, 0x34, 1);
	ATF_CHECK_EQ(1u << 10, t_rd(t, 0x20));
	ATF_CHECK_EQ(1u << 10, t_rd(t, 0x24));
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));

	t_wr(t, 0x34, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x34));
	ATF_CHECK_EQ(0, t_rd(t, 0x30));
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_rd(t, 0x24));
	ATF_CHECK_EQ(0, t_rd(t, 0x18));
	ATF_CHECK_EQ(0, t_rd(t, 0x90));
	ATF_CHECK_EQ(0x01871F1F, t_rd(t, 0x00));
	ATF_CHECK_EQ(0x00000410, t_rd(t, 0x08));
}

/* UFSHCI 5.6.1 to 5.6.4 and 7.1.1 */
ATF_TC_WITHOUT_HEAD(link_startup);
ATF_TC_BODY(link_startup, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_wr(t, 0x34, 1);

	t_wr(t, 0x98, 0xff);
	t_wr(t, 0x90, 0x16);
	ATF_CHECK_EQ(1u << 10, t_rd(t, 0x20));		/* UCCS */
	ATF_CHECK_EQ(0, t_rd(t, 0x98) & 0xff);
	/* DP, UTRLRDY, UTMRLRDY, UCRDY */
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));

	/* IS bits are cleared by writing 1. */
	t_wr(t, 0x20, 0);
	t_wr(t, 0x20, ~(1u << 10));
	ATF_CHECK_EQ(1u << 10, t_rd(t, 0x20));
	t_wr(t, 0x20, 1u << 10);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
}

ATF_TC_WITHOUT_HEAD(dme_get);
ATF_TC_BODY(dme_get, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_wr(t, 0x9c, 0);
	t_wr(t, 0x94, 0x1587u << 16);		/* PA_MaxRxHSGear */
	t_wr(t, 0x98, 0xff);
	t_wr(t, 0x90, 0x01);
	ATF_CHECK_EQ(5, t_rd(t, 0x9c));
	ATF_CHECK_EQ(0, t_rd(t, 0x98) & 0xff);

	t_wr(t, 0x9c, 0);
	t_wr(t, 0x94, 0x1520u << 16);		/* PA_AvailTxDataLanes */
	t_wr(t, 0x90, 0x01);
	ATF_CHECK_EQ(2, t_rd(t, 0x9c));
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x1540u << 16, 0));
	ATF_CHECK_EQ(2, t_rd(t, 0x9c));

	/* The peer's PA_TActivate is apart from the local one. */
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x15a8u << 16, 0));
	ATF_CHECK_EQ(2, t_rd(t, 0x9c));
	ATF_CHECK_EQ(0, t_uic(t, 0x04, 0x15a8u << 16, 9));
	ATF_CHECK_EQ(0, t_uic(t, 0x03, 0x15a8u << 16, 0));
	ATF_CHECK_EQ(9, t_rd(t, 0x9c));
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x15a8u << 16, 0));
	ATF_CHECK_EQ(2, t_rd(t, 0x9c));

	/* A controller reset restores the values. */
	t_wr(t, 0x34, 0);
	t_up(t);
	ATF_CHECK_EQ(0, t_uic(t, 0x03, 0x15a8u << 16, 0));
	ATF_CHECK_EQ(2, t_rd(t, 0x9c));
}

/* UFSHCI 5.6.3: PEER_COMMUNICATION_FAILURE while HCS.DP is 0 */
ATF_TC_WITHOUT_HEAD(dme_peer_link);
ATF_TC_BODY(dme_peer_link, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_wr(t, 0x34, 1);

	ATF_CHECK_EQ(8, t_uic(t, 0x03, 0x15a8u << 16, 5));
	ATF_CHECK_EQ(5, t_rd(t, 0x9c));
	ATF_CHECK_EQ(8, t_uic(t, 0x04, 0x15a8u << 16, 9));
	/* Nothing reaches the peer, so the attribute does not matter. */
	ATF_CHECK_EQ(8, t_uic(t, 0x03, 0xffffu << 16, 0));
	ATF_CHECK_EQ(8, t_uic(t, 0x04, 0x1587u << 16, 1));

	/* The local attributes need no link. */
	ATF_CHECK_EQ(0, t_uic(t, 0x02, 0x15a8u << 16, 7));
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x15a8u << 16, 0));
	ATF_CHECK_EQ(7, t_rd(t, 0x9c));

	ATF_CHECK_EQ(0, t_uic(t, 0x16, 0, 0));
	ATF_CHECK_EQ(0, t_uic(t, 0x03, 0x15a8u << 16, 0));
	ATF_CHECK_EQ(2, t_rd(t, 0x9c));
	ATF_CHECK_EQ(1, t_uic(t, 0x03, 0xffffu << 16, 0));
}

ATF_TC_WITHOUT_HEAD(dme_errors);
ATF_TC_BODY(dme_errors, tc)
{
	/* The first three are optional, 5.6.1.  05h is reserved. */
	static const uint8_t bad_ops[] = {
		UFSHCI_DME_POWER_ON, UFSHCI_DME_POWER_OFF,
		UFSHCI_DME_TEST_MODE, 0x05
	};
	/* Lanes, gear, versions and PA_Granularity */
	static const uint16_t read_only[] = {
		0x1520, 0x1540, 0x1561, 0x1581, 0x1587, 0x15a0, 0x15a9, 0x15aa
	};
	uint32_t hcs;
	struct tctx *t;
	size_t i;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	/* INVALID_MIB_ATTRIBUTE */
	ATF_CHECK_EQ(1, t_uic(t, 0x01, 0xffffu << 16, 0));
	ATF_CHECK_EQ(1, t_uic(t, 0x02, 0xffffu << 16, 0));
	ATF_CHECK_EQ(1, t_uic(t, 0x03, 0xffffu << 16, 0));
	ATF_CHECK_EQ(1, t_uic(t, 0x04, 0xffffu << 16, 0));

	/* READ_ONLY_MIB_ATTRIBUTE, and the value stays */
	for (i = 0; i < nitems(read_only); i++) {
		ATF_CHECK_EQ_MSG(3, t_uic(t, 0x02,
		    (uint32_t)read_only[i] << 16, 9),
		    "attribute %#x", read_only[i]);
	}
	ATF_CHECK_EQ(3, t_uic(t, 0x04, 0x1587u << 16, 1));
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x1587u << 16, 0));
	ATF_CHECK_EQ(5, t_rd(t, 0x9c));

	/* These give FAILURE and change nothing. */
	hcs = t_rd(t, 0x30);
	for (i = 0; i < nitems(bad_ops); i++)
		ATF_CHECK_EQ_MSG(1, t_uic(t, bad_ops[i], 0, 0),
		    "opcode %#x", bad_ops[i]);
	ATF_CHECK_EQ(0, t_uic(t, UFSHCI_DME_ENABLE, 0, 0));
	ATF_CHECK_EQ(hcs, t_rd(t, 0x30));
}

/* The DME_SET sequence of ufshci(4), UFSHCI 7.4 */
ATF_TC_WITHOUT_HEAD(power_mode_change);
ATF_TC_BODY(power_mode_change, tc)
{
	static const struct {
		uint16_t	attr;
		uint32_t	value;
	} sets[] = {
		{ PA_ActiveTxDataLanes, 2 },
		{ PA_ActiveRxDataLanes, 2 },
		{ PA_TxGear, 5 },
		{ PA_RxGear, 5 },
		{ PA_TxTermination, 1 },
		{ PA_RxTermination, 1 },
		{ PA_HSSeries, UFSHCI_HS_SERIES_B },
		{ PA_TxHsAdaptType, PA_INITIAL_ADAPT },
		{ PA_PWRModeUserData0, DL_FC0ProtectionTimeOutVal_Default },
		{ PA_PWRModeUserData1, DL_TC0ReplayTimeOutVal_Default },
		{ PA_PWRModeUserData2, DL_AFC0ReqTimeOutVal_Default },
		{ PA_PWRModeUserData3, DL_FC0ProtectionTimeOutVal_Default },
		{ PA_PWRModeUserData4, DL_TC0ReplayTimeOutVal_Default },
		{ PA_PWRModeUserData5, DL_AFC0ReqTimeOutVal_Default },
		{ DME_LocalFC0ProtectionTimeOutVal,
		    DL_FC0ProtectionTimeOutVal_Default },
		{ DME_LocalTC0ReplayTimeOutVal,
		    DL_TC0ReplayTimeOutVal_Default },
		{ DME_LocalAFC0ReqTimeOutVal,
		    DL_AFC0ReqTimeOutVal_Default },
	};
	struct tctx *t;
	size_t i;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	for (i = 0; i < nitems(sets); i++) {
		ATF_CHECK_EQ_MSG(0, t_uic(t, 0x02,
		    (uint32_t)sets[i].attr << 16, sets[i].value),
		    "attribute %#x", sets[i].attr);
	}
	/* Setting PA_PWRMode of the peer changes no power mode. */
	ATF_CHECK_EQ(0, t_uic(t, 0x04, 0x1571u << 16, 0x22));
	ATF_CHECK_EQ(0, t_rd(t, 0x20) & (1u << 4));
	ATF_CHECK_EQ(0, (t_rd(t, 0x30) >> 8) & 7);

	ATF_CHECK_EQ(0, t_uic(t, 0x02, 0x1571u << 16, 0x11));
	ATF_CHECK((t_rd(t, 0x20) & (1u << 4)) != 0);	/* UPMS */
	ATF_CHECK_EQ(1, (t_rd(t, 0x30) >> 8) & 7);	/* PWR_LOCAL */
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x1571u << 16, 0));
	ATF_CHECK_EQ(0x11, t_rd(t, 0x9c));

	/* After a reset the link is in SlowAuto_Mode in both directions. */
	t_wr(t, 0x34, 0);
	t_up(t);
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x1571u << 16, 0));
	ATF_CHECK_EQ(0x55, t_rd(t, 0x9c));
}

ATF_TC_WITHOUT_HEAD(hibern8);
ATF_TC_BODY(hibern8, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	ATF_CHECK_EQ(0, t_uic(t, 0x17, 0, 0));
	ATF_CHECK_EQ((1u << 10) | (1u << 6), t_rd(t, 0x20));	/* UHES */
	ATF_CHECK_EQ(1, (t_rd(t, 0x30) >> 8) & 7);
	t_wr(t, 0x20, 0xffffffff);

	ATF_CHECK_EQ(0, t_uic(t, 0x18, 0, 0));
	ATF_CHECK_EQ((1u << 10) | (1u << 5), t_rd(t, 0x20));	/* UHXS */
	ATF_CHECK_EQ(1, (t_rd(t, 0x30) >> 8) & 7);
}

/* Every cause sends a message even when the IS bit is already 1. */
ATF_TC_WITHOUT_HEAD(irq_msix);
ATF_TC_BODY(irq_msix, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_wr(t, 0x34, 1);

	t_uic(t, 0x16, 0, 0);
	ATF_CHECK_EQ(0, t_irqs(t));		/* not enabled */
	t_wr(t, 0x20, 1u << 10);

	t_wr(t, 0x24, 1u << 10);
	t_uic(t, 0x16, 0, 0);
	t_uic(t, 0x16, 0, 0);
	ATF_CHECK_EQ(2, t_irqs(t));
	ATF_CHECK(!t_lintr(t));

	/* The same with MSI. */
	t->pi->pi_msix.enabled = 0;
	t->pi->pi_msi.enabled = 1;
	t_uic(t, 0x16, 0, 0);
	ATF_CHECK_EQ(1, t_irqs(t));
	ATF_CHECK(!t_lintr(t));
}

ATF_TC_WITHOUT_HEAD(irq_enable_late);
ATF_TC_BODY(irq_enable_late, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_wr(t, 0x34, 1);
	t_uic(t, 0x16, 0, 0);
	ATF_CHECK_EQ(0, t_irqs(t));

	t_wr(t, 0x24, 1u << 4);			/* not pending */
	ATF_CHECK_EQ(0, t_irqs(t));
	t_wr(t, 0x24, 1u << 10);
	ATF_CHECK_EQ(1, t_irqs(t));
	/* The same value enables nothing new. */
	t_wr(t, 0x24, 1u << 10);
	ATF_CHECK_EQ(0, t_irqs(t));

	/* UHES is pending but disabled, next to the enabled UCCS. */
	t_uic(t, 0x17, 0, 0);
	ATF_CHECK_EQ((1u << 10) | (1u << 6), t_rd(t, 0x20));
	ATF_CHECK_EQ(1, t_irqs(t));
	t_wr(t, 0x24, (1u << 10) | (1u << 6));
	ATF_CHECK_EQ(1, t_irqs(t));
	t_wr(t, 0x24, (1u << 10) | (1u << 6));
	ATF_CHECK_EQ(0, t_irqs(t));
	/* Disabling one cause sends nothing for the other. */
	t_wr(t, 0x24, 1u << 6);
	ATF_CHECK_EQ(0, t_irqs(t));
}

ATF_TC_WITHOUT_HEAD(irq_lintr);
ATF_TC_BODY(irq_lintr, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t->pi->pi_msix.enabled = 0;
	t_wr(t, 0x34, 1);
	t_wr(t, 0x24, 1u << 10);
	ATF_CHECK(!t_lintr(t));

	t_uic(t, 0x16, 0, 0);
	ATF_CHECK(t_lintr(t));
	ATF_CHECK_EQ(0, t_irqs(t));
	t_wr(t, 0x20, 1u << 10);
	ATF_CHECK(!t_lintr(t));

	/* The level follows IE as well. */
	t_uic(t, 0x16, 0, 0);
	t_wr(t, 0x24, 0);
	ATF_CHECK(!t_lintr(t));
	t_wr(t, 0x24, 1u << 10);
	ATF_CHECK(t_lintr(t));

	t_wr(t, 0x34, 0);
	ATF_CHECK(!t_lintr(t));
}

/*
 * Checks that slot was completed with ocs and is free again, and clears its
 * completion notification.
 */
static void
check_completed(struct tctx *t, int slot, uint8_t ocs)
{

	ATF_CHECK_EQ(ocs, t_utrd(t, slot)->overall_command_status);
	ATF_CHECK_EQ(0, t_rd(t, 0x58) & (1u << slot));		/* UTRLDBR */
	ATF_CHECK_EQ(1u << slot, t_rd(t, 0x64) & (1u << slot));	/* UTRLCNR */
	t_wr(t, 0x64, 1u << slot);
}

/* Checks that slot has no answer: OCS is untouched and the slot is not free. */
static void
check_unanswered(struct tctx *t, int slot)
{

	ATF_CHECK_EQ(0x0f, t_utrd(t, slot)->overall_command_status);
	ATF_CHECK_EQ(1u << slot, t_rd(t, 0x58) & (1u << slot));
	ATF_CHECK_EQ(0, t_rd(t, 0x64) & (1u << slot));
}

/* UFSHCI 5.4.1, 5.4.2, 5.4.5, 5.4.6 and 5.5.5 */
ATF_TC_WITHOUT_HEAD(list_registers);
ATF_TC_BODY(list_registers, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_wr(t, 0x34, 1);

	t_wr(t, 0x50, 0xffffffff);
	ATF_CHECK_EQ(0xfffffc00, t_rd(t, 0x50));	/* 1 KB aligned */
	t_wr(t, 0x54, 0x12345678);
	ATF_CHECK_EQ(0x12345678, t_rd(t, 0x54));

	/* The lists cannot run before HCS says that they are ready. */
	t_wr(t, 0x60, 1);
	t_wr(t, 0x80, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	ATF_CHECK_EQ(0, t_rd(t, 0x80));

	t_up(t);
	t_wr(t, 0x60, 0xffffffff);
	t_wr(t, 0x80, 0xffffffff);
	ATF_CHECK_EQ(1, t_rd(t, 0x60));
	ATF_CHECK_EQ(1, t_rd(t, 0x80));

	/* UTRLCNR is cleared by writing 1 and by starting the list. */
	t_nop(t, 0);
	t_nop(t, 4);
	t_ring(t, 0x11);
	ATF_CHECK_EQ(0x11, t_rd(t, 0x64));
	t_wr(t, 0x64, 0x01);
	ATF_CHECK_EQ(0x10, t_rd(t, 0x64));
	t_wr(t, 0x60, 1);				/* runs already */
	ATF_CHECK_EQ(0x10, t_rd(t, 0x64));
	t_wr(t, 0x60, 0);
	ATF_CHECK_EQ(0x10, t_rd(t, 0x64));
	t_wr(t, 0x60, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x64));

	t_wr(t, 0x34, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x50));
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	ATF_CHECK_EQ(0, t_rd(t, 0x80));
}

/* UFSHCI 5.4.3, 5.4.6 and 7.2.3, UFS 2.2 10.7.12 */
ATF_TC_WITHOUT_HEAD(nop);
ATF_TC_BODY(nop, tc)
{
	static const uint8_t nop_in[32] = { 0x20, 0, 0, 0xa5 };
	struct ufshci_upiu_header *header;
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	(void)t_irqs(t);

	t_nop(t, 3);
	/* The task tag need not be the slot number. */
	header = t_mem(t, t_utrd(t, 3)->utp_command_descriptor_base_address);
	header->task_tag = 0xa5;
	t_ring(t, 1u << 3);
	ATF_CHECK_EQ(0x20, t_resp(t, 3)[0] & 0x3f);	/* NOP IN */
	ATF_CHECK_EQ(0, memcmp(nop_in, t_resp(t, 3), sizeof(nop_in)));
	ATF_CHECK_EQ(0, t_utrd(t, 3)->overall_command_status);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));			/* UTRLDBR */
	ATF_CHECK_EQ(1u << 3, t_rd(t, 0x64));		/* UTRLCNR, W1C */
	ATF_CHECK((t_rd(t, 0x20) & 1) != 0);		/* UTRCS */
	ATF_CHECK_EQ(1, t_irqs(t));
	t_wr(t, 0x64, 1u << 3);
	ATF_CHECK_EQ(0, t_rd(t, 0x64));

	/* I = 0 and success: no UTRCS. */
	t_wr(t, 0x20, 1);
	t_nop(t, 3);
	t_utrd(t, 3)->interrupt = 0;
	t_ring(t, 1u << 3);
	check_completed(t, 3, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_irqs(t));
}

ATF_TC_WITHOUT_HEAD(ocs_command_type);
ATF_TC_BODY(ocs_command_type, tc)
{
	/* Reserved ones, and the nullified UTRD, which is valid only in MCQ. */
	static const uint8_t types[] = { 0x0, 0x2, 0xf };
	struct tctx *t;
	size_t i;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	for (i = 0; i < nitems(types); i++) {
		t_wr(t, 0x20, 1);
		(void)t_irqs(t);
		t_nop(t, 0);
		t_utrd(t, 0)->command_type = types[i];
		t_utrd(t, 0)->interrupt = 0;
		/* The other fields of such a UTRD mean nothing. */
		t_utrd(t, 0)->utp_command_descriptor_base_address_upper = 2;
		t_ring(t, 1);
		check_completed(t, 0, 0x01);
		ATF_CHECK_EQ(1, t_rd(t, 0x20));
		ATF_CHECK_EQ(1, t_irqs(t));
		ATF_CHECK_EQ(0, t_resp(t, 0)[0]);
	}
}

/* The response area is counted in Dwords, UFSHCI 6.1.1. */
ATF_TC_WITHOUT_HEAD(ocs_response_size);
ATF_TC_BODY(ocs_response_size, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_nop(t, 0);
	t_utrd(t, 0)->response_upiu_length = 4;
	t_utrd(t, 0)->interrupt = 0;
	t_ring(t, 1);
	check_completed(t, 0, 0x04);
	ATF_CHECK((t_rd(t, 0x20) & 1) != 0);
	ATF_CHECK_EQ(0, t_resp(t, 0)[0]);

	t_nop(t, 1);
	t_utrd(t, 1)->response_upiu_length = 7;
	t_nop(t, 2);
	t_utrd(t, 2)->response_upiu_length = 8;
	t_ring(t, 0x6);
	check_completed(t, 1, 0x04);
	check_completed(t, 2, 0);
	ATF_CHECK_EQ(0, t_resp(t, 1)[0]);
	ATF_CHECK_EQ(0x20, t_resp(t, 2)[0]);
}

ATF_TC_WITHOUT_HEAD(stopped_list);
ATF_TC_BODY(stopped_list, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_nop(t, 0);
	t_wr(t, 0x60, 0);
	t_ring(t, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(0, t_rd(t, 0x64));
	ATF_CHECK_EQ(0x0f, t_utrd(t, 0)->overall_command_status);

	/* The ignored doorbell write has no effect later. */
	t_wr(t, 0x60, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(0x0f, t_utrd(t, 0)->overall_command_status);
	t_ring(t, 1);
	check_completed(t, 0, 0);
}

/* UFSHCI 8.2.1 */
ATF_TC_WITHOUT_HEAD(bus_error);
ATF_TC_BODY(bus_error, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	(void)t_irqs(t);

	t_nop(t, 0);
	t_wr(t, 0x50, 0x40000000);			/* UTRLBA */
	t_ring(t, 1);
	ATF_CHECK((t_rd(t, 0x20) & (1u << 17)) != 0);	/* SBFES */
	ATF_CHECK_EQ(1, t_irqs(t));
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	ATF_CHECK_EQ(0, t_rd(t, 0x80));
	ATF_CHECK_EQ(0x9, t_rd(t, 0x30));		/* lists not ready */
	check_unanswered(t, 0);

	/* The lists stay stopped until a reset, whatever the guest does. */
	t_wr(t, 0x50, 0x1000);
	t_wr(t, 0x20, 0xffffffff);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	t_wr(t, 0x60, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	t_wr(t, 0x80, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x80));
	ATF_CHECK_EQ(0, t_uic(t, 0x16, 0, 0));
	ATF_CHECK_EQ(0x9, t_rd(t, 0x30));
	t_wr(t, 0x60, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	t_nop(t, 2);
	t_ring(t, 1u << 2);
	ATF_CHECK_EQ(1, t_rd(t, 0x58));
	ATF_CHECK_EQ(0x0f, t_utrd(t, 2)->overall_command_status);

	t_wr(t, 0x34, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	t_up(t);
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));
	t_ring(t, 1);
	check_completed(t, 0, 0);
}

/* Rings slot 0, whose addresses are bad, and slot 1, which is fine. */
static void
check_bad_address(struct tctx *t)
{

	t_nop(t, 1);
	t_ring(t, 0x3);
	ATF_CHECK((t_rd(t, 0x20) & (1u << 17)) != 0);
	check_unanswered(t, 0);
	/* An accepted request is still completed, UFSHCI 5.4.5. */
	check_completed(t, 1, 0);
	t_wr(t, 0x34, 0);
	t_up(t);
}

/* Puts a NOP OUT into slot 0 whose command descriptor is at ucd. */
static struct ufshci_utp_xfer_req_desc *
nop_at(struct tctx *t, uint64_t ucd)
{
	struct ufshci_utp_xfer_req_desc *utrd;

	t_nop(t, 0);
	utrd = t_utrd(t, 0);
	utrd->utp_command_descriptor_base_address = ucd;
	utrd->utp_command_descriptor_base_address_upper = ucd >> 32;
	/* A 32-byte request UPIU, then the response. */
	utrd->response_upiu_offset = 32 / 4;
	utrd->response_upiu_length = 32 / 4;
	return (utrd);
}

ATF_TC_WITHOUT_HEAD(request_addresses);
ATF_TC_BODY(request_addresses, tc)
{
	const uint64_t last = T_MEM_SIZE - 128;
	struct ufshci_upiu_header *header;
	struct ufshci_utp_xfer_req_desc *utrd;
	struct tctx *t;
	uint8_t *low;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	/* The last command descriptor in guest memory, no byte is spare. */
	utrd = nop_at(t, last);
	utrd->response_upiu_offset = (128 - 32) / 4;
	t_ring(t, 1);
	check_completed(t, 0, 0);
	ATF_CHECK_EQ(0x20, *(uint8_t *)t_mem(t, T_MEM_SIZE - 32));

	/* Bits 6:0 of the command descriptor address are reserved. */
	(void)nop_at(t, T_DATA + 0x7f);
	t_ring(t, 1);
	check_completed(t, 0, 0);
	ATF_CHECK_EQ(0x20, *(uint8_t *)t_mem(t, T_DATA + 32));

	/* The first address after guest memory, and one that needs 64 bits */
	(void)nop_at(t, T_MEM_SIZE);
	check_bad_address(t);
	(void)nop_at(t, 2 * T_HIGH + T_DATA);
	check_bad_address(t);

	/* Address + response offset wraps around to guest memory. */
	low = t_mem(t, 0);
	memset(low, 0xee, 128);
	utrd = nop_at(t, ~0ull);
	utrd->response_upiu_offset = 128 / 4;
	check_bad_address(t);
	ATF_CHECK_EQ(0xee, low[0]);

	/* The response ends 4 bytes after guest memory. */
	utrd = nop_at(t, last);
	utrd->response_upiu_offset = (128 - 28) / 4;
	memset(t_mem(t, T_MEM_SIZE - 28), 0xee, 28);
	check_bad_address(t);
	ATF_CHECK_EQ(0xee, *(uint8_t *)t_mem(t, T_MEM_SIZE - 28));
	utrd = nop_at(t, last);
	utrd->response_upiu_offset = 0xffff;
	utrd->response_upiu_length = 0xffff;
	check_bad_address(t);

	/* The data segment of the request ends after guest memory. */
	header = t_mem(t, last);
	header->data_segment_length = htobe16(96);
	(void)nop_at(t, last);
	t_ring(t, 1);
	check_completed(t, 0, 0);
	header->data_segment_length = htobe16(97);
	(void)nop_at(t, last);
	check_bad_address(t);
}

/* The list and the command descriptors above 4 GiB */
ATF_TC_WITHOUT_HEAD(high_memory);
ATF_TC_BODY(high_memory, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t->base = T_HIGH;
	t_up(t);
	t_nop(t, 0);
	t_nop(t, 31);
	t_ring(t, 0x80000001);
	check_completed(t, 0, 0);
	check_completed(t, 31, 0);
	ATF_CHECK_EQ(0x20, t_resp(t, 0)[0]);
	ATF_CHECK_EQ(0x20, t_resp(t, 31)[0]);
}

/* UFSHCI 7.5.1 */
ATF_TC_WITHOUT_HEAD(doorbell_order);
ATF_TC_BODY(doorbell_order, tc)
{
	struct tctx *t;
	int order[4];

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_nop(t, 9);
	t_nop(t, 1);
	t_nop(t, 5);
	t_ring(t, 0x222);
	ATF_REQUIRE_EQ(3, t_map_order(t, order, 4));
	ATF_CHECK(order[0] == 1 && order[1] == 5 && order[2] == 9);
	ATF_CHECK_EQ(0x222, t_rd(t, 0x64));

	/* Writing 0 changes nothing. */
	t_ring(t, 0);
	ATF_CHECK_EQ(0, t_map_order(t, order, 4));

	/* The first and the last slot */
	t_nop(t, 0);
	t_nop(t, 31);
	t_ring(t, 0x80000001);
	ATF_REQUIRE_EQ(2, t_map_order(t, order, 4));
	ATF_CHECK(order[0] == 0 && order[1] == 31);
	check_completed(t, 0, 0);
	check_completed(t, 31, 0);
}

/* Runs one query in slot 3 and checks what every response has in common. */
static const struct ufshci_query_response_upiu *
query(struct tctx *t, uint8_t func, uint8_t opcode, uint8_t idn, uint8_t index,
    uint8_t sel, uint64_t value)
{
	const struct ufshci_query_response_upiu *resp;

	t_query(t, 3, func, opcode, idn, index, sel, value);
	t_ring(t, 1u << 3);
	check_completed(t, 3, 0);
	resp = (const void *)t_resp(t, 3);
	ATF_CHECK_EQ(0x36, resp->header.trans_type);
	ATF_CHECK_EQ(3, resp->header.task_tag);
	ATF_CHECK_EQ(func, resp->header.ext_iid_or_function);
	ATF_CHECK_EQ(opcode, resp->opcode);
	ATF_CHECK_EQ(idn, resp->idn);
	ATF_CHECK_EQ(index, resp->index);
	ATF_CHECK_EQ(sel, resp->selector);
	if (opcode != UFSHCI_QUERY_OPCODE_READ_DESCRIPTOR ||
	    resp->header.response != 0)
		ATF_CHECK_EQ(0, resp->header.data_segment_length);
	if (resp->header.response != 0)
		ATF_CHECK_EQ(0, resp->value_64);
	return (resp);
}

/* Returns the Query Response code of an attribute or flag request. */
static uint8_t
query_code(struct tctx *t, uint8_t opcode, uint8_t idn, uint8_t index,
    uint8_t sel, uint32_t value)
{
	const struct ufshci_query_response_upiu *resp;
	uint8_t func;

	func = opcode == UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE ||
	    opcode == UFSHCI_QUERY_OPCODE_READ_FLAG ?
	    UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST :
	    UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST;
	resp = query(t, func, opcode, idn, index, sel, value);
	return (resp->header.response);
}

static uint32_t
read_attr(struct tctx *t, uint8_t idn)
{
	const struct ufshci_query_response_upiu *resp;

	resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST,
	    UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE, idn, 0, 0, 0);
	ATF_CHECK_EQ_MSG(0, resp->header.response, "attribute %02xh", idn);
	/* The value is 32 bits wide, the 4 bytes before it are reserved. */
	ATF_CHECK_EQ(0, resp->reserved1[0]);
	ATF_CHECK_EQ(0, resp->length);
	return (be32toh(resp->value_32));
}

static uint8_t
write_attr(struct tctx *t, uint8_t idn, uint32_t value)
{
	const struct ufshci_query_response_upiu *resp;

	resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST,
	    UFSHCI_QUERY_OPCODE_WRITE_ATTRIBUTE, idn, 0, 0, value);
	if (resp->header.response == 0)
		ATF_CHECK_EQ(value, be32toh(resp->value_32));
	return (resp->header.response);
}

static uint8_t
read_flag(struct tctx *t, uint8_t idn)
{
	const struct ufshci_query_response_upiu *resp;

	resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST,
	    UFSHCI_QUERY_OPCODE_READ_FLAG, idn, 0, 0, 0);
	ATF_CHECK_EQ_MSG(0, resp->header.response, "flag %02xh", idn);
	return (resp->flag_value);
}

static uint8_t
write_flag(struct tctx *t, uint8_t opcode, uint8_t idn)
{
	const struct ufshci_query_response_upiu *resp;

	resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST, opcode, idn,
	    0, 0, 0);
	/* The value that was written, also if the device clears the flag */
	if (resp->header.response == 0 &&
	    opcode != UFSHCI_QUERY_OPCODE_TOGGLE_FLAG)
		ATF_CHECK_EQ(opcode == UFSHCI_QUERY_OPCODE_SET_FLAG,
		    resp->flag_value);
	return (resp->header.response);
}

/* Returns the whole descriptor, or NULL when the device refuses it. */
static const uint8_t *
read_desc(struct tctx *t, uint8_t idn, uint8_t index)
{
	const struct ufshci_query_response_upiu *resp;

	resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST,
	    UFSHCI_QUERY_OPCODE_READ_DESCRIPTOR, idn, index, 0, 255);
	if (resp->header.response != 0)
		return (NULL);
	ATF_CHECK_EQ(resp->command_data[0], be16toh(resp->length));
	ATF_CHECK_EQ(resp->length, resp->header.data_segment_length);
	ATF_CHECK_EQ(idn, resp->command_data[1]);
	return (resp->command_data);
}

static uint8_t
read_desc_code(struct tctx *t, uint8_t idn, uint8_t index, uint8_t sel)
{

	return (query(t, UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST,
	    UFSHCI_QUERY_OPCODE_READ_DESCRIPTOR, idn, index, sel,
	    255)->header.response);
}

static struct tctx *
new_running(const char *opts)
{
	struct tctx *t;

	t = t_new(opts);
	ATF_REQUIRE(t != NULL);
	t_up(t);
	return (t);
}

#define	DEV_OFF(field)	offsetof(struct ufshci_device_descriptor, field)
#define	GEO_OFF(field)	offsetof(struct ufshci_geometry_descriptor, field)
#define	UNIT_OFF(field)	offsetof(struct ufshci_unit_descriptor, field)

/* UFS 2.2 table 14-4 */
ATF_TC_WITHOUT_HEAD(desc_device);
ATF_TC_BODY(desc_device, tc)
{
	const uint8_t *desc;
	uint32_t features;
	struct tctx *t;

	t = new_running("");
	desc = read_desc(t, UFSHCI_DESC_TYPE_DEVICE, 0);
	ATF_REQUIRE(desc != NULL);
	ATF_CHECK_EQ(89, desc[0]);			/* bLength */
	ATF_CHECK_EQ(0x0410, be16dec(&desc[DEV_OFF(wSpecVersion)]));
	ATF_CHECK_EQ(64, desc[DEV_OFF(bQueueDepth)]);
	ATF_CHECK_EQ(0, be16dec(&desc[DEV_OFF(wManufacturerID)]));
	ATF_CHECK_EQ(0x01, desc[DEV_OFF(bDeviceSubClass)]);
	ATF_CHECK_EQ(0, desc[DEV_OFF(bNumberLU)]);
	ATF_CHECK_EQ(4, desc[DEV_OFF(bNumberWLU)]);
	ATF_CHECK_EQ(0, desc[DEV_OFF(bBootEnable)]);
	ATF_CHECK_EQ(0x01, desc[DEV_OFF(bInitPowerMode)]);
	ATF_CHECK_EQ(0x7f, desc[DEV_OFF(bHighPriorityLUN)]);
	ATF_CHECK_EQ(0, desc[DEV_OFF(bSecurityLU)]);
	ATF_CHECK_EQ(0x16, desc[DEV_OFF(bUD0BaseOffset)]);
	ATF_CHECK_EQ(0x1a, desc[DEV_OFF(bUDConfigPLength)]);
	ATF_CHECK(desc[DEV_OFF(bDeviceRTTCap)] >= 2);
	ATF_CHECK(desc[DEV_OFF(bNumSecureWPArea)] >= desc[DEV_OFF(bNumberLU)]);
	ATF_CHECK(desc[DEV_OFF(bNumSecureWPArea)] <= 32);

	/* No Write Booster, no HID and none of the others */
	features = be32dec(&desc[DEV_OFF(dExtendedUfsFeaturesSupport)]);
	ATF_CHECK_EQ(0, features & UFSHCI_DESC_EXT_UFS_FEATURE_WRITE_BOOSTER);
	ATF_CHECK_EQ(0, features & UFSHCI_DESC_EXT_UFS_FEATURE_HID);
	ATF_CHECK_EQ(0, features);
	ATF_CHECK_EQ(0, desc[DEV_OFF(bUfsFeaturesSupport)]);
}

/* bLength of the tables in UFS 2.2 14.1.4.  UFS 4.1 adds 8 bytes to 09h. */
ATF_TC_WITHOUT_HEAD(desc_sizes);
ATF_TC_BODY(desc_sizes, tc)
{
	static const struct {
		uint8_t	idn;
		uint8_t	index;
		uint8_t	size;
	} sizes[] = {
		{ UFSHCI_DESC_TYPE_DEVICE,		0,	89 },
		{ UFSHCI_DESC_TYPE_CONFIGURATION,	0,	230 },
		{ UFSHCI_DESC_TYPE_UNIT,		0,	45 },
		{ UFSHCI_DESC_TYPE_UNIT,		0xc4,	35 },
		{ UFSHCI_DESC_TYPE_INTERCONNECT,	0,	6 },
		{ UFSHCI_DESC_TYPE_GEOMETRY,		0,	87 },
		{ UFSHCI_DESC_TYPE_POWER,		0,	98 },
		{ UFSHCI_DESC_TYPE_DEVICE_HEALTH,	0,	45 },
	};
	const uint8_t *desc;
	struct tctx *t;
	size_t i;

	t = new_running("");
	for (i = 0; i < nitems(sizes); i++) {
		desc = read_desc(t, sizes[i].idn, sizes[i].index);
		ATF_REQUIRE_MSG(desc != NULL, "descriptor %02xh", sizes[i].idn);
		ATF_CHECK_EQ_MSG(sizes[i].size, desc[0],
		    "descriptor %02xh has %u bytes", sizes[i].idn, desc[0]);
		ATF_CHECK_EQ_MSG(0xfb, read_desc_code(t, sizes[i].idn,
		    sizes[i].index, 1), "descriptor %02xh", sizes[i].idn);
		if (sizes[i].idn != UFSHCI_DESC_TYPE_UNIT)
			ATF_CHECK_EQ_MSG(0xfc, read_desc_code(t, sizes[i].idn,
			    1, 0), "descriptor %02xh", sizes[i].idn);
	}

	/* UniPro 2.0 and M-PHY 5.0, as the UIC attributes tell */
	desc = read_desc(t, UFSHCI_DESC_TYPE_INTERCONNECT, 0);
	ATF_REQUIRE(desc != NULL);
	ATF_CHECK_EQ(0x0200, be16dec(&desc[2]));
	ATF_CHECK_EQ(0x0500, be16dec(&desc[4]));
}

/* The limits are those of UFS 2.2 table 14-13 and section 13.2.3. */
ATF_TC_WITHOUT_HEAD(desc_geometry);
ATF_TC_BODY(desc_geometry, tc)
{
	const uint8_t *desc;
	struct tctx *t;

	t = new_running("");
	desc = read_desc(t, UFSHCI_DESC_TYPE_GEOMETRY, 0);
	ATF_REQUIRE(desc != NULL);
	ATF_CHECK_EQ(0, be64dec(&desc[GEO_OFF(qTotalRawDeviceCapacity)]));
	ATF_CHECK_EQ(0, desc[GEO_OFF(bMaxNumberLU)]);		/* 8 LUs */
	ATF_CHECK(be32dec(&desc[GEO_OFF(dSegmentSize)]) > 0);
	ATF_CHECK(desc[GEO_OFF(bAllocationUnitSize)] > 0);
	ATF_CHECK_EQ(8, desc[GEO_OFF(bMinAddrBlockSize)]);	/* 4 KB */
	ATF_CHECK(desc[GEO_OFF(bOptimalWriteBlockSize)] >= 8);
	ATF_CHECK(desc[GEO_OFF(bMaxInBufferSize)] >= 8);
	ATF_CHECK(desc[GEO_OFF(bMaxOutBufferSize)] >= 8);
	ATF_CHECK(desc[GEO_OFF(bMaxContexIDNumber)] >= 5);
	ATF_CHECK_EQ(0x8001, be16dec(&desc[GEO_OFF(wSupportedMemoryTypes)]));
	ATF_CHECK_EQ(0,
	    be32dec(&desc[GEO_OFF(dWriteBoosterBufferMaxNAllocUnits)]));
}

/* An LU that is not configured has a descriptor too, UFS 2.2 13.2.3. */
ATF_TC_WITHOUT_HEAD(desc_unit);
ATF_TC_BODY(desc_unit, tc)
{
	const uint8_t *desc;
	struct tctx *t;
	int lun;

	t = new_running("");
	for (lun = 0; lun < 8; lun++) {
		desc = read_desc(t, UFSHCI_DESC_TYPE_UNIT, lun);
		ATF_REQUIRE_MSG(desc != NULL, "lun %d", lun);
		ATF_CHECK_EQ(lun, desc[UNIT_OFF(bUnitIndex)]);
		ATF_CHECK_EQ(0, desc[UNIT_OFF(bLUEnable)]);
		ATF_CHECK_EQ(0, desc[UNIT_OFF(bLUQueueDepth)]);
		ATF_CHECK_EQ(12, desc[UNIT_OFF(bLogicalBlockSize)]);
		ATF_CHECK_EQ(0, be64dec(&desc[UNIT_OFF(qLogicalBlockCount)]));
		ATF_CHECK_EQ(0, be64dec(&desc[UNIT_OFF(qPhyMemResourceCount)]));
		ATF_CHECK_EQ(0, desc[UNIT_OFF(bProvisioningType)]);
	}
	ATF_CHECK_EQ(0xfc, read_desc_code(t, UFSHCI_DESC_TYPE_UNIT, 8, 0));
	ATF_CHECK_EQ(0xfc, read_desc_code(t, UFSHCI_DESC_TYPE_UNIT, 0xd0, 0));
	ATF_CHECK_EQ(0xfc, read_desc_code(t, UFSHCI_DESC_TYPE_UNIT, 0xff, 0));

	/* RPMB, UFS 2.2 table 14-15 */
	desc = read_desc(t, UFSHCI_DESC_TYPE_UNIT, 0xc4);
	ATF_REQUIRE(desc != NULL);
	ATF_CHECK_EQ(0xc4, desc[UNIT_OFF(bUnitIndex)]);
	ATF_CHECK_EQ(0x01, desc[UNIT_OFF(bLUEnable)]);
	ATF_CHECK_EQ(0x0f, desc[UNIT_OFF(bMemoryType)]);
	ATF_CHECK_EQ(8, desc[UNIT_OFF(bLogicalBlockSize)]);
	ATF_CHECK_EQ(0, be64dec(&desc[UNIT_OFF(qLogicalBlockCount)]) % 512);
}

/* UFS 2.2 14.1.4.3: 22 bytes for the device and 26 bytes for each LU */
ATF_TC_WITHOUT_HEAD(desc_configuration);
ATF_TC_BODY(desc_configuration, tc)
{
	const uint8_t *desc, *unit;
	struct tctx *t;
	int i, lun;

	t = new_running("");
	desc = read_desc(t, UFSHCI_DESC_TYPE_CONFIGURATION, 0);
	ATF_REQUIRE(desc != NULL);
	ATF_CHECK_EQ(0, desc[0x02]);		/* bConfDescContinue */
	ATF_CHECK_EQ(0, desc[0x03]);		/* bBootEnable */
	ATF_CHECK_EQ(0x01, desc[0x05]);		/* bInitPowerMode */
	ATF_CHECK_EQ(0x7f, desc[0x06]);		/* bHighPriorityLUN */
	for (i = 0x07; i < 0x16; i++)
		ATF_CHECK_EQ_MSG(0, desc[i], "byte %d", i);
	for (lun = 0; lun < 8; lun++) {
		unit = &desc[0x16 + lun * 0x1a];
		for (i = 0; i < 0x1a; i++)	/* 09h: bLogicalBlockSize */
			ATF_CHECK_EQ_MSG(i == 9 ? 12 : 0, unit[i],
			    "lun %d, byte %d", lun, i);
	}
}

/* Reads string descriptor index as ASCII and returns its length. */
static size_t
read_string(struct tctx *t, uint8_t index, char buf[128])
{
	const uint8_t *desc;
	size_t i, len;

	desc = read_desc(t, UFSHCI_DESC_TYPE_STRING, index);
	ATF_REQUIRE_MSG(desc != NULL, "string %u", index);
	ATF_REQUIRE(desc[0] >= 2 && desc[0] % 2 == 0);
	len = (desc[0] - 2) / 2;
	for (i = 0; i < len; i++) {
		ATF_CHECK_EQ(0, desc[2 + i * 2]);
		buf[i] = desc[3 + i * 2];
	}
	buf[len] = '\0';
	return (len);
}

/* UFS 2.2 14.1.4.9 to 14.1.4.13 */
ATF_TC_WITHOUT_HEAD(desc_strings);
ATF_TC_BODY(desc_strings, tc)
{
	uint8_t dev[89];
	char buf[128], opts[140], serial[2][128];
	const uint8_t *desc;
	struct tctx *t;
	int i;

	t = new_running("ser=X-1");
	desc = read_desc(t, UFSHCI_DESC_TYPE_DEVICE, 0);
	ATF_REQUIRE(desc != NULL);
	memcpy(dev, desc, sizeof(dev));

	/* These two have the fixed width of their INQUIRY fields. */
	ATF_CHECK_EQ(8, read_string(t, dev[DEV_OFF(iManufacturerName)], buf));
	ATF_CHECK_STREQ("BHYVE   ", buf);
	ATF_CHECK_EQ(16, read_string(t, dev[DEV_OFF(iProductName)], buf));
	ATF_CHECK_STREQ("BHYVE UFS       ", buf);
	ATF_CHECK_EQ(4,
	    read_string(t, dev[DEV_OFF(iProductRevisionLevel)], buf));
	ATF_CHECK_STREQ("0001", buf);
	ATF_CHECK_EQ(3, read_string(t, dev[DEV_OFF(iSerialNumber)], buf));
	ATF_CHECK_STREQ("X-1", buf);
	(void)read_string(t, dev[DEV_OFF(iOemID)], buf);

	ATF_CHECK_EQ(0xfc, read_desc_code(t, UFSHCI_DESC_TYPE_STRING, 0xff, 0));
	ATF_CHECK_EQ(0xfb, read_desc_code(t, UFSHCI_DESC_TYPE_STRING,
	    dev[DEV_OFF(iSerialNumber)], 1));

	/* The default depends on the PCI location. */
	for (i = 0; i < 2; i++) {
		t = new_running("");
		ATF_CHECK_EQ(20,
		    read_string(t, dev[DEV_OFF(iSerialNumber)], serial[i]));
	}
	ATF_CHECK(strcmp(serial[0], serial[1]) != 0);

	/* A descriptor has room for 126 characters. */
	memset(opts, 'S', sizeof(opts));
	memcpy(opts, "ser=", 4);
	opts[4 + 127] = '\0';
	ATF_CHECK_EQ(NULL, t_new(opts));
	opts[4 + 126] = '\0';
	t = new_running(opts);
	ATF_CHECK_EQ(126, read_string(t, dev[DEV_OFF(iSerialNumber)], buf));
	ATF_CHECK_STREQ(opts + 4, buf);
}

/* UFS 2.2 10.7.9.6 for the length and 10.6.2 for the padding */
ATF_TC_WITHOUT_HEAD(desc_truncated);
ATF_TC_BODY(desc_truncated, tc)
{
	static const struct {
		uint16_t	asked;
		uint16_t	got;
	} lengths[] = {
		{ 2, 2 }, { 0, 0 }, { 1, 1 }, { 7, 7 }, { 88, 88 },
		{ 89, 89 }, { 90, 89 }, { 256, 89 }, { 0xffff, 89 },
	};
	const struct ufshci_query_response_upiu *resp;
	struct tctx *t;
	uint8_t *raw, whole[89];
	uint16_t got, padded;
	size_t i, j;

	t = new_running("");
	resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST,
	    UFSHCI_QUERY_OPCODE_READ_DESCRIPTOR, UFSHCI_DESC_TYPE_DEVICE, 0, 0,
	    sizeof(whole));
	memcpy(whole, resp->command_data, sizeof(whole));
	ATF_REQUIRE_EQ(89, whole[0]);

	for (i = 0; i < nitems(lengths); i++) {
		got = lengths[i].got;
		padded = roundup2(got, 4);
		t_query(t, 0, UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST,
		    UFSHCI_QUERY_OPCODE_READ_DESCRIPTOR,
		    UFSHCI_DESC_TYPE_DEVICE, 0, 0, lengths[i].asked);
		/* The smallest response area that is enough */
		t_utrd(t, 0)->response_upiu_length = (32 + padded) / 4;
		raw = t_resp(t, 0);
		memset(raw, 0xaa, UFSHCI_UTP_XFER_RESP_SIZE);
		t_ring(t, 1);
		check_completed(t, 0, 0);
		resp = (const void *)raw;
		ATF_CHECK_EQ(0, resp->header.response);
		ATF_CHECK_EQ(got, be16toh(resp->length));
		ATF_CHECK_EQ(got, be16toh(resp->header.data_segment_length));
		ATF_CHECK_EQ(0, memcmp(whole, raw + 32, got));
		for (j = got; j < padded; j++)
			ATF_CHECK_EQ(0, raw[32 + j]);
		ATF_CHECK_EQ(0xaa, raw[32 + padded]);
	}
}

/* UFS 2.2 14.2: the host sets it and the device clears it when it is ready. */
ATF_TC_WITHOUT_HEAD(flag_device_init);
ATF_TC_BODY(flag_device_init, tc)
{
	struct tctx *t;

	t = new_running("");
	ATF_CHECK_EQ(0, read_flag(t, 0x01));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x01));
	ATF_CHECK_EQ(0, read_flag(t, 0x01));
	ATF_CHECK_EQ(0xf7,
	    write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x01));
	ATF_CHECK_EQ(0xf7,
	    write_flag(t, UFSHCI_QUERY_OPCODE_TOGGLE_FLAG, 0x01));
}

/* UFS 2.2 tables 14-24 and 14-25 */
ATF_TC_WITHOUT_HEAD(flags);
ATF_TC_BODY(flags, tc)
{
	/* fPermanentWPEn, fPowerOnWPEn, fPermanentlyDisableFwUpdate */
	static const uint8_t once[] = { 0x02, 0x03, 0x0b };
	const struct ufshci_query_response_upiu *resp;
	struct tctx *t;
	size_t i;

	t = new_running("");

	/* fBackgroundOpsEn can be written any number of times. */
	ATF_CHECK_EQ(1, read_flag(t, 0x04));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x04));
	ATF_CHECK_EQ(0, read_flag(t, 0x04));
	resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST,
	    UFSHCI_QUERY_OPCODE_TOGGLE_FLAG, 0x04, 0, 0, 0);
	ATF_CHECK_EQ(0, resp->header.response);
	ATF_CHECK_EQ(1, resp->flag_value);
	ATF_CHECK_EQ(1, read_flag(t, 0x04));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_TOGGLE_FLAG, 0x04));
	ATF_CHECK_EQ(0, read_flag(t, 0x04));
	resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST,
	    UFSHCI_QUERY_OPCODE_SET_FLAG, 0x04, 0, 0, 0);
	ATF_CHECK_EQ(0, resp->header.response);
	ATF_CHECK_EQ(1, resp->flag_value);
	ATF_CHECK_EQ(1, read_flag(t, 0x04));

	/* These can be written once. */
	for (i = 0; i < nitems(once); i++) {
		ATF_CHECK_EQ(0, read_flag(t, once[i]));
		ATF_CHECK_EQ(0,
		    write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, once[i]));
		ATF_CHECK_EQ(1, read_flag(t, once[i]));
		ATF_CHECK_EQ(0xf8,
		    write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, once[i]));
		ATF_CHECK_EQ(0xf8,
		    write_flag(t, UFSHCI_QUERY_OPCODE_TOGGLE_FLAG, once[i]));
		ATF_CHECK_EQ(0xf8,
		    write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, once[i]));
		ATF_CHECK_EQ(1, read_flag(t, once[i]));
	}

	/* fPhyResourceRemoval cannot be cleared by the host. */
	ATF_CHECK_EQ(0, read_flag(t, 0x08));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x08));
	ATF_CHECK_EQ(1, read_flag(t, 0x08));
	ATF_CHECK_EQ(0xf7,
	    write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x08));
	ATF_CHECK_EQ(1, read_flag(t, 0x08));

	/* fBusyRTC is read only. */
	ATF_CHECK_EQ(0, read_flag(t, 0x09));
	ATF_CHECK_EQ(0xf7, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x09));

	/* Reserved, Write Booster and Device Life Span flags */
	ATF_CHECK_EQ(0xfd,
	    query_code(t, UFSHCI_QUERY_OPCODE_READ_FLAG, 0x00, 0, 0, 0));
	ATF_CHECK_EQ(0xfd,
	    query_code(t, UFSHCI_QUERY_OPCODE_READ_FLAG, 0x05, 0, 0, 0));
	for (i = 0x0c; i <= 0xff; i++) {
		ATF_CHECK_EQ(0xfd,
		    query_code(t, UFSHCI_QUERY_OPCODE_READ_FLAG, i, 0, 0, 0));
		ATF_CHECK_EQ(0xfd,
		    write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, i));
	}
}

/* The model cannot purge, so it reports a general failure once. */
ATF_TC_WITHOUT_HEAD(flag_purge);
ATF_TC_BODY(flag_purge, tc)
{
	struct tctx *t;

	t = new_running("");
	ATF_CHECK_EQ(0, read_attr(t, 0x06));
	ATF_CHECK_EQ(0xf6,
	    query_code(t, UFSHCI_QUERY_OPCODE_READ_FLAG, 0x06, 0, 0, 0));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x06));
	ATF_CHECK_EQ(0, read_attr(t, 0x06));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x06));
	ATF_CHECK_EQ(0x05, read_attr(t, 0x06));
	ATF_CHECK_EQ(0, read_attr(t, 0x06));
}

ATF_TC_WITHOUT_HEAD(attr_ref_clk);
ATF_TC_BODY(attr_ref_clk, tc)
{
	struct tctx *t;

	t = new_running("");
	ATF_CHECK_EQ(1, read_attr(t, 0x0a));		/* 26 MHz */
	ATF_CHECK_EQ(0, write_attr(t, 0x0a, 0));
	ATF_CHECK_EQ(0, read_attr(t, 0x0a));
	ATF_CHECK_EQ(0, write_attr(t, 0x0a, 3));
	ATF_CHECK_EQ(0xfa, write_attr(t, 0x0a, 4));
	ATF_CHECK_EQ(0xfa, write_attr(t, 0x0a, 0x100));
	ATF_CHECK_EQ(3, read_attr(t, 0x0a));
}

/* UFS 2.2 table 14-27 */
ATF_TC_WITHOUT_HEAD(attributes);
ATF_TC_BODY(attributes, tc)
{
	/* The largest valid value of those that are written like a variable */
	static const struct {
		uint8_t		idn;
		uint32_t	def;
		uint32_t	max;
	} rw[] = {
		{ 0x00,	0,	2 },		/* bBootLunEn */
		{ 0x03,	0,	0x0f },		/* bActiveICCLevel */
		{ 0x0a,	1,	3 },		/* bRefClkFreq */
		{ 0x0d,	0,	0xffff },	/* wExceptionEventControl */
	};
	static const uint8_t ro[] = {
		0x02, 0x05, 0x06, 0x09, 0x0e, 0x17
	};
	static const uint8_t absent[] = {
		0x01, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16
	};
	uint8_t dev[89], geo[87];
	const uint8_t *desc;
	struct tctx *t;
	uint32_t idn;
	size_t i;

	t = new_running("");
	desc = read_desc(t, UFSHCI_DESC_TYPE_DEVICE, 0);
	ATF_REQUIRE(desc != NULL);
	memcpy(dev, desc, sizeof(dev));
	desc = read_desc(t, UFSHCI_DESC_TYPE_GEOMETRY, 0);
	ATF_REQUIRE(desc != NULL);
	memcpy(geo, desc, sizeof(geo));

	for (i = 0; i < nitems(rw); i++) {
		ATF_CHECK_EQ(rw[i].def, read_attr(t, rw[i].idn));
		ATF_CHECK_EQ(0, write_attr(t, rw[i].idn, rw[i].max));
		ATF_CHECK_EQ(0xfa, write_attr(t, rw[i].idn, rw[i].max + 1));
		ATF_CHECK_EQ(0xfa, write_attr(t, rw[i].idn, 0xffffffff));
		ATF_CHECK_EQ(rw[i].max, read_attr(t, rw[i].idn));
	}

	/* bMaxDataInSize, bMaxDataOutSize and bMaxNumOfRTT */
	ATF_CHECK_EQ(geo[GEO_OFF(bMaxInBufferSize)], read_attr(t, 0x07));
	ATF_CHECK_EQ(0xfa,
	    write_attr(t, 0x07, geo[GEO_OFF(bMaxInBufferSize)] + 1));
	ATF_CHECK_EQ(0, write_attr(t, 0x07, 8));
	ATF_CHECK_EQ(8, read_attr(t, 0x07));
	ATF_CHECK_EQ(geo[GEO_OFF(bMaxOutBufferSize)], read_attr(t, 0x08));
	ATF_CHECK_EQ(0xfa,
	    write_attr(t, 0x08, geo[GEO_OFF(bMaxOutBufferSize)] + 1));
	ATF_CHECK_EQ(0, write_attr(t, 0x08, 8));
	ATF_CHECK_EQ(8, read_attr(t, 0x08));
	ATF_CHECK_EQ(2, read_attr(t, 0x0c));
	ATF_CHECK_EQ(0xfa,
	    write_attr(t, 0x0c, dev[DEV_OFF(bDeviceRTTCap)] + 1));
	ATF_CHECK_EQ(0, write_attr(t, 0x0c, dev[DEV_OFF(bDeviceRTTCap)]));
	ATF_CHECK_EQ(dev[DEV_OFF(bDeviceRTTCap)], read_attr(t, 0x0c));

	/* bOutOfOrderDataEn is written once. */
	ATF_CHECK_EQ(0, read_attr(t, 0x04));
	ATF_CHECK_EQ(0xfa, write_attr(t, 0x04, 2));
	ATF_CHECK_EQ(0, write_attr(t, 0x04, 1));
	ATF_CHECK_EQ(0xf8, write_attr(t, 0x04, 0));
	ATF_CHECK_EQ(1, read_attr(t, 0x04));

	/* bConfigDescrLock: the LUs are configured on the host. */
	ATF_CHECK_EQ(1, read_attr(t, 0x0b));
	ATF_CHECK_EQ(0xf8, write_attr(t, 0x0b, 0));
	ATF_CHECK_EQ(1, read_attr(t, 0x0b));

	/* dSecondsPassed is write only. */
	ATF_CHECK_EQ(0, write_attr(t, 0x0f, 0xffffffff));
	ATF_CHECK_EQ(0xf6,
	    query_code(t, UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE, 0x0f, 0, 0, 0));

	ATF_CHECK_EQ(0x11, read_attr(t, 0x02));		/* Active */
	for (i = 0; i < nitems(ro); i++) {
		ATF_CHECK_EQ(ro[i] == 0x02 ? 0x11 : 0, read_attr(t, ro[i]));
		ATF_CHECK_EQ_MSG(0xf7, write_attr(t, ro[i], 0),
		    "attribute %02xh", ro[i]);
	}

	/* Reserved ones and those of FFU, PSA and Write Booster */
	for (i = 0; i < nitems(absent); i++)
		ATF_CHECK_EQ_MSG(0xfd, query_code(t,
		    UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE, absent[i], 0, 0, 0),
		    "attribute %02xh", absent[i]);
	for (idn = 0x18; idn <= 0xff; idn++) {
		if (idn == 0x30)	/* see attr_timestamp */
			continue;
		ATF_CHECK_EQ_MSG(0xfd, query_code(t,
		    UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE, idn, 0, 0, 0),
		    "attribute %02xh", idn);
		ATF_CHECK_EQ_MSG(0xfd, write_attr(t, idn, 0),
		    "attribute %02xh", idn);
	}
}

/* Reads all attributes up to 17h, also the response codes. */
static void
read_all_attrs(struct tctx *t, uint64_t values[0x18])
{
	const struct ufshci_query_response_upiu *resp;
	int idn;

	for (idn = 0; idn < 0x18; idn++) {
		/* The SELECTOR of wContextConf starts at 1. */
		resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST,
		    UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE, idn, 0, idn == 0x10, 0);
		values[idn] = (uint64_t)resp->header.response << 32 |
		    be32toh(resp->value_32);
	}
}

/* UFS 4.1 qTimestamp, which is write only and has 8 bytes */
ATF_TC_WITHOUT_HEAD(attr_timestamp);
ATF_TC_BODY(attr_timestamp, tc)
{
	static const uint64_t times[] = {
		0x18843ec8c2d3a4b5, 0, 1, 0xffffffff, 0x100000000,
		0x8000000000000000, 0xffffffffffffffff
	};
	static const struct {
		uint8_t	index;
		uint8_t	sel;
		uint8_t	code;
	} refused[] = {
		{ 1, 0, 0xfc }, { 0xff, 0, 0xfc }, { 0, 1, 0xfb },
		{ 0, 0xff, 0xfb }
	};
	const uint8_t func = UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST;
	const uint8_t rd = UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE;
	const uint8_t wr = UFSHCI_QUERY_OPCODE_WRITE_ATTRIBUTE;
	const struct ufshci_query_response_upiu *resp;
	uint64_t before[0x18], after[0x18];
	struct tctx *t;
	size_t i;
	int idn;

	t = new_running("");
	ATF_CHECK_EQ(0, write_attr(t, 0x03, 5));	/* bActiveICCLevel */
	ATF_CHECK_EQ(0, write_attr(t, 0x0a, 3));	/* bRefClkFreq */
	read_all_attrs(t, before);

	/* The response has all 8 bytes of the request. */
	for (i = 0; i < nitems(times); i++) {
		resp = query(t, func, wr, 0x30, 0, 0, times[i]);
		ATF_CHECK_EQ_MSG(0, resp->header.response, "case %zu", i);
		ATF_CHECK_EQ_MSG(times[i], be64toh(resp->value_64),
		    "case %zu", i);
	}

	/* A refused request has a value too, but its response has 0. */
	for (i = 0; i < nitems(refused); i++) {
		resp = query(t, func, wr, 0x30, refused[i].index,
		    refused[i].sel, times[0]);
		ATF_CHECK_EQ_MSG(refused[i].code, resp->header.response,
		    "case %zu", i);
		ATF_CHECK_EQ_MSG(0, resp->value_64, "case %zu", i);
	}
	resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST, rd, 0x30, 0, 0,
	    times[0]);
	ATF_CHECK_EQ(0xf6, resp->header.response);
	ATF_CHECK_EQ(0, resp->value_64);

	/* The others around it, such as 34h qDeviceLevelExceptionID */
	for (idn = 0x2f; idn <= 0x34; idn++) {
		if (idn == 0x30)
			continue;
		ATF_CHECK_EQ_MSG(0xfd, query_code(t, rd, idn, 0, 0, 0),
		    "attribute %02xh", idn);
		ATF_CHECK_EQ_MSG(0xfd, query(t, func, wr, idn, 0, 0,
		    times[0])->header.response, "attribute %02xh", idn);
	}

	/* No other attribute changes, and 04h can still be written once. */
	read_all_attrs(t, after);
	for (idn = 0; idn < 0x18; idn++)
		ATF_CHECK_EQ_MSG(before[idn], after[idn],
		    "attribute %02xh", idn);
	ATF_CHECK_EQ(0, write_attr(t, 0x04, 1));
}

/* INDEX and SELECTOR of UFS 2.2 tables 14-25 and 14-27 */
ATF_TC_WITHOUT_HEAD(query_index_selector);
ATF_TC_BODY(query_index_selector, tc)
{
	const uint8_t rd = UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE;
	const uint8_t wr = UFSHCI_QUERY_OPCODE_WRITE_ATTRIBUTE;
	struct tctx *t;

	t = new_running("");

	/* One element for the device */
	ATF_CHECK_EQ(0xfc, query_code(t, rd, 0x0a, 1, 0, 0));
	ATF_CHECK_EQ(0xfb, query_code(t, rd, 0x0a, 0, 1, 0));
	ATF_CHECK_EQ(0xfc, query_code(t, wr, 0x0a, 0xff, 0, 0));
	ATF_CHECK_EQ(0xfb, query_code(t, wr, 0x0a, 0, 0xff, 0));
	ATF_CHECK_EQ(1, read_attr(t, 0x0a));
	ATF_CHECK_EQ(0xfc,
	    query_code(t, UFSHCI_QUERY_OPCODE_READ_FLAG, 0x04, 1, 0, 0));
	ATF_CHECK_EQ(0xfb,
	    query_code(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x04, 0, 1, 0));
	ATF_CHECK_EQ(1, read_flag(t, 0x04));

	/* dDynCapNeeded has one for each LU. */
	ATF_CHECK_EQ(0, query_code(t, rd, 0x09, 7, 0, 0));
	ATF_CHECK_EQ(0xfc, query_code(t, rd, 0x09, 8, 0, 0));
	ATF_CHECK_EQ(0xfb, query_code(t, rd, 0x09, 7, 1, 0));

	/* wContextConf: LUN and context ID 1 to 15.  No LU has contexts. */
	ATF_CHECK_EQ(0, query_code(t, rd, 0x10, 0, 1, 0));
	ATF_CHECK_EQ(0, query_code(t, rd, 0x10, 7, 15, 0));
	ATF_CHECK_EQ(0xfc, query_code(t, rd, 0x10, 8, 1, 0));
	ATF_CHECK_EQ(0xfb, query_code(t, rd, 0x10, 0, 0, 0));
	ATF_CHECK_EQ(0xfb, query_code(t, rd, 0x10, 0, 16, 0));
	ATF_CHECK_EQ(0, query_code(t, wr, 0x10, 0, 1, 0));
	ATF_CHECK_EQ(0xfa, query_code(t, wr, 0x10, 0, 1, 1));
}

/* UFS 2.2 table 10-42 */
ATF_TC_WITHOUT_HEAD(query_errors);
ATF_TC_BODY(query_errors, tc)
{
	static const uint8_t attrs[] = {
		0x7f, 0x18, 0x19, 0x1a, 0x1b, 0x2c, 0x2d, 0x2e, 0x2f
	};
	static const uint8_t funcs[] = { 0x00, 0x02, 0x40, 0x80, 0xc0, 0xff };
	const uint8_t rd = UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST;
	const uint8_t wr = UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST;
	struct tctx *t;
	size_t i;
	int op;

	t = new_running("");
	for (i = 0; i < nitems(attrs); i++)
		ATF_CHECK_EQ_MSG(0xfd, query_code(t,
		    UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE, attrs[i], 0, 0, 0),
		    "attribute %02xh", attrs[i]);
	ATF_CHECK_EQ(0xfd,
	    query_code(t, UFSHCI_QUERY_OPCODE_READ_FLAG, 0x07, 0, 0, 0));
	ATF_CHECK_EQ(0xfd,
	    query_code(t, UFSHCI_QUERY_OPCODE_READ_FLAG, 0x13, 0, 0, 0));
	ATF_CHECK_EQ(0xfd, read_desc_code(t, 0x0a, 0, 0));
	ATF_CHECK_EQ(0xfd, read_desc_code(t, 0x03, 0, 0));
	ATF_CHECK_EQ(0xfd, read_desc_code(t, 0x06, 0, 0));
	ATF_CHECK_EQ(0xfd, read_desc_code(t, 0xff, 0, 0));
	ATF_CHECK_EQ(0, read_attr(t, 0x17));
	ATF_CHECK_EQ(0xf7, write_attr(t, 0x17, 0));
	ATF_CHECK_EQ(0xf7, write_attr(t, 0x02, 0x11));
	ATF_CHECK_EQ(0xf7, query_code(t, UFSHCI_QUERY_OPCODE_WRITE_DESCRIPTOR,
	    UFSHCI_DESC_TYPE_CONFIGURATION, 0, 0, 230));
	ATF_CHECK_EQ(0xfc, read_desc_code(t, UFSHCI_DESC_TYPE_UNIT, 8, 0));

	/* The opcode does not fit the function. */
	for (op = UFSHCI_QUERY_OPCODE_READ_DESCRIPTOR; op <= 0xff; op++) {
		if (op != UFSHCI_QUERY_OPCODE_READ_DESCRIPTOR &&
		    op != UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE &&
		    op != UFSHCI_QUERY_OPCODE_READ_FLAG)
			ATF_CHECK_EQ_MSG(0xfe, query(t, rd, op, 1, 0, 0,
			    0)->header.response, "opcode %02xh", op);
		if (op != UFSHCI_QUERY_OPCODE_WRITE_DESCRIPTOR &&
		    op != UFSHCI_QUERY_OPCODE_WRITE_ATTRIBUTE &&
		    (op < UFSHCI_QUERY_OPCODE_SET_FLAG ||
		    op > UFSHCI_QUERY_OPCODE_TOGGLE_FLAG))
			ATF_CHECK_EQ_MSG(0xfe, query(t, wr, op, 1, 0, 0,
			    0)->header.response, "opcode %02xh", op);
	}
	for (i = 0; i < nitems(funcs); i++)
		ATF_CHECK_EQ_MSG(0xff, query(t, funcs[i],
		    UFSHCI_QUERY_OPCODE_READ_FLAG, 1, 0, 0,
		    0)->header.response, "function %02xh", funcs[i]);

	/* NOP is valid with both functions. */
	ATF_CHECK_EQ(0, query(t, rd, UFSHCI_QUERY_OPCODE_NOP, 0, 0, 0,
	    0)->header.response);
	ATF_CHECK_EQ(0, query(t, wr, UFSHCI_QUERY_OPCODE_NOP, 0, 0, 0,
	    0)->header.response);
}

/* No descriptor can be written, whatever the lengths in the request are. */
ATF_TC_WITHOUT_HEAD(desc_write);
ATF_TC_BODY(desc_write, tc)
{
	static const uint16_t lengths[] = { 0, 1, 230, 256, 480, 481, 0xffff };
	const struct ufshci_query_response_upiu *resp;
	struct ufshci_query_request_upiu *req;
	uint8_t before[230];
	const uint8_t *desc;
	struct tctx *t;
	size_t i;
	int idn;

	t = new_running("");
	desc = read_desc(t, UFSHCI_DESC_TYPE_CONFIGURATION, 0);
	ATF_REQUIRE(desc != NULL);
	memcpy(before, desc, sizeof(before));

	for (i = 0; i < nitems(lengths); i++) {
		t_query(t, 0, UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST,
		    UFSHCI_QUERY_OPCODE_WRITE_DESCRIPTOR,
		    UFSHCI_DESC_TYPE_CONFIGURATION, 0, 0, lengths[i]);
		req = t_mem(t,
		    t_utrd(t, 0)->utp_command_descriptor_base_address);
		memset(req->command_data, 0x01, UFSHCI_UTP_XFER_REQ_SIZE - 32);
		if (i % 2 != 0)		/* LENGTH need not match */
			req->length = htobe16(2);
		t_ring(t, 1);
		check_completed(t, 0, 0);
		resp = (const void *)t_resp(t, 0);
		ATF_CHECK_EQ(0xf7, resp->header.response);
		ATF_CHECK_EQ(0, resp->header.data_segment_length);
	}
	desc = read_desc(t, UFSHCI_DESC_TYPE_CONFIGURATION, 0);
	ATF_REQUIRE(desc != NULL);
	ATF_CHECK_EQ(0, memcmp(before, desc, sizeof(before)));

	/* The others that exist, and two that do not */
	for (idn = 0; idn <= 0x0a; idn++)
		ATF_CHECK_EQ_MSG(idn == 0x03 || idn == 0x06 || idn == 0x0a ?
		    0xfd : 0xf7, query_code(t,
		    UFSHCI_QUERY_OPCODE_WRITE_DESCRIPTOR, idn, 0, 0, 2),
		    "descriptor %02xh", idn);
}

/* UFS 2.2 table 7-3, Host UniPro Warm Reset */
ATF_TC_WITHOUT_HEAD(query_reset);
ATF_TC_BODY(query_reset, tc)
{
	struct ufs_dev *dev;
	struct tctx *t;

	t = new_running("");

	/* Persistent, write once and power on reset */
	ATF_CHECK_EQ(0, write_attr(t, 0x0a, 0));	/* bRefClkFreq */
	ATF_CHECK_EQ(0, write_attr(t, 0x00, 1));	/* bBootLunEn */
	ATF_CHECK_EQ(0, write_attr(t, 0x07, 8));	/* bMaxDataInSize */
	ATF_CHECK_EQ(0, write_attr(t, 0x0c, 1));	/* bMaxNumOfRTT */
	ATF_CHECK_EQ(0, write_attr(t, 0x04, 1));	/* bOutOfOrderDataEn */
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x02));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x03));
	/* Volatile */
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x04));
	ATF_CHECK_EQ(0, write_attr(t, 0x03, 5));	/* bActiveICCLevel */
	ATF_CHECK_EQ(0, write_attr(t, 0x0d, 4));
	/* Cleared by the device */
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x06));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x08));

	dev = t_dev();
	ATF_REQUIRE(dev != NULL);
	ATF_CHECK_EQ(0x11, ufs_dev_power_mode(dev));
	ufs_dev_set_power_mode(dev, 0x22);
	ATF_CHECK_EQ(0x22, ufs_dev_power_mode(dev));
	ATF_CHECK_EQ(0x22, read_attr(t, 0x02));

	ufs_query_reset(dev);

	ATF_CHECK_EQ(0, read_attr(t, 0x0a));
	ATF_CHECK_EQ(1, read_attr(t, 0x00));
	ATF_CHECK_EQ(8, read_attr(t, 0x07));
	ATF_CHECK_EQ(1, read_attr(t, 0x0c));
	ATF_CHECK_EQ(1, read_attr(t, 0x04));
	ATF_CHECK_EQ(0xf8, write_attr(t, 0x04, 0));
	ATF_CHECK_EQ(1, read_flag(t, 0x02));
	ATF_CHECK_EQ(1, read_flag(t, 0x03));
	ATF_CHECK_EQ(0xf8, write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x03));

	ATF_CHECK_EQ(1, read_flag(t, 0x04));
	ATF_CHECK_EQ(0, read_attr(t, 0x03));
	ATF_CHECK_EQ(0, read_attr(t, 0x0d));
	ATF_CHECK_EQ(0, read_attr(t, 0x06));
	ATF_CHECK_EQ(0, read_flag(t, 0x08));
	ATF_CHECK_EQ(0x11, read_attr(t, 0x02));
}

/* UFS 2.2 10.7.2: LUN 0 does not exist, so the sense is 5/25/00. */
ATF_TC_WITHOUT_HEAD(command_unsupported);
ATF_TC_BODY(command_unsupported, tc)
{
	static const uint8_t test_unit_ready[16];
	const struct ufshci_cmd_response_upiu *resp;
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_cdb(t, 7, 2, test_unit_ready, UFSHCI_DATA_DIRECTION_NO_DATA_TRANSFER,
	    0, 0);
	/* 32 bytes and 20 of sense data, the smallest area that is enough */
	t_utrd(t, 7)->response_upiu_length = 52 / 4;
	t_ring(t, 1u << 7);
	check_completed(t, 7, 0);
	resp = (const void *)t_resp(t, 7);
	ATF_CHECK_EQ(0x21, resp->header.trans_type);
	ATF_CHECK_EQ(2, resp->header.lun);
	ATF_CHECK_EQ(7, resp->header.task_tag);
	ATF_CHECK_EQ(0, resp->header.response);
	ATF_CHECK_EQ(0x02, resp->header.ext_iid_or_status);
	ATF_CHECK_EQ(20, be16toh(resp->header.data_segment_length));
	ATF_CHECK_EQ(18, be16toh(resp->sense_data_len));
	ATF_CHECK_EQ(0x70, resp->sense_data[0]);
	ATF_CHECK_EQ(0x05, resp->sense_data[2]);
	ATF_CHECK_EQ(10, resp->sense_data[7]);
	ATF_CHECK_EQ(0x25, resp->sense_data[12]);
	ATF_CHECK_EQ(0, resp->sense_data[13]);
}

/* UFS 2.2 10.7.10 */
ATF_TC_WITHOUT_HEAD(reject_upiu);
ATF_TC_BODY(reject_upiu, tc)
{
	/* A reserved code, and NOP OUT with the DD and with the HD bit */
	static const uint8_t types[] = { 0x1f, 0x40, 0x80 };
	struct ufshci_upiu_header *header;
	struct tctx *t;
	const uint8_t *resp;
	size_t i;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	for (i = 0; i < nitems(types); i++) {
		t_nop(t, 0);
		header = t_mem(t,
		    t_utrd(t, 0)->utp_command_descriptor_base_address);
		header->trans_type = types[i];
		header->lun = 5;
		header->task_tag = 0x21;
		header->iid = 3;
		t_ring(t, 1);
		check_completed(t, 0, 0);
		resp = t_resp(t, 0);
		ATF_CHECK_EQ(0x3f, resp[0]);
		ATF_CHECK_EQ(5, resp[2]);
		ATF_CHECK_EQ(0x21, resp[3]);
		ATF_CHECK_EQ(0x30, resp[4]);
		ATF_CHECK_EQ(1, resp[6]);		/* Target Failure */
		ATF_CHECK_EQ(1, resp[12]);	/* Invalid Transaction Type */
	}
}

/* Ends a held task the way the device layer does. */
static void
finish(struct tctx *t, struct ufs_task *task, enum ufs_outcome outcome,
    uint8_t ocs)
{

	task->outcome = outcome;
	task->ocs = ocs;
	if (outcome == UFS_OUT_RESPONSE) {
		memset(task->resp, 0x77, UFS_UPIU_SIZE);
		task->resp_len = UFS_UPIU_SIZE;
	}
	ufshci_task_done(t->pi->pi_arg, task);
}

/* A slot belongs to the controller until its UTRLDBR bit is cleared. */
ATF_TC_WITHOUT_HEAD(slot_ownership);
ATF_TC_BODY(slot_ownership, tc)
{
	struct ufs_task *task;
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	(void)t_irqs(t);
	t_hold(NULL, NULL);

	t_nop(t, 0);
	t_ring(t, 1);
	task = t_held(0);
	ATF_REQUIRE(task != NULL);
	check_unanswered(t, 0);

	/* A second write of the bit starts nothing. */
	t_ring(t, 1);
	ATF_CHECK_EQ(NULL, t_held(1));
	t_nop(t, 1);
	t_ring(t, 0x3);
	ATF_REQUIRE(t_held(1) != NULL);
	ATF_CHECK(t_held(1) != task);
	ATF_CHECK_EQ(NULL, t_held(2));
	ATF_CHECK_EQ(0x3, t_rd(t, 0x58));

	/* Completions may come in any order. */
	finish(t, t_held(1), UFS_OUT_RESPONSE, 0);
	check_completed(t, 1, 0);
	check_unanswered(t, 0);
	finish(t, task, UFS_OUT_RESPONSE, 0);
	check_completed(t, 0, 0);
	ATF_CHECK_EQ(2, t_irqs(t));

	t_nop(t, 0);
	t_ring(t, 1);
	ATF_CHECK_EQ(task, t_held(2));
}

ATF_TC_WITHOUT_HEAD(task_outcomes);
ATF_TC_BODY(task_outcomes, tc)
{
	struct ufshci_utp_xfer_req_desc *utrd;
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	t_hold(NULL, NULL);

	/* The UTRD is not read again after the slot was accepted. */
	t_nop(t, 0);
	t_ring(t, 1);
	ATF_REQUIRE(t_held(0) != NULL);
	utrd = t_utrd(t, 0);
	utrd->interrupt = 0;
	utrd->utp_command_descriptor_base_address = T_MEM_SIZE;
	utrd->response_upiu_offset = 0xffff;
	utrd->response_upiu_length = 0;
	finish(t, t_held(0), UFS_OUT_RESPONSE, 0);
	check_completed(t, 0, 0);
	ATF_CHECK_EQ(0x77, t_resp(t, 0)[0]);
	ATF_CHECK_EQ(0x77, t_resp(t, 0)[31]);
	ATF_CHECK_EQ(0, t_resp(t, 0)[32]);
	ATF_CHECK_EQ(1, t_rd(t, 0x20));
	t_wr(t, 0x20, 1);

	/* An OCS without a response UPIU, and UTRCS although I = 0 */
	t_nop(t, 1);
	t_utrd(t, 1)->interrupt = 0;
	t_ring(t, 1u << 1);
	ATF_REQUIRE(t_held(1) != NULL);
	finish(t, t_held(1), UFS_OUT_OCS, 0x03);
	check_completed(t, 1, 0x03);
	ATF_CHECK_EQ(0, t_resp(t, 1)[0]);
	ATF_CHECK_EQ(1, t_rd(t, 0x20));
	t_wr(t, 0x20, 1);

	/* An aborted task leaves no trace but the doorbell bit. */
	(void)t_irqs(t);
	t_nop(t, 2);
	t_ring(t, 1u << 2);
	ATF_REQUIRE(t_held(2) != NULL);
	finish(t, t_held(2), UFS_OUT_ABORTED, 0);
	check_unanswered(t, 2);
	ATF_CHECK_EQ(0, t_resp(t, 2)[0]);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_irqs(t));
	t_ring(t, 1u << 2);
	ATF_CHECK_EQ(NULL, t_held(3));
}

/* The data segment is copied as far as the task can hold it. */
ATF_TC_WITHOUT_HEAD(request_copy);
ATF_TC_BODY(request_copy, tc)
{
	struct ufshci_query_request_upiu *upiu;
	struct ufs_task *task;
	struct tctx *t;
	int i;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	t_hold(NULL, NULL);

	t_query(t, 0, UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST,
	    UFSHCI_QUERY_OPCODE_WRITE_DESCRIPTOR, 1, 0, 0, 0xffff);
	upiu = t_mem(t, t_utrd(t, 0)->utp_command_descriptor_base_address);
	memset(upiu->command_data, 0x5a, 480);
	t_ring(t, 1);
	task = t_held(0);
	ATF_REQUIRE(task != NULL);
	ATF_CHECK_EQ(0, memcmp(upiu, task->req, sizeof(task->req)));
	finish(t, task, UFS_OUT_RESPONSE, 0);
	check_completed(t, 0, 0);

	/* What the request does not have is 0, also after a longer one. */
	t_query(t, 0, UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST,
	    UFSHCI_QUERY_OPCODE_WRITE_DESCRIPTOR, 1, 0, 0, 3);
	memset(upiu->command_data, 0x5a, 480);
	t_ring(t, 1);
	ATF_REQUIRE_EQ(task, t_held(1));
	ATF_CHECK_EQ(0, memcmp(upiu, task->req, 32 + 3));
	for (i = 32 + 3; i < UFSHCI_UTP_XFER_REQ_SIZE; i++)
		ATF_REQUIRE_EQ_MSG(0, task->req[i], "byte %d", i);
}

/* Any thread can raise it, also when the lists are stopped already. */
ATF_TC_WITHOUT_HEAD(bus_error_late);
ATF_TC_BODY(bus_error_late, tc)
{
	struct tctx *t;
	int slot;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	t_hold(NULL, NULL);

	for (slot = 0; slot < 3; slot++) {
		t_nop(t, slot);
		if (slot != 1)
			t_utrd(t, slot)->response_upiu_offset = 0xffff;
		t_utrd(t, slot)->utp_command_descriptor_base_address =
		    T_MEM_SIZE - 128;
	}
	t_utrd(t, 1)->response_upiu_offset = 32 / 4;
	t_ring(t, 0x7);
	ATF_REQUIRE(t_held(2) != NULL);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	(void)t_irqs(t);

	for (slot = 0; slot < 3; slot += 2) {
		finish(t, t_held(slot), UFS_OUT_RESPONSE, 0);
		ATF_CHECK_EQ(1u << 17, t_rd(t, 0x20));
		ATF_CHECK_EQ(1, t_irqs(t));
		ATF_CHECK_EQ(0, t_rd(t, 0x60));
		check_unanswered(t, slot);
		t_wr(t, 0x20, 1u << 17);
	}
	/* The one that was running still completes, UFSHCI 5.4.5. */
	finish(t, t_held(1), UFS_OUT_RESPONSE, 0);
	check_completed(t, 1, 0);
}

static void *
reset_and_enable(void *arg)
{
	struct tctx *t = arg;

	t_wr(t, 0x34, 0);
	t_up(t);
	return (NULL);
}

/* Ends only if the controller lock is free. */
static void
reset_on_other_vcpu(void *arg)
{
	struct timespec deadline;
	pthread_t vcpu;

	ATF_REQUIRE_EQ(0, pthread_create(&vcpu, NULL, reset_and_enable, arg));
	ATF_REQUIRE_EQ(0, clock_gettime(CLOCK_REALTIME, &deadline));
	deadline.tv_sec += 10;
	ATF_REQUIRE_EQ_MSG(0, pthread_timedjoin_np(vcpu, NULL, &deadline),
	    "the reset does not end");
}

/* A reset while slot 1 is given to the device layer */
ATF_TC_WITHOUT_HEAD(reset_outstanding);
ATF_TC_BODY(reset_outstanding, tc)
{
	struct ufs_task *task;
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_hold(reset_on_other_vcpu, t);
	t_nop(t, 1);
	t_nop(t, 5);
	t_ring(t, 0x22);
	task = t_held(0);
	ATF_REQUIRE(task != NULL);

	/* The reset dropped slot 5, which was accepted but not started. */
	ATF_CHECK_EQ(NULL, t_held(1));
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(0x0f, t_utrd(t, 5)->overall_command_status);

	/* A task that still runs is not used for a new request. */
	t_hold(NULL, NULL);
	t_ring(t, 1u << 1);
	ATF_CHECK_EQ(NULL, t_held(1));

	/* The old request ends without a trace, whatever its outcome is. */
	(void)t_irqs(t);
	finish(t, task, UFS_OUT_RESPONSE, 0);
	ATF_CHECK_EQ(0x0f, t_utrd(t, 1)->overall_command_status);
	ATF_CHECK_EQ(0, t_resp(t, 1)[0]);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(0, t_rd(t, 0x64));
	ATF_CHECK_EQ(0, t_irqs(t));

	/* Both slots work again. */
	t_ring(t, 0x22);
	ATF_REQUIRE_EQ(task, t_held(1));
	ATF_REQUIRE(t_held(2) != NULL);
	finish(t, t_held(1), UFS_OUT_RESPONSE, 0);
	finish(t, t_held(2), UFS_OUT_RESPONSE, 0);
	check_completed(t, 1, 0);
	check_completed(t, 5, 0);
}

/*
 * Checks that the lists run and show nothing of a request from before the
 * reset, then resets again for the next case.
 */
static void
check_after_reset(struct tctx *t)
{

	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(1, t_rd(t, 0x60));
	ATF_CHECK_EQ(0, t_rd(t, 0x64));
	ATF_CHECK_EQ(1, t_rd(t, 0x80));
	ATF_CHECK_EQ(0, t_irqs(t));
	t_wr(t, 0x34, 0);
	t_up(t);
}

/* A reset while the controller reads a request or writes an answer */
ATF_TC_WITHOUT_HEAD(reset_during_access);
ATF_TC_BODY(reset_during_access, tc)
{
	struct ufshci_utp_xfer_req_desc *utrd;
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_nop(t, 0);
	t_on_map(reset_on_other_vcpu, t);
	t_ring(t, 1);
	ATF_CHECK_EQ(0x0f, t_utrd(t, 0)->overall_command_status);
	check_after_reset(t);

	/* A bad address from before the reset is not a new bus error. */
	t_wr(t, 0x50, 0x40000000);			/* UTRLBA */
	t_on_map(reset_on_other_vcpu, t);
	t_ring(t, 1);
	check_after_reset(t);

	(void)nop_at(t, T_MEM_SIZE);
	t_on_map(reset_on_other_vcpu, t);
	t_ring(t, 1);
	check_after_reset(t);

	t_hold(NULL, NULL);
	t_nop(t, 0);
	t_ring(t, 1);
	ATF_REQUIRE(t_held(0) != NULL);
	t_on_map(reset_on_other_vcpu, t);
	finish(t, t_held(0), UFS_OUT_RESPONSE, 0);
	check_after_reset(t);

	utrd = nop_at(t, T_MEM_SIZE - 128);
	utrd->response_upiu_offset = 128 / 4;
	t_ring(t, 1);
	ATF_REQUIRE(t_held(1) != NULL);
	t_on_map(reset_on_other_vcpu, t);
	finish(t, t_held(1), UFS_OUT_RESPONSE, 0);
	check_after_reset(t);

	/* The slot is not blocked. */
	t_nop(t, 0);
	t_ring(t, 1);
	ATF_REQUIRE(t_held(2) != NULL);
	finish(t, t_held(2), UFS_OUT_RESPONSE, 0);
	check_completed(t, 0, 0);
}

ATF_TP_ADD_TCS(tp)
{
	ATF_TP_ADD_TC(tp, pci_identity);
	ATF_TP_ADD_TC(tp, reg_reset_values);
	ATF_TP_ADD_TC(tp, reg_access_size);
	ATF_TP_ADD_TC(tp, reg_read_only);
	ATF_TP_ADD_TC(tp, pcireg_override);
	ATF_TP_ADD_TC(tp, hce_enable);
	ATF_TP_ADD_TC(tp, link_startup);
	ATF_TP_ADD_TC(tp, dme_get);
	ATF_TP_ADD_TC(tp, dme_peer_link);
	ATF_TP_ADD_TC(tp, dme_errors);
	ATF_TP_ADD_TC(tp, power_mode_change);
	ATF_TP_ADD_TC(tp, hibern8);
	ATF_TP_ADD_TC(tp, irq_msix);
	ATF_TP_ADD_TC(tp, irq_enable_late);
	ATF_TP_ADD_TC(tp, irq_lintr);
	ATF_TP_ADD_TC(tp, list_registers);
	ATF_TP_ADD_TC(tp, nop);
	ATF_TP_ADD_TC(tp, ocs_command_type);
	ATF_TP_ADD_TC(tp, ocs_response_size);
	ATF_TP_ADD_TC(tp, stopped_list);
	ATF_TP_ADD_TC(tp, bus_error);
	ATF_TP_ADD_TC(tp, request_addresses);
	ATF_TP_ADD_TC(tp, high_memory);
	ATF_TP_ADD_TC(tp, doorbell_order);
	ATF_TP_ADD_TC(tp, desc_device);
	ATF_TP_ADD_TC(tp, desc_sizes);
	ATF_TP_ADD_TC(tp, desc_geometry);
	ATF_TP_ADD_TC(tp, desc_unit);
	ATF_TP_ADD_TC(tp, desc_configuration);
	ATF_TP_ADD_TC(tp, desc_strings);
	ATF_TP_ADD_TC(tp, desc_truncated);
	ATF_TP_ADD_TC(tp, desc_write);
	ATF_TP_ADD_TC(tp, flag_device_init);
	ATF_TP_ADD_TC(tp, flags);
	ATF_TP_ADD_TC(tp, flag_purge);
	ATF_TP_ADD_TC(tp, attr_ref_clk);
	ATF_TP_ADD_TC(tp, attributes);
	ATF_TP_ADD_TC(tp, attr_timestamp);
	ATF_TP_ADD_TC(tp, query_index_selector);
	ATF_TP_ADD_TC(tp, query_errors);
	ATF_TP_ADD_TC(tp, query_reset);
	ATF_TP_ADD_TC(tp, command_unsupported);
	ATF_TP_ADD_TC(tp, reject_upiu);
	ATF_TP_ADD_TC(tp, slot_ownership);
	ATF_TP_ADD_TC(tp, task_outcomes);
	ATF_TP_ADD_TC(tp, request_copy);
	ATF_TP_ADD_TC(tp, bus_error_late);
	ATF_TP_ADD_TC(tp, reset_outstanding);
	ATF_TP_ADD_TC(tp, reset_during_access);

	return (atf_no_error());
}
