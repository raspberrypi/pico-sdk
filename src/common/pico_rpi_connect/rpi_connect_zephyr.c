/*
 * Copyright (c) 2026 Igalia S.L.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "pico/rpi_connect.h"
#include "pico/rpi_connect/internal/connect_crypto.h"

#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(rpi_connect, RPI_CONNECT_LOG_LEVEL);

#include <zephyr/posix/sys/socket.h>
#include <zephyr/posix/unistd.h>
#include <zephyr/net/socket.h>
#include <zephyr/posix/netdb.h>
#include <zephyr/net/tls_credentials.h>

#include <zephyr/net/http/client.h>
#include <zephyr/data/json.h>
#include <psa/crypto.h>
#include <mbedtls/pk.h>

/* Structure definition for the opaque event context type */
struct RPI_CONNECT_EVENT_CONTEXT {
    int socket;
    /* Bearer token for authentication */
    char *token;
    /* Callback function for event processing */
    rpi_connect_event_callback_t callback;
    /* User argument for callback */
    void *callback_arg;
};

struct rpi_connect_download_context {
    rpi_connect_download_callback_t callback;
    rpi_connect_download_error_callback_t error_callback;
    void *callback_arg;
    char *hostname;
    int completed;
    size_t content_len;
};

static const char *g_rpi_connect_api_host = "api.connect.raspberrypi.com";
static const char * const g_rpi_connect_event_host = "ws.connect.raspberrypi.com";
static uint32_t g_rpi_connect_http_timeout = RPI_CONNECT_HTTP_TIMEOUT_MIN;
static const char *g_rpi_connect_serial_number = NULL;
static int64_t g_epoch_offset_us;

const char *rpi_connect_api_host(void) {
    return g_rpi_connect_api_host;
}

const char *rpi_connect_event_host(void) {
    return g_rpi_connect_event_host;
}

void rpi_connect_set_serial_number(const char *serial_number) {
    g_rpi_connect_serial_number = serial_number;
}

const char *rpi_connect_serial_number(void) {
    return g_rpi_connect_serial_number;
}

/*******************************************
 * HTTP requests, connection and misc utils
 *******************************************/

#define CA_CERTIFICATE_TAG 1

#define HTTPS_PORT "443"
#define HTTP_USER_AGENT_HEADER "User-Agent: rpi-connect/2.0"

#define MAX_HTTP_RELOCS 2

#define SIGN_HDR_BUF_LEN  148
#define HEADER_BUF_LEN    512
#define URL_BUF_LEN       256

#define SHA256_SIZE       32
#define HMAC_MD_SIZE      64
#define MAX_EXTRA_HEADERS 10
#define BASE_HTTP_HEADERS  5
#define MAX_HTTP_HEADERS  (BASE_HTTP_HEADERS + MAX_EXTRA_HEADERS)

/* HTTP receive buffer */
#define HTTP_RECV_BUF_LEN 2048
uint8_t recv_buf[HTTP_RECV_BUF_LEN];

/* HTTP response buffer */
#define RESPONSE_BUF_LEN 2048
uint8_t response_buf[RESPONSE_BUF_LEN];

/*
 * HTTP response info.
 *
 * Saves the data from an HTTP response (in the programmed response
 * callback) for processing after a http_client_req() call.
 */
struct response {
    /* Data received */
    uint8_t *buf;
    /* Size of the received data*/
    size_t size;
    /* HTTP response status code */
    uint16_t http_status_code;
};

/*
 * HTTP request context
 */
struct request_ctx {
    /* HTTP response info */
    struct response *response;
    /* Download context. NULL if not used */
    rpi_connect_download_context_t *dl_ctx;
    /* Event context. NULL if not used */
    rpi_connect_event_context_t *evt_ctx;
};

/*
 * Parameters for http_do_request()
 */
struct request_params {
    /* Hostname */
    const char *host;
    /* URL path */
    const char *url;
    /* Additional request headers */
    char *extra_headers[MAX_EXTRA_HEADERS];
    /* Number of additional headers */
    size_t extra_headers_len;
    /* Request payload. NULL if there's nothing to send */
    char *body;
    /* Size of the request payload */
    size_t body_len;
    /* Bearer token. NULL if not required */
    const char *token;
    /* RPi Connect signature key. NULL if not required */
    const char *sign_key;
    /* Set to true to enable "X-Connect-Timestamp" header */
    bool timestamp;
    /*
     * HTTP response callback, will be called for every received
     * chunk. If unset, http_do_request() will set it to
     * generic_response_cb()
     */
    int (*response_cb)(struct http_response *, enum http_final_call, void *);
    /* Request context */
    struct request_ctx *req_ctx;
    /*
     * Request timeout. If unset (0), http_do_request() will use the
     * default g_rpi_connect_http_timeout
     */
    int32_t timeout;
    /* HTTP receive buffer */
    uint8_t *recv_buf;
    /* Size of the HTTP receive buffer */
    size_t recv_buf_len;
};


struct connection {
    char *host;
    int socket;
};

#define MAX_CONNECTIONS 5
struct connection connections[MAX_CONNECTIONS];
int num_connections;
K_MUTEX_DEFINE(connections_mutex);

int add_connection(const char *host, int socket) {
    int ret = 0;

    k_mutex_lock(&connections_mutex, K_FOREVER);
    if (num_connections > MAX_CONNECTIONS) {
        LOG_ERR("MAX_CONNECTIONS (%d) exceeded", MAX_CONNECTIONS);
        ret = 1;
        goto out;
    }
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        if (connections[i].host != NULL) {
            continue;
        }
        connections[i].host = strdup(host);
        connections[i].socket = socket;
        num_connections++;
        break;
    }
  out:
    k_mutex_unlock(&connections_mutex);
    return ret;
}

int delete_connection(const char *host) {
    int ret = 0;

    k_mutex_lock(&connections_mutex, K_FOREVER);
    if (num_connections == 0) {
        LOG_DBG("No connections found");
        ret = 1;
        goto out;
    }
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        if (connections[i].host && strcmp(connections[i].host, host) == 0) {
            free(connections[i].host);
            connections[i].host = NULL;
            num_connections--;
            break;
        }
    }

out:
    k_mutex_unlock(&connections_mutex);
    return ret;
}

int get_socket(const char *host) {
    int socket = -1;

    k_mutex_lock(&connections_mutex, K_FOREVER);
    if (num_connections == 0) {
        goto out;
    }
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        if (connections[i].host && strcmp(connections[i].host, host) == 0) {
            socket = connections[i].socket;
            break;
        }
    }

out:
    k_mutex_unlock(&connections_mutex);
    return socket;
}

/*
 * Initializes a struct response
 */
static int init_response(struct response *r) {
    /* NOTE: Currently using a static buffer (response_buf) */
    /*
      r->buf = k_malloc(1);
      if (!r->buf)
      return 1;
    */
    r->buf = response_buf;
    r->size = 0;

    return 0;
}

static void free_response(struct response *r) {
    /* NOTE: Currently using a static buffer (response_buf) */
    /*
      if (r && r->buf)
      k_free(r->buf);
    */
}

static int setup_socket(sa_family_t family, const char *server, int *sock) {
    int ret = 0;

    sec_tag_t sec_tag_list[] = {
        CA_CERTIFICATE_TAG,
    };

    *sock = socket(family, SOCK_STREAM, IPPROTO_TLS_1_3);
    if (*sock < 0) {
        LOG_ERR("Failed to create HTTP socket (%d)", -errno);
        return -errno;
    }

    ret = setsockopt(*sock, SOL_TLS, TLS_SEC_TAG_LIST,
                     sec_tag_list, sizeof(sec_tag_list));
    if (ret < 0) {
        LOG_ERR("Failed to set secure option (%d)", -errno);
        ret = -errno;
    }
    ret = setsockopt(*sock, SOL_TLS, TLS_HOSTNAME, server, strlen(server));
    if (ret < 0) {
        LOG_ERR("Failed to set TLS_HOSTNAME "
                "option (%d)", -errno);
        ret = -errno;
    }
    static const char *const alpn_list[] = {"http/1.1"};
    ret = setsockopt(*sock, SOL_TLS, TLS_ALPN_LIST,
                     alpn_list, sizeof(alpn_list));
    if (ret < 0) {
        LOG_ERR("Failed to set TLS_ALPN_LIST "
                "option (%d)", -errno);
        ret = -errno;
    }

    return ret;
}

static int connect_socket(sa_family_t family, const char *server, char *port,
                          int *sock) {
    static struct addrinfo hints;
    struct addrinfo *res;
    int ret = 0;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    ret = getaddrinfo(server, HTTPS_PORT, &hints, &res);
    if (ret != 0) {
        LOG_ERR("Unable to resolve address %s, quitting (%d)", server, ret);
        return 1;
    }

    ret = setup_socket(family, server, sock);
    if (ret < 0 || *sock < 0) {
        return -1;
    }

    ret = connect(*sock, res->ai_addr, res->ai_addrlen);
    if (ret < 0) {
        LOG_ERR("Cannot connect to %s (%d)", server, -errno);
        close(*sock);
        *sock = -1;
        ret = -errno;
    }

    return ret;
}

static int generic_response_cb(struct http_response *rsp,
                               enum http_final_call final_data,
                               void *user_data) {
    struct request_ctx *req_ctx = NULL;
    rpi_connect_download_context_t *dl_ctx = NULL;
    struct response *r = NULL;

    if (user_data == NULL) {
        LOG_ERR("Response callback with no user data");
        return -1;
    }
    req_ctx = user_data;
    dl_ctx = req_ctx->dl_ctx;
    r = req_ctx->response;

    if (dl_ctx != NULL) {
        if (dl_ctx->callback == NULL || dl_ctx->callback_arg == NULL) {
            LOG_ERR("No callback or callback argument in download context");
            return -1;
        }
    }

    if (rsp->body_found) {
        LOG_DBG("Status: %d. Content-Length: %d, Received %d bytes: %.*s",
                rsp->http_status_code,
                rsp->content_length,
                rsp->body_frag_len, rsp->body_frag_len,
                rsp->body_frag_start);
        if (rsp->http_status_code == 404) {
            LOG_ERR("HTTP %d", rsp->http_status_code);
            return -1;
        }
        if (r->size + rsp->body_frag_len > RESPONSE_BUF_LEN) {
            LOG_ERR("HTTP body (%d) larger than RESPONSE_BUF_LEN (%d)",
                    r->size + rsp->body_frag_len, RESPONSE_BUF_LEN);
            return -1;
        }
        memcpy(&r->buf[r->size], rsp->body_frag_start, rsp->body_frag_len);
        if (rsp->http_status_code == 200 && dl_ctx) {
            dl_ctx->content_len = rsp->content_length;
            dl_ctx->callback(&r->buf[r->size], rsp->body_frag_len,
                             dl_ctx->callback_arg);
            r->size = 0;
        } else {
            r->size += rsp->body_frag_len;
            r->buf[r->size] = 0;
        }
    }

    r->http_status_code = rsp->http_status_code;
    if (final_data == HTTP_DATA_FINAL) {
        if (rsp->http_status_code == 200 && dl_ctx != NULL) {
            /* Finish download */
            dl_ctx->callback(NULL, 0, dl_ctx->callback_arg);
        }
    }

    return 0;
}

static uint8_t *rpi_calculate_signature(enum http_method method,
                                        struct request_params *params,
                                        uint8_t **headers) {
    uint8_t *buf;
    uint8_t *p_header;
    uint8_t *signature = NULL;
    uint8_t full_url[URL_BUF_LEN];
    uint8_t sha256key[SHA256_SIZE];
    uint8_t sha256_key_hex[SHA256_SIZE * 2 + 1] = {0};
    size_t sha256_key_len;
    uint8_t hmac_result[HMAC_MD_SIZE];
    size_t hmac_len;
    psa_key_attributes_t key_attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_key_id_t key_id = PSA_KEY_ID_NULL;
    psa_status_t status;
    int i = 0;

    snprintf(full_url, URL_BUF_LEN, "https://%s%s", params->host, params->url);

    buf = k_malloc(1024);
    __ASSERT_NO_MSG(buf != NULL);
    switch (method) {
        case HTTP_GET:
            strcpy(buf, "GET\n");
            break;
        case HTTP_POST:
            strcpy(buf, "POST\n");
            break;
        case HTTP_DELETE:
            strcpy(buf, "DELETE\n");
            break;
        default:
            goto out;
    }
    strcat(buf, full_url);
    strcat(buf, "\n");

    while ((p_header = headers[i++])) {
        if (strncmp(p_header, "Authorization: Bearer",
                    strlen("Authorization: Bearer")) == 0 ||
            strncmp(p_header, "Content-Type:",
                    strlen("Content-Type:")) == 0         ||
            strncmp(p_header, "Accept:",
                    strlen("Accept:")) == 0               ||
            strncmp(p_header, "X-Connect-Ttl:",
                    strlen("X-Connect-Ttl:")) == 0        ||
            strncmp(p_header, "X-Connect-If-Txid:",
                    strlen("X-Connect-If-Txid:")) == 0) {
            strcat(buf, p_header);
            strcat(buf, "\n");
        }
    }

    /* For POST requests, add the SHA256 hash of the data, if available */
    if (method == HTTP_POST && params->body != NULL && params->body_len > 0) {
        uint8_t hash[SHA256_SIZE];
        uint8_t hash_hex[SHA256_SIZE * 2 + 1] = {0};
        psa_status_t status;
        size_t hash_len;

        status = psa_hash_compute(PSA_ALG_SHA_256, params->body,
                                  params->body_len, hash, SHA256_SIZE, &hash_len);
        if (status != PSA_SUCCESS) {
            LOG_ERR("Error hashing data for signature: %d", status);
            goto out;
        }
        for (i = 0; i < hash_len; i++) {
            sprintf(&hash_hex[i * 2], "%02x", hash[i]);
        }
        strcat(buf, hash_hex);
    }

    /* Calculate MAC key: SHA256 of SERIAL_NUMBER, as a hex string */
    status = psa_hash_compute(PSA_ALG_SHA_256,
                              params->sign_key, strlen(params->sign_key),
                              sha256key, SHA256_SIZE, &sha256_key_len);
    if (status != PSA_SUCCESS) {
        LOG_ERR("Error hashing key for signature: %d", status);
        goto out;
    }
    for (i = 0; i < sha256_key_len; i++) {
        sprintf(&sha256_key_hex[i * 2], "%02x", sha256key[i]);
    }

    /* Calculate HMAC (signature) */
    psa_set_key_type(&key_attr, PSA_KEY_TYPE_HMAC);
    psa_set_key_algorithm(&key_attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_set_key_usage_flags(&key_attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    status = psa_import_key(&key_attr, sha256_key_hex,
                            strlen(sha256_key_hex), &key_id);
    if (status != PSA_SUCCESS) {
        LOG_ERR("Error setting up HMAC key: %d", status);
        goto out;
    }
    status = psa_mac_compute(key_id, PSA_ALG_HMAC(PSA_ALG_SHA_256),
                             buf, strlen(buf), hmac_result,
                             sizeof(hmac_result), &hmac_len);
    if (status != PSA_SUCCESS) {
        LOG_ERR("Error calculating HMAC: %d", status);
        goto out;
    }
    psa_destroy_key(key_id);

    /* Export signature as hex string */
    signature = k_malloc(hmac_len * 2 + 1);
    if (signature == NULL) {
        LOG_ERR("k_malloc() failed");
        goto out;
    }
    for (i = 0; i < hmac_len; i++) {
        sprintf(&signature[i * 2], "%02x", hmac_result[i]);
    }
    signature[hmac_len * 2] = '\0';
    //LOG_DBG("signature: %s", signature);

  out:
    k_free(buf);
    return signature;
}

int headers_to_str(uint8_t *buf, uint8_t **headers, size_t buf_len) {
    uint8_t *p_header = headers[0];
    size_t offset = 0;
    int i = 0;

    p_header = headers[i++];
    while (p_header != NULL) {
        size_t hdr_len = strlen(p_header);

        if ((offset + hdr_len + 2) > buf_len) {
            LOG_ERR("Header buffer too small (offset + hdr_len + 2 = %d)",
                    offset + hdr_len + 2);
            return 1;
        }
        memcpy(buf + offset, p_header, hdr_len);
        offset += hdr_len;
        buf[offset++] = '\r';
        buf[offset++] = '\n';
        p_header = headers[i++];
    }

    return 0;
}

// Parse https://hostname/path into hostname (allocated) and path (pointer into uri)
static int parse_url(const char *uri, char **out_hostname, const char **out_path) {
    const char *p = uri;

    if (strncmp(p, "https://", 8) == 0)
        p += 8;
    else if (strncmp(p, "http://", 7) == 0)
        p += 7;
    else
        return -1;

    const char *slash = strchr(p, '/');
    if (slash == NULL)
        return -1;

    size_t host_len = slash - p;
    char *hostname = k_malloc(host_len + 1);
    if (hostname == NULL)
        return -1;

    memcpy(hostname, p, host_len);
    hostname[host_len] = '\0';

    *out_hostname = hostname;
    *out_path = slash;
    return 0;
}

static int http_do_request(enum http_method method, struct request_params *params) {
    struct http_request req = {0};
    int32_t timeout;
    uint8_t *signature;
    uint8_t sign_hdr[SIGN_HDR_BUF_LEN] = {0};
    uint8_t *headers[MAX_HTTP_HEADERS] = {0};
    uint8_t auth_hdr[SIGN_HDR_BUF_LEN] = {0};
    uint8_t hdr_buf[HEADER_BUF_LEN] = {0};
    const char *processed_headers[2] = {hdr_buf, NULL};
    char ts_hdr[48] = {'\0'};
    int hdr_idx = 0;
    int ret = 0;
    struct request_ctx *req_ctx = params->req_ctx;
    char *reloc_host = NULL;
    const char *reloc_path = NULL;
    int num_relocs = 0;
    int socket = -1;

    socket = get_socket(params->host);
    if (socket < 0) {
        ret = connect_socket(AF_INET, params->host, HTTPS_PORT, &socket);
        if (ret != 0) {
            LOG_ERR("Can't connect to %s", params->host);
            return ret;
        }
        ret = add_connection(params->host, socket);
        if (ret != 0) {
            LOG_ERR("Couldn't save connection (%s)", params->host);
            return ret;
        }
    }

    /* Set up request headers */
    headers[hdr_idx++] = HTTP_USER_AGENT_HEADER;
    for (int i = 0; i < params->extra_headers_len; i++) {
        headers[hdr_idx++] = params->extra_headers[i];
    }
    if (params->token != NULL) {
        snprintf(auth_hdr, sizeof(auth_hdr) - 1, "Authorization: Bearer %s",
                 params->token);
        headers[hdr_idx++] = auth_hdr;
    }
    if (params->timestamp) {
        int64_t now = rpi_connect_time();
        if (now > 0) {
            snprintf(ts_hdr, sizeof(ts_hdr), "X-Connect-Timestamp: %lld", now);
            headers[hdr_idx++] = ts_hdr;
        }
    }
    if (params->sign_key != NULL) {
        signature = rpi_calculate_signature(method, params, headers);
        if (!signature) {
            return 1;
        }
        snprintf(sign_hdr, SIGN_HDR_BUF_LEN, "X-Connect-Signature: %s",
                 signature);
        k_free(signature);
        headers[hdr_idx++] = sign_hdr;
    }
    if (headers_to_str(hdr_buf, headers, HEADER_BUF_LEN) != 0) {
        return 1;
    }

    /* Set up and send request */
    req.method = method;
    req.url = params->url;
    req.host = params->host;
    req.protocol = "HTTP/1.1";
    req.header_fields = processed_headers;
    req.payload = params->body;
    req.payload_len = params->body_len;
    if (params->response_cb != NULL) {
        req.response = params->response_cb;
    } else {
        req.response = generic_response_cb;
    }
    if (params->recv_buf != NULL) {
        if (params->recv_buf_len == 0) {
            LOG_ERR("params->recv_buf_len == 0");
            return 1;
        }
        req.recv_buf = params->recv_buf;
        req.recv_buf_len = params->recv_buf_len;
    } else {
        req.recv_buf = recv_buf;
        req.recv_buf_len = sizeof(recv_buf);
        params->recv_buf = recv_buf;
        params->recv_buf_len = sizeof(recv_buf);
    }
    req.recv_buf_len = sizeof(recv_buf);
    if (params->timeout != 0) {
        timeout = params->timeout;
    } else {
        timeout = g_rpi_connect_http_timeout;
    }
    while (num_relocs < MAX_HTTP_RELOCS) {
        LOG_DBG("-> http_client_req");
        ret = http_client_req(socket, &req, timeout, req_ctx);
        if (ret < 0) {
            LOG_ERR("Client error %d", ret);
            goto out;
        }
        ret = 0;
        /* Check for HTTP redirections */
        if (req_ctx->response->http_status_code == 301 ||
            req_ctx->response->http_status_code == 302) {
            char *loc = strstr(req.recv_buf, "location:");
            char *loc_end;
            if (!loc) {
                LOG_ERR("No location header found in HTTP redirect %d",
                        req_ctx->response->http_status_code);
                ret = 1;
                goto out;
            }
            loc += strlen("location: ");
            loc_end = strstr(loc, "\r\n");
            if (loc_end == NULL) {
                LOG_ERR("Error parsing HTTP redirection response");
                ret = 1;
                goto out;
            }
            *loc_end = '\0';
            /* TODO: Assuming https for now */
            if (reloc_host != NULL) {
                k_free(reloc_host);
                reloc_host = NULL;
            }
            LOG_DBG("HTTP Redirection -> %s", loc);
            if (parse_url(loc, &reloc_host, &reloc_path) != 0) {
                LOG_ERR("Error parsing HTTP redirection location");
                ret = 1;
                goto out;
            }

            if (strcmp(reloc_host, req.host) != 0) {
                close(socket);
                delete_connection(req.host);

                req.host = reloc_host;
                req.url = reloc_path;
                socket = get_socket(req.host);
                if (socket < 0) {
                    ret = connect_socket(AF_INET, req.host, HTTPS_PORT, &socket);
                    if (ret != 0) {
                        LOG_ERR("Can't connect to %s", req.host);
                        goto out;
                    }
                    ret = add_connection(req.host, socket);
                    if (ret != 0) {
                        LOG_ERR("Couldn't save connection (%s)", req.host);
                        goto out;
                    }
                }
            } else {
                req.url = reloc_path;
            }
            num_relocs++;
        } else {
            break;
        }
    }

out:
    if (socket >= 0) {
        close(socket);
        delete_connection(req.host);
    }

    if (reloc_host != NULL) {
        k_free(reloc_host);
    }

    if (num_relocs >= MAX_HTTP_RELOCS) {
        LOG_ERR("MAX_HTTP_RELOCS (%d) exceeded", MAX_HTTP_RELOCS);
        return 1;
    }

    return ret;
}

char *rpi_connect_crypto_ecdsa_p256_pubkey_pem(const unsigned char private_key[RPI_CONNECT_CRYPTO_P256_PRIVKEY_SIZE]) {
    mbedtls_pk_context pk;
    psa_key_attributes_t key_attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_key_id_t key_id;
    char *pem = NULL;
    size_t pem_size = 256;
    psa_status_t status;
    int ret;

    psa_crypto_init();
    psa_set_key_type(&key_attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&key_attr, 256);

    status = psa_import_key(&key_attr, private_key,
                            RPI_CONNECT_CRYPTO_P256_PRIVKEY_SIZE, &key_id);
    if (status != PSA_SUCCESS) {
        return NULL;
    }

    pem = malloc(pem_size);
    mbedtls_pk_init(&pk);
    ret = mbedtls_pk_wrap_psa(&pk, key_id);
    if (ret != 0) {
        LOG_ERR("mbedtls_pk_wrap_psa: %d", ret);
        goto out;
    }
    ret = mbedtls_pk_write_pubkey_pem(&pk, pem, pem_size);
    if (ret != 0) {
        LOG_ERR("mbedtls_pk_write_pubkey_pem: %d", ret);
        free(pem);
        pem = NULL;
    }

out:
    mbedtls_pk_free(&pk);
    psa_destroy_key(key_id);

    return pem;
}

/*******************
 * RPi Connect API
 *******************/

/*
 * Feature names for POST /me, indexed by their byte position in the
 * packed capability value (release order - see "Capabilities encoding"
 * in the Connect API docs).
 */
static const char *const g_rpi_connect_capability_names[] = { "vnc", "shell", "ota" };

struct json_capability_types {
    const char *vnc;
    const char *shell;
    const char *ota;
};
static const struct json_obj_descr json_capability_types_descr[] = {
    JSON_OBJ_DESCR_PRIM(struct json_capability_types, vnc, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct json_capability_types, shell, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct json_capability_types, ota, JSON_TOK_STRING),
};
struct json_pico_info {
    const char *platform;
    const char *board_name;
    const char *program_name;
    const char *sdk_version;
    int rom_version;
    int chip_version;
};
static const struct json_obj_descr json_pico_info_descr[] = {
    JSON_OBJ_DESCR_PRIM(struct json_pico_info, platform, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct json_pico_info, board_name, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct json_pico_info, program_name, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct json_pico_info, sdk_version, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct json_pico_info, rom_version, JSON_TOK_NUMBER),
    JSON_OBJ_DESCR_PRIM(struct json_pico_info, chip_version, JSON_TOK_NUMBER),
};
struct json_capabilities {
    struct json_capability_types capabilities;
    struct json_pico_info pico;
};
static const struct json_obj_descr json_capabilities_descr[] = {
    JSON_OBJ_DESCR_OBJECT(struct json_capabilities, capabilities, json_capability_types_descr),
    JSON_OBJ_DESCR_OBJECT(struct json_capabilities, pico, json_pico_info_descr),
};
int rpi_connect_send_capability(const char *token, unsigned int capability) {
    struct json_capabilities capabilities = {0};
    const char *serial_number = rpi_connect_serial_number();
    size_t feature_count = sizeof(g_rpi_connect_capability_names) / sizeof(g_rpi_connect_capability_names[0]);
    uint8_t body[1024] = {'\0'};
    struct request_params params = {0};
    struct request_ctx req_ctx = {0};
    struct response response;
    int ret = 0;

    /* "enabled" implies "available" server-side */
    capabilities.capabilities.vnc = ((capability & 0xff) & 0x02) ? "enabled" :
        ((capability & 0xff) & 0x01) ? "available" : "unavailable";
    capabilities.capabilities.shell = ((capability >> (8 * 1)) & 0xff) & 0x02 ? "enabled" :
        ((capability >> (8 * 1)) & 0xff) & 0x01 ? "available" : "unavailable";
    capabilities.capabilities.ota = ((capability >> (8 * 2)) & 0xff) & 0x02 ? "enabled" :
        ((capability >> (8 * 2)) & 0xff) & 0x01 ? "available" : "unavailable";
    if (capability >> (8 * feature_count)) {
        LOG_ERR("Capability bytes beyond the known features not sent (0x%x)\n", capability);
    }

#if PICO_RP2350
    capabilities.pico.platform = "rp2350";
    capabilities.pico.chip_version = rp2350_chip_version();
    capabilities.pico.rom_version = rp2350_rom_version();
#else
    capabilities.pico.platform = "rp2040";
    capabilities.pico.chip_version = rp2040_chip_version();
    capabilities.pico.rom_version = rp2040_rom_version();
#endif
#ifdef PICO_BOARD
    capabilities.pico.board_name = PICO_BOARD;
#endif
#ifdef PICO_TARGET_NAME
    capabilities.pico.program_name = PICO_TARGET_NAME;
#endif
    capabilities.pico.sdk_version = PICO_SDK_VERSION_STRING;

    ret = json_obj_encode_buf(json_capabilities_descr,
                              ARRAY_SIZE(json_capabilities_descr),
                              &capabilities, body, sizeof(body));
    if (ret < 0) {
        LOG_ERR("json_obj_encode_buf() error: %d", ret);
        return ret;
    }
    LOG_DBG("Capabilities json: %s", body);

    if (init_response(&response) != 0) {
        LOG_ERR("Response initialization failed");
        ret = 1;
        goto out;
    }
    req_ctx.response = &response;

    params.host = rpi_connect_api_host();
    params.url = "/me";
    params.extra_headers[params.extra_headers_len++] = "Content-Type: application/json";
    params.body = body;
    params.body_len = strlen(body);
    params.token = token;
    params.sign_key = serial_number;
    params.req_ctx = &req_ctx;

    ret = http_do_request(HTTP_POST, &params);
    if (ret != 0) {
        LOG_ERR("Error sending HTTP request: %d", ret);
    } else {
        LOG_DBG("HTTP code: %d", response.http_status_code);
    }
out:
    free_response(&response);
    return ret;
}

/*
 * POST /deployments/:id/fail
 * POST /deployments/00000000-0000-0000-0000-000000000000/fail
 * Authentication: Bearer rpdev_123456
 *
 * Attempt to transition the deployment’s state to "failed".
 * Parameters
 * id: unique identifier of the deployment to transition
 * reason: optional reason for the failure
 * Responses
 * A 404 Not Found if no deployment exists.
 *
 * A 422 Unprocessable Content if the deployment cannot be transitioned
 * HTTP/1.1 422 Unprocessable Content
 * Content-Type: application/json
 *
 * {"message": "..."}
 *
 * A 204 No Content if the deployment successfully transitioned.
*/
struct json_deployment_fail {
    const char *reason;
};
static const struct json_obj_descr json_deployment_fail_descr[] = {
    JSON_OBJ_DESCR_PRIM(struct json_deployment_fail, reason, JSON_TOK_STRING),
};
int rpi_connect_fail_deployment(const char *token, const char *deployment_id,
                                const char *reason) {
    struct json_deployment_fail json_fail;
    struct request_params params = {0};
    char endpoint[256];
    uint8_t body[1024] = {'\0'};
    struct response response;
    struct request_ctx req_ctx = {0};
    int ret = 0;

    json_fail.reason = reason;
    ret = json_obj_encode_buf(json_deployment_fail_descr,
                              ARRAY_SIZE(json_deployment_fail_descr),
                              &json_fail, body, sizeof(body));
    if (ret < 0) {
        LOG_ERR("json_obj_encode_buf() error: %d", ret);
        return ret;
    }

    snprintf(endpoint, sizeof(endpoint), "/deployments/%s/fail", deployment_id);
    if (init_response(&response) != 0) {
        LOG_ERR("Response initialization failed");
        ret = 1;
        goto out;
    }
    req_ctx.response = &response;

    params.host = rpi_connect_api_host();
    params.url = endpoint;
    params.extra_headers[params.extra_headers_len++] = "Content-Type: application/json";
    params.body = body;
    params.body_len = strlen(body);
    params.token = token;
    params.req_ctx = &req_ctx;

    ret = http_do_request(HTTP_POST, &params);
    if (ret != 0) {
        LOG_ERR("Error sending HTTP request: %d", ret);
    } else {
        LOG_DBG("HTTP code: %d", response.http_status_code);
    }
  out:
    free_response(&response);
    return ret;
}

/*
 * POST /deployments/:id/complete
 * POST /deployments/00000000-0000-0000-0000-000000000000/complete
 * Authentication: Bearer rpdev_123456
 * Attempt to transition the deployment’s state to "succeeded".
 * Parameters
 * id: unique identifier of the deployment to transition
 * Responses
 * A 404 Not Found if no deployment exists.
 * A 422 Unprocessable Content if the deployment cannot be transitioned
 * HTTP/1.1 422 Unprocessable Content
 * Content-Type: application/json
 *
 * {"message": "..."}
 *
 * A 204 No Content if the deployment successfully transitioned.
 */
int rpi_connect_complete_deployment(const char *token, const char *deployment_id) {
    struct request_params params = {0};
    struct request_ctx req_ctx = {0};
    struct response response;
    char *body = "{}";
    char endpoint[256];
    int ret = 0;

    if (init_response(&response) != 0) {
        LOG_ERR("Response initialization failed");
        ret = -1;
        goto out;
    }
    req_ctx.response = &response;

    params.host = rpi_connect_api_host();
    snprintf(endpoint, sizeof(endpoint), "/deployments/%s/complete", deployment_id);
    params.url = endpoint;
    params.extra_headers[params.extra_headers_len++] = "Content-Type: application/json";
    params.body = body;
    params.body_len = strlen(body);
    params.token = token;
    params.req_ctx = &req_ctx;

    ret = http_do_request(HTTP_POST, &params);
    if (ret != 0) {
        LOG_ERR("Error sending HTTP request: %d", ret);
    } else {
        LOG_DBG("HTTP code: %d", response.http_status_code);
        if (response.http_status_code != 204) {
            LOG_ERR("deployment complete failed with HTTP code %d",
                    response.http_status_code);
            ret = 1;
            goto out;
        }
    }
out:
    free_response(&response);
    return ret;
}

/*
 * POST /deployments/00000000-0000-0000-0000-000000000000/start
 * Authentication: Bearer rpdev_123456
 * Content-Type: application/json
 * Responses
 * A 404 Not Found if no deployment exists.
 *
 * A 422 Unprocessable Content if the deployment cannot be transitioned
 * HTTP/1.1 422 Unprocessable Content
 * Content-Type: application/json
 *
 * {"message": "..."}
 *
 * A 200 OK if the deployment successfully transitioned.
 * HTTP/1.1 200 OK
 * Content-Type: application/json
 * {"artefact":{"uri":"https://connect.raspberrypi.com/example.zip","checksum":"abc123"},"timestamp":1234567890,"signature":"..."}
 */
/*
struct json_deployment_artefact {
        const char *uri;
        const char *checksum;
};
static const struct json_obj_descr json_deployment_artefact_descr[] = {
        JSON_OBJ_DESCR_PRIM(struct json_deployment_artefact, uri, JSON_TOK_STRING),
        JSON_OBJ_DESCR_PRIM(struct json_deployment_artefact, checksum, JSON_TOK_STRING),
};
struct json_deployment_start {
        struct json_deployment_artefact artefact;
        char *timestamp;
        char *signature;
};
static const struct json_obj_descr json_deployment_start_descr[] = {
        JSON_OBJ_DESCR_OBJECT(struct json_deployment_start, artefact, json_deployment_artefact_descr),
        JSON_OBJ_DESCR_PRIM(struct json_deployment_start, timestamp, JSON_TOK_STRING),
        JSON_OBJ_DESCR_PRIM(struct json_deployment_start, signature, JSON_TOK_STRING),
};
*/

/*
 * NOTE:
 * When I tested this with a pending deployment, the response from the
 * server had this format instead:
 *
 * {"uri":"https://connect.raspberrypi.com/example.zip","checksum":"abc123","signature":"..."}
 */
struct json_deployment_start {
    const char *uri;
    const char *checksum;
    const char *signature;
};
static const struct json_obj_descr json_deployment_start_descr[] = {
    JSON_OBJ_DESCR_PRIM(struct json_deployment_start, uri, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct json_deployment_start, checksum, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct json_deployment_start, signature, JSON_TOK_STRING),
};
int rpi_connect_start_deployment(const char *token, const char *deployment_id,
                                 char **uri, char **checksum) {
    struct json_deployment_start json_deployment = {0};
    struct request_params params = {0};
    struct request_ctx req_ctx = {0};
    struct response response;
    char *body = "{}";
    char endpoint[256];
    int ret = 0;

    if (uri != NULL) {
        *uri = NULL;
    }
    if (checksum != NULL) {
        *checksum = NULL;
    }

    if (init_response(&response) != 0) {
        LOG_ERR("Response initialization failed");
        ret = -1;
        goto out;
    }
    req_ctx.response = &response;

    params.host = rpi_connect_api_host();
    snprintf(endpoint, sizeof(endpoint), "/deployments/%s/start", deployment_id);
    params.url = endpoint;
    params.extra_headers[params.extra_headers_len++] = "Content-Type: application/json";
    params.body = body;
    params.body_len = strlen(body);
    params.token = token;
    params.req_ctx = &req_ctx;

    ret = http_do_request(HTTP_POST, &params);
    if (ret != 0) {
        LOG_ERR("Error sending HTTP request: %d", ret);
        ret = 1;
        goto out;
    }
    LOG_DBG("HTTP code: %d", response.http_status_code);
    if (response.http_status_code != 200) {
        LOG_ERR("deployment start failed with HTTP code %d",
                response.http_status_code);
        ret = 1;
        goto out;
    }
    ret = json_obj_parse(response.buf, response.size,
                         json_deployment_start_descr,
                         ARRAY_SIZE(json_deployment_start_descr),
                         &json_deployment);
    if (ret < 0) {
        LOG_ERR("json_obj_parse(): %d", ret);
        ret = 1;
        goto out;
    }
    if (json_deployment.uri) {
        LOG_DBG("Deployment artefact URI: %s",
                json_deployment.uri);
        *uri = strdup(json_deployment.uri);
    }
    if (json_deployment.checksum) {
        LOG_DBG("Deployment artefact checksum: %s",
                json_deployment.checksum);
        *checksum = strdup(json_deployment.checksum);
    }
    ret = 0;

out:
    free_response(&response);
    return ret;
}

void rpi_connect_download_stop(rpi_connect_download_context_t *context) {
    if (!context) {
        return;
    }
    k_free(context->hostname);
    k_free(context);
}

size_t rpi_connect_download_content_length(rpi_connect_download_context_t *context) {
    return context ? context->content_len : 0;
}

void rpi_connect_sha256_abort(rpi_connect_sha256_ctx_t *ctx) {
    psa_hash_operation_t *sha_ctx;

    if (!ctx->impl) {
        return;
    }
    sha_ctx = (psa_hash_operation_t *)ctx->impl;
    psa_hash_abort(sha_ctx);
    k_free(sha_ctx);
    ctx->impl = NULL;
}

int rpi_connect_sha256_finish(rpi_connect_sha256_ctx_t *ctx,
                              unsigned char out_hash[RPI_CONNECT_SHA256_SIZE]) {
    psa_hash_operation_t *sha_ctx;
    size_t hash_len;
    int ret;

    if (!ctx->impl) {
        return -1;
    }
    sha_ctx = (psa_hash_operation_t *)ctx->impl;
    ret = psa_hash_finish(sha_ctx, out_hash, RPI_CONNECT_SHA256_SIZE,
                          &hash_len);
    k_free(sha_ctx);
    ctx->impl = NULL;

    return ret;
}

int rpi_connect_sha256_init(rpi_connect_sha256_ctx_t *ctx) {
    psa_hash_operation_t *sha_ctx;
    int ret;

    sha_ctx = k_malloc(sizeof(psa_hash_operation_t));
    if (!sha_ctx) {
        return -1;
    }
    *sha_ctx = psa_hash_operation_init();
    ret = psa_hash_setup(sha_ctx, PSA_ALG_SHA_256);
    if (ret != PSA_SUCCESS) {
        k_free(sha_ctx);
        return ret;
    }
    ctx->impl = sha_ctx;

    return 0;
}
int rpi_connect_sha256_update(rpi_connect_sha256_ctx_t *ctx, const void *data,
                              size_t data_len) {
    if (!ctx->impl) {
        return -1;
    }
    return psa_hash_update((psa_hash_operation_t *)ctx->impl,
                           (const unsigned char *)data, data_len);
}

int64_t rpi_connect_time(void) {
    if (g_epoch_offset_us == 0) {
        return 0;
    }

    return (g_epoch_offset_us + (k_uptime_get() * 1000)) / 1000000;
}

int64_t rpi_connect_update_time(void) {
    struct request_params params = {0};
    struct request_ctx req_ctx = {0};
    struct response response;
    char *tstamp_hdr;
    int64_t tstamp = 0;
    char *tstamp_hdr_end;
    int ret = 0;

    if (init_response(&response) != 0) {
        LOG_ERR("Response initialization failed");
        goto out;
    }
    req_ctx.response = &response;

    params.host = rpi_connect_api_host();
    params.url = "/up";
    params.body = NULL;
    params.body_len = 0;
    params.req_ctx = &req_ctx;

    ret = http_do_request(HTTP_GET, &params);
    if (ret != 0) {
        LOG_ERR("Error sending HTTP request: %d", ret);
        goto out;
    }
    if (response.http_status_code != 200) {
        LOG_ERR("Failed to get server uptime %d", response.http_status_code);
        goto out;
    }
    /* Parse x-timestamp header */
    tstamp_hdr = strstr(params.recv_buf, "x-timestamp:");
    if (!tstamp_hdr) {
        tstamp_hdr = strstr(params.recv_buf, "X-Timestamp:");
        if (!tstamp_hdr) {
            LOG_ERR("No x-timestamp header found in HTTP response");
            goto out;
        }
    }
    tstamp_hdr += strlen("x-timestamp: ");
    tstamp = strtoll(tstamp_hdr, &tstamp_hdr_end, 10);
    if (*tstamp_hdr_end != '\r') {
        LOG_ERR("Error parsing x-timestamp header: %s", tstamp_hdr);
        goto out;
    }
    g_epoch_offset_us = ((tstamp * 1000) - k_uptime_get()) * 1000;
out:
    free_response(&response);
    return tstamp;
}

rpi_connect_download_context_t *rpi_connect_async_download(
                                async_context_t *context, const char *uri,
                                rpi_connect_download_callback_t callback,
                                rpi_connect_download_error_callback_t error_callback,
                                void *callback_arg, bool tls_no_verify) {
    ARG_UNUSED(context);
    ARG_UNUSED(tls_no_verify);
    int ret;
    struct request_params params = {0};
    struct response response;
    rpi_connect_download_context_t *dl_ctx;
    char *hostname = NULL;
    const char *path = NULL;

    struct request_ctx req_ctx = {0};
    dl_ctx = k_calloc(1, sizeof(rpi_connect_download_context_t));

    if (init_response(&response) != 0) {
        LOG_ERR("Response initialization failed");
        goto error;
    }

    if (parse_url(uri, &hostname, &path) != 0) {
        goto error;
    }

    /* Setup RPi Connect download context */
    dl_ctx->hostname = hostname;
    dl_ctx->callback = callback;
    dl_ctx->callback_arg = callback_arg;
    dl_ctx->error_callback = error_callback;
    req_ctx.dl_ctx = dl_ctx;
    req_ctx.response = &response;

    params.host = hostname;
    params.url = path;
    params.body = NULL;
    params.body_len = 0;
    params.timeout = -1;
    params.req_ctx = &req_ctx;

    LOG_DBG("Download START");
    ret = http_do_request(HTTP_GET, &params);
    if (ret != 0) {
        LOG_ERR("HTTP client error %d", ret);
        goto error;
    }
    LOG_DBG("HTTP request DONE");
    goto out;

error:
    k_free(dl_ctx);
    dl_ctx = NULL;
out:
    free_response(&response);
    return dl_ctx;
}

struct json_event_welcome {
    const char *type;
    const char *sid;
};
static const struct json_obj_descr json_event_welcome_descr[] = {
    JSON_OBJ_DESCR_PRIM(struct json_event_welcome, type, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct json_event_welcome, sid, JSON_TOK_STRING),
};
struct json_event_confirm_sub {
    const char *type;
    const char *identifier;
};
static const struct json_obj_descr json_event_confirm_sub_descr[] = {
    JSON_OBJ_DESCR_PRIM(struct json_event_confirm_sub, type, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct json_event_confirm_sub, identifier, JSON_TOK_STRING),
};
struct json_event_ping {
    uint64_t message;
};
static const struct json_obj_descr json_event_ping_descr[] = {
    JSON_OBJ_DESCR_PRIM(struct json_event_ping, message, JSON_TOK_NUMBER),
};
struct json_deployment {
    char *id;
};
static const struct json_obj_descr json_deployment_descr[] = {
    JSON_OBJ_DESCR_PRIM(struct json_deployment, id, JSON_TOK_STRING),
};
struct json_event_message {
    const char *command;
    struct json_deployment data;
};
static const struct json_obj_descr json_event_message_descr[] = {
    JSON_OBJ_DESCR_PRIM(struct json_event_message, command, JSON_TOK_STRING),
    JSON_OBJ_DESCR_OBJECT(struct json_event_message, data, json_deployment_descr),
};
static void parse_event(rpi_connect_event_context_t *ctx,
                        const char *event_type, char *data,
                        size_t data_len) {
    rpi_connect_event_t event = {0};
    void *json_obj = NULL;
    int ret;

    if (strcmp(event_type, "welcome") == 0) {
        struct json_event_welcome *welcome;

        welcome = k_malloc(sizeof(struct json_event_welcome));
        if (!welcome) {
            LOG_ERR("%s:%d, k_malloc", __func__, __LINE__);
            return;
        }
        event.type = RPI_CONNECT_EVENT_TYPE_WELCOME;
        ret = json_obj_parse(data, data_len, json_event_welcome_descr,
                             ARRAY_SIZE(json_event_welcome_descr), welcome);
        if (ret < 0) {
            LOG_ERR("json_obj_parse (welcome event): %d", ret);
        }
        json_obj = welcome;
        event.data.welcome.sid = welcome->sid;
    } else if (strcmp(event_type, "confirm_subscription") == 0) {
        struct json_event_confirm_sub *confirm;

        confirm = k_malloc(sizeof(struct json_event_confirm_sub));
        event.type = RPI_CONNECT_EVENT_TYPE_CONFIRM_SUBSCRIPTION;
        ret = json_obj_parse(data, data_len, json_event_confirm_sub_descr,
                             ARRAY_SIZE(json_event_confirm_sub_descr), confirm);
        if (ret < 0) {
            LOG_ERR("json_obj_parse (confirm event): %d", ret);
        }
        json_obj = confirm;
        event.data.confirm_subscription.identifier = confirm->identifier;
    } else if (strcmp(event_type, "ping") == 0) {
        struct json_event_ping *ping;

        ping = k_malloc(sizeof(struct json_event_ping));
        event.type = RPI_CONNECT_EVENT_TYPE_PING;
        ret = json_obj_parse(data, data_len, json_event_ping_descr,
                             ARRAY_SIZE(json_event_ping_descr), ping);
        if (ret < 0) {
            LOG_ERR("json_obj_parse (ping event): %d", ret);
        }
        LOG_DBG("Event type: PING. message: %lld", ping->message);
        json_obj = ping;
        event.data.ping.timestamp = ping->message;
    } else if (strcmp(event_type, "message") == 0) {
        struct json_event_message *message;

        message = k_malloc(sizeof(struct json_event_message));
        ret = json_obj_parse(data, data_len, json_event_message_descr,
                             ARRAY_SIZE(json_event_message_descr), message);
        if (ret < 0) {
            LOG_ERR("json_obj_parse (message event): %d", ret);
        }
        LOG_DBG("Event type: MESSAGE");
        if (strcmp(message->command, "deploy") == 0) {
            event.type = RPI_CONNECT_EVENT_TYPE_DEPLOY;
            if (message->data.id) {
                event.data.deploy.id = message->data.id;
            }
        }
        json_obj = message;
    } else {
        /* Handle unknown event types */
        event.type = RPI_CONNECT_EVENT_TYPE_UNKNOWN;
        event.data.unknown.event_type = event_type;
        event.data.unknown.data = data;
    }
    if (ctx->callback) {
        ctx->callback(&event, ctx->callback_arg);
    }
    if (json_obj) {
        k_free(json_obj);
    }
}

static struct k_sem sse_conn;

static int sse_response_cb(struct http_response *rsp,
                           enum http_final_call final_data,
                           void *user_data) {
    struct request_ctx *req_ctx;
    rpi_connect_event_context_t *ctx;
    struct response *r;
    char *line_start;
    char *line_end;
    char *event_type = NULL;
    char *event_data = NULL;

    if (user_data == NULL) {
        LOG_ERR("Response callback with no user data");
        return 1;
    }
    req_ctx = user_data;
    r = req_ctx->response;
    ctx = req_ctx->evt_ctx;

    if (!rsp->body_found) {
        LOG_DBG("No data received");
        return 0;
    }

    k_sem_give(&sse_conn);
    LOG_DBG("%d bytes received: %.*s", rsp->body_frag_len,
            rsp->body_frag_len, rsp->body_frag_start);
    line_start = rsp->body_frag_start;
    /* NOTE: Empty ": ping" messages are ignored */
    while ((line_end = strstr(line_start, "\n")) != NULL) {
        *line_end = '\0';
        /* Skip empty lines - they mark the end of an event */
        if (line_start[0] == '\0') {
            if (event_data) {
                /*
                 * If we have data but no event type,
                 * treat it as a "message" event
                 */
                parse_event(ctx,
                            event_type ? event_type : "message",
                            event_data,
                            line_end - event_data);
                event_type = NULL;
                event_data = NULL;
            }
        } else if (strncmp(line_start, "event:", sizeof("event:") - 1) == 0) {
            event_type = line_start + sizeof("event:");
            while (*event_type == ' ') {
                event_type++;
            }
        } else if (strncmp(line_start, "data:", sizeof("data:") - 1) == 0) {
            event_data = line_start + sizeof("data:");
            while (*event_data == ' ') {
                event_data++;
            }
        }
        line_start = line_end + 1;
    }

    r->http_status_code = rsp->http_status_code;
    if (final_data == HTTP_DATA_FINAL) {
        LOG_ERR("Unexpected end of data in SSE connection");
    }

    /* TODO: Remaining data not handled. Save it or ignore it? */
    if ((uint8_t *)line_start < (rsp->body_frag_start + rsp->body_frag_len)) {
        LOG_DBG("Remaining data: %s", line_start);
    }
    return 0;
}

#define THREAD_PRIORITY K_PRIO_PREEMPT(5)
#define SSE_STACK  (6 * 1024)
K_THREAD_STACK_DEFINE(sse_stack, SSE_STACK);
static struct k_thread sse_thread;

/* HTTP receive buffer for SSE listener thread */
#define SSE_RECV_BUF_LEN 2048
static uint8_t sse_recv_buf[SSE_RECV_BUF_LEN];

static void sse_thread_fn(void *p1, void *p2, void *p3) {
    int ret;
    struct request_params params = {0};
    struct request_ctx req_ctx = {0};
    struct response response;
    rpi_connect_event_context_t *evt_ctx = p1;
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    if (init_response(&response) != 0) {
        LOG_ERR("Response initialization failed");
    }

    req_ctx.evt_ctx = evt_ctx;
    req_ctx.response = &response;

    params.host = rpi_connect_event_host();
    params.url = "/events?channel=DeviceChannel";
    params.extra_headers[params.extra_headers_len++] = "Accept: text/event-stream";
    params.token = evt_ctx->token;
    params.body = NULL;
    params.body_len = 0;
    params.timeout = -1;
    params.response_cb = sse_response_cb;
    params.recv_buf = sse_recv_buf;
    params.recv_buf_len = SSE_RECV_BUF_LEN;

    params.req_ctx = &req_ctx;

    LOG_DBG("HTTP GET SSE request START");
    ret = http_do_request(HTTP_GET, &params);
    if (ret != 0) {
        LOG_ERR("HTTP client error %d", ret);
        return;
    }
    LOG_DBG("HTTP GET SSE request DONE");
}

#define SSE_CONN_ESTABLISHMENT_TIMEOUT K_SECONDS(5)

/*
 * Connect event handling implementation
 * Example stream
 *
 * event: welcome
 * data: {"type":"welcome","sid":"GnG0i7paML5ysUzHd26NA"}
 *
 * data: {"command":"deploy","data":{"id":"d3f194e3-3e76-4bdd-8b83-9fa1297f1ac5"}}
 *
 * event: confirm_subscription
 * data: {"type":"confirm_subscription","identifier":"{\"channel\":\"DeviceChannel\"}"}
 */
rpi_connect_event_context_t *rpi_connect_event_listen(async_context_t *context,
                                                      const char *token,
                                                      rpi_connect_event_callback_t callback,
                                                      void *callback_arg) {
    rpi_connect_event_context_t *ctx = NULL;

    ctx = k_calloc(1, sizeof(rpi_connect_event_context_t));
    if (!ctx) {
        return NULL;
    }
    ctx->token = strdup(token);
    ctx->callback = callback;
    ctx->callback_arg = callback_arg;

    k_sem_init(&sse_conn, 0, 1);
    k_thread_create(&sse_thread, sse_stack,
                    K_THREAD_STACK_SIZEOF(sse_stack),
                    sse_thread_fn, ctx, NULL, NULL,
                    THREAD_PRIORITY, 0, K_NO_WAIT);
    k_thread_name_set(&sse_thread, "sse");

    if (k_sem_take(&sse_conn, SSE_CONN_ESTABLISHMENT_TIMEOUT) == -EAGAIN) {
        free(ctx->token);
        k_free(ctx);
        return NULL;
    }

    return ctx;
}

#define MAX_PENDING_DEPLOYMENTS 10
struct json_deployment_pending {
    struct json_deployment deployments[MAX_PENDING_DEPLOYMENTS];
    size_t deployments_len;
};
static const struct json_obj_descr json_deployment_pending_descr[] = {
    JSON_OBJ_DESCR_OBJ_ARRAY(struct json_deployment_pending, deployments,
                             MAX_PENDING_DEPLOYMENTS, deployments_len,
                             json_deployment_descr,
                             ARRAY_SIZE(json_deployment_descr)),
};
int rpi_connect_get_pending_deployment(const char *token, char **deployment_id) {
    struct json_deployment_pending json_pending = {0};
    struct request_params params = {0};
    struct request_ctx req_ctx = {0};
    struct response response;
    int ret = 0;

    if (init_response(&response) != 0) {
        LOG_ERR("Response initialization failed");
        ret = -1;
        goto out;
    }
    req_ctx.response = &response;

    params.host = rpi_connect_api_host();
    params.url = "/deployments/pending";
    params.extra_headers[params.extra_headers_len++] = "Accept: application/json";
    params.body = NULL;
    params.body_len = 0;
    params.token = token;
    params.req_ctx = &req_ctx;

    ret = http_do_request(HTTP_GET, &params);
    if (ret != 0) {
        LOG_ERR("Error sending HTTP request: %d", ret);
        ret = 1;
        goto out;
    }
    if (response.http_status_code == 204) {
        /* No pending deployments */
        goto out;
    }
    if (response.http_status_code != 200) {
        LOG_ERR("Failed to get pending deployments: HTTP code %d",
                response.http_status_code);
        ret = 1;
        goto out;
    }
    ret = json_obj_parse(response.buf, response.size,
                         json_deployment_pending_descr,
                         ARRAY_SIZE(json_deployment_pending_descr),
                         &json_pending);
    if (ret < 0) {
        LOG_ERR("json_obj_parse(): %d", ret);
        ret = 1;
        goto out;
    }
    if (json_pending.deployments_len > 0) {
        *deployment_id = strdup(json_pending.deployments[0].id);
        ret = 0;
    }

out:
    free_response(&response);
    return ret;
}

struct json_id_exchange {
    const char *client_id;
    const char *public_key;
    const char *hostname;
    const char *serial_number;
};
static const struct json_obj_descr json_id_exchange_descr[] = {
    JSON_OBJ_DESCR_PRIM(struct json_id_exchange, client_id, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct json_id_exchange, public_key, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct json_id_exchange, hostname, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct json_id_exchange, serial_number, JSON_TOK_STRING),
};
struct json_id_exchange_success {
    const char *device_id;
    const char *access_token;
};
static const struct json_obj_descr json_id_exchange_success_descr[] = {
    JSON_OBJ_DESCR_PRIM(struct json_id_exchange_success, device_id, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct json_id_exchange_success, access_token, JSON_TOK_STRING),
};
struct json_id_exchange_error {
    const char *error;
    const char *message;
};
static const struct json_obj_descr json_id_exchange_error_descr[] = {
    JSON_OBJ_DESCR_PRIM(struct json_id_exchange_error, error, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct json_id_exchange_error, message, JSON_TOK_STRING),
};
char *rpi_connect_device_identity_exchange(const char *client_id,
                                           const unsigned char *private_key,
                                           const char *public_key_pem,
                                           const char *hostname,
                                           const char *serial_number,
                                           char **out_device_id) {
    struct json_id_exchange id_obj;
    struct json_id_exchange_success exc_ok;
    struct request_params params = {0};
    struct request_ctx req_ctx = {0};
    uint8_t body[1024] = {'\0'};
    struct response response;
    int ret = 0;
    char *token = NULL;

    id_obj.client_id = client_id;
    id_obj.public_key = public_key_pem;
    id_obj.hostname = hostname;
    id_obj.serial_number = serial_number;
    ret = json_obj_encode_buf(json_id_exchange_descr, ARRAY_SIZE(json_id_exchange_descr),
                              &id_obj, body, sizeof(body));
    if (ret < 0) {
        LOG_ERR("json_obj_encode_buf() error: %d", ret);
        return NULL;
    }

    if (init_response(&response) != 0) {
        LOG_ERR("Response initialization failed");
        goto out;
    }
    req_ctx.response = &response;

    params.host = rpi_connect_api_host();
    params.url = "/client/device-identity-exchange";
    params.extra_headers[params.extra_headers_len++] = "Content-Type: application/json";
    params.extra_headers[params.extra_headers_len++] = "Accept: */*";
    params.timestamp = true;
    params.body = body;
    params.body_len = strlen(body);
    params.sign_key = private_key;
    params.req_ctx = &req_ctx;

    ret = http_do_request(HTTP_POST, &params);
    if (ret != 0) {
        LOG_ERR("Error sending HTTP request: %d", ret);
    } else {
        LOG_DBG("HTTP code: %d", response.http_status_code);
        goto out;
    }
    if (response.http_status_code != 200) {
        struct json_id_exchange_error json_error;
        LOG_ERR("device identity exchange failed with HTTP code %d",
                response.http_status_code);
        ret = json_obj_parse(response.buf, response.size,
                             json_id_exchange_error_descr,
                             ARRAY_SIZE(json_id_exchange_error_descr),
                             &json_error);
        if (ret < 0) {
            LOG_ERR("json_obj_parse(): %d", ret);
            goto out;
        }
        if (json_error.error) {
            LOG_ERR("Error: %s", json_error.error);
        }
        if (json_error.message) {
            LOG_ERR("Messge: %s", json_error.message);
        }
        goto out;
    }
    ret = json_obj_parse(response.buf, response.size,
                         json_id_exchange_success_descr,
                         ARRAY_SIZE(json_id_exchange_success_descr),
                         &exc_ok);
    if (ret < 0) {
	LOG_ERR("json_obj_parse(): %d", ret);
	goto out;
    }
    if (exc_ok.device_id) {
	LOG_DBG("Device identity exchanged: device_id=%s", exc_ok.device_id);
	if (out_device_id) {
	    *out_device_id = strdup(exc_ok.device_id);
	}
    }
    if (exc_ok.access_token) {
	token = strdup(exc_ok.access_token);
    }

out:
    free_response(&response);
    return token;
}

/*
 * Functions not needed in this implementation but used by the OTA
 * library.
 */

async_context_t *rpi_connect_default_async_context(void) {
    return NULL;
}

int rpi_connect_download_poll(rpi_connect_download_context_t *context) {
    return 1;
}
