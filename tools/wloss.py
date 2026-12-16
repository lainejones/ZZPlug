"""wloss.py [-n COUNT] [-s BYTES] [-g TICKS] [-d out|in|both] : which packets does the WiFi lose?

The PC's side of wloss (copied to RAM: on the Amiga), started over NetHarness on the wired address.
"""
import argparse, socket, struct, subprocess, sys, threading, time
p = argparse.ArgumentParser()
p.add_argument('-n', type=int, default=400); p.add_argument('-s', type=int, default=100); p.add_argument('-g', type=int, default=1)
p.add_argument('-d', default='both'); p.add_argument('--amiga', default='192.168.50.32'); p.add_argument('--wifi', default='192.168.50.141')
p.add_argument('--pc', default='192.168.50.101'); p.add_argument('--tag', default='')
a = p.parse_args()

def ex(cmd, t=120):
    return subprocess.run([sys.executable, r'C:\projects\NetHarness\host\nhctl.py', '--host', a.amiga, '--port', '7800', '--timeout', str(t), 'EXEC', cmd],
                          capture_output=True, text=True).stdout

def runs(missing):
    out = []
    for m in missing:
        if out and out[-1][1] == m - 1: out[-1][1] = m
        else: out.append([m, m])
    return out

if a.d in ('out', 'both'):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind((a.pc, 7799)); s.settimeout(0.5)
    got, dup, order, stop = set(), 0, 0, False
    def rx():
        global dup, order
        last = -1
        while not stop:
            try: d, f = s.recvfrom(2000)
            except socket.timeout: continue
            if f[0] != a.wifi or len(d) < 8: continue
            q = struct.unpack('>I', d[:4])[0]
            if q in got: dup += 1
            if q < last: order += 1
            last = q; got.add(q)
    t = threading.Thread(target=rx); t.start()
    r = ex(f'RAM:wloss SEND {a.wifi} {a.pc} {a.n} {a.s} {a.g}').split('\n')[1].strip()
    time.sleep(4); stop = True; t.join(); s.close()
    miss = [i for i in range(a.n) if i not in got]; rr = runs(miss)
    print(f'{a.tag} OUT {a.n}x{a.s} gap {a.g}: lost {len(miss)} = {100*len(miss)/a.n:.1f}%, twice {dup}, out of order {order}; longest run {max([y-x+1 for x,y in rr], default=0)}, {len(rr)} gaps [{r}]', flush=True)
if a.d in ('in', 'both'):
    res = []
    secs = int(a.n * max(a.g, 1) * 0.02) + 6
    t = threading.Thread(target=lambda: res.append(ex(f'RAM:wloss RECV {a.wifi} {a.n} {secs}'))); t.start()
    time.sleep(2)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind((a.pc, 0))
    for i in range(a.n):
        s.sendto(struct.pack('>II', i, a.n) + bytes(a.s - 8), (a.wifi, 7799)); time.sleep(a.g * 0.02)
    t.join()
    print(f'{a.tag} IN  {a.n}x{a.s} gap {a.g}:', res[0].replace('\n', ' ').strip()[:220], flush=True)
