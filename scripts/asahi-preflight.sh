#!/usr/bin/env bash
# Read-only Fedora Asahi / M2 + Vulkan preflight. Does not install or change anything.
set -u
OUT="${1:-asahi-preflight-$(date +%Y%m%d-%H%M%S).txt}"
exec > >(tee "$OUT") 2>&1
section() { printf '\n===== %s =====\n' "$1"; }
run() { printf '\n$'; printf ' %q' "$@"; printf '\n'; "$@" 2>&1 || echo "[exit $?] $*"; }
section "timestamp"; date -Is 2>/dev/null || date
section "OS and kernel"; cat /etc/os-release 2>/dev/null || true; uname -a
section "device tree model"; for f in /proc/device-tree/model /sys/firmware/devicetree/base/model; do if [ -r "$f" ]; then tr -d '\000' < "$f"; echo; fi; done
section "CPU topology"; if command -v lscpu >/dev/null 2>&1; then run lscpu; else grep -E '^(processor|CPU implementer|CPU part|Features)' /proc/cpuinfo | head -80; fi
section "memory"; if command -v free >/dev/null 2>&1; then run free -h; fi; grep -E 'MemTotal|MemAvailable|SwapTotal|SwapFree' /proc/meminfo 2>/dev/null || true
section "display/session"; env | grep -E '^(XDG_SESSION_TYPE|WAYLAND_DISPLAY|DISPLAY|XDG_CURRENT_DESKTOP|DESKTOP_SESSION)=' || true
section "compiler and build tools"; for x in cc gcc clang ld.lld cmake ninja make python3 dotnet spirv-val spirv-dis spirv-cross vulkaninfo vkcube glxinfo; do if command -v "$x" >/dev/null 2>&1; then printf '%s: ' "$x"; "$x" --version 2>&1 | head -2; fi; done
section "Vulkan summary"; if command -v vulkaninfo >/dev/null 2>&1; then run vulkaninfo --summary; else echo "vulkaninfo not found"; fi
section "Vulkan loader and ICD"; ls -l /usr/share/vulkan/icd.d /etc/vulkan/icd.d 2>/dev/null || true; ldconfig -p 2>/dev/null | grep -Ei 'vulkan|asahi' || true
section "Mesa / Asahi RPMs"; if command -v rpm >/dev/null 2>&1; then rpm -qa | grep -Ei 'mesa|vulkan|asahi|firmware' | sort || true; fi
section "GPU devices"; ls -l /dev/dri 2>/dev/null || true; for f in /sys/class/drm/card*/device/uevent; do [ -r "$f" ] && { echo "--- $f"; cat "$f"; }; done
section "power / thermal interfaces (read-only)"; for d in /sys/class/thermal/thermal_zone*; do [ -d "$d" ] || continue; printf '%s ' "$d"; cat "$d/type" 2>/dev/null | tr '\n' ' '; cat "$d/temp" 2>/dev/null || true; done
section "notes"; echo "This is a discovery snapshot, not proof of feature support or performance."; echo "Inspect complete device capabilities in vulkaninfo and test each required feature on the actual device."
echo "Report written to: $OUT"
