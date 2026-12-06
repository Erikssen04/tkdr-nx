#!/usr/bin/env python3
"""CPU real por hilo de un proceso, leída de /proc (dentro del contenedor).
Uso: cpu_probe.py <pid> <segundos_hasta_inicio> <duracion>  -> ms de CPU por segundo, por nombre de hilo."""
import os, sys, time
pid, start, dur = int(sys.argv[1]), float(sys.argv[2]), float(sys.argv[3])
HZ = os.sysconf('SC_CLK_TCK')

def snap():
    out = {}
    for tid in os.listdir(f'/proc/{pid}/task'):
        try:
            name = open(f'/proc/{pid}/task/{tid}/comm').read().strip()
            f = open(f'/proc/{pid}/task/{tid}/stat').read().rsplit(')', 1)[1].split()
            out[tid] = (name, int(f[11]) + int(f[12]))  # utime + stime
        except OSError:
            pass
    return out

time.sleep(start)
a = snap(); time.sleep(dur); b = snap()
per = {}
for tid, (name, t1) in b.items():
    t0 = a.get(tid, (name, t1))[1] if tid in a else 0
    ms = (t1 - t0) * 1000.0 / HZ / dur
    key = 'rw' if name == 'rw' else ('llvmpipe' if name.startswith('llvmpipe') else name)
    n, tot, mx = per.get(key, (0, 0.0, 0.0))
    per[key] = (n + 1, tot + ms, max(mx, ms))
print(f'cpu_probe: {dur:.0f} s desde t+{start:.0f} s (ms de CPU por segundo de reloj)')
for k, (n, tot, mx) in sorted(per.items(), key=lambda x: -x[1][1]):
    print(f'  {k:<18} hilos={n:<3} total={tot:7.1f}  max_hilo={mx:7.1f}')
