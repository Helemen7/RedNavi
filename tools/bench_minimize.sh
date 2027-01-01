#!/bin/sh
# Runs the minimize benchmark on the desktop (nobody at the keyboard) and prints the WindowServer frame statistics of the intervals in which it ran.
# Needs /Users/Shared/rednavi-log on the desktop and the sudo password file as the first argument (read through stdin only).
# Usage: tools/bench_minimize.sh SECRETFILE [cycles]
set -e
S=$1; CYC=${2:-8}
H=helemen7@mac-desktop.lab
LOG=/private/var/tmp/rednavi-metal-0.log
N=$(ssh $H "wc -l < $LOG")
ssh $H "sudo -S -p '' launchctl asuser \$(id -u) /Users/Shared/rnstage/rn_minimize_bench $CYC 1.8" < "$S"
sleep 6
ssh $H "tail -n +$((N+1)) $LOG | grep -E 'frames:' " | awk '{
  for (i=1;i<=NF;i++) { if ($i=="frames:") f=$(i+1); if ($i=="gap") g=$(i+1); if ($i=="over") o=$(i-2) }
  if (f>150) { n++; F+=f; O+=o; if (g>G) G=g; printf "%s frames/5s, longest gap %s ms, %s gaps over 12 ms\n", f, g, o } }
  END { if (n) printf "active intervals %d: %.0f frames/s, %.1f%% of frames with a gap over 12 ms, longest gap %.0f ms\n", n, F/(n*5), 100*O/F, G; else print "no active interval seen" }'
