#include "drivers/uart.h"
#include "utils/delay.h"
#include "utils/uptime.h"
#include <image_protocol.h>
#include <payload_spi.h>
#include <telemetry_protocol.h>
#include <comms_buffers.h>
#include <string.h>

#define TELEMETRY_POLL_INTERVAL_MS (2U * TELEMETRY_SAMPLE_INTERVAL_MS)
#define IMAGE_POLL_INTERVAL_MS 100U

volatile unsigned int debug_spi_requests;
volatile unsigned int debug_spi_errors;
volatile unsigned int debug_images_sent;
volatile unsigned int debug_image_id;
volatile unsigned int debug_image_bytes;
volatile unsigned int debug_image_crc;
volatile unsigned int debug_image_expected_crc;
volatile unsigned int debug_image_crc_errors;
volatile unsigned int debug_telemetry_received;
volatile unsigned int debug_telemetry_errors;
volatile unsigned int debug_telemetry_counter;
volatile unsigned int debug_spi_timeouts;
volatile unsigned int debug_images_received;
volatile unsigned int debug_telemetry_skipped;

enum telemetry_phase { TELEMETRY_IDLE, TELEMETRY_REPLY, TELEMETRY_ACK };
enum image_phase {
    IMAGE_IDLE, IMAGE_INFO_REPLY, IMAGE_READ, IMAGE_READ_REPLY,
    IMAGE_RELEASE, IMAGE_RELEASE_REPLY,
};

static enum telemetry_phase telemetry_phase;

static enum image_phase image_phase;

static struct {
    enum payload_spi_target target;
    uint32_t sequence;
    int active;
} transfer;

static uint32_t sequence;
static uint32_t retry_at[2];
static int retry_pending[2];
static uint32_t telemetry_sequence, telemetry_ack;
static uint32_t image_sequence, image_crc, last_image_id;
static uint32_t image_progress_at;
static uint32_t last_image_poll;
static uint32_t last_telemetry_poll;
static uint32_t last_telemetry_print;
static uint32_t latest_telemetry[TELEMETRY_WORDS];
static int latest_telemetry_valid;

static int32_t telemetry_value(enum telemetry_word word) {
    return (int32_t)latest_telemetry[word];
}

static void print_telemetry(void) {

    uart_printf("\nTelemetry %d: \n", debug_telemetry_counter);

    for (unsigned int i = 0; i < 2; ++i) {

        const enum telemetry_word status = i ? TELEMETRY_TEMP2_STATUS : TELEMETRY_TEMP1_STATUS;

        if (telemetry_value(status) == 0)
            uart_printf("Temperature %d: %f C\n", i + 1U, (double)telemetry_value(status + 1) / 1000.0);

        else
            uart_printf("Thermometer %d: status %d\n", i + 1U, telemetry_value(status));
    }

    if (telemetry_value(TELEMETRY_BARO_STATUS) == 0) {

        uart_printf("Pressure: %f hPa\n", (double)telemetry_value(TELEMETRY_PRESSURE_PA) / 100.0);

        uart_printf("Barometer temperature: %f C\n", (double)telemetry_value(TELEMETRY_BARO_CC) / 100.0);

    } else {

        uart_printf("Barometer: status %d\n", telemetry_value(TELEMETRY_BARO_STATUS));

    }

    if (telemetry_value(TELEMETRY_IMU_STATUS) == 0) {

        uart_printf("Accelerometer: X=%f Y=%f Z=%f g\n",
                    (double)telemetry_value(TELEMETRY_ACCEL_X_MG) / 1000.0,
                    (double)telemetry_value(TELEMETRY_ACCEL_Y_MG) / 1000.0,
                    (double)telemetry_value(TELEMETRY_ACCEL_Z_MG) / 1000.0);

        uart_printf("Gyroscope: X=%f Y=%f Z=%f deg/s\n",
                    (double)telemetry_value(TELEMETRY_GYRO_X_MDPS) / 1000.0,
                    (double)telemetry_value(TELEMETRY_GYRO_Y_MDPS) / 1000.0,
                    (double)telemetry_value(TELEMETRY_GYRO_Z_MDPS) / 1000.0);

    } else {

        uart_printf("IMU: status %d\n\n", telemetry_value(TELEMETRY_IMU_STATUS));

    }
}

static void service_telemetry_output(uint32_t now) {

    if (comms_buffer_acquire(&comms_telemetry_buffer.flags)) {

        memcpy(latest_telemetry, comms_telemetry_buffer.words, sizeof(latest_telemetry));

        latest_telemetry_valid = 1;

        debug_telemetry_counter = latest_telemetry[TELEMETRY_COUNTER];

        comms_buffer_release(&comms_telemetry_buffer.flags);
    }

    if ((uint32_t)(now - last_telemetry_print) >= TELEMETRY_INTERVAL_MS) {

        last_telemetry_print = now;

        if (latest_telemetry_valid)
            print_telemetry();

        else
            uart_printf("Avionics: waiting for telemetry\n");
    }
}

static void handle_image(void) {

    if (!comms_buffer_acquire(&comms_image_buffer.flags))
        return;

    debug_image_id = comms_image_buffer.image_id;
    debug_image_bytes = comms_image_buffer.length;
    debug_images_sent++;

#if IMAGE_CRC_ENABLED
    uart_printf("Image %d: %d bytes, CRC %x == %x\n", debug_image_id, debug_image_bytes,
                debug_image_expected_crc, debug_image_crc);

#else
    uart_printf("Image %d: read %d bytes\n", debug_image_id, debug_image_bytes);

#endif
    comms_buffer_release(&comms_image_buffer.flags);
}

static int reply_matches(const uint8_t *frame, uint8_t opcode, uint32_t expected) {

    return frame && image_frame_valid(frame) &&
        frame[4] == (opcode | IMAGE_RESPONSE_FLAG) &&
        image_get_u32(frame + 8) == expected;
}

static int finish_telemetry(const uint8_t *frame, uint32_t now) {

    if (telemetry_phase == TELEMETRY_IDLE) {

        telemetry_sequence = transfer.sequence;

        telemetry_phase = TELEMETRY_REPLY;

    } else if (telemetry_phase == TELEMETRY_REPLY) {

        if (!reply_matches(frame, TELEMETRY_OP_READ, telemetry_sequence) ||
            frame[5] != IMAGE_STATUS_OK ||
            image_get_u16(frame + 6) != TELEMETRY_DATA_SIZE ||
            image_get_u32(frame + 20) != TELEMETRY_DATA_SIZE ||
            image_get_u32(frame + 12) != image_get_u32(frame + IMAGE_SPI_DATA_OFFSET))
            return -1;

        const uint32_t counter = image_get_u32(frame + 12);

        const uint32_t timestamp = image_get_u32(frame + IMAGE_SPI_DATA_OFFSET + 4U);

        if (latest_telemetry_valid && latest_telemetry[TELEMETRY_COUNTER] == counter &&

            latest_telemetry[TELEMETRY_TIME_MS] == timestamp) {

            debug_telemetry_skipped++;

        } else {

            if (comms_telemetry_begin())
                return -1;

            if (comms_telemetry_complete(frame + IMAGE_SPI_DATA_OFFSET, TELEMETRY_DATA_SIZE,
                                         image_get_u32(frame + IMAGE_SPI_CRC_OFFSET))) {

                comms_buffer_abort(&comms_telemetry_buffer.flags);

                return -1;
            }

            debug_telemetry_received++;
        }

        telemetry_ack = counter;

        telemetry_phase = TELEMETRY_ACK;

    } else {

        telemetry_phase = TELEMETRY_IDLE;

        retry_pending[PAYLOAD_SPI_TARGET_AVIONICS] = 1;

        retry_at[PAYLOAD_SPI_TARGET_AVIONICS] = now + 2U;

    }

    return 0;
}

static int finish_image_info(const uint8_t *frame) {

    if (!reply_matches(frame, IMAGE_OP_INFO, image_sequence))
        return -1;

    if (frame[5] == IMAGE_STATUS_NO_IMAGE) {

        image_phase = IMAGE_IDLE;

        return 0;
    }

    if (frame[5] != IMAGE_STATUS_OK)
        return -1;

    const uint32_t id = image_get_u32(frame + 12);

    if (id && id == last_image_id) {
        
        image_phase = IMAGE_IDLE;

        return 0;
    }

    if (!id || comms_image_begin(id, image_get_u32(frame + 20), image_get_u32(frame + 24)))
        return -1;

    image_crc = 0;
    image_phase = IMAGE_READ;
    return 0;
}

static int finish_image_read(const uint8_t *frame) {

    const uint32_t offset = comms_image_buffer.received;
    const uint32_t length = comms_image_buffer.length;
    const uint32_t remaining = length - offset;
    const uint32_t count = remaining < IMAGE_SPI_DATA_SIZE ? remaining : IMAGE_SPI_DATA_SIZE;

    if (!reply_matches(frame, IMAGE_OP_READ, image_sequence) ||

        frame[5] != IMAGE_STATUS_OK ||
        image_get_u16(frame + 6) != count ||
        image_get_u32(frame + 12) != comms_image_buffer.image_id ||
        image_get_u32(frame + 16) != offset ||
        image_get_u32(frame + 20) != length ||
        image_get_u32(frame + 24) != comms_image_buffer.crc32 ||
        comms_image_append(offset, frame + IMAGE_SPI_DATA_OFFSET, count))
        return -1;

#if IMAGE_CRC_ENABLED
    image_crc = image_crc32_update(image_crc, frame + IMAGE_SPI_DATA_OFFSET, count);
#endif

    if (remaining > count) {

        image_sequence = transfer.sequence;

        return 0;
    }

    debug_image_expected_crc = comms_image_buffer.crc32;
    debug_image_crc = image_crc;

#if IMAGE_CRC_ENABLED
    if (image_crc != comms_image_buffer.crc32) {

        debug_image_crc_errors++;

        uart_printf("Image %d CRC mismatch: expected %x received %x\n",
                    comms_image_buffer.image_id, comms_image_buffer.crc32, image_crc);

        comms_buffer_abort(&comms_image_buffer.flags);

        image_phase = IMAGE_RELEASE;

        return 0;
    }
#endif

    if (comms_image_complete())
        return -1;

    last_image_id = comms_image_buffer.image_id;
    debug_images_received++;
    image_phase = IMAGE_RELEASE;

    return 0;
}

static int finish_image(const uint8_t *frame) {

    switch (image_phase) {

        case IMAGE_IDLE:

            image_sequence = transfer.sequence;

            image_phase = IMAGE_INFO_REPLY;

            return 0;

        case IMAGE_INFO_REPLY:

            return finish_image_info(frame);

        case IMAGE_READ:

            image_sequence = transfer.sequence;

            image_phase = IMAGE_READ_REPLY;

            return 0;

        case IMAGE_READ_REPLY:

            return finish_image_read(frame);

        case IMAGE_RELEASE:
        
            image_sequence = transfer.sequence;

            image_phase = IMAGE_RELEASE_REPLY;

            return 0;

        case IMAGE_RELEASE_REPLY:

            if (!reply_matches(frame, IMAGE_OP_RELEASE, image_sequence) || frame[5] != IMAGE_STATUS_OK)
                return -1;

            image_phase = IMAGE_IDLE;

            return 0;
    }

    return -1;
}

static void transfer_failed(enum payload_spi_target target, uint32_t now) {

    retry_pending[target] = 1;

    retry_at[target] = now + 2U;

    debug_spi_errors++;

    if (target == PAYLOAD_SPI_TARGET_AVIONICS) {

        debug_telemetry_errors++;

        telemetry_phase = TELEMETRY_IDLE;

    } else {

        if (comms_image_buffer.flags == COMMS_BUFFER_RECEIVING)
            comms_buffer_abort(&comms_image_buffer.flags);

        image_phase = IMAGE_IDLE;
    }
}

static void complete_transfer(uint32_t now) {

    if (!transfer.active)
        return;

    const int status = payload_spi_exchange_poll();

    if (!status)
        return;

    transfer.active = 0;

    if (status < 0) {

        if (status == PAYLOAD_SPI_EXCHANGE_TIMEOUT)
            debug_spi_timeouts++;

        transfer_failed(transfer.target, now);

        return;
    }

    const uint8_t *frame;

    if (!payload_spi_receive_acquire(&frame)) {

        transfer_failed(transfer.target, now);

        return;
    }

    const int result = transfer.target == PAYLOAD_SPI_TARGET_AVIONICS ? finish_telemetry(frame, now) : finish_image(frame);

    payload_spi_receive_release();

    if (result)
        transfer_failed(transfer.target, now);

    else {

        if (transfer.target == PAYLOAD_SPI_TARGET_PAYLOAD)
            image_progress_at = now;

        debug_spi_requests++;
    }
}

static int start_frame(enum payload_spi_target target, uint8_t opcode, uint32_t image_id, uint32_t offset) {

    uint8_t command[IMAGE_SPI_FRAME_SIZE];

    const uint32_t current = ++sequence;

    image_frame_init(command, opcode, 0, current, image_id, offset, 0, 0);

    image_frame_seal(command);

    if (payload_spi_exchange_start(target, command))
        return 0;

    transfer.target = target;
    transfer.sequence = current;
    transfer.active = 1;

    return 1;
}

static int retry_due(enum payload_spi_target target, uint32_t now) {

    if (retry_pending[target] && (int32_t)(now - retry_at[target]) < 0)
        return 0;

    retry_pending[target] = 0;

    return 1;
}

static int start_telemetry(uint32_t now) {

    const enum payload_spi_target target = PAYLOAD_SPI_TARGET_AVIONICS;

    if (!retry_due(target, now))
        return 0;

    if (telemetry_phase == TELEMETRY_ACK)
        return start_frame(target, TELEMETRY_OP_ACK, telemetry_ack, 0);

    if (telemetry_phase == TELEMETRY_REPLY)
        return start_frame(target, IMAGE_OP_NOP, 0, 0);

    /* PENDING requests immediate service. Periodic reads also recover when
     * that signal never reaches Comms. CS/READY still gates each SPI frame. */
    if (!payload_spi_target_pending(target) &&
        (uint32_t)(now - last_telemetry_poll) < TELEMETRY_POLL_INTERVAL_MS)
        return 0;

    if (!(comms_telemetry_buffer.flags & COMMS_BUFFER_READY) ||
        !start_frame(target, TELEMETRY_OP_READ, 0, 0))
        return 0;

    last_telemetry_poll = now;
    return 1;
}

static void start_image(uint32_t now) {

    const enum payload_spi_target target = PAYLOAD_SPI_TARGET_PAYLOAD;

    if (!payload_spi_target_ready(target) || !retry_due(target, now))
        return;

    const uint32_t id = comms_image_buffer.image_id;

    const uint32_t offset = comms_image_buffer.received;

    switch (image_phase) {

        case IMAGE_IDLE:

            /* READY protects the frame. PENDING skips the polling interval. */
            if ((comms_image_buffer.flags & COMMS_BUFFER_READY) &&
                (payload_spi_target_pending(target) ||
                 (uint32_t)(now - last_image_poll) >= IMAGE_POLL_INTERVAL_MS) &&
                start_frame(target, IMAGE_OP_INFO, last_image_id, 0))
                last_image_poll = now;

            break;

        case IMAGE_READ:

            start_frame(target, IMAGE_OP_READ, id, offset);

            break;

        case IMAGE_READ_REPLY:

            if (comms_image_buffer.length - offset > IMAGE_SPI_DATA_SIZE)
                start_frame(target, IMAGE_OP_READ, id, offset + IMAGE_SPI_DATA_SIZE);

            else
                start_frame(target, IMAGE_OP_NOP, 0, 0);

            break;

        case IMAGE_RELEASE:

            start_frame(target, IMAGE_OP_RELEASE, id, 0);

            break;

        case IMAGE_INFO_REPLY:

        case IMAGE_RELEASE_REPLY:

            start_frame(target, IMAGE_OP_NOP, 0, 0);

            break;
    }
}

static void service_comms(void) {

    const uint32_t now = uptime_ms();

    complete_transfer(now);

    if (image_phase != IMAGE_IDLE &&
        (!transfer.active || transfer.target != PAYLOAD_SPI_TARGET_PAYLOAD) &&
        (uint32_t)(now - image_progress_at) >= COMMS_IMAGE_REQUEST_TIMEOUT_MS) {

        debug_spi_timeouts++;

        transfer_failed(PAYLOAD_SPI_TARGET_PAYLOAD, now);

    }

    if (!transfer.active && !start_telemetry(now))
        start_image(now);

    service_telemetry_output(now);

    handle_image();
}

int main(void) {

    uart_init();

    uart_enable_async();

    if (uart_set_baud(IMAGE_UART_BAUD)) {

        uart_printf("Radio: UART baud setup failed\n");

        return 1;
    }

    if (delay_init(64000000U) || uptime_init(64000000U) || payload_spi_init()) {

        uart_printf("Radio: timer/SPI DMA initialization failed\n");

        return 1;
    }

    comms_buffers_init();

    const uint32_t now = uptime_ms();
    last_image_poll = now - IMAGE_POLL_INTERVAL_MS;
    last_telemetry_poll = now - TELEMETRY_POLL_INTERVAL_MS;
    last_telemetry_print = now - TELEMETRY_INTERVAL_MS;

    uart_printf("Radio: interrupt-driven SPI, UART %d baud\n", IMAGE_UART_BAUD);

    for (;;) {
        service_comms();

#if defined(__arm__) || defined(__thumb__)
        __asm volatile ("wfe" ::: "memory");
#endif
    }
}
