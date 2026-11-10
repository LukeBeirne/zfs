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
#include <sys/list.h>
#include <dpusm/user_api.h>
#ifdef _KERNEL
#include <linux/module.h>
#endif

static const dpusm_uf_t *dpusm;
static zalgo_registration_t *dpusm_native_registration;
static zalgo_registration_t *dpusm_swap_registration;
static zalgo_registration_t *dpusm_gzip_registration;
static zalgo_registration_t *dpusm_lz4_registration;

#define	ZALGO_DPUSM_FAILURE_QUARANTINE	3

#define	ZALGO_DPUSM_GZIP_CAPS						\
	(DPUSM_COMPRESS_GZIP_1 | DPUSM_COMPRESS_GZIP_2 |		\
	DPUSM_COMPRESS_GZIP_3 | DPUSM_COMPRESS_GZIP_4 |			\
	DPUSM_COMPRESS_GZIP_5 | DPUSM_COMPRESS_GZIP_6 |			\
	DPUSM_COMPRESS_GZIP_7 | DPUSM_COMPRESS_GZIP_8 |			\
	DPUSM_COMPRESS_GZIP_9)

typedef struct zalgo_dpusm_context {
	spa_t *zdc_spa;
	void *zdc_provider;
	char *zdc_name;
	uint_t zdc_refs;
	boolean_t zdc_draining;
	boolean_t zdc_checksum;
	boolean_t zdc_native;
	boolean_t zdc_swap;
	boolean_t zdc_compress;
	boolean_t zdc_decompress;
	int zdc_compress_caps;
	int zdc_decompress_caps;
	uint_t zdc_failures;
	uint_t zdc_compress_failures;
	uint_t zdc_decompress_failures;
	kcondvar_t zdc_cv;
	list_node_t zdc_link;
} zalgo_dpusm_context_t;

typedef struct zalgo_dpusm_buffer {
	zalgo_buffer_t zdb_buffer;
	zalgo_dpusm_context_t *zdb_context;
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
	if (subtype == ZG_COMPRESS_ZSTD && level >= 1 && level <= 21)
		return ((dpusm_compress_t)1ULL << (level + 9));
	return (0);
}

static boolean_t
zalgo_dpusm_compress_supported(zalgo_dpusm_context_t *ctx,
    zalgo_compress_subtype_t subtype, int level, boolean_t decompress)
{
	dpusm_compress_t alg = zalgo_dpusm_compress_alg(subtype, level);
	int caps = decompress ?
	    ctx->zdc_decompress_caps : ctx->zdc_compress_caps;

	return (alg != 0 && (caps & alg) != 0);
}

static zalgo_dpusm_context_t *
zalgo_shim_dpusm_context_hold(spa_t *spa);
static void
zalgo_shim_dpusm_context_rele(zalgo_dpusm_context_t *ctx);

static kmutex_t dpusm_context_lock;
static kmutex_t dpusm_registration_lock;
static list_t dpusm_contexts;
static boolean_t dpusm_contexts_initialized;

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
zalgo_dpusm_checksum_account(zalgo_dpusm_context_t *ctx, zalgo_status_t status)
{
	mutex_enter(&dpusm_context_lock);
	if (status == ZALGO_OK) {
		ctx->zdc_failures = 0;
	} else if (++ctx->zdc_failures >= ZALGO_DPUSM_FAILURE_QUARANTINE) {
		ctx->zdc_checksum = B_FALSE;
	}
	mutex_exit(&dpusm_context_lock);
}

static int
zalgo_dpusm_fletcher4_once(const uint8_t *data, size_t datalen,
    zio_cksum_t *checksum)
{
	(void) data, (void) datalen, (void) checksum;
	return (ENOTSUP);
}

/*
 * Record the outcome of an attempted DPUSM compression or decompression.
 * Failures are counted consecutively; a success clears the count, and
 * ZALGO_DPUSM_FAILURE_QUARANTINE consecutive failures disable the operation
 * for the pool until its gate is set again.
 */
static void
zalgo_dpusm_compress_account(zalgo_dpusm_context_t *ctx, boolean_t decompress,
    boolean_t failed)
{
	uint_t *failures = decompress ?
	    &ctx->zdc_decompress_failures : &ctx->zdc_compress_failures;
	boolean_t *enabled = decompress ?
	    &ctx->zdc_decompress : &ctx->zdc_compress;

	mutex_enter(&dpusm_context_lock);
	if (!failed) {
		*failures = 0;
	} else if (++(*failures) >= ZALGO_DPUSM_FAILURE_QUARANTINE) {
		*enabled = B_FALSE;
	}
	mutex_exit(&dpusm_context_lock);
}

static void
zalgo_dpusm_buffer_release(zalgo_buffer_t *buffer)
{
	zalgo_dpusm_buffer_t *db = (zalgo_dpusm_buffer_t *)buffer;

	(void) dpusm->free(db->zdb_handle);
	zalgo_shim_dpusm_context_rele(db->zdb_context);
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
		zalgo_dpusm_compress_account(db->zdb_context, B_FALSE,
		    status != ZALGO_OK);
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
		zalgo_dpusm_compress_account(db->zdb_context, B_FALSE, B_TRUE);
	}
	return (status);
}

static zalgo_dpusm_buffer_t *
zalgo_dpusm_buffer_create(zalgo_dpusm_context_t *ctx, void *handle, size_t size,
    size_t capacity, boolean_t compression_output)
{
	zalgo_dpusm_buffer_t *db = kmem_alloc(sizeof (*db), KM_SLEEP);

	mutex_enter(&dpusm_context_lock);
	VERIFY3U(ctx->zdc_refs, >, 0);
	ctx->zdc_refs++;
	mutex_exit(&dpusm_context_lock);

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

/*
 * Reuse the provider allocation that backs this ABD, or upload its host
 * bytes. The caller releases an upload that was not attached to the ABD.
 */
static zalgo_status_t
zalgo_dpusm_input(zalgo_dpusm_context_t *ctx, abd_t *src, size_t size,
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
			if (db->zdb_context == ctx) {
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

	void *data = abd_borrow_buf_copy(src, size);
	dpusm_mv_t move = { .handle = handle, .offset = 0 };
	status = zalgo_dpusm_status(dpusm->copy.from.generic(&move, data,
	    size));
	abd_return_buf(src, data, size);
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
zalgo_dpusm_compress_impl(spa_t *spa, zalgo_compress_subtype_t subtype,
    boolean_t decompress, abd_t *src, abd_t *dst, size_t s_len, size_t d_len,
    int *level, size_t *c_len)
{
	zalgo_dpusm_context_t *ctx = zalgo_shim_dpusm_context_hold(spa);
	void *input = NULL;
	void *dst_handle = NULL;
	size_t out_len = d_len;
	boolean_t temporary, enabled;
	boolean_t attach = !decompress && dst->abd_zalgo_offload;
	zalgo_status_t status;

	if (ctx == NULL)
		return (ZALGO_FALLBACK);
	mutex_enter(&dpusm_context_lock);
	enabled = !ctx->zdc_draining &&
	    (decompress ? ctx->zdc_decompress : ctx->zdc_compress);
	mutex_exit(&dpusm_context_lock);
	if (!enabled || level == NULL || s_len == 0 || d_len == 0 ||
	    !zalgo_dpusm_compress_supported(ctx, subtype, *level, decompress)) {
		zalgo_shim_dpusm_context_rele(ctx);
		return (ZALGO_FALLBACK);
	}
	if (dpusm->alloc == NULL || dpusm->free == NULL ||
	    dpusm->copy.from.generic == NULL ||
	    dpusm->copy.to.generic == NULL ||
	    (decompress ? dpusm->decompress == NULL :
	    dpusm->compress == NULL)) {
		zalgo_shim_dpusm_context_rele(ctx);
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
		zalgo_dpusm_compress_account(ctx, decompress,
		    status != ZALGO_OK);
	zalgo_shim_dpusm_context_rele(ctx);
	return (status);
}

static zalgo_status_t
zalgo_dpusm_compress_gzip_spa(spa_t *spa, abd_t *src, abd_t *dst,
    size_t s_len, size_t d_len, int level, size_t *c_len)
{
	return (zalgo_dpusm_compress_impl(spa, ZG_COMPRESS_GZIP, B_FALSE,
	    src, dst, s_len, d_len, &level, c_len));
}

static zalgo_status_t
zalgo_dpusm_compress_lz4_spa(spa_t *spa, abd_t *src, abd_t *dst,
    size_t s_len, size_t d_len, int level, size_t *c_len)
{
	return (zalgo_dpusm_compress_impl(spa, ZG_COMPRESS_LZ4, B_FALSE,
	    src, dst, s_len, d_len, &level, c_len));
}

static zalgo_status_t
zalgo_dpusm_decompress_gzip_spa(spa_t *spa, abd_t *src, abd_t *dst,
    size_t s_len, size_t d_len, int *level)
{
	return (zalgo_dpusm_compress_impl(spa, ZG_COMPRESS_GZIP, B_TRUE,
	    src, dst, s_len, d_len, level, NULL));
}

static zalgo_status_t
zalgo_dpusm_decompress_lz4_spa(spa_t *spa, abd_t *src, abd_t *dst,
    size_t s_len, size_t d_len, int *level)
{
	return (zalgo_dpusm_compress_impl(spa, ZG_COMPRESS_LZ4, B_TRUE,
	    src, dst, s_len, d_len, level, NULL));
}

static const zalgo_compress_ops_t zalgo_dpusm_gzip_ops = {
	.zgc_op_compress_spa = zalgo_dpusm_compress_gzip_spa,
	.zgc_op_decompress_spa = zalgo_dpusm_decompress_gzip_spa,
};

static const zalgo_compress_ops_t zalgo_dpusm_lz4_ops = {
	.zgc_op_compress_spa = zalgo_dpusm_compress_lz4_spa,
	.zgc_op_decompress_spa = zalgo_dpusm_decompress_lz4_spa,
};

static int
zalgo_dpusm_fletcher4_once_abd(abd_t *abd, size_t datalen,
    zio_cksum_t *checksum)
{
	(void) abd, (void) datalen, (void) checksum;
	return (ENOTSUP);
}

static zalgo_status_t zalgo_dpusm_fletcher4_native_spa(spa_t *, abd_t *,
    size_t, zio_cksum_t *);
static zalgo_status_t zalgo_dpusm_fletcher4_byteswap_spa(spa_t *, abd_t *,
    size_t, zio_cksum_t *);

static const zalgo_checksum_ops_t zalgo_dpusm_fletcher4_ops = {
	.zgc_op_once = zalgo_dpusm_fletcher4_once,
	.zgc_op_once_abd = zalgo_dpusm_fletcher4_once_abd,
	.zgc_op_once_spa = zalgo_dpusm_fletcher4_native_spa,
};

static const zalgo_checksum_ops_t zalgo_dpusm_fletcher4_swap_ops = {
	.zgc_op_once = zalgo_dpusm_fletcher4_once,
	.zgc_op_once_abd = zalgo_dpusm_fletcher4_once_abd,
	.zgc_op_once_spa = zalgo_dpusm_fletcher4_byteswap_spa,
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

static zalgo_dpusm_context_t *
zalgo_shim_dpusm_context_hold(spa_t *spa)
{
	zalgo_dpusm_context_t *ctx;

	if (!dpusm_contexts_initialized)
		return (NULL);
	mutex_enter(&dpusm_context_lock);
	for (ctx = list_head(&dpusm_contexts); ctx != NULL;
	    ctx = list_next(&dpusm_contexts, ctx)) {
		if (ctx->zdc_spa == spa && !ctx->zdc_draining) {
			ctx->zdc_refs++;
			break;
		}
	}
	mutex_exit(&dpusm_context_lock);
	return (ctx);
}

static void
zalgo_shim_dpusm_context_rele(zalgo_dpusm_context_t *ctx)
{
	mutex_enter(&dpusm_context_lock);
	VERIFY3U(ctx->zdc_refs, >, 0);
	ctx->zdc_refs--;
	if (ctx->zdc_draining && ctx->zdc_refs == 0)
		cv_broadcast(&ctx->zdc_cv);
	mutex_exit(&dpusm_context_lock);
}

static zalgo_status_t
zalgo_dpusm_fletcher4_spa(spa_t *spa, abd_t *abd, size_t datalen,
    zio_cksum_t *checksum, dpusm_checksum_byteorder_t byteorder)
{
	zalgo_dpusm_context_t *ctx = zalgo_shim_dpusm_context_hold(spa);
	void *input;
	boolean_t temporary, enabled;
	zalgo_status_t status;

	if (ctx == NULL)
		return (ZALGO_FALLBACK);
	mutex_enter(&dpusm_context_lock);
	enabled = ctx->zdc_checksum && !ctx->zdc_draining &&
	    (byteorder == DPUSM_BYTEORDER_NATIVE ? ctx->zdc_native :
	    ctx->zdc_swap);
	mutex_exit(&dpusm_context_lock);
	if (!enabled || dpusm->alloc == NULL || dpusm->free == NULL ||
	    dpusm->copy.from.generic == NULL ||
	    dpusm->copy.to.generic == NULL || dpusm->checksum == NULL) {
		zalgo_shim_dpusm_context_rele(ctx);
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
	zalgo_dpusm_checksum_account(ctx, status);
	zalgo_shim_dpusm_context_rele(ctx);
	return (status);
}

static zalgo_status_t
zalgo_dpusm_fletcher4_native_spa(spa_t *spa, abd_t *abd, size_t datalen,
    zio_cksum_t *checksum)
{
	return (zalgo_dpusm_fletcher4_spa(spa, abd, datalen, checksum,
	    DPUSM_BYTEORDER_NATIVE));
}

static zalgo_status_t
zalgo_dpusm_fletcher4_byteswap_spa(spa_t *spa, abd_t *abd, size_t datalen,
    zio_cksum_t *checksum)
{
	return (zalgo_dpusm_fletcher4_spa(spa, abd, datalen, checksum,
	    DPUSM_BYTEORDER_BYTESWAP));
}

static boolean_t
zalgo_shim_dpusm_is_disabled(const char *provider_name)
{
	return (provider_name == NULL || provider_name[0] == '\0' ||
	    strcmp(provider_name, "NULL") == 0 ||
	    strcmp(provider_name, "none") == 0 ||
	    strcmp(provider_name, "off") == 0);
}

int
zalgo_shim_dpusm_provider_name(spa_t *spa, char *name, size_t size)
{
	zalgo_dpusm_context_t *ctx;
	const char *provider_name;

	if (name == NULL || size == 0)
		return (EINVAL);
	name[0] = '\0';
	ctx = zalgo_shim_dpusm_context_hold(spa);
	if (ctx == NULL || dpusm->get_name == NULL) {
		if (ctx != NULL)
			zalgo_shim_dpusm_context_rele(ctx);
		return (ENOENT);
	}
	provider_name = dpusm->get_name(ctx->zdc_provider);
	if (provider_name == NULL) {
		zalgo_shim_dpusm_context_rele(ctx);
		return (ENOENT);
	}
	(void) strlcpy(name, provider_name, size);
	zalgo_shim_dpusm_context_rele(ctx);
	return (0);
}

int
zalgo_shim_dpusm_register(void)
{
	mutex_init(&dpusm_context_lock, NULL, MUTEX_DEFAULT, NULL);
	mutex_init(&dpusm_registration_lock, NULL, MUTEX_DEFAULT, NULL);
	list_create(&dpusm_contexts, sizeof (zalgo_dpusm_context_t),
	    offsetof(zalgo_dpusm_context_t, zdc_link));
	dpusm_contexts_initialized = B_TRUE;
	return (0);
}

/*
 * The Zalgo operation tables are global, while provider selection is per
 * pool.  An operation is registered while at least one attached provider
 * advertises it; each call then checks the calling pool's own context and
 * capabilities, so registering on behalf of one pool never routes another
 * pool's data to an unsupported provider.  dpusm_registration_lock
 * serializes registration and teardown between pools.
 */

static int
zalgo_shim_dpusm_register_one_checksum(zalgo_checksum_subtype_t subtype,
    const char *desc, const zalgo_checksum_ops_t *ops,
    zalgo_registration_t **registration, boolean_t *created)
{
	int error;

	if (*registration != NULL)
		return (0);
	error = zalgo_checksum_register_owner(subtype, "dpusm", desc, ops,
	    ZALGO_PROVIDER_ACCELERATED, NULL, registration);
	if (error == 0) {
		*created = B_TRUE;
		(void) zalgo_checksum_select(subtype, "dpusm");
	}
	return (error);
}

static int
zalgo_shim_dpusm_register_one_compress(zalgo_compress_subtype_t subtype,
    const char *id, const char *desc, const zalgo_compress_ops_t *ops,
    zalgo_registration_t **registration, boolean_t *created)
{
	int error;

	if (*registration != NULL)
		return (0);
	error = zalgo_compress_register_owner(subtype, id, desc, ops,
	    ZALGO_PROVIDER_ACCELERATED, NULL, registration);
	if (error == 0) {
		*created = B_TRUE;
		(void) zalgo_compress_select(subtype, id);
	}
	return (error);
}

static void
zalgo_shim_dpusm_unregister_ops(boolean_t native, boolean_t swap,
    boolean_t gzip, boolean_t lz4)
{
	ASSERT(MUTEX_HELD(&dpusm_registration_lock));

	if (swap && dpusm_swap_registration != NULL) {
		(void) zalgo_checksum_unregister(dpusm_swap_registration);
		dpusm_swap_registration = NULL;
	}
	if (native && dpusm_native_registration != NULL) {
		(void) zalgo_checksum_unregister(dpusm_native_registration);
		dpusm_native_registration = NULL;
	}
	if (gzip && dpusm_gzip_registration != NULL) {
		(void) zalgo_compress_unregister(dpusm_gzip_registration);
		dpusm_gzip_registration = NULL;
	}
	if (lz4 && dpusm_lz4_registration != NULL) {
		(void) zalgo_compress_unregister(dpusm_lz4_registration);
		dpusm_lz4_registration = NULL;
	}
}

/*
 * Register any operation that this context's provider supports and that is
 * not registered yet.  On failure, only the registrations made by this call
 * are removed; registrations used by other pools are left in place.  The
 * caller holds dpusm_registration_lock until the context is published, so a
 * concurrent teardown cannot remove the tables in between.
 */
static int
zalgo_shim_dpusm_register_ops(zalgo_dpusm_context_t *ctx)
{
	boolean_t native = B_FALSE, swap = B_FALSE;
	boolean_t gzip = B_FALSE, lz4 = B_FALSE;
	int error = 0;

	ASSERT(MUTEX_HELD(&dpusm_registration_lock));
	if (ctx->zdc_native)
		error = zalgo_shim_dpusm_register_one_checksum(
		    ZG_CHECKSUM_FLETCHER4, "DPUSM Fletcher4",
		    &zalgo_dpusm_fletcher4_ops, &dpusm_native_registration,
		    &native);
	if (error == 0 && ctx->zdc_swap)
		error = zalgo_shim_dpusm_register_one_checksum(
		    ZG_CHECKSUM_FLETCHER4_SWAP, "DPUSM Fletcher4 byteswap",
		    &zalgo_dpusm_fletcher4_swap_ops, &dpusm_swap_registration,
		    &swap);
	if (error == 0 && ((ctx->zdc_compress_caps |
	    ctx->zdc_decompress_caps) & ZALGO_DPUSM_GZIP_CAPS) != 0)
		error = zalgo_shim_dpusm_register_one_compress(
		    ZG_COMPRESS_GZIP, "dpusm-gzip", "DPUSM gzip compression",
		    &zalgo_dpusm_gzip_ops, &dpusm_gzip_registration, &gzip);
	if (error == 0 && ((ctx->zdc_compress_caps |
	    ctx->zdc_decompress_caps) & DPUSM_COMPRESS_LZ4) != 0)
		error = zalgo_shim_dpusm_register_one_compress(
		    ZG_COMPRESS_LZ4, "dpusm-lz4", "DPUSM LZ4 compression",
		    &zalgo_dpusm_lz4_ops, &dpusm_lz4_registration, &lz4);
	if (error != 0)
		zalgo_shim_dpusm_unregister_ops(native, swap, gzip, lz4);
	return (error);
}

int
zalgo_shim_dpusm_provider_set(spa_t *spa, const char *provider_name)
{
	zalgo_dpusm_context_t *ctx, *old = NULL;
	dpusm_pc_t *caps = NULL;
	int error;

	if (zalgo_shim_dpusm_is_disabled(provider_name)) {
		zalgo_shim_dpusm_context_destroy(spa);
		return (0);
	}
	error = zalgo_shim_dpusm_init();
	if (error != 0)
		return (error);
	if (!dpusm_contexts_initialized)
		return (ENODEV);
	if (dpusm->get == NULL || dpusm->capabilities == NULL ||
	    dpusm->put == NULL)
		return (ENOTSUP);

	ctx = kmem_zalloc(sizeof (*ctx), KM_SLEEP);
	ctx->zdc_spa = spa;
	ctx->zdc_provider = dpusm->get(provider_name);
	ctx->zdc_name = kmem_strdup(provider_name);
	/*
	 * Gates start disabled; the caller enables them from the pool's
	 * runtime properties after the context is published.
	 */
	ctx->zdc_checksum = B_FALSE;
	ctx->zdc_compress = B_FALSE;
	ctx->zdc_decompress = B_FALSE;
	ctx->zdc_refs = 0;
	ctx->zdc_draining = B_FALSE;
	cv_init(&ctx->zdc_cv, NULL, CV_DEFAULT, NULL);
	if (ctx->zdc_provider == NULL) {
		error = ENOENT;
		goto fail;
	}
	if (dpusm->capabilities(ctx->zdc_provider, &caps) != DPUSM_OK ||
	    caps == NULL) {
		error = ENOTSUP;
		goto fail;
	}
	ctx->zdc_native = (caps->checksum & DPUSM_CHECKSUM_FLETCHER_4) != 0 &&
	    (caps->checksum_byteorder & DPUSM_BYTEORDER_NATIVE) != 0;
	ctx->zdc_swap = (caps->checksum & DPUSM_CHECKSUM_FLETCHER_4) != 0 &&
	    (caps->checksum_byteorder & DPUSM_BYTEORDER_BYTESWAP) != 0;
	ctx->zdc_compress_caps = caps->compress;
	ctx->zdc_decompress_caps = caps->decompress;
	if (!ctx->zdc_native && !ctx->zdc_swap) {
		error = ENOTSUP;
		goto fail;
	}

	/* Register the replacement before detaching any old context. */
	mutex_enter(&dpusm_registration_lock);
	error = zalgo_shim_dpusm_register_ops(ctx);
	if (error != 0) {
		mutex_exit(&dpusm_registration_lock);
		goto fail;
	}
	mutex_enter(&dpusm_context_lock);
	for (old = list_head(&dpusm_contexts); old != NULL;
	    old = list_next(&dpusm_contexts, old)) {
		if (old->zdc_spa == spa)
			break;
	}
	if (old != NULL) {
		old->zdc_draining = B_TRUE;
		while (old->zdc_refs != 0)
			cv_wait(&old->zdc_cv, &dpusm_context_lock);
		list_remove(&dpusm_contexts, old);
	}
	list_insert_tail(&dpusm_contexts, ctx);
	mutex_exit(&dpusm_context_lock);
	mutex_exit(&dpusm_registration_lock);
	if (old != NULL) {
		(void) dpusm->put(old->zdc_provider);
		cv_destroy(&old->zdc_cv);
		kmem_free(old->zdc_name, strlen(old->zdc_name) + 1);
		kmem_free(old, sizeof (*old));
	}
	return (0);

fail:
	if (ctx->zdc_provider != NULL)
		(void) dpusm->put(ctx->zdc_provider);
	if (ctx->zdc_name != NULL)
		kmem_free(ctx->zdc_name, strlen(ctx->zdc_name) + 1);
	cv_destroy(&ctx->zdc_cv);
	kmem_free(ctx, sizeof (*ctx));
	return (error);
}

typedef enum {
	ZALGO_DPUSM_GATE_CHECKSUM,
	ZALGO_DPUSM_GATE_COMPRESS,
	ZALGO_DPUSM_GATE_DECOMPRESS,
} zalgo_dpusm_gate_t;

/*
 * Set one runtime gate for a pool.  Re-enabling a gate also clears its
 * failure count, which is how an administrator lifts a quarantine.
 */
static int
zalgo_shim_dpusm_gate_set(spa_t *spa, zalgo_dpusm_gate_t gate,
    boolean_t enabled)
{
	zalgo_dpusm_context_t *ctx;

	if (!dpusm_contexts_initialized)
		return (0);
	mutex_enter(&dpusm_context_lock);
	for (ctx = list_head(&dpusm_contexts); ctx != NULL;
	    ctx = list_next(&dpusm_contexts, ctx)) {
		if (ctx->zdc_spa != spa)
			continue;
		switch (gate) {
		case ZALGO_DPUSM_GATE_CHECKSUM:
			ctx->zdc_checksum = enabled;
			if (enabled)
				ctx->zdc_failures = 0;
			break;
		case ZALGO_DPUSM_GATE_COMPRESS:
			ctx->zdc_compress = enabled;
			if (enabled)
				ctx->zdc_compress_failures = 0;
			break;
		case ZALGO_DPUSM_GATE_DECOMPRESS:
			ctx->zdc_decompress = enabled;
			if (enabled)
				ctx->zdc_decompress_failures = 0;
			break;
		}
		break;
	}
	mutex_exit(&dpusm_context_lock);
	return (0);
}

int
zalgo_shim_dpusm_checksum_set(spa_t *spa, boolean_t enabled)
{
	return (zalgo_shim_dpusm_gate_set(spa, ZALGO_DPUSM_GATE_CHECKSUM,
	    enabled));
}

int
zalgo_shim_dpusm_compress_set(spa_t *spa, boolean_t enabled)
{
	return (zalgo_shim_dpusm_gate_set(spa, ZALGO_DPUSM_GATE_COMPRESS,
	    enabled));
}

int
zalgo_shim_dpusm_decompress_set(spa_t *spa, boolean_t enabled)
{
	return (zalgo_shim_dpusm_gate_set(spa, ZALGO_DPUSM_GATE_DECOMPRESS,
	    enabled));
}

void
zalgo_shim_dpusm_context_destroy(spa_t *spa)
{
	zalgo_dpusm_context_t *ctx;

	if (!dpusm_contexts_initialized)
		return;
	mutex_enter(&dpusm_registration_lock);
	mutex_enter(&dpusm_context_lock);
	for (ctx = list_head(&dpusm_contexts); ctx != NULL;
	    ctx = list_next(&dpusm_contexts, ctx)) {
		if (ctx->zdc_spa == spa)
			break;
	}
	if (ctx == NULL) {
		mutex_exit(&dpusm_context_lock);
		mutex_exit(&dpusm_registration_lock);
		return;
	}
	ctx->zdc_draining = B_TRUE;
	while (ctx->zdc_refs != 0)
		cv_wait(&ctx->zdc_cv, &dpusm_context_lock);
	list_remove(&dpusm_contexts, ctx);
	mutex_exit(&dpusm_context_lock);
	(void) dpusm->put(ctx->zdc_provider);
	cv_destroy(&ctx->zdc_cv);
	kmem_free(ctx->zdc_name, strlen(ctx->zdc_name) + 1);
	kmem_free(ctx, sizeof (*ctx));

	/*
	 * Remove the global operation tables once no pool uses DPUSM.  The
	 * registration lock keeps a concurrent provider_set() from registering
	 * or relying on tables while they are being removed.
	 */
	mutex_enter(&dpusm_context_lock);
	boolean_t empty = list_is_empty(&dpusm_contexts);
	mutex_exit(&dpusm_context_lock);
	if (empty)
		zalgo_shim_dpusm_unregister_ops(B_TRUE, B_TRUE, B_TRUE, B_TRUE);
	mutex_exit(&dpusm_registration_lock);
}

void
zalgo_shim_dpusm_fini(void)
{
	if (dpusm_contexts_initialized) {
		while (!list_is_empty(&dpusm_contexts)) {
			zalgo_dpusm_context_t *ctx =
			    list_head(&dpusm_contexts);
			zalgo_shim_dpusm_context_destroy(ctx->zdc_spa);
		}
		list_destroy(&dpusm_contexts);
		mutex_destroy(&dpusm_registration_lock);
		mutex_destroy(&dpusm_context_lock);
		dpusm_contexts_initialized = B_FALSE;
	}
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

EXPORT_SYMBOL(zalgo_shim_dpusm_provider_set);
EXPORT_SYMBOL(zalgo_shim_dpusm_checksum_set);
EXPORT_SYMBOL(zalgo_shim_dpusm_compress_set);
EXPORT_SYMBOL(zalgo_shim_dpusm_decompress_set);
EXPORT_SYMBOL(zalgo_shim_dpusm_provider_name);
EXPORT_SYMBOL(zalgo_shim_dpusm_context_destroy);
