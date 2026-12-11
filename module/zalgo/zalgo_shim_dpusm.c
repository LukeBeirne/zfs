// SPDX-License-Identifier: CDDL-1.0
/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source. A copy of the CDDL is also available via the Internet at
 * https://opensource.org/license/CDDL-1.0.
 */

/*
 * Copyright (c) 2026, TrueNAS.
 */

#include <sys/zalgo.h>
#include <sys/dmu_objset.h>
#include <sys/avl.h>
#include <sys/vdev_raidz_impl.h>
#include <dpusm/user_api.h>
#ifdef _KERNEL
#include <linux/module.h>
#endif

static const dpusm_uf_t *dpusm;
static zalgo_registration_t *dpusm_native_registration;
static zalgo_registration_t *dpusm_swap_registration;
static zalgo_registration_t *dpusm_gzip_registration;
static zalgo_registration_t *dpusm_lz4_registration;
static zalgo_registration_t *dpusm_zstd_registration;

static zalgo_registration_t *dpusm_raidz_registration;

enum {
	DPUSM_RAIDZ_GENERATED = ZALGO_OP_COUNT,
	DPUSM_RAIDZ_RECONSTRUCTED,
	DPUSM_RAIDZ_RESIDENT,
	DPUSM_RAIDZ_ERRORS,
	DPUSM_STAT_COUNT
};

static kstat_t *dpusm_ksp;
static kstat_named_t dpusm_stats[DPUSM_STAT_COUNT] = {
	[ZALGO_OP_CHECKSUM] = { "checksum_unsupported", KSTAT_DATA_UINT64 },
	[ZALGO_OP_COMPRESSION] = { "compression_unsupported",
	    KSTAT_DATA_UINT64 },
	[ZALGO_OP_DECOMPRESSION] = { "decompression_unsupported",
	    KSTAT_DATA_UINT64 },
	[ZALGO_OP_RAIDZ_GENERATE] = { "raidz_generate_unsupported",
	    KSTAT_DATA_UINT64 },
	[ZALGO_OP_RAIDZ_RECONSTRUCT] = { "raidz_reconstruct_unsupported",
	    KSTAT_DATA_UINT64 },
	[DPUSM_RAIDZ_GENERATED] = { "raidz_generated", KSTAT_DATA_UINT64 },
	[DPUSM_RAIDZ_RECONSTRUCTED] = { "raidz_reconstructed",
	    KSTAT_DATA_UINT64 },
	[DPUSM_RAIDZ_RESIDENT] = { "raidz_resident", KSTAT_DATA_UINT64 },
	[DPUSM_RAIDZ_ERRORS] = { "raidz_errors", KSTAT_DATA_UINT64 },
};

#define	ZALGO_DPUSM_FAILURE_QUARANTINE	3

/* One binding belongs to one dataset operation and survives in-flight I/O. */
typedef struct dpusm_binding {
	zalgo_binding_t zdc_binding;
	kmutex_t zdc_lock;
	void *zdc_provider;
	char *zdc_name;
	uint32_t zdc_refs;
	uint_t zdc_failures;
	hrtime_t zdc_retry;
	boolean_t zdc_native;
	boolean_t zdc_swap;
	int zdc_compress_caps;
	int zdc_decompress_caps;
	int zdc_raid_caps;
} dpusm_binding_t;

typedef struct zalgo_dataset {
	spa_t *zd_spa;
	uint64_t zd_id;
	objset_t *zd_owner;
	zalgo_policy_t zd_policy;
	avl_node_t zd_node;
} zalgo_dataset_t;

static avl_tree_t dpusm_datasets;
static kmutex_t dpusm_policy_lock;
static uint32_t dpusm_dataset_count;

typedef struct zalgo_dpusm_buffer {
	zalgo_buffer_t zdb_buffer;
	dpusm_binding_t *zdb_context;
	void *zdb_handle;
	size_t zdb_size;
	size_t zdb_capacity;
	boolean_t zdb_compression_output;
} zalgo_dpusm_buffer_t;

static dpusm_compress_t
zalgo_dpusm_compress_alg(zalgo_compress_subtype_t subtype, int level)
{
	if (subtype == ZG_COMPRESS_LZ4)
		return (DPUSM_COMPRESS_LZ4);
	if (subtype == ZG_COMPRESS_GZIP && level >= 1 && level <= 9)
		return ((dpusm_compress_t)1ULL << (level - 1));
	if (subtype == ZG_COMPRESS_ZSTD && level >= ZIO_ZSTD_LEVEL_MIN &&
	    level <= ZIO_ZSTD_LEVEL_MAX)
		return ((dpusm_compress_t)1ULL << (level + 9));
	return (0);
}

static boolean_t
zalgo_dpusm_compress_supported(dpusm_binding_t *ctx,
    zalgo_compress_subtype_t subtype, int level, boolean_t decompress)
{
	dpusm_compress_t alg = zalgo_dpusm_compress_alg(subtype, level);
	int caps = decompress ?
	    ctx->zdc_decompress_caps : ctx->zdc_compress_caps;

	return (alg != 0 && (caps & alg) != 0);
}

static void
zalgo_binding_rele(dpusm_binding_t *ctx)
{
	if (ctx == NULL || atomic_dec_32_nv(&ctx->zdc_refs) != 0)
		return;
	if (ctx->zdc_provider != NULL)
		(void) dpusm->put(ctx->zdc_provider);
	kmem_strfree(ctx->zdc_name);
	mutex_destroy(&ctx->zdc_lock);
	kmem_free(ctx, sizeof (*ctx));
}

/*
 * Resolve locally, outside DSL property callbacks. A dataset can be opened
 * before its provider is loaded. Rate-limit lookup retries on that host.
 */
static boolean_t
zalgo_binding_ready(dpusm_binding_t *ctx)
{
	if (ctx == NULL || dpusm == NULL)
		return (B_FALSE);
	mutex_enter(&ctx->zdc_lock);
	if (ctx->zdc_provider == NULL && gethrtime() >= ctx->zdc_retry) {
		dpusm_pc_t *caps = NULL;
		void *provider = dpusm->get(ctx->zdc_name);
		if (provider != NULL && dpusm->capabilities(provider,
		    &caps) == DPUSM_OK && caps != NULL) {
			const int fletcher = DPUSM_CHECKSUM_FLETCHER_4;
			int order = caps->checksum_byteorder;
			ctx->zdc_provider = provider;
			ctx->zdc_native = (caps->checksum & fletcher) &&
			    (order & DPUSM_BYTEORDER_NATIVE);
			ctx->zdc_swap = (caps->checksum & fletcher) &&
			    (order & DPUSM_BYTEORDER_BYTESWAP);
			ctx->zdc_compress_caps = caps->compress;
			ctx->zdc_decompress_caps = caps->decompress;
			ctx->zdc_raid_caps = caps->raid;
		} else {
			if (provider != NULL)
				(void) dpusm->put(provider);
			ctx->zdc_retry = gethrtime() + SEC2NSEC(5);
		}
	}
	boolean_t ready = ctx->zdc_provider != NULL &&
	    ctx->zdc_failures < ZALGO_DPUSM_FAILURE_QUARANTINE;
	mutex_exit(&ctx->zdc_lock);
	return (ready);
}

#ifdef _KERNEL
/* DPUSM is an explicit kernel-module dependency in this build. */
extern const dpusm_uf_t *dpusm_initialize_strong(void)
    __asm__("dpusm_initialize");
extern int dpusm_finalize_strong(void) __asm__("dpusm_finalize");
#endif

static zalgo_status_t
zalgo_dpusm_status(int result)
{
	switch (result) {
	case DPUSM_OK:
		return (ZALGO_OK);
	case DPUSM_NOT_IMPLEMENTED:
	case DPUSM_NOT_SUPPORTED:
		return (ZALGO_FALLBACK);
	case DPUSM_PROVIDER_NOT_EXISTS:
	case DPUSM_PROVIDER_UNREGISTERED:
	case DPUSM_PROVIDER_INVALIDATED:
		return (ZALGO_ACCELERATOR_DOWN);
	case DPUSM_PROVIDER_MISMATCH:
		return (ZALGO_PROVIDER_MISMATCH);
	case DPUSM_BAD_RESULT:
		return (ZALGO_BAD_RESULT);
	default:
		return (ZALGO_PROVIDER_ERROR);
	}
}

static void
zalgo_dpusm_account(dpusm_binding_t *ctx, zalgo_status_t status)
{
	mutex_enter(&ctx->zdc_lock);
	if (ctx->zdc_failures < ZALGO_DPUSM_FAILURE_QUARANTINE) {
		if (status == ZALGO_OK)
			ctx->zdc_failures = 0;
		else if (status != ZALGO_FALLBACK)
			ctx->zdc_failures++;
	}
	mutex_exit(&ctx->zdc_lock);
}

static int
zalgo_dpusm_fletcher4_once(const uint8_t *data, size_t datalen,
    zio_cksum_t *checksum)
{
	(void) data, (void) datalen, (void) checksum;
	return (ENOTSUP);
}

static void
zalgo_dpusm_buffer_release(zalgo_buffer_t *buffer)
{
	zalgo_dpusm_buffer_t *db = (zalgo_dpusm_buffer_t *)buffer;

	(void) dpusm->free(db->zdb_handle);
	zalgo_binding_rele(db->zdb_context);
	kmem_free(db, sizeof (*db));
}

static zalgo_status_t
zalgo_dpusm_copy_to_abd(void *handle, abd_t *dst, size_t size)
{
	dpusm_mv_t move = { .handle = handle, .offset = 0 };
	void *data = vmem_alloc(size, KM_SLEEP);

	ASSERT3U(size, <=, abd_get_size(dst));
	zalgo_status_t status =
	    zalgo_dpusm_status(dpusm->copy.to.generic(&move, data, size));
	if (status == ZALGO_OK)
		abd_copy_from_buf(dst, data, size);
	vmem_free(data, size);
	return (status);
}

static zalgo_status_t
zalgo_dpusm_buffer_onload(zalgo_buffer_t *buffer, abd_t *dst)
{
	zalgo_dpusm_buffer_t *db = (zalgo_dpusm_buffer_t *)buffer;

	zalgo_status_t status = zalgo_dpusm_copy_to_abd(
	    db->zdb_handle, dst, db->zdb_size);

	if (db->zdb_compression_output) {
		zalgo_dpusm_account(db->zdb_context, status);
	}
	return (status);
}

static zalgo_status_t
zalgo_dpusm_buffer_zero(zalgo_buffer_t *buffer, size_t offset, size_t size)
{
	zalgo_dpusm_buffer_t *db = (zalgo_dpusm_buffer_t *)buffer;

	if (dpusm->zero_fill == NULL)
		return (ZALGO_FALLBACK);
	if (offset > db->zdb_size || size > db->zdb_capacity - offset)
		return (ZALGO_BAD_RESULT);

	zalgo_status_t status = zalgo_dpusm_status(dpusm->zero_fill(
	    db->zdb_handle, offset, size));
	if (status == ZALGO_OK) {
		db->zdb_size = MAX(db->zdb_size, offset + size);
	} else if (status != ZALGO_FALLBACK && db->zdb_compression_output) {
		zalgo_dpusm_account(db->zdb_context, status);
	}
	return (status);
}

static zalgo_dpusm_buffer_t *
zalgo_dpusm_buffer_create(dpusm_binding_t *ctx, void *handle, size_t size,
    size_t capacity, boolean_t compression_output)
{
	zalgo_dpusm_buffer_t *db = kmem_alloc(sizeof (*db), KM_SLEEP);

	atomic_inc_32(&ctx->zdc_refs);

	db->zdb_buffer.zb_onload = zalgo_dpusm_buffer_onload;
	db->zdb_buffer.zb_zero = zalgo_dpusm_buffer_zero;
	db->zdb_buffer.zb_release = zalgo_dpusm_buffer_release;
	db->zdb_context = ctx;
	db->zdb_handle = handle;
	db->zdb_size = size;
	db->zdb_capacity = capacity;
	db->zdb_compression_output = compression_output;
	return (db);
}

static zalgo_status_t
zalgo_dpusm_upload(void *handle, abd_t *src, size_t size)
{
	void *data = abd_borrow_buf_copy(src, size);
	dpusm_mv_t move = { .handle = handle };
	zalgo_status_t status = zalgo_dpusm_status(
	    dpusm->copy.from.generic(&move, data, size));
	abd_return_buf(src, data, size);
	return (status);
}

/*
 * Reuse the provider allocation that backs this ABD, or upload its host
 * bytes. The caller releases an upload that was not attached to the ABD.
 */
static zalgo_status_t
zalgo_dpusm_input(dpusm_binding_t *ctx, abd_t *src, size_t size,
    void **input, boolean_t *temporary)
{
	zalgo_buffer_t *buffer = ABD_HANDLE(src);
	zalgo_status_t status;

	*temporary = B_FALSE;
	if (buffer != NULL) {
		if (buffer->zb_release == zalgo_dpusm_buffer_release) {
			zalgo_dpusm_buffer_t *db = (void *)buffer;

			if (db->zdb_size < size)
				return (ZALGO_BAD_RESULT);
			if (db->zdb_context->zdc_provider ==
			    ctx->zdc_provider) {
				*input = db->zdb_handle;
				return (ZALGO_OK);
			}
		}
		status = zalgo_abd_onload(src);
		if (status != ZALGO_OK)
			return (status);
	}

	void *handle = dpusm->alloc(ctx->zdc_provider, size);
	if (handle == NULL)
		return (ZALGO_PROVIDER_ERROR);

	status = zalgo_dpusm_upload(handle, src, size);
	if (status != ZALGO_OK) {
		(void) dpusm->free(handle);
		return (status);
	}

	*input = handle;
	if (src->abd_zalgo_offload) {
		zalgo_dpusm_buffer_t *db =
		    zalgo_dpusm_buffer_create(ctx, handle, size, size, B_FALSE);
		ABD_HANDLE(src) = &db->zdb_buffer;
	} else {
		*temporary = B_TRUE;
	}
	return (ZALGO_OK);
}

static zalgo_status_t
dpusm_codec(dpusm_binding_t *ctx, zalgo_compress_subtype_t subtype,
    boolean_t decompress, abd_t *src, abd_t *dst, size_t s_len, size_t d_len,
    int *level, size_t *c_len)
{
	void *input = NULL;
	void *dst_handle = NULL;
	size_t out_len = d_len;
	boolean_t temporary;
	boolean_t attach = !decompress && dst->abd_zalgo_offload;
	zalgo_status_t status;

	if (!zalgo_binding_ready(ctx) || level == NULL || s_len == 0 ||
	    d_len == 0)
		return (ZALGO_FALLBACK);
	if (!zalgo_dpusm_compress_supported(ctx, subtype, *level, decompress)) {
		zalgo_operation_t op = decompress ?
		    ZALGO_OP_DECOMPRESSION : ZALGO_OP_COMPRESSION;
		atomic_inc_64(&dpusm_stats[op].value.ui64);
		return (ZALGO_FALLBACK);
	}
	if (dpusm->alloc == NULL || dpusm->free == NULL ||
	    dpusm->copy.from.generic == NULL ||
	    dpusm->copy.to.generic == NULL ||
	    (decompress ? dpusm->decompress == NULL :
	    dpusm->compress == NULL)) {
		return (ZALGO_FALLBACK);
	}

	ASSERT3P(ABD_HANDLE(dst), ==, NULL);
	size_t capacity = attach ? abd_get_size(dst) : d_len;
	status = zalgo_dpusm_input(ctx, src, s_len, &input, &temporary);
	if (status != ZALGO_OK)
		goto out;

	dst_handle = dpusm->alloc(ctx->zdc_provider, capacity);
	if (dst_handle == NULL) {
		status = ZALGO_PROVIDER_ERROR;
		goto out;
	}

	int actual_level = *level;
	dpusm_compress_t alg = zalgo_dpusm_compress_alg(subtype, actual_level);
	if (decompress) {
		status = zalgo_dpusm_status(dpusm->decompress(alg,
		    &actual_level, input, s_len, dst_handle, &out_len));
		if (status == ZALGO_OK && out_len != d_len)
			status = ZALGO_BAD_RESULT;
	} else {
		status = zalgo_dpusm_status(dpusm->compress(alg, actual_level,
		    input, s_len, dst_handle, &out_len));
		if (status == ZALGO_OK &&
		    (out_len > d_len || out_len >= s_len)) {
			*c_len = s_len;
			goto out;
		}
		if (status == ZALGO_OK && out_len == 0)
			status = ZALGO_BAD_RESULT;
	}

	if (status != ZALGO_OK)
		goto out;

	if (attach) {
		zalgo_dpusm_buffer_t *output = zalgo_dpusm_buffer_create(ctx,
		    dst_handle, out_len, capacity, B_TRUE);

		ABD_HANDLE(dst) = &output->zdb_buffer;
		dst_handle = NULL;
		*c_len = out_len;
	} else {
		status = zalgo_dpusm_copy_to_abd(dst_handle, dst, out_len);
		if (status == ZALGO_OK) {
			if (decompress)
				*level = actual_level;
			else
				*c_len = out_len;
		}
	}

out:
	if (dst_handle != NULL)
		(void) dpusm->free(dst_handle);
	if (input != NULL && temporary)
		(void) dpusm->free(input);
	/* Attached compression output is accounted for at onload. */
	if (ABD_HANDLE(dst) == NULL)
		zalgo_dpusm_account(ctx, status);
	return (status);
}

#define	DPUSM_CODEC(name, subtype)					\
static zalgo_status_t							\
dpusm_compress_##name(zalgo_binding_t *b, abd_t *src, abd_t *dst,	\
    size_t s_len, size_t d_len, int level, size_t *c_len)		\
{									\
	return (dpusm_codec((void *)b, subtype, B_FALSE, src, dst,	\
	    s_len, d_len, &level, c_len));				\
}									\
static zalgo_status_t							\
dpusm_decompress_##name(zalgo_binding_t *b, abd_t *src, abd_t *dst,	\
    size_t s_len, size_t d_len, int *level)				\
{									\
	return (dpusm_codec((void *)b, subtype, B_TRUE, src, dst,	\
	    s_len, d_len, level, NULL));				\
}									\
static const zalgo_compress_ops_t zalgo_dpusm_##name##_ops = {		\
	.zgc_op_compress = dpusm_compress_##name,			\
	.zgc_op_decompress = dpusm_decompress_##name,			\
}

DPUSM_CODEC(gzip, ZG_COMPRESS_GZIP);
DPUSM_CODEC(lz4, ZG_COMPRESS_LZ4);
DPUSM_CODEC(zstd, ZG_COMPRESS_ZSTD);

static int
zalgo_dpusm_fletcher4_once_abd(abd_t *abd, size_t datalen,
    zio_cksum_t *checksum)
{
	(void) abd, (void) datalen, (void) checksum;
	return (ENOTSUP);
}

static zalgo_status_t dpusm_fletcher4_native(zalgo_binding_t *, abd_t *,
    size_t, zio_cksum_t *);
static zalgo_status_t dpusm_fletcher4_swap(zalgo_binding_t *, abd_t *,
    size_t, zio_cksum_t *);

static const zalgo_checksum_ops_t zalgo_dpusm_fletcher4_ops = {
	.zgc_op_once = zalgo_dpusm_fletcher4_once,
	.zgc_op_once_abd = zalgo_dpusm_fletcher4_once_abd,
	.zgc_op_once_binding = dpusm_fletcher4_native,
};

static const zalgo_checksum_ops_t zalgo_dpusm_fletcher4_swap_ops = {
	.zgc_op_once = zalgo_dpusm_fletcher4_once,
	.zgc_op_once_abd = zalgo_dpusm_fletcher4_once_abd,
	.zgc_op_once_binding = dpusm_fletcher4_swap,
};

static int
zalgo_shim_dpusm_init(void)
{
	if (dpusm != NULL)
		return (0);
#ifdef _KERNEL
	dpusm = dpusm_initialize_strong();
#else
	if (dpusm_initialize == NULL)
		return (ENOTSUP);
	dpusm = dpusm_initialize();
#endif
	return (dpusm == NULL ? ENODEV : 0);
}

static zalgo_status_t
dpusm_fletcher4(dpusm_binding_t *ctx, abd_t *abd, size_t datalen,
    zio_cksum_t *checksum, dpusm_checksum_byteorder_t byteorder)
{
	void *input;
	boolean_t temporary;
	zalgo_status_t status;

	if (!zalgo_binding_ready(ctx))
		return (ZALGO_FALLBACK);
	if (!(byteorder == DPUSM_BYTEORDER_NATIVE ?
	    ctx->zdc_native : ctx->zdc_swap)) {
		atomic_inc_64(&dpusm_stats[ZALGO_OP_CHECKSUM].value.ui64);
		return (ZALGO_FALLBACK);
	}
	if (dpusm->alloc == NULL || dpusm->free == NULL ||
	    dpusm->copy.from.generic == NULL ||
	    dpusm->copy.to.generic == NULL || dpusm->checksum == NULL) {
		return (ZALGO_FALLBACK);
	}

	boolean_t host_input = ABD_HANDLE(abd) == NULL;
	status = zalgo_dpusm_input(ctx, abd, datalen, &input, &temporary);
	if (status == ZALGO_OK) {
		status = zalgo_dpusm_status(dpusm->checksum(
		    DPUSM_CHECKSUM_FLETCHER_4, byteorder, input,
		    datalen, checksum, sizeof (*checksum)));
		if (temporary)
			(void) dpusm->free(input);
		else if (host_input && status != ZALGO_OK)
			zalgo_abd_release(abd);
	}
	zalgo_dpusm_account(ctx, status);
	return (status);
}

static zalgo_status_t
dpusm_fletcher4_native(zalgo_binding_t *ctx, abd_t *abd, size_t datalen,
    zio_cksum_t *checksum)
{
	return (dpusm_fletcher4((void *)ctx, abd, datalen, checksum,
	    DPUSM_BYTEORDER_NATIVE));
}

static zalgo_status_t
dpusm_fletcher4_swap(zalgo_binding_t *ctx, abd_t *abd, size_t datalen,
    zio_cksum_t *checksum)
{
	return (dpusm_fletcher4((void *)ctx, abd, datalen, checksum,
	    DPUSM_BYTEORDER_BYTESWAP));
}

typedef struct dpusm_raidz_col {
	void *handle;
	void *result;
	boolean_t missing;
	boolean_t output;
} dpusm_raidz_col_t;

static zalgo_status_t
dpusm_raidz_row(dpusm_binding_t *ctx, raidz_row_t *rr,
    const zalgo_buffer_t *source, const int *tgts, int ntgts)
{
	if (rr == NULL)
		return (ZALGO_FALLBACK);
	const int p = rr->rr_firstdatacol;
	const int n = rr->rr_cols;
	const boolean_t rec = ntgts != 0;
	const zalgo_operation_t op = rec ? ZALGO_OP_RAIDZ_RECONSTRUCT :
	    ZALGO_OP_RAIDZ_GENERATE;
	if (!zalgo_binding_ready(ctx) || p < 1 || p > VDEV_RAIDZ_MAXPARITY ||
	    n <= p || ntgts > p)
		return (ZALGO_FALLBACK);

	/* DPUSM requires generation capability to allocate a RAID row. */
	int caps = DPUSM_RAID_1_GEN << (p - 1);
	if (rec)
		caps |= DPUSM_RAID_1_REC << (p - 1);
	if ((ctx->zdc_raid_caps & caps) != caps ||
	    dpusm->raid.can_compute == NULL || dpusm->raid.alloc == NULL ||
	    dpusm->raid.set_column == NULL || dpusm->raid.free == NULL ||
	    (rec ? dpusm->raid.rec == NULL : dpusm->raid.gen == NULL) ||
	    dpusm->alloc == NULL || dpusm->free == NULL ||
	    dpusm->copy.from.generic == NULL ||
	    dpusm->copy.to.generic == NULL) {
		atomic_inc_64(&dpusm_stats[op].value.ui64);
		return (ZALGO_FALLBACK);
	}

	size_t *sizes = kmem_alloc(n * sizeof (*sizes), KM_SLEEP);
	dpusm_raidz_col_t *cols = kmem_zalloc(n * sizeof (*cols), KM_SLEEP);
	zalgo_status_t status = ZALGO_FALLBACK;
	void *row = NULL;
	size_t bytes = 0;
	int missing[VDEV_RAIDZ_MAXPARITY];
	for (int i = 0; i < ntgts; i++) {
		int c = tgts[i];
		if (c < 0 || c >= n || (i > 0 && c <= tgts[i - 1]))
			goto out;
		missing[i] = c;
		cols[c].missing = B_TRUE;
	}
	/* Reconstruction produces data. Missing parity is regenerated. */
	if (rec && missing[ntgts - 1] < p)
		goto out;
	for (int c = 0; c < n; c++) {
		raidz_col_t *rc = &rr->rr_col[c];
		sizes[c] = rc->rc_size;
		cols[c].output = rec ? c >= p && cols[c].missing : c < p;
		if (sizes[c] == 0 || rc->rc_abd == NULL ||
		    sizes[c] > abd_get_size(rc->rc_abd))
			goto out;
		if (c >= p)
			bytes += sizes[c];
	}

	status = zalgo_dpusm_status(dpusm->raid.can_compute(ctx->zdc_provider,
	    p, n - p, sizes, rec));
	if (status != ZALGO_OK) {
		if (status == ZALGO_FALLBACK)
			atomic_inc_64(&dpusm_stats[op].value.ui64);
		goto out;
	}

	const zalgo_dpusm_buffer_t *db = (const void *)source;
	boolean_t resident = source != NULL && dpusm->alloc_ref != NULL &&
	    source->zb_release == zalgo_dpusm_buffer_release &&
	    db->zdb_context->zdc_provider == ctx->zdc_provider &&
	    db->zdb_size == bytes;
	row = dpusm->raid.alloc(ctx->zdc_provider, p, n - p);
	if (row == NULL) {
		status = ZALGO_PROVIDER_ERROR;
		goto out;
	}
	size_t offset = 0;
	for (int c = 0; c < n; c++) {
		dpusm_raidz_col_t *col = &cols[c];
		if (resident && c >= p) {
			col->handle = dpusm->alloc_ref(db->zdb_handle, offset,
			    sizes[c]);
			offset += sizes[c];
		} else {
			col->handle = dpusm->alloc(ctx->zdc_provider, sizes[c]);
			if (col->handle != NULL && !col->output &&
			    !col->missing) {
				status = zalgo_dpusm_upload(col->handle,
				    rr->rr_col[c].rc_abd, sizes[c]);
				if (status != ZALGO_OK)
					goto out;
			}
		}
		if (col->handle == NULL) {
			status = ZALGO_PROVIDER_ERROR;
			goto out;
		}
		status = zalgo_dpusm_status(dpusm->raid.set_column(row, c,
		    col->handle, sizes[c]));
		if (status != ZALGO_OK)
			goto out;
	}

	status = zalgo_dpusm_status(rec ?
	    dpusm->raid.rec(row, missing, ntgts) : dpusm->raid.gen(row));
	/* Stage all outputs before changing even one host column. */
	for (int c = 0; status == ZALGO_OK && c < n; c++) {
		if (!cols[c].output)
			continue;
		dpusm_mv_t move = { .handle = cols[c].handle };
		cols[c].result = vmem_alloc(sizes[c], KM_SLEEP);
		status = zalgo_dpusm_status(dpusm->copy.to.generic(&move,
		    cols[c].result, sizes[c]));
	}
	if (status == ZALGO_OK && resident)
		atomic_inc_64(&dpusm_stats[DPUSM_RAIDZ_RESIDENT].value.ui64);
out:
	if (row != NULL)
		(void) dpusm->raid.free(row);
	for (int c = 0; c < n; c++) {
		if (cols[c].result != NULL) {
			if (status == ZALGO_OK)
				abd_copy_from_buf(rr->rr_col[c].rc_abd,
				    cols[c].result, sizes[c]);
			vmem_free(cols[c].result, sizes[c]);
		}
		if (cols[c].handle != NULL)
			(void) dpusm->free(cols[c].handle);
	}
	kmem_free(cols, n * sizeof (*cols));
	kmem_free(sizes, n * sizeof (*sizes));
	if (status == ZALGO_OK) {
		int stat = rec ? DPUSM_RAIDZ_RECONSTRUCTED :
		    DPUSM_RAIDZ_GENERATED;
		atomic_inc_64(&dpusm_stats[stat].value.ui64);
	} else if (status != ZALGO_FALLBACK) {
		atomic_inc_64(&dpusm_stats[DPUSM_RAIDZ_ERRORS].value.ui64);
	}
	zalgo_dpusm_account(ctx, status);
	return (status);
}

static zalgo_status_t
dpusm_raidz_generate(zalgo_binding_t *binding, raidz_row_t *rr,
    const zalgo_buffer_t *source)
{
	return (dpusm_raidz_row((void *)binding, rr, source, NULL, 0));
}

static zalgo_status_t
dpusm_raidz_reconstruct(zalgo_binding_t *binding, raidz_row_t *rr,
    const int *tgts, int ntgts)
{
	if (tgts == NULL || ntgts <= 0)
		return (ZALGO_FALLBACK);
	return (dpusm_raidz_row((void *)binding, rr, NULL, tgts, ntgts));
}

static const zalgo_raidz_ops_t dpusm_raidz_ops = {
	.zgr_generate = dpusm_raidz_generate,
	.zgr_reconstruct = dpusm_raidz_reconstruct,
};

static int
zalgo_dataset_compare(const void *a, const void *b)
{
	const zalgo_dataset_t *left = a, *right = b;
	int cmp = TREE_PCMP(left->zd_spa, right->zd_spa);
	return (cmp != 0 ? cmp : TREE_CMP(left->zd_id, right->zd_id));
}

void
zalgo_policy_copy(const zalgo_policy_t *src, zalgo_policy_t *dst)
{
	*dst = *src;
	for (int i = 0; i < ZALGO_OP_COUNT; i++) {
		dpusm_binding_t *ctx = (void *)dst->zp_binding[i];
		if (ctx != NULL)
			atomic_inc_32(&ctx->zdc_refs);
	}
}

void
zalgo_policy_hold(spa_t *spa, uint64_t id, zalgo_policy_t *policy)
{
	zalgo_dataset_t key = { .zd_spa = spa, .zd_id = id };

#ifdef _KERNEL
	if (atomic_load_32(&dpusm_dataset_count) == 0)
		return;
#endif

	mutex_enter(&dpusm_policy_lock);
	zalgo_dataset_t *ds = avl_find(&dpusm_datasets, &key, NULL);
	if (ds != NULL)
		zalgo_policy_copy(&ds->zd_policy, policy);
	mutex_exit(&dpusm_policy_lock);
}

void
zalgo_policy_rele(zalgo_policy_t *policy)
{
	for (int i = 0; i < ZALGO_OP_COUNT; i++)
		zalgo_binding_rele((void *)policy->zp_binding[i]);
}

void
zalgo_dpusm_set(void *arg, const char *propname, const char *name)
{
	objset_t *os = arg;
	zalgo_dataset_t key = {
		.zd_spa = dmu_objset_spa(os), .zd_id = dmu_objset_id(os)
	};
	zalgo_operation_t op;
	switch (zfs_name_to_prop(propname)) {
	case ZFS_PROP_DPUSM_CHECKSUM:
		op = ZALGO_OP_CHECKSUM;
		break;
	case ZFS_PROP_DPUSM_COMPRESSION:
		op = ZALGO_OP_COMPRESSION;
		break;
	case ZFS_PROP_DPUSM_DECOMPRESSION:
		op = ZALGO_OP_DECOMPRESSION;
		break;
	case ZFS_PROP_DPUSM_RAIDZ_GENERATE:
		op = ZALGO_OP_RAIDZ_GENERATE;
		break;
	case ZFS_PROP_DPUSM_RAIDZ_RECONSTRUCT:
		op = ZALGO_OP_RAIDZ_RECONSTRUCT;
		break;
	default:
		return;
	}

	boolean_t off = name[0] == '\0' || strcmp(name, "off") == 0;
	avl_index_t where;
	mutex_enter(&dpusm_policy_lock);
	zalgo_dataset_t *ds = avl_find(&dpusm_datasets, &key, &where);
	zalgo_policy_t stale = { 0 };
	if (ds != NULL && ds->zd_owner != os) {
		/* An evicting objset can overlap the next open of this ID. */
		stale = ds->zd_policy;
		memset(&ds->zd_policy, 0, sizeof (ds->zd_policy));
		ds->zd_owner = os;
	}
	if (ds == NULL) {
		if (off) {
			mutex_exit(&dpusm_policy_lock);
			return;
		}
		ds = kmem_zalloc(sizeof (*ds), KM_SLEEP);
		ds->zd_spa = key.zd_spa;
		ds->zd_id = key.zd_id;
		ds->zd_owner = os;
		avl_insert(&dpusm_datasets, ds, where);
		atomic_inc_32(&dpusm_dataset_count);
	}
	dpusm_binding_t *old = (void *)ds->zd_policy.zp_binding[op];
	if (old != NULL && strcmp(old->zdc_name, name) == 0) {
		mutex_exit(&dpusm_policy_lock);
		return;
	}

	dpusm_binding_t *ctx = NULL;
	if (!off) {
		ctx = kmem_zalloc(sizeof (*ctx), KM_SLEEP);
		ctx->zdc_binding.zb_impl = "dpusm";
		ctx->zdc_name = kmem_strdup(name);
		ctx->zdc_refs = 1;
		mutex_init(&ctx->zdc_lock, NULL, MUTEX_DEFAULT, NULL);
	}
	ds->zd_policy.zp_binding[op] = ctx ? &ctx->zdc_binding : NULL;
	boolean_t empty = off;
	for (int i = 0; empty && i < ZALGO_OP_COUNT; i++)
		empty = ds->zd_policy.zp_binding[i] == NULL;
	if (empty) {
		avl_remove(&dpusm_datasets, ds);
		atomic_dec_32(&dpusm_dataset_count);
		kmem_free(ds, sizeof (*ds));
	}
	mutex_exit(&dpusm_policy_lock);
	zalgo_binding_rele(old);
	zalgo_policy_rele(&stale);
}

void
zalgo_dpusm_close(objset_t *os)
{
	zalgo_dataset_t key = {
		.zd_spa = dmu_objset_spa(os), .zd_id = dmu_objset_id(os)
	};
	mutex_enter(&dpusm_policy_lock);
	zalgo_dataset_t *ds = avl_find(&dpusm_datasets, &key, NULL);
	if (ds == NULL || ds->zd_owner != os) {
		mutex_exit(&dpusm_policy_lock);
		return;
	}
	avl_remove(&dpusm_datasets, ds);
	atomic_dec_32(&dpusm_dataset_count);
	mutex_exit(&dpusm_policy_lock);
	zalgo_policy_rele(&ds->zd_policy);
	kmem_free(ds, sizeof (*ds));
}

int
zalgo_shim_dpusm_register(void)
{
	int error;

	mutex_init(&dpusm_policy_lock, NULL, MUTEX_DEFAULT, NULL);
	avl_create(&dpusm_datasets, zalgo_dataset_compare,
	    sizeof (zalgo_dataset_t), offsetof(zalgo_dataset_t, zd_node));
	dpusm_ksp = kstat_create("zfs", 0, "dpusm", "misc", KSTAT_TYPE_NAMED,
	    DPUSM_STAT_COUNT, KSTAT_FLAG_VIRTUAL);
	if (dpusm_ksp != NULL) {
		dpusm_ksp->ks_data = dpusm_stats;
		kstat_install(dpusm_ksp);
	}
	error = zalgo_shim_dpusm_init();
	if (error != 0 || dpusm->get == NULL || dpusm->put == NULL ||
	    dpusm->capabilities == NULL)
		return (0);
	error = zalgo_raidz_register_owner(ZG_RAIDZ_ROW, "dpusm", "DPUSM RAIDZ",
	    &dpusm_raidz_ops, ZALGO_PROVIDER_ACCELERATED, NULL,
	    &dpusm_raidz_registration);
	if (error != 0)
		return (error);
	error = zalgo_checksum_register_owner(ZG_CHECKSUM_FLETCHER4,
	    "dpusm", "DPUSM Fletcher4", &zalgo_dpusm_fletcher4_ops,
	    ZALGO_PROVIDER_ACCELERATED, NULL, &dpusm_native_registration);
	if (error != 0)
		return (error);
	error = zalgo_checksum_register_owner(ZG_CHECKSUM_FLETCHER4_SWAP,
	    "dpusm", "DPUSM Fletcher4 byteswap",
	    &zalgo_dpusm_fletcher4_swap_ops,
	    ZALGO_PROVIDER_ACCELERATED, NULL, &dpusm_swap_registration);
	if (error != 0)
		return (error);
	error = zalgo_compress_register_owner(ZG_COMPRESS_GZIP,
	    "dpusm", "DPUSM gzip", &zalgo_dpusm_gzip_ops,
	    ZALGO_PROVIDER_ACCELERATED, NULL, &dpusm_gzip_registration);
	if (error != 0)
		return (error);
	error = zalgo_compress_register_owner(ZG_COMPRESS_LZ4,
	    "dpusm", "DPUSM LZ4", &zalgo_dpusm_lz4_ops,
	    ZALGO_PROVIDER_ACCELERATED, NULL, &dpusm_lz4_registration);
	if (error != 0)
		return (error);
	return (zalgo_compress_register_owner(ZG_COMPRESS_ZSTD,
	    "dpusm", "DPUSM ZSTD", &zalgo_dpusm_zstd_ops,
	    ZALGO_PROVIDER_ACCELERATED, NULL, &dpusm_zstd_registration));
}

void
zalgo_shim_dpusm_fini(void)
{
	if (dpusm_ksp != NULL) {
		kstat_delete(dpusm_ksp);
		dpusm_ksp = NULL;
	}
	if (dpusm_raidz_registration != NULL) {
		(void) zalgo_raidz_unregister(dpusm_raidz_registration);
		dpusm_raidz_registration = NULL;
	}
	if (dpusm_zstd_registration != NULL) {
		(void) zalgo_compress_unregister(dpusm_zstd_registration);
		dpusm_zstd_registration = NULL;
	}
	if (dpusm_lz4_registration != NULL) {
		(void) zalgo_compress_unregister(dpusm_lz4_registration);
		dpusm_lz4_registration = NULL;
	}
	if (dpusm_gzip_registration != NULL) {
		(void) zalgo_compress_unregister(dpusm_gzip_registration);
		dpusm_gzip_registration = NULL;
	}
	if (dpusm_swap_registration != NULL) {
		(void) zalgo_checksum_unregister(dpusm_swap_registration);
		dpusm_swap_registration = NULL;
	}
	if (dpusm_native_registration != NULL) {
		(void) zalgo_checksum_unregister(dpusm_native_registration);
		dpusm_native_registration = NULL;
	}
	avl_destroy(&dpusm_datasets);
	mutex_destroy(&dpusm_policy_lock);
	if (dpusm != NULL) {
#ifdef _KERNEL
		(void) dpusm_finalize_strong();
#else
		if (dpusm_finalize != NULL)
			(void) dpusm_finalize();
#endif
		dpusm = NULL;
	}
}
