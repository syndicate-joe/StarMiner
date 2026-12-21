/*************************************************************************
	> File Name: duid.c
	> Author: vincent
	> Mail: vincent@vincent.mail 
	> Created Time: Wed Apr  8 10:19:56 2026
 ************************************************************************/

#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>

#include "duid.h"

#define SN_LEN      DUID_SN_LEN
#define MAC_STR_LEN DUID_MAC_STR_LEN
#define CHIPID_STR_LEN DUID_CHIPID_STR_LEN
#define VER_LEN     DUID_VER_LEN

/*
 * Allowed character set for both raw and encoded DUID values.
 * Lowercase SN input is accepted and normalized to uppercase.
 */
static const char DUID_BASE_ALPHABET[]  = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";

/*
 * Substitution alphabet with a 1:1 mapping to the base alphabet.
 * This is reversible obfuscation, not cryptographic protection.
 */
static const char DUID_SUBST_ALPHABET[] = "QWERTYUIOPASDFGHJKLZXCVBNM9876543210";

static uint8_t duid_perm_index(int i)
{
    return (uint8_t)((i * 49 + 13) % DUID_RAW_LEN);
}

static uint8_t duid_pos_key(int i)
{
    return (uint8_t)((i * 17 + 3) % 36);
}

static int duid_char_index(const char *alphabet, char c)
{
    for (int i = 0; i < 36; i++) {
        if (alphabet[i] == c) {
            return i;
        }
    }
    return -1;
}

static int duid_is_valid_char(char c)
{
    return duid_char_index(DUID_BASE_ALPHABET, c) >= 0;
}

static char duid_to_base_char(char c)
{
    if (c >= 'a' && c <= 'z') {
        c = (char)toupper((unsigned char)c);
    }
    return c;
}

static void mac_bytes_to_str(const uint8_t mac[6], char out[MAC_STR_LEN + 1])
{
    snprintf(out, MAC_STR_LEN + 1,
             "%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void chipid_bytes_to_str(const uint8_t chipid[16], char out[CHIPID_STR_LEN + 1])
{
    snprintf(out, CHIPID_STR_LEN + 1,
             "%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X",
             chipid[0], chipid[1], chipid[2], chipid[3],
             chipid[4], chipid[5], chipid[6], chipid[7],
             chipid[8], chipid[9], chipid[10], chipid[11],
             chipid[12], chipid[13], chipid[14], chipid[15]);
}

static int duid_normalize_sn(const char *sn, char normalized[SN_LEN + 1])
{
    size_t len;
    size_t copy_len;
    size_t src_start;
    size_t dst_start;

    if (sn == NULL) {
        return -1;
    }

    memset(normalized, '0', SN_LEN);
    normalized[SN_LEN] = '\0';

    len = strlen(sn);
    copy_len = (len > SN_LEN) ? SN_LEN : len;
    src_start = len - copy_len;
    dst_start = SN_LEN - copy_len;

    for (size_t i = 0; i < copy_len; i++) {
        char c = duid_to_base_char(sn[src_start + i]);
        if (!duid_is_valid_char(c)) {
            return -2;
        }
        normalized[dst_start + i] = c;
    }

    return 0;
}

static int duid_validate_mac_str(const char mac[MAC_STR_LEN + 1])
{
    if (mac == NULL || strlen(mac) != MAC_STR_LEN) {
        return -1;
    }

    for (int i = 0; i < MAC_STR_LEN; i++) {
        char c = mac[i];
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) {
            return -2;
        }
    }

    return 0;
}

static int duid_validate_chipid_str(const char chipid[CHIPID_STR_LEN + 1])
{
    if (chipid == NULL || strlen(chipid) != CHIPID_STR_LEN) {
        return -1;
    }

    for (int i = 0; i < CHIPID_STR_LEN; i++) {
        char c = chipid[i];
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) {
            return -2;
        }
    }

    return 0;
}

static int duid_validate_raw(const char raw[DUID_RAW_LEN + 1])
{
    if (raw == NULL || strlen(raw) != DUID_RAW_LEN) {
        return -1;
    }

    for (int i = 0; i < DUID_RAW_LEN; i++) {
        if (!duid_is_valid_char(raw[i])) {
            return -2;
        }
    }

    return 0;
}

static int duid_validate_enc(const char enc[DUID_RAW_LEN + 1])
{
    if (enc == NULL || strlen(enc) != DUID_RAW_LEN) {
        return -1;
    }

    for (int i = 0; i < DUID_RAW_LEN; i++) {
        if (!duid_is_valid_char(enc[i])) {
            return -2;
        }
    }

    return 0;
}

/*
 * Build the raw DUID string.
 * raw = normalized SN(19) + MAC(12) + CHIPID(32) + VER(1)
 *
 * SN normalization rule:
 * - Use the last 19 characters of the input SN
 * - If the SN is shorter than 19 characters, left-pad with '0'
 * - Normalize lowercase letters to uppercase
 */
int duid_build_raw_from_mac_str(const char sn[SN_LEN + 1],
                                const char mac[MAC_STR_LEN + 1],
                                const char chipid[CHIPID_STR_LEN + 1],
                                char ver,
                                char raw[DUID_RAW_LEN + 1])
{
    char normalized_sn[SN_LEN + 1] = {0};

    if (duid_normalize_sn(sn, normalized_sn) != 0) {
        return -1;
    }

    if (duid_validate_mac_str(mac) != 0) {
        return -2;
    }

    if (duid_validate_chipid_str(chipid) != 0) {
        return -3;
    }

    if (!duid_is_valid_char(ver)) {
        return -4;
    }

    memcpy(raw, normalized_sn, SN_LEN);
    memcpy(raw + SN_LEN, mac, MAC_STR_LEN);
    memcpy(raw + SN_LEN + MAC_STR_LEN, chipid, CHIPID_STR_LEN);
    raw[DUID_RAW_LEN - 1] = ver;
    raw[DUID_RAW_LEN] = '\0';

    return 0;
}

int duid_build_raw_from_mac_bytes(const char sn[SN_LEN + 1],
                                  const uint8_t mac[6],
                                  const uint8_t chipid[16],
                                  char ver,
                                  char raw[DUID_RAW_LEN + 1])
{
    char mac_str[MAC_STR_LEN + 1] = {0};
    char chipid_str[CHIPID_STR_LEN + 1] = {0};
    mac_bytes_to_str(mac, mac_str);
    chipid_bytes_to_str(chipid, chipid_str);
    return duid_build_raw_from_mac_str(sn, mac_str, chipid_str, ver, raw);
}

/*
 * Extract SN, MAC, and VER from a raw DUID string.
 */
int duid_parse_raw(const char raw[DUID_RAW_LEN + 1],
                   char sn[SN_LEN + 1],
                   char mac[MAC_STR_LEN + 1],
                   char chipid[CHIPID_STR_LEN + 1],
                   char *ver)
{
    if (duid_validate_raw(raw) != 0) {
        return -1;
    }

    memcpy(sn, raw, SN_LEN);
    sn[SN_LEN] = '\0';

    memcpy(mac, raw + SN_LEN, MAC_STR_LEN);
    mac[MAC_STR_LEN] = '\0';

    memcpy(chipid, raw + SN_LEN + MAC_STR_LEN, CHIPID_STR_LEN);
    chipid[CHIPID_STR_LEN] = '\0';

    *ver = raw[DUID_RAW_LEN - 1];
    return 0;
}

/*
 * Encode a raw DUID using reversible obfuscation.
 *
 * Step 1: Rearrange positions using g_perm
 * Step 2: Find the character index in the base alphabet
 * Step 3: Add the per-position offset from g_pos_key[i]
 * Step 4: Emit the substituted character from DUID_SUBST_ALPHABET
 *
 * The output remains a DUID_RAW_LEN-character string.
 */
int duid_encode(const char raw[DUID_RAW_LEN + 1],
                char enc[DUID_RAW_LEN + 1])
{
    char tmp[DUID_RAW_LEN];

    if (duid_validate_raw(raw) != 0) {
        return -1;
    }

    /* Step 1: apply position permutation. */
    for (int i = 0; i < DUID_RAW_LEN; i++) {
        tmp[i] = raw[duid_perm_index(i)];
    }

    /* Step 2-4: apply offset and substitution. */
    for (int i = 0; i < DUID_RAW_LEN; i++) {
        int idx = duid_char_index(DUID_BASE_ALPHABET, tmp[i]);
        if (idx < 0) {
            return -2;
        }

        idx = (idx + duid_pos_key(i)) % 36;
        enc[i] = DUID_SUBST_ALPHABET[idx];
    }

    enc[DUID_RAW_LEN] = '\0';
    return 0;
}

/*
 * Decode an obfuscated DUID back into its raw representation.
 *
 * Step 1: Find the character index in the substitution alphabet
 * Step 2: Remove the per-position offset
 * Step 3: Recover the character from the base alphabet
 * Step 4: Reverse the position permutation using g_perm
 */
int duid_decode(const char enc[DUID_RAW_LEN + 1],
                char raw[DUID_RAW_LEN + 1])
{
    char tmp[DUID_RAW_LEN];

    if (duid_validate_enc(enc) != 0) {
        return -1;
    }

    /* Step 1-3: reverse substitution and offset. */
    for (int i = 0; i < DUID_RAW_LEN; i++) {
        int idx = duid_char_index(DUID_SUBST_ALPHABET, enc[i]);
        if (idx < 0) {
            return -2;
        }

        idx = (idx - duid_pos_key(i)) % 36;
        if (idx < 0) {
            idx += 36;
        }

        tmp[i] = DUID_BASE_ALPHABET[idx];
    }

    /* Step 4: reverse the position permutation. */
    for (int i = 0; i < DUID_RAW_LEN; i++) {
        raw[duid_perm_index(i)] = tmp[i];
    }

    raw[DUID_RAW_LEN] = '\0';

    return duid_validate_raw(raw);
}

/*
 * Generate both raw and encoded DUID values in one call:
 * SN + MAC + CHIPID + VER -> raw -> enc
 */
int duid_generate(const char sn[SN_LEN + 1],
                  const uint8_t mac[6],
                  const uint8_t chipid[16],
                  char ver,
                  char raw[DUID_RAW_LEN + 1],
                  char enc[DUID_RAW_LEN + 1])
{
    int ret;

    ret = duid_build_raw_from_mac_bytes(sn, mac, chipid, ver, raw);
    if (ret != 0) {
        return ret;
    }

    ret = duid_encode(raw, enc);
    if (ret != 0) {
        return ret;
    }

    return 0;
}
