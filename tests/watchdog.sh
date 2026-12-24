#!/usr/bin/env bash
# Checks pw-declick-run with fake programs: bash tests/watchdog.sh [another pw-declick-run]
# Does not touch the real filter, journal or notifications.
SRC=$(realpath "${1:-$(dirname "$0")/../pw-declick-run}")
# without this path the substitution would not work and the real filter would start
grep -q '^/usr/bin/pw-declick ' "$SRC" || { echo "FAIL  no /usr/bin/pw-declick in $SRC"; exit 1; }
D=$(mktemp -d); trap 'rm -rf "$D"' EXIT
sed "s#/usr/bin/pw-declick#$D/filter#" "$SRC" > "$D/run"
# filter: HUNG=1 ignores a normal kill; RC=n exits at once with code n
cat > "$D/filter" <<'F'
#!/usr/bin/env bash
[ "$HUNG" = 1 ] && trap '' TERM
[ -n "$RC" ] && { sleep 0.3; exit "$RC"; }
for _ in $(seq 100); do sleep 0.1; done
F
# journalctl: DIE=1 the first one exits at once, as if the journal had been restarted
printf '#!/usr/bin/env bash\n[ "$DIE" = 1 ] && [ ! -e "%s/died" ] && { touch "%s/died"; exit 1; }\nsleep 0.5; [ "$MSG" = 1 ] && echo "timeout on stream"; for _ in $(seq 100); do sleep 0.1; done\n' "$D" "$D" > "$D/journalctl"
printf '#!/usr/bin/env bash\ntouch "%s/notified.$CASE"\n' "$D" > "$D/notify-send"
chmod +x "$D"/*
export PATH="$D:$PATH"

# --foreground: only the script gets the signal, otherwise timeout itself would kill what the script leaves behind
# name, expected exit code, limit in seconds, whether a notification is expected, variables
check() {
  local name=$1 want=$2 limit=$3 note=$4 t=$SECONDS got seen=no; shift 4
  env CASE="$name" "$@" timeout --foreground -k 1 "${STOP:-7}" bash "$D/run" >/dev/null 2>&1; got=$?
  [ -e "$D/notified.$name" ] && seen=yes
  if [ "$got" = "$want" ] && [ $((SECONDS - t)) -le "$limit" ] && [ "$seen" = "$note" ]
  then echo "OK    $name"; else echo "FAIL  $name: exit code $got instead of $want, $((SECONDS - t)) s, notification: $seen"; touch "$D/bad"; fi
}
check stuck_audio 0 2 yes MSG=1 &
check stuck_audio,_filter_hung 0 5 yes MSG=1 HUNG=1 &
check stuck_audio_after_journalctl_died 0 6 yes MSG=1 DIE=1 &
check filter_crashed 3 2 no RC=3 &
STOP=1 check normal_stop 124 2 no X=1 &
wait
if pgrep -f "$D/" >/dev/null; then echo "FAIL  processes left behind"; touch "$D/bad"; pkill -9 -f "$D/"; else echo "OK    no processes left"; fi
[ ! -e "$D/bad" ]
