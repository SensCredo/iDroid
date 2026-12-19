#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Root-free ADB performance probe for iDroid on physical Android devices (e.g. vivo X300 Pro /
# Dimensity 9500 / Mali-G1 Ultra MC12 / OriginOS 6). Collects CPU topology & ISA features,
# display refresh & SurfaceFlinger HWC composition state, ADPF PerformanceHint sessions,
# live thread placement/nice/affinity for dev.idroid.panel + libgpuhost.so + iOS processes,
# and perf summaries from gpu-host.log and ikernel.log.
#
# Usage:
#   scripts/perf-device-probe.sh [output_file]
#   ANDROID_SERIAL=<serial> scripts/perf-device-probe.sh
set -eu

PKG=dev.idroid.panel
ADB="adb"
if [ -n "${ANDROID_SERIAL:-}" ]; then
  ADB="adb -s $ANDROID_SERIAL"
fi

run_probe() {
  echo "=== DEVICE & KERNEL ==="
  $ADB shell '
    for p in ro.product.manufacturer ro.product.model ro.product.device ro.soc.manufacturer \
             ro.soc.model ro.board.platform ro.build.version.release ro.build.version.sdk \
             ro.build.fingerprint ro.hardware.vulkan ro.hardware.egl; do
      printf "%s=%s\n" "$p" "$(getprop "$p")"
    done
    uname -a
  ' | tr -d '\r'

  echo ""
  echo "=== CPU TOPOLOGY, CPUFREQ & ISA FEATURES ==="
  $ADB shell '
    echo "online: $(cat /sys/devices/system/cpu/online 2>/dev/null)"
    echo "possible: $(cat /sys/devices/system/cpu/possible 2>/dev/null)"
    for pol in /sys/devices/system/cpu/cpufreq/policy*; do
      [ -d "$pol" ] || continue
      name=${pol##*/}
      rel=$(cat "$pol/related_cpus" 2>/dev/null || echo "-")
      aff=$(cat "$pol/affected_cpus" 2>/dev/null || echo "-")
      ci=$(cat "$pol/cpuinfo_max_freq" 2>/dev/null || echo "unreadable")
      sc=$(cat "$pol/scaling_max_freq" 2>/dev/null || echo "unreadable")
      cur=$(cat "$pol/scaling_cur_freq" 2>/dev/null || echo "unreadable")
      gov=$(cat "$pol/scaling_governor" 2>/dev/null || echo "unreadable")
      printf "%s: related=[%s] affected=[%s] cpuinfo_max=%s scaling_max=%s cur=%s gov=%s\n" \
        "$name" "$rel" "$aff" "$ci" "$sc" "$cur" "$gov"
    done
    echo "cpuinfo Features:"
    grep -E "^(Features|CPU implementer|CPU part)" /proc/cpuinfo 2>/dev/null | head -n 6
  ' | tr -d '\r'

  echo ""
  echo "=== DISPLAY REFRESH & SURFACEFLINGER HWC ==="
  $ADB shell '
    for k in peak_refresh_rate min_refresh_rate vivo_screen_refresh_rate_mode; do
      printf "settings.system.%s=%s\n" "$k" "$(settings get system "$k" 2>/dev/null || echo n/a)"
    done
    echo "--- dumpsys display (modes & refresh) ---"
    dumpsys display 2>/dev/null | grep -E "mActiveMode|mSupportedModes|mRefreshRate|DisplayModeRecord|renderFrameRate|VoteSummary|mIgnorePreferredRefreshRate|frameRateCategoryRate|mModeSwitchingType|mOverrideDisplayInfo" | head -n 45
    echo "--- dumpsys SurfaceFlinger (iDroid panel & composition) ---"
    dumpsys SurfaceFlinger 2>/dev/null | grep -E "iDroid panel|Refresh rate|refresh-rate|HWC layers|DEVICE|CLIENT" | head -n 40
  ' | tr -d '\r'

  echo ""
  echo "=== ADPF PERFORMANCE HINT HAL ==="
  $ADB shell '
    dumpsys performance_hint 2>/dev/null | head -n 80
  ' | tr -d '\r'

  echo ""
  echo "=== LIVE IDROID PROCESSES & THREAD PLACEMENT (run-as) ==="
  $ADB shell "run-as $PKG sh -c '
    u=\$(id -u)
    for p in \$(ps -o pid= -u \$u); do
      exe=\$(readlink /proc/\$p/exe 2>/dev/null || true)
      cmd=\$({ tr \"\\0\" \" \" < /proc/\$p/cmdline; } 2>/dev/null | head -c 120) || cmd=\"\"
      case \"\$exe \$cmd\" in
        *dev.idroid.panel*|*libgpuhost.so*|*libidroidrelay.so*|*libikernel.so*|*backboardd*|*SpringBoard*)
          echo \"PID \$p exe=\$exe cmd=\$cmd\"
          for t in /proc/\$p/task/*; do
            tid=\${t##*/}
            comm=\$(cat \"\$t/comm\" 2>/dev/null || echo \"?\")
            st=\$(grep -E \"^(Cpus_allowed_list|voluntary_ctxt_switches):\" \"\$t/status\" 2>/dev/null | tr \"\\n\" \" \")
            stat=\$(cat \"\$t/stat\" 2>/dev/null || true)
            # Extract nice (field 19) and last processor (field 39) after closing paren of comm
            rest=\${stat#*\") \"}
            set -- \$rest
            nice=\${17:-?}
            psr=\${37:-?}
            printf \"  tid=%-6s comm=%-16s nice=%-4s psr=%-2s %s\n\" \"\$tid\" \"\$comm\" \"\$nice\" \"\$psr\" \"\$st\"
          done
          ;;
      esac
    done
  '" 2>&1 | tr -d '\r' || true

  echo ""
  echo "=== LOG SUMMARIES (gpu-host.log & ikernel.log) ==="
  $ADB shell "run-as $PKG sh -c '
    D=/data/user/0/$PKG/files
    if [ -f \"\$D/gpu-host.log\" ]; then
      echo \"--- app gpu-host.log (first 25 + perf lines) ---\"
      head -n 25 \"\$D/gpu-host.log\"
      echo \"--- app gpu-host.log (placement / hint / display / bugs / spins) ---\"
      grep -E -a \"the CPU placement:|the frame hint:|the display:|driver_bugs|wait_any_spins|reportActualWorkDuration2|Mali|Vulkan\" \"\$D/gpu-host.log\" | tail -n 50
    fi
    if [ -f \"\$D/ikernel.log\" ]; then
      echo \"--- app ikernel.log (ISA / PACGA / QoS / frame pace) ---\"
      grep -E -a \"software ARM64|pacga:|QoS niceness|frame pace|display:\" \"\$D/ikernel.log\" | tail -n 50
    fi
  '" 2>&1 | tr -d '\r' || true

  $ADB shell '
    S=/data/local/tmp/idroid
    if [ -f "$S/gpu-host.log" ]; then
      echo "--- shell gpu-host.log (perf lines) ---"
      grep -E -a "the CPU placement:|the frame hint:|the display:|driver_bugs|wait_any_spins|reportActualWorkDuration2|Mali|Vulkan" "$S/gpu-host.log" | tail -n 30
    fi
    if [ -f "$S/ikernel.log" ]; then
      echo "--- shell ikernel.log (ISA / PACGA / QoS) ---"
      grep -E -a "software ARM64|pacga:|QoS niceness" "$S/ikernel.log" | tail -n 30
    fi
  ' 2>&1 | tr -d '\r' || true
}

if [ $# -ge 1 ]; then
  run_probe | tee "$1"
else
  run_probe
fi
