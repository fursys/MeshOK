# MeshOK ESP32-P4 — Документация

Документация прошивки и аппаратной платформы MeshOK (портативный LoRa/mesh-терминал на ESP32-P4 с LP-core и протоколом MeshCore). Общее описание проекта — в корневом [README.md](../README.md), аппаратная часть — в [Hardware/README.md](../Hardware/README.md).

---

## Сборка и прошивка
- [BUILD_AND_FLASH.md](BUILD_AND_FLASH.md) — установка ESP-IDF v6.0.1, сборка, первая полная прошивка и обновления `app-flash`, конфигурация профилей.
- [PINOUT.md](PINOUT.md) — распределение GPIO по периферии, ограничения линий UART/GPS/C6.

## Железо и питание
- [power_measurement_report.md](power_measurement_report.md) — замеры потребления платы по данным AXP202 (сон, трафик, headless, UI) и расчёт автономности для батареи 5000 мА·ч.

## Архитектура и LP-core
- [ARCHITECTURE.md](ARCHITECTURE.md) — общая архитектура проекта и модель HP-core + LP-core.
- [LP_CORE.md](LP_CORE.md) — устройство и ограничения прошивки LP-core (ULP RISC-V).
- [SHARED_MEMORY.md](SHARED_MEMORY.md) — карта разделяемой памяти HP ↔ LP.
- [LIST_RENDERING_FIX.md](LIST_RENDERING_FIX.md) — инварианты виртуализированных списков LVGL (`ListCore`).

## Протокол, хранение и контакты
- [MESSAGE_FLOW.md](MESSAGE_FLOW.md) — поток сообщений, IPC, буферизация и сон.
- [ACK_DEFERRED.md](ACK_DEFERRED.md) — механизм подтверждений (ACK) и отложенной доставки.
- [FRAM.md](FRAM.md) — хранилище FRAM (MB85RS2MT), ACL и proxy-write.
- [CONTACT_MANAGEMENT.md](CONTACT_MANAGEMENT.md) — автодобавление контактов, фильтр ADVERT на LP, LRU-вытеснение.
- [REGION_CLIENT.md](REGION_CLIENT.md) — регионы и Message Retention.
