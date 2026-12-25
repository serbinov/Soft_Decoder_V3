/* Host-side stubs and fault-injection hooks for the web component tests.
 *
 * Included by test/test_web/test_web.c after web.c and the shared stubs.c.
 * It provides:
 *   - a scripted esp_http_server implementation (requests + captured responses)
 *   - esp_wifi / esp_netif / esp_event mocks with failure flags
 *   - a scripted lwIP socket mock for the captive-portal DNS task
 *   - mock implementations of the settings/audio/motor/auxio/storage/dcc
 *     dependencies so web.c can be exercised in isolation.
 *
 * The allocation attributes are macro-renamed by test_web.c (malloc/calloc and
 * fsync) before web.c is included, so this file #undefs them and wraps the
 * real libc allocator while tracking an injectable failure point. */

#undef malloc
#undef calloc
#undef fsync
#undef WEB_FWRITE
#undef WEB_FFLUSH
#undef WEB_FCLOSE

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "lwip/sockets.h"

#include "audio.h"
#include "auxio.h"
#include "dcc.h"
#include "motor.h"
#include "settings.h"
#include "storage.h"

/* ====================================================================== */
/* injectable allocation                                                   */
/* ====================================================================== */

/* -1 = never fail; N >= 0 fails the (N+1)-th allocation and then disarms. */
int mock_alloc_fail_at = -1;
int mock_alloc_calls = 0;

void *mock_web_malloc(size_t n)
{
    if (mock_alloc_fail_at >= 0 && mock_alloc_calls++ == mock_alloc_fail_at) {
        mock_alloc_fail_at = -1;
        return NULL;
    }
    return malloc(n);
}

void *mock_web_calloc(size_t n, size_t s)
{
    if (mock_alloc_fail_at >= 0 && mock_alloc_calls++ == mock_alloc_fail_at) {
        mock_alloc_fail_at = -1;
        return NULL;
    }
    return calloc(n, s);
}

int mock_fsync_ret = 0;

int web_mock_fsync(int fd)
{
    (void)fd;
    return mock_fsync_ret;
}

int mock_ota_fwrite_fail = 0;
int mock_ota_fflush_fail = 0;
int mock_ota_fclose_fail = 0;

size_t web_mock_fwrite(const void *p, size_t sz, size_t n, FILE *f)
{
    if (mock_ota_fwrite_fail) {
        return 0;
    }
    return fwrite(p, sz, n, f);
}

int web_mock_fflush(FILE *f)
{
    int rc = fflush(f);
    return mock_ota_fflush_fail ? -1 : rc;
}

int web_mock_fclose(FILE *f)
{
    int rc = fclose(f);
    return mock_ota_fclose_fail ? -1 : rc;
}

/* OTA application descriptor: report the expected project by default. Tests
 * can overwrite mock_ota_project_name to simulate an image built for another
 * application. */
char mock_ota_project_name[32] = "soft_decoder_v3";

esp_err_t esp_ota_get_partition_description(const esp_partition_t *partition,
                                            esp_app_desc_t *app_desc)
{
    (void)partition;
    if (app_desc == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(app_desc, 0, sizeof(*app_desc));
    snprintf(app_desc->project_name, sizeof(app_desc->project_name), "%s",
             mock_ota_project_name);
    return ESP_OK;
}

/* ====================================================================== */
/* esp_http_server                                                         */
/* ====================================================================== */

int mock_httpd_start_err = 0;
int mock_httpd_register_err = 0;
int mock_httpd_start_calls = 0;
int mock_httpd_register_calls = 0;
int mock_httpd_err_register_calls = 0;
int mock_httpd_async_begin_err;
int mock_httpd_async_live;
int mock_httpd_async_complete_calls;
int mock_httpd_trigger_close_calls;
int mock_httpd_shutdown_calls;
int mock_httpd_last_closed_fd;
httpd_config_t mock_httpd_last_cfg;

/* Route table (bounded), useful for assertions and for keeping the shim
 * faithful to the real server. */
#define MOCK_HTTPD_MAX_ROUTES 80
httpd_uri_t mock_routes[MOCK_HTTPD_MAX_ROUTES];
int mock_route_count = 0;
httpd_err_handler_func_t mock_err_handler;

/* Request body / query / header script. */
uint8_t mock_httpd_body[131073];
size_t mock_httpd_body_len = 0;
size_t mock_httpd_body_pos = 0;
int mock_recv_idle_n = 0;
int mock_recv_idle_val = 0;
int mock_recv_fail = 0;
int mock_recv_limit = -1;
int mock_recv_bytes = 0;
int mock_recv_calls = 0;

char mock_query[2048] = { 0 };
char mock_header_name[160] = { 0 };
char mock_content_type[96] = { 0 };

size_t httpd_req_get_url_query_len(httpd_req_t *req)
{
    (void)req;
    return strlen(mock_query);
}

size_t httpd_req_get_hdr_value_len(httpd_req_t *req, const char *field)
{
    (void)req;
    (void)field;
    return strlen(mock_header_name);
}

esp_err_t httpd_req_async_handler_begin(httpd_req_t *req, httpd_req_t **out)
{
    if (req == NULL || out == NULL) { return ESP_ERR_INVALID_ARG; }
    *out = NULL;
    if (mock_httpd_async_begin_err != ESP_OK) { return mock_httpd_async_begin_err; }
    httpd_req_t *copy = malloc(sizeof(*copy));
    if (copy == NULL) { return ESP_ERR_NO_MEM; }
    *copy = *req;
    *out = copy;
    ++mock_httpd_async_live;
    return ESP_OK;
}

esp_err_t httpd_req_async_handler_complete(httpd_req_t *req)
{
    if (req == NULL) { return ESP_ERR_INVALID_ARG; }
    ++mock_httpd_async_complete_calls;
    --mock_httpd_async_live;
    free(req);
    return ESP_OK;
}

int httpd_req_to_sockfd(httpd_req_t *req)
{
    return req != NULL ? 10 : -1;
}

esp_err_t httpd_sess_trigger_close(httpd_handle_t handle, int fd)
{
    (void)handle;
    ++mock_httpd_trigger_close_calls;
    mock_httpd_last_closed_fd = fd;
    return ESP_OK;
}

int mock_shutdown(int fd, int how)
{
    (void)how;
    ++mock_httpd_shutdown_calls;
    mock_httpd_last_closed_fd = fd;
    return 0;
}

/* Captured response. */
char mock_resp_body[262144];
size_t mock_resp_body_len = 0;
char mock_resp_type[96] = { 0 };
char mock_resp_status[48] = { 0 };
char mock_resp_hdr[512] = { 0 };
int mock_resp_send_err_code = -1;
char mock_resp_send_err_msg[96] = { 0 };
int mock_resp_send_calls = 0;

void mock_httpd_reset(void)
{
    mock_httpd_body_len = 0;
    mock_httpd_body_pos = 0;
    mock_recv_idle_n = 0;
    mock_recv_idle_val = 0;
    mock_recv_fail = 0;
    mock_recv_limit = -1;
    mock_recv_bytes = 0;
    mock_recv_calls = 0;
    mock_query[0] = '\0';
    mock_header_name[0] = '\0';
    mock_content_type[0] = '\0';
    mock_resp_body_len = 0;
    mock_resp_body[0] = '\0';
    mock_resp_type[0] = '\0';
    mock_resp_status[0] = '\0';
    mock_resp_hdr[0] = '\0';
    mock_resp_send_err_code = -1;
    mock_resp_send_err_msg[0] = '\0';
    mock_resp_send_calls = 0;
}

void mock_httpd_set_body(const void *data, size_t len)
{
    if (len > sizeof(mock_httpd_body)) {
        len = sizeof(mock_httpd_body);
    }
    if (data != NULL && len > 0) {
        memcpy(mock_httpd_body, data, len);
    }
    mock_httpd_body_len = len;
    mock_httpd_body_pos = 0;
    mock_recv_bytes = 0;
}

bool httpd_uri_match_wildcard(const char *ref_uri, const char *in_uri, size_t len)
{
    (void)ref_uri;
    (void)in_uri;
    (void)len;
    return true;
}

esp_err_t httpd_start(httpd_handle_t *handle, const httpd_config_t *config)
{
    mock_httpd_start_calls++;
    if (config != NULL) {
        mock_httpd_last_cfg = *config;
    }
    if (mock_httpd_start_err) {
        return (esp_err_t)mock_httpd_start_err;
    }
    if (handle != NULL) {
        *handle = (httpd_handle_t)1;
    }
    return ESP_OK;
}

esp_err_t httpd_register_uri_handler(httpd_handle_t handle, const httpd_uri_t *uri)
{
    (void)handle;
    mock_httpd_register_calls++;
    if (mock_httpd_register_err) {
        return (esp_err_t)mock_httpd_register_err;
    }
    if (uri != NULL && mock_route_count < MOCK_HTTPD_MAX_ROUTES) {
        mock_routes[mock_route_count++] = *uri;
    }
    return ESP_OK;
}

esp_err_t httpd_register_err_handler(httpd_handle_t handle, httpd_err_code_t error,
                                     httpd_err_handler_func_t handler)
{
    (void)handle;
    (void)error;
    mock_httpd_err_register_calls++;
    mock_err_handler = handler;
    return ESP_OK;
}

esp_err_t httpd_resp_set_type(httpd_req_t *req, const char *type)
{
    (void)req;
    if (type != NULL) {
        snprintf(mock_resp_type, sizeof(mock_resp_type), "%s", type);
    }
    return ESP_OK;
}

esp_err_t httpd_resp_set_hdr(httpd_req_t *req, const char *field, const char *value)
{
    (void)req;
    size_t used = strlen(mock_resp_hdr);
    snprintf(mock_resp_hdr + used, sizeof(mock_resp_hdr) - used, "%s: %s;",
             field != NULL ? field : "", value != NULL ? value : "");
    return ESP_OK;
}

esp_err_t httpd_resp_set_status(httpd_req_t *req, const char *status)
{
    (void)req;
    if (status != NULL) {
        snprintf(mock_resp_status, sizeof(mock_resp_status), "%s", status);
    }
    return ESP_OK;
}

esp_err_t httpd_resp_send(httpd_req_t *req, const char *buf, size_t buf_len)
{
    (void)req;
    mock_resp_send_calls++;
    if (buf == NULL) {
        return ESP_OK;
    }
    if (buf_len == HTTPD_RESP_USE_STRLEN) {
        buf_len = strlen(buf);
    }
    size_t room = sizeof(mock_resp_body) - 1U - mock_resp_body_len;
    if (buf_len > room) {
        buf_len = room;
    }
    memcpy(mock_resp_body + mock_resp_body_len, buf, buf_len);
    mock_resp_body_len += buf_len;
    mock_resp_body[mock_resp_body_len] = '\0';
    return ESP_OK;
}

esp_err_t httpd_resp_send_err(httpd_req_t *req, httpd_err_code_t error, const char *msg)
{
    (void)req;
    mock_resp_send_err_code = (int)error;
    if (msg != NULL) {
        snprintf(mock_resp_send_err_msg, sizeof(mock_resp_send_err_msg), "%s", msg);
    }
    return ESP_OK;
}

esp_err_t httpd_resp_send_chunk(httpd_req_t *req, const char *buf, ssize_t len)
{
    return httpd_resp_send(req, buf, (size_t)len);
}

esp_err_t httpd_req_get_url_query_str(httpd_req_t *req, char *buf, size_t buf_len)
{
    (void)req;
    if (buf == NULL || buf_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }    if (mock_query[0] == '\0') {
        buf[0] = '\0';
        return ESP_ERR_NOT_FOUND;
    }
    snprintf(buf, buf_len, "%s", mock_query);
    return ESP_OK;
}

esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *req, const char *field, char *val,
                                      size_t val_size)
{
    (void)req;
    if (val == NULL || val_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    const char *header = strcmp(field, "Content-Type") == 0 ? mock_content_type : mock_header_name;
    if (header[0] == '\0') {
        val[0] = '\0';
        return ESP_ERR_NOT_FOUND;
    }
    if (strlen(header) >= val_size) return ESP_ERR_INVALID_SIZE;
    snprintf(val, val_size, "%s", header);
    return ESP_OK;
}

int httpd_req_recv(httpd_req_t *req, char *buf, size_t buf_len)
{
    (void)req;
    mock_recv_calls++;
    if (mock_recv_fail) {
        return -1;
    }
    if (mock_recv_idle_n > 0) {
        mock_recv_idle_n--;
        return mock_recv_idle_val;
    }
    if (mock_recv_limit >= 0 && mock_recv_bytes >= mock_recv_limit) {
        return -1;
    }
    size_t avail = mock_httpd_body_len - mock_httpd_body_pos;
    if (avail == 0) {
        return 0;
    }
    size_t n = buf_len < avail ? buf_len : avail;
    if (mock_recv_limit >= 0 && (int)(mock_recv_bytes + (int)n) > mock_recv_limit) {
        n = (size_t)(mock_recv_limit - mock_recv_bytes);
    }
    if (buf != NULL && n > 0) {
        memcpy(buf, mock_httpd_body + mock_httpd_body_pos, n);
    }
    mock_httpd_body_pos += n;
    mock_recv_bytes += (int)n;
    return (int)n;
}

/* ====================================================================== */
/* esp_netif                                                               */
/* ====================================================================== */

int mock_netif_init_ret = 0;
int mock_ap_netif_null = 0;
int mock_sta_netif_null = 0;
int mock_netif_get_ip_ret = 0;
esp_ip4_addr_t mock_netif_actual_ip;
int mock_netif_set_ip_calls = 0;
int mock_netif_dhcps_stop_calls = 0;
int mock_netif_dhcps_start_calls = 0;
int mock_netif_set_dns_calls = 0;

int mock_netif_str_to_ip4(const char *s, esp_ip4_addr_t *out)
{
    unsigned a = 0, b = 0, c = 0, d = 0;
    char tail = '\0';
    if (s == NULL || out == NULL) {
        return -1;
    }
    if (sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4) {
        return -1;
    }
    if (a > 255u || b > 255u || c > 255u || d > 255u) {
        return -1;
    }
    out->addr = ESP_IP4TOADDR(a, b, c, d);
    return 0;
}

esp_err_t esp_netif_init(void)
{
    return (esp_err_t)mock_netif_init_ret;
}

esp_netif_t *esp_netif_create_default_wifi_ap(void)
{
    return mock_ap_netif_null ? NULL : (esp_netif_t *)1;
}

esp_netif_t *esp_netif_create_default_wifi_sta(void)
{
    return mock_sta_netif_null ? NULL : (esp_netif_t *)1;
}

esp_err_t esp_netif_dhcps_stop(esp_netif_t *netif)
{
    (void)netif;
    mock_netif_dhcps_stop_calls++;
    return ESP_OK;
}

esp_err_t esp_netif_dhcps_start(esp_netif_t *netif)
{
    (void)netif;
    mock_netif_dhcps_start_calls++;
    return ESP_OK;
}

esp_err_t esp_netif_set_ip_info(esp_netif_t *netif, const esp_netif_ip_info_t *ip_info)
{
    (void)netif;
    (void)ip_info;
    mock_netif_set_ip_calls++;
    return ESP_OK;
}

esp_err_t esp_netif_get_ip_info(esp_netif_t *netif, esp_netif_ip_info_t *ip_info)
{
    (void)netif;
    if (ip_info != NULL) {
        memset(ip_info, 0, sizeof(*ip_info));
        ip_info->ip = mock_netif_actual_ip;
    }
    return (esp_err_t)mock_netif_get_ip_ret;
}

esp_err_t esp_netif_dhcps_option(esp_netif_t *netif, esp_netif_dhcp_option_mode_t op,
                                 esp_netif_dhcp_option_id_t id, void *val, uint32_t len)
{
    (void)netif; (void)op; (void)id; (void)val; (void)len;
    return ESP_OK;
}

esp_err_t esp_netif_set_dns_info(esp_netif_t *netif, esp_netif_dns_type_t type,
                                 esp_netif_dns_info_t *dns)
{
    (void)netif;
    (void)type;
    (void)dns;
    mock_netif_set_dns_calls++;
    return ESP_OK;
}

esp_err_t esp_netif_str_to_ip4(const char *src, esp_ip4_addr_t *dst)
{
    return mock_netif_str_to_ip4(src, dst) == 0 ? ESP_OK : ESP_FAIL;
}

/* ====================================================================== */
/* esp_event                                                               */
/* ====================================================================== */

int mock_event_loop_ret = 0;

esp_err_t esp_event_loop_create_default(void)
{
    return (esp_err_t)mock_event_loop_ret;
}

esp_err_t esp_event_handler_instance_register(esp_event_base_t base, int32_t id,
                                              esp_event_handler_t handler, void *arg,
                                              esp_event_handler_instance_t *instance)
{
    (void)base;
    (void)id;
    (void)handler;
    (void)arg;
    (void)instance;
    return ESP_OK;
}

/* ====================================================================== */
/* esp_wifi                                                                */
/* ====================================================================== */

int mock_wifi_init_ret = 0;
int mock_wifi_init_calls = 0;
int mock_wifi_mode_sta_ret = 0;
int mock_wifi_mode_ap_ret = 0;
int mock_wifi_last_mode = -1;
int mock_wifi_set_config_ret = 0;
int mock_wifi_start_first_ret = 0;
int mock_wifi_start_calls = 0;
int mock_wifi_stop_calls = 0;
int mock_wifi_set_storage_calls = 0;
int mock_wifi_set_bandwidth_calls = 0;
int mock_wifi_set_ps_calls = 0;
int mock_wifi_set_max_tx_power_calls = 0;
int8_t mock_wifi_last_tx_power = 0;
int mock_wifi_set_max_tx_power_ret = 0;
int mock_wifi_set_inactive_time_calls = 0;
uint16_t mock_wifi_inactive_time_sec = 0;
int mock_wifi_set_inactive_time_ret = 0;
int mock_wifi_connect_calls = 0;
int mock_wifi_connect_ret = 0;
int mock_wifi_disconnect_calls = 0;
int mock_wifi_disconnect_ret = 0;
int mock_wifi_sta_get_ap_info_ret = 0;
wifi_ap_record_t mock_sta_ap_info;

int mock_scan_start_ret = 0;
int mock_scan_num_ret = 0;
uint16_t mock_scan_num = 0;
int mock_scan_records_ret = 0;
uint16_t mock_scan_records_n = 0;
wifi_ap_record_t mock_scan_records[16];
int mock_clear_ap_list_calls = 0;

esp_err_t esp_wifi_init(const wifi_init_config_t *config)
{
    (void)config;
    mock_wifi_init_calls++;
    return (esp_err_t)mock_wifi_init_ret;
}

esp_err_t esp_wifi_set_storage(wifi_storage_t storage)
{
    (void)storage;
    mock_wifi_set_storage_calls++;
    return ESP_OK;
}

esp_err_t esp_wifi_set_mode(wifi_mode_t mode)
{
    mock_wifi_last_mode = (int)mode;
    if (mode == WIFI_MODE_STA) {
        return (esp_err_t)mock_wifi_mode_sta_ret;
    }
    return (esp_err_t)mock_wifi_mode_ap_ret;
}

esp_err_t esp_wifi_set_config(wifi_interface_t interface, wifi_config_t *conf)
{
    (void)interface;
    (void)conf;
    return (esp_err_t)mock_wifi_set_config_ret;
}

esp_err_t esp_wifi_start(void)
{
    if (mock_wifi_start_calls++ == 0) {
        return (esp_err_t)mock_wifi_start_first_ret;
    }
    return ESP_OK;
}

esp_err_t esp_wifi_stop(void)
{
    mock_wifi_stop_calls++;
    return ESP_OK;
}

esp_err_t esp_wifi_scan_start(const wifi_scan_config_t *config, bool block)
{
    (void)config;
    (void)block;
    return (esp_err_t)mock_scan_start_ret;
}

esp_err_t esp_wifi_scan_get_ap_num(uint16_t *number)
{
    if (number != NULL) {
        *number = mock_scan_num;
    }
    return (esp_err_t)mock_scan_num_ret;
}

esp_err_t esp_wifi_scan_get_ap_records(uint16_t *number, wifi_ap_record_t *ap_records)
{
    if (mock_scan_records_ret) {
        return (esp_err_t)mock_scan_records_ret;
    }
    uint16_t want = number != NULL ? *number : 0;
    uint16_t n = want < mock_scan_records_n ? want : mock_scan_records_n;
    for (uint16_t i = 0; i < n; ++i) {
        ap_records[i] = mock_scan_records[i];
    }
    if (number != NULL) {
        *number = n;
    }
    return ESP_OK;
}

esp_err_t esp_wifi_clear_ap_list(void)
{
    mock_clear_ap_list_calls++;
    return ESP_OK;
}

esp_err_t esp_wifi_set_bandwidth(wifi_interface_t interface, wifi_bandwidth_t bandwidth)
{
    (void)interface;
    (void)bandwidth;
    mock_wifi_set_bandwidth_calls++;
    return ESP_OK;
}

esp_err_t esp_wifi_set_ps(wifi_ps_type_t type)
{
    (void)type;
    mock_wifi_set_ps_calls++;
    return ESP_OK;
}

esp_err_t esp_wifi_set_max_tx_power(int8_t power)
{
    mock_wifi_set_max_tx_power_calls++;
    mock_wifi_last_tx_power = power;
    return (esp_err_t)mock_wifi_set_max_tx_power_ret;
}

esp_err_t esp_wifi_set_inactive_time(wifi_interface_t ifx, uint16_t sec)
{
    (void)ifx;
    mock_wifi_set_inactive_time_calls++;
    mock_wifi_inactive_time_sec = sec;
    return (esp_err_t)mock_wifi_set_inactive_time_ret;
}

/* Fixed value: tests need repeatable results. */
uint32_t esp_random(void)
{
    return 0x5EEDU;
}

esp_err_t esp_wifi_connect(void)
{
    mock_wifi_connect_calls++;
    return (esp_err_t)mock_wifi_connect_ret;
}

esp_err_t esp_wifi_disconnect(void)
{
    mock_wifi_disconnect_calls++;
    return (esp_err_t)mock_wifi_disconnect_ret;
}

esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap_info)
{
    if (mock_wifi_sta_get_ap_info_ret) {
        return (esp_err_t)mock_wifi_sta_get_ap_info_ret;
    }
    if (ap_info != NULL) {
        *ap_info = mock_sta_ap_info;
    }
    return ESP_OK;
}

/* ====================================================================== */
/* lwIP sockets (captive-portal DNS)                                       */
/* ====================================================================== */

int mock_socket_ret = 5;
int mock_bind_ret = 0;
int mock_socket_close_calls = 0;
int mock_sendto_calls = 0;
size_t mock_sendto_last_len = 0;

#define MOCK_RECV_SCRIPT_MAX 8
int mock_recv_script_n = 0;
int mock_recv_script_i = 0;
int mock_recv_script_len[MOCK_RECV_SCRIPT_MAX];
uint8_t mock_recv_script_buf[MOCK_RECV_SCRIPT_MAX][512];

uint16_t mock_lwip_htons(uint16_t v)
{
    return (uint16_t)((v << 8) | (v >> 8));
}

uint32_t mock_lwip_htonl(uint32_t v)
{
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8) | ((v & 0xFF000000u) >> 24);
}

int mock_socket(int domain, int type, int protocol)
{
    (void)domain;
    (void)type;
    (void)protocol;
    return mock_socket_ret;
}

int mock_bind(int sockfd, const struct sockaddr *addr, mock_socklen_t addrlen)
{
    (void)sockfd;
    (void)addr;
    (void)addrlen;
    return mock_bind_ret;
}

int mock_setsockopt(int sockfd, int level, int optname, const void *optval,
                    mock_socklen_t optlen)
{
    (void)sockfd;
    (void)level;
    (void)optname;
    (void)optval;
    (void)optlen;
    return 0;
}

int mock_recvfrom(int sockfd, void *buf, size_t len, int flags,
                  struct sockaddr *src_addr, mock_socklen_t *addrlen)
{
    (void)sockfd;
    (void)flags;
    (void)src_addr;
    (void)addrlen;
    if (mock_recv_script_i >= mock_recv_script_n) {
        return -1;
    }
    int idx = mock_recv_script_i++;
    int n = mock_recv_script_len[idx];
    if (n < 0) {
        return n;
    }
    size_t take = (size_t)n < len ? (size_t)n : len;
    if (buf != NULL && take > 0) {
        memcpy(buf, mock_recv_script_buf[idx], take);
    }
    return (int)take;
}

int mock_sendto(int sockfd, const void *buf, size_t len, int flags,
                const struct sockaddr *dest_addr, mock_socklen_t addrlen)
{
    (void)sockfd;
    (void)buf;
    (void)flags;
    (void)dest_addr;
    (void)addrlen;
    mock_sendto_calls++;
    mock_sendto_last_len = len;
    return (int)len;
}

int mock_socket_close(int fd)
{
    (void)fd;
    mock_socket_close_calls++;
    return 0;
}

/* ====================================================================== */
/* settings                                                                */
/* ====================================================================== */

settings_config_t mock_settings_cfg;
int mock_settings_load_ret = 0;
int mock_settings_load_calls = 0;
int mock_settings_save_ret = 0;
int mock_settings_save_calls = 0;
int mock_settings_save_deferred_calls = 0;

uint8_t mock_cv[SETTINGS_CV_COUNT + 1];
int mock_cv_read_ret = 0;
int mock_cv_write_ret = 0;
int mock_cv_commit_ret = 0;
int mock_cv_write_calls = 0;
int mock_cv_commit_calls = 0;
uint16_t mock_cv_last_index = 0;
uint8_t mock_cv_last_value = 0;

settings_track_t mock_tracks[SETTINGS_MAX_TRACKS];
size_t mock_tracks_count = 0;
int mock_tracks_load_ret = 0;
settings_track_t mock_saved_tracks[SETTINGS_MAX_TRACKS];
size_t mock_saved_tracks_count = 0;
int mock_tracks_save_ret = 0;
int mock_tracks_load_calls = 0;
int mock_tracks_save_calls = 0;

uint8_t mock_cats[SETTINGS_MAX_TRACKS];
size_t mock_cats_count = 0;
int mock_cats_load_ret = 0;
int mock_cats_save_ret = 0;
uint8_t mock_saved_cats[SETTINGS_MAX_TRACKS];
size_t mock_saved_cats_count = 0;
int mock_cats_save_calls = 0;

settings_func_map_t mock_map[SETTINGS_FUNC_MAP_COUNT];
size_t mock_map_count = 0;
int mock_map_load_ret = 0;
int mock_map_save_ret = 0;
int mock_map_save_calls = 0;
settings_func_map_t mock_saved_map[SETTINGS_FUNC_MAP_COUNT];

settings_aux_cfg_t mock_aux[SETTINGS_AUX_COUNT];
size_t mock_aux_count = 0;
int mock_aux_load_ret = 0;
int mock_aux_save_ret = 0;
int mock_aux_save_calls = 0;
settings_aux_cfg_t mock_saved_aux[SETTINGS_AUX_COUNT];

int mock_bemf_use_save_ret = 0;
int mock_bemf_use_save_calls = 0;
int mock_bemf_use_saved_value = -1;
int mock_factory_reset_ret = 0;
int mock_factory_reset_calls = 0;

esp_err_t settings_load(settings_config_t *cfg)
{
    mock_settings_load_calls++;
    if (cfg != NULL) {
        *cfg = mock_settings_cfg;
    }
    return (esp_err_t)mock_settings_load_ret;
}

esp_err_t settings_save(const settings_config_t *cfg)
{
    (void)cfg;
    mock_settings_save_calls++;
    return (esp_err_t)mock_settings_save_ret;
}

esp_err_t settings_save_deferred(const settings_config_t *cfg)
{
    (void)cfg;
    mock_settings_save_deferred_calls++;
    return ESP_OK;
}

esp_err_t settings_cv_read(uint16_t idx, uint8_t *out)
{
    if (out == NULL || idx < 1U || idx > SETTINGS_CV_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = mock_cv[idx];
    return (esp_err_t)mock_cv_read_ret;
}

uint8_t settings_volume_pct_from_cv63(uint8_t cv63)
{
    return (uint8_t)(((uint16_t)cv63 * 100U + 127U) / 255U);
}

esp_err_t settings_cv_write(uint16_t idx, uint8_t value)
{
    mock_cv_write_calls++;
    mock_cv_last_index = idx;
    mock_cv_last_value = value;
    if (idx >= 1U && idx <= SETTINGS_CV_COUNT) {
        mock_cv[idx] = value;
    }
    return (esp_err_t)mock_cv_write_ret;
}

esp_err_t settings_cv_commit(void)
{
    mock_cv_commit_calls++;
    return (esp_err_t)mock_cv_commit_ret;
}

int mock_cv_commit_deferred_calls = 0;

void settings_cv_commit_deferred(void)
{
    mock_cv_commit_deferred_calls++;
}

esp_err_t settings_tracks_load(settings_track_t *tracks, size_t *count)
{
    mock_tracks_load_calls++;
    if (tracks != NULL && count != NULL) {
        memcpy(tracks, mock_tracks, sizeof(mock_tracks));
        *count = mock_tracks_count;
    }
    return (esp_err_t)mock_tracks_load_ret;
}

esp_err_t settings_tracks_save(const settings_track_t *tracks, size_t count)
{
    mock_tracks_save_calls++;
    if (tracks != NULL && count <= SETTINGS_MAX_TRACKS) {
        memcpy(mock_saved_tracks, tracks, count * sizeof(settings_track_t));
        mock_saved_tracks_count = count;
    }
    return (esp_err_t)mock_tracks_save_ret;
}

esp_err_t settings_track_cats_load(uint8_t *cats, size_t *count)
{
    if (cats != NULL && count != NULL) {
        memcpy(cats, mock_cats, sizeof(mock_cats));
        *count = mock_cats_count;
    }
    return (esp_err_t)mock_cats_load_ret;
}

esp_err_t settings_track_cats_save(const uint8_t *cats, size_t count)
{
    mock_cats_save_calls++;
    if (cats != NULL && count <= SETTINGS_MAX_TRACKS) {
        memcpy(mock_saved_cats, cats, count);
        mock_saved_cats_count = count;
    }
    return (esp_err_t)mock_cats_save_ret;
}

esp_err_t settings_func_map_load(settings_func_map_t *map, size_t *count)
{
    if (map != NULL && count != NULL) {
        memcpy(map, mock_map, sizeof(mock_map));
        *count = mock_map_count;
    }
    return (esp_err_t)mock_map_load_ret;
}

esp_err_t settings_func_map_save(const settings_func_map_t *map, size_t count)
{
    mock_map_save_calls++;
    if (map != NULL && count <= SETTINGS_FUNC_MAP_COUNT) {
        memcpy(mock_saved_map, map, count * sizeof(settings_func_map_t));
    }
    return (esp_err_t)mock_map_save_ret;
}

void settings_func_map_factory(settings_func_map_t *map, size_t count)
{
    if (map == NULL) return;
    if (count > SETTINGS_FUNC_MAP_COUNT) count = SETTINGS_FUNC_MAP_COUNT;
    for (size_t i = 0; i < count; ++i) {
        map[i].slot_a = (i >= 1U && i <= SETTINGS_MAX_TRACKS) ? (uint8_t)i : 0U;
        map[i].slot_b = 0U;
        map[i].aux_mask = (i == 0U)
                              ? (uint16_t)(SETTINGS_FUNC_OUT_F0F | SETTINGS_FUNC_OUT_F0R)
                              : 0U;
        map[i].dir = SETTINGS_FUNC_DIR_NONE;
        map[i].speed = SETTINGS_FUNC_SPD_NONE;
    }
}

/* Default: the binding schema marker exists, so web_func_init never seeds on
 * its own. Tests that exercise the first-boot migration clear the error. */
uint8_t mock_bind_version = SETTINGS_FUNC_BIND_VERSION;
int mock_bind_version_ret = ESP_OK;

esp_err_t settings_func_bind_version_load(uint8_t *version)
{
    if (version == NULL) return ESP_ERR_INVALID_ARG;
    if (mock_bind_version_ret != ESP_OK) return (esp_err_t)mock_bind_version_ret;
    *version = mock_bind_version;
    return ESP_OK;
}

esp_err_t settings_func_bind_version_save(uint8_t version)
{
    if (version == 0U) return ESP_ERR_INVALID_ARG;
    mock_bind_version = version;
    mock_bind_version_ret = ESP_OK;
    return ESP_OK;
}

/* ---- canonical function bindings (test doubles) ---- */

func_binding_t mock_binds[FUNC_BIND_MAX];
size_t mock_binds_count = 0;
int mock_bind_load_ret = ESP_ERR_NOT_FOUND; /* empty store by default */
int mock_bind_save_ret = 0;
int mock_bind_save_calls = 0;

esp_err_t settings_func_bind_load(func_binding_t *bind, size_t *count)
{
    if (bind != NULL && count != NULL) {
        memcpy(bind, mock_binds, sizeof(mock_binds));
        *count = mock_binds_count;
    }
    return (esp_err_t)mock_bind_load_ret;
}

esp_err_t settings_func_bind_save(const func_binding_t *bind, size_t count)
{
    mock_bind_save_calls++;
    if (bind != NULL && count <= FUNC_BIND_MAX) {
        memcpy(mock_binds, bind, count * sizeof(func_binding_t));
        mock_binds_count = count;
    }
    return (esp_err_t)mock_bind_save_ret;
}

esp_err_t settings_func_bind_legacy_convert(const settings_func_map_t *map, size_t map_count,
                                            func_binding_t *out, size_t *out_count)
{
    if (map == NULL || out == NULL || out_count == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t n = 0;
    for (size_t f = 0; f < map_count && f < SETTINGS_FUNC_MAP_COUNT; ++f) {
        uint8_t dir = FUNC_DIR_ANY;
        if (map[f].dir == SETTINGS_FUNC_DIR_FWD) {
            dir = FUNC_DIR_FWD;
        } else if (map[f].dir == SETTINGS_FUNC_DIR_REV) {
            dir = FUNC_DIR_REV;
        }
        uint8_t state = FUNC_STATE_ANY;
        if (map[f].speed == SETTINGS_FUNC_SPD_MOVING) {
            state = FUNC_STATE_MOVING;
        } else if (map[f].speed == SETTINGS_FUNC_SPD_STOP) {
            state = FUNC_STATE_STOPPED;
        }
        const uint16_t light = SETTINGS_FUNC_OUT_F0F | SETTINGS_FUNC_OUT_F0R;
        for (uint8_t bit = 0; bit < 9U && n < FUNC_BIND_MAX; ++bit) {
            if ((map[f].aux_mask & (uint16_t)(1U << bit)) == 0U) {
                continue;
            }
            if ((map[f].aux_mask & light) == light && bit <= 1U) {
                if (map[f].dir == SETTINGS_FUNC_DIR_FWD && bit != 0U) {
                    continue;
                }
                if (map[f].dir == SETTINGS_FUNC_DIR_REV && bit != 1U) {
                    continue;
                }
                memset(&out[n], 0, sizeof(out[n]));
                out[n].used = 1;
                out[n].fn = (uint8_t)f;
                out[n].target_type = FUNC_TARGET_OUTPUT;
                out[n].target_id = bit;
                out[n].dir = (bit == 0U) ? FUNC_DIR_FWD : FUNC_DIR_REV;
                out[n].state = state;
                n++;
                continue;
            }
            memset(&out[n], 0, sizeof(out[n]));
            out[n].used = 1;
            out[n].fn = (uint8_t)f;
            out[n].target_type = FUNC_TARGET_OUTPUT;
            out[n].target_id = bit;
            out[n].dir = dir;
            out[n].state = state;
            n++;
        }
        const uint8_t slots[2] = { map[f].slot_a, map[f].slot_b };
        for (int s = 0; s < 2 && n < FUNC_BIND_MAX; ++s) {
            if (slots[s] != 0U) {
                memset(&out[n], 0, sizeof(out[n]));
                out[n].used = 1;
                out[n].fn = (uint8_t)f;
                out[n].target_type = FUNC_TARGET_SLOT;
                out[n].target_id = slots[s];
                out[n].dir = dir;
                out[n].state = state;
                out[n].mode = FUNC_MODE_LATCHED;
                n++;
            }
        }
    }
    *out_count = n;
    return ESP_OK;
}

esp_err_t settings_func_bind_add(func_binding_t *bind, size_t *count, const func_binding_t *b)
{
    if (bind == NULL || count == NULL || b == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (*count >= FUNC_BIND_MAX) {
        return ESP_ERR_NO_MEM;
    }
    bind[*count] = *b;
    bind[*count].used = 1;
    (*count)++;
    return ESP_OK;
}

esp_err_t settings_func_bind_remove(func_binding_t *bind, size_t *count, size_t idx)
{
    if (bind == NULL || count == NULL || idx >= *count) {
        return ESP_ERR_INVALID_ARG;
    }
    for (size_t i = idx; i + 1U < *count; ++i) {
        bind[i] = bind[i + 1U];
    }
    (*count)--;
    memset(&bind[*count], 0, sizeof(bind[0]));
    return ESP_OK;
}

esp_err_t settings_aux_cfg_load(settings_aux_cfg_t *cfg, size_t *count)
{
    if (cfg != NULL && count != NULL) {
        memcpy(cfg, mock_aux, sizeof(mock_aux));
        *count = mock_aux_count;
    }
    return (esp_err_t)mock_aux_load_ret;
}

esp_err_t settings_aux_cfg_save(const settings_aux_cfg_t *cfg, size_t count)
{
    mock_aux_save_calls++;
    if (cfg != NULL && count <= SETTINGS_AUX_COUNT) {
        memcpy(mock_saved_aux, cfg, count * sizeof(settings_aux_cfg_t));
    }
    return (esp_err_t)mock_aux_save_ret;
}

esp_err_t settings_bemf_use_save(bool enabled)
{
    mock_bemf_use_save_calls++;
    mock_bemf_use_saved_value = enabled ? 1 : 0;
    return (esp_err_t)mock_bemf_use_save_ret;
}

esp_err_t settings_factory_reset(void)
{
    mock_factory_reset_calls++;
    return (esp_err_t)mock_factory_reset_ret;
}

/* ---- sound stubs ---- */
int mock_sound_scheme_enabled = 0;
int mock_sound_function_calls = 0;
uint8_t mock_sound_last_fn = 0;
bool mock_sound_last_state = false;
int mock_sound_stop_all_calls = 0;

bool sound_enabled(void) { return mock_sound_scheme_enabled != 0; }
bool sound_variable_get(uint8_t index, int32_t *out)
{
    if (out == NULL) { return false; }
    *out = 0;
    return index < 16U;
}
void sound_function(uint8_t fn, bool state)
{
    mock_sound_function_calls++;
    mock_sound_last_fn = fn;
    mock_sound_last_state = state;
}
void sound_stop_all(void) { mock_sound_stop_all_calls++; }
void sound_request_stop(void) { mock_sound_stop_all_calls++; }
void sound_set_volumes(uint8_t engine, uint8_t effects) { (void)engine; (void)effects; }
int mock_sound_logic_calls;
bool mock_sound_logic_mute;
bool mock_sound_logic_drive_hold;
bool mock_sound_logic_coast;
bool mock_sound_logic_dynamic_brake;
int mock_sound_logic_notch;
void sound_set_logic(bool mute, bool drive_hold, bool coast, bool dynamic_brake,
                     int8_t notch_offset)
{
    mock_sound_logic_calls++;
    mock_sound_logic_mute = mute;
    mock_sound_logic_drive_hold = drive_hold;
    mock_sound_logic_coast = coast;
    mock_sound_logic_dynamic_brake = dynamic_brake;
    mock_sound_logic_notch = notch_offset;
}

int mock_sound_inhibit_ret;
bool mock_sound_inhibited;
esp_err_t sound_set_inhibited(bool inhibited)
{
    if (mock_sound_inhibit_ret != ESP_OK) { return mock_sound_inhibit_ret; }
    mock_sound_inhibited = inhibited;
    if (inhibited) { sound_stop_all(); }
    return ESP_OK;
}

/* ====================================================================== */
/* audio                                                                   */
/* ====================================================================== */

int mock_audio_is_playing = 0;
int mock_audio_validate_ret = 0;
int mock_audio_voice_play_ret = 0;
int mock_audio_voice_play_calls = 0;
int mock_audio_voice_stop_calls = 0;
int mock_audio_stop_calls = 0;
int mock_audio_set_volume_calls = 0;
uint8_t mock_audio_last_volume = 0;
uint8_t mock_audio_last_voice = 0;
char mock_audio_last_path[200];
int mock_audio_inhibit_ret;
bool mock_audio_inhibited;
bool mock_audio_quiescent = true;
audio_voice_state_t mock_audio_owned_state[AUDIO_MAX_VOICES];
uint32_t mock_audio_owned_generation[AUDIO_MAX_VOICES];
bool mock_audio_owned_busy[AUDIO_MAX_VOICES];
int mock_audio_live_volume_calls = 0;
uint8_t mock_audio_live_volume = 0;

esp_err_t audio_set_inhibited(bool inhibited)
{
    if (mock_audio_inhibit_ret != ESP_OK) { return mock_audio_inhibit_ret; }
    mock_audio_inhibited = inhibited;
    if (inhibited) {
        audio_stop_all();
        memset(mock_audio_owned_state, 0, sizeof(mock_audio_owned_state));
        memset(mock_audio_owned_busy, 0, sizeof(mock_audio_owned_busy));
    }
    return ESP_OK;
}

bool audio_is_quiescent(void)
{
    return mock_audio_quiescent;
}

esp_err_t audio_voice_alloc_owned(audio_voice_handle_t *out)
{
    if (out == NULL) { return ESP_ERR_INVALID_ARG; }
    if (mock_audio_inhibited) { return ESP_ERR_INVALID_STATE; }
    for (uint8_t i = 0; i < AUDIO_DYNAMIC_VOICES; ++i) {
        if (!mock_audio_owned_busy[i]) {
            mock_audio_owned_busy[i] = true;
            out->voice = i;
            out->generation = ++mock_audio_owned_generation[i];
            return ESP_OK;
        }
    }
    return ESP_ERR_NO_MEM;
}

audio_voice_state_t audio_voice_get_state(audio_voice_handle_t handle)
{
    if (handle.voice >= AUDIO_MAX_VOICES || !mock_audio_owned_busy[handle.voice] ||
        mock_audio_owned_generation[handle.voice] != handle.generation) {
        return AUDIO_VOICE_FINISHED;
    }
    return mock_audio_owned_state[handle.voice];
}

esp_err_t audio_voice_play_owned(audio_voice_handle_t *handle, const char *path,
                                 bool loop, uint8_t volume)
{
    if (handle == NULL || handle->voice >= AUDIO_DYNAMIC_VOICES) { return ESP_ERR_INVALID_ARG; }
    uint8_t voice = handle->voice;
    if (mock_audio_inhibited || !mock_audio_owned_busy[voice] ||
        mock_audio_owned_generation[voice] != handle->generation) { return ESP_ERR_INVALID_STATE; }
    esp_err_t err = audio_voice_play(voice, path, loop, volume);
    if (err == ESP_OK) {
        handle->generation = ++mock_audio_owned_generation[voice];
        mock_audio_owned_state[voice] = AUDIO_VOICE_PLAYING;
    }
    return err;
}

void audio_voice_release_owned(audio_voice_handle_t handle)
{
    if (handle.voice < AUDIO_DYNAMIC_VOICES && mock_audio_owned_busy[handle.voice] &&
        mock_audio_owned_generation[handle.voice] == handle.generation) {
        (void)audio_voice_stop(handle.voice);
        mock_audio_owned_busy[handle.voice] = false;
        mock_audio_owned_state[handle.voice] = AUDIO_VOICE_FINISHED;
        ++mock_audio_owned_generation[handle.voice];
    }
}

esp_err_t audio_voice_set_volume_live(uint8_t voice, uint8_t volume)
{
    if (voice >= AUDIO_MAX_VOICES) { return ESP_ERR_INVALID_ARG; }
    mock_audio_live_volume = volume;
    mock_audio_live_volume_calls++;
    return ESP_OK;
}

esp_err_t audio_inspect_wav(const char *path)
{
    (void)path;
    return (esp_err_t)mock_audio_validate_ret;
}

esp_err_t audio_voice_play(uint8_t voice, const char *path, bool loop, uint8_t volume)
{
    (void)loop;
    (void)volume;
    mock_audio_voice_play_calls++;
    mock_audio_last_voice = voice;
    if (path != NULL) {
        snprintf(mock_audio_last_path, sizeof(mock_audio_last_path), "%s", path);
    }
    return (esp_err_t)mock_audio_voice_play_ret;
}

esp_err_t audio_voice_stop(uint8_t voice)
{
    (void)voice;
    mock_audio_voice_stop_calls++;
    return ESP_OK;
}

void audio_stop_all(void)
{
    mock_audio_stop_calls++;
}

void audio_set_volume(uint8_t vol)
{
    mock_audio_set_volume_calls++;
    mock_audio_last_volume = vol;
}

uint8_t audio_get_volume(void)
{
    return mock_audio_last_volume;
}

bool audio_is_playing(void)
{
    return mock_audio_is_playing != 0;
}

/* ====================================================================== */
/* motor                                                                   */
/* ====================================================================== */

uint8_t mock_motor_speed = 0;
uint8_t mock_motor_applied_speed = 0;
bool mock_motor_forward = true;
void motor_get_applied_speed(uint8_t *speed, bool *forward)
{
    if (speed) *speed = mock_motor_applied_speed;
    if (forward) *forward = mock_motor_forward;
}

bool motor_is_moving(void)
{
    return mock_motor_applied_speed != 0U;
}
int mock_motor_set_speed_calls = 0;
uint8_t mock_motor_set_speed_value = 0;
bool mock_motor_set_speed_fwd = true;
uint32_t mock_motor_inhibit_reasons;

esp_err_t motor_set_inhibit_reason(motor_inhibit_reason_t reason, bool inhibited)
{
    if (inhibited) {
        mock_motor_inhibit_reasons |= (uint32_t)reason;
        motor_emergency_stop();
        mock_motor_speed = 0;
    } else {
        mock_motor_inhibit_reasons &= ~(uint32_t)reason;
    }
    return ESP_OK;
}

esp_err_t motor_set_inhibited(bool inhibited)
{
    return motor_set_inhibit_reason(MOTOR_INHIBIT_CONTROL, inhibited);
}

bool motor_is_inhibited(void)
{
    return mock_motor_inhibit_reasons != 0;
}

bool motor_estop_latched(void)
{
    return (mock_motor_inhibit_reasons & MOTOR_INHIBIT_ESTOP) != 0;
}

motor_bemf_cal_info_t mock_bemf_cal_info;
motor_bemf_base_info_t mock_bemf_base_info;
int mock_bemf_enabled = 1;
int mock_bemf_cal_start_ret = 0;
int mock_bemf_cal_clear_ret = 0;
int mock_bemf_cal_start_calls = 0;
int mock_bemf_cal_start_ex_calls = 0;
motor_bemf_cal_config_t mock_bemf_cal_config;
int mock_bemf_cal_clear_calls = 0;
int mock_bemf_cal_cancel_ret = ESP_OK;
int mock_bemf_cal_cancel_calls = 0;
int mock_bemf_set_enabled_calls = 0;
int mock_bemf_set_before_save = 0;

int mock_motor_emergency_stop_calls = 0;

void motor_emergency_stop(void)
{
    mock_motor_emergency_stop_calls++;
}

bool mock_motor_test_active = false;
uint16_t mock_motor_test_duty = 0;
bool mock_motor_test_forward = true;
uint32_t mock_motor_test_left_ms = 0;
int mock_motor_test_calls = 0;
esp_err_t mock_motor_test_ret = ESP_OK;
uint16_t mock_motor_test_last_duty = 0;
uint32_t mock_motor_test_last_ms = 0;

esp_err_t motor_test_duty(uint16_t duty, bool forward, uint32_t duration_ms)
{
    if (motor_is_inhibited()) { return ESP_ERR_INVALID_STATE; }
    mock_motor_test_calls++;
    mock_motor_test_last_duty = duty;
    mock_motor_test_last_ms = duration_ms;
    mock_motor_test_active = mock_motor_test_ret == ESP_OK;
    mock_motor_test_duty = duty;
    mock_motor_test_forward = forward;
    return mock_motor_test_ret;
}

bool motor_test_info(uint16_t *out_duty, bool *out_forward, uint32_t *out_left_ms)
{
    if (out_duty) *out_duty = mock_motor_test_duty;
    if (out_forward) *out_forward = mock_motor_test_forward;
    if (out_left_ms) *out_left_ms = mock_motor_test_left_ms;
    return mock_motor_test_active;
}

esp_err_t motor_set_speed(uint8_t speed128, bool forward)
{
    if (motor_is_inhibited()) { return ESP_ERR_INVALID_STATE; }
    mock_motor_set_speed_calls++;
    mock_motor_set_speed_value = speed128;
    mock_motor_set_speed_fwd = forward;
    mock_motor_speed = speed128;
    mock_motor_forward = forward;
    return ESP_OK;
}

void motor_get_status(uint8_t *out_speed128, bool *out_forward)
{
    if (out_speed128 != NULL) {
        *out_speed128 = mock_motor_speed;
    }
    if (out_forward != NULL) {
        *out_forward = mock_motor_forward;
    }
}

int64_t mock_motor_last_tick_us = 1;
int64_t motor_last_tick_us(void)
{
    return mock_motor_last_tick_us;
}

void motor_bemf_diag(motor_bemf_diag_t *d)
{
    if (d == NULL) return;
    memset(d, 0, sizeof(*d));
    d->applied_speed = mock_motor_applied_speed;
    d->duty = (uint32_t)mock_motor_applied_speed * 1023U / 126U;
    d->rail_mv = 16000;
    d->rail_motor_mv = 16000;
    d->bemf1_mv = (uint32_t)mock_motor_applied_speed * 12000U / 126U;
    d->bemf1_motor_mv = d->bemf1_mv;
    d->bemf_filtered_mv = d->bemf1_mv;
    d->bemf_valid = mock_motor_applied_speed > 0;
    d->bemf_acquired = mock_motor_applied_speed > 0;
    d->open_loop_fallback = false;
    d->pid_ok = mock_motor_applied_speed > 0;
    d->cal_valid = true;
}

size_t motor_bemf_cal_log_copy(motor_bemf_cal_step_log_t *out, size_t max)
{
    (void)out;
    (void)max;
    return 0U;
}

void motor_bemf_cal_info(motor_bemf_cal_info_t *info)
{
    if (info != NULL) {
        *info = mock_bemf_cal_info;
    }
}

void motor_bemf_base_info(motor_bemf_base_info_t *info)
{
    if (info != NULL) {
        *info = mock_bemf_base_info;
    }
}

esp_err_t motor_bemf_cal_start(void)
{
    mock_bemf_cal_start_calls++;
    return (esp_err_t)mock_bemf_cal_start_ret;
}

void motor_bemf_cal_default_config(motor_bemf_cal_config_t *cfg)
{
    if (cfg == NULL) return;
    memset(cfg, 0, sizeof(*cfg));
}

esp_err_t motor_bemf_cal_start_ex(const motor_bemf_cal_config_t *cfg)
{
    mock_bemf_cal_start_ex_calls++;
    if (cfg != NULL) mock_bemf_cal_config = *cfg;
    return (esp_err_t)mock_bemf_cal_start_ret;
}

esp_err_t motor_bemf_cal_clear(void)
{
    mock_bemf_cal_clear_calls++;
    return (esp_err_t)mock_bemf_cal_clear_ret;
}

esp_err_t motor_bemf_cal_cancel(void)
{
    ++mock_bemf_cal_cancel_calls;
    if (mock_bemf_cal_cancel_ret == ESP_OK && mock_bemf_cal_info.active) {
        mock_bemf_cal_info.result = MOTOR_BEMF_CAL_CANCELLED;
        mock_bemf_cal_info.reason = MOTOR_BEMF_CAL_ERR_CONTROL;
    }
    return mock_bemf_cal_cancel_ret;
}

void motor_set_bemf_enabled(bool enabled)
{
    ++mock_bemf_set_enabled_calls;
    if (mock_bemf_use_save_calls == 0 || mock_bemf_use_save_ret != ESP_OK) ++mock_bemf_set_before_save;
    mock_bemf_enabled = enabled ? 1 : 0;
}

bool motor_get_bemf_enabled(void)
{
    return mock_bemf_enabled != 0;
}

/* ====================================================================== */
/* auxio                                                                   */
/* ====================================================================== */

int mock_auxio_init_ret = 0;
int mock_auxio_set_enabled_calls = 0;
int mock_auxio_set_effect_calls = 0;
int mock_auxio_config_calls = 0;
uint8_t mock_auxio_last_channel = 0;
uint8_t mock_auxio_last_pwm_on = 0;
uint8_t mock_auxio_last_pwm_off = 0;
int mock_auxio_last_mode = 0;
uint16_t mock_auxio_last_period = 0;
int mock_auxio_last_enabled = -1;

esp_err_t auxio_init(void)
{
    return (esp_err_t)mock_auxio_init_ret;
}

int mock_auxio_enabled_state[AUXIO_CH_COUNT];
esp_err_t auxio_set_enabled(uint8_t channel, bool enabled)
{
    mock_auxio_set_enabled_calls++;
    mock_auxio_last_channel = channel;
    mock_auxio_last_enabled = enabled ? 1 : 0;
    if (channel < AUXIO_CH_COUNT) mock_auxio_enabled_state[channel] = enabled ? 1 : 0;
    return ESP_OK;
}

esp_err_t auxio_get_enabled(uint8_t channel, bool *out_enabled)
{
    if (channel >= AUXIO_CH_COUNT || out_enabled == NULL) return ESP_ERR_INVALID_ARG;
    *out_enabled = mock_auxio_enabled_state[channel] != 0;
    return ESP_OK;
}

esp_err_t auxio_set_effect(uint8_t channel, bool enabled, uint8_t pwm_on, uint8_t pwm_off,
                           auxio_effect_t mode, uint16_t period_ms)
{
    mock_auxio_set_effect_calls++;
    mock_auxio_last_channel = channel;
    mock_auxio_last_enabled = enabled ? 1 : 0;
    mock_auxio_last_pwm_on = pwm_on;
    mock_auxio_last_pwm_off = pwm_off;
    mock_auxio_last_mode = (int)mode;
    mock_auxio_last_period = period_ms;
    return ESP_OK;
}

esp_err_t auxio_config(uint8_t channel, uint8_t pwm_on, uint8_t pwm_off,
                       auxio_effect_t mode, uint16_t period_ms)
{
    mock_auxio_config_calls++;
    mock_auxio_last_channel = channel;
    mock_auxio_last_pwm_on = pwm_on;
    mock_auxio_last_pwm_off = pwm_off;
    mock_auxio_last_mode = (int)mode;
    mock_auxio_last_period = period_ms;
    return ESP_OK;
}

/* ====================================================================== */
/* storage                                                                 */
/* ====================================================================== */

int mock_storage_is_mounted = 1;
int mock_storage_free_ret = 0;
uint64_t mock_storage_free = 1234u;
int64_t mock_storage_get_time_advance_us = 0;
int mock_storage_access_ret;
int mock_storage_maintenance_ret;
int mock_storage_access_leases;
TaskHandle_t mock_storage_maintenance_owner;

esp_err_t storage_access_begin(void)
{
    if (mock_storage_access_ret != ESP_OK) { return mock_storage_access_ret; }
    if (!mock_storage_is_mounted || mock_storage_maintenance_owner != NULL) { return ESP_ERR_INVALID_STATE; }
    ++mock_storage_access_leases;
    return ESP_OK;
}

void storage_access_end(void)
{
    if (mock_storage_access_leases > 0) { --mock_storage_access_leases; }
}

esp_err_t storage_maintenance_begin(void)
{
    if (mock_storage_maintenance_ret != ESP_OK) { return mock_storage_maintenance_ret; }
    if (mock_storage_maintenance_owner != NULL) { return ESP_ERR_INVALID_STATE; }
    mock_storage_maintenance_owner = xTaskGetCurrentTaskHandle();
    return ESP_OK;
}

void storage_maintenance_end(void)
{
    if (mock_storage_maintenance_owner == xTaskGetCurrentTaskHandle()) {
        mock_storage_maintenance_owner = NULL;
    }
}

bool storage_is_quiescent(void)
{
    return mock_storage_access_leases == 0;
}

bool storage_is_mounted(void)
{
    return mock_storage_is_mounted != 0;
}

const char *storage_get_root(void)
{
    return WEB_USERDATA_DIR;
}

esp_err_t storage_get_free_bytes(uint64_t *out_free_bytes)
{
    if (out_free_bytes != NULL) {
        *out_free_bytes = mock_storage_free;
    }
    extern int64_t mock_timer_now_us;
    mock_timer_now_us += mock_storage_get_time_advance_us;
    return (esp_err_t)mock_storage_free_ret;
}

/* ====================================================================== */
/* dcc                                                                     */
/* ====================================================================== */

int mock_dcc_reload_config_calls = 0;
bool mock_dcc_control_enabled;
uint32_t mock_dcc_overruns;
int64_t mock_dcc_last_packet_us;
uint8_t mock_dcc_speed;
uint8_t mock_dcc_step;
uint8_t mock_dcc_mode;
bool mock_dcc_forward;
uint32_t dcc_get_isr_overruns(void) { return mock_dcc_overruns; }
int64_t dcc_last_packet_us(void) { return mock_dcc_last_packet_us; }
void dcc_get_speed_status(uint8_t *speed128, uint8_t *step, bool *forward,
                          uint8_t *mode)
{
    if (speed128) *speed128 = mock_dcc_speed;
    if (step) *step = mock_dcc_step;
    if (forward) *forward = mock_dcc_forward;
    if (mode) *mode = mock_dcc_mode;
}

void dcc_set_control_enabled(bool enabled)
{
    mock_dcc_control_enabled = enabled;
}

void dcc_reload_config(void)
{
    mock_dcc_reload_config_calls++;
}

/* ====================================================================== */
/* reset                                                                   */
/* ====================================================================== */

/* Graph transport tests use the real parser with scripted durable/runtime I/O. */
const unsigned char mock_editor_gzip[] = {0x1f, 0x8b, 0x08};
const sound_editor_asset_t sound_editor_assets[] = {
    {"/sound-editor/blocks.html", "text/html; charset=utf-8", mock_editor_gzip, 3, false},
    {"/sound-editor/assets/editor-ab12.js", "text/javascript; charset=utf-8", mock_editor_gzip, 3, true},
    {"/sound-editor/assets/editor-ab12.css", "text/css; charset=utf-8", mock_editor_gzip, 3, true},
    {"/sound-editor/THIRD_PARTY_NOTICES.txt", "text/plain; charset=utf-8", mock_editor_gzip, 3, false}
};
const size_t sound_editor_asset_count = sizeof(sound_editor_assets) / sizeof(sound_editor_assets[0]);
char mock_graph_json[SG_MAX_JSON + 1];
uint32_t mock_graph_revision;
esp_err_t mock_graph_room_err; /* the test resets it */
esp_err_t mock_graph_list_err;
esp_err_t mock_graph_save_err, mock_graph_read_err, mock_graph_select_err;
esp_err_t mock_graph_assets_err, mock_graph_prepare_err, mock_graph_reference_err;
bool mock_graph_referenced;
unsigned mock_graph_save_calls, mock_graph_select_calls, mock_graph_commit_calls;
char mock_graph_selected_id[64];
bool mock_graph_selected;
uint32_t mock_graph_primed;
sound_graph_status_t mock_graph_status;
bool mock_graph_function_used[29];
const char *mock_graph_function_file;
struct sound_graph_prepared { char id[SG_ID_CAP]; uint32_t revision; };
bool sound_graph_active(void) { return mock_graph_status.active; }
void sound_graph_status_get(sound_graph_status_t *out) { *out = mock_graph_status; }
void sound_graph_deactivate(void) { mock_graph_status.active = false; }
bool sound_graph_function_used(uint8_t fn)
{
    return fn <= 28U && mock_graph_function_used[fn];
}
size_t sound_graph_function_files(uint8_t fn, bool on, char *out, size_t cap)
{
    (void)fn; (void)on;
    if (out == NULL || cap == 0U) return 0U;
    out[0] = '\0';
    if (mock_graph_function_file == NULL || mock_graph_function_file[0] == '\0') return 0U;
    snprintf(out, cap, "%s", mock_graph_function_file);
    return 1U;
}
/* Built-in scheme stand-in used by the legacy-reference mapping fallback. */
static const char mock_default_scheme_json[] =
    "{\"editor\":{\"project\":{\"editor\":{\"outputMapVersion\":1,"
    "\"bindTuples\":[\"0:1:0:1:2:0:0:0:0:0\",\"3:1:2:0:0:0:0:0:0:0\"],"
    "\"auxCfg\":[\"0:80:0\",\"2:100:0\"]}}}}";
const char *default_scheme_blob(size_t *length)
{
    if (length != NULL) { *length = sizeof(mock_default_scheme_json) - 1U; }
    return mock_default_scheme_json;
}
esp_err_t sound_graph_prepare(const sg_graph_t *graph, const char *id, uint32_t revision, sound_graph_prepared_t **out)
{
    (void)graph; *out = NULL;
    if (mock_graph_prepare_err != ESP_OK) return mock_graph_prepare_err;
    *out = malloc(sizeof(**out));
    if (*out == NULL) return ESP_ERR_NO_MEM;
    snprintf((*out)->id, sizeof((*out)->id), "%s", id); (*out)->revision = revision;
    return ESP_OK;
}
void sound_graph_prepared_free(sound_graph_prepared_t *prepared) { free(prepared); }
void sound_graph_commit(sound_graph_prepared_t *prepared)
{
    ++mock_graph_commit_calls; mock_graph_status.active = true;
    snprintf(mock_graph_status.id, sizeof(mock_graph_status.id), "%s", prepared->id);
    mock_graph_status.revision = prepared->revision; free(prepared);
}
void sound_graph_prime_functions(uint32_t levels) { mock_graph_primed = levels; }
esp_err_t sg_store_save(const char *id, uint32_t expected, const char *json, size_t len, uint32_t *revision, sg_diagnostic_t *diag)
{
    ++mock_graph_save_calls;
    if (mock_graph_room_err != ESP_OK) {
        if (diag) {
            memset(diag, 0, sizeof(*diag));
            snprintf(diag->message, sizeof(diag->message), "Too many saved projects; delete one first");
        }
        return mock_graph_room_err;
    }
    if (mock_graph_save_err != ESP_OK) return mock_graph_save_err;
    sg_graph_t *graph = malloc(sizeof(*graph));
    if (graph == NULL) return ESP_ERR_NO_MEM;
    esp_err_t err = sg_parse(json, len, graph, diag);
    if (err == ESP_OK && strcmp(id, graph->id)) err = ESP_ERR_INVALID_ARG;
    free(graph);
    if (err != ESP_OK) return err;
    if (expected != mock_graph_revision) {
        if (diag) {
            memset(diag, 0, sizeof(*diag));
            snprintf(diag->code, sizeof(diag->code), "validation");
            snprintf(diag->message, sizeof(diag->message), "Stale expectedRevision");
        }
        return ESP_ERR_INVALID_STATE;
    }
    memcpy(mock_graph_json, json, len); mock_graph_json[len] = '\0';
    *revision = ++mock_graph_revision; return ESP_OK;
}
esp_err_t sg_store_save_draft(const char *id, uint32_t expected, const char *json, size_t len, uint32_t *revision, sg_diagnostic_t *diag)
{
    ++mock_graph_save_calls;
    if (mock_graph_save_err != ESP_OK) return mock_graph_save_err;
    sg_graph_t *graph = malloc(sizeof(*graph));
    if (graph == NULL) return ESP_ERR_NO_MEM;
    esp_err_t err = sg_parse_draft(json, len, graph, diag);
    if (err == ESP_OK && strcmp(id, graph->id)) err = ESP_ERR_INVALID_ARG;
    free(graph);
    if (err != ESP_OK) return err;
    if (expected != mock_graph_revision) return ESP_ERR_INVALID_STATE;
    memcpy(mock_graph_json, json, len); mock_graph_json[len] = '\0';
    *revision = ++mock_graph_revision; return ESP_OK;
}
esp_err_t sg_store_has_room(const char *id) { (void)id; return mock_graph_room_err; }
esp_err_t sg_store_save_force(const char *id, const char *json, size_t len, uint32_t *revision, sg_diagnostic_t *diag)
{
    return sg_store_save(id, mock_graph_revision, json, len, revision, diag);
}
esp_err_t sg_store_read(const char *id, uint32_t revision, char **out, size_t *len, uint32_t *actual)
{
    (void)id; *out = NULL;
    if (mock_graph_read_err != ESP_OK) return mock_graph_read_err;
    if (!mock_graph_revision || (revision && revision != mock_graph_revision)) return ESP_ERR_NOT_FOUND;
    *len = strlen(mock_graph_json); *out = malloc(*len + 1);
    if (*out == NULL) return ESP_ERR_NO_MEM;
    memcpy(*out, mock_graph_json, *len + 1); *actual = mock_graph_revision; return ESP_OK;
}
esp_err_t sg_store_list(sg_store_descriptor_t *out, size_t capacity, size_t *count)
{
    (void)capacity; *count = 0;
    if (mock_graph_list_err != ESP_OK) return mock_graph_list_err;
    if (!mock_graph_revision) return ESP_OK;
    snprintf(out[0].id, sizeof(out[0].id), "demo");
    snprintf(out[0].name, sizeof(out[0].name), "Demo");
    out[0].revision = mock_graph_revision; *count = 1; return ESP_OK;
}
esp_err_t sg_store_select(const char *id, uint32_t revision)
{
    (void)id; (void)revision; ++mock_graph_select_calls; return mock_graph_select_err;
}
esp_err_t sg_store_selection(char *id, size_t capacity, uint32_t *revision, bool *selected)
{
    if (id == NULL || capacity == 0U || revision == NULL || selected == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(id, capacity, "%s", mock_graph_selected_id);
    *revision = mock_graph_selected ? 3U : 0U;
    *selected = mock_graph_selected;
    return ESP_OK;
}
esp_err_t sg_store_select_legacy(void) { ++mock_graph_select_calls; return mock_graph_select_err; }
int mock_graph_delete_calls;
esp_err_t mock_graph_delete_err;
bool mock_graph_delete_selected;
esp_err_t sg_store_delete(const char *id, bool *was_selected)
{
    (void)id;
    ++mock_graph_delete_calls;
    if (was_selected) *was_selected = mock_graph_delete_selected;
    return mock_graph_delete_err;
}
esp_err_t sg_assets_validate(const sg_graph_t *graph, sg_diagnostic_t *diag)
{
    (void)graph; (void)diag; return mock_graph_assets_err;
}
esp_err_t sg_asset_inspect(const char *file, sg_asset_t *out, sg_diagnostic_t *diag)
{
    (void)diag;
    if (mock_graph_assets_err != ESP_OK) return mock_graph_assets_err;
    memset(out, 0, sizeof(*out)); snprintf(out->file, sizeof(out->file), "%s", file);
    snprintf(out->crc32, sizeof(out->crc32), "1234abcd");
    out->size = 48; out->sampleRate = 22050; out->channels = 1; out->bits = 16; out->durationMs = 1;
    return ESP_OK;
}
esp_err_t sg_store_file_referenced(const char *file, bool *referenced)
{
    (void)file; *referenced = mock_graph_reference_err != ESP_OK || mock_graph_referenced;
    return mock_graph_reference_err;
}
esp_err_t sg_store_file_referenced_except(const char *except_id, const char *file, bool *referenced)
{
    (void)except_id;
    return sg_store_file_referenced(file, referenced);
}
/* Restore every mock flag/injector to its neutral default and clear the
 * web.c module state so each Unity test starts from a known baseline. */
void mock_web_reset(void)
{
    mock_graph_json[0] = '\0'; mock_graph_revision = 0; mock_graph_list_err = ESP_OK;
    mock_graph_save_err = mock_graph_read_err = mock_graph_select_err = ESP_OK;
    mock_graph_delete_calls = 0;
    mock_graph_delete_err = ESP_OK;
    mock_graph_delete_selected = false;
    mock_graph_assets_err = mock_graph_prepare_err = mock_graph_reference_err = ESP_OK;
    mock_graph_referenced = false;
    mock_graph_save_calls = mock_graph_select_calls = mock_graph_commit_calls = 0;
    mock_graph_selected_id[0] = '\0';
    mock_graph_selected = false;
    mock_graph_primed = 0; memset(&mock_graph_status, 0, sizeof(mock_graph_status));
    memset(mock_graph_function_used, 0, sizeof(mock_graph_function_used));
    mock_graph_function_file = NULL;
    mock_motor_applied_speed = 0;
    mock_httpd_reset();
    mock_alloc_fail_at = -1;
    mock_alloc_calls = 0;
    mock_fsync_ret = 0;
    mock_ota_fwrite_fail = 0;
    mock_ota_fflush_fail = 0;
    mock_ota_fclose_fail = 0;
    snprintf(mock_ota_project_name, sizeof(mock_ota_project_name), "%s",
             "soft_decoder_v3");
    mock_queue_send_fail = 0;
    mock_queue_send_fail_after = -1;
    mock_queue_send_calls = 0;
    mock_ota_write_err = 0;
    mock_ota_write_fail_after = -1;
    mock_ota_write_calls = 0;
    mock_ota_begin_err = 0;
    mock_ota_end_err = 0;
    mock_ota_set_boot_err = 0;
    mock_ota_partition_absent = 0;
    mock_ota_bytes = 0;
    mock_ota_next_size = 4u * 1024u * 1024u;
    mock_esp_restart_calls = 0;

    mock_httpd_start_err = 0;
    mock_httpd_register_err = 0;
    mock_httpd_start_calls = 0;
    mock_httpd_register_calls = 0;
    mock_httpd_err_register_calls = 0;
    mock_httpd_async_begin_err = mock_httpd_async_live = 0;
    mock_httpd_async_complete_calls = mock_httpd_trigger_close_calls = 0;
    mock_httpd_shutdown_calls = mock_httpd_last_closed_fd = 0;
    mock_sound_inhibit_ret = 0;
    mock_sound_inhibited = false;
    mock_audio_inhibit_ret = 0;
    mock_audio_inhibited = false;
    mock_audio_quiescent = true;
    memset(mock_audio_owned_busy, 0, sizeof(mock_audio_owned_busy));
    memset(mock_audio_owned_state, 0, sizeof(mock_audio_owned_state));
    memset(mock_audio_owned_generation, 0, sizeof(mock_audio_owned_generation));
    mock_motor_inhibit_reasons = 0;
    mock_storage_access_ret = mock_storage_maintenance_ret = mock_storage_access_leases = 0;
    mock_storage_maintenance_owner = NULL;
    mock_dcc_control_enabled = false;
    mock_dcc_overruns = 0;
    mock_dcc_last_packet_us = 0;
    mock_dcc_speed = 0;
    mock_dcc_step = 0;
    mock_dcc_mode = 0;
    mock_dcc_forward = true;
    mock_route_count = 0;
    memset(&mock_httpd_last_cfg, 0, sizeof(mock_httpd_last_cfg));
    memset(mock_routes, 0, sizeof(mock_routes));
    mock_err_handler = NULL;

    mock_netif_init_ret = 0;
    mock_ap_netif_null = 0;
    mock_sta_netif_null = 0;
    mock_netif_get_ip_ret = 0;
    memset(&mock_netif_actual_ip, 0, sizeof(mock_netif_actual_ip));
    mock_netif_set_ip_calls = 0;
    mock_netif_dhcps_stop_calls = 0;
    mock_netif_dhcps_start_calls = 0;
    mock_netif_set_dns_calls = 0;
    mock_event_loop_ret = 0;

    mock_wifi_init_ret = 0;
    mock_wifi_init_calls = 0;
    mock_wifi_mode_sta_ret = 0;
    mock_wifi_mode_ap_ret = 0;
    mock_wifi_last_mode = -1;
    mock_wifi_set_config_ret = 0;
    mock_wifi_start_first_ret = 0;
    mock_wifi_start_calls = 0;
    mock_wifi_stop_calls = 0;
    mock_wifi_set_storage_calls = 0;
    mock_wifi_set_bandwidth_calls = 0;
    mock_wifi_set_ps_calls = 0;
    mock_wifi_set_max_tx_power_calls = 0;
    mock_wifi_last_tx_power = 0;
    mock_wifi_set_max_tx_power_ret = 0;
    mock_wifi_set_inactive_time_calls = 0;
    mock_wifi_inactive_time_sec = 0;
    mock_wifi_set_inactive_time_ret = 0;
    mock_wifi_connect_calls = 0;
    mock_wifi_connect_ret = 0;
    mock_wifi_disconnect_calls = 0;
    mock_wifi_disconnect_ret = 0;
    mock_wifi_sta_get_ap_info_ret = 0;
    memset(&mock_sta_ap_info, 0, sizeof(mock_sta_ap_info));

    mock_scan_start_ret = 0;
    mock_scan_num_ret = 0;
    mock_scan_num = 0;
    mock_scan_records_ret = 0;
    mock_scan_records_n = 0;
    memset(mock_scan_records, 0, sizeof(mock_scan_records));
    mock_clear_ap_list_calls = 0;

    mock_socket_ret = 5;
    mock_bind_ret = 0;
    mock_socket_close_calls = 0;
    mock_sendto_calls = 0;
    mock_sendto_last_len = 0;
    mock_recv_script_n = 0;
    mock_recv_script_i = 0;
    memset(mock_recv_script_len, 0, sizeof(mock_recv_script_len));
    memset(mock_recv_script_buf, 0, sizeof(mock_recv_script_buf));

    memset(&mock_settings_cfg, 0, sizeof(mock_settings_cfg));
    mock_settings_cfg.wifi_mode = 1;
    mock_settings_load_ret = 0;
    mock_settings_load_calls = 0;
    mock_settings_save_ret = 0;
    mock_settings_save_calls = 0;
    mock_settings_save_deferred_calls = 0;

    memset(mock_cv, 0, sizeof(mock_cv));
    mock_cv[7] = 7;
    mock_cv[29] = 0x02;
    mock_cv_read_ret = 0;
    mock_cv_write_ret = 0;
    mock_cv_commit_ret = 0;
    mock_cv_write_calls = 0;
    mock_cv_commit_calls = 0;
    mock_cv_commit_deferred_calls = 0;
    mock_cv_last_index = 0;
    mock_cv_last_value = 0;

    memset(mock_tracks, 0, sizeof(mock_tracks));
    memset(mock_saved_tracks, 0, sizeof(mock_saved_tracks));
    mock_tracks_count = 0;
    mock_tracks_load_ret = 0;
    mock_tracks_save_ret = 0;
    mock_tracks_load_calls = 0;
    mock_tracks_save_calls = 0;
    mock_saved_tracks_count = 0;

    memset(mock_cats, 0, sizeof(mock_cats));
    memset(mock_saved_cats, 0, sizeof(mock_saved_cats));
    mock_cats_count = 0;
    mock_cats_load_ret = 0;
    mock_cats_save_ret = 0;
    mock_cats_save_calls = 0;
    mock_saved_cats_count = 0;

    memset(mock_map, 0, sizeof(mock_map));
    memset(mock_saved_map, 0, sizeof(mock_saved_map));
    mock_map_count = 0;
    mock_map_load_ret = 0;
    mock_map_save_ret = 0;
    mock_map_save_calls = 0;

    memset(mock_binds, 0, sizeof(mock_binds));
    mock_binds_count = 0;
    mock_bind_load_ret = ESP_ERR_NOT_FOUND;
    mock_bind_save_ret = 0;
    mock_bind_save_calls = 0;

    memset(mock_aux, 0, sizeof(mock_aux));
    memset(mock_saved_aux, 0, sizeof(mock_saved_aux));
    for (int i = 0; i < SETTINGS_AUX_COUNT; ++i) {
        mock_aux[i].level = 100;
        mock_aux[i].effect = 0;
    }
    mock_aux_count = SETTINGS_AUX_COUNT;
    mock_aux_load_ret = 0;
    mock_aux_save_ret = 0;
    mock_aux_save_calls = 0;

    mock_bemf_use_save_ret = 0;
    mock_bemf_use_save_calls = 0;
    mock_bemf_use_saved_value = -1;
    mock_factory_reset_ret = 0;
    mock_factory_reset_calls = 0;

    mock_sound_scheme_enabled = 0;
    mock_sound_function_calls = 0;
    mock_sound_last_fn = 0;
    mock_sound_last_state = false;
    mock_sound_stop_all_calls = 0;
    mock_sound_logic_calls = 0;
    mock_sound_logic_mute = false;
    mock_sound_logic_drive_hold = false;
    mock_sound_logic_coast = false;
    mock_sound_logic_dynamic_brake = false;
    mock_sound_logic_notch = 0;

    mock_audio_is_playing = 0;
    mock_audio_validate_ret = 0;
    mock_audio_voice_play_ret = 0;
    mock_audio_voice_play_calls = 0;
    mock_audio_voice_stop_calls = 0;
    mock_audio_stop_calls = 0;
    mock_audio_set_volume_calls = 0;
    mock_audio_last_volume = 0;
    mock_audio_last_voice = 0;
    mock_audio_last_path[0] = '\0';

    mock_motor_speed = 0;
    mock_motor_forward = true;
    mock_motor_set_speed_calls = 0;
    mock_motor_set_speed_value = 0;
    mock_motor_set_speed_fwd = true;
    mock_motor_test_active = false;
    mock_motor_test_duty = 0;
    mock_motor_test_forward = true;
    mock_motor_test_left_ms = 0;
    mock_motor_test_calls = 0;
    mock_motor_test_ret = ESP_OK;
    memset(&mock_bemf_cal_info, 0, sizeof(mock_bemf_cal_info));
    memset(&mock_bemf_base_info, 0, sizeof(mock_bemf_base_info));
    mock_bemf_enabled = 1;
    mock_bemf_cal_start_ret = 0;
    mock_bemf_cal_clear_ret = 0;
    mock_bemf_cal_start_calls = 0;
    mock_bemf_cal_clear_calls = 0;
    mock_bemf_cal_cancel_ret = ESP_OK;
    mock_bemf_cal_cancel_calls = 0;
    mock_bemf_set_enabled_calls = 0;
    mock_bemf_set_before_save = 0;

    mock_auxio_init_ret = 0;
    mock_auxio_set_enabled_calls = 0;
    mock_auxio_set_effect_calls = 0;
    mock_auxio_config_calls = 0;
    memset(mock_auxio_enabled_state, 0, sizeof(mock_auxio_enabled_state));
    mock_auxio_last_channel = 0;
    mock_auxio_last_pwm_on = 0;
    mock_auxio_last_pwm_off = 0;
    mock_auxio_last_mode = 0;
    mock_auxio_last_period = 0;
    mock_auxio_last_enabled = -1;

    mock_storage_is_mounted = 1;
    mock_storage_free_ret = 0;
    mock_storage_free = 1234u;
    mock_storage_get_time_advance_us = 0;

    mock_dcc_reload_config_calls = 0;

    /* web.c module state. */
    memset(&s_cfg, 0, sizeof(s_cfg));
    memset(s_fn, 0, sizeof(s_fn));
    memset(s_track_cat, 0, sizeof(s_track_cat));
    memset(s_func_map, 0, sizeof(s_func_map));
    memset(s_aux_cfg, 0, sizeof(s_aux_cfg));
    memset(s_func_last_mask, 0, sizeof(s_func_last_mask));
    memset(s_func_tracks, 0, sizeof(s_func_tracks));
    s_track_cat_loaded = false;
    s_motion_initialized = false;
    s_motion_forward = true;
    s_motion_speed = 0;
    s_wifi_started = false;
    s_server = NULL;
    s_progress_server = NULL;
    s_ap_ip[0] = '\0';
    memset(s_ap_ip_bytes, 0, sizeof(s_ap_ip_bytes));
    s_ap_sta_count = 0;
    s_ap_started_us = 0;
    s_last_client_us = 0;
    s_up_total = 0;
    s_up_received = 0;
    s_up_active = false;
    s_up_slot = 0;
    s_autooff_iter_cap = 0;
    s_dns_iter_cap = 0;
    s_pipe_iter_cap = 0;
    s_pipe_write_err_inject = false;
    s_evlog_head = 0;
    s_evlog_seq = 0;
    memset(s_evlog, 0, sizeof(s_evlog));
    /* Logger/function mutexes are created by web_init(); give the handlers a
     * usable lock by default (the NULL path is exercised explicitly). */
    s_evlog_mutex = (SemaphoreHandle_t)1;
    s_func_mutex = (SemaphoreHandle_t)1;
}

esp_err_t motor_bemf_wave_capture(uint16_t step_us, uint16_t duration_ms,
                                  motor_bemf_wave_point_t *points,
                                  uint16_t max_points, uint16_t *out_count,
                                  uint32_t *duty, bool *forward)
{
    (void)step_us;
    (void)duration_ms;
    (void)points;
    (void)max_points;
    if (out_count != NULL) *out_count = 0U;
    if (duty != NULL) *duty = 0U;
    if (forward != NULL) *forward = false;
    return ESP_OK;
}

esp_err_t httpd_query_key_value(const char *query, const char *key, char *val,
                                size_t val_size)
{
    (void)query;
    (void)key;
    (void)val;
    (void)val_size;
    return ESP_ERR_NOT_FOUND;
}
