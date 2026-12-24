#!/usr/bin/env python3
"""Do the tests notice a broken filter? python3 tests/broken.py [live | music <folder>]

Breaks ../pw-declick.c in many ways, one at a time, and runs tests/stream.c on every version. Each breakage has to be noticed
by at least one check, and each check has to notice at least one breakage: a check that cannot fail proves nothing.
With "live" does the same with tests/isolated.sh and tests/watchdog.sh: for each of their checks a version on which it has to fail.
With "music <folder>" does it for the checks of tests/offline.py that need music: those limits that hold on this music unbroken.
Takes 2 minutes. Needs the same as offline.py (isolated.sh). After adding a check or a rule, add a breakage here.
"""
import concurrent.futures, os, re, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = open(f'{HERE}/../pw-declick.c').read()
# what is broken: the text in the source and what to put there, possibly several pairs
BROKEN = {
    'the filter does nothing': ('if (nch == CH) run_all(f->ch, src, dst, CH, n);', 'if (nch == CH) for (c = 0; c < CH; c++) { if (src[c]) memcpy(dst[c], src[c], n * 4); else memset(dst[c], 0, n * 4); f->ch[c].silent = 1; }'),
    'the output is silent': ('dst[k][i] = v;', 'dst[k][i] = 0;'),
    'no fade-in': ('v *= 1.0f - old; c->in++;', 'c->in++;'),
    'the volume curve is coarse': ('#define FADE 14400', '#define FADE 480'),
    'no tail': ('v += old * c->tail[c->out]', 'v += 0 * c->tail[c->out]'),
    'no volume steps, no splices': ('if (n < SHORT ||', 'if (1 ||'),
    'splices are not smoothed': ('if (!torn) return 0;', 'return 0;'),
    'blocks shorter than 128 are not examined': ('(n < FITN && !suspicious(ch, src, nch))', 'n < FITN'),
    'the correction starts in a silent channel': ('if (c->silent) continue;        /* otherwise', '/* otherwise'),
    'a loud correction is dropped, not sped up': ('if ((speed *= 2) > 8)', 'if ((speed *= 2) > 1)'),
    'a loud correction is left as it is': ('return after > LOUD * around;', 'return 0;', 'hurry(ch, src, nch, n);', ''),
    'one factor for both channels': ('own[j] = w;', ';'),
    'the glide does not hurry before a hit': ('hurry(ch, src, nch, n);', ''),
    'lost blocks are not filled': ('conceal(f, src, n);', ';'),
    'no crossfade after a lost block': ('resume(f, src, n);', 'f->plc = 0;'),
    'the filling repeats the sound before the pause': ('if (len >= 240 && i >= len)', 'if (0)'),
    'the filling mirrors the input': ('return c->hist[(c->hpos - 1 - i) & (HIST - 1)];', 'return c->raw[(c->rpos - 1 - i) & (HIST - 1)];'),
    'any number of blocks is filled': ('else if (!f->plc && (', 'else if (('),
    'a stopped graph is not noticed': ('if (now - f->last > STALL)', 'if (0)'),
    'a late call counts as a stop': ('#define STALL 500000000LL', '#define STALL 50000000LL'),
    'every call counts as a stop': ('#define STALL 500000000LL', '#define STALL 5000000LL'),
    'cuts at the end of a block are not seen': ('(run[k] >= 8 || cut_off(c))', '0'),
    'cuts in the last 7 samples are not seen': ('(run[k] >= 8 || cut_off(c))', 'run[k] >= 8'),
    'the channels are cut separately': ('near |= cut[k] ||', 'near = 0 && cut[k] ||'),
    'the channels start separately': ('if (!x || (o != k && !ch[o].silent)) continue;', 'if (!x || o != k) continue;'),
    'a channel does not join the other one': ('if (o == k || d->silent ||', 'if (1 ||'),
    'every channel has a tail model of its own': ('extend(&ch[k], OWN);', 'extend(&ch[k], TAIL); continue;'),
    'the shared tail model is used from the start': ('m > 1 && k < nch', 'k < 0'),
    'a swelling tail is not held': ('if (slope > 0)', 'if (0)'),
    'pulses are treated as breaks': ('return c->pulses >= PULSES && !c->wait;', 'return 0;'),
    'any short gap counts as a pulse': ('(c->torn || rise_len(x + i, n - i) == RISE)', '0'),
    'pulses are never forgotten': ('c->since++ > PMEM', '0'),
    'leftovers are not seen': ('if (best <= sharp * usual) continue;', 'continue;'),
    'a leftover in the first block is not muted': ('mute &= ch[k].silent;', 'mute = 0;'),
    'a cropped sound gets a long fade-in': ('if (short_sound(x + j, g, n - j)) tick = 1; else hard = 1;', 'hard = 1;'),
    'tails are limited to full scale': ('1e3', '1.5'),
    'the first run of EasyEffects is not waited for': ('? FIRST * n : 0', '? 0 : 0'),
    'EasyEffects is waited for after every sleep': ('f->hold && !f->last ?', 'f->hold ?'),
    'late effects are not noticed': ('int over = f->hold && driver != f->led && f->led == sink;', 'int over = 0;'),
    'any new driver starts the sound over': ('driver != f->led && f->led == sink;', 'driver != f->led;'),
    'the same without EasyEffects': ('f->hold && driver != f->led', 'driver != f->led'),
    'the last link is not waited for': ('if (over) f->late = LONG;', 'if (over) f->late = JOIN;'),
    'the last link is not noticed': ('if (f->late && driver != sink && wired != f->base) {', 'if (0) {'),
    'a link before the new clock is forgotten': ('!f->late && f->led != sink', '!f->late'),
    'a link from long ago counts as new': ('!f->late && f->led != sink', '0'),
    'no wait after the last link': ('f->late = SPA_MAX(JOIN, (int)n);', 'f->late = 1;'),
    'a seek ends the wait': (' && ch[j].in >= 0 && ch[j].rlen', ' && ch[j].rlen'),
    'a leftover ends the wait': ('!ch[k].silent && ch[k].in >= 0;', '!ch[k].silent;'),
    'the retry of one output is put off by another': ('if (!next) return;', 'if (!next) return; next = now + 600 * SPA_NSEC_PER_SEC;'),
    'old errors are never forgotten': ('d->fails = 0; ', ''),
    'losses are not counted': ('count(f, &f->nlost, 1);', ''),
    'breaks are not counted': ('count(f, &f->nend, f->plc);', ''),
    'stops are not counted': ('count(f, &f->nstall, !f->ch[0].silent || !f->ch[1].silent);', ''),
    'every pause is counted as a break': ('count(f, &f->nend, f->plc);', 'count(f, &f->nend, 1);'),
}
NOTHING = BROKEN['the filter does nothing']
NO_FILTER = 'static void add_filter(const char *name, const char *target, uint32_t id)\n{', 'static void add_filter(const char *name, const char *target, uint32_t id)\n{\n\treturn;'
ANY_OUTPUT = 'if (stereo && !d->coded)', 'if (1)'
SLEEPS = 'if (f->awake == on) return;', 'return;'
STAYS = 'if (!f->node[0] || strcmp(f->node, target)) continue;', 'continue;'
LUA = 'lua'            # this one breaks declick.lua
LIVE = {
    'no_easyeffects': NO_FILTER, 'easyeffects_late': NO_FILTER, 'surround': ANY_OUTPUT, 'mono': ANY_OUTPUT, 'mono_silent': ('return n ? 1 : -1;', 'return 1;'),
    'stereo_silent': ('return n ? 1 : -1;', 'return 0;'), 'coded': ('d->coded |= v[i] != SPA_AUDIO_IEC958_CODEC_PCM', 'd->coded |= 0'),
    'pipewire_gone': ('if (id != PW_ID_CORE || res != -EPIPE) return;', 'return;'), 'only_output_gone': STAYS, 'flapping': STAYS,
    'recording': (LUA, 'if is_input then', 'if false then'),
    'not_twice': (LUA, 'si_props ["node.dont-reconnect"] == "true"', 'false'),
    'own_volume': ('"state.restore-props", "false",         /*', '/*', '"state.restore-props", "false", NULL', 'NULL'),
    'taken': ('f->broken = 1;', 'failed = 1; pw_main_loop_quit(loop); return;'),
    'idle_filter': (*SLEEPS, '"stream.dont-remix", "true",', '"stream.dont-remix", "true", "node.pause-on-idle", "false",'),
    'real_pause': SLEEPS, 'real_pause_ee': SLEEPS, 'late_effects': BROKEN['the last link is not waited for'],
    'other_driver': BROKEN['any new driver starts the sound over'],
    'resampled': NOTHING, 'cuts_44100': NOTHING, 'cuts_48000': NOTHING, 'cuts_96000': NOTHING,
    # after a colon: one more breakage for the same case
    'cuts_48000: silence': BROKEN['the output is silent'], 'real_pause: right channel silent': ('dst[k][i] = v;', 'dst[k][i] = k ? 0 : v;'),
    'pipewire_gone: does not start': ('\tpw_init(&argc, &argv);', '\treturn 1;'), 'own_volume: no filter in the way': NO_FILTER,
    'mono: a sanitizer report': ('\tpw_init(&argc, &argv);', '\tpw_init(&argc, &argv); fprintf(stderr, "a.c:1:1: runtime error: not a real one\\n");'),
}
# only PipeWire 1.7 has what these break
LIVE_17 = {
    'stereo_silent: only lists counted from 0': ('first = index <= d->last;', 'first = index == 0;'),
    'stereo_silent: no formats in EnumPortConfig': ('#define INTERNAL_FORMAT 7', '#define INTERNAL_FORMAT 99'),
}
# for the checks of tests/offline.py that need music: the breakage and the check that has to notice it
MUSIC = {
    'volume steps are seen everywhere': ('#define LLR 20.0', '#define LLR 3.0', 'false volume steps and splices'),
    'the steps stay in the right channel': ('v *= step_gain(c);', 'if (!k) v *= step_gain(c);', 'steps still there'),
    'the volume glides 8 times faster': ('c->step = 0; c->speed = speed;', 'c->step = 0; c->speed = 8;', 'typical jump that remains'),
    'the new volume never comes': ('c->step += c->speed; }', '}', 'the new volume is not there'),
    'the right tail is three times too loud': ('v += old * c->tail[c->out]', 'v += (k ? 3 : 1) * old * c->tail[c->out]', 'pause tail relative to the music'),
    'the tail is too long': ('#define TAIL 2400', '#define TAIL 2640', 'longest tail'),
    'the tail is too short': ('#define TAIL 2400', '#define TAIL 960', 'typical tail is shorter'),
    'no tail': (*BROKEN['no tail'], 'typical tail is shorter'),
    'splices pass for loud volume steps': (*BROKEN['a loud correction is left as it is'], 'A * u * u + 2 * B * u + C <= SPLICE * N', '1', 'splices amplified'),
    'the same, the worst gain': (*BROKEN['a loud correction is left as it is'], 'A * u * u + 2 * B * u + C <= SPLICE * N', '1', 'worst such gain'),
    'a natural start gets a long fade-in': ('#define RISE_SHORT 48', '#define RISE_SHORT 480', 'weakened short sounds'),
    'NaN gets through': ('x && isfinite(x[i]) &&', 'x &&', 'NaN/Inf in the output'),
}


# for tests/watchdog.sh: breakages of pw-declick-run and the check that has to notice each
RUNNER = {
    'stuck audio is not recognised': ('"timeout on stream"', '"something else"', 'stuck_audio'),
    'a hung filter is not killed': ('&& kill -9 "$F" ', '&& : ', 'stuck_audio,_filter_hung'),
    'journalctl is not started again': ('while :; do     #', 'for _ in 1; do  #', 'stuck_audio_after_journalctl_died'),
    'the exit code is lost': ('exit "$R"', 'exit 0', 'filter_crashed'),
    'a request to stop is ignored': ("trap 'kill $(jobs -p) 2>/dev/null; wait; exit 0' TERM INT", "trap '' TERM INT", 'normal_stop'),
    'children are left behind': ("trap 'kill $(jobs -p) 2>/dev/null; wait; exit 0' TERM INT", "trap 'exit 0' TERM INT", 'processes left behind'),
}


def runner(job):
    name, (old, new, check), folder = job
    src, k = patched(open(f'{HERE}/../pw-declick-run').read(), (old, new)), f'{folder}/run.{abs(hash(name))}'
    if src is None:
        return name, 'pw-declick-run has changed, update this file', False
    open(k, 'w').write(src)
    out = subprocess.run(['bash', f'{HERE}/watchdog.sh', k], capture_output=True, text=True).stdout
    bad = re.findall(r'^FAIL  ([^:\n]*)', out, re.M)
    return f'pw-declick-run, {name}', ', '.join(bad) or 'nothing noticed', check in bad


def patched(src, change):
    for old, new in zip(change[::2], change[1::2]):
        if src.count(old) != 1:
            return None
        src = src.replace(old, new)
    return src


def live(job):
    name, change, folder = job
    case = name.split(':')[0]
    k, src, lua = f'{folder}/{re.sub("[^a-z0-9]", "_", name)}', SRC, open(f'{HERE}/../declick.lua').read()
    if change[0] == LUA:
        lua = patched(lua, change[1:])
    else:
        src = patched(src, change)
    if src is None or lua is None:
        return name, 'the source has changed, update this file', False
    open(k + '.c', 'w').write(src); open(k + '.lua', 'w').write(lua)
    flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'libpipewire-0.3'], text=True).split()
    subprocess.check_call(['gcc', '-O2', '-w', '-o', k, k + '.c', *flags, '-lm'])
    out = subprocess.run(['bash', f'{HERE}/isolated.sh', k, k + '.lua'], capture_output=True, text=True, env=os.environ | {'CASES': case}).stdout
    why = re.findall(r'^FAIL  (?!%s$)(.*)' % case, out, re.M)
    return name, why[0] if why else 'nothing noticed', bool(why)


def main_live():
    if not subprocess.call(['pkg-config', '--atleast-version=1.7', 'libpipewire-0.3']): LIVE.update(LIVE_17)
    with tempfile.TemporaryDirectory(prefix='declick-broken-') as d, concurrent.futures.ThreadPoolExecutor(4) as pool:
        res = list(pool.map(runner, [(n, c, d) for n, c in RUNNER.items()]))
        res += pool.map(live, [(n, c, d) for n, c in LIVE.items()])
    for name, why, ok in res:
        print(f'{"OK  " if ok else "FAIL"} {name}: {why}')
    cases = re.search(r'CASES:-([^}]*)}', open(f'{HERE}/isolated.sh').read())[1].split()
    missing = [c for c in cases if c not in LIVE]
    missing += set(re.findall(r'^(?:STOP=1 )?check (\S+)', open(f'{HERE}/watchdog.sh').read(), re.M)) - {c for *_, c in RUNNER.values()}
    for c in missing:
        print('FAIL no breakage for', c)
    sys.exit(bool(missing or not all(ok for *_, ok in res)))


def main_music(folder):
    bad = 0
    with tempfile.TemporaryDirectory(prefix='declick-broken-') as d:
        for name, (*change, check) in {'unbroken': ('',), **MUSIC}.items():
            src = patched(SRC, change)
            if src is None:
                bad += 1; print(f'FAIL {name}: the source has changed, update this file'); continue
            open(f'{d}/a.c', 'w').write(src)
            out = subprocess.run([sys.executable, f'{HERE}/offline.py', folder, f'{d}/a.c'], capture_output=True, text=True).stdout
            failed = re.findall(r'^FAIL (.*)', out, re.M)
            if name == 'unbroken':
                before = [re.split(r'[\d(]', f)[0] for f in failed]; ok = 'Result:' in out
            else:
                ok = any(check in f and not any(f.startswith(b) for b in before) for f in failed)
            bad += not ok
            print(f'{"OK  " if ok else "FAIL"} {name}: ' + ('; '.join(failed) or 'nothing noticed'), flush=True)
    sys.exit(bool(bad))


def run(job):
    name, change, folder = job
    src = patched(SRC, change or ())
    if src is None:
        return name, None
    k = f'{folder}/{abs(hash(name))}'
    open(k + '.c', 'w').write(src)
    flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'libpipewire-0.3'], text=True).split()
    subprocess.check_call(['gcc', '-O2', '-w', f'-DSRC="{k}.c"', '-o', k, f'{HERE}/stream.c', *flags, '-lm'])
    try:
        out = subprocess.run([k], capture_output=True, text=True, timeout=120).stdout
    except subprocess.TimeoutExpired:
        out = 'FAIL timeout: 0\n'
    return name, [(m[1] == 'FAIL', re.sub(r' \(.*?\)', '', m[2])) for m in re.finditer(r'^(OK|FAIL) +(.*): [-\d.naif]+(?: \(limit.*)?$', out, re.M)]


def main():
    bad, never = 0, None
    with tempfile.TemporaryDirectory(prefix='declick-broken-') as d, concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
        for name, res in pool.map(run, [('unbroken', None, d), *((n, c, d) for n, c in BROKEN.items())]):
            failed = [c for f, c in res or [] if f]
            if name == 'unbroken':
                never, ok = [c for _, c in res], not failed and len(res) > 30
            else:
                ok = bool(failed); never = [c for c in never if c not in failed]
            bad += not ok
            print(f'{"OK  " if ok else "FAIL"} {name}: ' + ('the source has changed, update this file' if res is None else f'noticed by {len(failed)}: ' + '; '.join(failed[:3]) if failed else 'nothing noticed'))
    for c in never:
        bad += 1
        print('FAIL this check has never failed:', c)
    print('Result:', 'all good' if not bad else f'problems: {bad}')
    sys.exit(bool(bad))


if __name__ == '__main__':
    main_live() if sys.argv[1:] == ['live'] else main_music(sys.argv[2]) if sys.argv[1:2] == ['music'] else main()
