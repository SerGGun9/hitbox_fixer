#!/usr/bin/env python3
"""Разбор hbf_vis.log (журнал hitbox_vis.asi).

  python3 tools/vislog.py summary hbf_vis.log   строки clock и список окон (спавн, расхождение, метки)
  python3 tools/vislog.py interp hbf_vis.log    рисует ли клиент по правилам движка: позиция каждого кадра
                                                из истории позиций окна, на ex_interp позади своих часов
  python3 tools/vislog.py clock hbf_vis.log     часы клиента по правилу движка: длина кадра, в кадре после
                                                пакета сдвиг на целые мс, на которые часы обгоняли время пакета
  python3 tools/vislog.py phase hbf_vis.log     ошибка часов модуля (sv) по доле миллисекунды: доли кадров и
                                                средняя фаза по 10 с (держится до сброса часов клиента)
  python3 tools/vislog.py cmds hbf_vis.log      cl_cmdrate ниже fps: ошибка часов модуля в кадре команды по тому,
                                                в каких кадрах команды пришёл пакет (N — пришёл, . — нет)
  python3 tools/vislog.py hb hbf_vis.log        хитбоксы сервера против клиента по частям тела (дальний угол
                                                коробки, юниты): доли кадров и эпизоды больше 2 юнитов
  python3 tools/vislog.py pose hbf_vis.log      верх тела: кадры, где у сервера другая анимация, её кадр,
                                                переход из прошлой анимации, наклон или контроллеры
  python3 tools/vislog.py gait hbf_vis.log      ноги: смены анимации ног с фазой у обеих сторон (где рождается
                                                сдвиг фазы) и кадры, где клиент двигал ноги не один раз
  python3 tools/vislog.py drift hbf_vis.log     сдвиг фазы ног сервера от клиента: где он меняется и остаётся
                                                (копится до прыжка; у нуля цикла смена анимации делает из него
                                                полцикла) и разница ног в этом кадре

Окно журнала: строка "== причина", кадры (по одному на команду), затем строки "ph" — история позиций движка.
С hbf_vis_log 2 кадры пишутся все подряд, а строка "== причина at <номер команды>" только отмечает событие.
"""
import math
import re
import statistics
import sys

FRAME = re.compile(r'^(\d+) ([\d.]+) pkt (\d+) \| pos (\S+) (\S+) (\S+) body (\S+) legs (\S+) gf (\S+) turn (\S+) '
                   r'seq (\d+)/(\d+) \| msg (\S+) anim (\S+) ph (\S+) (\S+)(.*)$')
SERVER = re.compile(r'sv (\S+) ms pos (\S+) (\S+) (\S+) legs (\S+) \((\S+)\) gf (\S+)')
POSE = r'(-?\d+) f (\S+) prev (-?\d+) s (\S+) bl (\d+) (\d+) ct (\d+) (\d+) (\d+) (\d+)'
CLIENT_POSE = re.compile(r'\| up ' + POSE + r' \| gait x(\d+) dt (\S+) from (\S+)')
SERVER_POSE = re.compile(r'svup ' + POSE + r' gseq (-?\d+)')
HITBOXES = re.compile(r'\| hb (\S+) (\S+) (\S+) (\S+) (\S+)')
PARTS = ('голова', 'грудь', 'живот', 'руки', 'ноги')
GAIT_FRAMES = {1: 61, 2: 31, 3: 33, 4: 37, 5: 31, 6: 61, 7: 61}  # кадров в анимациях ног моделей CS (idle1 ... longjump)
HISTORY = re.compile(r'^ph (\S+) pos (\S+) (\S+) (\S+) yaw (\S+)')
EXTRAP_MAX = 1.2
FRAME_LENGTH = 0.006921  # fps_max 144: 144.5 кадра в секунду


def windows(path):
    # hbf_vis_log 2: кадры идут подряд и после строк "[...]" (clock), окно держится до следующей строки "=="
    window, continuous = None, False
    for line in open(path, encoding='utf-8', errors='replace'):
        line = line.rstrip('\n')
        if line.startswith('== log start'):
            continuous = True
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
            c = CLIENT_POSE.search(g[16])
            if c:
                frame['pose'] = pose_of(c.groups())
                frame['gait'] = dict(calls=int(c[11]), dt=float(c[12]), before=float(c[13]))
            s = SERVER.search(g[16])
            if s:
                v = s.groups()
                frame['server'] = dict(clock_ms=float(v[0]), dpos=tuple(map(float, v[1:4])), legs=float(v[4]),
                                       dlegs=float(v[5]), gf=float(v[6]))
                sp = SERVER_POSE.search(g[16])
                if sp:
                    frame['server']['pose'] = pose_of(sp.groups())
                    frame['server']['gaitsequence'] = int(sp[11])
                hb = HITBOXES.search(g[16])
                if hb:
                    frame['server']['hb'] = tuple(map(float, hb.groups()))
            window['frames'].append(frame)
            continue
        m = HISTORY.match(line)
        if m:
            v = list(map(float, m.groups()))
            window['history'].append(dict(time=v[0], pos=tuple(v[1:4])))
            continue
        if line.startswith('[') and not continuous:
            if window:
                yield window
            window = None
    if window:
        yield window


def pose_of(v):
    return dict(sequence=int(v[0]), frame=float(v[1]), prev=int(v[2]), blend=float(v[3]),
                blending=(int(v[4]), int(v[5])), controller=tuple(int(x) for x in v[6:10]))


def all_frames(path):
    """Кадры журнала по номеру команды (окна hbf_vis_log 1 перекрываются), по возрастанию; входы на сервер (номер
    команды падает) — по порядку, не вперемешку."""
    frames, connection, last = {}, 0, None
    for window in windows(path):
        for frame in window['frames']:
            if last is not None and frame['seq'] < last - 1000:
                connection += 1
            last = frame['seq']
            key = (connection, frame['seq'])
            if key not in frames or 'server' in frame:
                frames[key] = frame
    return [frames[key] for key in sorted(frames)]


def gait_diff(client_gf, server_gf, gaitsequence):
    frames = GAIT_FRAMES.get(gaitsequence, 0)
    d = server_gf - client_gf
    return d - frames * math.floor(d / frames + 0.5) if frames else d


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


def cmd_phase(path):
    """Клиент сдвигает часы на целые мс, поэтому ошибка модуля по доле мс постоянна до сброса часов."""
    errors = []
    buckets = {}
    for window in windows(path):
        for frame in window['frames']:
            if 'server' not in frame or abs(frame['server']['clock_ms']) > 3:
                continue
            errors.append(abs(frame['server']['clock_ms']))
            buckets.setdefault(int(frame['time'] // 10), []).append(frame['server']['clock_ms'])
    if not errors:
        print(f'{path}: нет кадров с данными сервера')
        return
    near = 100.0 * sum(1 for e in errors if e < 0.25) / len(errors)
    half = 100.0 * sum(1 for e in errors if 0.25 <= e < 0.75) / len(errors)
    phases = []
    for b in sorted(buckets):
        s = sum(math.sin(2 * math.pi * x) for x in buckets[b])
        c = sum(math.cos(2 * math.pi * x) for x in buckets[b])
        phases.append(f'{b * 10}s {math.atan2(s, c) / (2 * math.pi):+.2f}')
    print(f'{path}: |sv| < 0.25 мс {near:.0f}%, 0.25-0.75 мс {half:.0f}% | фаза по 10 с: ' + ', '.join(phases))


def cmd_cmds(path):
    """Данные сервера приходят на каждую команду, если команд меньше, чем пакетов (cl_cmdrate 72: 48 команд/с)."""
    groups = {}
    for window in windows(path):
        by_seq = {frame['seq']: frame for frame in window['frames']}
        last = None
        for frame in window['frames']:
            if 'server' not in frame:
                continue
            seqs = range(last + 1, frame['seq'] + 1) if last is not None else range(0)
            if 1 <= len(seqs) <= 4 and all(s in by_seq and s - 1 in by_seq for s in seqs):
                pattern = ''.join('N' if by_seq[s]['packet'] != by_seq[s - 1]['packet'] else '.' for s in seqs)
                groups.setdefault(pattern, []).append(frame['server']['clock_ms'])
            last = frame['seq']
    for pattern, v in sorted(groups.items(), key=lambda g: -len(g[1])):
        if len(v) < 5:
            continue
        off = 100.0 * sum(1 for x in v if abs(x) > 1.5) / len(v)
        print(f'{path}: {pattern:5} команд {len(v):4}, sv {statistics.mean(v):+6.2f} мс '
              f'(sd {statistics.pstdev(v):.2f}), |sv| > 1.5 мс: {off:.0f}%')


def cmd_hb(path):
    """Эпизод — кадры подряд, где хоть одна часть дальше 2 юнитов; печатается худший кадр эпизода."""
    frames = [f for f in all_frames(path) if 'hb' in f.get('server', {}) and f['sequence'] <= 100]
    if not frames:
        print(f'{path}: нет кадров со сравнением хитбоксов (нужны hbf_debug 2 и hitbox_fix 2.0.4.5)')
        return
    for i, name in enumerate(PARTS):
        v = [f['server']['hb'][i] for f in frames]
        print(f'{path}: {name:6} кадров {len(v)}, > 1 юн. {100.0 * sum(x > 1 for x in v) / len(v):4.1f}%, '
              f'> 2 юн. {100.0 * sum(x > 2 for x in v) / len(v):4.1f}%, > 5 юн. {100.0 * sum(x > 5 for x in v) / len(v):4.1f}%, '
              f'медиана {statistics.median(v):.2f}, худшее {max(v):.2f}')
    episodes = []
    for f in frames:
        if max(f['server']['hb']) <= 2:
            continue
        if episodes and f['seq'] - episodes[-1][-1]['seq'] <= 20:
            episodes[-1].append(f)
        else:
            episodes.append([f])
    print(f'{path}: эпизодов больше 2 юнитов {len(episodes)}')
    for episode in episodes[:60]:
        worst = max(episode, key=lambda e: max(e['server']['hb']))
        hb = worst['server']['hb']
        sv = worst['server']
        why = f"ноги {sv['dlegs']:+.1f}°, фаза ног {gait_diff(worst['gf'], sv['gf'], worst['gaitsequence']):+.2f}, "               f"сдвиг {max(abs(x) for x in sv['dpos']):.2f}, часы {sv['clock_ms']:+.2f} мс"
        if 'pose' in sv and 'pose' in worst:
            cp, spo = worst['pose'], sv['pose']
            why += f", верх {cp['sequence']}/{spo['sequence']} кадр {cp['frame']:.1f}/{spo['frame']:.1f}"
        print(f"  {episode[0]['time']:9.3f} команды {episode[0]['seq']}-{episode[-1]['seq']} ({len(episode)}): "
              f"{PARTS[hb.index(max(hb))]} {max(hb):.1f} юн. | {why} | анимации клиента {worst['sequence']}/{worst['gaitsequence']}")


def cmd_pose(path):
    """Верх тела клиента против сервера в одном кадре."""
    counts = {}
    shown = 0
    for f in all_frames(path):
        sv = f.get('server', {})
        if 'pose' not in sv or 'pose' not in f or f['sequence'] > 100:
            continue
        c, s = f['pose'], sv['pose']
        diffs = []
        if c['sequence'] != s['sequence']:
            diffs.append('анимация')
        elif abs(c['frame'] - s['frame']) > 1.0:
            diffs.append('кадр')
        if abs(c['blend'] - s['blend']) > 0.1:
            diffs.append('переход')
        if abs(c['blending'][1] - s['blending'][1]) > 2:
            diffs.append('наклон')
        if max(abs(a - b) for a, b in zip(c['controller'], s['controller'])) > 2:
            diffs.append('контроллеры')
        counts['кадров'] = counts.get('кадров', 0) + 1
        for d in diffs:
            counts[d] = counts.get(d, 0) + 1
        if diffs and shown < 40:
            shown += 1
            print(f"  {f['time']:9.3f} {f['seq']}: {', '.join(diffs)} | клиент {c['sequence']} кадр {c['frame']:.2f} "
                  f"прошлая {c['prev']} ({c['blend']:.2f}) bl {c['blending']} ct {c['controller']} | сервер {s['sequence']} "
                  f"кадр {s['frame']:.2f} прошлая {s['prev']} ({s['blend']:.2f}) bl {s['blending']} ct {s['controller']}")
    print(f'{path}: ' + ', '.join(f'{k} {v}' for k, v in counts.items()))


def cmd_gait(path):
    """Смена анимации ног у клиента или сервера: фаза у обеих сторон до и после (переход через ноль цикла даёт
    сдвиг на целый цикл старой анимации). Затем кадры, где клиент двигал ноги не один раз или шагом не длины кадра."""
    frames = all_frames(path)
    previous = None
    for f in frames:
        sv = f.get('server')
        if not sv or 'gaitsequence' not in sv:
            continue
        if previous and previous['seq'] >= f['seq'] - 4 and (
                f['gaitsequence'] != previous['gaitsequence'] or sv['gaitsequence'] != previous['server']['gaitsequence']):
            pv = previous['server']
            print(f"  {f['time']:9.3f} {f['seq']}: ноги клиента {previous['gaitsequence']}->{f['gaitsequence']} "
                  f"фаза {previous['gf']:.2f}->{f['gf']:.2f} | сервера {pv['gaitsequence']}->{sv['gaitsequence']} "
                  f"фаза {pv['gf']:.2f}->{sv['gf']:.2f} | разница {gait_diff(previous['gf'], pv['gf'], previous['gaitsequence']):+.2f}"
                  f"->{gait_diff(f['gf'], sv['gf'], f['gaitsequence']):+.2f}")
        previous = f
    odd = [f for f in frames if 'gait' in f and f['gaitsequence'] and f['sequence'] <= 100 and
           (f['gait']['calls'] != 1 or abs(f['gait']['dt'] - FRAME_LENGTH * 1000) > 1.5)]
    calls = {}
    for f in frames:
        if 'gait' in f and f['gaitsequence']:
            calls[f['gait']['calls']] = calls.get(f['gait']['calls'], 0) + 1
    print(f'{path}: обновлений ног за кадр (кадров): ' + ', '.join(f'x{k}: {v}' for k, v in sorted(calls.items())))
    for f in odd[:30]:
        print(f"  {f['time']:9.3f} {f['seq']}: x{f['gait']['calls']} шаг {f['gait']['dt']:.2f} мс, "
              f"фаза {f['gait']['before']:.2f}->{f['gf']:.2f}, ноги {f['sequence']}/{f['gaitsequence']}")


def cmd_drift(path):
    """Сдвиг фазы ног (сервер минус клиент) меняется и держится: разовые расхождения в один кадр не в счёт."""
    points = [(f, gait_diff(f['gf'], f['server']['gf'], f['gaitsequence'])) for f in all_frames(path)
              if f.get('server', {}).get('gaitsequence') == f['gaitsequence'] and f['gaitsequence'] in GAIT_FRAMES]
    steps = 0
    for (_, before), (f, now), (_, after) in zip(points, points[1:], points[2:]):
        if abs(now - before) > 0.03 and abs(after - now) < 0.03:
            steps += 1
            print(f"  {f['time']:9.3f} {f['seq']}: сдвиг {before:+.2f} -> {now:+.2f}, ноги {f['gaitsequence']}, "
                  f"разница ног {f['server']['dlegs']:+.1f}")
    print(f'{path}: устойчивых изменений сдвига фазы {steps}')


def cmd_stops(path):
    """Остановки: клиент стоит 100 кадров подряд после движения. Ноги стоящего держатся до следующего движения;
    разница ног сервера — в первом кадре с его данными после этого."""
    frames = all_frames(path)
    still, total, kinds, odd = 0, 0, [0, 0, 0], []
    for at in range(1, len(frames)):
        f, previous = frames[at], frames[at - 1]
        if f['seq'] < previous['seq'] or max(abs(a - b) for a, b in zip(f['pos'], previous['pos'])) > 0.0005:
            still = 0
            continue
        still += 1
        if still != 100:
            continue
        server = next((g for g in frames[at:at + 20] if 'server' in g), None)
        if not server:
            continue
        total += 1
        d = server['server']['dlegs']
        kind = 0 if abs(d) <= 1.5 else 1 if abs(d) < 60 else 2
        kinds[kind] += 1
        if kind:
            odd.append(f"  {server['time']:9.3f} {server['seq']}: ноги {d:+.1f}, корпус {server['body']:.1f}")
    print(f'{path}: остановок {total}, ноги совпали (до 1.5°) {kinds[0]}, разошлись меньше чем на 60° {kinds[1]}, '
          f'по разные стороны корпуса {kinds[2]}')
    print('\n'.join(odd))


if __name__ == '__main__':
    commands = {'summary': cmd_summary, 'interp': cmd_interp, 'clock': cmd_clock, 'phase': cmd_phase, 'cmds': cmd_cmds,
                'hb': cmd_hb, 'pose': cmd_pose, 'gait': cmd_gait, 'drift': cmd_drift, 'stops': cmd_stops}
    if len(sys.argv) < 3 or sys.argv[1] not in commands:
        print(__doc__)
        sys.exit(1)
    for log in sys.argv[2:]:
        commands[sys.argv[1]](log)
