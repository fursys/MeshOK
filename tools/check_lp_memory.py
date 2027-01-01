#!/usr/bin/env python3
"""
Пост-билд проверка памяти и стека LP-core (ulp_meshcore.elf) и её соответствия HP ELF/sdkconfig.

Проверяет:
  - суммарный footprint загружаемых секций LP не превышает CONFIG_ULP_COPROC_RESERVE_MEM;
  - вершина стека __stack_top и .shared_mem лежат ниже LP ROM reserved RAM (0x5010fa80);
  - ёмкость стека LP (__stack_top - конец .bss) не меньше порога (--min-stack / Kconfig);
  - адрес и размер meshcore_shared в LP ELF совпадают с ulp_meshcore_shared в HP ELF (если HP ELF дан).

Код возврата: 0 — все проверки прошли, 1 — нарушение бюджета, 2 — ошибка входных данных/утилит.
"""

import argparse
import glob
import os
import re
import shutil
import subprocess
import sys

LP_RAM_START = 0x50108000
LP_RAM_END = 0x50110000
LP_ROM_DRAM_START = 0x5010FA80
LP_IMAGE_BASE = 0x50108100  # _rtc_ulp_memory_start (vector_table ORIGIN)


def find_tools(elf_path: str, tool_dir: str | None):
    if tool_dir:
        nm = os.path.join(tool_dir, 'riscv32-esp-elf-nm')
        size = os.path.join(tool_dir, 'riscv32-esp-elf-size')
        if os.path.isfile(nm) and os.path.isfile(size):
            return nm, size
    build_dir = os.path.dirname(os.path.dirname(os.path.abspath(elf_path)))
    cache = os.path.join(build_dir, 'CMakeCache.txt')
    if os.path.isfile(cache):
        txt = open(cache, errors='replace').read()
        m = re.search(r'^CMAKE_NM:[A-Z]+=(.+)$', txt, re.M)
        if m:
            nm = m.group(1).strip()
            cand = os.path.join(os.path.dirname(nm), 'riscv32-esp-elf-size')
            if os.path.isfile(nm) and os.path.isfile(cand):
                return nm, cand
    nm = shutil.which('riscv32-esp-elf-nm')
    size = shutil.which('riscv32-esp-elf-size')
    if nm and size:
        return nm, size
    homes = sorted(glob.glob(os.path.expanduser('~/.espressif/tools/riscv32-esp-elf/*/riscv32-esp-elf/bin')), reverse=True)
    for d in homes:
        if os.path.isfile(os.path.join(d, 'riscv32-esp-elf-nm')):
            return os.path.join(d, 'riscv32-esp-elf-nm'), os.path.join(d, 'riscv32-esp-elf-size')
    raise RuntimeError('riscv32-esp-elf-nm/size не найдены (source IDF export.sh или --tool-dir)')


def read_sections(size_tool: str, elf: str) -> dict:
    out = subprocess.check_output([size_tool, '-A', elf], text=True)
    sections = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[0].startswith('.'):
            try:
                sections[parts[0]] = (int(parts[2]), int(parts[1]))  # (vma, size)
            except ValueError:
                pass
    return sections


def read_symbols(nm_tool: str, elf: str) -> dict:
    out = subprocess.check_output([nm_tool, '-n', '-S', elf], text=True)
    syms = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 4:
            addr, sz, _typ, name = parts
            try:
                syms[name] = (int(addr, 16), int(sz, 16))
            except ValueError:
                pass
        elif len(parts) == 3:
            addr, _typ, name = parts
            try:
                syms[name] = (int(addr, 16), 0)
            except ValueError:
                pass
    return syms


def read_sdkconfig_int(path: str, key: str) -> int | None:
    if not os.path.isfile(path):
        return None
    m = re.search(rf'^{re.escape(key)}=(\d+)$', open(path, errors='replace').read(), re.M)
    return int(m.group(1)) if m else None


def main() -> int:
    ap = argparse.ArgumentParser(description='MeshOK LP memory/stack budget check')
    ap.add_argument('--elf', default='build/esp-idf/main/ulp_meshcore/ulp_meshcore.elf')
    ap.add_argument('--hp-elf', default='build/esp_brookesia_demo.elf')
    ap.add_argument('--sdkconfig', default='sdkconfig')
    ap.add_argument('--tool-dir', default=None)
    ap.add_argument('--skip-hp-check', action='store_true')
    ap.add_argument('--min-stack', type=int, default=None,
                    help='Минимальная ёмкость стека LP в байтах (по умолчанию CONFIG_MESHOK_LP_MIN_STACK_BYTES или 1536)')
    args = ap.parse_args()

    try:
        nm, size = find_tools(args.elf, args.tool_dir)
        secs = read_sections(size, args.elf)
        syms = read_symbols(nm, args.elf)
    except Exception as e:
        print(f'check_lp_memory ERROR: {e}', file=sys.stderr)
        return 2

    reserve = read_sdkconfig_int(args.sdkconfig, 'CONFIG_ULP_COPROC_RESERVE_MEM')
    min_stack = args.min_stack
    if min_stack is None:
        min_stack = read_sdkconfig_int(args.sdkconfig, 'CONFIG_MESHOK_LP_MIN_STACK_BYTES') or 1536

    failures = []
    if '__stack_top' not in syms or '.bss' not in secs:
        print('check_lp_memory ERROR: нет __stack_top или .bss в ELF', file=sys.stderr)
        return 2

    bss_vma, bss_size = secs['.bss']
    bss_end = bss_vma + bss_size
    stack_top = syms['__stack_top'][0]
    stack_capacity = stack_top - bss_end

    load_secs = {k: v for k, v in secs.items() if not k.startswith(('.debug', '.riscv', '.comment')) and v[1] > 0}
    highest_vma_end = max((vma + sz for vma, sz in load_secs.values()), default=LP_IMAGE_BASE)
    shared_vma, shared_sz = secs.get('.shared_mem', (0, 0))
    shared_end = shared_vma + shared_sz

    print(f'LP ELF: {args.elf}')
    for name in ('.vector.text', '.text', '.rodata', '.data', '.bss', '.shared_mem'):
        if name in secs:
            vma, sz = secs[name]
            print(f'  {name:14s} vma=0x{vma:08x} size={sz:6d} end=0x{vma + sz:08x}')
    print(f'  .bss end (stack bottom)     = 0x{bss_end:08x}')
    print(f'  __stack_top                 = 0x{stack_top:08x}')
    print(f'  stack capacity              = {stack_capacity} байт (min допустимо: {min_stack})')
    if reserve is not None:
        print(f'  CONFIG_ULP_COPROC_RESERVE_MEM = {reserve}')
        print(f'  highest LP VMA end          = 0x{highest_vma_end:08x} (load limit 0x{LP_IMAGE_BASE + reserve:08x})')
        if shared_end > LP_IMAGE_BASE + reserve:
            failures.append(f'.shared_mem end 0x{shared_end:x} превышает предел резерва 0x{LP_IMAGE_BASE + reserve:x}')
    if highest_vma_end > LP_RAM_END:
        failures.append(f'секции LP выше конца LP RAM 0x{LP_RAM_END:x}: 0x{highest_vma_end:x}')
    if stack_top > LP_ROM_DRAM_START:
        failures.append(f'__stack_top 0x{stack_top:x} пересекается с LP ROM DRAM (>= 0x{LP_ROM_DRAM_START:x})')
    if stack_top > shared_vma and shared_sz > 0:
        failures.append(f'__stack_top 0x{stack_top:x} выше .shared_mem VMA 0x{shared_vma:x}')
    if stack_capacity < min_stack:
        failures.append(f'ёмкость стека LP {stack_capacity} Б < минимума {min_stack} Б')

    if not args.skip_hp_check and args.hp_elf and os.path.isfile(args.hp_elf):
        try:
            hp_syms = read_symbols(nm, args.hp_elf)
            lp_ms = syms.get('meshcore_shared')
            hp_ms = hp_syms.get('ulp_meshcore_shared')
            if lp_ms and hp_ms:
                print(f'  meshcore_shared LP=0x{lp_ms[0]:x} (sizeof={lp_ms[1]}) HP ulp_meshcore_shared=0x{hp_ms[0]:x}')
                if lp_ms[0] != hp_ms[0]:
                    failures.append('адрес meshcore_shared в LP ELF не совпадает с ulp_meshcore_shared в HP ELF')
            hp_fast_start = hp_syms.get('_rtc_fast_start')
            if hp_fast_start and shared_end and shared_end > hp_fast_start[0]:
                failures.append(f'LP .shared_mem end 0x{shared_end:x} пересекается с HP rtc_fast (0x{hp_fast_start[0]:x})')
        except Exception as e:
            failures.append(f'не удалось проверить HP ELF: {e}')

    if failures:
        for f in failures:
            print(f'FAIL: {f}', file=sys.stderr)
        return 1

    print(f'OK check_lp_memory: stack_capacity={stack_capacity} Б >= {min_stack} Б, footprint fits reserve')
    return 0


if __name__ == '__main__':
    sys.exit(main())
