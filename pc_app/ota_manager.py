"""OTA firmware update manager for ИЛ-80 board (STM32F107 via CAN-2)."""
import threading
import time
import zlib
from typing import Callable

import protocol
from applog import app_log

_STM32_FLASH_BASE = 0x08000000      # начало flash STM32F107
_STM32_MAX_FLASH  = 256 * 1024      # 256 KB — максимальный размер flash

def _load_hex(path: str) -> bytearray:
    """Парсит Intel HEX файл и возвращает бинарный образ, начиная с 0x08000000.
    Поддерживает тип 04 (Extended Linear Address) — стандартный для STM32 HEX."""
    mem: dict[int, int] = {}
    upper = 0  # старшие 16 бит адреса (от record type 04)

    with open(path, 'r', errors='replace') as f:
        for lineno, line in enumerate(f, 1):
            line = line.strip()
            if not line or line[0] != ':':
                continue
            try:
                raw    = bytes.fromhex(line[1:])
            except ValueError:
                raise ValueError(f'Intel HEX: некорректная строка {lineno}: {line!r}')

            count  = raw[0]
            addr16 = (raw[1] << 8) | raw[2]
            rtype  = raw[3]
            data   = raw[4:4 + count]

            if rtype == 0x00:   # Data
                base = (upper << 16) | addr16
                for i, b in enumerate(data):
                    mem[base + i] = b
            elif rtype == 0x01: # EOF
                break
            elif rtype == 0x04: # Extended Linear Address
                upper = (data[0] << 8) | data[1]
            # типы 02, 03, 05 — игнорируем (для STM32 не нужны)

    if not mem:
        raise ValueError('Intel HEX: не найдено ни одного блока данных')

    # Извлекаем только то, что попадает во flash (0x08000000 … +256 KB)
    flash_addrs = [a for a in mem if _STM32_FLASH_BASE <= a < _STM32_FLASH_BASE + _STM32_MAX_FLASH]
    if not flash_addrs:
        raise ValueError('Intel HEX: в файле нет данных для flash 0x08000000')

    end    = max(flash_addrs) + 1
    length = end - _STM32_FLASH_BASE
    result = bytearray(b'\xFF' * length)
    for addr, byte in mem.items():
        if _STM32_FLASH_BASE <= addr < end:
            result[addr - _STM32_FLASH_BASE] = byte

    # Отрезаем хвост из 0xFF (CubeIDE дополняет страницу до границы)
    while len(result) > 4 and result[-4:] == b'\xFF\xFF\xFF\xFF':
        del result[-4:]

    return result


CHUNK_SIZE     = 4       # байт данных на кадр CMD_OTA_DATA
ACK_TIMEOUT    = 2.0     # с — таймаут ожидания ACK на один чанк
ERASE_TIMEOUT  = 30.0    # с — таймаут стирания staging (63 стр × ~20 мс = ~1.3 с, берём с запасом)
COMMIT_TIMEOUT = 10.0    # с — таймаут после CMD_OTA_COMMIT (верификация + перезагрузка)
MAX_RETRIES    = 3       # повторных попыток на чанк при NAK/таймауте


class OTAManager:
    """Выполняет прошивку ИЛ-80 платы по CAN-2 в фоновом потоке.

    progress_cb(phase: str, value: int) вызывается из фонового потока:
      phase='erasing'     value=0      — стирание staging
      phase='transferring' value=0-100 — передача прошивки
      phase='verifying'   value=99     — CRC + запись
      phase='done'        value=100    — успешно
      phase='error'       value=0      — строка ошибки передаётся как второй аргумент
    """

    def __init__(self, model):
        self._model     = model
        self._thread    = None
        self._cancelled = False

    def start(self, binary_path: str, progress_cb: Callable):
        """Запускает OTA в фоновом потоке."""
        self._cancelled = False
        self._thread = threading.Thread(
            target=self._run,
            args=(binary_path, progress_cb),
            daemon=True,
            name='OTA-thread',
        )
        self._thread.start()

    def cancel(self):
        """Запрашивает остановку OTA (асинхронно)."""
        self._cancelled = True

    # ── Внутренняя логика ──────────────────────────────────────────────────

    def _run(self, binary_path: str, progress_cb: Callable):
        try:
            self._do_ota(binary_path, progress_cb)
        except Exception as exc:
            app_log.log('OTA', f'Исключение: {exc}')
            progress_cb('error', str(exc))
        finally:
            self._model.set_ota_callback(None)

    def _do_ota(self, binary_path: str, progress_cb: Callable):
        # ── 1. Читаем файл ────────────────────────────────────────────────
        if binary_path.lower().endswith('.hex'):
            firmware = _load_hex(binary_path)
        else:
            with open(binary_path, 'rb') as f:
                firmware = bytearray(f.read())

        # Выравниваем до кратного 4 нулями (flash-слово = 4 байта)
        while len(firmware) % 4:
            firmware.append(0xFF)

        total_size = len(firmware)
        crc32_val  = zlib.crc32(bytes(firmware)) & 0xFFFFFFFF

        app_log.log('OTA', f'Файл: {binary_path}')
        app_log.log('OTA', f'Размер: {total_size} байт, CRC32: {crc32_val:#010x}')

        # ── 2. Регистрируем ACK-callback ──────────────────────────────────
        ack_event  = threading.Event()
        ack_status = [0]

        def on_ack(status: int):
            ack_status[0] = status
            ack_event.set()

        self._model.set_ota_callback(on_ack)

        # ── 3. CMD_OTA_START ──────────────────────────────────────────────
        app_log.log('OTA', 'Отправка CMD_OTA_START')
        can_id, data = protocol.build_ota_start_frame(total_size, crc32_val)
        ack_event.clear()                          # сбрасываем до отправки
        self._model.send_ota_frame(can_id, data)
        progress_cb('erasing', 0)

        # Ждём OTA_STATUS_OK (плата сначала присылает BUSY_ERASE, затем OK после стирания)
        deadline = time.monotonic() + ERASE_TIMEOUT
        got_ready = False
        while time.monotonic() < deadline and not self._cancelled:
            if ack_event.wait(1.0):
                s = ack_status[0]
                ack_event.clear()
                if s == protocol.OTA_STATUS_OK:
                    got_ready = True
                    break
                elif s == protocol.OTA_STATUS_BUSY_ERASE:
                    continue   # ещё стирает — ждём следующего ACK
                else:
                    progress_cb('error', f'CMD_OTA_START: статус {s}')
                    return

        if not got_ready:
            progress_cb('error', 'Таймаут стирания staging')
            return

        app_log.log('OTA', 'Staging готов, начинаем передачу')

        # ── 4. CMD_OTA_DATA (чанки по 4 байта) ───────────────────────────
        n_chunks = total_size // CHUNK_SIZE
        for i in range(n_chunks):
            if self._cancelled:
                progress_cb('error', 'Отменено пользователем')
                return

            offset = i * CHUNK_SIZE
            chunk  = bytes(firmware[offset:offset + CHUNK_SIZE])
            can_id, data = protocol.build_ota_data_frame(offset, chunk)

            success = False
            for attempt in range(MAX_RETRIES):
                ack_event.clear()
                self._model.send_ota_frame(can_id, data)
                if ack_event.wait(ACK_TIMEOUT) and ack_status[0] == protocol.OTA_STATUS_OK:
                    success = True
                    break
                app_log.log('OTA', f'Чанк {i}: попытка {attempt+1} NAK/таймаут')

            if not success:
                progress_cb('error', f'Нет ACK на чанк {i} (offset {offset})')
                return

            if i % 128 == 0 or i == n_chunks - 1:
                pct = int((i + 1) * 100 / n_chunks)
                progress_cb('transferring', pct)
                app_log.log('OTA', f'Передача: {pct}% ({i+1}/{n_chunks})')

        # ── 5. CMD_OTA_COMMIT ─────────────────────────────────────────────
        app_log.log('OTA', 'Отправка CMD_OTA_COMMIT')
        can_id, data = protocol.build_ota_commit_frame()
        ack_event.clear()
        self._model.send_ota_frame(can_id, data)
        progress_cb('verifying', 99)

        # Ждём OTA_STATUS_OK; если плата сбросится до ACK — это тоже успех
        if ack_event.wait(COMMIT_TIMEOUT):
            s = ack_status[0]
            if s == protocol.OTA_STATUS_OK:
                app_log.log('OTA', 'Прошивка применена, плата перезагружается')
                progress_cb('done', 100)
            else:
                progress_cb('error', f'CMD_OTA_COMMIT: статус {s} (CRC-ошибка?)')
        else:
            # Плата перезагрузилась без ACK — допустимо
            app_log.log('OTA', 'Нет ACK на COMMIT (плата уже сбросилась?), считаем успехом')
            progress_cb('done', 100)
