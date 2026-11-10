dnl # SPDX-License-Identifier: CDDL-1.0
dnl #
dnl # Check for libcrypto. Used for userspace password derivation via PBKDF2.
dnl #
AC_DEFUN([ZFS_AC_CONFIG_USER_LIBCRYPTO], [
	ZFS_AC_FIND_SYSTEM_LIBRARY(LIBCRYPTO, [libcrypto], [openssl/evp.h], [], [crypto], [PKCS5_PBKDF2_HMAC_SHA1], [], [
		AC_MSG_FAILURE([
		*** evp.h missing, libssl-devel package required])])

	AS_IF([test "x$LIBCRYPTO_CFLAGS" != x || test "x$LIBCRYPTO_LIBS" != x], [
		AX_SAVE_FLAGS
		CPPFLAGS="$CPPFLAGS $LIBCRYPTO_CFLAGS"
		LIBS="$LIBCRYPTO_LIBS $LIBS"
		AC_LINK_IFELSE([AC_LANG_PROGRAM([[
#include <openssl/evp.h>
#include <openssl/params.h>

/* Keep a link-time reference to each function without calling it. */
#define CHECK_SYMBOL(func)						\
	do {								\
		__typeof__(&func) volatile ref = &func;			\
		(void) ref;						\
	} while (0)
]], [[
	CHECK_SYMBOL(OSSL_PARAM_construct_utf8_string);
	CHECK_SYMBOL(OSSL_PARAM_construct_end);
	CHECK_SYMBOL(EVP_MAC_fetch);
	CHECK_SYMBOL(EVP_MAC_free);
	CHECK_SYMBOL(EVP_MAC_CTX_new);
	CHECK_SYMBOL(EVP_MAC_CTX_free);
	CHECK_SYMBOL(EVP_MAC_init);
	CHECK_SYMBOL(EVP_MAC_update);
	CHECK_SYMBOL(EVP_MAC_final);
	CHECK_SYMBOL(EVP_CIPHER_fetch);
	CHECK_SYMBOL(EVP_CIPHER_free);
	CHECK_SYMBOL(EVP_CIPHER_CTX_new);
	CHECK_SYMBOL(EVP_CIPHER_CTX_free);
	CHECK_SYMBOL(EVP_CIPHER_CTX_copy);
	CHECK_SYMBOL(EVP_CIPHER_CTX_ctrl);
	CHECK_SYMBOL(EVP_EncryptInit_ex);
	CHECK_SYMBOL(EVP_EncryptUpdate);
	CHECK_SYMBOL(EVP_EncryptFinal_ex);

	(void) EVP_CTRL_AEAD_SET_IVLEN;
	(void) EVP_CTRL_AEAD_GET_TAG;
]])], [OPENSSL_ZALGO_ENABLED=yes], [])
		AX_RESTORE_FLAGS
	])
	AS_IF([test "x$OPENSSL_ZALGO_ENABLED" = "xyes"], [
		AC_DEFINE([OPENSSL_ZALGO_ENABLED], [1],
		    [Define when the OpenSSL Zalgo shim is available])
	])
])
