#!/usr/bin/env python3
"""Этап 6 — smoke-проверка сна/пробуждения/headless через FTDI LP UART debug (без открытия HP serial).

Безопасность: команды идут только на FTDI LP UART (GPIO10/GPIO11, GPS не распаян).
HP порт НЕ открывается и не сбрасывается. Проверяет:
  1. N циклов пользовательского sleep (код 0) / wake кнопкой (код 1) по фазам hp_core_active и user_ui_starts.
  2. N сервисных пробуждений BUFFER_FULL (код 3) -> headless -> самостоятельный возврат в deep sleep
     после полного дренажа без единого вызова UI/backlight/display_power (счётчики s6_diag не растут).
  3. Переход headless -> C-user (включение UI в этом же HP-сеансе без перезагрузки HP) при нажатии
     кнопки SLEEP во время headless (код 0 при бодрствующем HP выставляет sleep_button_pending=1, как PEK).
  4. Отмена ухода в сон повторным нажатием кнопки во время quiesce.
"""
import argparse
import json
import time
from pathlib import Path

from lp_uart_debug import LpUartDebug


def wait_hp_phase(lp, target_active, timeout_s, poll_s=0.25):
    t0 = time.monotonic()
    last = None
    while time.monotonic() - t0 < timeout_s:
        try:
            st = lp.status(timeout_s=2.5)
            last = st
            if st["hp_core_active"] == target_active:
                return round(time.monotonic() - t0, 3), st
        except Exception:
            pass
        time.sleep(poll_s)
    raise TimeoutError(f"HP phase {target_active} not reached in {timeout_s}s (last={last})")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--user-cycles", type=int, default=5)
    ap.add_argument("--headless-cycles", type=int, default=5)
    ap.add_argument("--out", default="build/test_results/s6_sleep_smoke.json")
    args = ap.parse_args()

    lp = LpUartDebug()
    out_path = Path(args.out)
    rep = {"started": time.time(), "user_cycles": [], "headless_cycles": [], "checks": {}}
    t_start = time.monotonic()

    def save():
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(rep, indent=2, ensure_ascii=False))

    try:
        lp.flush_rx()
        st = lp.status(timeout_s=5.0)
        if st["hp_core_active"] != 1:
            print("HP asleep at start — waking via FTDI", flush=True)
            lp.wake()
            wait_hp_phase(lp, 1, 30)
        # Ждём готовности UI после старта
        t_ui0 = time.monotonic()
        while time.monotonic() - t_ui0 < 60:
            dx = lp.diag_ext(timeout_s=6.0)
            if dx["user_ui_starts"] >= 1:
                break
            time.sleep(1.0)
        rep["initial_diag"] = {k: v for k, v in dx.items() if k != "raw_words"}
        print("Initial diag:", rep["initial_diag"], flush=True)
        save()

        # 1. Пользовательские циклы sleep/wake
        for c in range(args.user_cycles):
            ui0 = lp.diag_ext(timeout_s=6.0)["user_ui_starts"]
            lp.sleep()
            t_sleep, st_sl = wait_hp_phase(lp, 0, 45)
            time.sleep(2.0)
            st_sl2 = lp.status(timeout_s=3.0)
            still_asleep = (st_sl2["hp_core_active"] == 0)
            lp.wake()
            t_wake, st_wk = wait_hp_phase(lp, 1, 30)
            # Ждём старта UI
            t_ui_w = time.monotonic()
            ui_inc = False
            dx_w = None
            while time.monotonic() - t_ui_w < 45:
                dx_w = lp.diag_ext(timeout_s=6.0)
                if dx_w["user_ui_starts"] >= ui0 + 1:
                    ui_inc = True
                    break
                time.sleep(1.0)
            rec = {
                "cycle": c + 1, "t_sleep_s": t_sleep, "t_wake_s": t_wake,
                "still_asleep_before_wake": still_asleep,
                "ui_restarted": ui_inc, "ui_start_wait_s": round(time.monotonic() - t_ui_w, 2),
                "hp_boots": dx_w["hp_boots"] if dx_w else None,
            }
            rep["user_cycles"].append(rec)
            print("user cycle:", rec, flush=True)
            save()
            if not still_asleep or not ui_inc:
                rep["ok"] = False
                save()
                raise SystemExit("User sleep/wake cycle failed")

        # 2. Сервисные headless BUFFER_FULL циклы — экран/подсветка не включаются
        for c in range(args.headless_cycles):
            if lp.status()["hp_core_active"] != 0:
                lp.sleep()
                wait_hp_phase(lp, 0, 45)
            base_dx = lp.diag_ext(timeout_s=6.0)
            lp.buffer_full_wake()
            t_wake, _ = wait_hp_phase(lp, 1, 25, poll_s=0.2)
            # Ждём самостоятельного возврата в deep sleep (без отправки команды sleep!)
            t_ret0 = time.monotonic()
            dx_end = None
            while time.monotonic() - t_ret0 < 120:
                st_now = lp.status(timeout_s=3.0)
                if st_now["hp_core_active"] == 0:
                    dx_end = lp.diag_ext(timeout_s=6.0)
                    break
                time.sleep(1.0)
            t_total = round(time.monotonic() - t_ret0 + t_wake, 2)
            ok = False
            if dx_end is not None:
                no_ui = (dx_end["user_ui_starts"] == base_dx["user_ui_starts"] and
                         dx_end["backlight_calls"] == base_dx["backlight_calls"] and
                         dx_end["display_power_calls"] == base_dx["display_power_calls"])
                buf_empty = (st_now["fram_msg_count"] == 0 and st_now["fram_pending_drain"] == 0 and
                             st_now["buf_head"] == st_now["buf_tail"])
                hs_inc = (dx_end["headless_starts"] >= base_dx["headless_starts"] + 1)
                ret_inc = (dx_end["headless_sleep_ret"] >= base_dx["headless_sleep_ret"] + 1)
                flg = dx_end["last_headless_flags"]
                ok = no_ui and buf_empty and hs_inc and ret_inc and (flg & 7) == 7
            rec = {
                "cycle": c + 1, "ok": ok, "t_total_hp_awake_to_sleep_s": t_total,
                "no_display_calls": (dx_end is not None and dx_end["user_ui_starts"] == base_dx["user_ui_starts"]
                                     and dx_end["backlight_calls"] == base_dx["backlight_calls"]
                                     and dx_end["display_power_calls"] == base_dx["display_power_calls"]),
                "ui_starts": dx_end["user_ui_starts"] if dx_end else None,
                "backlight_calls": dx_end["backlight_calls"] if dx_end else None,
                "display_power_calls": dx_end["display_power_calls"] if dx_end else None,
                "headless_starts": dx_end["headless_starts"] if dx_end else None,
                "headless_sleep_ret": dx_end["headless_sleep_ret"] if dx_end else None,
                "last_headless_flags": dx_end["last_headless_flags"] if dx_end else None,
                "status_after_sleep": st_now if dx_end is not None else None,
            }
            rep["headless_cycles"].append(rec)
            print("headless cycle:", rec, flush=True)
            save()
            if not ok:
                rep["ok"] = False
                save()
                raise SystemExit("Headless BUFFER_FULL cycle failed")

        # 3. Headless -> User по кнопке во время headless (без перезагрузки HP)
        lp.sleep()
        wait_hp_phase(lp, 0, 45)
        d_before = lp.diag_ext(timeout_s=6.0)
        lp.buffer_full_wake()
        wait_hp_phase(lp, 1, 25)
        # Дождаться старта headless цикла и нажать SLEEP (код 0 при бодрствующем HP = sleep_button_pending=1)
        t_h0 = time.monotonic()
        while time.monotonic() - t_h0 < 30:
            if lp.diag_ext(timeout_s=6.0)["headless_starts"] >= d_before["headless_starts"] + 1:
                break
            time.sleep(0.5)
        boots_before_ui = lp.diag_ext(timeout_s=6.0)["hp_boots"]
        lp.sleep()  # эмуляция нажатия SLEEP при активном HP -> отмена headless и открытие UI
        # Проверяем, что HP не уснул, и UI поднялся
        saw_sleep = False
        t_u0 = time.monotonic()
        ui_opened = False
        dx_after = None
        while time.monotonic() - t_u0 < 50:
            st_chk = lp.status(timeout_s=3.0)
            if st_chk["hp_core_active"] == 0:
                saw_sleep = True
            dx_after = lp.diag_ext(timeout_s=6.0)
            if dx_after["user_ui_starts"] >= d_before["user_ui_starts"] + 1 and st_chk["hp_core_active"] == 1:
                ui_opened = True
                break
            time.sleep(0.4)
        trans = {
            "ok": ui_opened and not saw_sleep and dx_after["hp_boots"] == boots_before_ui,
            "ui_opened": ui_opened, "hp_slept_in_between": saw_sleep,
            "hp_boots_same_session": dx_after["hp_boots"] == boots_before_ui if dx_after else False,
        }
        rep["checks"]["headless_to_user"] = trans
        print("headless->user:", trans, flush=True)
        save()

        # 4. Отмена сна повторным нажатием во время quiesce
        time.sleep(2.0)
        lp.sleep()
        time.sleep(0.4)
        lp.sleep()  # второе нажатие во время quiesce — должно отменить уход в сон
        saw_hp_sleep = False
        t_q0 = time.monotonic()
        while time.monotonic() - t_q0 < 18:
            st_q = lp.status(timeout_s=3.0)
            if st_q["hp_core_active"] == 0:
                saw_hp_sleep = True
                break
            time.sleep(0.15)
        dx_q = lp.diag_ext(timeout_s=6.0)
        cancel = {"ok": (not saw_hp_sleep and dx_q["backlight_calls"] >= d_before["backlight_calls"]),
                  "hp_went_to_sleep": saw_hp_sleep, "backlight_calls_after": dx_q["backlight_calls"]}
        rep["checks"]["quiesce_cancel"] = cancel
        print("quiesce cancel:", cancel, flush=True)

        rep["ok"] = bool(trans["ok"] and cancel["ok"] and
                         all(x["ok"] for x in rep["headless_cycles"]) and len(rep["user_cycles"]) == args.user_cycles)
        rep["elapsed_s"] = round(time.monotonic() - t_start, 1)
        save()
        print("SMOKE RESULT:", json.dumps({"ok": rep["ok"], "elapsed_s": rep["elapsed_s"]}), flush=True)
    finally:
        lp.close()


if __name__ == "__main__":
    main()
