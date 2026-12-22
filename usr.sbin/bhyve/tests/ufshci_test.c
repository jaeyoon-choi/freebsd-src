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

#include <sys/types.h>

#include <atf-c.h>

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

ATF_TP_ADD_TCS(tp)
{
	ATF_TP_ADD_TC(tp, pci_identity);
	ATF_TP_ADD_TC(tp, reg_reset_values);
	ATF_TP_ADD_TC(tp, reg_access_size);
	ATF_TP_ADD_TC(tp, reg_read_only);
	ATF_TP_ADD_TC(tp, pcireg_override);

	return (atf_no_error());
}
