#ifndef PAYLOAD_IMAGE_SERVER_H
#define PAYLOAD_IMAGE_SERVER_H

#include <stdint.h>
#include "config.h"
#include "image_protocol.h"

void image_server_init(uint8_t response[IMAGE_SPI_FRAME_SIZE]);

#define IMAGE_REPLY_NEEDS_STORAGE (-1)
int image_server_handle(const uint8_t request[IMAGE_SPI_FRAME_SIZE], uint8_t response[IMAGE_SPI_FRAME_SIZE]);
int image_server_read_reply(uint8_t response[IMAGE_SPI_FRAME_SIZE]);
void image_server_close_file(void);
int image_server_offer_pending(void);

extern volatile uint32_t debug_image_info_requests;
extern volatile uint32_t debug_image_chunks;
extern volatile uint32_t debug_image_bytes;
extern volatile uint32_t debug_image_errors;
extern volatile uint32_t debug_image_transfer_active;
extern volatile uint32_t debug_image_timeouts;

#endif
