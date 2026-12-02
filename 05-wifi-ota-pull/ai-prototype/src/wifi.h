#ifndef WIFI_H_
#define WIFI_H_

#include <zephyr/kernel.h>

// Function prototypes
void wifi_init(void);
int wifi_connect(const char *ssid, const char *psk, k_timeout_t timeout);
int wifi_wait_for_ip_addr(k_timeout_t timeout);
int wifi_disconnect(void);

#endif // WIFI_H_
