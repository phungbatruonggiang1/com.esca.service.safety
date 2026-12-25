#!/bin/bash
# Runs the four M7 services together on a private session bus with test
# configuration, and checks that they work together:
#   healthd publishes metrics; guardd raises L2 from a simulated temperature;
#   powerd follows L2 by changing the power mode; the policy allows, denies and
#   confirms; logd records level changes and verifies its chain.
#
#   test/integration.sh <build dir>
set -u
BUILD=$(cd "${1:?build dir}" && pwd)
SRC=$(cd "$(dirname "$0")/.." && pwd)
if [ -z "${DBUS_SESSION_BUS_ADDRESS:-}" ] || [ -z "${ESCA_IN_SESSION:-}" ]; then
    ESCA_IN_SESSION=1 exec dbus-run-session -- "$0" "$@"
fi

T=$(mktemp -d)
trap 'kill $(jobs -p) 2>/dev/null; wait 2>/dev/null; rm -rf "$T"' EXIT
mkdir -p "$T/etc/esca/guard/rules.d" "$T/log" "$T/sys"
export ESCA_CONFIG_ROOT=$T ESCA_LOG_STDERR=1

cp "$SRC/data/defaults/guard/rules.d/"*.json "$T/etc/esca/guard/rules.d/"
cp "$SRC/data/defaults/guard/policy.json" "$T/etc/esca/guard/policy.json"
cat > "$T/etc/esca/guard.conf" <<EOF
[guard]
rules_dir = $T/etc/esca/guard/rules.d
policy = $T/etc/esca/guard/policy.json
simulate = true
l3_shutdown = true
l3_countdown_s = 2
EOF
cat > "$T/etc/esca/log.conf" <<EOF
[store]
dir = $T/log
[collect]
pstore = false
[sync]
interval_s = 1
EOF
printf '< POWER_MODEL ID=0 NAME=15W >\n< POWER_MODEL ID=1 NAME=25W >\n' > "$T/nvpmodel.conf"
echo 25W > "$T/mode"
cat > "$T/etc/esca/power.conf" <<EOF
[modes]
conf = $T/nvpmodel.conf
query_cmd = echo "NV Power Mode: \$(cat $T/mode)"
set_cmd = sh -c 'case %ID% in 0) echo 15W;; 1) echo 25W;; esac > $T/mode'
normal = 25W
l2 = 15W
[shutdown]
poweroff_cmd = echo poweroff > $T/poweroff
prepare_s = 1
[budget]
priority = visiond-adas, llmd
[authority]
trusted_users = $(id -un)
EOF

for s in log health guard power; do
    "$BUILD/esca-${s}d" --session > "$T/$s.out" 2>&1 &
done
sleep 2

pass=0 fail=0
check() { if eval "$2"; then echo "PASS $1"; pass=$((pass+1)); else echo "FAIL $1"; fail=$((fail+1)); fi; }
call() { busctl --user call "$1" "/${1//.//}" "$1" "${@:2}" 2>&1; }

check "healthd publishes a snapshot" '[[ "$(call vn.sparc.esca.Health1 GetSnapshot)" == a{s\(dt\)}* ]]'
check "healthd lists metrics with units" '[[ "$(call vn.sparc.esca.Health1 ListMetrics)" == *mem_free_mb* ]]'
check "guard starts at L0" '[[ "$(call vn.sparc.esca.Guard1 GetLevel)" == "uas 0 "* ]]'
check "assistant writes need confirmation" '[[ "$(call vn.sparc.esca.Guard1 RequestAction sssa{sv} llm iot.command fan1 1 class s actuator)" == *confirm* ]]'
check "update without ignition state is refused" '[[ "$(call vn.sparc.esca.Guard1 RequestAction sssa{sv} cloud update board 1 class s system)" == *"ignition unknown"* ]]'
check "simulated 89 °C gives L2" '[[ "$(call vn.sparc.esca.Guard1 Simulate a{sd} 1 tj_c 89)" == "u 2" ]]'
sleep 2
check "powerd followed L2 to 15W" '[[ "$(cat $T/mode)" == 15W ]]'
check "budgets are halved at L2" '[[ "$(call vn.sparc.esca.Power1 RequestBudget su visiond-adas 40)" == "u 40" && "$(call vn.sparc.esca.Power1 RequestBudget su llmd 40)" == "u 5" ]]'
check "actuator write at L2 is denied with the level" '[[ "$(call vn.sparc.esca.Guard1 RequestAction sssa{sv} iot iot.command relay1 1 class s actuator)" == *"level L2"* ]]'
check "vehicle bus send is always denied" '[[ "$(call vn.sparc.esca.Guard1 RequestAction sssa{sv} iot can.send can0 1 class s vehicle)" == *deny* ]]'
sleep 2
check "logd recorded the level change" '[[ "$(call vn.sparc.esca.Log1 Query a{sv} 1 kind s level)" == *previous* ]]'
check "logd chain verifies" '[[ "$(call vn.sparc.esca.Log1 Verify)" == "bt true 0" ]]'
check "a hot board at 96 °C reaches L3 and asks for shutdown" '[[ "$(call vn.sparc.esca.Guard1 Simulate a{sd} 1 tj_c 96)" == "u 3" ]]'
sleep 5
check "powerd ran the poweroff command" '[ -f $T/poweroff ]'
check "healthd recorded the services that reported" '[[ "$(call vn.sparc.esca.Health1 GetServices)" == *esca-guardd* ]]'

echo "$pass passed, $fail failed"
[ $fail -eq 0 ] || { for s in log health guard power; do echo "--- $s"; tail -20 "$T/$s.out"; done; exit 1; }
