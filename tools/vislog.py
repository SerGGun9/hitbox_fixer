#!/usr/bin/env python3
"""Разбор hbf_vis.log (журнал hitbox_vis.asi).

  python3 tools/vislog.py summary hbf_vis.log   строки clock и список окон (спавн, расхождение, hbf_vis_mark)
  python3 tools/vislog.py interp hbf_vis.log    рисует ли клиент по правилам движка: позиция каждого кадра
                                                из истории позиций окна, на ex_interp позади своих часов
  python3 tools/vislog.py clock hbf_vis.log     часы клиента по правилу движка: длина кадра, в кадре после
                                                пакета сдвиг на целые мс, на которые часы обгоняли время пакета

Окно журнала: строка "== причина", кадры (по одному на команду), затем строки "ph" — история позиций движка.
"""
import math
import re
import statistics
import sys

FRAME = re.compile(r'^(\d+) ([\d.]+) pkt (\d+) \| pos (\S+) (\S+) (\S+) body (\S+) legs (\S+) gf (\S+) turn (\S+) '
                   r'seq (\d+)/(\d+) \| msg (\S+) anim (\S+) ph (\S+) (\S+)(.*)$')
SERVER = re.compile(r'sv (\S+) ms pos (\S+) (\S+) (\S+) legs (\S+) \((\S+)\) gf (\S+)')
HISTORY = re.compile(r'^ph (\S+) pos (\S+) (\S+) (\S+) yaw (\S+)')
EXTRAP_MAX = 1.2
FRAME_LENGTH = 0.006921  # fps_max 144: 144.5 кадра в секунду


def windows(path):
    window = None
    for line in open(path, encoding='utf-8', errors='replace'):
        line = line.rstrip('\n')
        if line.startswith('== '):
            if window:
                yield window
            window = {'head': line, 'frames': [], 'history': []}
            continue
        if window is None:
            continue
        m = FRAME.match(line)
        if m:
            g = m.groups()
            frame = dict(seq=int(g[0]), time=float(g[1]), packet=int(g[2]), pos=tuple(map(float, g[3:6])),
                         body=float(g[6]), legs=float(g[7]), gf=float(g[8]), turn=float(g[9]), sequence=int(g[10]),
                         gaitsequence=int(g[11]), msg=float(g[12]), anim=float(g[13]), ph=float(g[14]))
            s = SERVER.search(g[16])
            if s:
                v = s.groups()
                frame['server'] = dict(clock_ms=float(v[0]), dpos=tuple(map(float, v[1:4])), legs=float(v[4]),
                                       dlegs=float(v[5]), gf=float(v[6]))
            window['frames'].append(frame)
            continue
        m = HISTORY.match(line)
        if m:
            v = list(map(float, m.groups()))
            window['history'].append(dict(time=v[0], pos=tuple(v[1:4])))
            continue
        if line.startswith('['):
            if window:
                yield window
            window = None
    if window:
        yield window


def interp_of(window):
    return float(window['head'].split('ex_interp ')[1].split(',')[0])


def engine_origin(history, view_time):
    """CL_FindInterpolationUpdates + CL_PureOrigin: история по возрастанию времени."""
    newest = len(history) - 1
    to, start = newest, newest - 1
    for k in range(newest - 1, -1, -1):
        if view_time > history[k]['time']:
            to, start = k + 1, k
            break
    if start < 0:
        return history[-1]['pos']
    a, b = history[start], history[to]
    frac = (view_time - a['time']) / (b['time'] - a['time']) if b['time'] != a['time'] else 1.0
    frac = max(0.0, min(EXTRAP_MAX, frac))
    return tuple(a['pos'][i] + frac * (b['pos'][i] - a['pos'][i]) for i in range(3))


def cmd_summary(path):
    for line in open(path, encoding='utf-8', errors='replace'):
        if line.startswith('[') and 'clock:' in line:
            print(line.rstrip()[:170])
    for window in windows(path):
        print(window['head'][:150])


def cmd_interp(path, interp=None):
    moving = bad = 0
    worst = 0.0
    for window in windows(path):
        history = sorted(window['history'], key=lambda e: e['time'])
        delay = interp_of(window) if interp is None else interp
        for frame in window['frames']:
            known = [e for e in history if e['time'] <= frame['ph'] + 1e-4]
            if len(known) < 2 or known[-1]['time'] < frame['ph'] - 1e-4:
                continue
            if max(abs(known[-1]['pos'][i] - known[-2]['pos'][i]) for i in range(2)) <= 0.5:
                continue
            moving += 1
            pos = engine_origin(known, frame['time'] - delay)
            error = max(abs(pos[i] - frame['pos'][i]) for i in range(3))
            worst = max(worst, error)
            bad += error > 0.05
    print(f'{path}: кадров в движении {moving}, позиция не по правилу (>0.05) {bad}, худшее {worst:.3f}')


def cmd_clock(path):
    errors = []
    for window in windows(path):
        frames = window['frames']
        for a, b, c in zip(frames, frames[1:], frames[2:]):
            if not (b['seq'] == a['seq'] + 1 and c['seq'] == b['seq'] + 1):
                continue
            correction = 0.0
            if b['packet'] != a['packet']:
                delta = (b['time'] - b['msg']) * 1000.0
                whole = max(-7.5, min(7.5, math.trunc(delta)))
                if abs(whole) < abs(delta):
                    correction = whole
            predicted = b['time'] * 1000.0 + FRAME_LENGTH * 1000.0 - correction
            errors.append(c['time'] * 1000.0 - predicted)
    if not errors:
        print(f'{path}: нет кадров подряд')
        return
    off = sum(1 for e in errors if abs(e) > 0.3)
    print(f'{path}: кадров {len(errors)}, ошибка правила {statistics.mean(errors):+.3f} мс '
          f'(sd {statistics.pstdev(errors):.3f}), мимо на ±1 мс: {off} (округление журнала до 0.1 мс)')


if __name__ == '__main__':
    if len(sys.argv) < 3 or sys.argv[1] not in ('summary', 'interp', 'clock'):
        print(__doc__)
        sys.exit(1)
    for log in sys.argv[2:]:
        {'summary': cmd_summary, 'interp': cmd_interp, 'clock': cmd_clock}[sys.argv[1]](log)
