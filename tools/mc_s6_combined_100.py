#!/usr/bin/env python3
"""Этап 6 — объединённый гейт: 100 пользовательских циклов сна/wake + 100 headless BUFFER_FULL циклов + NEW_CONTACT.

Один процесс владеет FTDI портом на весь прогон. HP USB-JTAG открывается ТОЛЬКО дважды (для базового и
финального аудита SD на холодном старте), между ними HP много раз уходит в deep sleep и просыпается —
порт HP не трогается. Прогресс пишется на диск после каждого цикла (читается без доступа к портам).

Проверки гейта:
  - 0 panic/TWDT-перезагрузок и неожиданных cold reset HP: счётчик s6_diag.hp_boots растёт монотонно ровно
    на 1 за каждое штатное пробуждение HP из сна (не сбрасывается в 1 — сброс означал бы перезагрузку LP RAM).
  - 0 случаев невосстановившейся SD или LP, корректный toggle кнопки.
  - Отмена quiesce повторным нажатием кнопки не теряется (каждый 10-й пользовательский цикл).
  - 100 headless BUFFER_FULL пробуждений: user_ui_starts, backlight_calls и display_power_calls НЕ меняются
    ни разу; возврат в deep sleep только после полного дренажа FRAM+RAM (пустые курсоры + last_headless_flags
    биты 0..2) и тихого окна P3; каждый 20-й цикл (5 случаев) — >64 КиБ во FRAM, накопленные через FTDI ПРЯМО
    во время сна HP, плюс непустой RAM ring. Все пакеты записываются на SD без потерь и дублей (точный аудит
    дельты matched/unique и дельты duplicates на s6gate по префиксу "S6C ").
  - Дополнительно 3 цикла NEW_CONTACT пробуждения через FTDI код 6: headless без экрана, обработка буферов,
    возврат в сон без 20-секундного ожидания retention.
"""
import json
import time
from pathlib import Path

import serial
from lp_uart_debug import LpUartDebug
from s6_pkt_gen import generate_packets

HP_PORT = "/dev/ttyACM0"
OUT_PATH = Path("build/test_results/s6_combined_100.json")
PROGRESS_PATH = Path("build/test_results/s6_combined_100_progress.json")


def read_cold_audit(timeout_s=120):
    t0w = time.monotonic()
    while not Path(HP_PORT).exists() and time.monotonic() - t0w < 20:
        time.sleep(0.3)
    ser = serial.Serial()
    ser.dtr = False
    ser.rts = False
    ser.port = HP_PORT
    ser.baudrate = 115200
    ser.timeout = 0.5
    ser.open()
    ser.dtr = False
    ser.rts = False
    t0 = time.monotonic()
    buf = b""
    found = None
    while time.monotonic() - t0 < timeout_s:
        data = ser.read(8192)
        if data:
            buf = (buf + data)[-600000:]
            txt = buf.decode("utf-8", errors="replace")
            for line in txt.splitlines():
                if "S6_STORE_AUDIT_JSON" in line and "{" in line:
                    try:
                        found = json.loads(line[line.index("{"):].strip())
                    except Exception:
                        pass
        if found is not None:
            t_end = time.monotonic() + 3
            while time.monotonic() < t_end:
                d2 = ser.read(4096)
                if d2:
                    buf = (buf + d2)[-600000:]
            break
        time.sleep(0.05)
    ser.dtr = False
    ser.rts = False
    ser.close()
    txt = buf.decode("utf-8", errors="replace")
    bad_markers = [m for m in ("Guru Meditation", "Task watchdog", "assert failed", "abort()") if m in txt]
    Path(f"build/test_results/s6_comb_audit_serial_{int(time.time())}.log").write_text(txt)
    return found, bad_markers


def wait_phase(lp, target, timeout_s, poll_s=0.25):
    t0 = time.monotonic()
    last = None
    while time.monotonic() - t0 < timeout_s:
        try:
            st = lp.status(timeout_s=3.5)
            last = st
            if st["hp_core_active"] == target:
                return round(time.monotonic() - t0, 3), st
        except Exception:
            pass
        time.sleep(poll_s)
    raise TimeoutError(f"HP phase {target} not reached in {timeout_s}s (last={last})")


def status_r(lp, timeout_s=4.0):
    last_exc = None
    for _ in range(4):
        try:
            return lp.status(timeout_s=timeout_s)
        except Exception as e:
            last_exc = e
            lp.flush_rx()
            time.sleep(0.25)
    raise last_exc


def diag_r(lp, timeout_s=6.0):
    last_exc = None
    for _ in range(4):
        try:
            return lp.diag_ext(timeout_s=timeout_s)
        except Exception as e:
            last_exc = e
            lp.flush_rx()
            time.sleep(0.25)
    raise last_exc


def main():
    lp = LpUartDebug()
    rep = {
        "started": time.time(), "user_cycles": [], "headless_cycles": [], "new_contact_cycles": [],
        "failures": [], "quiesce_abort_checks": 0, "quiesce_abort_ok": 0,
        "bad_serial_markers": [], "ok": None,
    }
    t_start = time.monotonic()

    def save(final=False):
        rep["elapsed_s"] = round(time.monotonic() - t_start, 1)
        clean = dict(rep)
        tmp = PROGRESS_PATH.with_suffix(".tmp")
        tmp.write_text(json.dumps(clean, indent=2, ensure_ascii=False))
        tmp.replace(PROGRESS_PATH)
        if final:
            OUT_PATH.write_text(json.dumps(clean, indent=2, ensure_ascii=False))

    try:
        # 0. Разбудим HP если спит, чтобы появился USB-JTAG для одного холодного аудита базы
        lp.flush_rx()
        if status_r(lp, timeout_s=5.0)["hp_core_active"] == 0:
            lp.wake()
            wait_phase(lp, 1, 25)
        base_audit, bad0 = read_cold_audit()
        rep["baseline_audit"] = base_audit
        rep["bad_serial_markers"].extend(bad0)
        print("baseline audit:", base_audit, flush=True)
        save()
        if not base_audit or not base_audit.get("ok"):
            raise SystemExit(f"Baseline audit failed: {base_audit}")

        # Дождёмся готовности UI после холодного старта (HP сейчас бодрствует, порт HP уже закрыт)
        t0 = time.monotonic()
        while time.monotonic() - t0 < 60:
            d = diag_r(lp, timeout_s=6.0)
            if d["user_ui_starts"] >= 1:
                break
            time.sleep(1.0)
        rep["start_diag"] = {k: v for k, v in d.items() if k != "raw_words"}
        save()

        # ---- 1. 100 пользовательских циклов сна/пробуждения по кнопке ----
        inj_user_total = 0
        # Чистый префикс "S6C " (на SD нет старых записей с ним):
        # user 1000..1199, headless 10000..~13750, NEW_CONTACT 20000..20020 (< bitmap 131072).
        for c in range(100):
            idx = c + 1
            tc0 = time.monotonic()
            # Окна бодрствования 5..35 с: в среднем ~12 с; каждый 20-й длинное до ~50 с, каждый 12-й короткое ~5 с
            if idx % 20 == 0:
                win_s = 40 + (idx % 5) * 3
            elif idx % 12 == 0:
                win_s = 5.5
            elif idx % 5 == 0:
                win_s = 18 + (idx % 4) * 2
            else:
                win_s = 6 + (idx % 6)

            d0_c = diag_r(lp, timeout_s=6.0)
            boots0 = d0_c["hp_boots"]
            ui0_c = d0_c["user_ui_starts"]

            # Каждый 10-й цикл: проверка отмены сна повторным нажатием во время quiesce
            if idx % 10 == 0:
                rep["quiesce_abort_checks"] += 1
                lp.sleep()
                time.sleep(0.3)
                lp.sleep()  # вторая кнопка во время quiesce -> отмена сна
                saw_sleep = False
                tq = time.monotonic()
                while time.monotonic() - tq < 7.0:
                    st_q = status_r(lp, timeout_s=3.0)
                    if st_q["hp_core_active"] == 0:
                        saw_sleep = True
                    time.sleep(0.15)
                if saw_sleep:
                    # если проскочили в сон — кнопочное пробуждение компенсирует, но сама отмена отмечается отдельно
                    lp.wake()
                    wait_phase(lp, 1, 25)
                    q_ok = False
                else:
                    q_ok = (status_r(lp, timeout_s=3.0)["hp_core_active"] == 1)
                if q_ok:
                    rep["quiesce_abort_ok"] += 1
            save()

            # Штатный уход в сон и пробуждение кнопкой
            lp.sleep()
            t_sl, _ = wait_phase(lp, 0, 50)

            # Во сне HP на чётных циклах подкинем фоновый приём (пакеты в LP через FTDI — без нагрузки на эфир)
            inj_ok_c = 0
            if idx % 2 == 0:
                pkts, _ = generate_packets(4, prefix="S6C ", seq_start=1000 + (idx // 2 - 1) * 4, body_len=100)
                for p in pkts:
                    if lp.inject_packet(p):
                        inj_ok_c += 1
                lp.flush_lp_ram()
            inj_user_total += inj_ok_c

            time.sleep(1.5)  # короткий сон во сне перед нажатием wake
            t0w = time.monotonic()
            lp.wake()
            t_wk, _ = wait_phase(lp, 1, 30)

            # Ждём реального старта пользовательского UI после wake (start_user_ui_session идёт ПОСЛЕ
            # meshcore_notify_active, а sleep_monitor_init — сразу после счётчика user_ui_starts).
            # Слать sleep раньше этого момента опасно: notify_active очистит sleep_button_pending.
            t_uiw = time.monotonic()
            ui_ready = False
            while time.monotonic() - t_uiw < 45:
                du = diag_r(lp, timeout_s=6.0)
                if du["user_ui_starts"] >= ui0_c + 1:
                    ui_ready = True
                    break
                time.sleep(0.8)
            time.sleep(2.0)  # запас на sleep_monitor_init после инкремента счётчика

            # Дожидаемся окна бодрствования (отсчёт окна от готовности UI)
            remain = win_s - (time.monotonic() - t_uiw) + 2.0
            if remain > 0:
                time.sleep(remain)

            st_after = status_r(lp, timeout_s=4.0)
            d_after = diag_r(lp, timeout_s=6.0)
            hp_delta = d_after["hp_boots"] - boots0
            ui_delta_c = d_after["user_ui_starts"] - ui0_c
            ok = (ui_ready and st_after["hp_core_active"] == 1 and hp_delta == 1 and ui_delta_c == 1 and inj_ok_c == (4 if idx % 2 == 0 else 0))
            if not ok:
                rep["failures"].append({"phase": "user", "cycle": idx, "hp_boots_delta": hp_delta,
                                       "inj_ok": inj_ok_c, "hp_active": st_after["hp_core_active"]})
            rep["user_cycles"].append({
                "c": idx, "ok": ok, "win_s": win_s, "t_sleep_s": t_sl, "t_wake_s": t_wk, "inj_ok": inj_ok_c,
                "hp_boots_delta": hp_delta, "ui_delta": ui_delta_c, "ui_ready": ui_ready, "ui_starts_now": d_after["user_ui_starts"],
                "t_cycle_s": round(time.monotonic() - tc0, 1),
            })
            if idx % 5 == 0 or not ok:
                print(f"[user] {idx}/100 ok={ok} hp_d={hp_delta} sl={t_sl}s wk={t_wk}s "
                      f"elapsed={round(time.monotonic()-t_start,1)}s", flush=True)
            save()

        # ---- 2. 100 сервисных headless BUFFER_FULL циклов ----
        if status_r(lp, )["hp_core_active"] == 1:
            lp.sleep()
            wait_phase(lp, 0, 50)
        d_base_h = diag_r(lp, timeout_s=6.0)
        rep["headless_display_baseline"] = {
            "user_ui_starts": d_base_h["user_ui_starts"],
            "backlight_calls": d_base_h["backlight_calls"],
            "display_power_calls": d_base_h["display_power_calls"],
        }
        save()

        inj_headless_total = 0
        h_seq = 10000
        for c in range(100):
            idx = c + 1
            tc0 = time.monotonic()
            if status_r(lp, )["hp_core_active"] != 0:
                lp.sleep()
                wait_phase(lp, 0, 50)
            time.sleep(0.5)

            if idx % 20 == 1:
                # 5 циклов с накоплением >64 КиБ во FRAM прямо во время сна HP + остаток в RAM ring
                pkts, _ = generate_packets(420, prefix="S6C ", seq_start=h_seq, body_len=150)
                main_part, tail_part = pkts[:-5], pkts[-5:]
                mode_tag = "big_fram_gt64k"
            elif idx % 3 == 0:
                pkts, _ = generate_packets(30, prefix="S6C ", seq_start=h_seq, body_len=125)
                main_part, tail_part = pkts[:-4], pkts[-4:]
                mode_tag = "fram_and_ram"
            elif idx % 3 == 1:
                pkts, _ = generate_packets(8, prefix="S6C ", seq_start=h_seq, body_len=110)
                main_part, tail_part = [], pkts
                mode_tag = "ram_only"
            else:
                pkts, _ = generate_packets(14, prefix="S6C ", seq_start=h_seq, body_len=120)
                main_part, tail_part = pkts, []
                mode_tag = "fram_only"

            inj_ok_c = 0
            inj_bytes = 0
            for p in main_part:
                if lp.inject_packet(p):
                    inj_ok_c += 1
                    inj_bytes += len(p)
            if main_part and len(tail_part) == 0:
                lp.flush_lp_ram()
                time.sleep(0.15)
                lp.flush_lp_ram()
            elif main_part:
                lp.flush_lp_ram()
                time.sleep(0.15)
            for p in tail_part:
                if lp.inject_packet(p):
                    inj_ok_c += 1
                    inj_bytes += len(p)
            inj_headless_total += inj_ok_c
            h_seq += len(pkts)

            st_pre = status_r(lp, timeout_s=4.0)
            d_pre = diag_r(lp, timeout_s=6.0)
            lp.buffer_full_wake()
            t_w, _ = wait_phase(lp, 1, 30, poll_s=0.2)

            t_ret = time.monotonic()
            st_end = None
            while time.monotonic() - t_ret < 150:
                st_end = status_r(lp, timeout_s=4.0)
                if st_end["hp_core_active"] == 0:
                    break
                time.sleep(1.0)

            dx_end = diag_r(lp, timeout_s=6.0)
            no_disp = (dx_end["user_ui_starts"] == d_base_h["user_ui_starts"] and
                       dx_end["backlight_calls"] == d_base_h["backlight_calls"] and
                       dx_end["display_power_calls"] == d_base_h["display_power_calls"])
            lp_empty = (st_end["fram_msg_count"] == 0 and st_end["fram_pending_drain"] == 0 and
                        st_end["buf_head"] == st_end["buf_tail"])
            hs_inc = (dx_end["headless_starts"] >= d_pre["headless_starts"] + 1)
            ret_inc = (dx_end["headless_sleep_ret"] >= d_pre["headless_sleep_ret"] + 1)
            flg_ok = (dx_end["last_headless_flags"] & 7) == 7
            big_ok = (inj_bytes > 64 * 1024) if mode_tag == "big_fram_gt64k" else True
            ok = (st_end["hp_core_active"] == 0 and no_disp and lp_empty and hs_inc and ret_inc and
                  flg_ok and big_ok and inj_ok_c == len(pkts) and st_pre["hp_core_active"] == 0)
            if not ok:
                rep["failures"].append({"phase": "headless", "cycle": idx, "mode": mode_tag,
                                       "no_disp": no_disp, "lp_empty": lp_empty, "inj_ok": inj_ok_c,
                                       "n_pkts": len(pkts), "flags": dx_end["last_headless_flags"]})
            rep["headless_cycles"].append({
                "c": idx, "ok": ok, "mode": mode_tag, "inj_ok": inj_ok_c, "inj_bytes": inj_bytes,
                "no_disp": no_disp, "lp_empty": lp_empty, "t_cycle_s": round(time.monotonic() - tc0, 1),
            })
            if idx % 5 == 0 or not ok or mode_tag == "big_fram_gt64k":
                print(f"[headless] {idx}/100 ok={ok} {mode_tag} bytes={inj_bytes} no_disp={no_disp} "
                      f"empty={lp_empty} elapsed={round(time.monotonic()-t_start,1)}s", flush=True)
            save()

        # ---- 3. 3 пробуждения NEW_CONTACT (код 6) — headless без экрана, буферы обработаны ----
        for c in range(3):
            if status_r(lp, )["hp_core_active"] != 0:
                lp.sleep()
                wait_phase(lp, 0, 50)
            # Пара пакетов во время сна HP, чтобы был реальный объём для обработки
            pkts, _ = generate_packets(5, prefix="S6C ", seq_start=20000 + c * 10, body_len=115)
            inj_c = sum(1 for p in pkts if lp.inject_packet(p))
            lp.flush_lp_ram()
            d_pre = diag_r(lp, timeout_s=6.0)
            t0nc = time.monotonic()
            lp.nc_wake()
            t_w, _ = wait_phase(lp, 1, 25)
            t_ret = time.monotonic()
            while time.monotonic() - t_ret < 120:
                if status_r(lp, )["hp_core_active"] == 0:
                    break
                time.sleep(0.5)
            dx_end = diag_r(lp, timeout_s=6.0)
            no_disp = (dx_end["user_ui_starts"] == d_base_h["user_ui_starts"] and
                       dx_end["backlight_calls"] == d_base_h["backlight_calls"] and
                       dx_end["display_power_calls"] == d_base_h["display_power_calls"])
            st_end = status_r(lp, )
            lp_empty = (st_end["fram_msg_count"] == 0 and st_end["buf_head"] == st_end["buf_tail"])
            ok = no_disp and lp_empty and inj_c == 5 and st_end["hp_core_active"] == 0 and \
                dx_end["headless_starts"] >= d_pre["headless_starts"] + 1
            if not ok:
                rep["failures"].append({"phase": "new_contact", "c": c, "no_disp": no_disp, "lp_empty": lp_empty})
            rep["new_contact_cycles"].append({"c": c, "ok": ok, "no_disp": no_disp, "lp_empty": lp_empty,
                                              "inj_ok": inj_c,
                                              "awake_total_s": round(time.monotonic() - t0nc, 1)})
            save()

        # ---- 4. Финальный аудит SD: дельта ровно равна сумме всех инъекций серии ----
        if status_r(lp, )["hp_core_active"] == 0:
            lp.wake()
            wait_phase(lp, 1, 25)
        final_audit, bad1 = read_cold_audit()
        rep["final_audit"] = final_audit
        rep["bad_serial_markers"].extend(bad1)

        m_delta = final_audit["matched"] - base_audit["matched"] if final_audit else -1
        u_delta = final_audit["unique"] - base_audit["unique"] if final_audit else -1
        d_delta = (final_audit["duplicates"] - base_audit["duplicates"]) if final_audit else -1

        user_inj_sum = sum(x.get("inj_ok", 0) for x in rep["user_cycles"])
        head_inj_sum = sum(x.get("inj_ok", 0) for x in rep["headless_cycles"])
        nc_inj_sum = sum(x.get("inj_ok", 0) for x in rep["new_contact_cycles"])
        expected_total = user_inj_sum + head_inj_sum + nc_inj_sum

        rep["audit_summary"] = {
            "user_inj": user_inj_sum, "headless_inj": head_inj_sum, "nc_inj": nc_inj_sum,
            "expected_delta": expected_total,
            "matched_delta": m_delta, "unique_delta": u_delta, "duplicates_delta": d_delta,
        }
        rep["ok"] = (
            len(rep["failures"]) == 0 and
            len(rep["user_cycles"]) == 100 and
            len(rep["headless_cycles"]) == 100 and
            len(rep["new_contact_cycles"]) == 3 and
            all(x["ok"] for x in rep["user_cycles"]) and
            all(x["ok"] for x in rep["headless_cycles"]) and
            all(x["ok"] for x in rep["new_contact_cycles"]) and
            rep["quiesce_abort_ok"] == rep["quiesce_abort_checks"] and
            m_delta == expected_total and u_delta == expected_total and d_delta == 0 and
            len(rep["bad_serial_markers"]) == 0
        )
        save(final=True)
        print("COMBINED 100+100+NC FINAL:", json.dumps({"ok": rep["ok"], "failures": len(rep["failures"]),
              "q_abort_ok": [rep["quiesce_abort_ok"], rep["quiesce_abort_checks"]],
              "audit": rep["audit_summary"], "bad_serial": rep["bad_serial_markers"],
              "elapsed_s": rep["elapsed_s"]}), flush=True)
    finally:
        lp.close()


if __name__ == "__main__":
    main()
