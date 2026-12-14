#!/bin/bash
# Run one command (normally a headless Blender) under a memory watchdog (macOS).
#
#   tools/guard_blender.sh [--limit-mb 6144] [--min-free 15] [--interval 10] [--log FILE] -- CMD...
#
# Measures the child's real memory with `footprint -p` (phys_footprint: includes compressed
# and swapped pages and Metal/IOAccelerator memory, unlike ps RSS, which showed 1.5 GB for a
# render that really held 26.9 GB). Fallbacks: `vmmap --summary` "Physical footprint", then
# `top -stats mem`. Aborts the child (by its PID only) when the footprint passes the limit or
# when `memory_pressure` reports system-wide free memory below --min-free percent.
# Logs one line per poll; prints the peak at the end. Exit code: the child's, or 99 on abort.
set -u
LIMIT_MB=6144
MIN_FREE=15
INTERVAL=10
LOG=/dev/stderr
while [ $# -gt 0 ]; do
    case "$1" in
        --limit-mb) LIMIT_MB=$2; shift 2 ;;
        --min-free) MIN_FREE=$2; shift 2 ;;
        --interval) INTERVAL=$2; shift 2 ;;
        --log) LOG=$2; shift 2 ;;
        --) shift; break ;;
        *) break ;;
    esac
done
[ $# -gt 0 ] || { echo "usage: $0 [opts] -- CMD..." >&2; exit 2; }

to_mb() {   # "<number> <unit>" -> integer MB
    awk -v n="$1" -v u="$2" 'BEGIN{u=toupper(u); m=n/1048576;
        if(u~/^K/)m=n/1024; else if(u~/^M/)m=n; else if(u~/^G/)m=n*1024; else if(u~/^T/)m=n*1048576;
        printf "%d", m+0.5}'
}

footprint_mb() {
    local pid=$1 line n u
    line=$(footprint -p "$pid" 2>/dev/null | grep -m1 -o 'Footprint: *[0-9.]* *[KMGT]*B')
    if [ -n "$line" ]; then
        n=$(echo "$line" | awk '{print $2}'); u=$(echo "$line" | awk '{print $3}')
        to_mb "$n" "$u"; echo " footprint"; return
    fi
    line=$(vmmap --summary "$pid" 2>/dev/null | grep -m1 'Physical footprint:' | awk '{print $3}')
    if [ -n "$line" ]; then
        n=$(echo "$line" | sed 's/[KMGT]$//'); u=$(echo "$line" | sed 's/^[0-9.]*//')
        to_mb "$n" "${u:-B}"; echo " vmmap"; return
    fi
    line=$(top -l 1 -pid "$pid" -stats mem 2>/dev/null | tail -1 | tr -d ' +-')
    if [ -n "$line" ]; then
        n=$(echo "$line" | sed 's/[KMGT]$//'); u=$(echo "$line" | sed 's/^[0-9.]*//')
        to_mb "$n" "${u:-B}"; echo " top"; return
    fi
    echo "0 none"
}

free_pct() {
    memory_pressure 2>/dev/null | awk -F': ' '/free percentage/{gsub("%","",$2); print $2+0}'
}

"$@" &
PID=$!
PEAK=0
START=$(date +%s)
ABORT=""
echo "guard: pid $PID limit ${LIMIT_MB} MB min-free ${MIN_FREE}%" >>"$LOG"
while kill -0 "$PID" 2>/dev/null; do
    read -r MB SRC <<<"$(footprint_mb "$PID")"
    FREE=$(free_pct); FREE=${FREE:-100}
    [ "$MB" -gt "$PEAK" ] && PEAK=$MB
    echo "guard: t=$(( $(date +%s) - START ))s footprint=${MB}MB ($SRC) peak=${PEAK}MB sys_free=${FREE}%" >>"$LOG"
    if [ "$MB" -gt "$LIMIT_MB" ]; then ABORT="footprint ${MB} MB > ${LIMIT_MB} MB"; fi
    if [ "$FREE" -lt "$MIN_FREE" ]; then ABORT="system free ${FREE}% < ${MIN_FREE}%"; fi
    if [ -n "$ABORT" ]; then
        kill "$PID" 2>/dev/null; sleep 5; kill -9 "$PID" 2>/dev/null
        echo "guard: ABORTED pid $PID: $ABORT (peak ${PEAK} MB)" >>"$LOG"
        echo "guard: ABORTED: $ABORT peak_mb=$PEAK"
        exit 99
    fi
    sleep "$INTERVAL"
done
wait "$PID"; RC=$?
echo "guard: done pid $PID rc=$RC peak_footprint_mb=$PEAK secs=$(( $(date +%s) - START ))" | tee -a "$LOG"
exit $RC
