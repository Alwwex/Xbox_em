#!/bin/bash
# One GTA VI run with the press script that reaches the story load (see
# docs/HANDOFF.md "How far the title gets"). Usage:
#   tools/gta6_press_run.sh LOG [SECONDS] [extra xbem run options...]
# Writes the log to LOG. XBEM_RUN_DUMPS="300 330" puts guest thread dumps
# (SIGQUIT) into the log at those seconds - off by default: in runs 187/188
# the title's main loop stopped right after the dump at 330 s. Logs belong
# in ~/xbem-runs, never in the repository.
#
# The menus' timing varies between runs: a screenshot at CHECK_AT s (LOG.check.ppm)
# shows whether the story load started (no white menu text); when it did not, the run is
# stopped and started again (up to XBEM_RUN_TRIES times, default 3).
set -u
cd "$(dirname "$0")/.."
LOG=$1; SECONDS_TOTAL=${2:-430}; shift; shift || true
GAME=${XBEM_GAME_DIR:-/mnt/nvme/GTAVI/GTAVI}
# With saved settings (XGameSave, ~/.local/share/xbem/saves) the title shows
# one screen ("ACCOUNT PICKER (Y)  XBEM (A)") and A starts the story load.
# The first run without saves needs the whole settings sequence:
# XBEM_FIRST_RUN=1.
if [ -n "${XBEM_FIRST_RUN:-}" ]; then
  P="A@45,A@95,A@105,A@115,A@125,A@135,A@150,DOWN@158,A@161,DOWN@168,DOWN@170,A@172,A@185,DOWN@188,A@191,DOWN@194,A@197"
  CHECK_AT=215
else
  P=${XBEM_PRESS:-A@30,A@45}
  CHECK_AT=${XBEM_CHECK_AT:-90}
fi
# DirectStorage queues run asynchronously (XBEM_DSTORAGE_SYNC=1: on the
# title's threads). The stalls once seen with them came from a late, lower
# fence signal of another queue (fence values are monotonic now); with
# synchronous queues the render thread waited on the disk most of the time.
# The title's watchdog crashes deliberately when its main loop stalls 30 s,
# which the emulator's heavy streaming causes: both crash instructions are
# skipped.
export XBEM_DSTORAGE_SYNC=${XBEM_DSTORAGE_SYNC:-0}
CHECK="$LOG.check.ppm"
# Per mille of bright pixels in a PPM: the menus have white text (~20+), the
# loading screen (black or dark red with a small spinner) next to none.
brightness() {
  python3 -I -c '
import sys
d = open(sys.argv[1], "rb").read()
i, tok = 0, []
while len(tok) < 4:
    while d[i:i+1].isspace(): i += 1
    j = i
    while not d[j:j+1].isspace(): j += 1
    tok.append(d[i:j]); i = j
px = d[i+1:]
n = len(px) // 3
bright = sum(1 for k in range(0, n, 7) if px[3*k] > 200 and px[3*k+1] > 200 and px[3*k+2] > 200)
print(bright * 1000 * 7 // max(1, n))' "$1" 2>/dev/null || echo 1000
}
# The title's memory must not be swapped out: the kernel kept the game files
# it read in the page cache and moved 1.5 GB of the emulator to the swap
# partition (on a slow HDD here) within three minutes, so threads waited on
# the disk at every touch of it. A user scope with no swap (cgroup v2, no
# root needed); XBEM_ALLOW_SWAP=1 runs without it.
NOSWAP=
if [ -z "${XBEM_ALLOW_SWAP:-}" ] && command -v systemd-run > /dev/null &&
   systemd-run --user --scope --quiet -p MemorySwapMax=0 true 2> /dev/null; then
  NOSWAP="systemd-run --user --scope --quiet -p MemorySwapMax=0"
fi
for try in $(seq 1 "${XBEM_RUN_TRIES:-3}"); do
  rm -f "$CHECK"
  timeout -s INT -k 30 "$SECONDS_TOTAL" $NOSWAP ./build/bin/xbem run "$GAME" --continue-after-breakpoint --press "$P" \
    --skip-fault 0x23cf683:11 --skip-fault 0x2215c35:11 --screenshot "$CHECK@$CHECK_AT" "$@" > "$LOG" 2>&1 &
  RUN=$!
  sleep 2
  PID=$(pgrep -P "$RUN" | head -1)  # xbem itself (timeout forwards signals to it too)
  PID=${PID:-$RUN}
  until [ -s "$CHECK" ] || ! kill -0 "$PID" 2>/dev/null; do sleep 2; done
  sleep 4  # the status line of the same 30 s
  # The story's scene runs thousands of compute dispatches (the menus a few
  # thousand in all); its opening credits are white text too.
  DISPATCHES=$(grep -o 'dispatches [0-9]*' "$LOG" | tail -1 | grep -o '[0-9]*')
  if [ -s "$CHECK" ] && [ "$(brightness "$CHECK")" -gt 5 ] && [ "${DISPATCHES:-0}" -lt 20000 ]; then
    echo "try $try: still in the menus at $CHECK_AT s - starting again" >&2
    kill -INT "$PID" 2>/dev/null
    wait $RUN
    continue
  fi
  for t in ${XBEM_RUN_DUMPS:-}; do
    until grep -q "running for $t s" "$LOG" 2>/dev/null; do sleep 2; kill -0 "$PID" 2>/dev/null || break 2; done
    kill -QUIT "$PID" 2>/dev/null
  done
  wait $RUN
  break
done
grep '\[status\]' "$LOG" | tail -1
