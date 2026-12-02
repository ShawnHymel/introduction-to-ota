/**
 * Minimal HTTPS GET client on top of Zephyr's TLS sockets
 *
 * Zephyr's socket layer wraps mbedTLS: create the socket with
 * NET_IPPROTO_TLS_1_2, tell it which CA certificates to trust (security tags)
 * and which hostname to expect, then use connect/send/recv as usual.
 *
 * Supports: https:// URLs, redirects (301/302/303/307/308, e.g. GitHub
 * release downloads), Content-Length, and streaming the body to a callback.
 * Not supported: chunked transfer encoding, keep-alive, plain http://.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <zephyr/kernel.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/tls_credentials.h>

#include "https_get.h"

// Settings
#define HTTPS_DEFAULT_PORT      "443"
#define HTTPS_MAX_REDIRECTS     5
#define HTTPS_RECV_TIMEOUT_SEC  10

// Buffer sizes. URLs and header lines can be long: GitHub's redirect URLs to
// release assets are close to 1 kB.
#define URL_BUF_SIZE            2048
#define REQUEST_BUF_SIZE        (URL_BUF_SIZE + 256)
#define LINE_BUF_SIZE           (URL_BUF_SIZE + 32)
#define RECV_BUF_SIZE           1024
#define HOST_BUF_SIZE           128
#define PORT_BUF_SIZE           6

// Static buffers (too big for the stack; only one request runs at a time)
static char url_buf[URL_BUF_SIZE];
static char request_buf[REQUEST_BUF_SIZE];
static char line_buf[LINE_BUF_SIZE];
static uint8_t recv_buf[RECV_BUF_SIZE];

// Parsed response header fields we care about
struct http_response_info {
    int status;
    size_t content_length;
    bool has_location;
    bool chunked;
};

// Split "https://host[:port]/path" into host, port, and path (points into url)
static int parse_url(const char *url, char *host, char *port,
                     const char **path)
{
    const char *start;
    const char *host_end;
    const char *slash;
    const char *colon;
    size_t len;

    if (strncmp(url, "https://", 8) != 0) {
        printk("HTTPS: only https:// URLs are supported: %s\r\n", url);
        return -EINVAL;
    }
    start = url + 8;

    // Path starts at the first '/', or is "/" if there isn't one
    slash = strchr(start, '/');
    *path = slash ? slash : "/";
    host_end = slash ? slash : start + strlen(start);

    // Optional ":port" after the host
    colon = memchr(start, ':', host_end - start);
    if (colon) {
        len = host_end - (colon + 1);
        if (len == 0 || len >= PORT_BUF_SIZE) {
            return -EINVAL;
        }
        memcpy(port, colon + 1, len);
        port[len] = '\0';
        host_end = colon;
    } else {
        strcpy(port, HTTPS_DEFAULT_PORT);
    }

    len = host_end - start;
    if (len == 0 || len >= HOST_BUF_SIZE) {
        return -EINVAL;
    }
    memcpy(host, start, len);
    host[len] = '\0';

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
    struct zsock_timeval timeout = {
        .tv_sec = HTTPS_RECV_TIMEOUT_SEC,
        .tv_usec = 0,
    };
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
        printk("HTTPS: could not create socket (%d)\r\n", -errno);
        zsock_freeaddrinfo(res);
        return -errno;
    }

    // Trust these CA certificates (registered with tls_credential_add())
    ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST,
                           sec_tags, num_sec_tags * sizeof(sec_tags[0]));
    if (ret < 0) {
        printk("HTTPS: could not set CA list (%d)\r\n", -errno);
        goto error;
    }

    // Hostname for SNI and for checking the server's certificate name
    ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_HOSTNAME,
                           host, strlen(host) + 1);
    if (ret < 0) {
        printk("HTTPS: could not set hostname (%d)\r\n", -errno);
        goto error;
    }

    // Don't wait forever for data
    ret = zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO,
                           &timeout, sizeof(timeout));
    if (ret < 0) {
        printk("HTTPS: could not set receive timeout (%d)\r\n", -errno);
        goto error;
    }

    // TCP connect + TLS handshake (certificate check happens here)
    printk("HTTPS: connecting to %s:%s\r\n", host, port);
    ret = zsock_connect(sock, res->ai_addr, res->ai_addrlen);
    if (ret < 0) {
        printk("HTTPS: connect/TLS handshake failed (%d)\r\n", -errno);
        goto error;
    }

    zsock_freeaddrinfo(res);
    return sock;

error:
    ret = -errno;
    zsock_close(sock);
    zsock_freeaddrinfo(res);
    return ret;
}

// Send the whole buffer (send() may write less than asked)
static int send_all(int sock, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t sent = zsock_send(sock, buf, len, 0);

        if (sent < 0) {
            return -errno;
        }
        buf += sent;
        len -= sent;
    }

    return 0;
}

// Handle one complete header line (without the CRLF)
static void parse_header_line(const char *line, bool is_status_line,
                              struct http_response_info *info)
{
    // Status line, e.g. "HTTP/1.1 302 Found"
    if (is_status_line) {
        const char *space = strchr(line, ' ');

        info->status = space ? atoi(space + 1) : -1;
        return;
    }

    if (strncasecmp(line, "Content-Length:", 15) == 0) {
        info->content_length = strtoul(line + 15, NULL, 10);
    } else if (strncasecmp(line, "Transfer-Encoding:", 18) == 0) {
        info->chunked = (strstr(line + 18, "chunked") != NULL);
    } else if (strncasecmp(line, "Location:", 9) == 0) {
        const char *value = line + 9;

        while (*value == ' ') {
            value++;
        }

        // Absolute URL: use as is. Relative path: keep scheme and host.
        if (strncmp(value, "https://", 8) == 0) {
            if (strlen(value) >= sizeof(url_buf)) {
                printk("ERROR: redirect URL too long\r\n");
                return;
            }
            strcpy(url_buf, value);
            info->has_location = true;
        } else if (value[0] == '/') {
            char *path_start = strchr(url_buf + 8, '/');

            if (path_start) {
                *path_start = '\0';
            }
            strncat(url_buf, value, sizeof(url_buf) - strlen(url_buf) - 1);
            info->has_location = true;
        }
    }
}

// Do one GET request. Follows nothing itself: returns the HTTP status, and
// streams the body to data_cb only for 200 OK. Returns < 0 on error.
static int https_get_once(const char *host, const char *port,
                          const char *path, int *sec_tags,
                          size_t num_sec_tags, https_data_cb_t data_cb,
                          void *user_data)
{
    struct http_response_info info = { .status = -1 };
    bool headers_done = false;
    bool is_status_line = true;
    bool line_too_long = false;
    size_t line_len = 0;
    size_t body_received = 0;
    int sock;
    int len;
    int ret;

    sock = tls_connect(host, port, sec_tags, num_sec_tags);
    if (sock < 0) {
        return sock;
    }

    // Send the request. "Connection: close" makes the server close the
    // connection after the body, so recv() returns 0 at the end.
    len = snprintf(request_buf, sizeof(request_buf),
                   "GET %s HTTP/1.1\r\n"
                   "Host: %s\r\n"
                   "User-Agent: zephyr-ota-demo\r\n"
                   "Connection: close\r\n"
                   "\r\n",
                   path, host);
    if (len >= sizeof(request_buf)) {
        ret = -ENOMEM;
        goto done;
    }
    ret = send_all(sock, request_buf, len);
    if (ret < 0) {
        printk("HTTPS: send failed (%d)\r\n", ret);
        goto done;
    }

    // Receive: parse headers line by line, then stream the body
    while (1) {
        len = zsock_recv(sock, recv_buf, sizeof(recv_buf), 0);
        if (len < 0) {
            ret = (errno == EAGAIN) ? -ETIMEDOUT : -errno;
            printk("HTTPS: receive failed (%d)\r\n", ret);
            goto done;
        }
        if (len == 0) {
            break;
        }

        int i = 0;

        // Headers: collect one line at a time
        while (!headers_done && i < len) {
            char c = recv_buf[i++];

            if (c == '\r') {
                continue;
            }
            if (c != '\n') {
                if (line_len < sizeof(line_buf) - 1) {
                    line_buf[line_len++] = c;
                } else {
                    line_too_long = true;
                }
                continue;
            }

            // End of a line. An empty line ends the headers.
            line_buf[line_len] = '\0';
            if (line_len == 0) {
                headers_done = true;
                printk("HTTPS: status %d, %zu bytes\r\n", info.status,
                       info.content_length);
                if (info.status == 200 && info.chunked) {
                    printk("HTTPS: chunked encoding not supported\r\n");
                    ret = -ENOTSUP;
                    goto done;
                }
            } else if (line_too_long) {
                printk("HTTPS: header line too long, ignored\r\n");
            } else {
                parse_header_line(line_buf, is_status_line, &info);
                is_status_line = false;
            }
            line_len = 0;
            line_too_long = false;
        }

        // Body: only for 200 OK (redirect bodies are ignored)
        if (headers_done && i < len && info.status == 200) {
            ret = data_cb(&recv_buf[i], len - i, info.content_length,
                          user_data);
            if (ret < 0) {
                goto done;
            }
            body_received += len - i;
        }

        // Stop when the whole body has arrived (or there is none to read)
        if (headers_done && info.status != 200) {
            break;
        }
        if (headers_done && info.content_length > 0 &&
            body_received >= info.content_length) {
            break;
        }
    }

    if (!headers_done) {
        printk("HTTPS: connection closed before headers ended\r\n");
        ret = -EIO;
        goto done;
    }
    if (info.status == 200 && info.content_length > 0 &&
        body_received < info.content_length) {
        printk("HTTPS: body cut short (%zu of %zu bytes)\r\n", body_received,
               info.content_length);
        ret = -EIO;
        goto done;
    }

    // A redirect without a usable Location header is an error
    if (info.status >= 300 && info.status < 400 && !info.has_location) {
        printk("HTTPS: redirect without Location header\r\n");
        ret = -EIO;
        goto done;
    }

    ret = info.status;

done:
    zsock_close(sock);
    return ret;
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

    // Work on a copy: redirects overwrite url_buf with the new location
    snprintf(url_buf, sizeof(url_buf), "%s", url);

    for (int i = 0; i <= HTTPS_MAX_REDIRECTS; i++) {
        ret = parse_url(url_buf, host, port, &path);
        if (ret < 0) {
            return ret;
        }

        ret = https_get_once(host, port, path, sec_tags, num_sec_tags,
                             data_cb, user_data);
        if (ret < 0) {
            return ret;
        }

        // Redirect: url_buf now holds the new location, go again
        if (ret == 301 || ret == 302 || ret == 303 || ret == 307 ||
            ret == 308) {
            printk("HTTPS: redirected\r\n");
            continue;
        }

        if (ret != 200) {
            printk("HTTPS: server returned status %d\r\n", ret);
            return -EIO;
        }

        return 0;
    }

    printk("HTTPS: too many redirects\r\n");
    return -ELOOP;
}
