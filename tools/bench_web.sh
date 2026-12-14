#!/bin/sh
# Opens each URL in a Brave with a throw-away profile on the desktop for SECONDS seconds and prints WindowServer's frame statistics of that time (nobody at the keyboard).
# Needs /Users/Shared/rednavi-log on the desktop. Usage: tools/bench_web.sh SECRETFILE SECONDS URL...
set -e
S=$1; SEC=$2; shift 2
H=helemen7@mac-desktop.lab
LOG=/private/var/tmp/rednavi-metal-0.log
for URL in "$@"; do
  # A page that opens a JavaScript alert at load waits for a click: such a page is fetched with the alert removed and opened from a file (vsbm).
  case "$URL" in *cznull.github.io/vsbm*)
    ssh $H "curl -sL '$URL' | grep -v '^alert(\"trigonometric' > /Users/Shared/vsbm.html"; URL=file:///Users/Shared/vsbm.html ;; esac
  N=$(ssh $H "wc -l < $LOG")
  ssh $H "sudo -S -p '' sh -c 'launchctl asuser 501 sudo -u helemen7 open -n -a \"Brave Browser\" --args --user-data-dir=/private/tmp/rnbench-prof --no-first-run --no-default-browser-check --start-maximized \"$URL\"; sleep $SEC; pkill -f rnbench-prof; sleep 1'" < "$S"
  echo "== $URL"
  ssh $H "tail -n +$((N+1)) $LOG | grep -E 'frames:|commit:'" | awk '
    /frames:/ { for (i=1;i<=NF;i++) { if ($i=="frames:") f=$(i+1); if ($i=="gap") g=$(i+1); if ($i=="over") o=$(i-2) } if (f>40) { printf "  %s frames/5s, longest gap %s ms, %s gaps over 12 ms", f, g, o; show=1 } }
    /commit:/ && show { for (i=1;i<=NF;i++) { if ($i=="each") printf ", commit %s ms avg", $(i-2); if ($i=="at" && $(i+1)=="worst;") printf ", %s ms worst", $(i-2) } printf "\n"; show=0 }'
done
