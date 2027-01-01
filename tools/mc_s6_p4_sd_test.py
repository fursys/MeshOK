#!/usr/bin/env python3
"""Этап 6 гейт P4 — постоянная ошибка записи SD в headless, реальный deep sleep между попытками и backoff.

Прошивка на плате: MESHOK_MC_STAGE6_AUTOTEST=y (коды FTDI 7/8 управляют персистентной ошибкой записи store,
сохранённым во флаге NVS mc_s6t/sd_fail). Все фазы кроме стартового/финального аудита SD идут только через FTDI.

В живом эфире возможны фоновые LoRa пакеты — они попадают в LP буферы и могут продлевать P3 тихое окно или
поднимать сервисные wake; скрипт не путает их с ошибками P4 и опирается на:
  - устойчивые интервалы hp_core_active==0 (deep sleep HP — hp_core_active=0 ставится только координатором перед сном);
  - рост s6_diag.p4_fail_total и s6_diag[8]==0 (потребление команд arm/disarm HP контроллером);
  - точную дельту matched/unique/duplicates по префиксу "S6P4 " для нашей пачки с seq выше baseline max_seq.
"""
import json
import time
from pathlib import Path

import serial
from lp_uart_debug import LpUartDebug
from s6_pkt_gen import generate_packets

HP_PORT = "/dev/ttyACM0"
OUT = Path("build/test_results/s6_p4_sd_backoff.json")


def read_cold_audit(timeout_s=125):
    t0w = time.monotonic()
    while not Path(HP_PORT).exists() and time.monotonic() - t0w < 25:
        time.sleep(0.3)
    if not Path(HP_PORT).exists():
        raise TimeoutError("HP USB-JTAG port not enumerated for audit")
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
            t_end = time.monotonic() + 2
            while time.monotonic() < t_end:
                d2 = ser.read(4096)
                if d2:
                    buf = (buf + d2)[-600000:]
            break
        time.sleep(0.05)
    ser.dtr = False
    ser.rts = False
    ser.close()
    Path(f"build/test_results/s6_p4_audit_serial_{int(time.time())}.log").write_text(buf.decode("utf-8", errors="replace"))
    return found


def status_safe(lp):
    return lp.status(timeout_s=4.0)


def wait_hp_phase(lp, target, timeout_s, poll_s=0.4):
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout_s:
        try:
            st = status_safe(lp)
            if st["hp_core_active"] == target:
                return True
        except Exception:
            pass
        time.sleep(poll_s)
    return False


def ensure_usb_present(lp):
    if lp.status(timeout_s=5.0)["hp_core_active"] == 0:
        lp.wake(timeout_s=5.0)
        wait_hp_phase(lp, 1, 25)


def main():
    backlog = 40
    observe_s = 280.0
    rep = {"started": time.time(), "checks": {}, "ok": None}
    lp = LpUartDebug()

    def save():
        tmp = OUT.with_suffix(".tmp")
        tmp.write_text(json.dumps(rep, indent=2, ensure_ascii=False))
        tmp.replace(OUT)

    try:
        print("P4 step 0: baseline audit (single HP serial open)", flush=True)
        ensure_usb_present(lp)
        base_audit = read_cold_audit()
        print("baseline audit:", base_audit, flush=True)
        rep["baseline_audit"] = base_audit
        save()
        if not base_audit or not base_audit.get("ok"):
            raise RuntimeError(f"Baseline audit failed: {base_audit}")

        # После открытия HP serial HP перезапустился холодно — ждём UI и готовности активного режима
        t0 = time.monotonic()
        while time.monotonic() - t0 < 60:
            d = lp.diag_ext(timeout_s=6.0)
            if d["user_ui_starts"] >= 1:
                break
            time.sleep(1.5)
        rep["d_after_base_boot"] = {k: v for k, v in d.items() if k != "raw_words"}

        # Снимаем возможные остатки прошлых прогонов: флаг sd_fail и P4 backoff NVS (иначе ранний
        # возврат в сон по остатку backoff в main.cpp пропустит headless сессию и хук arm).
        for _ in range(3):
            lp.sd_fault_disarm()
            lp.p4_backoff_reset()
            time.sleep(0.6)
        t_cl = time.monotonic()
        while time.monotonic() - t_cl < 15:
            if lp.diag_ext(timeout_s=5.0)["wd_snap_cmd"] == 0:
                break
            time.sleep(0.4)
        else:
            raise RuntimeError("HP did not consume disarm/p4-reset mailbox")
        time.sleep(1.0)

        # Дождёмся естественной выкачки остатков LP на исправной SD
        t_dr = time.monotonic()
        while time.monotonic() - t_dr < 45:
            st_d = status_safe(lp)
            if st_d["fram_msg_count"] == 0 and not st_d["fram_pending_drain"] and st_d["buf_head"] == st_d["buf_tail"]:
                break
            time.sleep(1.5)

        # Усыпляем HP по кнопке (с retry таймаута)
        lp.sleep()
        if not wait_hp_phase(lp, 0, 60):
            lp.sleep()
            if not wait_hp_phase(lp, 0, 60):
                raise RuntimeError("HP did not enter deep sleep before P4 backlog injection")
        time.sleep(1.0)
        print("HP asleep before injecting backlog", flush=True)

        seq_start = int(base_audit.get("max_seq", 0)) + 10
        rep["seq_start"] = seq_start
        pkts, _ = generate_packets(backlog, prefix="S6P4 ", seq_start=seq_start, body_len=110)
        inj_ok = sum(1 for p in pkts if lp.inject_packet(p))
        lp.flush_lp_ram()
        time.sleep(0.4)
        st_pre = status_safe(lp)
        rep["injected_ok"] = inj_ok
        rep["status_pre_fault"] = st_pre
        print(f"backlog injected: {inj_ok}/{backlog}, fram={st_pre['fram_msg_count']}, asleep={st_pre['hp_core_active'] == 0}", flush=True)
        save()

        # Вооружаем постоянную ошибку записи (NVS флаг ставится при следующем boot) и будим сервисно
        lp.sd_fault_arm()
        if lp.status(timeout_s=4.0)["hp_core_active"] == 0:
            lp.buffer_full_wake()
        assert wait_hp_phase(lp, 1, 25), "HP did not wake into P4 session"

        # Фаза 1: наблюдаем без единой команды от хоста, как HP делает ограниченные попытки и уходит в deep sleep с backoff
        p4_base = lp.diag_ext(timeout_s=6.0)["p4_fail_total"]
        rep["p4_total_baseline"] = p4_base
        timeline = []
        last_state = None
        seg_start = time.monotonic()
        t_obs0 = time.monotonic()
        last_log_p4 = None
        while time.monotonic() - t_obs0 < observe_s:
            try:
                active = status_safe(lp)["hp_core_active"]
            except Exception:
                time.sleep(0.5)
                continue
            if active != last_state:
                if last_state is not None:
                    timeline.append({"hp_active": last_state,
                                     "duration_s": round(time.monotonic() - seg_start, 2),
                                     "t_from_start_s": round(seg_start - t_obs0, 2)})
                    rep["timeline"] = timeline
                    save()
                last_state = active
                seg_start = time.monotonic()
            time.sleep(0.4)
        if last_state is not None:
            timeline.append({"hp_active": last_state,
                             "duration_s": round(time.monotonic() - seg_start, 2),
                             "t_from_start_s": round(seg_start - t_obs0, 2)})
        rep["timeline"] = timeline
        dx_obs = lp.diag_ext(timeout_s=6.0)
        sleeps = [s["duration_s"] for s in timeline if s["hp_active"] == 0]
        long_sleeps = [s for s in sleeps if s >= 15.0]
        rep["sleep_durations_s"] = sleeps
        rep["long_sleeps_s"] = long_sleeps
        rep["p4_fail_delta_obs"] = dx_obs["p4_fail_total"] - p4_base
        rep["checks"]["repeated_real_deep_sleep_between_retries"] = (len(long_sleeps) >= 2)
        rep["checks"]["bounded_attempts_and_p4_progress"] = (rep["p4_fail_delta_obs"] >= 2)
        rep["checks"]["backoff_intervals_grow"] = (len(long_sleeps) >= 2 and long_sleeps[-1] > long_sleeps[0] + 15.0)
        rep["checks"]["max_sleep_duration_le_15min"] = (max(sleeps) <= 910.0 if sleeps else False)
        save()
        print("Phase1 done:", {"long_sleeps": long_sleeps, "p4_delta": rep["p4_fail_delta_obs"]}, flush=True)

        # Фаза 2: кнопка SLEEP из устойчивого backoff сна открывает UI (backoff не мешает пользователю)
        # Дождёмся текущего непрерывного сна HP >= 5 с (если HP сейчас бодрствует — ждём пока уснёт по своему таймеру)
        t_b0 = time.monotonic()
        asleep_since = None
        got_sleep = False
        while time.monotonic() - t_b0 < 150:
            if status_safe(lp)["hp_core_active"] == 0:
                if asleep_since is None:
                    asleep_since = time.monotonic()
                elif time.monotonic() - asleep_since >= 5.0:
                    got_sleep = True
                    break
            else:
                asleep_since = None
            time.sleep(0.4)
        ui_before = lp.diag_ext(timeout_s=6.0)["user_ui_starts"]
        bl_before = lp.diag_ext(timeout_s=6.0)["backlight_calls"]
        t_wbtn = time.monotonic()
        if lp.status()["hp_core_active"] == 0:
            lp.wake()  # нажатие кнопки SLEEP при спящем HP -> пробуждение с SLEEP_BUTTON
        wait_hp_phase(lp, 1, 25)
        ui_ok = False
        dx_b = None
        while time.monotonic() - t_wbtn < 60:
            dx_b = lp.diag_ext(timeout_s=6.0)
            if dx_b["user_ui_starts"] >= ui_before + 1 and status_safe(lp)["hp_core_active"] == 1:
                ui_ok = True
                break
            time.sleep(1.0)
        rep["checks"]["button_opens_ui_during_backoff"] = {
            "ok": bool(got_sleep and ui_ok and dx_b and dx_b["backlight_calls"] > bl_before),
            "got_backoff_sleep_before_button": got_sleep, "ui_before": ui_before,
            "ui_after": dx_b["user_ui_starts"] if dx_b else None,
            "backlight_before": bl_before, "backlight_after": dx_b["backlight_calls"] if dx_b else None,
            "total_s": round(time.monotonic() - t_wbtn, 2),
        }
        print("Phase2 button:", rep["checks"]["button_opens_ui_during_backoff"], flush=True)
        save()

        # Фаза 3: снять ошибку (код 8). HP сейчас бодрствует в UI — контроллер применит в течение ~0.5 с.
        lp.sd_fault_disarm()
        disarmed = False
        for _ in range(40):
            time.sleep(0.3)
            if lp.diag_ext(timeout_s=5.0)["wd_snap_cmd"] == 0:
                disarmed = True
                break
        time.sleep(3.0)
        rep["checks"]["fault_disarmed_by_hp"] = disarmed

        # Ждём, пока исправный store выкачает остаток LP (FRAM+RAM пусты), либо переведём в сервисный цикл.
        t_r0 = time.monotonic()
        lp_drained = False
        while time.monotonic() - t_r0 < 150:
            st_r = status_safe(lp)
            if st_r["fram_msg_count"] == 0 and not st_r["fram_pending_drain"] and st_r["buf_head"] == st_r["buf_tail"]:
                # дополнительно дадим 4 с тихого хранилища и сброса backoff при успешном headless
                lp_drained = True
                break
            time.sleep(2.0)
        rep["checks"]["lp_tail_drained_after_sd_fix"] = lp_drained
        print("Phase3 drained after fix:", lp_drained, flush=True)
        save()

        # Финальный аудит SD (и гарантированно чистый NVS P4-backoff для следующих гейтов)
        lp.p4_backoff_reset()
        time.sleep(1.0)
        ensure_usb_present(lp)
        final_audit = read_cold_audit()
        rep["final_audit"] = final_audit
        if final_audit:
            m_d = final_audit["matched"] - base_audit["matched"]
            u_d = final_audit["unique"] - base_audit["unique"]
            d_d = final_audit["duplicates"] - base_audit["duplicates"]
            rep["audit_deltas"] = {"matched": m_d, "unique": u_d, "duplicates": d_d}
            rep["checks"]["backlog_written_once_no_duplicates"] = (
                m_d == backlog and u_d == backlog and d_d == 0 and inj_ok == backlog
            )
        else:
            rep["checks"]["backlog_written_once_no_duplicates"] = False

        bool_ok = True
        for k, v in rep["checks"].items():
            if isinstance(v, bool):
                ok_k = v
            else:
                ok_k = bool(v.get("ok"))
            if not ok_k:
                bool_ok = False
        rep["ok"] = bool_ok
        save()
        print("P4 FINAL:", json.dumps({"ok": rep["ok"], "checks": rep["checks"],
                                         "audit_deltas": rep.get("audit_deltas"),
                                         "long_sleeps": long_sleeps}, ensure_ascii=False), flush=True)
    finally:
        lp.close()


if __name__ == "__main__":
    main()
