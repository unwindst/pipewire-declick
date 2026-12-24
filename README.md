# pipewire-declick

A vibecoded PipeWire filter that removes the clicks you hear when you pause, resume, seek or change the volume. It does not promise to remove every click, but it keeps them to a minimum.

**Do you have these clicks?** Open [25 - 150 Hz Audio Sweep](https://www.youtube.com/watch?v=DqfPx8peqNI), set a low volume and seek around. If you hear loud clicks, this filter is for you.

- Works on its own: no settings, no window, nothing to select.
- Adds no delay.
- Works with and without EasyEffects.

## You need

Linux with systemd, PipeWire and WirePlumber 0.5 or newer. Tested with PipeWire 1.6 and WirePlumber 0.5.13–0.5.21.

EasyEffects is optional. Tested with 8.3.3. Earlier 8.x versions had noises and crashes of their own, so update it first if something sounds wrong.

## Install

**Arch**

```bash
git clone https://github.com/unwindst/pipewire-declick
cd pipewire-declick
makepkg -si
```

**Other distributions** (needs `gcc`, `make`, `pkg-config` and the PipeWire headers: `libpipewire-0.3-dev` or `pipewire-devel`)

```bash
git clone https://github.com/unwindst/pipewire-declick
cd pipewire-declick
make && sudo make install
```

**Then start it** (or restart the computer):

```bash
systemctl --user daemon-reload
systemctl --user restart wireplumber pw-declick
```

This interrupts the sound for a moment. Bluetooth headphones disconnect for a few seconds; if they come back in mono, reconnect them.

## Is it working?

Play something and run:

```bash
pw-link -l | grep declick
```

If you see `declick_…` lines, the sound goes through the filter. You may also see “Declick (…)” in the list of outputs: leave your usual output selected.

Then seek around in the video from the top of this page: the loud clicks should be gone.

## Turn off or remove

Turn off until the next login (`start` instead of `stop` turns it back on):

```bash
systemctl --user stop pw-declick
```

Remove on Arch:

```bash
sudo pacman -R pipewire-declick
```

Remove on other distributions, in the folder you installed it from:

```bash
systemctl --user stop pw-declick
sudo make uninstall
```

## How it works

A pause cuts the sound wave in the middle, and that jump is the click. The filter sits in front of each output, predicts how the wave would have gone on and fades it out in 50 ms. A volume change is spread over 20 ms instead of one jump.

## Limits

- Stereo ALSA and Bluetooth outputs only. Mono, 5.1, network outputs and HDMI or S/PDIF with AC3/DTS turned on work as before, without the filter.
- The volume of the headphones themselves is not smoothed, only the volume of programs.
- About one pause in 100 still clicks: PipeWire itself skips a moment of sound there.
- After 10 seconds of complete silence EasyEffects falls asleep, and about the first 0.15 s of the next sound is lost.

## Will PipeWire fix this itself?

Most likely, in version 1.7, which is not out yet. Its development version already fades the sound on pause and on some seeks, but volume changes still click there. When 1.7 comes out, stop the filter and listen: you may not need it any more.

Since 1.1 this filter also works with the development versions of PipeWire 1.7 and the WirePlumber that comes after 0.5. They are not released yet, so something may still change.

PipeWire 1.6 only has the `zeroramp` filter for filter-chain. Better avoid it: it can crash PipeWire, probably because of a use-after-free.

## Something wrong?

```bash
systemctl --user status pw-declick
journalctl --user -u pw-declick -b
```

[Open an issue](https://github.com/unwindst/pipewire-declick/issues) with this output and your versions of PipeWire, WirePlumber and EasyEffects.

Changes: [CHANGELOG.md](CHANGELOG.md). Design notes: [docs/REPORT.md](docs/REPORT.md). License: [0BSD](LICENSE), do whatever you like.
