#!/bin/bash
# SPDX-License-Identifier: MIT
#
# scan.sh: run wakeburst on one physical core at a time and report which cores
# raise machine check errors.
#
# Usage:
#   ./scan.sh [-t SECONDS] [-c CPU,CPU,...] [-l LOGFILE] [-- WAKEBURST_ARGS...]
#   ./scan.sh -r [LOGFILE]     # after an unexpected reset: show where it stopped
#
#   -t  seconds per core (default 300)
#   -c  CPUs to test (default: the first SMT thread of every online core)
#   -l  log file (default: scan-YYYYmmdd-HHMMSS.log in the current directory)
#   -r  report on the most recent (or given) log, including machine check
#       records from the previous boot
#
# WARNING: on a marginal CPU this can panic or reset the machine. Save your work.
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
WB="$HERE/wakeburst"
DUR=300
CPUS=""
LOG=""
REPORT=0

while getopts "t:c:l:rh" o; do
    case "$o" in
    t) DUR="$OPTARG" ;;
    c) CPUS="$OPTARG" ;;
    l) LOG="$OPTARG" ;;
    r) REPORT=1 ;;
    *) sed -n '4,17p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[ "${1:-}" = "--" ] && shift

# Kernel log lines with a monotonic timestamp, from journalctl or dmesg.
klog() {  # $1 = journalctl boot (0, -1)
    if journalctl -k -b "$1" --no-pager -o short-monotonic -n 1 >/dev/null 2>&1; then
        journalctl -k -b "$1" --no-pager -o short-monotonic 2>/dev/null
    elif [ "$1" = 0 ]; then
        dmesg 2>/dev/null
    fi
}

mce_lines() {
    grep -aE 'mce:|Machine check|Hardware Error|Memory failure|reset reason|Kernel panic'
}

if [ "$REPORT" = 1 ]; then
    LOG="${1:-$(ls -t scan-*.log 2>/dev/null | head -1)}"
    [ -n "$LOG" ] && [ -f "$LOG" ] || { echo "no scan log found"; exit 2; }
    echo "== $LOG"
    grep -E '^(##|# SIGBUS)' "$LOG"
    last_begin="$(grep -E '^## cpu [0-9]+ begin' "$LOG" | tail -1)"
    last_cpu="$(echo "$last_begin" | awk '{print $3}')"
    if [ -n "$last_cpu" ] && ! grep -qE "^## cpu $last_cpu (PASS|FAIL|MISMATCH|ERROR)" "$LOG"; then
        echo
        echo ">>> The scan stopped while testing cpu $last_cpu (no result line)."
        echo ">>> If the machine reset or panicked, cpu $last_cpu is the likely culprit."
    fi
    echo
    echo "== machine check records from the previous boot (needs journal access):"
    klog -1 | mce_lines | tail -20
    echo
    echo "== records reported by firmware at this boot (BERT / reset reason):"
    klog 0 | grep -aE 'reset reason|BERT|mce: \[Hardware Error\]: (CPU|TSC|PROCESSOR)' | head -20
    echo
    echo "Also check pstore: sudo ls /var/lib/systemd/pstore/"
    exit 0
fi

[ -x "$WB" ] || { echo "build first: make"; exit 2; }

if [ -z "$CPUS" ]; then
    # One CPU per physical core: the first entry of each thread_siblings_list.
    CPUS="$(for c in /sys/devices/system/cpu/cpu[0-9]*; do
                [ -r "$c/topology/thread_siblings_list" ] || continue
                [ "$(cat "$c/online" 2>/dev/null || echo 1)" = 1 ] || continue
                cut -d, -f1 "$c/topology/thread_siblings_list" | cut -d- -f1
            done | sort -n | uniq | paste -sd,)"
fi
LOG="${LOG:-scan-$(date +%Y%m%d-%H%M%S).log}"

if ! klog 0 | head -1 | grep -q .; then
    echo "warning: cannot read the kernel log (try: sudo, or join the systemd-journal group)."
    echo "         Results will rely on wakeburst's exit status only."
fi

ncpu=$(echo "$CPUS" | tr ',' '\n' | wc -l)
echo "Testing $ncpu CPU(s) for ${DUR}s each: $CPUS"
echo "Log: $LOG   (about $(( (ncpu * DUR + 59) / 60 )) minute(s))"
echo "WARNING: a marginal core can panic or reset this machine. After a reset run: $0 -r"
{
    echo "## scan start $(date '+%F %T') kernel=$(uname -r) cpu=\"$(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2- | sed 's/^ //')\""
    echo "## microcode=$(grep -m1 microcode /proc/cpuinfo | awk '{print $3}') per_cpu=${DUR}s cpus=$CPUS"
} >> "$LOG"
sync "$LOG"

declare -a RESULTS
for cpu in ${CPUS//,/ }; do
    T0="$(cut -d' ' -f1 /proc/uptime)"
    echo "## cpu $cpu begin $(date '+%F %T')" >> "$LOG"
    sync "$LOG"
    printf 'cpu %-4s ... ' "$cpu"
    "$WB" -c "$cpu" -t "$DUR" -l "$LOG" "$@"
    rc=$?
    mce="$(klog 0 | awk -v t0="$T0" '{ s = $0; sub(/^\[ */, "", s); t = s + 0 } t >= t0 + 0' | mce_lines)"
    case "$rc" in
    0)   res=PASS ;;
    1)   res=MISMATCH ;;
    135) res="FAIL (SIGBUS: hardware memory error)" ;;
    *)   res="ERROR (exit $rc)" ;;
    esac
    if [ "$rc" = 0 ] && [ -n "$mce" ]; then
        res="FAIL (machine check logged)"
    fi
    echo "$res"
    {
        echo "## cpu $cpu ${res%% *} $(date '+%F %T') rc=$rc"
        [ -n "$mce" ] && echo "$mce" | sed 's/^/#   /'
    } >> "$LOG"
    sync "$LOG"
    RESULTS+=("cpu $cpu: $res")
done

echo "## scan done $(date '+%F %T')" >> "$LOG"
echo
echo "Summary:"
printf '  %s\n' "${RESULTS[@]}"
if printf '%s\n' "${RESULTS[@]}" | grep -qv ': PASS'; then
    echo
    echo "Machine check details are in $LOG."
    exit 1
fi
