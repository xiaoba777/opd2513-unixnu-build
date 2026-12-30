#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Pre/post release health snapshot for OPD2513 (OnePlus Pad 3 Pro, SM8850P) running UniXNU macOS.
# Uses only standard macOS built-ins so it runs directly on the tablet without Python or Xcode.
# Adapted conceptually from bobsixsixsix-boop/legion-y700-macos (tools/baldur-release-check.sh).
#
# Usage: opd2513-release-check.sh [before|daily|after]
set -euo pipefail

MODE="${1:-daily}"
case "$MODE" in
  before|daily|after) ;;
  *) echo "usage: $0 [before|daily|after]" >&2; exit 2 ;;
esac

OK=0
FAIL=0
NOTE=0

emit() {
  local status="$1" name="$2" msg="$3"
  printf '%-5s %-16s %s\n' "$status" "$name" "$msg"
  case "$status" in
    ok)   OK=$((OK + 1)) ;;
    FAIL) FAIL=$((FAIL + 1)) ;;
    note) NOTE=$((NOTE + 1)) ;;
  esac
}

kv_from_ioreg() {
  local key="$1"
  awk -F'= ' -v k="\"$key\"" 'index($1, k) { v=$2; gsub(/[",]/, "", v); gsub(/^ +| +$/, "", v); print v; exit }'
}

KVER="$(uname -v 2>/dev/null || echo unknown)"
BUILD_ID="$(sw_vers -buildVersion 2>/dev/null || echo unknown)"
echo "== opd2513-release-check $MODE, build $BUILD_ID"

emit ok kernel "[$KVER]"

BOOTARGS="$(sysctl -n kern.bootargs 2>/dev/null || true)"
if [ -n "$BOOTARGS" ]; then
  emit ok bootargs "$BOOTARGS"
else
  emit FAIL bootargs "unavailable"
fi

PMSET_OUT="$(pmset -g 2>/dev/null | awk '/displaysleep|sleep |lowpowermode/ { printf "%s=%s ", $1, $2 }' || true)"
emit note pmset "[${PMSET_OUT:-unavailable}]"

BATT_DUMP="$(ioreg -r -c AppleSmartBattery -w0 2>/dev/null || true)"
if [ -n "$BATT_DUMP" ]; then
  SOC="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg CurrentCapacity)"
  TEMP="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg Temperature)"
  AMP="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg InstantAmperage)"
  VOLT="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg Voltage)"
  PERF="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg PerfMode)"
  THUNLOCK="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg ThermalUnlock)"
  emit ok battery "[soc=${SOC:-?} volt=${VOLT:-?}mV amp=${AMP:-?}mA temp=${TEMP:-?}cC perf=${PERF:-?} unlock=${THUNLOCK:-?}]"

  CM="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg CpuMMHz)"
  CP="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg CpuPMHz)"
  CTM="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg CpuMTempDeciC)"
  CTP="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg CpuPTempDeciC)"
  emit ok cpu "[d0=${CM:-?}MHz/${CTM:-?}dC d1=${CP:-?}MHz/${CTP:-?}dC]"

  GM="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg GpuMHz)"
  GCAP="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg GpuCapMHz)"
  GBUSY="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg GpuBusyPct)"
  GBW="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg GpuBwLevel)"
  GT="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg GpuTempDeciC)"
  GHZ="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg GpuPanelHz)"
  emit ok gpu "[${GM:-?}/${GCAP:-?}MHz busy=${GBUSY:-?}% bw=${GBW:-?} temp=${GT:-?}dC hz=${GHZ:-?}]"

  VR="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg VpuReady)"
  VF="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg VpuFrames)"
  VE="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg VpuErrors)"
  if [ "${VE:-0}" != "0" ]; then
    emit FAIL video "ready=${VR:-?} [frames=${VF:-?} errs=${VE:-?}]"
  else
    emit note video "ready=${VR:-?} [frames=${VF:-?} errs=${VE:-0}]"
  fi
  PT="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg PsciIdleTotal)"
  PF="$(printf '%s\n' "$BATT_DUMP" | kv_from_ioreg PsciIdleFails)"
  emit note cpuidle "[entries=${PT:-0} fails=${PF:-0}]"
else
  emit FAIL battery "AppleSmartBattery missing"
fi

CPUIDLE_SYSCTL="$(sysctl -n machdep.iceland_cpuidle_mode 2>/dev/null || echo absent)"
emit note cpuidle_mode "mode=$CPUIDLE_SYSCTL"

WIFI_STATE="$(ifconfig en0 2>/dev/null | awk '/status:/ { print $2; exit }' || true)"
if [ "$WIFI_STATE" = "active" ]; then
  emit ok wifi "en0=$WIFI_STATE"
else
  emit note wifi "en0=${WIFI_STATE:-missing}"
fi

ICC="$(ioreg -r -c NativeLegacyDisplay -w0 2>/dev/null | kv_from_ioreg IOMFBSupportsICC || true)"
if [ "$ICC" = "No" ]; then
  emit ok display "IOMFBSupportsICC=No"
else
  emit note display "IOMFBSupportsICC=${ICC:-unknown}"
fi

WS_ERR="$(log show --last 2m --style compact --predicate 'process == "WindowServer" && eventMessage CONTAINS "0xE00002C7"' 2>/dev/null | grep -c '0xE00002C7' || true)"
if [ "${WS_ERR:-0}" -gt 0 ]; then
  emit FAIL windowserver "[0xE00002C7=${WS_ERR}]"
else
  emit ok windowserver "[0xE00002C7=0]"
fi

if pgrep -f 'OpdTouchKeyboard' >/dev/null 2>&1 && pgrep -f 'PadMonitor' >/dev/null 2>&1; then
  emit ok userland "OpdTouchKeyboard+PadMonitor running"
else
  emit note userland "check OpdTouchKeyboard/PadMonitor manually"
fi

if [ -e /dev/iceland_bootb ]; then
  emit ok slot "/dev/iceland_bootb present (Android Slot _a target)"
else
  emit note slot "/dev/iceland_bootb absent"
fi

echo "== done: $OK ok, $FAIL FAIL, $NOTE note"
