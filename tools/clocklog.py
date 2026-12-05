#!/usr/bin/env python3
"""Часы модуля (hbf_view_clock 2) против часов клиента по трассам, с 2.0.4.8.

  python3 tools/clocklog.py hbf_vis.log hbf_gait.log

hbf_gait.log: `ck <игрок> <команда>-<кадров после> ... t <часы модуля>` (кадры после входа на сервер, 3000), входы
разделяет `ck <игрок> spawn svc`. hbf_vis.log: `ct <команда> in <пакет> t <cl.time> st fr` (кадры после смены доли мс
часов клиента). Время картинки клиента в кадре команды S: t + fr строки `ct S` (cl.time перед кадром плюс его длина).
Для каждого входа: ошибка часов модуля по доле миллисекунды и доля кадров с ошибкой на целую мс, по отрезкам кадров
после входа, и события часов модуля (start, enter — в кадре входа, ещё без часов, jump).
"""
import re
import statistics
import sys

CK = re.compile(r'^\[\S+\] ck \S+ (\d+)-(\d+) ack \d+ msec \d+ len \S+ ph \S+(?: t (\S+) pk \d+)?( \w+)?$')
RANGES = ((0, 80), (80, 300), (300, 1000), (1000, 10 ** 9))


def module_clocks(path):
    """По входам: {команда: часы модуля, мс}, события и первая команда."""
    entries = []
    for line in open(path, encoding='utf-8', errors='replace'):
        if ' spawn svc ' in line:
            entries.append({'t': {}, 'events': []})
            continue
        m = CK.match(line.rstrip())
        if m and entries:
            seq = int(m[1]) - int(m[2])
            if m[3]:
                entries[-1]['t'][seq] = float(m[3]) * 1000.0
            if m[4]:
                entries[-1]['events'].append((seq, m[4].strip()))
    return entries


def client_segments(path):
    """Куски трассы клиента между переподключениями (номер команды падает): {команда: время картинки, мс}."""
    segments, last = [], None
    for line in open(path, encoding='utf-8', errors='replace'):
        if not line.startswith('ct '):
            continue
        v = line.split()
        seq = int(v[1])
        if last is None or seq < last - 1000:
            segments.append({})
        segments[-1][seq] = float(v[5]) * 1000.0 + float(v[9])
        last = seq
    return segments


def main(vis_path, gait_path):
    segments = client_segments(vis_path)
    for number, entry in enumerate(module_clocks(gait_path), 1):
        if not entry['t']:
            print(f'вход {number}: часы модуля не шли')
            continue
        # кусок клиента, где картинки ближе всего к часам модуля
        best, best_n = None, 0
        for seg in segments:
            n = sum(1 for s, t in entry['t'].items() if s in seg and abs(t - seg[s]) < 50)
            if n > best_n:
                best, best_n = seg, n
        first = min(entry['t'])
        events = ', '.join(f'{s} {e}' for s, e in entry['events'][:6])
        print(f'вход {number}: кадры с {first}, события: {events or "нет"}')
        if not best:
            print('  нет трассы клиента')
            continue
        errors = [(s - first, t - best[s]) for s, t in entry['t'].items() if s in best]
        for lo, hi in RANGES:
            part = [e for k, e in errors if lo <= k < hi]
            if not part:
                continue
            sub = [e - round(e) for e in part]
            whole = 100.0 * sum(1 for e in part if abs(e) > 0.5) / len(part)
            print(f'  кадры {lo}-{hi}: {len(part)}, доля мс {statistics.mean(sub):+.3f} (sd {statistics.pstdev(sub):.3f}), '
                  f'мимо на целую мс {whole:.1f}%')


if __name__ == '__main__':
    if len(sys.argv) != 3:
        print(__doc__)
        sys.exit(1)
    main(sys.argv[1], sys.argv[2])
