#include "image_server.h"

#include <string.h>

#include "app.h"
#include "ff.h"
#include "image_protocol.h"
#include "stm32n6xx_hal.h"

static payload_saved_image_t snapshot;
static int snapshot_active;
static uint8_t cached_response[IMAGE_SPI_FRAME_SIZE];
static uint8_t cached_request[IMAGE_SPI_FRAME_SIZE];
static int cached_valid;
static uint32_t last_activity;
static int expired_response_pending;
static uint32_t delivered_id;
static uint32_t read_progress;
static uint8_t deferred_request[IMAGE_SPI_FRAME_SIZE];
static uint8_t disk_window[64U * IMAGE_SPI_DATA_SIZE];
static uint32_t disk_offset, disk_length;
static int disk_read_failed;
static FIL disk_file;
static uint32_t disk_file_id;

volatile uint32_t debug_image_info_requests;
volatile uint32_t debug_image_chunks;
volatile uint32_t debug_image_bytes;
volatile uint32_t debug_image_errors;
volatile uint32_t debug_image_transfer_active;
volatile uint32_t debug_image_timeouts;
volatile uint32_t debug_images_delivered;

static void clear_snapshot(void) {
    snapshot_active = 0;
    payload_pin_saved_image(NULL);
    read_progress = 0;
    disk_length = 0;
    cached_valid = 0;
    debug_image_transfer_active = 0;
}

static void invalidate_snapshot(void) {
    expired_response_pending = cached_valid && cached_response[5] == IMAGE_STATUS_OK &&
        (cached_request[4] == IMAGE_OP_INFO || cached_request[4] == IMAGE_OP_READ);
    clear_snapshot();
    if (expired_response_pending) {
        cached_response[5] = IMAGE_STATUS_STALE;
        image_put_u16(cached_response + 6, 0);
        image_frame_seal(cached_response);
    }
}

static void expire_snapshot(void) {
    if (snapshot_active &&
        (uint32_t)(HAL_GetTick() - last_activity) >= IMAGE_TRANSFER_TIMEOUT_MS) {
        invalidate_snapshot();
        debug_image_timeouts++;
    }
}

int image_server_offer_pending(void) {
    payload_saved_image_t latest;
    expire_snapshot();
    return snapshot_active || (payload_get_latest_saved_image(&latest) && latest.image_id != delivered_id);
}

void image_server_init(uint8_t response[IMAGE_SPI_FRAME_SIZE]) {
    clear_snapshot();
    expired_response_pending = 0;
    delivered_id = 0;
    image_frame_init(response, IMAGE_OP_INFO | IMAGE_RESPONSE_FLAG,
                     IMAGE_STATUS_BUSY, 0, 0, 0, 0, 0);
    image_frame_seal(response);
}

int image_server_handle(const uint8_t request[IMAGE_SPI_FRAME_SIZE],
                         uint8_t response[IMAGE_SPI_FRAME_SIZE]) {
    expire_snapshot();
    if (!image_frame_valid(request)) {
        debug_image_errors++;
        return 0;
    }

    const uint8_t command = request[4];
    const uint32_t sequence = image_get_u32(request + 8);
    const uint32_t image_id = image_get_u32(request + 12);
    const uint32_t offset = image_get_u32(request + 16);

    if (command == IMAGE_OP_NOP) {
        if (expired_response_pending) {
            memcpy(response, cached_response, IMAGE_SPI_FRAME_SIZE);
            expired_response_pending = 0;
            return 1;
        }
        return 0;
    }

    expired_response_pending = 0;

    if (cached_valid && memcmp(request, cached_request, IMAGE_SPI_FRAME_SIZE) == 0) {
        if (snapshot_active && cached_response[5] == IMAGE_STATUS_OK &&
            (command == IMAGE_OP_INFO || command == IMAGE_OP_READ) &&
            image_get_u32(cached_response + 12) == snapshot.image_id)
            last_activity = HAL_GetTick();
        memcpy(response, cached_response, IMAGE_SPI_FRAME_SIZE);
        return 1;
    }

    uint8_t status = IMAGE_STATUS_OK;
    uint16_t length = 0;
    image_frame_init(response, command | IMAGE_RESPONSE_FLAG, IMAGE_STATUS_OK, sequence,
                     image_id, offset, 0, 0);

    if (image_get_u16(request + 6) != 0 || request[5] != 0) {
        status = IMAGE_STATUS_BAD_REQUEST;
    } else if (command == IMAGE_OP_INFO) {
        payload_saved_image_t latest;
        debug_image_info_requests++;
        clear_snapshot();
        if (!payload_get_latest_saved_image(&latest)) {
            status = IMAGE_STATUS_NO_IMAGE;
        } else {
            image_put_u32(response + 12, latest.image_id);
            image_put_u32(response + 20, latest.length);
            image_put_u32(response + 24, latest.crc32);
            if (image_id != latest.image_id) {

                snapshot = latest;
                snapshot_active = 1;

                payload_pin_saved_image(snapshot.data);

            } else {

                delivered_id = image_id;

            }
        }
    } else if (command == IMAGE_OP_READ) {
        if (!snapshot_active || image_id != snapshot.image_id) {
            status = IMAGE_STATUS_STALE;
        } else if (offset >= snapshot.length) {
            status = IMAGE_STATUS_BAD_REQUEST;
        } else {
            const uint32_t remaining = snapshot.length - offset;
            length = remaining < IMAGE_SPI_DATA_SIZE ? remaining : IMAGE_SPI_DATA_SIZE;
            if (snapshot.data) {
                memcpy(response + IMAGE_SPI_DATA_OFFSET, snapshot.data + offset, length);
            } else if (offset >= disk_offset && offset - disk_offset < disk_length &&
                       length <= disk_length - (offset - disk_offset)) {
                memcpy(response + IMAGE_SPI_DATA_OFFSET, disk_window + (offset - disk_offset), length);
            } else if (disk_read_failed) {
                status = IMAGE_STATUS_IO_ERROR;
                length = 0;
            } else {
                memcpy(deferred_request, request, IMAGE_SPI_FRAME_SIZE);
                last_activity = HAL_GetTick();
                return IMAGE_REPLY_NEEDS_STORAGE;
            }
            if (status == IMAGE_STATUS_OK) {
                debug_image_chunks++;
                debug_image_bytes += length;
                if (offset == read_progress)
                    read_progress += length;
            }
        }
    } else if (command == IMAGE_OP_RELEASE) {
        if (snapshot_active && image_id && image_id != snapshot.image_id) {
            status = IMAGE_STATUS_STALE;
        } else {
            if (snapshot_active && read_progress == snapshot.length && snapshot.image_id != delivered_id) {
                delivered_id = snapshot.image_id;
                debug_images_delivered++;
            }
            clear_snapshot();
        }
    } else {
        status = IMAGE_STATUS_BAD_REQUEST;
    }

    if (status != IMAGE_STATUS_OK) {
        clear_snapshot();
        debug_image_errors++;
    } else if (snapshot_active && (command == IMAGE_OP_INFO || command == IMAGE_OP_READ)) {
        last_activity = HAL_GetTick();
        debug_image_transfer_active = 1;
    }
    response[5] = status;
    image_put_u16(response + 6, length);
    if (snapshot_active) {
        image_put_u32(response + 12, snapshot.image_id);
        image_put_u32(response + 20, snapshot.length);
        image_put_u32(response + 24, snapshot.crc32);
    }
    image_frame_seal(response);
    memcpy(cached_request, request, IMAGE_SPI_FRAME_SIZE);
    cached_valid = 1;
    memcpy(cached_response, response, IMAGE_SPI_FRAME_SIZE);
    return 1;
}

void image_server_close_file(void) {
    if (disk_file_id && (!snapshot_active || disk_file_id != snapshot.image_id)) {
        f_close(&disk_file);
        disk_file_id = 0;
    }
}

int image_server_read_reply(uint8_t response[IMAGE_SPI_FRAME_SIZE]) {
    expire_snapshot();
    image_server_close_file();
    if (snapshot_active) {
        const uint32_t offset = image_get_u32(deferred_request + 16);
        const uint32_t remaining = snapshot.length - offset;
        const UINT count = remaining < sizeof(disk_window) ? remaining : sizeof(disk_window);
        UINT bytes = 0;
        FRESULT status = FR_OK;
        if (!disk_file_id) {
            status = f_open(&disk_file, snapshot.filename, FA_READ);
            if (status == FR_OK)
                disk_file_id = snapshot.image_id;
        }
        if (status == FR_OK && f_tell(&disk_file) != offset)
            status = f_lseek(&disk_file, offset);
        if (status == FR_OK)
            status = f_read(&disk_file, disk_window, count, &bytes);
        disk_read_failed = status != FR_OK || bytes != count;
        disk_offset = offset;
        disk_length = disk_read_failed ? 0 : bytes;
    }
    const int result = image_server_handle(deferred_request, response);
    disk_read_failed = 0;
    image_server_close_file();
    return result;
}
