#pragma once
#include "capture.h"

#define CAPTURE_STATUS_SIZE 32

// The GAP owner validates the connection generation before each fragment.
bool capture_link_snapshot(uint16_t *conn_handle, uint32_t *generation, uint16_t *mtu);
bool capture_link_still_valid(uint16_t conn_handle, uint32_t generation, uint32_t session);
void encode_capture_status(uint8_t *value, const capture_status_t *status);
void capture_stream_task(void *arg);
