#!/usr/bin/env bash
# KBUS timing (latency), health and load of kbus-gateway on a PFC, and its hang diagnosis.
#
#   tools/kbus-status.sh <pfc-ip>            timing, health, memory and CPU (measured over 10 s)
#   tools/kbus-status.sh <pfc-ip> --stall    the hang diagnosis files (kbus-stall-*.txt), newest in full
#   tools/kbus-status.sh <pfc-ip> --com1 <baud> <format> <framegap-ms>
#                                            set the COM1 parameters (stored; checked against what the controller supports)
#   tools/kbus-status.sh <pfc-ip> --com1-mode rs232|rs485
#                                            switch the COM1 interface (stored; a PFC300 has RS-485 only)
#
# Read only (except --com1-mode): nothing else is changed on the controller. Works with the container and the
# native package (the broker clients of the kbus-mosquitto container, or mosquitto_sub).
set -euo pipefail
PFC=${1:?usage: $0 <pfc-ip> [--stall]}
MODE=${2:-}
SSH="ssh -o BatchMode=yes -o ConnectTimeout=8 ${PFC_USER:-root}@$PFC"

if [[ $MODE == --com1 ]]; then
    BAUD=${3:?usage: $0 <pfc-ip> --com1 <baud> <format> <framegap-ms>}; FMT=${4:?format, e.g. 8N1}; GAP=${5:?frame gap in ms}
    [[ $BAUD =~ ^[0-9]+$ && $FMT =~ ^[5-8][NEOneo][12]$ && $GAP =~ ^[0-9]+$ ]] || { echo "invalid: baud $BAUD, format $FMT, frame gap $GAP"; exit 1; }
    $SSH "sub() { if docker exec mosquitto true 2>/dev/null; then docker exec mosquitto mosquitto_sub \"\$@\"; else mosquitto_sub \"\$@\"; fi; }
          pub() { if docker exec mosquitto true 2>/dev/null; then docker exec mosquitto mosquitto_pub \"\$@\"; else mosquitto_pub \"\$@\"; fi; }
          now() { echo \"\$(sub -t kbus/serial/com1/baudrate -C 1 -W 3) \$(sub -t kbus/serial/com1/format -C 1 -W 3), frame gap \$(sub -t kbus/serial/com1/framegap -C 1 -W 3) ms\"; }
          echo \"COM1 now:   \$(now)\"
          (sub -t kbus/error -W 3 | grep com1) & sleep 1
          pub -t kbus/serial/com1/baudrate/set -m $BAUD; pub -t kbus/serial/com1/format/set -m $FMT; pub -t kbus/serial/com1/framegap/set -m $GAP; wait
          echo \"COM1 after: \$(now)\""
    exit 0
fi

if [[ $MODE == --com1-mode ]]; then
    WANT=${3:?usage: $0 <pfc-ip> --com1-mode rs232|rs485}
    $SSH "sub() { if docker exec mosquitto true 2>/dev/null; then docker exec mosquitto mosquitto_sub \"\$@\"; else mosquitto_sub \"\$@\"; fi; }
          pub() { if docker exec mosquitto true 2>/dev/null; then docker exec mosquitto mosquitto_pub \"\$@\"; else mosquitto_pub \"\$@\"; fi; }
          echo \"COM1 now: \$(sub -t kbus/serial/com1/mode -C 1 -W 3), supported: \$(sub -t kbus/serial/com1/modes -C 1 -W 3)\"
          (sub -t kbus/error -W 3 | grep com1/mode) & sleep 1
          pub -t kbus/serial/com1/mode/set -m $WANT; wait
          echo \"COM1 after: \$(sub -t kbus/serial/com1/mode -C 1 -W 3)\""
    exit 0
fi

if [[ $MODE == --stall ]]; then
    $SSH 'ls -t /home/kbus-gateway/kbus-stall-*.txt 2>/dev/null > /tmp/.stall || true
          n=$(wc -l < /tmp/.stall)
          if [ "$n" = 0 ]; then echo "no hang diagnosis files: the KBUS cycle has not hung (kbus-gateway >= 3.4.1)"; exit 0; fi
          echo "$n hang diagnosis file(s) in /home/kbus-gateway:"; sed "s|.*/|  |" /tmp/.stall
          echo; echo "=== newest: $(head -1 /tmp/.stall)"; cat "$(head -1 /tmp/.stall)"'
    exit 0
fi

$SSH 'sub() { if docker exec mosquitto true 2>/dev/null; then docker exec mosquitto mosquitto_sub "$@"; else mosquitto_sub "$@"; fi; }
      s=$(sub -t kbus/bus/statistics -C 1 -W 15 2>/dev/null || true)
      [ -n "$s" ] || { echo "no kbus/bus/statistics on the broker: is kbus-gateway running?"; exit 1; }
      v() { echo "$s" | sed -n "s/.*\"$1\":\"\{0,1\}\([^,\"}]*\).*/\1/p"; }
      us() { awk -v x="$1" "BEGIN{printf \"%.2f ms\", x/1000}"; }
      echo "controller   $(sed -n "s/^FIRMWARE=//p" /etc/REVISIONS), $(uname -m), $(grep -c ^processor /proc/cpuinfo) CPU core(s)"
      echo "gateway      $(v version)  healthy=$(v healthy)  realtime=$(v realtime)"
      echo "modules      $(sub -t kbus/modules -C 1 -W 3 2>/dev/null | grep -o "\"name\":\"[^\"]*\"" | cut -d\" -f4 | tr "\n" "," | sed "s/,$//")"
      echo
      echo "KBUS timing (since the start or the last Reset Statistics)"
      echo "  cycle time               $(v cycleTime) ms"
      echo "  exchange, last           $(us $(v cycleDuration))      (write outputs + push + read inputs)"
      echo "  exchange, longest        $(us $(v maxCycleDuration))      (keep well below the cycle time)"
      echo "  wake-up delay, longest   $(us $(v maxWakeupDelay))      (other real-time threads, e.g. CODESYS)"
      echo "  cycles / errors / overruns  $(v cycles) / $(v errors) / $(v overruns)"
      p=$(pidof kbus-gateway || true)
      if [ -n "$p" ]; then
          a=$(awk "{print \$14+\$15}" /proc/$p/stat); sleep 10; b=$(awk "{print \$14+\$15}" /proc/$p/stat)
          echo
          echo "load of kbus-gateway (pid $p, running $(ps -o etime= -p $p | tr -d " "))"
          echo "  CPU                      $(awk -v d=$((b-a)) "BEGIN{printf \"%.1f\", d/10}") % of one core (measured over 10 s)"
          echo "  memory                   $(grep VmRSS /proc/$p/status | awk "{print \$2}") kB resident, peak $(grep VmHWM /proc/$p/status | awk "{print \$2}") kB"
          echo "  system load              $(cut -d" " -f1-3 /proc/loadavg)"
      fi
      echo
      echo "COM1         $(sub -t kbus/serial/com1/mode -C 1 -W 3 2>/dev/null) (supported $(sub -t kbus/serial/com1/modes -C 1 -W 3 2>/dev/null)), $(sub -t kbus/serial/com1/baudrate -C 1 -W 3 2>/dev/null) $(sub -t kbus/serial/com1/format -C 1 -W 3 2>/dev/null), frame gap $(sub -t kbus/serial/com1/framegap -C 1 -W 3 2>/dev/null) ms, open=$(sub -t kbus/serial/com1/open -C 1 -W 3 2>/dev/null)"
      echo "  options    $(sub -t kbus/serial/com1/options -C 1 -W 3 2>/dev/null)"
      n=$(ls /home/kbus-gateway/kbus-stall-*.txt 2>/dev/null | wc -l)
      echo
      [ "$n" = 0 ] && echo "hang diagnosis: none" || echo "hang diagnosis: $n file(s), see: tools/kbus-status.sh <pfc-ip> --stall"'
