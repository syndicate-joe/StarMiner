#ifndef UPGRADE_TRANSPORT_H_
#define UPGRADE_TRANSPORT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_http_client.h"
#include "esp_tls.h"

typedef struct {
    const char *op;
    const char *url;
    int connected_count;
    int data_events;
    int64_t data_bytes;
    char content_range[96];
} upgrade_http_diag_t;

typedef struct {
    esp_tls_t *tls;
    char host[96];
    int port;
} tls_http_conn_t;

bool upgrade_parse_https_url(const char *url, char *host, size_t host_len, int *port, char *path, size_t path_len);
void tls_http_conn_close(tls_http_conn_t *conn);
int upgrade_probe_https_range_total(const char *url,
                                    const char *label,
                                    char *host,
                                    size_t host_len,
                                    int *port,
                                    char *path,
                                    size_t path_len,
                                    int min_total_len,
                                    int *total_len,
                                    int *got);
int tls_http_fetch_range_block(const char *url,
                               tls_http_conn_t *conn,
                               const char *host,
                               int port,
                               const char *path,
                               int range_start,
                               int range_end,
                               unsigned char *out_buf,
                               size_t out_cap,
                               int *out_received,
                               int *out_status,
                               int *out_total_len,
                               int io_timeout_ms);
void upgrade_log_http_diag_snapshot(esp_http_client_handle_t client, const char *stage, const char *url);
esp_err_t upgrade_http_event_handler(esp_http_client_event_t *evt);
esp_http_client_handle_t upgrade_open_stream_client(const char *url,
                                                    upgrade_http_diag_t *diag,
                                                    int rx_buffer_size,
                                                    const char *open_failed_stage,
                                                    const char *fetch_headers_failed_stage,
                                                    int *status_code,
                                                    int *content_length,
                                                    int *errcode);

#endif /* UPGRADE_TRANSPORT_H_ */
