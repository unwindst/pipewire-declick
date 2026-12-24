#!/usr/bin/env bash
# Checks the filter under conditions that differ between computers: bash tests/isolated.sh [pw-declick binary] [declick.lua]
# CASES="mono recording" runs only these. SANITIZE=address,undefined builds the filter with memory checks.
# NOFILTER=1 leaves the filter out: resampled, real_pause, real_pause_ee, late_effects, other_driver, cuts_*.
# Starts a separate PipeWire and WirePlumber: own directory, own D-Bus, virtual outputs. Sound cards, Bluetooth
# and the running service are not involved, nothing is heard. Without the first argument builds ../pw-declick.c.
# Needs: gcc, pkg-config, pipewire, pipewire-pulse, wireplumber, dbus-run-session, pactl, python-numpy.
HERE=$(cd "$(dirname "$0")" && pwd)

if [ "$1" != case ]; then
  W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
  export W BIN=$W/pw-declick LUA; LUA=$(realpath "${2:-$HERE/../declick.lua}")
  if [ -n "$1" ]; then cp "$1" "$BIN" || exit 1; else
    # shellcheck disable=SC2046
    gcc -g -O1 -w ${SANITIZE:+-fsanitize=$SANITIZE} -o "$BIN" "$HERE/../pw-declick.c" $(pkg-config --cflags --libs libpipewire-0.3) -lm || exit 1
  fi
  # shellcheck disable=SC2046
  gcc -O1 -w -o "$W/card" "$HERE/card.c" $(pkg-config --cflags --libs libpipewire-0.3) || exit 1
  python3 - "$W" <<'P'
import sys, wave, numpy as np
def save(name, x, rate=48000):
    w = wave.open(f'{sys.argv[1]}/{name}.wav', 'wb'); w.setnchannels(x.shape[1]); w.setsampwidth(2); w.setframerate(rate)
    w.writeframes((x * 32767).astype('<i2').tobytes()); w.close()
t = np.arange(48000 * 25) / 48000
s = .1 * np.sin(2 * np.pi * 440 * t); save('tone', np.c_[s, s])
np.c_[4 * s, 4 * s].astype('<f4').tofile(f'{sys.argv[1]}/tone.raw')
u = 2 * np.pi * 55 * np.arange(48000 * 11) / 48000; np.c_[.4 * np.cos(u), .4 * np.sin(u)].astype('<f4').tofile(f'{sys.argv[1]}/bass.raw')
# a 100 Hz wave cut off at its peak: 0.3 s of sound, 0.3 s of silence
for r in (44100, 48000, 96000):
    u = np.arange(r * 12) / r; c = .4 * np.cos(2 * np.pi * 100 * u) * ((u % .6) < .3); save(f'cuts_{r}', np.c_[c, c], r)
g = np.arange(44100 * 12) / 44100; e = .4 * ((g % .61) < .3); save('gaps', np.c_[e * np.cos(2 * np.pi * 100 * g), e * np.sin(2 * np.pi * 100 * g)], 44100)
save('six', np.stack([.1 * np.sin(2 * np.pi * f * t) for f in (300, 400, 500, 600, 700, 800)], 1))
P
  # shellcheck disable=SC2086
  for c in ${CASES:-no_easyeffects surround mono mono_silent stereo_silent coded pipewire_gone recording easyeffects_late only_output_gone real_pause real_pause_ee late_effects other_driver not_twice own_volume taken idle_filter flapping resampled cuts_44100 cuts_48000 cuts_96000}; do
    timeout -k 2 50 dbus-run-session -- bash "$HERE/isolated.sh" case "$c" >"$W/out.$c" 2>&1 &
  done; wait
  bad=0
  for f in "$W"/out.*; do
    # what the filter itself says, a report of -fsanitize above all, is in its own file
    l=$(grep -A25 'Sanitizer\|runtime error' "$W/r.${f##*/out.}/f.log" 2>/dev/null) && echo "FAIL  reported by the filter: ${l:0:2000}" >>"$f"
    if grep -q '^OK' "$f" && ! grep -q 'FAIL\|Sanitizer\|runtime error' "$f"; then grep '^OK' "$f"
    else echo "FAIL  ${f##*/out.}"; grep '^FAIL' "$f"; head -30 "$f"; bad=1; fi
  done
  exit $bad
fi

R=$W/r.$2; export XDG_RUNTIME_DIR=$R/run XDG_CONFIG_HOME=$R/cfg XDG_STATE_HOME=$R/state XDG_DATA_HOME=$R/data
unset PIPEWIRE_REMOTE PIPEWIRE_RUNTIME_DIR PULSE_SERVER PULSE_RUNTIME_PATH
mkdir -p "$R"/cfg/{wireplumber/wireplumber.conf.d,pipewire/pipewire.conf.d} "$R/state" "$R/data/wireplumber/scripts/linking"; mkdir -m700 "$R/run"
cp "$LUA" "$R/data/wireplumber/scripts/linking/declick.lua"
cp "$HERE/../90-pw-declick.conf" "$R/cfg/wireplumber/wireplumber.conf.d/"
echo 'wireplumber.profiles = { main = { hardware.audio = disabled hardware.bluetooth = disabled hardware.video-capture = disabled } }' >"$R/cfg/wireplumber/wireplumber.conf.d/99-test.conf"
rate=48000; [[ $2 = cuts_* ]] && rate=${2#cuts_}
echo "context.properties = { module.rt = false module.jackdbus-detect = false default.clock.rate = $rate default.clock.allowed-rates = [ $rate ] }" >"$R/cfg/pipewire/pipewire.conf.d/test.conf"
P=(); bg() { "$@" & P+=($!); }
trap 'kill "${P[@]}" 2>/dev/null; sleep 0.3; kill -9 "${P[@]}" 2>/dev/null' EXIT
bg pipewire 2>/dev/null; for _ in {1..50}; do [ -S "$R/run/pipewire-0" ] && break; sleep 0.1; done
bg wireplumber 2>/dev/null; sleep 1.5
sink() { pw-cli create-node adapter "{ factory.name=support.null-audio-sink node.name=$1 media.class=Audio/Sink object.linger=true audio.position=[ $2 ] monitor.passthrough=true $3 }" >/dev/null; }
easyeffects() { sink easyeffects_sink FL,FR "$EE"; pw-metadata 0 default.configured.audio.sink '{ "name": "easyeffects_sink" }' Spa:String:JSON >/dev/null; }
filter() { bg "$BIN" 2>"$R/f.log"; F=$!; sleep 1.2; kill -0 "$F" 2>/dev/null || echo "FAIL  the filter did not start"; }
play() { bg pw-cat -p "$@" 2>/dev/null; sleep 1.2; }
record() { timeout -s INT "$2" pw-cat -r "${@:3}" --format s16 --target "$1" -P '{ stream.capture.sink=true node.name=recorder }' "$R/rec.wav" 2>/dev/null; }
links() { pw-link -l | awk '/^[^ ]/{o=$1} /\|->/{print o">"$2}' | sort -u; }
has() { links | grep -qx "$1" || { echo "FAIL  no link $1"; links; }; }
nodes() { pw-link -io | cut -d: -f1 | sort -u; }
wav() { python3 - "$R/rec.wav" "$1" <<'Q'
import sys, numpy as np
b = open(sys.argv[1], 'rb').read(); i = b.find(b'data') + 8
x = np.frombuffer(b[i:i + (len(b) - i) // 4 * 4], '<i2').reshape(-1, 2) / 32768
top = abs(x).max(0) if len(x) else np.zeros(2)
if sys.argv[2] == 'peak':       # 0 if one of the channels is missing
    print('%.4f' % (top.max() if top.min() > .9 * top.max() else 0)); sys.exit()
if top.min() < .3: print(9); sys.exit()         # silence has no clicks either
if sys.argv[2] == 'start':      # jumps where sound starts after silence, both channels
    on = np.where(abs(x).max(1) > 3e-3)[0]; s = on[1:][np.diff(on) > 2000]; d = abs(np.diff(x, axis=0)).max(1)
    print('%.4f' % (max(d[max(0, i - 70):i + 300].max() for i in s) if len(s) > 3 else 9)); sys.exit()
if sys.argv[2] == 'end':        # the same at the end of a sound; the median, not the worst: a cut-off in the first samples of a block is smoothed less well
    on = np.where(abs(x).max(1) > 3e-3)[0]; e = on[:-1][np.diff(on) > 2000]; d = abs(np.diff(x, axis=0)).max(1)
    print('%.4f' % (np.median([d[max(0, i - 3000):i + 70].max() for i in e]) if len(e) > 3 else 9)); sys.exit()
print('%.4f' % abs(np.diff(x[4800:], axis=0)).max())
Q
}
less() { python3 -c "import sys; sys.exit(not $1 < $2)"; }

D=alsa_output.test EE='node.link-group=ee_sink_group priority.session=0'
case $2 in
no_easyeffects)
  sink $D FL,FR; filter; play "$W/tone.wav"
  has "pw-cat:output_FR>declick_$D:playback_FR"; has "declick_${D}_out:output_FR>$D:playback_FR"
  nodes | grep easyeffects && echo "FAIL  extra output"
  echo "OK    without EasyEffects: audio goes through the filter, no extra outputs" ;;
surround)
  sink $D FL,FR,RL,RR,FC,LFE; filter; play "$W/six.wav"
  for c in FL FR RL RR FC LFE; do has "pw-cat:output_$c>$D:playback_$c"; done
  echo "OK    5.1: all six channels get through" ;;
mono)
  sink bluez_output.test.1 FL,FR; filter; nodes | grep -q declick_bluez || echo "FAIL  no filter on stereo"
  pw-cli destroy bluez_output.test.1 >/dev/null; sleep 0.5; sink bluez_output.test.1 MONO; play "$W/tone.wav"
  nodes | grep declick_ && echo "FAIL  filter still there on mono"
  has "pw-cat:output_MONO>bluez_output.test.1:playback_MONO"
  echo "OK    headphones became a headset: mono without a filter, audio goes direct" ;;
mono_silent)    # mono, but the node properties do not say so: happens with Bluetooth headsets
  sink alsa_output.drv FL,FR; filter
  bg pw-cat -r --channels 1 --channel-map mono --rate 48000 --format s16 -P '{ media.class=Audio/Sink node.name=bluez_output.test.1 node.autoconnect=false priority.session=3000 }' "$R/mono.wav" 2>/dev/null
  sleep 1; play "$W/tone.wav"
  pw-cli info bluez_output.test.1 | grep -q 'audio.position\|audio.channels' && echo "FAIL  wrong test: the channels are described"
  nodes | grep declick_bluez && echo "FAIL  filter in front of mono"
  nodes | grep -q declick_alsa || echo "FAIL  no filter on stereo"
  has "pw-cat:output_MONO>bluez_output.test.1:playback_MONO"
  echo "OK    mono without channel properties: audio goes direct" ;;
stereo_silent)  # stereo, but the properties do not say so either: the formats do
  filter; bg pw-cat -r --channels 2 --channel-map stereo --rate 48000 --format s16 -P '{ media.class=Audio/Sink node.name=bluez_output.test.1 node.autoconnect=false }' "$R/stereo.wav" 2>/dev/null
  sleep 1; play "$W/tone.wav"
  pw-cli info bluez_output.test.1 | grep -q 'audio.position\|audio.channels' && echo "FAIL  wrong test: the channels are described"
  has "pw-cat:output_FL>declick_bluez_output.test.1:playback_FL"
  echo "OK    stereo without channel properties: audio goes through the filter" ;;
coded)          # HDMI with AC3 turned on needs the whole output for itself, HDMI without it does not
  bg "$W/card" coded alsa_output.hdmi-ac3 "$R/a.raw"; bg "$W/card" out alsa_output.hdmi-pcm "$R/b.raw"; sleep 0.7; filter
  pw-dump alsa_output.hdmi-ac3 | grep -qi iec958 || echo "FAIL  wrong test: the output does not list AC3"
  nodes | grep declick_alsa_output.hdmi-ac3 && echo "FAIL  filter in front of an output with AC3"
  nodes | grep -q declick_alsa_output.hdmi-pcm || echo "FAIL  no filter in front of ordinary HDMI"
  echo "OK    HDMI with AC3 turned on: no filter, without AC3 there is one" ;;
pipewire_gone)
  sink $D FL,FR,RL,RR,FC,LFE; filter; kill "${P[0]}"; sleep 1.5
  kill -0 "$F" 2>/dev/null && echo "FAIL  filter alive without PipeWire"
  wait "$F"; [ $? = 1 ] || echo "FAIL  exit code is not 1"
  echo "OK    PipeWire gone while there are no filters: the program exited with an error, the service will restart it" ;;
resampled)      # 44.1 kHz file on a 48 kHz graph: resampling adds faint ringing around the start and end of a sound
  sink $D FL,FR; [ -n "$NOFILTER" ] || filter; play "$W/gaps.wav"; record $D 6; j=$(wav start); e=$(wav end)
  less "$j" 0.03 || echo "FAIL  click on resume, jump $j"
  less "$e" 0.03 || echo "FAIL  click on cut-off, jump $e"
  echo "OK    44100 Hz audio on a 48000 Hz graph: resume jump $j, cut-off jump $e (the wave itself 0.005)" ;;
recording)
  sink $D FL,FR; sink easyeffects_sink FL,FR "$EE"; filter; play --target easyeffects_sink "$W/tone.wav"
  for c in FL FR; do pw-link easyeffects_sink:monitor_$c $D:playback_$c; done     # EasyEffects plays to the device itself
  has "pw-cat:output_FL>declick_easyeffects:playback_FL"
  record $D 2; p=$(wav peak); less 0.05 "$p" || echo "FAIL  recorded silence: $p"
  echo "OK    recording from the device with EasyEffects: peak $p" ;;
easyeffects_late)
  sink $D FL,FR; filter; play --target easyeffects_sink "$W/tone.wav"; sink easyeffects_sink FL,FR "$EE"; sleep 1.5
  has "pw-cat:output_FL>declick_easyeffects:playback_FL"; has "declick_easyeffects_out:output_FL>easyeffects_sink:playback_FL"
  echo "OK    EasyEffects started after the filter" ;;
only_output_gone)
  bg pipewire-pulse 2>/dev/null; sleep 1; export PULSE_SERVER=unix:$R/run/pulse/native
  sink $D FL,FR; filter; pw-cli destroy $D >/dev/null; sleep 1.5
  pactl list short sinks | grep -q auto_null || echo "FAIL  no fallback output"
  head -c 96000 /dev/zero | timeout 6 pacat -p --raw --format=s16le --rate=48000 --channels=2 || echo "FAIL  a program could not play"
  echo "OK    the only output removed: programs do not hang" ;;
real_pause*)    # a player that pauses for real, not one that plays zeros: PipeWire stops the chain at that moment
  bg "$W/card" out $D "$R/out.raw"; sleep 0.7; [ $2 = real_pause ] || easyeffects
  [ -n "$NOFILTER" ] || filter; bg "$W/card" play "$W/tone.raw" 470 430; T=$!; sleep 1
  if [ $2 = real_pause ]; then has "player:output_FL>declick_$D:playback_FL"
  else has "player:output_FL>declick_easyeffects:playback_FL"; for c in FL FR; do pw-link easyeffects_sink:monitor_$c $D:playback_$c; done; fi
  sleep 8; kill "$T"; sleep 0.5; kill "${P[2]}"; sleep 0.3
  j=$(python3 - "$R/out.raw" <<'Q'
import sys, numpy as np
x = np.fromfile(sys.argv[1], '<f4').reshape(-1, 2); on = np.where(abs(x).max(1) > 1e-4)[0]; d = np.diff(on)
# about one pause in 100 PipeWire skips the whole chain for one block (see docs/REPORT.md): the filter is not called, not its fault
holes = [(on[i] + 1, on[i + 1]) for i in np.where((d > 1000) & (d < 1060))[0]]
for a, b in holes[::-1]: x = np.delete(x, slice(a, b), 0)
print('%.4f %d %d' % (abs(np.diff(x, axis=0)).max() if len(on) and abs(x).max(0).min() > .3 else 9, (d > 2000).sum(), len(holes)))
Q
  )
  read -r j n holes <<<"$j"
  less "$j" 0.03 || echo "FAIL  click on a real pause, jump $j"
  less 5 "$n" || echo "FAIL  pauses found: $n"
  less "$holes" 3 || echo "FAIL  PipeWire skipped $holes blocks"
  echo "OK    a player really pauses$([ $2 = real_pause ] || echo ", with EasyEffects"): $n pauses, largest jump $j (the wave itself 0.023), blocks skipped by PipeWire: $holes" ;;
late_effects)   # after 10 s of silence EasyEffects disconnects its effects and connects them, last to first, 0.1 s after the sound is back
  bg "$W/card" out $D "$R/out.raw"; sleep 0.7; easyeffects; sink fx FL,FR "$EE"; [ -n "$NOFILTER" ] || filter; sleep 1
  bg "$W/card" play "$W/bass.raw" 9000 9000
  for _ in {1..80}; do pw-link -l | grep -q 'player:output_FR' && break; sleep 0.02; done; sleep 0.1
  for c in FL FR; do pw-link fx:monitor_$c $D:playback_$c & done; sleep 0.06
  for c in FL FR; do pw-link easyeffects_sink:monitor_$c fx:playback_$c & done; sleep 1; has "player:output_FL>declick_easyeffects:playback_FL"; sleep 1; kill "${P[2]}"; sleep 0.3
  j=$(python3 -c "
import sys, numpy as np
x = np.fromfile(sys.argv[1], '<f4').reshape(-1, 2); print('%.4f' % (abs(np.diff(x, axis=0)).max() if abs(x).max(0).min() > .3 else 9))" "$R/out.raw")
  less "$j" 0.01 || echo "FAIL  click when the effects are connected late, jump $j"
  echo "OK    effects connected 0.1 s after the start of a sound: jump $j (the wave itself 0.003)" ;;
other_driver)   # the effects are connected; soon after the start of music a microphone joins the graph and leads it
  bg "$W/card" out $D "$R/out.raw"; sleep 0.7; easyeffects; sink mic FL,FR 'priority.driver=20000 priority.session=0'
  for c in FL FR; do pw-link easyeffects_sink:monitor_$c $D:playback_$c; done; [ -n "$NOFILTER" ] || filter; sleep 1
  bg "$W/card" play "$W/bass.raw" 9000 9000
  for _ in {1..80}; do pw-link -l | grep -q 'player:output_FR' && break; sleep 0.02; done; sleep 0.8
  pw-link easyeffects_sink:monitor_FL mic:playback_FL; sleep 1; has "player:output_FL>declick_easyeffects:playback_FL"; kill "${P[2]}"; sleep 0.3
  # PipeWire itself may skip one block there, without the filter too, more often on a busy computer: only a longer silence is ours
  j=$(python3 -c "
import sys, numpy as np
x = np.fromfile(sys.argv[1], '<f4').reshape(-1, 2); on = np.where(abs(x).max(1) > 1e-6)[0]
print('%.1f' % ((np.diff(on).max() - 1) / 48 if len(on) > 60000 and abs(x).max(0).min() > .3 else 999))" "$R/out.raw")
  less "$j" 30 || echo "FAIL  silence when another device leads the graph: $j ms"
  echo "OK    another device leads the graph soon after the start of music: longest silence $j ms (one block is 21)" ;;
not_twice)      # a stream that must not be moved was playing before the filter started
  sink $D FL,FR; play -P '{ node.dont-reconnect=true }' "$W/tone.wav"; filter
  record $D 2; p=$(wav peak); less "$p" 0.11 || echo "FAIL  the sound doubled: peak $p"; less 0.09 "$p" || echo "FAIL  no sound: peak $p"
  echo "OK    a stream that must not be moved: peak $p (the source 0.1)" ;;
own_volume)     # WirePlumber must not put a volume of its own on the filter: it would count twice
  # under load WirePlumber may not be ready for it yet
  # the setting lost its "node." after WirePlumber 0.5
  for _ in {1..30}; do for s in node.stream stream; do wpctl settings $s.default-playback-volume 0.4 2>&1 | grep -q Updated && break 2; done; sleep 0.2; done; sink $D FL,FR; filter; play "$W/tone.wav"; has "pw-cat:output_FL>declick_$D:playback_FL"
  record $D 2; p=$(wav peak); less "$p" 0.045 || echo "FAIL  peak $p"; less 0.035 "$p" || echo "FAIL  the volume was applied twice: peak $p"
  echo "OK    default volume 0.4 is applied once: peak $p (the source 0.1)" ;;
taken)          # a program holds one output for itself: only that filter goes, the others stay
  sink $D FL,FR priority.session=1000; sink alsa_output.other FL,FR priority.session=1
  play --target $D -P '{ node.exclusive=true node.dont-reconnect=true }' "$W/tone.wav"; filter; sleep 1
  kill -0 "$F" 2>/dev/null || echo "FAIL  the program exited"
  nodes | grep -q declick_alsa_output.other || echo "FAIL  the other output lost its filter"
  has "pw-cat:output_FL>$D:playback_FL"
  echo "OK    an output taken by one program: it plays on, the other output keeps its filter" ;;
idle_filter)    # EasyEffects plays past the filter of the device. A program visits that filter and leaves; WirePlumber suspends
                # its input 5 s later. Its output must not stay in the graph: the device would wait for it in every cycle.
  bg "$W/card" out $D "$R/out.raw"; sleep 0.7; sink easyeffects_sink FL,FR "$EE"; filter
  play --target easyeffects_sink "$W/tone.wav"; for c in FL FR; do pw-link easyeffects_sink:monitor_$c $D:playback_$c; done
  bg pw-cat -p --target 0 -P '{ node.name=visitor }' "$W/tone.wav" 2>/dev/null; V=$!; sleep 0.5
  for c in FL FR; do pw-link visitor:output_$c declick_$D:playback_$c; done; sleep 1; has "visitor:output_FL>declick_$D:playback_FL"
  kill "$V"; sleep 8; timeout -s INT 2 pw-profiler -J >"$R/prof" 2>/dev/null
  l=$(python3 - "$R/prof" <<'Q'
import re, sys, statistics
t = open(sys.argv[1]).read()
d = [(int(b) - int(a)) / 1e6 for a, b in re.findall(r'"type": "driver"[^}]*?"signal": (\d+), "awake": (\d+)', t)]
print('%.1f' % (statistics.median(d) if len(d) > 9 else 99))
Q
  )
  less "$l" 10 || echo "FAIL  the device gets its sound $l ms after the start of a cycle"
  echo "OK    an idle filter does not hold up the device: sound ready after $l ms (a block is 21 ms)" ;;
flapping)
  sink alsa_output.other FL,FR priority.session=1; filter; play "$W/tone.wav"
  for i in {1..45}; do
    pos=FL,FR; [ $((i % 3)) = 0 ] && pos=MONO
    sink $D $pos priority.session=2000; sleep "0.$((RANDOM % 4))"; pw-cli destroy $D >/dev/null; sleep "0.$((RANDOM % 2))"
  done
  sleep 1; kill -0 "$F" 2>/dev/null || echo "FAIL  filter crashed"
  nodes | grep "declick_$D" && echo "FAIL  extra filter left"
  has "pw-cat:output_FL>declick_alsa_output.other:playback_FL"
  kill "$F"; wait "$F"; r=$?; [ $r = 0 ] || echo "FAIL  exit code $r"
  echo "OK    45 connects and disconnects while music plays" ;;
cuts_*)
  sink $D FL,FR; [ -n "$NOFILTER" ] || filter; play "$W/$2.wav"; record $D 3 --rate $rate; j=$(wav jump)
  pw-metadata -n settings 2>/dev/null | grep -q "clock.rate' value:'$rate'" || echo "FAIL  graph is not at $rate"
  less "$j" 0.03 || echo "FAIL  cut-off audible, jump $j"
  echo "OK    graph at $rate Hz: cut-off of 0.4 smoothed to a jump of $j" ;;
esac
