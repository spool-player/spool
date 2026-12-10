#!/usr/bin/env bash
set -euo pipefail

usage() {
  echo "usage: $0 <readelf> <objdump> <--thumb|--thumb-archive|--stripped> <path>..." >&2
  echo "       $0 <readelf> <objdump> --debuggable --debug-dir <dir> <path>..." >&2
  exit 2
}
(( $# >= 4 )) || usage

READELF_BIN="$1"
OBJDUMP_BIN="$2"
MODE="$3"
shift 3

[[ "$MODE" == "--thumb" || "$MODE" == "--thumb-archive" || "$MODE" == "--stripped" \
  || "$MODE" == "--debuggable" ]] || {
  echo "error: unknown ARM audit mode: $MODE" >&2
  exit 2
}
DEBUG_DIR=""
if [[ "$MODE" == "--debuggable" ]]; then
  (( $# >= 3 )) && [[ "$1" == "--debug-dir" && -n "$2" ]] || usage
  DEBUG_DIR="$2"
  shift 2
fi

for elf in "$@"; do
  [[ -f "$elf" ]] || {
    echo "error: ARM audit input is missing: $elf" >&2
    exit 1
  }

  if [[ "$MODE" == "--thumb-archive" ]]; then
    attributes="$("$READELF_BIN" -A "$elf")"
    [[ "$attributes" == *"Tag_THUMB_ISA_use: Thumb-2"* ]] || {
      echo "error: archive does not advertise Thumb-2 code: $elf" >&2
      exit 1
    }
    thumb_address="$("$READELF_BIN" -Ws "$elf" \
      | awk '$4 == "FUNC" && $2 ~ /[13579bBdDfF]$/ && !found { print $2; found = 1 }')"
    [[ -n "$thumb_address" ]] || {
      echo "error: archive has no Thumb function marker: $elf" >&2
      exit 1
    }
    if ! "$OBJDUMP_BIN" -d -M force-thumb "$elf" \
      | grep -E '^[[:space:]]*[0-9a-f]+:[[:space:]]+[0-9a-f]{4}([[:space:]]|$)' >/dev/null; then
      echo "error: no Thumb instruction sample found in archive: $elf" >&2
      exit 1
    fi
    continue
  fi

  header="$("$READELF_BIN" -h "$elf")"
  [[ "$header" == *"Class:"*"ELF32"* && "$header" == *"Machine:"*"ARM"* ]] || {
    echo "error: expected a 32-bit ARM ELF: $elf" >&2
    exit 1
  }

  # A shipped ELF a TV core can be read against: a build-id naming its split
  # debug file, and unwind index entries beyond the one crt0 contributes.
  if [[ "$MODE" == "--debuggable" ]]; then
    build_id="$("$READELF_BIN" -n "$elf" | awk '/Build ID:/ { print $3; exit }')"
    [[ -n "$build_id" ]] || {
      echo "error: ELF has no build-id, so a core cannot be matched to its symbols: $elf" >&2
      exit 1
    }
    [[ -s "$DEBUG_DIR/.build-id/${build_id:0:2}/${build_id:2}.debug" ]] || {
      echo "error: no split debug file for build-id $build_id: $elf" >&2
      exit 1
    }
    exidx_size="$("$READELF_BIN" -SW "$elf" \
      | sed -n 's/.*\.ARM\.exidx *ARM_EXIDX *[0-9a-f]* [0-9a-f]* \([0-9a-f]*\) .*/\1/p')"
    (( 16#${exidx_size:-0} > 8 )) || {
      echo "error: ELF has no ARM unwind tables (.ARM.exidx is ${exidx_size:-missing}): $elf" >&2
      exit 1
    }
    continue
  fi

  if [[ "$MODE" == "--stripped" ]]; then
    sections="$("$READELF_BIN" -S "$elf")"
    [[ "$sections" != *".debug_"* && "$sections" != *".symtab"* ]] || {
      echo "error: staged release ELF still contains debug or static symbol sections: $elf" >&2
      exit 1
    }
    continue
  fi

  attributes="$("$READELF_BIN" -A "$elf")"
  [[ "$attributes" == *"Tag_THUMB_ISA_use: Thumb-2"* ]] || {
    echo "error: ELF does not advertise Thumb-2 code: $elf" >&2
    exit 1
  }

  thumb_address="$("$READELF_BIN" -Ws "$elf" \
    | awk '$4 == "FUNC" && $2 ~ /[13579bBdDfF]$/ && !found { print $2; found = 1 }')"
  if [[ -z "$thumb_address" ]]; then
    entry_address="$(awk '/Entry point address:/ { print $4 }' <<<"$header")"
    if [[ "$entry_address" =~ [13579bBdDfF]$ ]]; then
      thumb_address="${entry_address#0x}"
    fi
  fi
  [[ -n "$thumb_address" ]] || {
    echo "error: ELF has no Thumb function marker to sample: $elf" >&2
    exit 1
  }

  thumb_start=$((16#$thumb_address & ~1))
  thumb_stop=$((thumb_start + 8))
  disassembly="$("$OBJDUMP_BIN" -d -M force-thumb \
    --start-address="$thumb_start" --stop-address="$thumb_stop" "$elf")"
  [[ "$disassembly" =~ [[:space:]][0-9a-f]{4}[[:space:]] ]] || {
    echo "error: no Thumb instruction sample found at 0x$thumb_address in $elf" >&2
    exit 1
  }
done

echo "ARM $MODE audit passed: ${#@} ELFs"
