/*************************************************************************
 * File: tcp_handler.h
 * Desc: Minimal request router for TCP/HTTP with mock data.
 ************************************************************************/

#ifndef TCP_HANDLER_H
#define TCP_HANDLER_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stddef.h>
#include "global_state.h"

enum {
    TH_TYPE_NONE = 0,
    TH_TYPE_LOCAL,
    TH_TYPE_HTTP_GET,
    TH_TYPE_HTTP_POST,
    TH_TYPE_HTTP_OPTIONS,
};

typedef struct {
    uint8_t type;
    uint32_t tick;
    char method[8];
    char path[256];
    char body[1024];
} tcp_handler_request_t;

typedef struct {
    char *Result;
    uint32_t Size;
} tcpHandlerResult_t;

enum {
    TCP_HTTP_PARSE_INVALID = -1,
    TCP_HTTP_PARSE_INCOMPLETE = 0,
    TCP_HTTP_PARSE_COMPLETE = 1,
};

typedef tcpHandlerResult_t (*tcpHandlerCmdFunc)(const uint8_t type, const uint32_t tick, const char *path, const char *body);
int tcpHandlerParseHttpRequest(const char *buf, size_t len, tcp_handler_request_t *req);

int8_t tcpHandlerReplaceFunc(const char *path, tcpHandlerCmdFunc CmdFunc, tcpHandlerCmdFunc CmdExtraFunc);
tcpHandlerResult_t tcpHandlerDoFunc(tcp_handler_request_t *req);
tcpHandlerResult_t tcpHandlerDoParsedHttpRequest(tcp_handler_request_t *req);
tcpHandlerResult_t tcpHandlerDoFuncByHttpString(const char *String);
void tcpHandlerClearExtra(void);
void tcp_handler_set_global_state(GlobalState *state);
GlobalState *tcp_handler_get_global_state(void);

/* helper to generate unique constructor names per usage */
#define TH_CONCAT_INNER(a,b) a##b
#define TH_CONCAT(a,b) TH_CONCAT_INNER(a,b)

#define TCP_HANDLER_REGISTER(path, CmdFunc, CmdExtraFunc) \
static __attribute__((constructor)) void TH_CONCAT(handler_register_, __LINE__)(void) \
{ \
    tcpHandlerReplaceFunc(path, CmdFunc, CmdExtraFunc); \
}

/* helpers used by mock handlers */
struct cJSON; /* forward declaration */
struct cJSON *tcp_createJsonHead(const char *path, const uint32_t tick);
char *tcp_payload_to_http_response(const char *json, int status_code);
char *tcp_json_to_http_response(struct cJSON *body, int status_code);

#ifdef __cplusplus
}
#endif

#endif /* TCP_HANDLER_H */
