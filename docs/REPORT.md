# How pw-declick works

Design, reasons and what must not be changed. For users there is the [README](../README.md); measurements are in [tests/results](../tests/results).

**Checked by ear on:** PipeWire 1.6.12, WirePlumber 0.5.21, EasyEffects 8.3.3, Bluetooth and USB headphones. **Test bench:** PipeWire 1.6.11 with WirePlumber 0.5.19, PipeWire 1.6.2 with WirePlumber 0.5.13.

## Where the clicks come from

1. **Pause and seek.** The program's stream breaks off into zeros at a block boundary. That jump is the click.
2. **Program volume.** PipeWire changes the level in one step at the start of a block.
3. **Sleep on pause.** When a program pauses, PipeWire stops the whole chain at once, so a fade-out has no time to play.
4. **EasyEffects falling asleep.** After 10 s without sound (`outputInactivityTimeout`) it disconnects its effects from the output. On new sound it waits 100 ms (`linkDelay`) and connects them again, so the sound is heard from the middle of a wave.
5. **EasyEffects 8.2.9 and newer** set `node.link-group` on `easyeffects_sink`. WirePlumber 0.5 then takes it for a filter and puts no smart filter in front of it.

## Design

A C program on libpipewire. In front of every `alsa_output.*`, `bluez_output.*` and `easyeffects_sink` it creates a smart filter made of two streams: input `declick_<name>` and output `declick_<name>_out`. A filter exists only while its output is connected and stereo; mono and 5.1 play directly. It runs at `default.clock.rate`.

There is no added delay: the tail is appended after the break instead of looking ahead, and the sound leaves in the same PipeWire cycle.

| What | How |
|---|---|
| Break | 32 zeros in a row, or 8 at the end of a block, or fewer there if the wave is clearly cut. The wave is continued by linear prediction (Burg, order 48, 1536 samples) and fades out over 50 ms, at most 2 dB louder than the sound itself. A break smeared by resampling (44.1 → 48 kHz) is recognised by a steep edge before faint ringing |
| Start after silence | A cut wave fades in over 30 ms, an ordinary start over 1 ms to keep short sounds intact. 3 ms for a hit cropped at its very start: it halves within 20 ms or gains strength after the first millisecond (seen only with blocks from 960) |
| Left and right | Decisions about breaks and starts and the decay model are shared, otherwise the sound moves sideways on pause. The first 2.5 ms of the tail are predicted per channel and blend into the shared model, otherwise one ear clicks when the channels differ |
| Volume step | On every block the prediction error (128 samples, both channels, 300–1536 samples of history) decides between "level changed" and "not changed". The factor found is led to 1 in 20 ms, or in 10, 5 or 2.5 ms if the correction would make the new sound over 2 dB louder than its surroundings. Compared with the original sound (`raw`), not the corrected one |
| Balance | Each channel gets its own factor if there is a proven volume change or 5 times the usual confidence |
| Splice without silence | If the level does not explain the break and the joint is much sharper than anything around it: 10 ms from the predicted wave to the new sound |
| Pulses with zeros between them | After 4 short gaps in a row (up to 20 ms) the sound passes untouched. Only gaps inside a block count, with natural edges or over 80 times a second; the rest is a program that cannot keep up |
| Leftover of old sound (Spotify) | On resume Spotify plays 3–240 ms of the old sound, cuts it mid-wave and starts the new one almost from zero, without exact zeros. `collapse` looks for the level of all channels falling to a tenth within a few samples and staying low. A leftover ending in the first block is not played, a longer one fades out |
| Lost block | Filled with a mirror image of the filter's own output. A second one in a row counts as the end of the sound |
| Graph stopped | After 0.5 s without a call the old state is dropped |
| Chain sleep | `node.always-process` stays on for 10 s after the sound ends, in front of any output |
| EasyEffects starting | The first 3 blocks after its launch are muted once: it loses them |
| EasyEffects waking up | While its effects are disconnected, the graph runs on the clock of its input (`led == sink`). It connects them from the last to the first: the graph moves to the clock of the output, and the input is linked 10–90 ms later. So after the clock changes, the filter is silent until a new link from the input shows up in the registry, plus 20 ms, 0.2 s at most. Nobody could hear that part anyway |
| The filter's own volume | `state.restore-props = false`, otherwise WirePlumber applies the program volume twice |
| One output fails | Only its filter is removed; retries after 5, 30, 120 s, then every 10 minutes. Usually a program has taken the output for itself |
| AC3, DTS | No filter if a codec other than PCM is enabled for the output: such sound needs the whole output. DSD is not recognised: with the filter such a DAC plays only PCM |
| `declick.lua` | Puts `declick_easyeffects` in front of `easyeffects_sink`, and moves recording from an output back to that output. One hook for WirePlumber 0.5, one for the version after it. If the rule does not load, playback still works |

**Hangs.** `pw-declick-run` follows the log of `pipewire-pulse` and on `timeout on stream` turns the filter off until the next login. The filter itself reports to systemd every 3 s (`WatchdogSec`) and goes quiet if the audio thread is stuck in one call; then the service is restarted.

## Watching it work

`pw-top` shows the block (QUANT), load (B/Q) and overruns (ERR). For a detailed log:

```bash
systemctl --user edit pw-declick       # add the lines: [Service] and Environment=DECLICK_LOG=1
systemctl --user restart pw-declick
journalctl --user -u pw-declick -f     # one line a second at most
systemctl --user revert pw-declick     # to turn it off, then restart again
```

It logs lost blocks, breaks without silence, splices and graph stops; volume changes are only counted, ordinary pauses are not logged. A click without a line means it appeared after the filter or the filter missed it.

## Do not change

PipeWire and WirePlumber:
- **`media.class` of the input is only `Audio/Sink`.** With `Audio/Sink/Internal` pipewire-pulse never finishes creating streams (35 s timeout), and programs hang, the desktop included.
- **No built-in `zeroramp` from filter-chain.** It can crash PipeWire (seen on 1.6.12). By the code, `impl_process()` in `spa/plugins/filter-graph/filter-graph.c` skips `connect_port` for an empty buffer and keeps the old pointer. The code is the same in `master`.
- **Change `node.max-latency` together with `node.always-process`,** or PipeWire does not recalculate the graph and the chain never sleeps.
- **Do not set `target.object` of streams.** EasyEffects takes a stream back on every change of its properties, volume included: dozens of reconnects while a slider moves.
- **Keep the `node.dont-reconnect` check in `declick.lua`.** WirePlumber leaves such a stream its old link and adds one through the filter: twice as loud.
- **No `node.pause-on-idle = false` on the filter output.** After a program's short visit the output stays in the graph and waits for a sleeping input. The device waits for it every cycle: all sound is one block late, with clicks whenever the block size changes.
- **No `node.lock-quantum`:** games could not get low latency.
- **No filter without a device or in front of a non-stereo output.**
- **Keep the chain awake after a pause without EasyEffects too,** or the tail is never played.
- **Do not wait for EasyEffects a fixed number of blocks, or by the change of clock alone.** After sleep it loses 3–6 blocks, more with a long chain, and an opened microphone changes the clock too.

Processing:
- **Look for volume steps only in the original sound.** In the corrected one the estimate drifts on frequent steps and makes jumps itself.
- **A quieter new block is not a volume change.** Decaying drums look the same. Only a break at the joint is proof.
- **A correction that is too loud must be faster, not dropped.** Dropping it triples the missed steps.
- **No correction for a silent channel.** It waits there and amplifies the next sound by up to 20 dB.
- **Fill lost blocks from the output, not the input.** The input still has the breaks in it.
- **Decide about breaks and starts for both channels together.**
- **Do not add the tail to new sound at full strength.** Pulses with zeros between them become 15 times louder.
- **`RISE_SHORT` stays at 1 ms.** With 3 ms half of the short sounds get noticeably weaker.
- **No 1 ms start for every short decaying sound.** Spotify leftovers decay too.
- **No absolute limit on the continued wave.** Sound above 100% crackles with it.
- **Check the edges of frequent short gaps** before treating them as pulses, or a stuttering program clicks at every gap.
- **No quick pre-check (`suspicious`) for blocks from 128.** It saves processor time, but slider steps stay audible.
- **The sharpness threshold in `collapse` is at least 1.5, except after a longer quiet, where 0.5 is enough.** At 1.0 a hoarse voice counts as a break.
- **`FADE` must be divisible by every fade length.** Otherwise the volume moves in small stairs and whistles at 9.6 kHz.

Tests:
- **Do not trust a test that has never failed.** A case that plays past EasyEffects, for example, is always green.
- **Look at both channels and require that there is sound.** Silence does not click.
- **Count the share of bad cases among those where the mistake is possible.** Averages hide it.
- **A click on the bench is not yet a click of the filter.** PipeWire sometimes loses a block when another device starts leading the graph. Repeat with `NOFILTER=1` (the header of `tests/isolated.sh` lists the cases that support it).
- **Untouched music must come out sample for sample,** with drums, speech and different block offsets.

## Updating

Restart `wireplumber` only if `declick.lua` or `90-pw-declick.conf` changed, otherwise `pw-declick` is enough. Restarting `wireplumber` disconnects Bluetooth headphones for about 10 s; they may come back as a mono headset, reconnecting helps.

## Known limits

- **A cycle skipped by PipeWire.** About one pause in 100 still clicks. With two programs, the start, pause or end of one makes a one-block hole in the other in about 1 case of 100, up to 1 of 8 with blocks of 256 and less. The program leaves the graph at once and the server learns of it later; a cycle in between is skipped (`pending` stays 1). EasyEffects without the filter has as many holes. Fixed in `master`, not in 1.6. Resetting `pending` from the filter works, but writes into private structures of the scheduler. `node.async` helps too, but adds a block of delay.
- After 10 s of complete silence EasyEffects loses the first 0.13–0.18 s of sound (0.12–0.14 s, with a click, without the filter). Nothing is lost while any program keeps a silent stream open.
- A Spotify leftover longer than the first block is heard; only its end is smoothed. It cannot be told from an ordinary resume in advance.
- With 44.1 kHz programs a seek without silence is not smoothed if the new sound is loud at once: resampling moves the joint off the block boundary.
- Fade lengths are in samples for 48 kHz: at 96 and 192 kHz they are 2 and 4 times shorter. If the graph may switch rates (`default.clock.allowed-rates`), the filter stays at the main one and works worse at the others.
- About 10–20 times an hour of music the level changes by mistake for 20 ms, usually by less than 1 dB.
- In sound made of short pulses the first four gaps are distorted, and a pause in it is not smoothed.
- In the first 6 ms after a lost block or a start, volume steps and seeks are not smoothed: there is no history yet.
- A fast slider on one of two programs: about one step in 150 stays audible. A pause of one of two programs clicks in 1–3% of cases.
- With blocks of 32–127 only joints twice as sharp as usual are checked. Below 32 volume and splices are not checked.
- One click is possible when a low-latency program starts over music.
- Turning effects on and off in EasyEffects clicks: its chain is after the filter. The volume of the headphones themselves is not smoothed either.
- Other processors such as JamesDSP were not tested; the filter stands in front of the device then.
- On WirePlumber 0.5.13 quick repeated reconnects of an output may leave the music without one. The same happens without the filter; on 0.5.19 it is rare.

## PipeWire 1.7

Not released yet. `master` of December 2026 (1.7.0) has its own smoothing:
- [fades in the mixer](https://gitlab.freedesktop.org/pipewire/pipewire/-/commit/214b9f6daa98223ff9b65f7c0756af9926c47032) when a program pauses or a link is removed, 20 ms by default, with the same Burg prediction. Seeking gets a crossfade if the player pauses for it;
- [fades around gaps](https://gitlab.freedesktop.org/pipewire/pipewire/-/commit/8971c488f368a3b81c71060188a9c6500bcd8584) (`fade.gap`) for programs that send zeros instead of pausing. Off by default, on only for Chrome.

Program volume still changes in one step there.

What the bench showed with 1.1 on PipeWire 1.7.0 (3181412) and WirePlumber 0.5.80 (f090260), both from `master`:
- Playback works: pauses, starts and volume changes are clean, the two fades do not disturb each other, no crashes.
- WirePlumber 0.5.80 [links streams instead of session items](https://gitlab.freedesktop.org/pipewire/wireplumber/-/commit/51d555ef) and has no `linking-utils`. `declick.lua` has a hook for each version and picks one by `StreamLinkManager`, which only the new version has. The 0.5 branch (0.5.22 and so on) keeps the old scripts.
- The new WirePlumber itself leaves a `node.dont-reconnect` stream on its old link, so the new hook has no check for it.
- Nodes no longer list `EnumFormat`. The formats are inside `EnumPortConfig`, as `internalFormat`; the filter reads both. For an output made by another program the numbers of the formats do not start from 0 there.
- PipeWire 1.7.0 with WirePlumber 0.5.19 did not play at all on the bench, with or without the filter: they have to be updated together.

When 1.7 is out: run `isolated.sh` on it again, `internalFormat` and the script functions may still change. Then compare by ear with the filter stopped. It may be needed only for volume changes and programs that send zeros.
