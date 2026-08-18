# NIUERA XEH-40K-TX-03 Controller (IL-80)

STM32F107VC firmware plus a Python/Tkinter PC monitor for a **Voltage Source Control
Module** that drives and monitors up to 60 **NIUERA XEH-40K-TX-03** 40 kW DC charging
modules over CAN — the higher-power sibling of
[`niuera-xeh30k-il50-controller`](https://github.com/mrnikitavasilenko-del/niuera-xeh30k-il50-controller),
sharing the same control board and dual-display UI, retuned for NIUERA's specs.

## Hardware

- **MCU**: STM32F107VCT6 (Cortex-M3, 72 MHz)
- Dual display: OLED (SSD1306, live setpoints/status) + e-paper (200×200, fault-code
  history) + 5-button input
- CAN1: module bus (125 kbps, 29-bit extended IDs) · CAN2: PC monitoring bridge

## Electrical envelope

| | |
|---|---|
| Output voltage | 150–1000 V DC |
| High-voltage mode (>500 V) | 5–160 A, 40 A/module |
| Low-voltage mode (≤500 V) | 5–266 A, 80 A/module |
| Power cap | 80 kW (2-module system) |
| Module watchdog | self-shuts after 10 s without a CAN command |

## Protocol

Wire-identical to the IL-50/CS60 protocol (same packed CAN-ID struct, same command set) —
the module driver (`psu_control.c`) is reused as-is, with limits and power caps retuned for
the NIUERA module. Full command table and status-bit layout are documented in the firmware
source comments.

## Build

**Firmware** — open `VSource_80/` in **STM32CubeIDE** (`.project`/`.cproject`/`.mxproject`
included) and build, or run `make` from the generated `Debug` directory. Peripheral config:
`VSource_80.ioc`.

**PC monitor**:
```bash
cd pc_app
python main.py --simulate   # simulator mode, no hardware needed
python main.py              # real mode
```

## Layout

- `VSource_80/Core/`, `VSource_80/Drivers/` — firmware (superloop, displays, CAN protocol
  driver, buttons)
- `pc_app/` — Python/Tkinter monitoring app (`protocol.py`, `psu_model.py`, `ui/`)
