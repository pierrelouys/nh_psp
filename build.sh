#!/usr/bin/env bash
# NHPSP build script (plain make; the Media Engine core's CMake build is run by the Makefile).
#
#   bash build.sh            build EBOOT.PBP only                                  -> EBOOT.PBP
#   bash build.sh release    build EBOOT.PBP with logging off by default and package NH_PSP_YYYYMMDD/
#   bash build.sh all        build with logging on by default, package the release folder, then link the
#                         PSPLink PRX (same objects, link step only), stage NH_PSP_PSPLINK_YYYYMMDD/
#                         and run it through PSPLink
#   bash build.sh psplink    build and stage NH_PSP_PSPLINK_YYYYMMDD/ without launching
#   bash build.sh clean      remove build output, the release folder and the PSPLink folder
#
# The release folder is flat: EBOOT.PBP, README.md, LICENSE, THIRD_PARTY_NOTICES.md.
# The PRX is for PSPLink only; it is staged in NH_PSP_PSPLINK_YYYYMMDD/ and never goes in the release.
# The app has no data folder to ship or copy: the CA bundle and font are compiled in, and kcall.prx is
# embedded in the EBOOT. Debug aid: file logging, on by default except in release (NH_LOG_DEFAULT=0).
set -euo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"
WHAT="${1:-psp}"
JOBS="$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 1)"
PROJECT="NH_PSP"
MAXLEN=31
STAMP="$(date +%Y%m%d)"
# Both folder names end in _YYYYMMDD and are never longer than MAXLEN; the project part is cut to fit.
NAME="${PROJECT:0:$((MAXLEN - 1 - ${#STAMP}))}_${STAMP}"
PL_SUFFIX="_PSPLINK_${STAMP}"
PL_NAME="${PROJECT:0:$((MAXLEN - ${#PL_SUFFIX}))}${PL_SUFFIX}"
RELEASE="$ROOT/$NAME"
PSPLINK_DIR="$ROOT/$PL_NAME"

say() { printf '\033[1;34m[build]\033[0m %s\n' "$*"; }
die() { printf '\033[1;31m[error]\033[0m %s\n' "$*" >&2; exit 1; }

[[ ${#NAME} -le $MAXLEN && ${#PL_NAME} -le $MAXLEN ]] || die "folder name '$NAME' or '$PL_NAME' is longer than $MAXLEN characters"

find_pspdev() {
  if [[ -z "${PSPDEV:-}" ]]; then
    local c
    for c in "${HOME:-}/pspdev" "/usr/local/pspdev" "/opt/pspdev"; do
      [[ -x "$c/bin/psp-gcc" ]] && { PSPDEV="$c"; break; }
    done
  fi
  [[ -n "${PSPDEV:-}" && -d "$PSPDEV" ]] || die "PSPDEV not found. Set it to your pspdev install."
  export PSPDEV PATH="$PSPDEV/bin:$PATH"
  for t in make psp-gcc psp-config psp-prxgen psp-fixup-imports cmake xxd; do
    command -v "$t" >/dev/null 2>&1 || die "$t not found (needed by the Makefile and the Media Engine core build)"
  done
  if [[ ! -s "$ROOT/third_party/tiny_webp.h" ]]; then
    command -v curl >/dev/null 2>&1 || die "third_party/tiny_webp.h is missing and curl is not installed to fetch it"
  fi
}

# Only src/settings.o depends on the logging default; rebuild it when the value changes.
set_log_default() {
  local f="$ROOT/.nh_log_default"
  if [[ "$(cat "$f" 2>/dev/null || true)" != "$1" ]]; then
    rm -f "$ROOT/src/settings.o"
    printf '%s' "$1" > "$f"
  fi
}

# build_eboot <log default: 1|0>
build_eboot() {
  find_pspdev
  set_log_default "$1"
  make NPROC="$JOBS" NH_LOG_DEFAULT="$1"
  [[ -s "$ROOT/EBOOT.PBP" ]] || die "EBOOT.PBP was not produced"
}

# PSPLink PRX: the objects from build_eboot are reused; only the final link differs.
build_psplink() {
  make NPROC="$JOBS" NH_LOG_DEFAULT="$1" PSPLINK=1
  [[ -s "$ROOT/nhpsp-psplink.prx" ]] || die "nhpsp-psplink.prx was not produced"
  rm -rf "$ROOT"/NH_PSP_PSPLINK_[0-9]*
  mkdir -p "$PSPLINK_DIR"
  cp -f "$ROOT/nhpsp-psplink.prx" "$PSPLINK_DIR/nhpsp.prx"
  [[ -s "$ROOT/nhpsp-psplink.elf" ]] && cp -f "$ROOT/nhpsp-psplink.elf" "$PSPLINK_DIR/nhpsp.elf"
  say "PSPLink folder: $PSPLINK_DIR"
}

package_release() {
  rm -rf "$ROOT"/NH_PSP_[0-9]*
  mkdir -p "$RELEASE"
  cp -f "$ROOT/EBOOT.PBP" "$RELEASE/"
  cp -f "$ROOT/tools/release/README.md" "$RELEASE/README.md"
  cp -f "$ROOT/tools/release/THIRD_PARTY_NOTICES.md" "$RELEASE/"
  cp -f "$ROOT/LICENSE" "$RELEASE/"
  say "Release: $RELEASE"
}

case "$WHAT" in
  psp)     build_eboot 1 ;;
  release) build_eboot 0; package_release ;;
  all)     build_eboot 1; package_release; build_psplink 1; NH_SKIP_BUILD=1 "$ROOT/tools/psplink/run.sh" ;;
  psplink) find_pspdev; set_log_default 1; build_psplink 1; NH_SKIP_BUILD=1 "$ROOT/tools/psplink/run.sh" --build-only ;;
  clean)   find_pspdev; make clean || true
           rm -rf "$ROOT"/NH_PSP_[0-9]* "$ROOT"/NH_PSP_PSPLINK_[0-9]* "$ROOT/.nh_log_default" ;;
  *)       echo "usage: $0 [psp|release|all|psplink|clean]" >&2; exit 2 ;;
esac
