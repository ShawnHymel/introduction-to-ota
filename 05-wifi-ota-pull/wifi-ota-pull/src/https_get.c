/**
 * Minimal HTTPS GET client using Zephyr's HTTP client library over TLS sockets
 * 
 * Written by Claude Opus 5.5
 *
 * Who does what:
 *  - Zephyr TLS sockets (mbedTLS underneath): encryption and certificate
 *    checks. We create the socket, give it the CA list (security tags) and the
 *    expected hostname, and connect.
 *  - Zephyr HTTP client (http_client_req()): builds and sends the GET request,
 *    parses the response, and hands us the body in pieces.
 *  - This file: URL parsing, the TLS connection, and following redirects
 *    (GitHub release downloads always start with a 302).
 */

#include <errno.h>
#include <string.h>
#include <strings.h>
#include <zephyr/kernel.h>
#include <zephyr/net/http/client.h>
#include <zephyr/net/http/parser_url.h>
#include <zephyr/net/socket.h>

#include "https_get.h"

// Settings
#define HTTPS_DEFAULT_PORT      "443"
#define HTTPS_MAX_REDIRECTS     5
#define HTTPS_TIMEOUT_MS        (120 * 1000)  // Whole request, incl. download

// Buffer sizes. GitHub's redirect URLs to release assets are close to 1 kB.
#define URL_BUF_SIZE            2048
#define RECV_BUF_SIZE           1024
#define HOST_BUF_SIZE           128
#define PORT_BUF_SIZE           6

// State for one request (static: too big for the stack, one request at a time)
static struct {
    char url[URL_BUF_SIZE];         // Current URL (replaced on redirect)
    char location[URL_BUF_SIZE];    // Location header from a redirect
    size_t location_len;
    char field[16];                 // Current header name (start of it)
    size_t field_len;
    bool in_value;                  // Parser is inside a header value
    bool is_location;               // ...and that header is "Location"
    int status;                     // HTTP status code
    int cb_error;                   // Error returned by the user callback
    bool complete;                  // Whole response received
    https_data_cb_t data_cb;
    void *user_data;
} ctx;

static uint8_t recv_buf[RECV_BUF_SIZE];

// Extra request headers (each must end in \r\n, list ends with NULL)
static const char *extra_headers[] = {
    "User-Agent: zephyr-ota-demo\r\n",
    NULL,
};

/******************************************************************************
 * URL and connection
 */

// Split "https://host[:port]/path?query" into host, port, and path. Port is
// left empty if the URL doesn't have one.
static int parse_url(const char *url, char *host, char *port,
                     const char **path)
{
    struct http_parser_url u;
    uint16_t len;

    // Zephyr's URL parser finds where each part starts and how long it is
    http_parser_url_init(&u);
    if (http_parser_parse_url(url, strlen(url), 0, &u) != 0 ||
        !(u.field_set & BIT(UF_SCHEMA)) || !(u.field_set & BIT(UF_HOST)) ||
        u.field_data[UF_SCHEMA].len != 5 ||
        strncasecmp(url + u.field_data[UF_SCHEMA].off, "https", 5) != 0) {
        printk("HTTPS: bad or non-https URL: %s\r\n", url);
        return -EINVAL;
    }

    len = u.field_data[UF_HOST].len;
    if (len >= HOST_BUF_SIZE) {
        return -EINVAL;
    }
    memcpy(host, url + u.field_data[UF_HOST].off, len);
    host[len] = '\0';

    port[0] = '\0';
    if (u.field_set & BIT(UF_PORT)) {
        len = u.field_data[UF_PORT].len;
        if (len >= PORT_BUF_SIZE) {
            return -EINVAL;
        }
        memcpy(port, url + u.field_data[UF_PORT].off, len);
        port[len] = '\0';
    }

    // Path runs to the end of the URL (includes any ?query)
    *path = (u.field_set & BIT(UF_PATH)) ? url + u.field_data[UF_PATH].off
                                         : "/";

    return 0;
}

// Resolve the host, open a TLS socket, and connect. Returns socket or < 0.
static int tls_connect(const char *host, const char *port, int *sec_tags,
                       size_t num_sec_tags)
{
    struct zsock_addrinfo hints = {
        .ai_family = NET_AF_INET,
        .ai_socktype = NET_SOCK_STREAM,
    };
    struct zsock_addrinfo *res;
    int sock;
    int ret;

    // Look up the server's IP address (DNS)
    ret = zsock_getaddrinfo(host, port, &hints, &res);
    if (ret != 0) {
        printk("HTTPS: DNS lookup failed for %s (%d)\r\n", host, ret);
        return -EHOSTUNREACH;
    }

    // Create a TLS 1.2 socket (mbedTLS runs underneath)
    sock = zsock_socket(res->ai_family, res->ai_socktype,
                        NET_IPPROTO_TLS_1_2);
    if (sock < 0) {
        ret = -errno;
        printk("HTTPS: could not create socket (%d)\r\n", ret);
        zsock_freeaddrinfo(res);
        return ret;
    }

    // Trust these CA certificates (registered with tls_credential_add())
    ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST,
                           sec_tags, num_sec_tags * sizeof(sec_tags[0]));
    if (ret < 0) {
        ret = -errno;
        printk("HTTPS: could not set CA list (%d)\r\n", ret);
        goto error;
    }

    // Hostname for SNI and for checking the server's certificate name
    ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_HOSTNAME,
                           host, strlen(host) + 1);
    if (ret < 0) {
        ret = -errno;
        printk("HTTPS: could not set hostname (%d)\r\n", ret);
        goto error;
    }

    // TCP connect + TLS handshake (certificate check happens here)
    printk("HTTPS: connecting to %s:%s\r\n", host, port);
    ret = zsock_connect(sock, res->ai_addr, res->ai_addrlen);
    if (ret < 0) {
        ret = -errno;
        printk("HTTPS: connect/TLS handshake failed (%d)\r\n", ret);
        goto error;
    }

    zsock_freeaddrinfo(res);
    return sock;

error:
    zsock_close(sock);
    zsock_freeaddrinfo(res);
    return ret;
}

/******************************************************************************
 * HTTP client callbacks
 */

// Header name (may arrive in pieces if it spans two receive buffers)
static int on_header_field(struct http_parser *parser, const char *at,
                           size_t length)
{
    // A new header starts after the previous header's value
    if (ctx.in_value) {
        ctx.in_value = false;
        ctx.field_len = 0;
    }

    // Only need enough of the name to recognize "Location"
    length = MIN(length, sizeof(ctx.field) - ctx.field_len);
    memcpy(&ctx.field[ctx.field_len], at, length);
    ctx.field_len += length;

    return 0;
}

// Header value: keep it only if the header is "Location" (redirect target)
static int on_header_value(struct http_parser *parser, const char *at,
                           size_t length)
{
    // First piece of this value: is it the Location header?
    if (!ctx.in_value) {
        ctx.in_value = true;
        ctx.is_location = (ctx.field_len == 8) &&
                          (strncasecmp(ctx.field, "Location", 8) == 0);
        if (ctx.is_location) {
            ctx.location_len = 0;
        }
    }

    if (ctx.is_location) {
        if (ctx.location_len + length >= sizeof(ctx.location)) {
            printk("HTTPS: redirect URL too long\r\n");
            return -1;
        }
        memcpy(&ctx.location[ctx.location_len], at, length);
        ctx.location_len += length;
        ctx.location[ctx.location_len] = '\0';
    }

    return 0;
}

// Header callbacks we want from the HTTP parser (others left NULL)
static const struct http_parser_settings header_cbs = {
    .on_header_field = on_header_field,
    .on_header_value = on_header_value,
};

// Called each time a buffer of the response has been parsed. Passes body
// data to the user callback, but only for a 200 OK response.
static int on_response(struct http_response *rsp,
                       enum http_final_call final_data, void *user_data)
{
    int ret;

    ctx.status = rsp->http_status_code;

    if (ctx.status == 200 && rsp->body_frag_start && rsp->body_frag_len > 0) {
        ret = ctx.data_cb(rsp->body_frag_start, rsp->body_frag_len,
                          rsp->content_length, ctx.user_data);
        if (ret < 0) {
            ctx.cb_error = ret;
            return ret;
        }
    }

    if (final_data == HTTP_DATA_FINAL) {
        ctx.complete = rsp->message_complete;
        printk("HTTPS: status %d, %zu bytes\r\n", ctx.status, rsp->processed);
    }

    return 0;
}

/******************************************************************************
 * Request
 */

// Do one GET request. Returns the HTTP status code or a negative error code.
static int https_get_once(const char *host, const char *port,
                          const char *path, int *sec_tags,
                          size_t num_sec_tags)
{
    struct http_request req = {
        .method = HTTP_GET,
        .url = path,
        .host = host,
        .port = port[0] ? port : NULL,  // In Host header only if in the URL
        .protocol = "HTTP/1.1",
        .optional_headers = extra_headers,
        .http_cb = &header_cbs,
        .response = on_response,
        .recv_buf = recv_buf,
        .recv_buf_len = sizeof(recv_buf),
    };
    int sock;
    int ret;

    sock = tls_connect(host, port[0] ? port : HTTPS_DEFAULT_PORT, sec_tags,
                       num_sec_tags);
    if (sock < 0) {
        return sock;
    }

    // Reset per-request state
    ctx.status = 0;
    ctx.cb_error = 0;
    ctx.complete = false;
    ctx.in_value = false;
    ctx.field_len = 0;
    ctx.location_len = 0;

    // Send the request and process the response (calls on_response)
    ret = http_client_req(sock, &req, HTTPS_TIMEOUT_MS, NULL);
    zsock_close(sock);

    if (ctx.cb_error < 0) {
        return ctx.cb_error;
    }
    if (ret < 0) {
        printk("HTTPS: request failed (%d)\r\n", ret);
        return ret;
    }
    if (!ctx.complete) {
        printk("HTTPS: response incomplete\r\n");
        return -EIO;
    }

    return ctx.status;
}

// GET an https:// URL, following redirects. The body of the final 200 OK
// response is passed to data_cb in pieces. Returns 0 on success.
int https_get(const char *url, int *sec_tags, size_t num_sec_tags,
              https_data_cb_t data_cb, void *user_data)
{
    char host[HOST_BUF_SIZE];
    char port[PORT_BUF_SIZE];
    const char *path;
    int ret;

    if (strlen(url) >= sizeof(ctx.url)) {
        return -ENAMETOOLONG;
    }
    strcpy(ctx.url, url);
    ctx.data_cb = data_cb;
    ctx.user_data = user_data;

    for (int i = 0; i <= HTTPS_MAX_REDIRECTS; i++) {
        ret = parse_url(ctx.url, host, port, &path);
        if (ret < 0) {
            return ret;
        }

        ret = https_get_once(host, port, path, sec_tags, num_sec_tags);
        if (ret < 0) {
            return ret;
        }
        if (ret == 200) {
            return 0;
        }

        // Redirect: go again with the URL from the Location header
        if ((ret == 301 || ret == 302 || ret == 303 || ret == 307 ||
             ret == 308) && ctx.location_len > 0) {
            if (ctx.location[0] == '/') {
                // Relative ("/new/path"): keep scheme, host, and port
                char *p = strchr(ctx.url + strlen("https://"), '/');

                if (p) {
                    *p = '\0';
                }
                if (strlen(ctx.url) + ctx.location_len >= sizeof(ctx.url)) {
                    return -ENAMETOOLONG;
                }
                strcat(ctx.url, ctx.location);
            } else {
                strcpy(ctx.url, ctx.location);
            }
            printk("HTTPS: redirected\r\n");
            continue;
        }

        printk("HTTPS: server returned status %d\r\n", ret);
        return -EIO;
    }

    printk("HTTPS: too many redirects\r\n");
    return -ELOOP;
}
