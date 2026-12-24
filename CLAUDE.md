# pw-declick

A PipeWire filter that removes clicks on pause, seek and volume change. Before touching the filter, the rule or the tests, read `docs/REPORT.md`: causes, design and "Do not change", a list of things that break the sound or the desktop.

The repository and the package are called `pipewire-declick`; the program, the service and the nodes are `pw-declick`. Keep both names: users' services and settings depend on them.

## Files
- `pw-declick.c` – the filter. `check_step` finds volume steps and splices, `run_all` processes both channels together, `begin` decides how a sound starts, `model` and `extend` continue the wave.
- `declick.lua`, `90-pw-declick.conf` – WirePlumber rule that puts the filter in front of EasyEffects.
- `pw-declick-run`, `pw-declick.service` – start and protection against hangs.
- `pipewire-declick.install` – pacman messages. Runs in plain `sh`. Compares the WirePlumber rule before and after, and suggests restarting `wireplumber` only if it changed.
- `Makefile` – build and the list of installed files; `PKGBUILD` calls it.
- `tests/offline.py` – the processing without PipeWire; also runs `tests/stream.c` (lost blocks, graph stops, balance).
- `tests/compare.py` – two versions on the same music, marks `WORSE`. Catches more than the limits in `offline.py`.
- `tests/isolated.sh` – filter and rule in a separate PipeWire with virtual outputs; live sound is not touched. `tests/card.c` is its player that really pauses and its output that drives the graph like a sound card: zeros in a file are not a real pause.
- `tests/watchdog.sh` – `pw-declick-run` with fake programs.
- `tests/broken.py` – tests the tests: breaks the filter in many ways, and every breakage must be noticed.
- `tests/results/<version>.md` – measurements, kept out of the report.

## After changing the filter
1. `python3 tests/offline.py <music folder>`. The folder needs drums and speech: calm music hides mistakes.
2. `python3 tests/compare.py <music folder> <old.c>`: no `WORSE` line.
3. `bash tests/isolated.sh`, then again with `SANITIZE=address,undefined`. On WirePlumber 0.5.13 `flapping` and `taken` fail because of WirePlumber itself. If a case that supports `NOFILTER=1` fails (see the header of the script), repeat it that way before blaming the filter.
4. For a new rule or check, add a breakage to `tests/broken.py` and run it, `broken.py live` and `broken.py music <music folder>`. A test that never failed proves nothing.
5. Write the results to `tests/results/`, update `CHANGELOG.md`, `pkgver` and the checksums (`updpkgsums`).
6. The version stays `rc` until the maintainer has listened to it on real headphones and agreed to the release.

## Safety
- Ask before installing, using `sudo`, or restarting `wireplumber` or `pipewire` on a user's computer: a mistake in audio nodes can freeze the whole desktop.
- The filter input is `media.class = Audio/Sink`, never `Audio/Sink/Internal`.
- Run one filter at a time: `systemctl --user stop pw-declick` before starting a test copy next to live sound.
- Keep test sounds quiet: people listen in headphones.

## Language
- English everywhere in the repository, including commit messages.
- `README.md` and `CHANGELOG.md` are for users: short, no internals.
- Answer the user in their language, simply and briefly.
