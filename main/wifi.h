#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"

void wifi_start(void);
bool wifi_wait_connected(TickType_t timeout);
// Current IPv4 address in network byte order, 0 if not connected.
uint32_t wifi_get_ip(void);
