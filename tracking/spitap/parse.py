"""Parse spitap logs into Roy SPI messages: [type][len][chan][payload...]."""
import sys, collections

def msgs(buf):
    i = 0
    while i + 3 <= len(buf):
        t, n, c = buf[i], buf[i+1], buf[i+2]
        if t == 0:
            i += 1; continue
        yield t, c, buf[i+3:i+3+n]
        i += 3 + n

def records(path):
    for line in open(path, errors='replace'):
        f = line.split()
        if len(f) < 4 or f[2] != 'spi' or '|' not in f: continue
        t = float(f[0]); tx = rx = b''
        for x in f:
            if x.startswith('tx='): tx = bytes.fromhex(x[3:])
            if x.startswith('rx='): rx = bytes.fromhex(x[3:])
        yield t, tx, rx

if __name__ == '__main__':
    path = sys.argv[1]
    mode = sys.argv[2] if len(sys.argv) > 2 else 'summary'
    cnt = collections.Counter(); ex = {}
    for t, tx, rx in records(path):
        for d, b in (('H>R', tx), ('R>H', rx)):
            for typ, ch, p in msgs(b):
                k = (d, typ, ch, len(p))
                cnt[k] += 1; ex.setdefault(k, []).append((t, p))
                if mode == 'dump': print(f'{t:.6f} {d} {typ:02x} ch={ch:02x} {p.hex()}')
    if mode == 'summary':
        for k in sorted(cnt):
            print(k[0], f'type={k[1]:02x} ch={k[2]:02x} len={k[3]:3d} n={cnt[k]:5d}', ex[k][0][1].hex()[:80], '|', ex[k][-1][1].hex()[:80])
