// SPDX-License-Identifier: CDDL-1.0
/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * https://opensource.org/license/CDDL-1.0.
 */

/*
 * Copyright (c) 2026, TrueNAS.
 */

#include "unit.h"

#include <sys/zalgo.h>

static MunitResult
test_zalgo_register(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	const zalgo_dummy_ops_t ops1 = (void *)(uintptr_t)42;
	const zalgo_dummy_ops_t ops2 = (void *)(uintptr_t)84;

	/* registration works */
	unit_ok(zalgo_dummy_register(ZG_DUMMY_0,
	    "ops1", "test dummy ops #1", &ops1));

	/* can't register same thing twice */
	unit_err(zalgo_dummy_register(ZG_DUMMY_0,
	    "ops1", "test dummy ops #1", &ops1), EEXIST);

	/* ops can be reused with different subtype */
	unit_ok(zalgo_dummy_register(ZG_DUMMY_1,
	    "ops1", "test dummy ops #1", &ops1));

	/* new ops can be used with existing subtype */
	unit_ok(zalgo_dummy_register(ZG_DUMMY_0,
	    "ops2", "test dummy ops #2", &ops2));

	return (MUNIT_OK);
}

static MunitResult
test_zalgo_hold(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	const zalgo_dummy_ops_t ops1 = (void *)(uintptr_t)42;
	const zalgo_dummy_ops_t ops2 = (void *)(uintptr_t)84;

	/* register ops for subtype 0, and two ops for subtype 1 */
	unit_ok(zalgo_dummy_register(ZG_DUMMY_1,
	    "ops2", "test dummy ops #2", &ops2));
	unit_ok(zalgo_dummy_register(ZG_DUMMY_0,
	    "ops1", "test dummy ops #1", &ops1));
	unit_ok(zalgo_dummy_register(ZG_DUMMY_1,
	    "ops1", "test dummy ops #1", &ops1));

	zalgo_dummy_hold_t *hold;

	/* subtype 0 returns only the one we registered */
	hold = zalgo_dummy_hold(ZG_DUMMY_0);
	unit_ptr_eq(zalgo_dummy_ops(hold), &ops1);
	zalgo_dummy_rele(hold);

	/* subtype 1 returns either */
	hold = zalgo_dummy_hold(ZG_DUMMY_1);
	unit_true(zalgo_dummy_ops(hold) == &ops1 ||
	    zalgo_dummy_ops(hold) == &ops2);
	zalgo_dummy_rele(hold);

	/* none registered for subtype 2 */
	unit_ptr_null(zalgo_dummy_hold(ZG_DUMMY_2));

	return (MUNIT_OK);
}

static MunitResult
test_zalgo_select(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	const zalgo_dummy_ops_t ops1 = (void *)(uintptr_t)42;
	const zalgo_dummy_ops_t ops2 = (void *)(uintptr_t)84;

	/* register two for subtype 0 */
	unit_ok(zalgo_dummy_register(ZG_DUMMY_0,
	    "ops1", "test dummy ops #1", &ops1));
	unit_ok(zalgo_dummy_register(ZG_DUMMY_0,
	    "ops2", "test dummy ops #2", &ops2));

	/* can't select an id that hasn't been registered */
	unit_err(zalgo_dummy_select(ZG_DUMMY_0, "opsX"), ENOENT);

	zalgo_dummy_hold_t *hold;

	/* selecting an id then hold yields those ops */
	unit_ok(zalgo_dummy_select(ZG_DUMMY_0, "ops1"));
	hold = zalgo_dummy_hold(ZG_DUMMY_0);
	unit_ptr_eq(zalgo_dummy_ops(hold), &ops1);
	zalgo_dummy_rele(hold);

	/* same, for different id */
	unit_ok(zalgo_dummy_select(ZG_DUMMY_0, "ops2"));
	hold = zalgo_dummy_hold(ZG_DUMMY_0);
	unit_ptr_eq(zalgo_dummy_ops(hold), &ops2);
	zalgo_dummy_rele(hold);

	/* next hold continues to get the selected id */
	hold = zalgo_dummy_hold(ZG_DUMMY_0);
	unit_ptr_eq(zalgo_dummy_ops(hold), &ops2);
	zalgo_dummy_rele(hold);

	/* selecting the currently selected id is a no-op */
	unit_ok(zalgo_dummy_select(ZG_DUMMY_0, "ops2"));
	hold = zalgo_dummy_hold(ZG_DUMMY_0);
	unit_ptr_eq(zalgo_dummy_ops(hold), &ops2);
	zalgo_dummy_rele(hold);

	return (MUNIT_OK);
}

/* ========== */

/*
 * Compression dispatch.  The mock operations never touch their buffers, so
 * the tests use NULL ABD pointers.
 */

#define	TEST_C_LEN	123
#define	TEST_LEVEL	7

static zalgo_status_t
test_compress_ok(zalgo_binding_t *binding, abd_t *src, abd_t *dst, size_t s_len,
    size_t d_len, int level, size_t *c_len)
{
	(void) binding, (void) src, (void) dst, (void) s_len, (void) d_len;
	(void) level;
	*c_len = TEST_C_LEN;
	return (ZALGO_OK);
}

static zalgo_status_t
test_compress_incompressible(zalgo_binding_t *binding, abd_t *src, abd_t *dst,
    size_t s_len, size_t d_len, int level, size_t *c_len)
{
	(void) binding, (void) src, (void) dst, (void) d_len, (void) level;
	*c_len = s_len;
	return (ZALGO_OK);
}

static zalgo_status_t
test_compress_fail(zalgo_binding_t *binding, abd_t *src, abd_t *dst,
    size_t s_len, size_t d_len, int level, size_t *c_len)
{
	(void) binding, (void) src, (void) dst, (void) s_len, (void) d_len;
	(void) level, (void) c_len;
	return (ZALGO_ACCELERATOR_DOWN);
}

static zalgo_status_t
test_decompress_ok(zalgo_binding_t *binding, abd_t *src, abd_t *dst,
    size_t s_len, size_t d_len, int *level)
{
	(void) binding, (void) src, (void) dst, (void) s_len, (void) d_len;
	*level = TEST_LEVEL;
	return (ZALGO_OK);
}

static zalgo_status_t
test_decompress_fail(zalgo_binding_t *binding, abd_t *src, abd_t *dst,
    size_t s_len, size_t d_len, int *level)
{
	(void) binding, (void) src, (void) dst, (void) s_len, (void) d_len;
	(void) level;
	return (ZALGO_BAD_RESULT);
}

static const zalgo_compress_ops_t test_compress_ok_ops = {
	.zgc_op_compress = test_compress_ok,
	.zgc_op_decompress = test_decompress_ok,
};

static const zalgo_compress_ops_t test_compress_incompressible_ops = {
	.zgc_op_compress = test_compress_incompressible,
	.zgc_op_decompress = test_decompress_ok,
};

static const zalgo_compress_ops_t test_compress_fail_ops = {
	.zgc_op_compress = test_compress_fail,
	.zgc_op_decompress = test_decompress_fail,
};

static const zalgo_compress_ops_t test_compress_empty_ops = {
	.zgc_op_compress = NULL,
	.zgc_op_decompress = NULL,
};

static MunitResult
test_zalgo_compress_dispatch(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	size_t c_len = 0;
	int level = 0;

	/* nothing registered: the caller must use the CPU */
	unit_err(zalgo_compress_data_binding(NULL, ZG_COMPRESS_GZIP,
	    NULL, NULL, 4096, 4096, 1, &c_len), ZALGO_FALLBACK);
	unit_err(zalgo_decompress_data_binding(NULL, ZG_COMPRESS_GZIP,
	    NULL, NULL, 4096, 4096, &level), ZALGO_FALLBACK);

	/* a successful provider result is passed through */
	unit_ok(zalgo_compress_register_flags(ZG_COMPRESS_GZIP, "ok",
	    "test ok", &test_compress_ok_ops, ZALGO_PROVIDER_ACCELERATED));
	unit_ok(zalgo_compress_data_binding(NULL, ZG_COMPRESS_GZIP,
	    NULL, NULL, 4096, 4096, 1, &c_len));
	unit_eq(c_len, TEST_C_LEN);
	unit_ok(zalgo_decompress_data_binding(NULL, ZG_COMPRESS_GZIP,
	    NULL, NULL, 4096, 4096, &level));
	unit_eq(level, TEST_LEVEL);

	/* A dataset binding selects a node without changing other datasets. */
	zalgo_binding_t binding = { .zb_impl = "alternate" };
	unit_err(zalgo_compress_data_binding(&binding, ZG_COMPRESS_GZIP,
	    NULL, NULL, 4096, 4096, 1, &c_len), ZALGO_FALLBACK);
	unit_ok(zalgo_compress_register_flags(ZG_COMPRESS_GZIP, "alternate",
	    "test alternate", &test_compress_incompressible_ops,
	    ZALGO_PROVIDER_ACCELERATED));
	unit_ok(zalgo_compress_data_binding(&binding, ZG_COMPRESS_GZIP,
	    NULL, NULL, 4096, 4096, 1, &c_len));
	unit_eq(c_len, 4096);
	unit_ok(zalgo_compress_data_binding(NULL, ZG_COMPRESS_GZIP,
	    NULL, NULL, 4096, 4096, 1, &c_len));
	unit_eq(c_len, TEST_C_LEN);

	/* registration is per subtype */
	unit_err(zalgo_compress_data_binding(NULL, ZG_COMPRESS_LZ4,
	    NULL, NULL, 4096, 4096, 1, &c_len), ZALGO_FALLBACK);

	/* incompressible data is a valid result, not a failure */
	unit_ok(zalgo_compress_register_flags(ZG_COMPRESS_LZ4, "incomp",
	    "test incompressible", &test_compress_incompressible_ops,
	    ZALGO_PROVIDER_ACCELERATED));
	unit_ok(zalgo_compress_data_binding(NULL, ZG_COMPRESS_LZ4,
	    NULL, NULL, 4096, 4096, 0, &c_len));
	unit_eq(c_len, 4096);

	/* Dispatch preserves the cause for the caller. */
	unit_ok(zalgo_compress_register_flags(ZG_COMPRESS_ZSTD, "fail",
	    "test fail", &test_compress_fail_ops,
	    ZALGO_PROVIDER_ACCELERATED));
	unit_err(zalgo_compress_data_binding(NULL, ZG_COMPRESS_ZSTD,
	    NULL, NULL, 4096, 4096, 3, &c_len), ZALGO_ACCELERATOR_DOWN);
	unit_err(zalgo_decompress_data_binding(NULL, ZG_COMPRESS_ZSTD,
	    NULL, NULL, 4096, 4096, &level), ZALGO_BAD_RESULT);

	return (MUNIT_OK);
}

static zalgo_status_t
test_checksum_down(zalgo_binding_t *binding, abd_t *abd, size_t datalen,
    zio_cksum_t *checksum)
{
	(void) binding, (void) abd, (void) datalen, (void) checksum;
	return (ZALGO_ACCELERATOR_DOWN);
}

static int
test_checksum_ok(abd_t *abd, size_t datalen, zio_cksum_t *checksum)
{
	(void) abd, (void) datalen;
	ZIO_SET_CHECKSUM(checksum, 1, 2, 3, 4);
	return (0);
}

static const zalgo_checksum_ops_t test_checksum_down_ops = {
	.zgc_op_once_binding = test_checksum_down,
};

static const zalgo_checksum_ops_t test_checksum_ok_ops = {
	.zgc_op_once_abd = test_checksum_ok,
};

static MunitResult
test_zalgo_checksum_dispatch(const MunitParameter params[], void *data)
{
	(void) params, (void) data;
	zio_cksum_t checksum;

	unit_err(zalgo_checksum_dispatch_binding(NULL, ZG_CHECKSUM_FLETCHER4,
	    NULL, 4096, &checksum), ZALGO_FALLBACK);
	unit_ok(zalgo_checksum_register_flags(ZG_CHECKSUM_FLETCHER4, "down",
	    "test accelerator down", &test_checksum_down_ops,
	    ZALGO_PROVIDER_ACCELERATED));
	unit_err(zalgo_checksum_dispatch_binding(NULL, ZG_CHECKSUM_FLETCHER4,
	    NULL, 4096, &checksum), ZALGO_ACCELERATOR_DOWN);

	unit_ok(zalgo_checksum_register(ZG_CHECKSUM_FLETCHER4, "software",
	    "test software checksum", &test_checksum_ok_ops));
	unit_ok(zalgo_checksum_dispatch_binding(NULL, ZG_CHECKSUM_FLETCHER4,
	    NULL, 4096, &checksum));
	unit_eq(checksum.zc_word[0], 1);

	return (MUNIT_OK);
}

typedef struct test_abd_buffer {
	zalgo_buffer_t buffer;
	zalgo_status_t status;
	int loads;
	int releases;
} test_abd_buffer_t;

static zalgo_status_t
test_buffer_onload(zalgo_buffer_t *buffer, abd_t *abd)
{
	test_abd_buffer_t *test = (void *)buffer;

	unit_ptr_eq(ABD_HANDLE(abd), buffer);
	test->loads++;
	return (test->status);
}

static void
test_buffer_release(zalgo_buffer_t *buffer)
{
	test_abd_buffer_t *test = (void *)buffer;

	test->releases++;
}

static MunitResult
test_zalgo_abd_dispatch(const MunitParameter params[], void *data)
{
	(void) params, (void) data;
	test_abd_buffer_t backing = {
		.buffer = {
			.zb_onload = test_buffer_onload,
			.zb_release = test_buffer_release,
		},
		.status = ZALGO_ACCELERATOR_DOWN,
	};
	abd_t abd = { .abd_zalgo_buffer = &backing.buffer };
	size_t c_len = 0;

	unit_ok(zalgo_compress_register_flags(ZG_COMPRESS_GZIP, "accelerator",
	    "test accelerator", &test_compress_incompressible_ops,
	    ZALGO_PROVIDER_ACCELERATED));
	unit_ok(zalgo_compress_register(ZG_COMPRESS_GZIP, "software",
	    "test software", &test_compress_ok_ops));

	/* Accelerator dispatch leaves the backing available to its callback. */
	unit_ok(zalgo_compress_data_binding(NULL, ZG_COMPRESS_GZIP,
	    &abd, NULL, 4096, 4096, 1, &c_len));
	unit_ptr_eq(ABD_HANDLE(&abd), &backing.buffer);
	unit_eq(backing.loads, 0);

	/* Software cannot run if materialization failed. */
	unit_ok(zalgo_compress_select(ZG_COMPRESS_GZIP, "software"));
	unit_err(zalgo_compress_data_binding(NULL, ZG_COMPRESS_GZIP,
	    &abd, NULL, 4096, 4096, 1, &c_len), ZALGO_ACCELERATOR_DOWN);
	unit_ptr_eq(ABD_HANDLE(&abd), &backing.buffer);
	unit_eq(backing.loads, 1);
	unit_eq(backing.releases, 0);
	unit_eq(c_len, 4096);

	backing.status = ZALGO_OK;
	unit_ok(zalgo_compress_data_binding(NULL, ZG_COMPRESS_GZIP,
	    &abd, NULL, 4096, 4096, 1, &c_len));
	unit_ptr_null(ABD_HANDLE(&abd));
	unit_eq(backing.loads, 2);
	unit_eq(backing.releases, 1);
	unit_eq(c_len, TEST_C_LEN);

	return (MUNIT_OK);
}

static MunitResult
test_zalgo_compress_missing_ops(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	size_t c_len = 0;
	int level = 0;

	/* a provider without the requested operation is skipped */
	unit_ok(zalgo_compress_register_flags(ZG_COMPRESS_GZIP, "empty",
	    "test empty", &test_compress_empty_ops,
	    ZALGO_PROVIDER_ACCELERATED));
	unit_err(zalgo_compress_data_binding(NULL, ZG_COMPRESS_GZIP,
	    NULL, NULL, 4096, 4096, 1, &c_len), ZALGO_FALLBACK);
	unit_err(zalgo_decompress_data_binding(NULL, ZG_COMPRESS_GZIP,
	    NULL, NULL, 4096, 4096, &level), ZALGO_FALLBACK);

	return (MUNIT_OK);
}

static MunitResult
test_zalgo_compress_unregister(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	zalgo_registration_t *sw_reg = NULL, *accel_reg = NULL;
	zalgo_compress_hold_t *hold;
	size_t c_len = 0;

	/* an owner requires a registration handle */
	unit_err(zalgo_compress_register_owner(ZG_COMPRESS_GZIP, "ok",
	    "test ok", &test_compress_ok_ops, ZALGO_PROVIDER_ACCELERATED,
	    &sw_reg, NULL), EINVAL);

	unit_ok(zalgo_compress_register_owner(ZG_COMPRESS_GZIP, "fail",
	    "test software", &test_compress_fail_ops,
	    ZALGO_PROVIDER_SOFTWARE, NULL, &sw_reg));
	unit_ok(zalgo_compress_register_owner(ZG_COMPRESS_GZIP, "ok",
	    "test accelerated", &test_compress_ok_ops,
	    ZALGO_PROVIDER_ACCELERATED, NULL, &accel_reg));

	/* the first registration is selected; the software one is fallback */
	hold = zalgo_compress_hold(ZG_COMPRESS_GZIP);
	unit_ptr_eq(zalgo_compress_ops(hold), &test_compress_fail_ops);
	zalgo_compress_rele(hold);
	hold = zalgo_compress_hold_fallback(ZG_COMPRESS_GZIP);
	unit_ptr_eq(zalgo_compress_ops(hold), &test_compress_fail_ops);
	zalgo_compress_rele(hold);

	/* selecting the accelerated provider keeps the software fallback */
	unit_ok(zalgo_compress_select(ZG_COMPRESS_GZIP, "ok"));
	hold = zalgo_compress_hold(ZG_COMPRESS_GZIP);
	unit_ptr_eq(zalgo_compress_ops(hold), &test_compress_ok_ops);
	zalgo_compress_rele(hold);
	hold = zalgo_compress_hold_fallback(ZG_COMPRESS_GZIP);
	unit_ptr_eq(zalgo_compress_ops(hold), &test_compress_fail_ops);
	zalgo_compress_rele(hold);
	unit_ok(zalgo_compress_data_binding(NULL, ZG_COMPRESS_GZIP,
	    NULL, NULL, 4096, 4096, 1, &c_len));
	unit_eq(c_len, TEST_C_LEN);

	/* unregistering the selected provider reverts to software */
	unit_ok(zalgo_compress_unregister(accel_reg));
	hold = zalgo_compress_hold(ZG_COMPRESS_GZIP);
	unit_ptr_eq(zalgo_compress_ops(hold), &test_compress_fail_ops);
	zalgo_compress_rele(hold);
	unit_err(zalgo_compress_select(ZG_COMPRESS_GZIP, "ok"), ENOENT);

	/* with nothing registered, no hold is available */
	unit_ok(zalgo_compress_unregister(sw_reg));
	unit_ptr_null(zalgo_compress_hold(ZG_COMPRESS_GZIP));
	unit_ptr_null(zalgo_compress_hold_fallback(ZG_COMPRESS_GZIP));
	unit_err(zalgo_compress_unregister(NULL), EINVAL);

	return (MUNIT_OK);
}

static MunitResult
test_zalgo_compress_accel_only(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	zalgo_compress_hold_t *hold;

	/* an accelerated provider is never used as the fallback */
	unit_ok(zalgo_compress_register_flags(ZG_COMPRESS_LZ4, "ok",
	    "test accelerated", &test_compress_ok_ops,
	    ZALGO_PROVIDER_ACCELERATED));
	hold = zalgo_compress_hold(ZG_COMPRESS_LZ4);
	unit_ptr_eq(zalgo_compress_ops(hold), &test_compress_ok_ops);
	zalgo_compress_rele(hold);
	unit_ptr_null(zalgo_compress_hold_fallback(ZG_COMPRESS_LZ4));

	return (MUNIT_OK);
}

/* ========== */

static zalgo_status_t
test_raidz_rec(zalgo_binding_t *binding, struct raidz_row *rr,
    const int *tgts, int ntgts)
{
	(void) binding, (void) rr;
	unit_eq(ntgts, 2);
	unit_eq(tgts[0], 0);
	unit_eq(tgts[1], 3);
	return (ZALGO_ACCELERATOR_DOWN);
}

static MunitResult
test_zalgo_raidz_dispatch(const MunitParameter params[], void *data)
{
	(void) params, (void) data;
	const zalgo_raidz_ops_t ops = { .zgr_reconstruct = test_raidz_rec };
	zalgo_binding_t binding = { .zb_impl = "recovery" };
	zalgo_registration_t *reg;
	const int missing[] = { 0, 3 };

	unit_ok(zalgo_raidz_register_owner(ZG_RAIDZ_ROW, "recovery",
	    "test recovery", &ops, ZALGO_PROVIDER_ACCELERATED, NULL, &reg));
	unit_err(zalgo_raidz_reconstruct(NULL, NULL, missing, 2),
	    ZALGO_FALLBACK);
	unit_err(zalgo_raidz_generate(&binding, NULL, NULL), ZALGO_FALLBACK);
	unit_err(zalgo_raidz_reconstruct(&binding, NULL, missing, 2),
	    ZALGO_ACCELERATOR_DOWN);
	unit_ok(zalgo_raidz_unregister(reg));
	unit_err(zalgo_raidz_reconstruct(&binding, NULL, missing, 2),
	    ZALGO_FALLBACK);
	return (MUNIT_OK);
}

/* Test suite definition and boilerplate. */

static const MunitTest zalgo_tests[] = {
	UNIT_TEST("zalgo_register",	test_zalgo_register),
	UNIT_TEST("zalgo_hold",		test_zalgo_hold),

	UNIT_TEST("zalgo_select",	test_zalgo_select),

	UNIT_TEST("zalgo_compress_dispatch",
	    test_zalgo_compress_dispatch),
	UNIT_TEST("zalgo_raidz_dispatch", test_zalgo_raidz_dispatch),
	UNIT_TEST("zalgo_abd_dispatch", test_zalgo_abd_dispatch),
	UNIT_TEST("zalgo_checksum_dispatch",
	    test_zalgo_checksum_dispatch),
	UNIT_TEST("zalgo_compress_missing_ops",
	    test_zalgo_compress_missing_ops),
	UNIT_TEST("zalgo_compress_unregister",
	    test_zalgo_compress_unregister),
	UNIT_TEST("zalgo_compress_accel_only",
	    test_zalgo_compress_accel_only),

	{ 0 },
};

static const MunitSuite zalgo_test_suite = {
	"zalgo.",
	zalgo_tests,
	NULL,
	1,
	MUNIT_SUITE_OPTION_NONE,
};

int
main(int argc, char **argv)
{
	zalgo_init();

	int rc = munit_suite_main(&zalgo_test_suite, NULL, argc, argv);

	zalgo_fini();

	return (rc);
}
