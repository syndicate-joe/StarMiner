#ifndef RUNTIME_ERROR_H_
#define RUNTIME_ERROR_H_

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include "global_state.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RUNTIME_ERROR_CODE_LEN 8
#define RUNTIME_ERROR_TIME_LEN 20
#define RUNTIME_ERROR_REASON_LEN 128
#define RUNTIME_ERROR_SNAPSHOT_MAX 64

typedef struct {
    char code[RUNTIME_ERROR_CODE_LEN];
    char first_seen[RUNTIME_ERROR_TIME_LEN];
    char reason[RUNTIME_ERROR_REASON_LEN];
} runtime_error_item_t;

typedef struct {
    size_t count;
    size_t capacity;
    runtime_error_item_t *items;
} runtime_error_snapshot_t;

bool runtime_error_start(GlobalState *state);
bool runtime_error_is_started(void);

/* snapshot must be zero-initialized before the first init call. */
bool runtime_error_snapshot_init(runtime_error_snapshot_t *snapshot);
void runtime_error_snapshot_deinit(runtime_error_snapshot_t *snapshot);
size_t runtime_error_snapshot_copy(runtime_error_snapshot_t *snapshot);

#ifdef __cplusplus
}
#endif

#endif /* RUNTIME_ERROR_H_ */
