#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# On the desktop, as root in the user's session (launchctl asuser): WindowServer's processor time and frames at rest, while a window moves, and while one is minimized and restored.
# The frames need /Users/Shared/rednavi-log from the start of WindowServer. Usage: bench_ws.sh DIRECTORY-OF-THE-TWO-PROGRAMS
D=$1; L=/tmp/rednavi-metal-0.log; [ -e $L ] || L=/private/var/tmp/rednavi-metal-0.log
W=$(pgrep -x WindowServer)
cpu() { ps -o time= -p $W | awk -F: '{ print $1 * 60 + $2 }'; }
part() {
    local name=$1; shift
    local n=$(wc -l < $L) c=$(cpu) s=$(date +%s)
    "$@"
    local e=$(date +%s)
    echo "$name: WindowServer $(echo "scale=1; 100 * ($(cpu) - $c) / ($e - $s)" | bc)% of a core over $((e - s)) s"
    sleep 6
    tail -n +$((n + 1)) $L | grep -oE '(frames: .*over 12 ms|surfaces: in .*)' | sed 's/^/    /'
}
part rest sleep 20
part move $D/rn_move_bench 20
part minimize $D/rn_minimize_bench 8 1.8
