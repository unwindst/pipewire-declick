#!/usr/bin/env python3
"""Better or worse? python3 tests/compare.py <music folder> <previous pw-declick.c> [new pw-declick.c]

Runs both versions through the same cases and prints a before / after table: share of bad cases, lower is better.
Both versions get the same cases, so a difference is judged by the cases that changed: WORSE if they got worse much more often than
better (2.5 sigma), or if the share grew by a tenth. Differences below 0.3% are ignored.
The limits in offline.py depend on the music; here both versions get the same music. To get the previous version:
    git show HEAD:pw-declick.c > /tmp/old.c
Does not touch the sound of the computer. Needs the same as offline.py; preferably 20+ minutes of varied music.
"""
import glob, importlib.util, multiprocessing, os, sys, tempfile
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
FS, B, WORKERS = 48000, 1024, 4
libs, music = [], []


def load(src, folder):
    spec = importlib.util.spec_from_file_location('offline', f'{HERE}/offline.py')
    o = importlib.util.module_from_spec(spec); spec.loader.exec_module(o)
    o.SRC = os.path.abspath(src); d = f'{folder}/{len(libs)}'; os.mkdir(d); o.lib = o.build(d)
    return o


def rough(v): return abs(np.diff(v, 3))
def sharp(y, x, a, b, before, after):
    """How many times sharper the boundary a..b is than the music on both sides (worst channel)"""
    w = []
    for p, q in zip(y, x):
        parts = [np.percentile(rough(q[i:j]), 99) for i, j in (before, after) if j - i > 100]
        w.append(rough(p)[max(a, 0):b].max() / (max(parts) + 1e-4))
    return max(w)
def louder(y, x, s, n=2400): return max(abs(p[s:s + n]).max() for p in y) / max(max(abs(q[s - 2048:s + n]).max() for q in x), 1e-3)
def side(l, r, w=240):
    e = [(v[:len(v) // w * w].reshape(-1, w) ** 2).mean(1) + 1e-12 for v in (l, r)]
    return 10 * np.log10(e[0] / e[1]), 10 * np.log10(e[0] + e[1])
def resample(x, up=160, dn=147, taps=24):
    """44.1 -> 48 kHz with a short sinc, as in PipeWire: adds ringing around a cut-off"""
    n = len(x) * up // dn - taps * 2; p = np.arange(n) * dn / up; k = np.floor(p).astype(int); y = np.zeros(n); q = np.r_[np.zeros(taps), x, np.zeros(taps)]
    for j in range(-taps + 1, taps + 1):
        u = p - (k + j)
        y += q[k + j + taps] * np.sinc(u * .97) * .97 * np.i0(9 * np.sqrt(np.clip(1 - (u / taps) ** 2, 0, 1))) / np.i0(9)
    y[abs(y) < 1e-9] = 0
    return y.astype(np.float32)[:n // B * B]


def cases(seed):
    """Random cases. For each version: (measure, bad or not; a share from 0 to 1 where it is not a yes or no)"""
    rng = np.random.default_rng(seed); out = [[] for _ in libs]
    z = lambda n: np.zeros(n, np.float32)
    def piece(n):
        while True:
            m = music[rng.integers(len(music))]; a = int(rng.integers(0, len(m[0]) - n)); p = [v[a:a + n] for v in m]
            if min(abs(v[-B:]).max() for v in p) > .02 and min(abs(v[:B]).max() for v in p) > .02: return p
    for t in range(130):
        P, Q, s, g = piece(12 * B), piece(12 * B), 5 * B, np.float32(rng.uniform(.2, 1))
        e = int(rng.integers(0, 12)) * (t % 2); step = np.repeat(np.where(np.arange(12) < 5, .6, rng.choice([.35, .55, .57, .63, .65, .85])) ** 3, B).astype(np.float32)
        slider = np.repeat(np.clip(.8 - .03 * (t % 4 + 1) / 2 * (np.arange(12) - 4), .05, .8) ** 3, B).astype(np.float32)
        cut = int(rng.integers(0, B)); n = 6 * B; q = np.arange(n) / FS
        hit = (rng.normal(0, .3, n) if t % 2 else .6 * np.sin(2 * np.pi * rng.uniform(60, 4000) * q)) * np.exp(-q * rng.uniform(15, 400)); hit = hit.astype(np.float32)
        gap44 = [resample(np.r_[p[:5 * B + cut], z(3 * B), v[:4 * B - cut]]) for p, v in zip(P, Q)]
        end44, start44 = (5 * B + cut) * 160 // 147, (8 * B + cut) * 160 // 147
        # Spotify on resume: a piece of the old sound, cut mid-wave, then the new one from almost nothing
        rest = int(rng.integers(300, 3000)); soft = np.minimum(np.arange(7 * B) / 6000, 1).astype(np.float32) ** 2
        left = [resample(np.r_[z(4 * B), p[:rest], (v[:7 * B] * soft)[:7 * B - rest]]) for p, v in zip(P, Q)]; endleft = (4 * B + rest) * 160 // 147
        X = {
            'pause': [np.r_[p[:s - e], z(e + 4 * B), v[:3 * B]] for p, v in zip(P, Q)],
            '44': gap44,
            'splice': [np.r_[p[:s], v[:7 * B] * g] for p, v in zip(P, Q)],
            'two, pause': [np.r_[p[:s], z(7 * B)] + v * g for p, v in zip(P, Q)],
            'two, start': [np.r_[z(s), p[s:]] + v * g for p, v in zip(P, Q)],
            'volume': [p * step for p in P],
            'two, volume': [p * step * g + v * .7 for p, v in zip(P, Q)],
            'two, slider': [p * slider * g + v * .7 for p, v in zip(P, Q)],
            'leftover': left,
            'hit': [p * g + np.r_[z(s), hit, z(B)] for p in P],
        }
        for k, o in enumerate(libs):
            Y = {name: o.run(*x)[:2] for name, x in X.items()}; add = lambda name, bad: out[k].append((name, float(bad)))
            x, y, a = X['pause'], Y['pause'], s - e
            add('cut-off 3x sharper than music', sharp(y, x, a - 4, a + 4, (a - 2048, a - 8), (0, 0)) > 3)
            add('tail 2 dB louder than music', louder([v[:9 * B] for v in y], x, a) > 1.26)
            add('fade-out itself 3x sharper than music', sharp(y, x, a + 4, a + 2600, (a - 2048, a - 8), (0, 0)) > 3)
            add('fade-out: how much shorter than 50 ms', 1 - np.mean([(np.flatnonzero(abs(p[a:a + 2400]) > 1e-7).max(initial=-1) + 1) / 2400 for p in y]))
            top = side(*(v[a - 2400:a] for v in x)); i, lv = side(*(v[s:s + 1920] for v in y)); ok = lv > max(-50, top[1].max() - 20)
            add('fade-out drifts sideways by 10 dB', abs(i - np.median(top[0]))[ok].max(initial=0) > 10)
            r = 9 * B; (i, lv), (j, _) = side(*(v[r:r + 1920] for v in y)), side(*(v[r:r + 1920] for v in x))
            add('resume drifts sideways by 6 dB', abs(i - j)[lv > -50].max(initial=0) > 6)
            add('resume 3x sharper than music', sharp(y, x, r - 4, r + 100, (0, 0), (r + 108, r + 2048)) > 3)
            x, y = X['44'], Y['44']
            add('44.1 kHz: cut-off 3x sharper than music', sharp(y, x, end44 - 9, end44 + 60, (end44 - 2048, end44 - 60), (0, 0)) > 3)
            add('44.1 kHz: resume 2x sharper than music', sharp(y, x, start44 - 60, start44 + 200, (0, 0), (start44 + 300, len(x[0]))) > 2)
            x, y = X['leftover'], Y['leftover']
            add('resume with a leftover of the old sound: 3x sharper', sharp(y, x, endleft - 40, endleft + 12, (endleft - min(rest, 1000), endleft - 60), (endleft + 1000, endleft + 4000)) > 3)
            for name, label in (('splice', 'splice'), ('two, pause', 'pause of one of two sources'), ('two, start', 'start of a second source'), ('volume', 'volume step'), ('two, volume', 'volume step of one of two sources')):
                add(f'{label}: 3x sharper than music', sharp(Y[name], X[name], s - 4, s + 4, (s - 2048, s - 8), (s + 8, s + 2048)) > 3)
            level = lambda v: np.sqrt((v[s + 2 * B:s + 3 * B] ** 2).mean()) + 1e-5
            add('volume step: 0.5 dB off two blocks later', max(abs(20 * np.log10(level(p) / level(q))) for p, q in zip(Y['volume'], X['volume'])) > .5)
            x, y = X['two, slider'], Y['two, slider']
            add('slider of one of two sources: a step 3x sharper', max(sharp(y, x, b - 4, b + 4, (b - 1000, b - 8), (b + 8, b + 1000)) for b in range(s, 11 * B, B)) > 3)
            add('splice 2 dB louder than music', louder(Y['splice'], X['splice'], s) > 1.26)
            add('start of a hit over music damaged', sum(((p[s:s + 480] - v[s:s + 480]) ** 2).sum() for p, v in zip(Y['hit'], X['hit'])) > .25 * 2 * (hit[:480] ** 2).sum())
    return out


def clean(k):
    """Untouched music: false triggers. Pauses and real breaks in the recording itself are not counted."""
    l, r = music[k]; res = []
    for o in libs:
        n = 0
        for off in (0, 341, 682):
            a, b, steps, spl = o.run(l[off:], r[off:]); m = len(a) // B * B
            d = np.maximum(abs(a[:m] - l[off:][:m]), abs(b[:m] - r[off:][:m])).reshape(-1, B).max(1) > .003
            first = np.where(d[1:] & ~d[:-1])[0] + 1                         # blocks where a change begins
            for i in first[first > 4]:
                c = off + i * B; q = slice(max(0, c - 3 * B), c + B)
                if ((l[q] == 0) & (r[q] == 0)).sum() >= 8: continue              # a pause in the recording itself
                h = [rough(v[max(0, c - 2048):c + 2048]) for v in (l, r)]; c = min(c, 2048)
                n += max(q[c - 4:c + 2].max() / (np.percentile(q, 99) + 1e-4) for q in h) < 10
        res.append(n)
    return 3 * len(l) / FS / 3600, res


def pulses():
    """Short pulses with exact zeros in between: the output must not be louder than the input"""
    t = np.arange(FS // 2) / FS; res = []
    for o in libs:
        w = 0
        for f in (100, 200, 440, 1000):
            for d in (.05, .125, .5):
                p = (f * t) % 1; x = (.1 * np.sin(np.pi * p / d) * (p < d)).astype(np.float32); w = max(w, float(abs(o.run(x, x)[0]).max() / .1))
        res.append(w)
    return res


def main():
    files = [f for e in ('ogg', 'mp3', 'flac', 'wav', 'opus', 'm4a') for f in glob.glob(f'{sys.argv[1]}/**/*.{e}', recursive=True)]
    with tempfile.TemporaryDirectory(prefix='declick-cmp-') as d:
        for src in (sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else f'{HERE}/../pw-declick.c'): libs.append(load(src, d))
        music.extend(m for m in map(libs[0].decode, sorted(files)) if len(m[0]) > 13 * B)
        with multiprocessing.get_context('fork').Pool(WORKERS) as pool:
            hours, false = zip(*pool.map(clean, range(len(music)), 1)); R = pool.map(cases, range(16), 1)
        names = list(dict.fromkeys(n for n, _ in R[0][0])); rows = []
        for n in names:
            u, v = (np.array([v for r in R for m, v in r[k] if m == n]) for k in (0, 1)); up, down = (v > u).sum(), (v < u).sum()
            rows.append((n + ', %', 100 * u.mean(), 100 * v.mean(), .3, (up - down) / max(up + down, 1) ** .5))
        rows.append((f'false changes of untouched music, per hour ({"/".join(map(str, np.sum(false, 0)))} found)', *(np.sum(false, 0) / sum(hours)), 1, 0))
        rows.append(('pulses with zeros: times louder than input', *pulses(), .1, 0))
    worse = 0
    print(f'{str(16 * 130) + " cases, %.0f min of music" % (sum(hours) * 20):<62}{"before":>8}{"after":>8}')
    for n, a, b, slack, sigma in rows:
        bad = b > a * 1.1 + slack or b > a + slack and sigma > 2.5; worse += bad
        good = b < a / 1.1 - slack or b < a - slack and sigma < -2.5
        print(f'{n:<62}{a:8.2f}{b:8.2f}  {"WORSE" if bad else "better" if good else ""}')
    sys.exit(bool(worse))


if __name__ == '__main__': main()
