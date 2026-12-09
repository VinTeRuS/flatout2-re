#!/bin/sh
# Persistent debug session. Usage:
#   dbg.sh start [ENV=VAL ...]   start the game headless in the background (time_scale 4 by default)
#   dbg.sh stop
#   dbg.sh <command ...>         send one command (u32 A [N] | mem A N | str A | key NAME | click X Y | shot | ping)
#   dbg.sh png                   screenshot -> $PNG (default $D/shot.png)
SELF=$(readlink -f "$0")
D=~/flatout2-re-data/native_run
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
        nohup nice -n 5 ${PIN:+taskset -c $PIN} xvfb-run -a -s "-screen 0 1280x720x24" "$ROOT/build/native/fo2-native" ~/flatout2-re-data/game > run.out 2>&1 &
    for i in $(seq 1 240); do [ -p $P.cmd ] && break; sleep 0.5; done
    "$SELF" ping
    ;;
stop)
    pkill -KILL -f build/native/fo2-native; pkill -KILL -f "Xvfb.*screen 0 1280x720"; rm -f $P.cmd $P.out; echo stopped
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
