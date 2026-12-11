/*
 * HTTP(S) for scripts on ESP-IDF: the requests of c/fshttp.c (http_request / http_done of
 * flowscript/boards/esp32_devkit.fsh), done one at a time by a worker task with
 * esp_http_client.  https is checked against ESP-IDF's certificate bundle; redirects are
 * followed; a body larger than CONFIG_FLOWSCRIPT_HTTP_BODY_MAX is refused (-6).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_tls.h"

#include "fshttp.h"
#include "fshttp_esp.h"
#include "fswifi_esp.h"

static fshttp http;
static SemaphoreHandle_t mutex;
static QueueHandle_t jobs;

static void lock(int on, void *u)
{
    (void)u;
    if (on)
        xSemaphoreTake(mutex, portMAX_DELAY);
    else
        xSemaphoreGive(mutex);
}

static int online(void *u)
{
    (void)u;
    return fswifi_esp_online();
}

/* the answer as it comes */
typedef struct {
    char *body;
    size_t n, cap;
    int too_big, no_mem, json;
} answer;

static esp_err_t on_event(esp_http_client_event_t *e)
{
    answer *a = e->user_data;
    switch (e->event_id) {
    case HTTP_EVENT_HEADERS_SENT:   /* a request (again after a redirect): a new answer */
        a->n = 0;
        a->too_big = a->json = 0;
        break;
    case HTTP_EVENT_ON_HEADER:
        if (!strcasecmp(e->header_key, "Content-Type"))
            a->json = fshttp_is_json(e->header_value);
        break;
    case HTTP_EVENT_ON_DATA:
        if (a->too_big || a->no_mem)
            break;
        if (a->n + (size_t)e->data_len > CONFIG_FLOWSCRIPT_HTTP_BODY_MAX) {
            a->too_big = 1;
            break;
        }
        if (a->n + (size_t)e->data_len > a->cap) {
            size_t cap = a->cap ? a->cap : 1024;
            char *p;
            while (cap < a->n + (size_t)e->data_len)
                cap *= 2;
            if (cap > CONFIG_FLOWSCRIPT_HTTP_BODY_MAX)
                cap = CONFIG_FLOWSCRIPT_HTTP_BODY_MAX;
            if (!(p = realloc(a->body, cap))) {
                a->no_mem = 1;
                break;
            }
            a->body = p;
            a->cap = cap;
        }
        memcpy(a->body + a->n, e->data, (size_t)e->data_len);
        a->n += (size_t)e->data_len;
        break;
    default:
        break;
    }
    return ESP_OK;
}

static esp_http_client_method_t method_of(const char *m)
{
    if (!strcmp(m, "POST"))
        return HTTP_METHOD_POST;
    if (!strcmp(m, "PUT"))
        return HTTP_METHOD_PUT;
    if (!strcmp(m, "PATCH"))
        return HTTP_METHOD_PATCH;
    if (!strcmp(m, "DELETE"))
        return HTTP_METHOD_DELETE;
    if (!strcmp(m, "HEAD"))
        return HTTP_METHOD_HEAD;
    return HTTP_METHOD_GET;
}

/* why esp_http_client_perform failed, as a status of fshttp.h */
static int failure(esp_http_client_handle_t c, esp_err_t err)
{
    int tls_code = 0, tls_flags = 0;
    esp_err_t tls = esp_http_client_get_and_clear_last_tls_error(c, &tls_code, &tls_flags);
    if (err == ESP_ERR_NO_MEM || tls == ESP_ERR_NO_MEM)
        return FSHTTP_EMEM;
    if (err == ESP_ERR_HTTP_EAGAIN || tls == ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT)
        return FSHTTP_ETIMEOUT;
    if (tls == ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME || tls == ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST ||
        tls == ESP_ERR_ESP_TLS_CANNOT_CREATE_SOCKET)
        return FSHTTP_ECONNECT;
    if (tls != ESP_OK || tls_flags)
        return FSHTTP_ETLS;         /* the handshake or the certificate */
    return FSHTTP_ECONNECT;
}

static void perform(const fshttp_req *r)
{
    esp_http_client_config_t cfg = {
        .url = r->url,
        .method = method_of(r->method),
        .timeout_ms = CONFIG_FLOWSCRIPT_HTTP_TIMEOUT_MS,
        .event_handler = on_event,
        .buffer_size = 1024,
        .buffer_size_tx = 2048,     /* the request line and headers (a long token) */
        .max_redirection_count = 5,
        .keep_alive_enable = false,
    };
    answer a = {0};
    esp_http_client_handle_t c;
    esp_err_t err;
    int status, has_type = 0;
    char *h = NULL;
    cfg.user_data = &a;
    if (!strncmp(r->url, "https://", 8))
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    if (!(c = esp_http_client_init(&cfg))) {
        fshttp_answer(&http, r->id, FSHTTP_EARG, 0, NULL, 0);      /* (a URL it can't take) */
        return;
    }
    if (r->headers[0] && !(h = strdup(r->headers))) {
        esp_http_client_cleanup(c);
        fshttp_answer(&http, r->id, FSHTTP_EMEM, 0, NULL, 0);
        return;
    }
    for (char *line = h; line && *line;) {     /* "Name: value\n" lines */
        char *end = strchr(line, '\n'), *colon = strstr(line, ": ");
        *end = 0;
        *colon = 0;
        esp_http_client_set_header(c, line, colon + 2);
        has_type |= !strcasecmp(line, "Content-Type");
        line = end + 1;
    }
    if (r->body) {
        if (!has_type)
            esp_http_client_set_header(c, "Content-Type", r->content_type);
        esp_http_client_set_post_field(c, r->body, (int)r->body_len);
    }
    err = esp_http_client_perform(c);
    if (err != ESP_OK)
        status = failure(c, err);
    else if (a.no_mem)
        status = FSHTTP_EMEM;
    else if (a.too_big)
        status = FSHTTP_ETOOBIG;
    else
        status = esp_http_client_get_status_code(c);
    esp_http_client_cleanup(c);
    if (h) {
        memset(h, 0, strlen(r->headers));  /* (secrets) */
        free(h);
    }
    fshttp_answer(&http, r->id, status, a.json, status > 0 ? a.body : NULL, status > 0 ? a.n : 0);
    free(a.body);
}

static void worker(void *arg)
{
    const fshttp_req *r;
    (void)arg;
    for (;;)
        if (xQueueReceive(jobs, &r, portMAX_DELAY) == pdTRUE)
            perform(r);
}

static int start(fshttp *h, const fshttp_req *r, void *u)
{
    (void)h; (void)u;
    return xQueueSend(jobs, &r, 0) == pdTRUE ? 0 : FSHTTP_EMEM;
}

static const fshttp_port port = {start, online, lock, NULL};

void fshttp_esp_init(fsdev *dev)
{
    mutex = xSemaphoreCreateMutex();
    jobs = xQueueCreate(1, sizeof(const fshttp_req *));
    fshttp_init(&http, &port, dev);
    if (!mutex || !jobs || xTaskCreate(worker, "fs_http", 8192, NULL, 4, NULL) != pdPASS)
        printf("#FN http-error no memory for the HTTP task\n");
}

void fshttp_esp_bind(fs_vm *vm) { fshttp_bind(&http, vm); }
void fshttp_esp_reset(void) { fshttp_reset(&http); }
void fshttp_esp_poll(void) { fshttp_poll(&http); }
