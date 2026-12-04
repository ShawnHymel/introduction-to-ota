#ifndef HTTPS_GET_H_
#define HTTPS_GET_H_

#include <stddef.h>
#include <stdint.h>

// Called for each piece of the response body. total_len is the full body
// size from Content-Length (0 if the server didn't send one). Return 0 to
// keep going, or a negative error code to stop the download.
typedef int (*https_data_cb_t)(const uint8_t *data, size_t len,
                               size_t total_len, void *user_data);

// Function prototypes
int https_get(const char *url, int *sec_tags, size_t num_sec_tags,
              https_data_cb_t data_cb, void *user_data);

#endif // HTTPS_GET_H_
