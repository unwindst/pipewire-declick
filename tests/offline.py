#!/usr/bin/env python3
"""Checks the audio processing without PipeWire: python3 tests/offline.py [music folder] [another pw-declick.c]

Builds ../pw-declick.c as a library and runs music through it. Does not touch the sound of the computer.
The second argument is for comparing with another version of the filter.
Needs: gcc, pkg-config, ffmpeg, python-numpy. Music: any files (drums, speech, various), preferably 10+ minutes.
"""
import ctypes, glob, multiprocessing, os, subprocess, sys, tempfile
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.abspath(sys.argv[2] if len(sys.argv) > 2 else os.path.join(HERE, '..', 'pw-declick.c'))
FS, B = 48000, 1024
HARNESS = '''
#define DECLICK_NO_MAIN
#include "%s"
static struct chan C2[2];
void init(void) { for (int i = 0; i <= FADE; i++) curve[i] = 0.5f + 0.5f * cosf((float)M_PI * i / FADE);
    chan_reset(&C2[0]); chan_reset(&C2[1]); trig = splices = 0; }
int steps(void) { return trig; }
int nsplices(void) { return splices; }
void go(const float *l, const float *r, float *a, float *b, long n, long q) {
    for (long i = 0; i + q <= n; i += q) { const float *p[2] = { l + i, r + i };
        float *w[2] = { a + i, b + i };
        check_step(C2, p, 2, q); run_all(C2, p, w, 2, q); } }
'''
lib, music = None, []           # filled in before the checks start, the worker processes inherit them


def build(d):
    c, so = f'{d}/h.c', f'{d}/h.so'
    open(c, 'w').write(HARNESS % SRC)
    flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'libpipewire-0.3'], text=True).split()
    subprocess.check_call(['gcc', '-O2', '-w', '-shared', '-fPIC', '-o', so, c, *flags, '-lm'])
    subprocess.check_call(['gcc', '-O2', '-w', f'-DSRC="{SRC}"', '-o', f'{d}/stream', f'{HERE}/stream.c', *flags, '-lm'])
    so = ctypes.CDLL(so)
    p = np.ctypeslib.ndpointer(np.float32, flags='C')
    so.go.argtypes = [p, p, p, p, ctypes.c_long, ctypes.c_long]
    return so


def run(l, r, q=B):
    l, r = (np.ascontiguousarray(v, np.float32) for v in (l, r))
    a, b = np.zeros_like(l), np.zeros_like(r)
    lib.init()
    lib.go(l, r, a, b, len(l), q)
    return a, b, lib.steps(), lib.nsplices()


def decode(path):
    raw = subprocess.run(['ffmpeg', '-v', 'error', '-i', path, '-f', 'f32le', '-ac', '2', '-ar', str(FS), '-'], capture_output=True).stdout
    x = np.frombuffer(raw, '<f4').reshape(-1, 2)
    return x[:, 0].copy(), x[:, 1].copy()


# Each check returns numbers, main adds them up.

def untouched(k, o):
    """Untouched music with different block boundaries: how many volume steps and splices the filter sees there. Other
    changes of the sound do not count here, compare.py looks for those."""
    l, r = music[k]
    return sum(run(l[o:], r[o:])[2:])


SLIDERS = (('slow slider', 2, .01), ('medium slider', 1, .015), ('fast slider', 1, .04), ('25% steps', 30, .25))


def slider(kind, seed):
    """Volume in steps: the level jump at the boundary must disappear, and one block later the new volume must be there.
    Both channels are looked at. Returns the jumps without the filter, with it, and the errors one block later."""
    _, every, d = SLIDERS[kind]
    rng = np.random.default_rng(seed)
    raw, res, late = [], [], []
    for t in range(200):
        if len(res) > 1200:
            break
        l, r = music[rng.integers(len(music))]
        n = 90 * B
        if len(l) < n + B:
            continue
        a = int(rng.integers(0, len(l) - n)); l, r = l[a:a + n], r[a:a + n]
        if min(np.sqrt((v.reshape(-1, B) ** 2).mean(1)).min() for v in (l, r)) < .004:
            continue
        p, s, v = (.3, 1, []) if t % 2 else (.85, -1, [])
        for b in range(90):
            if b >= 20 and (b - 20) % every == 0 and .25 < p + s * d < .95:
                p += s * d
            v.append(p)
        g = np.repeat(np.array(v, np.float32) ** 3, B)
        db = lambda z, x, w: 20 * np.log10(abs(np.median(z[w] / x[w])) + 1e-9)
        for x, y in zip((l, r), run(l * g, r * g)):
            for b in range(21, 88):
                c = b * B
                old, new, end = (c - 24 + np.where(abs(x[c - 24:c]) > .01)[0], c + np.where(abs(x[c:c + 24]) > .01)[0],
                                 c + B + np.where(abs(x[c + B:c + B + 24]) > .01)[0])
                if v[b] == v[b - 1] or len(old) < 6 or len(new) < 6:
                    continue
                raw.append(abs(db(x * g, x, new) - db(x * g, x, old))); res.append(abs(db(y, x, new) - db(y, x, old)))
                if v[b + 1] == v[b] and len(end) >= 6:
                    late.append(abs(db(y, x * g, end)))
    return raw, res, late


def pauses(seed):
    """Pauses: the tail is no louder than the music, in either channel, and no longer than 50 ms. Many sounds die away sooner by
    themselves, so a tail that is cut short shows only in the typical length."""
    rng = np.random.default_rng(seed)
    peak, length = 0.0, []
    for t in range(250):
        m = music[rng.integers(len(music))]
        if len(m[0]) < 40 * B:
            continue
        a = int(rng.integers(0, len(m[0]) - 32 * B))
        x = [v[a:a + 24 * B] for v in m]
        for p, y in zip(x, run(*(np.r_[v, np.zeros(8 * B, np.float32)] for v in x))):
            tail = abs(y[24 * B:]); nz = np.where(tail > 1e-7)[0]
            if abs(p[-1536:]).max() > .01:
                peak = max(peak, float(tail.max() / abs(p[-1536:]).max()))
            if abs(p[-4:]).max() > .01:
                length.append((nz[-1] + 1) / 48 if len(nz) else 0)
    return peak, length


def cuts(seed):
    """A splice without silence (seek, lost piece). It must not be taken for a volume step that amplifies the new sound.
    Overlap of old and new sound in an ordinary splice is counted separately, for information only."""
    rng = np.random.default_rng(seed)
    n = taken = loud = overlap = 0
    worst = 1.0
    for t in range(6000):
        (l, r), (l2, r2) = (music[k] for k in rng.integers(len(music), size=2))
        a, b, g = int(rng.integers(0, len(l) - 9 * B)), int(rng.integers(0, len(l2) - 9 * B)), rng.uniform(.05, 1)
        x, z = (np.r_[p[a:a + 4 * B], q[b:b + 2 * B] * g] for p, q in ((l, l2), (r, r2)))
        around = max(abs(x[2 * B:]).max(), abs(z[2 * B:]).max())
        if around < .02:
            continue
        ya, yb, steps, _ = run(x, z)
        up = max(abs(ya[4 * B:]).max(), abs(yb[4 * B:]).max()) / around
        n += 1
        if steps:
            taken += 1
            loud += up > 1.26; worst = max(worst, float(up))
        else:
            overlap += up > 1.26
    return n, taken, loud, worst, overlap


def short_sounds():
    """Short sounds after silence must not get lost."""
    rng = np.random.default_rng(5)
    lost = 0
    for k in range(300):
        n = int(rng.integers(300, 8000)); t = np.arange(n) / FS; env = np.exp(-t * rng.uniform(15, 400))
        s = (rng.normal(0, .3, n) if k % 2 else np.sin(2 * np.pi * rng.uniform(60, 4000) * t) * .6) * env
        x = np.zeros(24 * B, np.float32); o = int(rng.integers(9000, 11000)); x[o:o + n] = s
        y = run(x, x)[0]
        lost += (y ** 2).sum() < .5 * (x ** 2).sum()
    return lost


def strange():
    l, r = music[0][0][:8 * FS].copy(), music[0][1][:8 * FS].copy()
    l[len(l) // 3], l[len(l) // 2], r[len(r) // 4], r[len(r) // 5] = np.nan, np.inf, np.nan, -np.inf
    a, b, *_ = run(l, r)
    return float((~np.isfinite(a)).sum() + (~np.isfinite(b)).sum())


def main():
    global lib, music
    folder = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, 'music')
    files = [f for e in ('ogg', 'mp3', 'flac', 'wav', 'opus', 'm4a') for f in glob.glob(f'{folder}/**/*.{e}', recursive=True)]
    music = [m for m in map(decode, sorted(files)) if len(m[0]) > 3 * FS]
    if not music:
        sys.exit(f'No music in {folder}')
    bad = 0
    minutes = sum(len(l) for l, _ in music) / FS / 60

    def report(name, value, limit, unit=''):
        nonlocal bad
        ok = value <= limit
        bad += not ok
        print(f'{"OK  " if ok else "FAIL"} {name}: {value:.3f}{unit} (limit {limit}{unit})')

    with tempfile.TemporaryDirectory(prefix='declick-test-') as d:
        lib = build(d)
        with multiprocessing.get_context('fork').Pool(min(8, os.cpu_count() or 1)) as pool:
            go = pool.apply_async
            clean = [go(untouched, (k, o)) for o in (0, 320, 640) for k in range(len(music))]
            sl = [[go(slider, (k, seed)) for seed in (5, 6)] for k in range(len(SLIDERS))]
            pa, cu = [go(pauses, (s,)) for s in (1, 2)], [go(cuts, (s,)) for s in (1, 2, 3, 4)]
            sh, st = go(short_sounds), go(strange)

            report('false volume steps and splices per hour', sum(c.get() for c in clean) / (3 * minutes) * 60, 40)
            for (name, *_), parts in zip(SLIDERS, sl):
                raw, res, late = (sum(v, []) for v in zip(*(p.get() for p in parts)))
                if res:
                    raw, res = np.array(raw), np.array(res)
                    report(f'{name}, steps still there (without the filter {raw.mean():.2f} dB each, {len(res)} steps, now {res.mean():.3f} dB on average)', 100 * (res > raw / 2).mean(), 5, '%')
                    report(f'{name}, typical jump that remains', float(np.median(res)), .01, ' dB')
                    if late:
                        report(f'{name}, the new volume is not there one block later', 100 * (np.array(late) > .1).mean(), 2, '%')
                else:
                    bad += 1
                    print(f'FAIL {name}: no suitable music, check not done')
            peak, length = zip(*(p.get() for p in pa)); length = sum(length, [])
            report('pause tail relative to the music', max(peak), 1.27)
            report('longest tail', max(length), 51, ' ms')
            report('typical tail is shorter than 50 ms by', 50 - float(np.median(length)), 15, ' ms')
            n, taken, loud, worst, overlap = zip(*(c.get() for c in cu))
            report(f'splices amplified as volume steps, of {sum(taken)} taken for one ({sum(n)} in all)', sum(loud), sum(taken) // 1000)
            report('worst such gain', 20 * np.log10(max(worst)), 2.1, ' dB')
            print(f'      for information: splices where the overlap is 2 dB louder than the music: {sum(overlap)}')
            report('weakened short sounds, of 300', sh.get(), 12)
            report('NaN/Inf in the output', st.get(), 0)
        p = subprocess.run([f'{d}/stream'], capture_output=True, text=True)
        print(p.stdout, end='')
        bad += p.returncode if p.returncode >= 0 else 1
    print('Result:', 'all good' if not bad else f'problems: {bad}')
    sys.exit(bool(bad))


if __name__ == '__main__':
    main()
