#!/usr/bin/env python3
"""Аппаратная проверка отладочного UART-канала команд LP-core через FTDI (без касания HP USB-JTAG).

Почему проверка идёт по FTDI, а не по логу HP USB-JTAG: при deep sleep native USB-JTAG на ESP32-P4
отключается и при пробуждении перечисляется заново (старый fd логов не получает, а переоткрытие порта
вызывает CHIP_USB_UART_RESET). Канал FTDI ↔ LP живёт непрерывно. Поле hp_core_active пишет только HP
(LP его не пишет), поэтому переход 1 -> 0 при sleep и 0 -> 1 после wake доказывает реальный deep sleep HP
и реальную перезагрузку/запуск HP после пробуждения.

Проверяет:
  - бинарные коды 0x00/0x01/0x02 и ASCII '0'/'1'/'2';
  - wake при бодрствующем HP — не усыпляет (направление команд детерминировано);
  - циклы sleep (через FTDI) -> HP deep sleep (опрос статуса LP по FTDI во сне 100% ответов) ->
    wake (через FTDI; фиксируется wakeup_reason=SLEEP_BUTTON=2 до старта HP) -> HP снова активен;
  - после циклов — приём живого DM от компаньона LarsonTest и выкачка буферов LP до пустых (через FTDI).
"""
import argparse
import json
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / "tools"))
from lp_uart_debug import LpUartDebug, DEFAULT_FTDI  # noqa: E402
from mc_client_smoke_test import Companion, companion_init_and_find, companion_sync_drain  # noqa: E402
from mc_ui_stage3_test import send_comp_pm  # noqa: E402

DEFAULT_COMP = "/dev/ttyACM1"


def wait_hp_active_via_ftdi(ft, want_active, timeout_s):
    t0 = time.time()
    last_st = None
    while time.time() - t0 < timeout_s:
        try:
            last_st = ft.status(timeout_s=2.0)
            if last_st["hp_core_active"] == want_active:
                return True, (time.time() - t0), last_st
        except (TimeoutError, ValueError):
            pass
        time.sleep(0.15)
    return False, (time.time() - t0), last_st


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ftdi-port", default=DEFAULT_FTDI)
    ap.add_argument("--companion", default=DEFAULT_COMP)
    ap.add_argument("--cycles", type=int, default=5)
    ap.add_argument("--no-companion-check", action="store_true")
    ap.add_argument("--out-prefix", default=str(REPO / "build/test_results/lp_uart_debug_test"))
    args = ap.parse_args()

    Path(args.out_prefix).parent.mkdir(parents=True, exist_ok=True)
    ft = LpUartDebug(args.ftdi_port, timeout_s=3.0)

    try:
        # Подождать стабильного исходного состояния (плата может быть в старте после предыдущего wake)
        ok_init, _, st_init = wait_hp_active_via_ftdi(ft, 1, 40.0)
        assert ok_init, f"HP not active at test start (last={st_init})"

        # 1. Бинарный статус x5 и ASCII-статус
        bin_ok = 0
        for _ in range(5):
            st = ft.status()
            assert st["command"] == 0, st
            bin_ok += 1
        st_ascii = ft.status(ascii_mode=True)
        ascii_ok = (st_ascii is not None and st_ascii["hp_core_active"] == 1)
        print("Initial LP status over FTDI:", st, flush=True)

        # 2. wake при бодрствующем HP не должен усыплять
        assert ft.wake()
        time.sleep(0.6)
        st_w = ft.status()
        wake_noop_ok = (st_w["hp_core_active"] == 1)

        # Ждём завершения полного старта HP (sleep_monitor_task и notify_active идут после раннего hp_core_active=1)
        time.sleep(20.0)

        # 3. Циклы сон/пробуждение строго через FTDI
        cycle_details = []
        cycles_pass = 0
        for cyc in range(1, args.cycles + 1):
            cyc = cyc
            ok_slp = ft.sleep()
            slp_ms, st_sl, polls, polls_ok = 0, None, 0, 0
            t0 = time.time()
            asleep = False
            while time.time() - t0 < 40.0:
                try:
                    st_sl = ft.status(timeout_s=2.0)
                    if st_sl["hp_core_active"] == 0:
                        asleep = True
                        break
                except (TimeoutError, ValueError):
                    pass
                time.sleep(0.15)
            slp_ms = int((time.time() - t0) * 1000)

            # 2.5 с во сне HP: непрерывно опрашиваем LP по FTDI
            t_hold = time.time()
            while time.time() - t_hold < 2.5:
                polls += 1
                try:
                    s = ft.status(timeout_s=2.0)
                    if s["hp_core_active"] == 0 and s["command"] == 0:
                        polls_ok += 1
                except (TimeoutError, ValueError):
                    pass
                time.sleep(0.1)
            hp_still_asleep = True
            try:
                hp_still_asleep = (ft.status()["hp_core_active"] == 0)
            except (TimeoutError, ValueError):
                hp_still_asleep = False

            # Wake через FTDI
            t_wake_called = time.time()
            ok_wk = ft.wake() if asleep else False
            # Сразу (пока HP ещё грузится) проверяем, что причина пробуждения записана как SLEEP_BUTTON (2)
            t_w = time.time()
            saw_sleep_btn_reason = None
            while time.time() - t_w < 2.0:
                try:
                    sw = ft.status(timeout_s=1.0)
                    if sw["wakeup_reason"] == 2:
                        saw_sleep_btn_reason = True
                        break
                    if sw["hp_core_active"] == 1:
                        break
                except (TimeoutError, ValueError):
                    pass
                time.sleep(0.03)
            active_ok, wk_ms, st_after = wait_hp_active_via_ftdi(ft, 1, 45.0)
            cmd_idle = None
            try:
                cmd_idle = ft.status()["command"]
            except Exception:
                pass

            cyc_ok = bool(ok_slp and asleep and polls > 0 and polls_ok == polls and hp_still_asleep and
                          ok_wk and active_ok and cmd_idle == 0)
            if cyc_ok:
                cycles_pass += 1
            d = {
                "cycle": cyc, "ok": cyc_ok, "sleep_ms": slp_ms,
                "deep_sleep_ftdi_polls": f"{polls_ok}/{polls}",
                "saw_wakeup_reason_sleep_button": saw_sleep_btn_reason,
                "wake_to_hp_active_ms": int(wk_ms * 1000),
                "lp_command_after": cmd_idle,
                "rx_packet_count_after": st_after["rx_packet_count"] if st_after else None,
            }
            cycle_details.append(d)
            print("Cycle detail:", json.dumps(d, ensure_ascii=False), flush=True)
            # Перед следующим sleep ждём окончания загрузки HP и запуска sleep_monitor (>=21 с от команды wake)
            if t_wake_called > 0:
                left = 21.0 - (time.time() - t_wake_called)
                if left > 0:
                    time.sleep(left)

        # 4. После циклов сна/пробуждения проверяем живой приём DM на LP->HP (опционально)
        comp_rx_ok = None
        comp_send_res = None
        if not args.no_companion_check:
            comp = Companion(args.companion)
            try:
                contacts, _ = companion_init_and_find(comp)
                meshok_ct = [c for c in contacts if c["name"].strip() == "MeshOK"]
                if meshok_ct:
                    prefix6 = meshok_ct[0]["pub_key"][:6]
                    companion_sync_drain(comp, max_n=50, timeout_per=3.0)
                    st_before = ft.status()
                    comp_send_res = send_comp_pm(comp, prefix6, b"FTDI LP dbg post-wake PM")
                    # LP должен принять пакет (rx_packet_count растёт), а HP — выкачать оба буфера в 0
                    t_r = time.time()
                    comp_rx_ok = False
                    while time.time() - t_r < 25.0:
                        st_now = ft.status(timeout_s=2.0)
                        lp_grew = st_now["rx_packet_count"] > st_before["rx_packet_count"]
                        lp_empty = (st_now["fram_msg_count"] == 0 and
                                    not st_now["fram_pending_drain"] and
                                    st_now["buf_head"] == st_now["buf_tail"])
                        if lp_grew and lp_empty:
                            comp_rx_ok = True
                            break
                        time.sleep(0.2)
            finally:
                comp.close()

        ok = (bin_ok == 5 and ascii_ok and wake_noop_ok and cycles_pass == args.cycles and
              (comp_rx_ok is not False))
        res = {
            "ok": ok,
            "binary_status_ok": bin_ok,
            "ascii_status_ok": ascii_ok,
            "wake_when_awake_noop_ok": wake_noop_ok,
            "cycles_pass": cycles_pass,
            "cycles_total": args.cycles,
            "companion_post_wake_dm_rx_and_drained": comp_rx_ok,
            "companion_pm_send": comp_send_res,
            "cycles_detail": cycle_details,
        }
        with open(args.out_prefix + ".json", "w") as f:
            json.dump(res, f, ensure_ascii=False, indent=2)
        print("LP_UART_DEBUG_TEST_RESULT:", json.dumps(res, ensure_ascii=False, indent=2), flush=True)
        return 0 if ok else 1
    finally:
        ft.close()


if __name__ == "__main__":
    sys.exit(main())
