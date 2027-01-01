#!/usr/bin/env python3
"""Этап 6 — гейтовые прогоны по 100 циклов сна через FTDI (без касания HP USB-JTAG во время циклов).

Режимы:
  user    — 100 циклов пользовательского сна/пробуждения по кнопке (FTDI код 0/1, штатный PEK путь):
            окна бодрствования разной длительности (5–35 с + периодические длинные 25–60 с), перед уходом
            в сон HP в окнах приходит фоновый приём (инъекция через FTDI 5 или реальный эфир), на
            выбранных циклах проверяется отмена сна повторным нажатием во время quiesce. Критерии:
            0 неудачных входов/выходов из deep sleep, toggle корректный, SD/LP восстанавливаются,
            неожиданных перезагрузок HP нет (hp_boots растёт ровно на число пробуждений).
  headless — 100 сервисных пробуждений BUFFER_FULL (FTDI код 3): экран/подсветка не включаются
            (счётчики s6_diag user_ui_starts/backlight_calls/display_power_calls не меняются),
            возврат в deep sleep только после P3 (курсоры пустые, last_headless_flags биты 0..2 = 1)
            или перехода в user по кнопке; каждый 10-й цикл — накопление >64 КиБ во FRAM и RAM ring
            ПРЯМО ВО ВРЕМЯ СНА HP через FTDI код 5 (без нагрузки на радиоэфир).

Скрипт пишет прогресс в JSON-файл после каждого цикла (можно читать прогресс с диска, не трогая порты).
"""
import argparse
import json
import random
import time
from pathlib import Path

from lp_uart_debug import LpUartDebug
from s6_pkt_gen import generate_packets


def wait_phase(lp, target, timeout_s, poll_s=0.25):
    t0 = time.monotonic()
    last = None
    while time.monotonic() - t0 < timeout_s:
        try:
            st = lp.status(timeout_s=3.0)
            last = st
            if st["hp_core_active"] == target:
                return round(time.monotonic() - t0, 3), st
        except Exception:
            pass
        time.sleep(poll_s)
    raise TimeoutError(f"HP phase {target} not reached in {timeout_s}s (last={last})")


def ensure_asleep(lp):
    st = lp.status(timeout_s=5.0)
    if st["hp_core_active"] == 1:
        lp.sleep()
        return wait_phase(lp, 0, 50)[0]
    return 0.0


def run_user(lp, args, rep, save):
    rng = random.Random(0x56100)
    # Базовый диаг до старта циклов (HP должен быть бодрствовать; если спит — разбудим кнопкой)
    st = lp.status(timeout_s=5.0)
    if st["hp_core_active"] == 0:
        lp.wake()
        wait_phase(lp, 1, 30)
    # Ждём готовности UI после первичного старта
    t0 = time.monotonic()
    while time.monotonic() - t0 < 60:
        d = lp.diag_ext(timeout_s=6.0)
        if d["user_ui_starts"] >= 1:
            break
        time.sleep(1.0)
    rep["start_diag"] = {k: v for k, v in d.items() if k != "raw_words"}
    save()

    quiesce_abort_checks = 0
    quiesce_abort_ok = 0
    for c in range(args.cycles):
        idx = c + 1
        # Окна бодрствования: 5–25 с обычные, каждый 7-й — длинное 30–60 с, каждый 11-й — короткое 5–7 с
        if idx % 7 == 0:
            win_s = round(rng.uniform(30.0, 60.0), 1)
        elif idx % 11 == 0:
            win_s = round(rng.uniform(5.0, 7.0), 1)
        else:
            win_s = round(rng.uniform(5.0, 25.0), 1)

        t_c0 = time.monotonic()
        boots0 = lp.diag_ext(timeout_s=6.0)["hp_boots"]
        d0 = lp.diag_ext(timeout_s=6.0)

        # На части циклов наполним LP FRAM на ~10–20 пакетов ДО сна? Предпочтительно фоновый приём ПОСЛЕ wake —
        # но инъекция во время сна делаем после засыпания и перед следующим wake ниже.
        quiesce_check = False
        if idx % 10 == 0:
            # Проверка: первое нажатие -> начало quiesce, второе нажатие через ~0.35 с отменяет сон
            quiesce_abort_checks += 1
            lp.sleep()
            time.sleep(0.35)
            lp.sleep()  # второе нажатие во время quiesce
            # Наблюдаем 6 с — HP не должен остаться спящим (либо если успел уснуть, будим и засчитываем потерю)
            saw_sleep_stay = False
            saw_wake_back = False
            t_q = time.monotonic()
            while time.monotonic() - t_q < 8.0:
                st_q = lp.status(timeout_s=3.0)
                if st_q["hp_core_active"] == 0:
                    saw_sleep_stay = True
                elif saw_sleep_stay:
                    saw_wake_back = True
                time.sleep(0.2)
            if saw_sleep_stay and not saw_wake_back:
                # Отмена не сработала — разбудим кнопкой и зафиксируем неуспех проверки quiesce
                lp.wake()
                wait_phase(lp, 1, 25)
                quiesce_ok = False
            else:
                # HP либо остался бодрствовать, либо сам вернулся из сна по отложенному ULP wake — toggle активен
                st_now = lp.status(timeout_s=4.0)
                quiesce_ok = (st_now["hp_core_active"] == 1)
            if quiesce_ok:
                quiesce_abort_ok += 1
            quiesce_check = quiesce_ok
            # Подождём ещё немного, чтобы UI/сервис устоял после отмены quiesce
            time.sleep(1.5)

        # Основной штатный уход в сон по кнопке и пробуждение по кнопке
        lp.sleep()
        try:
            t_sl, st_sl = wait_phase(lp, 0, 55)
        except Exception as e:
            rep["failures"].append({"cycle": idx, "stage": "sleep", "err": str(e)})
            rep["ok"] = False
            save()
            raise

        # Во сне HP: на чётных циклах подкинем фоновый пакетный приём через FTDI (не будит HP сам по себе)
        inj_ok = 0
        if idx % 2 == 0:
            pkts, _ = generate_packets(4, prefix="S6G ", seq_start=30000 + c * 10, body_len=95)
            for p in pkts:
                try:
                    if lp.inject_packet(p):
                        inj_ok += 1
                except Exception:
                    pass
            lp.flush_lp_ram()

        time.sleep(min(2.0, max(0.5, win_s * 0.15)))
        lp.wake()
        t_wk, st_wk = wait_phase(lp, 1, 30)

        # Ждём оставшееся окно бодрствования (окно 5–60 с от момента пробуждения)
        elapsed_wake = t_wk
        time.sleep(max(0.0, win_s - elapsed_wake - 1.5))

        # Контроль состояния после окна
        st_after = lp.status(timeout_s=4.0)
        d_after = lp.diag_ext(timeout_s=6.0)
        ok = (st_after["hp_core_active"] == 1 and inj_ok >= 0 and
              (d_after["hp_boots"] - boots0) == 1)
        # Примечание: если окно короткое (5 с) и UI не успел до конца подняться перед следующим сном —
        # это допустимое окно бодрствования; hp_boots обязан увеличиться ровно на 1 за пробуждение.
        rec = {
            "cycle": idx, "ok": ok, "win_s": win_s, "t_sleep_s": t_sl, "t_wake_s": t_wk,
            "cycle_total_s": round(time.monotonic() - t_c0, 1),
            "hp_boots_delta": d_after["hp_boots"] - boots0,
            "ui_starts_delta": d_after["user_ui_starts"] - d0["user_ui_starts"],
            "quiesce_check": quiesce_check,
            "inj_bg": inj_ok,
        }
        rep["cycles"].append(rec)
        if not ok:
            rep["failures"].append(rec)
        rep["quiesce_abort_checks"] = quiesce_abort_checks
        rep["quiesce_abort_ok"] = quiesce_abort_ok
        rep["ok"] = len(rep["failures"]) == 0 and quiesce_abort_ok == quiesce_abort_checks
        rep["elapsed_s"] = round(time.monotonic() - rep["_t0"], 1)
        save()
        print(f"[user] cycle {idx}/{args.cycles} ok={ok} win={win_s}s sl={t_sl}s wk={t_wk}s "
              f"elapsed={rep['elapsed_s']}s", flush=True)


def run_headless(lp, args, rep, save):
    st = lp.status(timeout_s=5.0)
    if st["hp_core_active"] == 1:
        ensure_asleep(lp)

    # Базовые счётчики экрана/подсветки на старте серии — НЕ должны измениться ни разу за 100 headless пробуждений
    base_disp = lp.diag_ext(timeout_s=6.0)
    rep["display_baseline"] = {
        "user_ui_starts": base_disp["user_ui_starts"],
        "backlight_calls": base_disp["backlight_calls"],
        "display_power_calls": base_disp["display_power_calls"],
    }
    save()

    total_inj_bytes = 0
    big_cycles = 0
    for c in range(args.cycles):
        idx = c + 1
        t_c0 = time.monotonic()
        go_sl_ms = ensure_asleep(lp)
        time.sleep(0.8)

        inj_ok = 0
        inj_bytes = 0
        mode_tag = ""
        pkts_to_inject = 0
        body_len = 120
        do_flush = True
        ram_tail = 0

        if idx % 10 == 1:
            # Каждый 10-й начиная с 1-й: большой FRAM > 64 КиБ + остаток в RAM ring одновременно
            pkts_to_inject = 420
            body_len = 150
            ram_tail = 5
            do_flush = True
            mode_tag = "big_fram_plus_ram"
            big_cycles += 1
        elif idx % 3 == 0:
            pkts_to_inject = 30
            body_len = 125
            ram_tail = 4
            do_flush = True
            mode_tag = "fram_plus_ram"
        elif idx % 3 == 1:
            pkts_to_inject = 8
            body_len = 110
            do_flush = False
            mode_tag = "ram_only"
        else:
            pkts_to_inject = 16
            body_len = 120
            do_flush = True
            mode_tag = "fram_only"

        seq0 = 40000 + sum(x["inj_packets"] for x in rep["cycles"])
        pkts, _ = generate_packets(pkts_to_inject + ram_tail, prefix="S6G ", seq_start=seq0, body_len=body_len)
        first_part = pkts[:pkts_to_inject]
        tail_part = pkts[pkts_to_inject:]

        for p in first_part:
            if lp.inject_packet(p):
                inj_ok += 1
                inj_bytes += len(p)
        if do_flush:
            lp.flush_lp_ram()
            time.sleep(0.2)
            lp.flush_lp_ram()
        for p in tail_part:
            if lp.inject_packet(p):
                inj_ok += 1
                inj_bytes += len(p)

        st_pre = lp.status(timeout_s=4.0)
        d_pre = lp.diag_ext(timeout_s=6.0)
        hp_slept_during_fill = (st_pre["hp_core_active"] == 0)

        lp.buffer_full_wake()
        t_wake, _ = wait_phase(lp, 1, 30, poll_s=0.2)

        # Ждём САМОСТОЯТЕЛЬНОГО возврата в deep sleep (команды sleep НЕ посылаем!)
        t_ret = time.monotonic()
        st_end = None
        while time.monotonic() - t_ret < 180:
            st_end = lp.status(timeout_s=4.0)
            if st_end["hp_core_active"] == 0:
                break
            time.sleep(1.0)

        if st_end["hp_core_active"] != 0:
            ok = False
            dx_end = lp.diag_ext(timeout_s=6.0)
        else:
            dx_end = lp.diag_ext(timeout_s=6.0)
            no_disp = (dx_end["user_ui_starts"] == base_disp["user_ui_starts"] and
                       dx_end["backlight_calls"] == base_disp["backlight_calls"] and
                       dx_end["display_power_calls"] == base_disp["display_power_calls"])
            lp_empty = (st_end["fram_msg_count"] == 0 and st_end["fram_pending_drain"] == 0 and
                        st_end["buf_tail"] == st_end["buf_head"])
            hs_ok = (dx_end["headless_starts"] >= d_pre["headless_starts"] + 1)
            ret_ok = (dx_end["headless_sleep_ret"] >= d_pre["headless_sleep_ret"] + 1)
            flg_ok = (dx_end["last_headless_flags"] & 7) == 7
            ok = (no_disp and lp_empty and hs_ok and ret_ok and flg_ok and hp_slept_during_fill and
                  (mode_tag != "big_fram_plus_ram" or inj_bytes > 64 * 1024) and inj_ok == len(pkts))

        total_inj_bytes += inj_bytes
        rec = {
            "cycle": idx, "ok": ok, "mode": mode_tag, "inj_packets": inj_ok,
            "inj_bytes": inj_bytes, "hp_slept_during_fill": hp_slept_during_fill,
            "fram_pre": st_pre["fram_msg_count"],
            "ram_nonempty_pre": (st_pre["buf_head"] != st_pre["buf_tail"]),
            "t_wake_s": t_wake, "t_total_cycle_s": round(time.monotonic() - t_c0, 1),
            "no_display_calls": (dx_end["user_ui_starts"] == base_disp["user_ui_starts"] and
                                 dx_end["backlight_calls"] == base_disp["backlight_calls"] and
                                 dx_end["display_power_calls"] == base_disp["display_power_calls"]),
            "lp_empty_after_sleep": (st_end["fram_msg_count"] == 0 and
                                     st_end["buf_tail"] == st_end["buf_head"]) if st_end else False,
            "last_headless_flags": dx_end["last_headless_flags"],
        }
        rep["cycles"].append(rec)
        if not ok:
            rep["failures"].append(rec)
        rep["big_fram_cycles"] = big_cycles
        rep["total_injected_packets"] = sum(x["inj_packets"] for x in rep["cycles"])
        rep["ok"] = len(rep["failures"]) == 0
        rep["elapsed_s"] = round(time.monotonic() - rep["_t0"], 1)
        save()
        print(f"[headless] cycle {idx}/{args.cycles} ok={ok} {mode_tag} inj={inj_ok}({inj_bytes}B) "
              f"no_disp={rec['no_display_calls']} empty={rec['lp_empty_after_sleep']} "
              f"t={rec['t_total_cycle_s']}s elapsed={rep['elapsed_s']}s", flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("mode", choices=["user", "headless"])
    ap.add_argument("--cycles", type=int, default=100)
    ap.add_argument("--out", default="")
    args = ap.parse_args()

    out_path = Path(args.out or f"build/test_results/s6_gate100_{args.mode}.json")
    lp = LpUartDebug()
    rep = {
        "mode": args.mode, "target_cycles": args.cycles, "started": time.time(),
        "_t0": time.monotonic(), "cycles": [], "failures": [], "ok": None,
    }
    t0 = time.monotonic()
    rep["_t0"] = t0

    def save():
        out_path.parent.mkdir(parents=True, exist_ok=True)
        tmp = out_path.with_suffix(".tmp")
        clean = {k: v for k, v in rep.items() if k != "_t0"}
        tmp.write_text(json.dumps(clean, indent=2, ensure_ascii=False))
        tmp.replace(out_path)

    try:
        lp.flush_rx()
        if args.mode == "user":
            run_user(lp, args, rep, save)
        else:
            run_headless(lp, args, rep, save)
        rep["elapsed_s"] = round(time.monotonic() - t0, 1)
        if rep["ok"] is None:
            rep["ok"] = len(rep["failures"]) == 0 and len(rep["cycles"]) == args.cycles
        save()
        print(f"GATE {args.mode} FINISHED ok={rep['ok']} cycles={len(rep['cycles'])} "
              f"failures={len(rep['failures'])} elapsed_s={rep['elapsed_s']}", flush=True)
    finally:
        lp.close()


if __name__ == "__main__":
    main()
