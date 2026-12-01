#include <config.h>
#include <drivers.h>
#include <sensors.h>
#include <utils.h>

#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
#include <image_protocol.h>
#include <payload_spi.h>
#include <telemetry_protocol.h>
#include "utils/uptime.h"
#include <string.h>

static uint32_t telemetry[TELEMETRY_WORDS];
static uint8_t spi_response[IMAGE_SPI_FRAME_SIZE];
volatile unsigned int debug_telemetry_samples;
volatile unsigned int debug_telemetry_requests;
volatile unsigned int debug_telemetry_errors;

static void telemetry_response(uint32_t sequence) {

    image_frame_init(spi_response, TELEMETRY_OP_READ | IMAGE_RESPONSE_FLAG,
                     IMAGE_STATUS_OK, sequence, telemetry[TELEMETRY_COUNTER],
                     0, TELEMETRY_DATA_SIZE, 0);

    image_put_u16(spi_response + 6, TELEMETRY_DATA_SIZE);

    for (unsigned int i = 0; i < TELEMETRY_WORDS; ++i)
        image_put_u32(spi_response + IMAGE_SPI_DATA_OFFSET + i * 4U, telemetry[i]);

    image_frame_seal(spi_response);

    payload_spi_set_response(spi_response);
}

static void service_spi(void) {

    const uint8_t *request;

    if (payload_spi_service(NULL) < 0)
        debug_telemetry_errors++;

    if (payload_spi_receive_acquire(&request)) {

        if (!image_frame_valid(request)) {
            debug_telemetry_errors++;

        } else if (request[4] == TELEMETRY_OP_READ) {

            telemetry_response(image_get_u32(request + 8));

            debug_telemetry_requests++;

        } else if (request[4] == TELEMETRY_OP_ACK) {

            if (image_get_u32(request + 12) == telemetry[TELEMETRY_COUNTER])

                payload_spi_set_pending(0);

        } else if (request[4] != IMAGE_OP_NOP) {

            image_frame_init(spi_response, request[4] | IMAGE_RESPONSE_FLAG,
                             IMAGE_STATUS_BAD_REQUEST,
                             image_get_u32(request + 8), 0, 0, 0, 0);

            image_frame_seal(spi_response);

            payload_spi_set_response(spi_response);

        }

        payload_spi_receive_release();
    }

    if (payload_spi_service(NULL) < 0)
        debug_telemetry_errors++;
}
#endif

static void print_error(const char *sensor, const char *operation, int status, uint8_t address) {

    const char *message;

    switch (status) {

        case I2C_ERR_ARGUMENT: message = "invalid argument"; break;
        case I2C_ERR_TIMEOUT: message = "timeout"; break;
        case I2C_ERR_NACK: message = "no acknowledgement at "; break;
        case I2C_ERR_BUS: message = "I2C bus error"; break;
        case I2C_ERR_NOT_INITIALIZED: message = "I2C not initialized"; break;
        case TMP117_ERR_ID: message = "unexpected device ID (expected TMP117)"; break;
        case MS5611_ERR_CALIBRATION: message = "invalid calibration/CRC"; break;
        case MS5611_ERR_DATA: message = "invalid ADC data"; break;
        case MS5611_ERR_NOT_INITIALIZED: message = "barometer not initialized"; break;
        case BMI270_ERR_ID: message = "unexpected device ID (expected BMI270)"; break;
        case BMI270_ERR_CONFIGURATION: message = "IMU configuration failed"; break;
        case BMI270_ERR_NOT_INITIALIZED: message = "IMU not initialized"; break;
        default: message = "unknown error"; break;

    }

    uart_printf(sensor);
    uart_printf(": ");
    uart_printf(operation);
    uart_printf(" failed: ");

    uart_printf(message);

    if (status == I2C_ERR_NACK)
        uart_printf("%x", address);

    uart_printf("\n");
}

static int poll_thermometer(uint8_t address, const char *name, const char *temperature_label,
                            const char *waiting_label, int *ready) {
    if (!*ready) {

        int status = tmp117_check(address);

        if (status != TMP117_OK) {

            print_error(name, "device check", status, address);

            return status;
        }

        *ready = 1;
    }

    int32_t temp;

    int status = tmp117_read(address, &temp);

    if (status == TMP117_OK) {
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
        telemetry[address == THERMOMETER_1_ADDRESS ?
                  TELEMETRY_TEMP1_MC : TELEMETRY_TEMP2_MC] = (uint32_t)temp;
#endif
        
        uart_printf(temperature_label);
        uart_printf("%f C\n", (double)temp / 1000);

    } else if (status == TMP117_NOT_READY) {

        uart_printf(waiting_label);

    } else {

        print_error(name, "read", status, address);

        *ready = 0;

    }

    return status;
}

static void print_barometer_init_error(int status, uint8_t address, uint8_t command) {

    const char *operation = command == 0x1eU &&
                            status != MS5611_ERR_CALIBRATION ?
                            "reset" : "calibration read";

    print_error("barometer_1", operation, status, address);

}

static int poll_barometer(ms5611_t *sensor) {

    if (!sensor->initialized) {

        uint8_t address = BAROMETER_1_ADDRESS;

        int status = ms5611_init(sensor, address);

        if (status == I2C_ERR_NACK && AVIONICS_BAROMETER_TRY_ALTERNATE_ADDRESS) {

            uint8_t first_command = sensor->last_command;

            address ^= 1U;

            status = ms5611_init(sensor, address);

            if (status != MS5611_OK)
                print_barometer_init_error(I2C_ERR_NACK, BAROMETER_1_ADDRESS, first_command);
        }

        if (status != MS5611_OK) {

            print_barometer_init_error(status, address, sensor->last_command);

            return status;
        }
    }

    int32_t pressure;
    int32_t temperature;
    int status = ms5611_read(sensor, &pressure, &temperature);

    if (status == MS5611_OK) {
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
        telemetry[TELEMETRY_PRESSURE_PA] = (uint32_t)pressure;
        telemetry[TELEMETRY_BARO_CC] = (uint32_t)temperature;
#endif

        uart_printf("Pressure: %f hPa\n", (double)pressure / 100);

    } else {

        print_error("barometer_1", "read", status, sensor->address);

        sensor->initialized = 0;

    }

    return status;
}

static int poll_imu(bmi270_t *sensor) {

    if (!sensor->initialized) {

        uint8_t address = IMU_1_ADDRESS;
        int status = bmi270_init(sensor, address);

        if ((status == I2C_ERR_NACK || status == BMI270_ERR_ID) &&
            AVIONICS_IMU_TRY_ALTERNATE_ADDRESS) {

            int first_status = status;
            address ^= 1U;
            status = bmi270_init(sensor, address);

            if (status != BMI270_OK)
                print_error("imu_1", "initialization", first_status, IMU_1_ADDRESS);
        }

        if (status != BMI270_OK) {

            print_error("imu_1", "initialization", status, address);

            return status;
        }

        uart_printf("imu_1: BMI270 initialized at 0x%x\n", (unsigned int)sensor->address);
    }

    bmi270_sample_t sample;
    int status = bmi270_read(sensor, &sample);

    if (status == BMI270_OK) {
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
        for (unsigned int i = 0; i < 3U; ++i) {
            telemetry[TELEMETRY_ACCEL_X_MG + i] = (uint32_t)sample.accel_mg[i];
            telemetry[TELEMETRY_GYRO_X_MDPS + i] = (uint32_t)sample.gyro_mdps[i];
        }
#endif

        uart_printf("Accelerometer: X=%f Y=%f Z=%f g\n",
                    (double)sample.accel_mg[0] / 1000,
                    (double)sample.accel_mg[1] / 1000,
                    (double)sample.accel_mg[2] / 1000);
        uart_printf("Gyroscope: X=%f Y=%f Z=%f deg/s\n",
                    (double)sample.gyro_mdps[0] / 1000,
                    (double)sample.gyro_mdps[1] / 1000,
                    (double)sample.gyro_mdps[2] / 1000);

    } else if (status == BMI270_NOT_READY) {

        uart_printf("imu_1: waiting for conversion\n");

    } else {

        print_error("imu_1", "read", status, sensor->address);
        sensor->initialized = 0;
    }

    return status;
}

static void report_address(uint8_t address) {

    int status = i2c2_probe(address);

    uart_printf("I2C2 probe %x", address);

    switch (status) {

        case I2C_OK:            uart_printf(": ACK\n"); break;
        case I2C_ERR_NACK:      uart_printf(": NACK\n"); break;
        case I2C_ERR_TIMEOUT:   uart_printf(": timeout\n"); break;
        case I2C_ERR_BUS:       uart_printf(": bus error\n"); break;
        default:                uart_printf(": error\n"); break;

    }
}

static int bus_failed(int status) {

    return status == I2C_ERR_TIMEOUT || status == I2C_ERR_BUS ||
           status == I2C_ERR_NOT_INITIALIZED;

}

int main(void) {

    int bus_ready = 0;
    int addresses_reported = 0;
    int thermometer_1_ready = 0;
    int thermometer_2_ready = 0;

    ms5611_t barometer = {0};
    bmi270_t imu = {0};

    uart_init();
    uart_printf("\nHello, from the Avionics Board!\n");

    // Core clock: 64 MHz.
    if (delay_init(64000000U)) {

        uart_printf("Avionics: delay initialization failed\n");

        return 1;
    }

    uart_printf("Thermometer 1 addr: %x on I2C\n", THERMOMETER_1_ADDRESS);
    uart_printf("Thermometer 2 addr: %x on I2C\n", THERMOMETER_2_ADDRESS);
    uart_printf("Barometer   addr: %x on I2C\n\n", BAROMETER_1_ADDRESS);
    uart_printf("IMU         addr: 0x%x on I2C (alternate 0x%x)\n\n",
                IMU_1_ADDRESS, IMU_1_ADDRESS ^ 1U);

#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
    if (uptime_init(64000000U) || payload_spi_init()) {
        uart_printf("Avionics: SPI DMA initialization failed\n");
        return 1;
    }
    uint32_t sampled_at = 0;
#endif

    for (;;) {
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
        if (debug_telemetry_samples) {
            service_spi();
            if ((uint32_t)(uptime_ms() - sampled_at) < TELEMETRY_SAMPLE_INTERVAL_MS ||
                payload_spi_busy()) {
                __asm volatile ("wfe" ::: "memory");
                continue;
            }
        }
        /* Sensor conversion, initialization and UART output can block. Do
         * them with READY low, retaining the last complete telemetry sample. */
        sampled_at = uptime_ms();

        payload_spi_set_pending(0);

        payload_spi_pause();

        memset(telemetry, 0, sizeof(telemetry));

        telemetry[TELEMETRY_TEMP1_STATUS] = (uint32_t)I2C_ERR_NOT_INITIALIZED;
        telemetry[TELEMETRY_TEMP2_STATUS] = (uint32_t)I2C_ERR_NOT_INITIALIZED;
        telemetry[TELEMETRY_BARO_STATUS] = (uint32_t)I2C_ERR_NOT_INITIALIZED;
        telemetry[TELEMETRY_IMU_STATUS] = (uint32_t)I2C_ERR_NOT_INITIALIZED;
#endif
        if (!bus_ready) {

            int status = i2c2_init();

            if (status != I2C_OK) {
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
                telemetry[TELEMETRY_TEMP1_STATUS] = (uint32_t)status;
                telemetry[TELEMETRY_TEMP2_STATUS] = (uint32_t)status;
                telemetry[TELEMETRY_BARO_STATUS] = (uint32_t)status;
                telemetry[TELEMETRY_IMU_STATUS] = (uint32_t)status;
#endif

                print_error("I2C2", "initialization", status, 0);

            } else {

                bus_ready = 1;

                if (!addresses_reported) {
                    
                    report_address(THERMOMETER_1_ADDRESS);
                    report_address(THERMOMETER_2_ADDRESS);

                    report_address(BAROMETER_1_ADDRESS);
                    report_address(BAROMETER_1_ADDRESS ^ 1U);
                    report_address(IMU_1_ADDRESS);
                    report_address(IMU_1_ADDRESS ^ 1U);

                    addresses_reported = 1;
                }

            }
        }

        if (bus_ready) {

            int thermometer_1_status = poll_thermometer(
                THERMOMETER_1_ADDRESS, "thermometer_1", "Temperature 1: ",
                "Thermometer 1: not ready!\n", &thermometer_1_ready);
            int thermometer_2_status = poll_thermometer(
                THERMOMETER_2_ADDRESS, "thermometer_2", "Temperature 2: ",
                "Thermometer 2: not ready!\n", &thermometer_2_ready);

            int barometer_status = poll_barometer(&barometer);
            int imu_status = poll_imu(&imu);
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
            telemetry[TELEMETRY_TEMP1_STATUS] = (uint32_t)thermometer_1_status;
            telemetry[TELEMETRY_TEMP2_STATUS] = (uint32_t)thermometer_2_status;
            telemetry[TELEMETRY_BARO_STATUS] = (uint32_t)barometer_status;
            telemetry[TELEMETRY_IMU_STATUS] = (uint32_t)imu_status;
#endif

            uart_printf("\n");

            if (bus_failed(thermometer_1_status) || bus_failed(thermometer_2_status) ||
                bus_failed(barometer_status) ||
                bus_failed(imu_status)) {

                bus_ready = 0;

                thermometer_1_ready = 0;
                thermometer_2_ready = 0;

                barometer.initialized = 0;
                imu.initialized = 0;

            }
        }

#if defined(CUBESAT_AVIONICS_SPI_SLAVE)

        telemetry[TELEMETRY_COUNTER] = ++debug_telemetry_samples;
        telemetry[TELEMETRY_TIME_MS] = uptime_ms();

        telemetry_response(0);

        payload_spi_set_pending(1);

        service_spi();
#else
        delay_ms(AVIONICS_STANDALONE_POLL_INTERVAL_MS);
#endif
    }
}
