#include "secret_token.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "mbedtls/base64.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/md.h"

int create_secret_key(char *out, size_t out_size)
{
    int ret = 0;
    unsigned char raw_key[32];
    size_t b64_len = 0;

    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context ctr_drbg;
    const char *pers = "secret_key_generator";

    if (!out || out_size < 64) {
        return -1;
    }

    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&ctr_drbg);

    ret = mbedtls_ctr_drbg_seed(&ctr_drbg,
                                mbedtls_entropy_func,
                                &entropy,
                                (const unsigned char *)pers,
                                strlen(pers));
    if (ret != 0) {
        mbedtls_ctr_drbg_free(&ctr_drbg);
        mbedtls_entropy_free(&entropy);
        return -1;
    }

    ret = mbedtls_ctr_drbg_random(&ctr_drbg, raw_key, sizeof(raw_key));
    if (ret != 0) {
        mbedtls_ctr_drbg_free(&ctr_drbg);
        mbedtls_entropy_free(&entropy);
        return -2;
    }

    ret = mbedtls_base64_encode((unsigned char *)out,
                                out_size,
                                &b64_len,
                                raw_key,
                                sizeof(raw_key));
    if (ret != 0 || b64_len >= out_size) {
        mbedtls_ctr_drbg_free(&ctr_drbg);
        mbedtls_entropy_free(&entropy);
        return -3;
    }

    out[b64_len] = '\0';

    mbedtls_ctr_drbg_free(&ctr_drbg);
    mbedtls_entropy_free(&entropy);
    return 0;
}

int create_token(const char *secret_key_base64,
                 const char *duid,
                 const char *cmd,
                 uint32_t tick,
                 char *out_token,
                 size_t out_size)
{
    int ret = 0;
    unsigned char key_raw[64];
    size_t key_len = 0;
    unsigned char hmac_output[32];
    char message[256];
    const mbedtls_md_info_t *md_info = NULL;

    if (!secret_key_base64 || !duid || !cmd || !out_token || out_size < 65) {
        return -5;
    }

    ret = mbedtls_base64_decode(key_raw,
                                sizeof(key_raw),
                                &key_len,
                                (const unsigned char *)secret_key_base64,
                                strlen(secret_key_base64));
    if (ret != 0) {
        return -1;
    }

    snprintf(message, sizeof(message), "%s%s%" PRIu32, duid, cmd, tick);

    md_info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!md_info) {
        return -2;
    }

    ret = mbedtls_md_hmac(md_info,
                          key_raw,
                          key_len,
                          (const unsigned char *)message,
                          strlen(message),
                          hmac_output);
    if (ret != 0) {
        return -2;
    }

    for (size_t i = 0; i < sizeof(hmac_output); i++) {
        sprintf(out_token + (i * 2), "%02x", hmac_output[i]);
    }
    out_token[64] = '\0';
    return 0;
}
