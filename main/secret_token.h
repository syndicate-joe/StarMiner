#ifndef SECRET_TOKEN_H_
#define SECRET_TOKEN_H_

#include <stddef.h>
#include <stdint.h>

int create_secret_key(char *out, size_t out_size);

int create_token(const char *secret_key_base64,
                 const char *duid,
                 const char *cmd,
                 uint32_t tick,
                 char *out_token,
                 size_t out_size);

#endif /* SECRET_TOKEN_H_ */
