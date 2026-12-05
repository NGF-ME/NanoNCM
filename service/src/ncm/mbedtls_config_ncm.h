/* mbedtls_config_ncm.h — the primitives the NetEase request signing needs
   (eapi: AES-128-ECB + MD5, weapi: AES-128-CBC + RSA modexp + base64).
   TLS itself lives in NanoNET. */
#ifndef MBEDTLS_CONFIG_NCM_H
#define MBEDTLS_CONFIG_NCM_H

#define MBEDTLS_PLATFORM_C
#define MBEDTLS_PLATFORM_MEMORY
#define MBEDTLS_PLATFORM_NO_STD_FUNCTIONS
#define MBEDTLS_PLATFORM_CALLOC_MACRO   calloc
#define MBEDTLS_PLATFORM_FREE_MACRO     free
#define MBEDTLS_PLATFORM_SNPRINTF_MACRO snprintf
#define MBEDTLS_PLATFORM_PRINTF_MACRO   printf
#define MBEDTLS_PLATFORM_FPRINTF_MACRO  fprintf
#define MBEDTLS_PLATFORM_SETBUF_MACRO   mbedtls_ncm_setbuf
#define MBEDTLS_PLATFORM_EXIT_MACRO     exit
#define MBEDTLS_PLATFORM_VSNPRINTF_MACRO vsnprintf
#define MBEDTLS_HAVE_ASM
#define MBEDTLS_DEPRECATED_REMOVED

#define MBEDTLS_AES_C
#define MBEDTLS_AES_ROM_TABLES
#define MBEDTLS_AES_FEWER_TABLES
#define MBEDTLS_CIPHER_MODE_CBC
#define MBEDTLS_MD5_C
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_BASE64_C

#endif
