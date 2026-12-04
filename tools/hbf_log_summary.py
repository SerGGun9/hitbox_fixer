# Сводка hbf_gait.log (hbf_gait_log 1/2): по строке на каждое записанное обновление ног, повторяющиеся снимки свёрнуты.
# Запуск: python3 tools/hbf_log_summary.py hbf_gait.log
import re,sys
L=open(sys.argv[1],encoding='latin-1').read().splitlines()
i=0
last=None
while i<len(L):
    l=L[i]
    m=re.match(r'\[HBF ([\d.]+)\] "(.*?)"(?: sees "(.*?)")?: (.*)',l)
    if not m: i+=1; continue
    t,host,pl,reason=m.groups()
    if pl is None: print(f'{t:>9} *** {reason}'); i+=1; continue
    lg=re.search(r'legs (\S+) -> (\S+), body (\S+), twist (\S+), turn speed (\S+) -> (\S+)',L[i+1]).groups()
    fr=re.search(r'frames (\d+) \((\S+)\.\.(\S+) ms\), walking (\d+), long (\d+), moved (\S+) \((\S+) (\S+) (\S+)\)',L[i+2]).groups()
    pg=re.search(r'prevgaitorigin (\S+) (\S+) (\S+) -> (\S+) (\S+) (\S+)',L[i+3]).groups()
    ct=re.search(r'gaitframe (\S+), gaitmovement (\S+), clTime (\S+), clOldTime (\S+)',L[i+4]).groups()
    key=(lg[1],lg[2],lg[5],pg[3:])
    if reason in('snapshot','micro-move below walking speed') and key==last:
        i+=6; continue
    last=key
    print(f'{t:>9} {reason[:22]:22} legs {lg[0]:>8}->{lg[1]:>8} body {lg[2]:>8} tw {lg[3]:>8} mode {lg[4]}->{lg[5]} fr {fr[0]}({fr[1]}..{fr[2]}) mv {float(fr[5]):8.3f} ({float(fr[6]):.2f} {float(fr[7]):.2f} {float(fr[8]):.2f}) at ({float(pg[3]):.2f} {float(pg[4]):.2f} {float(pg[5]):.2f}) cl {ct[2]}')
    i+=6
