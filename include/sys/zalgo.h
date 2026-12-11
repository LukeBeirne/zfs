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

#ifndef _SYS_ZALGO_H
#define	_SYS_ZALGO_H 1

#include <sys/zfs_context.h>
#include <sys/abd.h>		/* abd_t */
#include <sys/spa_checksum.h>	/* zio_cksum_t */

typedef struct spa spa_t;
/* Registry implementation that accepts this provider-specific binding. */
typedef struct zalgo_binding {
	const char *zb_impl;
} zalgo_binding_t;
typedef enum {
	ZALGO_OP_CHECKSUM,
	ZALGO_OP_COMPRESSION,
	ZALGO_OP_DECOMPRESSION,
	ZALGO_OP_RAIDZ_GENERATE,
	ZALGO_OP_RAIDZ_RECONSTRUCT,
	ZALGO_OP_COUNT
} zalgo_operation_t;

typedef struct zalgo_policy {
	zalgo_binding_t *zp_binding[ZALGO_OP_COUNT];
} zalgo_policy_t;

#ifdef DPUSM
struct objset;
void zalgo_dpusm_set(void *, const char *, const char *);
void zalgo_dpusm_close(struct objset *);
void zalgo_policy_hold(spa_t *, uint64_t, zalgo_policy_t *);
void zalgo_policy_copy(const zalgo_policy_t *, zalgo_policy_t *);
void zalgo_policy_rele(zalgo_policy_t *);
#endif

typedef struct zalgo_buffer zalgo_buffer_t;

/*
 * Status of an offload attempt. Outputs are usable only on success.
 * The caller owns fallback and restart policy and reports data integrity
 * errors separately.
 */
typedef enum {
	ZALGO_OK = 0,
	ZALGO_FALLBACK = EAGAIN,		/* provider declined request */
	ZALGO_PROVIDER_ERROR = EIO,	/* provider operation failed */
	ZALGO_BAD_RESULT = EBADMSG,	/* provider returned invalid output */
	ZALGO_PROVIDER_MISMATCH = EXDEV,	/* different buffer provider */
	ZALGO_ACCELERATOR_DOWN = ENODEV	/* provider no longer available */
} zalgo_status_t;

/*
 * A provider buffer attached to an exclusively owned ZIO ABD. The provider
 * keeps the backing available until release. A failed onload leaves the
 * attachment in place so the owning ZIO can discard it safely.
 */
struct zalgo_buffer {
	zalgo_status_t (*zb_onload)(zalgo_buffer_t *, abd_t *);
	zalgo_status_t (*zb_zero)(zalgo_buffer_t *, size_t, size_t);
	void (*zb_release)(zalgo_buffer_t *);
};

#define	ABD_HANDLE(abd)	((abd)->abd_zalgo_buffer)

static inline void
zalgo_abd_release(abd_t *abd)
{
	zalgo_buffer_t *buffer = ABD_HANDLE(abd);

	if (buffer != NULL) {
		ABD_HANDLE(abd) = NULL;
		buffer->zb_release(buffer);
	}
}

zalgo_status_t zalgo_abd_onload(abd_t *);
zalgo_status_t zalgo_abd_zero(abd_t *, size_t, size_t);

typedef struct zalgo_registration zalgo_registration_t;

/* Provider registration flags.  Existing registration calls are software. */
#define	ZALGO_PROVIDER_SOFTWARE	0
#define	ZALGO_PROVIDER_ACCELERATED	(1U << 0)

#define	ZALGO_DECLARE_API(ty)						\
typedef struct {							\
	const zalgo_##ty##_ops_t	*zh_ops;			\
	const char			*zh_id;				\
	const char			*zh_desc;			\
} zalgo_##ty##_hold_t;							\
int zalgo_##ty##_register(zalgo_##ty##_subtype_t subtype, const char *id, \
    const char *desc, const zalgo_##ty##_ops_t *ops);			\
int zalgo_##ty##_register_flags(zalgo_##ty##_subtype_t subtype,		\
    const char *id, const char *desc, const zalgo_##ty##_ops_t *ops,	\
    uint_t flags);							\
int zalgo_##ty##_register_owner(zalgo_##ty##_subtype_t subtype,		\
    const char *id, const char *desc, const zalgo_##ty##_ops_t *ops,	\
    uint_t flags, void *owner, zalgo_registration_t **registration);	\
int zalgo_##ty##_unregister(zalgo_registration_t *registration);	\
zalgo_##ty##_hold_t *zalgo_##ty##_hold(zalgo_##ty##_subtype_t subtype);	\
zalgo_##ty##_hold_t *zalgo_##ty##_hold_fallback(			\
    zalgo_##ty##_subtype_t subtype);					\
void zalgo_##ty##_rele(zalgo_##ty##_hold_t *hold);			\
int zalgo_##ty##_select(zalgo_##ty##_subtype_t subtype,			\
    const char *id);							\
uint64_t zalgo_##ty##_bench(zalgo_##ty##_hold_t *hold);			\
									\
static inline const zalgo_##ty##_ops_t *				\
zalgo_##ty##_ops(zalgo_##ty##_hold_t *zh)				\
{									\
	return (zh->zh_ops);						\
}									\
static inline const char *						\
zalgo_##ty##_id(zalgo_##ty##_hold_t *zh)				\
{									\
	return (zh->zh_id);						\
}									\
static inline const char *						\
zalgo_##ty##_desc(zalgo_##ty##_hold_t *zh)				\
{									\
	return (zh->zh_desc);						\
}

/* ========== */

typedef enum {
	ZG_DUMMY_0,
	ZG_DUMMY_1,
	ZG_DUMMY_2,
	ZG_DUMMY_SUBTYPE_MAX,
} zalgo_dummy_subtype_t;

typedef void* zalgo_dummy_ops_t;

ZALGO_DECLARE_API(dummy)

/* ========== */

typedef enum {
	ZG_MAC_HMAC_SHA512,
	ZG_MAC_SUBTYPE_MAX,
} zalgo_mac_subtype_t;

typedef struct {
	/* XXX keylen implied here? */
	int (*zgm_op_init)(void **ctx, const uint8_t *key, size_t keylen);
	int (*zgm_op_update)(void **ctx, const uint8_t *msg, size_t msglen);
	int (*zgm_op_final)(void **ctx, uint8_t *mac);
	int (*zgm_op_once)(const uint8_t *key, size_t keylen,
	    const uint8_t *msg, size_t msglen, uint8_t *mac);
	/* XXX abd etc */
} zalgo_mac_ops_t;

ZALGO_DECLARE_API(mac)

#define	zalgo_mac_init(hold, ...)	\
	(hold)->zh_ops->zgm_op_init(__VA_ARGS__)
#define	zalgo_mac_update(hold, ...)	\
	(hold)->zh_ops->zgm_op_update(__VA_ARGS__)
#define	zalgo_mac_final(hold, ...)	\
	(hold)->zh_ops->zgm_op_final(__VA_ARGS__)
#define	zalgo_mac_once(hold, ...)	\
	(hold)->zh_ops->zgm_op_once(__VA_ARGS__)

/* ========== */

typedef enum {
	ZG_DIGEST_SHA256,
	ZG_DIGEST_SHA512,
	ZG_DIGEST_SHA512_256,
	ZG_DIGEST_SUBTYPE_MAX,
} zalgo_digest_subtype_t;

typedef struct {
	void (*zgd_op_init)(void **ctx);
	void (*zgd_op_update)(void **ctx, const uint8_t *msg, size_t msglen);
	void (*zgd_op_final)(void **ctx, uint8_t *digest);
	void (*zgd_op_once)(const uint8_t *msg, size_t msglen, uint8_t *digest);
	/* XXX abd etc */
} zalgo_digest_ops_t;

ZALGO_DECLARE_API(digest)

#define	zalgo_digest_init(hold, ...)	\
	(hold)->zh_ops->zgd_op_init(__VA_ARGS__)
#define	zalgo_digest_update(hold, ...)	\
	(hold)->zh_ops->zgd_op_update(__VA_ARGS__)
#define	zalgo_digest_final(hold, ...)	\
	(hold)->zh_ops->zgd_op_final(__VA_ARGS__)
#define	zalgo_digest_once(hold, ...)	\
	(hold)->zh_ops->zgd_op_once(__VA_ARGS__)

/* ========== */

typedef enum {
	ZG_CHECKSUM_FLETCHER2,
	ZG_CHECKSUM_FLETCHER2_SWAP,
	ZG_CHECKSUM_FLETCHER4,
	ZG_CHECKSUM_FLETCHER4_SWAP,
	ZG_CHECKSUM_SHA256,
	ZG_CHECKSUM_SHA256_SWAP,
	ZG_CHECKSUM_SHA512,
	ZG_CHECKSUM_SHA512_SWAP,
	ZG_CHECKSUM_SKEIN,
	ZG_CHECKSUM_SKEIN_SWAP,
	ZG_CHECKSUM_EDONR,
	ZG_CHECKSUM_EDONR_SWAP,
	ZG_CHECKSUM_BLAKE3,
	ZG_CHECKSUM_BLAKE3_SWAP,
	ZG_CHECKSUM_SUBTYPE_MAX,
} zalgo_checksum_subtype_t;

typedef struct {
	int (*zgc_op_init)(void **ctx);
	int (*zgc_op_update)(void **ctx, const uint8_t *data, size_t datalen);
	int (*zgc_op_update_abd)(void **ctx, abd_t *abd, size_t datalen);
	int (*zgc_op_final)(void **ctx, zio_cksum_t *checksum);
	int (*zgc_op_once)(const uint8_t *data, size_t datalen,
	    zio_cksum_t *checksum);
	int (*zgc_op_once_abd)(abd_t *abd, size_t datalen,
	    zio_cksum_t *checksum);
	zalgo_status_t (*zgc_op_once_binding)(zalgo_binding_t *binding,
	    abd_t *abd, size_t datalen, zio_cksum_t *checksum);
} zalgo_checksum_ops_t;

ZALGO_DECLARE_API(checksum)

zalgo_status_t zalgo_checksum_once_dispatch(
    zalgo_checksum_subtype_t subtype, abd_t *abd, size_t datalen,
    zio_cksum_t *checksum);
zalgo_status_t zalgo_checksum_dispatch_binding(zalgo_binding_t *binding,
    zalgo_checksum_subtype_t subtype, abd_t *abd, size_t datalen,
    zio_cksum_t *checksum);

#define	zalgo_checksum_init(hold, ...)	\
	(hold)->zh_ops->zgc_op_init(__VA_ARGS__)
#define	zalgo_checksum_update(hold, ...)	\
	(hold)->zh_ops->zgc_op_update(__VA_ARGS__)
#define	zalgo_checksum_update_abd(hold, ...)	\
	(hold)->zh_ops->zgc_op_update_abd(__VA_ARGS__)
#define	zalgo_checksum_final(hold, ...)	\
	(hold)->zh_ops->zgc_op_final(__VA_ARGS__)
#define	zalgo_checksum_once(hold, ...)	\
	(hold)->zh_ops->zgc_op_once(__VA_ARGS__)
#define	zalgo_checksum_once_abd(hold, ...)	\
	(hold)->zh_ops->zgc_op_once_abd(__VA_ARGS__)
#define	zalgo_checksum_once_binding(hold, ...)	\
	(hold)->zh_ops->zgc_op_once_binding(__VA_ARGS__)

/* ========== */

typedef enum {
	ZG_CIPHER_AES_CCM,
	ZG_CIPHER_AES_GCM,
	ZG_CIPHER_SUBTYPE_MAX,
} zalgo_cipher_subtype_t;

typedef struct {
	int (*zgc_op_open)(void **ctx, const uint8_t *key, size_t keylen);
	void (*zgc_op_close)(void **ctx);
	int (*zgc_op_encrypt)(void **ctx,
	    const uint8_t *plaintext, uint8_t *ciphertext, size_t textlen,
	    const uint8_t *iv, const uint8_t *ad, size_t adlen,
	    uint8_t *mac);
	int (*zgc_op_decrypt)(void **ctx,
	    const uint8_t *ciphertext, uint8_t *plaintext, size_t textlen,
	    const uint8_t *iv, const uint8_t *ad, size_t adlen,
	    const uint8_t *mac);
	/* XXX iovec, abd, etc */
} zalgo_cipher_ops_t;

ZALGO_DECLARE_API(cipher)

/* ========== */

typedef enum {
	ZG_COMPRESS_GZIP,
	ZG_COMPRESS_LZ4,
	ZG_COMPRESS_ZSTD,
	ZG_COMPRESS_SUBTYPE_MAX,
} zalgo_compress_subtype_t;

/*
 * On ZALGO_OK, compression returns the output length in c_len. A result
 * equal to the source length means to store the input uncompressed.
 * An accelerated implementation may attach its output to an eligible ABD.
 */
typedef struct {
	zalgo_status_t (*zgc_op_compress)(zalgo_binding_t *binding, abd_t *src,
	    abd_t *dst, size_t s_len, size_t d_len, int level, size_t *c_len);
	zalgo_status_t (*zgc_op_decompress)(zalgo_binding_t *binding,
	    abd_t *src, abd_t *dst, size_t s_len, size_t d_len, int *level);
} zalgo_compress_ops_t;

ZALGO_DECLARE_API(compress)

zalgo_status_t zalgo_compress_data_binding(zalgo_binding_t *binding,
    zalgo_compress_subtype_t subtype, abd_t *src, abd_t *dst,
    size_t s_len, size_t d_len, int level, size_t *c_len);
zalgo_status_t zalgo_decompress_data_binding(zalgo_binding_t *binding,
    zalgo_compress_subtype_t subtype, abd_t *src, abd_t *dst,
    size_t s_len, size_t d_len, int *level);

#define	zalgo_cipher_open(hold, ...)	\
	(hold)->zh_ops->zgc_op_open(__VA_ARGS__)
#define	zalgo_cipher_close(hold, ...)	\
	(hold)->zh_ops->zgc_op_close(__VA_ARGS__)
#define	zalgo_cipher_encrypt(hold, ...)	\
	(hold)->zh_ops->zgc_op_encrypt(__VA_ARGS__)
#define	zalgo_cipher_decrypt(hold, ...)	\
	(hold)->zh_ops->zgc_op_decrypt(__VA_ARGS__)

/* ========== */

struct raidz_row;

typedef enum {
	ZG_RAIDZ_ROW,
	ZG_RAIDZ_SUBTYPE_MAX,
} zalgo_raidz_subtype_t;

/*
 * Row outputs are published only on success. Source is an optional
 * read-only provider copy of the contiguous data columns in row order.
 */
typedef struct {
	zalgo_status_t (*zgr_generate)(zalgo_binding_t *, struct raidz_row *,
	    const zalgo_buffer_t *);
	zalgo_status_t (*zgr_reconstruct)(zalgo_binding_t *, struct raidz_row *,
	    const int *, int);
} zalgo_raidz_ops_t;

ZALGO_DECLARE_API(raidz)

zalgo_status_t zalgo_raidz_generate(zalgo_binding_t *, struct raidz_row *,
    const zalgo_buffer_t *);
zalgo_status_t zalgo_raidz_reconstruct(zalgo_binding_t *, struct raidz_row *,
    const int *, int);

void zalgo_init(void);
void zalgo_fini(void);

void zalgo_bench_all(void);

int zalgo_shim_fletcher_register(void);
int zalgo_shim_freebsd_register(void);
int zalgo_shim_icp_register(void);
int zalgo_shim_openssl_register(void);
int zalgo_shim_my_fletcher_register(void);
#ifdef DPUSM
int zalgo_shim_dpusm_register(void);
void zalgo_shim_dpusm_fini(void);
#endif

#endif
