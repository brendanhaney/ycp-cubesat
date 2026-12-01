/**
******************************************************************************
* @file    main.c
* @author  GPM Application Team
*
******************************************************************************
* @attention
*
* Copyright (c) 2023 STMicroelectronics.
* All rights reserved.
*
* This software is licensed under terms that can be found in the LICENSE file
* in the root directory of this software component.
* If no LICENSE file comes with this software, it is provided AS-IS.
*
******************************************************************************
*/

#include <stdint.h>
#include <string.h>

#include "stm32n6xx_hal.h"
#include "ff.h"
#include "diskio.h"
#include "storage.h"
#include "config.h"
#include "app.h"

static SD_HandleTypeDef hsd2 = {0};
static volatile int sd_result;
static int sd_io_fault;
#if PAYLOAD_STORAGE_STARTUP_TESTS
static uint8_t debug_sd_sector0[512];
static DIR debug_fat_dir;
static FILINFO debug_fat_entry;
static FIL debug_fat_file;
static char debug_fat_file_data[65];
#endif

char debug_fat_names[8][13] = {0};

volatile uint32_t debug_sd_init_status = 0xFFFFFFFFU;
volatile uint32_t debug_sd_info_status = 0xFFFFFFFFU;
volatile uint32_t debug_sd_read_status = 0xFFFFFFFFU;
volatile uint32_t debug_sd_read_error = 0xFFFFFFFFU;
/* Legacy names retained for debugger scripts; these report the configured
 * bus-width operation, which now uses the reliable one-bit mode. */
volatile uint32_t debug_sd_4bit_status = 0xFFFFFFFFU;
volatile uint32_t debug_sd_4bit_error = 0xFFFFFFFFU;
volatile uint32_t debug_fat_open_status = 0xFFFFFFFFU;
volatile uint32_t debug_fat_read_status = 0xFFFFFFFFU;
volatile uint32_t debug_fat_close_status = 0xFFFFFFFFU;
volatile uint32_t debug_fat_file_open = 0xFFFFFFFFU;
volatile uint32_t debug_fat_file_read = 0xFFFFFFFFU;
volatile uint32_t debug_fat_file_close = 0xFFFFFFFFU;
volatile uint32_t debug_fat_write_open = 0xFFFFFFFFU;
volatile uint32_t debug_fat_write_result = 0xFFFFFFFFU;
volatile uint32_t debug_fat_write_bytes = 0;
volatile uint32_t debug_fat_write_close = 0xFFFFFFFFU;
volatile uint32_t debug_fat_write_done = 0;
volatile uint32_t debug_fat_file_bytes = 0;
volatile uint32_t debug_fat_entries = 0;
volatile uint32_t debug_sd_error = 0;
volatile uint32_t debug_sd_clock_hz = 0;
volatile uint32_t debug_sd_blocks = 0;
volatile uint32_t debug_sd_block_size = 0;
volatile uint32_t debug_fatfs_writes = 0;
volatile uint32_t debug_fatfs_write_error = 0;
volatile uint32_t debug_fatfs_card_state = 0;

void HAL_SD_MspInit(SD_HandleTypeDef *hsd) {
    if (hsd->Instance != SDMMC2)
        return;

    HAL_PWREx_EnableVddIO5();

    __HAL_RCC_SDMMC2_CLK_ENABLE();
    __HAL_RCC_SDMMC2_CLK_SLEEP_ENABLE();
    __HAL_RCC_GPIOC_CLK_ENABLE();
    __HAL_RCC_GPIOE_CLK_ENABLE();

    GPIO_InitTypeDef gpio = {0};
    gpio.Mode = GPIO_MODE_AF_PP;
    gpio.Pull = GPIO_PULLUP;
    gpio.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    gpio.Alternate = GPIO_AF11_SDMMC2;

    gpio.Pin = GPIO_PIN_0 | GPIO_PIN_2 | GPIO_PIN_3 | GPIO_PIN_4 | GPIO_PIN_5;
    HAL_GPIO_Init(GPIOC, &gpio);

    gpio.Pin = GPIO_PIN_4;
    HAL_GPIO_Init(GPIOE, &gpio);
    HAL_NVIC_EnableIRQ(SDMMC2_IRQn);
}

static void SDMMC2_ReadOnlyTest(void) {
    HAL_SD_CardInfoTypeDef info = {0};

    debug_sd_clock_hz = HAL_RCCEx_GetPeriphCLKFreq(RCC_PERIPHCLK_SDMMC2);

    hsd2.Instance = SDMMC2;
    hsd2.Init.ClockEdge = SDMMC_CLOCK_EDGE_RISING;
    hsd2.Init.ClockPowerSave = SDMMC_CLOCK_POWER_SAVE_DISABLE;
    hsd2.Init.BusWide = SDMMC_BUS_WIDE_1B;
    hsd2.Init.HardwareFlowControl = SDMMC_HARDWARE_FLOW_CONTROL_DISABLE;
    hsd2.Init.ClockDiv = PAYLOAD_SD_CLOCK_DIV;

    debug_sd_init_status = HAL_SD_Init(&hsd2);
    debug_sd_error = hsd2.ErrorCode;

    if (debug_sd_init_status == HAL_OK) {
        debug_sd_info_status = HAL_SD_GetCardInfo(&hsd2, &info);

        if (debug_sd_info_status == HAL_OK) {
            debug_sd_blocks = info.LogBlockNbr;
            debug_sd_block_size = info.LogBlockSize;
        }
    }
#if PAYLOAD_STORAGE_STARTUP_TESTS
    if (debug_sd_info_status == HAL_OK) {
        debug_sd_read_status = HAL_SD_ReadBlocks(&hsd2, debug_sd_sector0, 8192, 1, PAYLOAD_SD_IO_TIMEOUT_MS);

        debug_sd_read_error = hsd2.ErrorCode;
    }
#endif
    if (debug_sd_info_status == HAL_OK) {
#if PAYLOAD_SD_BUS_WIDTH == 4
        debug_sd_4bit_status = HAL_SD_ConfigWideBusOperation(&hsd2, SDMMC_BUS_WIDE_4B);
#else
        debug_sd_4bit_status = HAL_SD_ConfigWideBusOperation(&hsd2, SDMMC_BUS_WIDE_1B);
#endif

        debug_sd_4bit_error = hsd2.ErrorCode;

#if PAYLOAD_STORAGE_STARTUP_TESTS
        // Read again only if the bus configuration succeeded.
        if (debug_sd_4bit_status == HAL_OK) {
            debug_sd_read_status = HAL_SD_ReadBlocks(&hsd2, debug_sd_sector0, 8192, 1, PAYLOAD_SD_IO_TIMEOUT_MS);

            debug_sd_read_error = hsd2.ErrorCode;
        }
#endif
    }
}

static FATFS debug_fatfs;
#define SD_SECTOR_BYTES 512U
#define SD_BATCH_SECTORS (PAYLOAD_SD_BATCH_BYTES / SD_SECTOR_BYTES)
static uint8_t fatfs_sector_buffer[PAYLOAD_SD_BATCH_BYTES] __attribute__((aligned(32)));

volatile uint32_t debug_fatfs_mount_status = 0xFFFFFFFFU;
volatile uint32_t debug_fatfs_reads = 0;
volatile uint32_t debug_fatfs_read_error = 0;
volatile uint32_t debug_sd_write_batches;

void SDMMC2_IRQHandler(void) {
    if (hsd2.Instance->STA & (SDMMC_FLAG_DCRCFAIL | SDMMC_FLAG_DTIMEOUT |
                             SDMMC_FLAG_RXOVERR | SDMMC_FLAG_TXUNDERR))
        sd_result = -1;
    HAL_SD_IRQHandler(&hsd2);
    __SEV();
}

void HAL_SD_TxCpltCallback(SD_HandleTypeDef *hsd) {
    if (hsd == &hsd2 && !sd_result)
        sd_result = hsd->ErrorCode ? -1 : 1;
}

void HAL_SD_RxCpltCallback(SD_HandleTypeDef *hsd) {
    HAL_SD_TxCpltCallback(hsd);
}

void HAL_SD_ErrorCallback(SD_HandleTypeDef *hsd) {
    if (hsd == &hsd2)
        sd_result = -1;
}

DSTATUS disk_status(BYTE pdrv) {
    if (pdrv != 0 || sd_io_fault || debug_sd_init_status != HAL_OK || debug_sd_4bit_status != HAL_OK)
        return STA_NOINIT;

    return 0;
}

DSTATUS disk_initialize(BYTE pdrv) {
    /* SDMMC2 is initialized by SDMMC2_ReadOnlyTest(). */
    return disk_status(pdrv);
}

static int sd_transfer(DWORD sector, UINT count, int write) {
    sd_result = 0;
    __DSB();
    const HAL_StatusTypeDef status = write ?
        HAL_SD_WriteBlocks_DMA(&hsd2, fatfs_sector_buffer, sector, count) :
        HAL_SD_ReadBlocks_DMA(&hsd2, fatfs_sector_buffer, sector, count);
    if (status == HAL_OK) {
        const uint32_t start = HAL_GetTick();
        while (!sd_result && (uint32_t)(HAL_GetTick() - start) < PAYLOAD_SD_IO_TIMEOUT_MS) {
            payload_service_background();
            if (!sd_result)
                __WFE();
        }
        __DMB();
        if (sd_result > 0)
            return 0;
    }
    uint32_t error = hsd2.ErrorCode;
    if (status == HAL_OK && !sd_result)
        error |= HAL_SD_ERROR_TIMEOUT;
    if (hsd2.Instance->IDMACTRL || hsd2.State == HAL_SD_STATE_BUSY) {
        HAL_NVIC_DisableIRQ(SDMMC2_IRQn);
        const HAL_StatusTypeDef abort_status = HAL_SD_Abort_IT(&hsd2);
        HAL_NVIC_ClearPendingIRQ(SDMMC2_IRQn);
        HAL_NVIC_EnableIRQ(SDMMC2_IRQn);
        if (abort_status != HAL_OK)
            sd_io_fault = 1;
    }
    hsd2.ErrorCode |= error;
    return -1;
}

static DRESULT SDMMC2_WaitReady(void) {
    uint32_t start = HAL_GetTick();

    while ((HAL_GetTick() - start) < PAYLOAD_SD_READY_TIMEOUT_MS) {
        debug_fatfs_card_state = HAL_SD_GetCardState(&hsd2);

        if (debug_fatfs_card_state == HAL_SD_CARD_TRANSFER)
            return RES_OK;

        if (debug_fatfs_card_state == HAL_SD_CARD_ERROR ||
            debug_fatfs_card_state == HAL_SD_CARD_DISCONNECTED)
            return RES_ERROR;
        const uint32_t now = HAL_GetTick();
        do {
            payload_service_background();
            __WFE();
        } while (HAL_GetTick() == now);
    }

    return RES_ERROR;
}

static DRESULT check_transfer(BYTE pdrv, const void *buff, DWORD sector, UINT count) {
    if (pdrv != 0 || buff == NULL || count == 0)
        return RES_PARERR;

    if (disk_status(pdrv) != 0)
        return RES_NOTRDY;

    if (sector >= debug_sd_blocks || count > debug_sd_blocks - sector)
        return RES_PARERR;

    return RES_OK;
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, DWORD sector, UINT count) {
    const DRESULT status = check_transfer(pdrv, buff, sector, count);
    if (status != RES_OK)
        return status;
    while (count) {
        const UINT blocks = count > SD_BATCH_SECTORS ? SD_BATCH_SECTORS : count;
        if (sd_transfer(sector, blocks, 0)) {
            debug_fatfs_read_error = hsd2.ErrorCode;
            return RES_ERROR;
        }
        const UINT bytes = blocks * SD_SECTOR_BYTES;
        memcpy(buff, fatfs_sector_buffer, bytes);
        debug_fatfs_reads += blocks;
        buff += bytes;
        sector += blocks;
        count -= blocks;
    }
    return RES_OK;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, DWORD sector, UINT count) {
    const DRESULT status = check_transfer(pdrv, buff, sector, count);
    if (status != RES_OK)
        return status;
    while (count) {
        const UINT blocks = count > SD_BATCH_SECTORS ? SD_BATCH_SECTORS : count;
        const UINT bytes = blocks * SD_SECTOR_BYTES;
        memcpy(fatfs_sector_buffer, buff, bytes);
        if (sd_transfer(sector, blocks, 1) || SDMMC2_WaitReady() != RES_OK) {
            debug_fatfs_write_error = hsd2.ErrorCode;
            return RES_ERROR;
        }
        debug_fatfs_writes += blocks;
        debug_sd_write_batches++;
        buff += bytes;
        sector += blocks;
        count -= blocks;
    }

    return RES_OK;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff) {
    if (disk_status(pdrv) != 0)
        return RES_NOTRDY;

    switch (cmd) {
        case CTRL_SYNC:
            return SDMMC2_WaitReady();

        case GET_SECTOR_COUNT:
            if (buff == NULL)
                return RES_PARERR;
            *(DWORD *)buff = debug_sd_blocks;
            return RES_OK;

        case GET_SECTOR_SIZE:
            if (buff == NULL)
                return RES_PARERR;
            *(WORD *)buff = 512;
            return RES_OK;

        default:
            return RES_PARERR;
    }
}

static void FatFs_ReadOnlyMountTest(void) {
    debug_fatfs_mount_status = f_mount(&debug_fatfs, "0:", 1);
}

#if PAYLOAD_STORAGE_STARTUP_TESTS
static void FatFs_ListRootTest(void) {
    if (debug_fatfs_mount_status != FR_OK)
        return;

    debug_fat_open_status = f_opendir(&debug_fat_dir, "0:/");

    if (debug_fat_open_status != FR_OK)
        return;

    for (uint32_t i = 0; i < 8; i++) {
        debug_fat_read_status = f_readdir(&debug_fat_dir, &debug_fat_entry);

        if (debug_fat_read_status != FR_OK)
            break;

        if (debug_fat_entry.fname[0] == '\0')
            break;

        strncpy(debug_fat_names[i], debug_fat_entry.fname, 12);

        debug_fat_names[i][12] = '\0';
        debug_fat_entries++;
    }

    debug_fat_close_status = f_closedir(&debug_fat_dir);
}

static void FatFs_ReadFileTest(void) {
    UINT bytes_read = 0;

    if (debug_fatfs_mount_status != FR_OK)
        return;

    debug_fat_file_open = f_open(&debug_fat_file, "0:/LICENC~1.BRO", FA_READ);

    if (debug_fat_file_open != FR_OK)
        return;

    debug_fat_file_read = f_read(&debug_fat_file, debug_fat_file_data, 64, &bytes_read);

    debug_fat_file_bytes = bytes_read;
    debug_fat_file_data[bytes_read] = '\0';

    debug_fat_file_close = f_close(&debug_fat_file);
}

static void FatFs_WriteTest(void) {
    FIL file;
    UINT bytes_written = 0;

    static const char message[] = "CubeSat STM32N657\r\n"
#if PAYLOAD_SD_BUS_WIDTH == 4
                                  "SDMMC2 4-bit storage test\r\n";
#else
                                  "SDMMC2 1-bit storage test\r\n";
#endif

    /* Create or overwrite our test file */
    debug_fat_write_open = f_open(&file, "0:/CSAT.TXT", FA_CREATE_ALWAYS | FA_WRITE);

    if (debug_fat_write_open != FR_OK) {
        debug_fat_write_done = 1;
        return;
    }

    /* Write text to the file */
    debug_fat_write_result = f_write(&file, message, sizeof(message) - 1, &bytes_written);

    debug_fat_write_bytes = bytes_written;

    /* Close file and commit changes */
    debug_fat_write_close = f_close(&file);

    debug_fat_write_done = 1;
}

#endif

void payload_storage_init(void) {
    SDMMC2_ReadOnlyTest();
    FatFs_ReadOnlyMountTest();
#if PAYLOAD_STORAGE_STARTUP_TESTS
    FatFs_ListRootTest();
    FatFs_ReadFileTest();
    FatFs_WriteTest();
#endif
}
