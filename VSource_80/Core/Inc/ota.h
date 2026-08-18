#ifndef INC_OTA_H_
#define INC_OTA_H_

#include <stdint.h>

/* Flash layout:
 *   0x08000000 – 0x0801FFFF  pages  0–63  128 KB  приложение
 *   0x08020000 – 0x0803DFFF  pages 64–126 126 KB  OTA staging
 *   0x0803F800 – 0x0803FFFF  page  127      2 KB  настройки */
#define OTA_STAGING_ADDR        0x08020000UL
#define OTA_STAGING_PAGE_FIRST  64u
#define OTA_STAGING_PAGE_COUNT  63u
#define OTA_STAGING_SIZE        ((uint32_t)OTA_STAGING_PAGE_COUNT * 2048u)
#define OTA_MAX_APP_SIZE        (128u * 1024u)
#define OTA_PAGE_SIZE           2048u

/* CAN команды OTA (PC→плата через CAN-2) */
#define CMD_OTA_START   0x30u
#define CMD_OTA_DATA    0x31u
#define CMD_OTA_COMMIT  0x32u
/* Ответ платы (плата→PC) */
#define CMD_OTA_ACK     0x33u

/* Значения поля status в CMD_OTA_ACK */
#define OTA_STATUS_OK           0u   /* операция выполнена / готово к приёму */
#define OTA_STATUS_BUSY_ERASE   1u   /* стирание в процессе, ждите */
#define OTA_STATUS_NAK_SIZE     2u   /* размер прошивки > OTA_MAX_APP_SIZE */
#define OTA_STATUS_NAK_CRC      3u   /* CRC не совпала */
#define OTA_STATUS_NAK_WRITE    4u   /* ошибка записи flash */
#define OTA_STATUS_NAK_STATE    5u   /* неверное состояние OTA */

typedef enum {
    OTA_IDLE = 0,
    OTA_PENDING_ERASE,
    OTA_RECEIVING,
    OTA_PENDING_COMMIT,
} OTAState_t;

extern volatile OTAState_t ota_state;
extern uint32_t ota_total_size;
extern uint32_t ota_expected_crc;

void OTA_SendAck(uint8_t status);
void OTA_EraseStaging(void);
void OTA_WriteChunk(uint32_t offset, const uint8_t *data);
int  OTA_VerifyCRC(void);

/* Финальная функция: работает из RAM (.RamFunc).
 * Стирает pages 0..N приложения, копирует staging → приложение, сбрасывает МК.
 * После вызова возврата нет. */
__attribute__((section(".RamFunc"), noinline))
void OTA_ApplyAndReset(uint32_t size);

#endif /* INC_OTA_H_ */
