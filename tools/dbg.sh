#!/bin/sh
# Persistent debug session. Usage:
#   dbg.sh start [ENV=VAL ...]   start the game headless in the background (time_scale 4 by default)
#   dbg.sh stop
#   dbg.sh <command ...>         send one command (u32 A [N] | mem A N | str A | key NAME | click X Y | shot | ping)
#   dbg.sh png                   screenshot -> $PNG (default $D/shot.png)
# Second instance (two games through the virtual LAN): INST=2 dbg.sh ... uses native_run2 and the game2 tree
# (cp -rs of game/ with its own Savegame/), and only stops its own process.
SELF=$(readlink -f "$0")
N=${INST:-}
D=~/flatout2-re-data/native_run$N
GAME=~/flatout2-re-data/game$N
ROOT="$(dirname "$(readlink -f "$0")")/.."
P=$D/dbg
case "$1" in
start)
    shift
    "$SELF" stop >/dev/null 2>&1
    cd $D || exit 1
    rm -f $P.out $P.cmd
    env DXVK_CONFIG="d3d9.presentInterval = 0" FO2RE_CREDIT="FlatOut 2 Android port by VinTeRuS" FO2RE_AUDIO=${AUDIO:-0} FO2RE_WINDOWED=1 FO2RE_IGNORE_FOCUS=1 \
        FO2RE_TIME_SCALE=${SCALE:-4} FO2RE_DBG=$P SDL_VIDEODRIVER=x11 MESA_VK_WSI_DEBUG=sw SDL_AUDIODRIVER=dummy "$@" \
        nohup nice -n 5 ${PIN:+taskset -c $PIN} xvfb-run -a -s "-screen 0 ${XRES:-1280x720}x24" "$ROOT/build/native/fo2-native" $GAME > run.out 2>&1 &
    echo $! > $D/pid
    for i in $(seq 1 240); do [ -p $P.cmd ] && break; sleep 0.5; done
    "$SELF" ping
    ;;
stop)
    if [ -f $D/pid ]; then  # only this session's process tree, so two instances can run side by side
        pkill -KILL -P $(cat $D/pid); kill -KILL $(cat $D/pid) 2>/dev/null; rm -f $D/pid
    elif [ -z "$N" ]; then
        pkill -KILL -f build/native/fo2-native; pkill -KILL -f "Xvfb.*screen 0 1280x720"
    fi
    rm -f $P.cmd $P.out; echo stopped
    ;;
png)
    "$SELF" shot >/dev/null
    python3 -W ignore -c "
from PIL import Image
Image.open('$D/shot_now.ppm').save('${PNG:-$D/shot.png}')"
    echo ${PNG:-$D/shot.png}
    ;;
*)
    : > $P.out
    echo "$*" > $P.cmd
    for i in $(seq 1 100); do grep -q '<<done>>' $P.out 2>/dev/null && break; sleep 0.1; done
    grep -v '<<done>>' $P.out
    ;;
esac
