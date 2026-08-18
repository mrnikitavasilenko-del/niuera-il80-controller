#include "ota.h"
#include "main.h"
#include "can.h"
#include <string.h>

/* ── Состояние OTA ────────────────────────────────────────────────────────── */

volatile OTAState_t ota_state      = OTA_IDLE;
uint32_t            ota_total_size = 0;
uint32_t            ota_expected_crc = 0;

/* Буфер для постраничного копирования (2 KB, в RAM как file-scope static) */
static uint8_t ota_page_buf[OTA_PAGE_SIZE];

/* ── CAN-2 адреса для ACK ─────────────────────────────────────────────────── */
#define OTA_BOARD_ADDR   0xAAu
#define OTA_MONITOR_ADDR 0xF0u

/* Компонует 29-битный Extended ID из полей (same layout as CanId_t in psu_control.c) */
static inline uint32_t ota_make_can_id(uint8_t src, uint8_t dst, uint8_t cmd) {
    return ((uint32_t)(src & 0xFFu))
         | ((uint32_t)(dst & 0xFFu) << 8)
         | ((uint32_t)(cmd & 0x3Fu) << 16)
         | ((uint32_t)0x0Au        << 22);   /* device = 0x0A (individual) */
}

/* ── OTA_SendAck ──────────────────────────────────────────────────────────── */

void OTA_SendAck(uint8_t status) {
    CAN_TxHeaderTypeDef tx = {0};
    tx.ExtId              = ota_make_can_id(OTA_BOARD_ADDR, OTA_MONITOR_ADDR, CMD_OTA_ACK);
    tx.IDE                = CAN_ID_EXT;
    tx.RTR                = CAN_RTR_DATA;
    tx.DLC                = 8;
    tx.TransmitGlobalTime = DISABLE;

    uint8_t data[8] = {0};
    data[0] = status;

    uint32_t mb;
    if (HAL_CAN_GetTxMailboxesFreeLevel(&hcan2) > 0)
        HAL_CAN_AddTxMessage(&hcan2, &tx, data, &mb);
}

/* ── OTA_EraseStaging ─────────────────────────────────────────────────────── */
/* Вызывается из superloop. Стирает staging-область (pages 64–126).
 * Во время стирания каждой страницы flash-шина занята (~20 мс/страница);
 * CAN-периферия продолжает работать аппаратно, ISR обслуживается между страницами. */

void OTA_EraseStaging(void) {
    FLASH_EraseInitTypeDef erase = {0};
    uint32_t page_err = 0;

    erase.TypeErase   = FLASH_TYPEERASE_PAGES;
    erase.PageAddress = OTA_STAGING_ADDR;
    erase.NbPages     = OTA_STAGING_PAGE_COUNT;

    HAL_FLASH_Unlock();
    HAL_FLASHEx_Erase(&erase, &page_err);
    HAL_FLASH_Lock();
}

/* ── OTA_WriteChunk ───────────────────────────────────────────────────────── */
/* Вызывается из CAN-2 ISR. Пишет 4 байта в staging по смещению offset.
 * Запись одного слова (~80 мкс с учётом двух half-word) допустима в ISR:
 * CAN-периферия буферизует входящие фреймы аппаратно. */

void OTA_WriteChunk(uint32_t offset, const uint8_t *data) {
    if (offset + 4u > OTA_STAGING_SIZE) {
        OTA_SendAck(OTA_STATUS_NAK_WRITE);
        return;
    }

    uint32_t addr = OTA_STAGING_ADDR + offset;
    uint32_t word = (uint32_t)data[0]
                  | ((uint32_t)data[1] << 8)
                  | ((uint32_t)data[2] << 16)
                  | ((uint32_t)data[3] << 24);

    HAL_FLASH_Unlock();
    HAL_StatusTypeDef st = HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD, addr, word);
    HAL_FLASH_Lock();

    OTA_SendAck(st == HAL_OK ? OTA_STATUS_OK : OTA_STATUS_NAK_WRITE);
}

/* ── CRC32 (алгоритм zlib/pkzip, совместим с Python zlib.crc32) ──────────── */

static uint32_t crc32_table[256];
static uint8_t  crc32_table_ready = 0;

static void crc32_init(void) {
    for (uint32_t i = 0; i < 256u; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++)
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        crc32_table[i] = c;
    }
    crc32_table_ready = 1;
}

static uint32_t crc32_compute(const uint8_t *buf, uint32_t len) {
    if (!crc32_table_ready) crc32_init();
    uint32_t crc = 0xFFFFFFFFu;
    while (len--) {
        crc = crc32_table[(crc ^ *buf++) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

/* ── OTA_VerifyCRC ────────────────────────────────────────────────────────── */

int OTA_VerifyCRC(void) {
    if (ota_total_size == 0 || ota_total_size > OTA_STAGING_SIZE) return 0;
    uint32_t crc = crc32_compute((const uint8_t*)OTA_STAGING_ADDR, ota_total_size);
    return (crc == ota_expected_crc) ? 1 : 0;
}

/* ── OTA_ApplyAndReset ────────────────────────────────────────────────────── */
/* КРИТИЧНО: функция целиком в .RamFunc — выполняется из RAM.
 * Использует только прямую работу с регистрами flash (без HAL).
 * Стирает pages 0..N приложения, копирует staging → 0x08000000, сбрасывает МК.
 * После вызова возврата нет.
 *
 * Алгоритм: для каждой страницы — читаем из staging в page_buf (RAM),
 * стираем страницу приложения, пишем из page_buf в приложение. */

__attribute__((section(".RamFunc"), noinline))
void OTA_ApplyAndReset(uint32_t size) {
    __disable_irq();

    /* Разблокировка flash */
    if (FLASH->CR & FLASH_CR_LOCK) {
        FLASH->KEYR = 0x45670123UL;
        FLASH->KEYR = 0xCDEF89ABUL;
    }

    uint32_t n_pages = (size + OTA_PAGE_SIZE - 1u) / OTA_PAGE_SIZE;

    for (uint32_t page = 0; page < n_pages; page++) {
        uint32_t staging_base = OTA_STAGING_ADDR + page * OTA_PAGE_SIZE;
        uint32_t app_base     = 0x08000000UL    + page * OTA_PAGE_SIZE;
        uint32_t bytes_page   = (page == n_pages - 1u)
                                ? (size - page * OTA_PAGE_SIZE)
                                : OTA_PAGE_SIZE;

        /* 1. Читаем страницу из staging в RAM-буфер
         *    (flash НЕ занята — идёт только чтение, не стирание/запись) */
        for (uint32_t b = 0; b < bytes_page; b++)
            ota_page_buf[b] = *((volatile uint8_t*)(staging_base + b));

        /* Дополняем до чётного числа half-word */
        if (bytes_page & 1u)
            ota_page_buf[bytes_page] = 0xFFu;

        /* 2. Стираем страницу приложения
         *    (flash занята; CPU выполняется из RAM — не блокируется) */
        FLASH->CR |= FLASH_CR_PER;
        FLASH->AR  = app_base;
        FLASH->CR |= FLASH_CR_STRT;
        while (FLASH->SR & FLASH_SR_BSY);
        FLASH->CR &= ~FLASH_CR_PER;

        /* 3. Пишем RAM-буфер в страницу приложения (half-word за раз) */
        FLASH->CR |= FLASH_CR_PG;
        uint32_t n_hw = (bytes_page + 1u) / 2u;
        volatile uint16_t *dst = (volatile uint16_t*)app_base;
        uint16_t          *src = (uint16_t*)ota_page_buf;
        for (uint32_t hw = 0; hw < n_hw; hw++) {
            dst[hw] = src[hw];
            while (FLASH->SR & FLASH_SR_BSY);
        }
        FLASH->CR &= ~FLASH_CR_PG;
    }

    /* Блокировка flash */
    FLASH->CR |= FLASH_CR_LOCK;

    /* Программный сброс МК: VECTKEY | SYSRESETREQ */
    __DSB();
    SCB->AIRCR = (0x5FAUL << 16) | (1UL << 2);
    __DSB();
    while (1);
}
