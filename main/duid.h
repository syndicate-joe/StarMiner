#ifndef DUID_H_
#define DUID_H_

#include <stdint.h>

#define DUID_RAW_LEN 64
#define DUID_SN_LEN 19
#define DUID_MAC_STR_LEN 12
#define DUID_CHIPID_STR_LEN 32
#define DUID_VER_LEN 1

int duid_build_raw_from_mac_str(const char sn[DUID_SN_LEN + 1],
                                const char mac[DUID_MAC_STR_LEN + 1],
                                const char chipid[DUID_CHIPID_STR_LEN + 1],
                                char ver,
                                char raw[DUID_RAW_LEN + 1]);

int duid_build_raw_from_mac_bytes(const char sn[DUID_SN_LEN + 1],
                                  const uint8_t mac[6],
                                  const uint8_t chipid[16],
                                  char ver,
                                  char raw[DUID_RAW_LEN + 1]);

int duid_parse_raw(const char raw[DUID_RAW_LEN + 1],
                   char sn[DUID_SN_LEN + 1],
                   char mac[DUID_MAC_STR_LEN + 1],
                   char chipid[DUID_CHIPID_STR_LEN + 1],
                   char *ver);

int duid_encode(const char raw[DUID_RAW_LEN + 1],
                char enc[DUID_RAW_LEN + 1]);

int duid_decode(const char enc[DUID_RAW_LEN + 1],
                char raw[DUID_RAW_LEN + 1]);

int duid_generate(const char sn[DUID_SN_LEN + 1],
                  const uint8_t mac[6],
                  const uint8_t chipid[16],
                  char ver,
                  char raw[DUID_RAW_LEN + 1],
                  char enc[DUID_RAW_LEN + 1]);

#endif /* DUID_H_ */
