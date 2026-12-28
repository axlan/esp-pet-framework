#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_core_dump.h"
#include "esp_flash.h"
#include "esp_log.h"
#include "pet_priv.h"

static const char *TAG = "pet_http";
static httpd_handle_t s_server;

void *pet_http_server(void) { return s_server; }

static esp_err_t send_json(httpd_req_t *req, const char *status, cJSON *json)
{
    char *text = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (!text) return httpd_resp_send_500(req);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, text);
    free(text);
    return err;
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *message)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", false);
    cJSON_AddStringToObject(o, "error", message);
    return send_json(req, status, o);
}

static const char *status_for(esp_err_t err)
{
    switch (err) {
        case ESP_OK: return "200 OK";
        case ESP_ERR_NOT_FOUND: return "404 Not Found";
        case ESP_ERR_INVALID_ARG: return "400 Bad Request";
        case ESP_ERR_INVALID_STATE: return "409 Conflict";
        case ESP_ERR_NOT_SUPPORTED: return "501 Not Implemented";
        default: return "500 Internal Server Error";
    }
}

// There is no login, but a web page on another site must not be able to drive
// the device through a visitor's browser. Browsers only send a custom header
// across origins after a preflight, which this server never approves.
static bool write_allowed(httpd_req_t *req)
{
    if (httpd_req_get_hdr_value_len(req, "X-Pet") > 0) return true;
    send_error(req, "403 Forbidden", "missing X-Pet header");
    return false;
}

// NULL after having replied. An empty body reads as {}.
static cJSON *read_json(httpd_req_t *req)
{
    if (req->content_len > CONFIG_PET_HTTP_MAX_BODY) {
        send_error(req, "413 Content Too Large", "body too large");
        return NULL;
    }
    if (!req->content_len) return cJSON_CreateObject();
    char *buf = malloc(req->content_len + 1);
    if (!buf) {
        httpd_resp_send_500(req);
        return NULL;
    }
    size_t got = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, buf + got, req->content_len - got);
        if (n <= 0) {
            free(buf);
            send_error(req, "408 Request Timeout", "incomplete body");
            return NULL;
        }
        got += n;
    }
    buf[got] = 0;
    cJSON *json = pet_parse_json(buf, got);
    free(buf);
    if (!cJSON_IsObject(json)) {
        cJSON_Delete(json);
        send_error(req, "400 Bad Request", "expected a JSON object");
        return NULL;
    }
    return json;
}

static esp_err_t get_page(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, pet_page_start, pet_page_end - pet_page_start - 1);
}

static esp_err_t get_info(httpd_req_t *req)
{
    cJSON *o = cJSON_CreateObject();
    pet_info_json(o);
    return send_json(req, "200 OK", o);
}

static esp_err_t get_schema(httpd_req_t *req)
{
    cJSON *o = cJSON_CreateObject();
    pet_config_schema(cJSON_AddArrayToObject(o, "settings"));
    pet_cmd_schema(cJSON_AddArrayToObject(o, "commands"));
    return send_json(req, "200 OK", o);
}

static esp_err_t get_config(httpd_req_t *req)
{
    cJSON *o = cJSON_CreateObject();
    pet_config_values(o);
    return send_json(req, "200 OK", o);
}

static esp_err_t patch_config(httpd_req_t *req)
{
    if (!write_allowed(req)) return ESP_OK;
    cJSON *body = read_json(req);
    if (!body) return ESP_OK;
    char msg[96];
    esp_err_t err = pet_config_patch(body, msg, sizeof(msg));
    cJSON_Delete(body);
    return err == ESP_OK ? get_config(req) : send_error(req, status_for(err), msg);
}

static esp_err_t post_cmd(httpd_req_t *req)
{
    if (!write_allowed(req)) return ESP_OK;
    char name[33];
    const char *start = req->uri + strlen("/api/pet/cmd/");
    size_t len = strcspn(start, "?");
    if (!len || len >= sizeof(name)) return send_error(req, "404 Not Found", "unknown command");
    memcpy(name, start, len);
    name[len] = 0;

    cJSON *args = read_json(req);
    if (!args) return ESP_OK;
    cJSON *reply = cJSON_CreateObject(), *result = cJSON_CreateObject();
    char msg[96];
    esp_err_t err = pet_cmd_run(name, args, result, msg, sizeof(msg));
    cJSON_Delete(args);
    if (err != ESP_OK) {
        cJSON_Delete(reply);
        cJSON_Delete(result);
        return send_error(req, status_for(err), msg);
    }
    cJSON_AddBoolToObject(reply, "ok", true);
    cJSON_AddItemToObject(reply, "result", result);
    return send_json(req, "200 OK", reply);
}

static esp_err_t post_ota(httpd_req_t *req)
{
    if (!write_allowed(req)) return ESP_OK;
    char msg[96] = "", sha[65] = "", force[4] = "";
    httpd_req_get_hdr_value_str(req, "X-Pet-Sha256", sha, sizeof(sha));
    httpd_req_get_hdr_value_str(req, "X-Pet-Force", force, sizeof(force));

    pet_ota_writer_t *w = NULL;
    esp_err_t err = pet_ota_open(&w, req->content_len, force[0] == '1', msg, sizeof(msg));
    char *buf = err == ESP_OK ? malloc(4096) : NULL;
    if (err == ESP_OK && !buf) err = ESP_ERR_NO_MEM;

    size_t left = req->content_len;
    int stalls = 0;
    while (err == ESP_OK && left) {
        int n = httpd_req_recv(req, buf, left < 4096 ? left : 4096);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++stalls < 6) continue;
        if (n <= 0) {
            snprintf(msg, sizeof(msg), "upload interrupted");
            err = ESP_FAIL;
            break;
        }
        stalls = 0;
        left -= n;
        err = pet_ota_write(w, buf, n, msg, sizeof(msg));
    }
    free(buf);
    if (err == ESP_OK) err = pet_ota_finish(w, sha[0] ? sha : NULL, msg, sizeof(msg));
    else pet_ota_abort(w);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA: %s", msg);
        // Answering while the client still sends resets the connection, and the
        // client never sees the reason. So read the rest first, within limits.
        char skip[512];
        for (size_t max = 4 * 1024 * 1024; left && max >= sizeof(skip); max -= sizeof(skip)) {
            int n = httpd_req_recv(req, skip, left < sizeof(skip) ? left : sizeof(skip));
            if (n <= 0) break;
            left -= n;
        }
        esp_err_t sent = send_error(req, status_for(err), msg[0] ? msg : esp_err_to_name(err));
        return left ? ESP_FAIL : sent;  // ESP_FAIL closes the connection
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    esp_err_t sent = send_json(req, "200 OK", o);
    pet_restart(1000);
    return sent;
}

static esp_err_t get_coredump(httpd_req_t *req)
{
    size_t addr, size;
    if (esp_core_dump_image_get(&addr, &size) != ESP_OK) {
        return send_error(req, "404 Not Found", "no core dump");
    }
    char *buf = malloc(1024);
    if (!buf) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/octet-stream");
    esp_err_t err = ESP_OK;
    for (size_t off = 0; off < size && err == ESP_OK; off += 1024) {
        size_t n = size - off < 1024 ? size - off : 1024;
        err = esp_flash_read(NULL, buf, addr + off, n);
        if (err == ESP_OK) err = httpd_resp_send_chunk(req, buf, n);
    }
    free(buf);
    return err == ESP_OK ? httpd_resp_send_chunk(req, NULL, 0) : ESP_FAIL;
}

#if CONFIG_PET_LOG
// ?after=<boot id>-<position> continues where an earlier reply ended.
static bool continues(httpd_req_t *req, uint32_t *position)
{
    char query[48], after[24];
    unsigned boot, at;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "after", after, sizeof(after)) != ESP_OK ||
        sscanf(after, "%8x-%u", &boot, &at) != 2 || boot != pet_boot_id()) {
        return false;
    }
    *position = at;
    return true;
}

// Without a query, everything kept. The X-Pet-Cursor of the reply goes into the next one.
static esp_err_t get_log(httpd_req_t *req)
{
    char cursor[24], lost_text[12];
    uint32_t pos = 0, lost;
    bool more = continues(req, &pos);
    char *text = malloc(pet_log_size());
    if (!text) return httpd_resp_send_500(req);
    size_t len = pet_log_read(&pos, text, &lost);
    snprintf(cursor, sizeof(cursor), "%08x-%u", (unsigned)pet_boot_id(), (unsigned)pos);
    snprintf(lost_text, sizeof(lost_text), "%u", more ? (unsigned)lost : 0);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Pet-Cursor", cursor);
    httpd_resp_set_hdr(req, "X-Pet-Lost", lost_text);
    esp_err_t err = httpd_resp_send(req, text, len);
    free(text);
    return err;
}
#endif

#if CONFIG_PET_TRACE
static esp_err_t get_trace(httpd_req_t *req)
{
    enum { ROOM = CONFIG_PET_TRACE_SIZE < 4096 ? CONFIG_PET_TRACE_SIZE : 4096 };  // the rest with the next request
    uint32_t from = 0;
    bool more = continues(req, &from);
    pet_trace_part_t *part = malloc(sizeof(*part) + ROOM);
    if (!part) return httpd_resp_send_500(req);
    size_t len = pet_trace_read(more, from, part, ROOM);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, (const char *)part, len);
    free(part);
    return err;
}
#endif

// Leads to the page. On the setup network everything does: a phone asks for some
// address of its maker's, and opens the page when it is sent elsewhere.
static esp_err_t not_found(httpd_req_t *req, httpd_err_code_t error)
{
    char url[40];
    bool lost = pet_net_setup_url(httpd_req_to_sockfd(req), url, sizeof(url));
    if (!lost && !strcmp(req->uri, "/")) {
        strcpy(url, "/pet");
        lost = true;
    }
    if (!lost || req->method != HTTP_GET) return send_error(req, "404 Not Found", "not found");
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", url);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, NULL, 0);
}

esp_err_t pet_http_start(void)
{
    static const httpd_uri_t routes[] = {
        {.uri = "/pet", .method = HTTP_GET, .handler = get_page},
        {.uri = "/api/pet/info", .method = HTTP_GET, .handler = get_info},
        {.uri = "/api/pet/schema", .method = HTTP_GET, .handler = get_schema},
        {.uri = "/api/pet/config", .method = HTTP_GET, .handler = get_config},
        {.uri = "/api/pet/config", .method = HTTP_PATCH, .handler = patch_config},
        {.uri = "/api/pet/coredump", .method = HTTP_GET, .handler = get_coredump},
#if CONFIG_PET_LOG
        {.uri = "/api/pet/log", .method = HTTP_GET, .handler = get_log},
#endif
#if CONFIG_PET_TRACE
        {.uri = "/api/pet/trace", .method = HTTP_GET, .handler = get_trace},
#endif
        {.uri = "/api/pet/cmd/*", .method = HTTP_POST, .handler = post_cmd},
        {.uri = "/api/pet/ota", .method = HTTP_POST, .handler = post_ota},
    };
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.stack_size = CONFIG_PET_HTTP_STACK;
    c.uri_match_fn = httpd_uri_match_wildcard;
    c.max_uri_handlers = sizeof(routes) / sizeof(routes[0]) + CONFIG_PET_HTTP_APP_ROUTES;
    c.max_open_sockets = 5;
    c.lru_purge_enable = true;
    ESP_RETURN_ON_ERROR(httpd_start(&s_server, &c), TAG, "start");

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server, &routes[i]), TAG, "%s", routes[i].uri);
    }
    return httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, not_found);
}
