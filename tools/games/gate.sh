#!/usr/bin/env bash
# tools/games/gate.sh — HobbyOS Steam-games per-game gate (F3, frozen CLI).
#
# Usage:
#   bash tools/games/gate.sh --appid <id> \
#       --phase install|launch|play|save \
#       --evidence <dir> [--vm 214] [--clone <dir>] [options]
#
# Frozen options: --appid, --phase, --evidence, --vm, --clone.
# Optional harness options (passed to run_game.py):
#   --nas <path>            NAS Steam library root (default /mnt/fast/games)
#   --inventory <path>      inventory JSON (default evidence/games/inventory.json)
#   --direct <cmd>          direct launch command (also selects method=direct)
#   --method steam|steam-ui|direct
#   --play-seconds <n>      default 300; PASS requires >= 300 (shorter = smoke only)
#   --launch-timeout <s>    default 180
#   --input-script <file>   JSON list of play input actions
#   --save-path <path>      extra guest save path for the save locator (':' separated)
#   --reboot-timeout <s>    default 300
#   --skip-install-check    launch without requiring install phase PASS
#   --replace / --force     install_game options (replace mismatched target / override checks)
#   --timeout <s>           install timeout (default 7200)
#   --port <n>              stage_server port (0 = ephemeral)
#   --ws-ip <ip>            workstation IP as seen by the guest (default autodetect)
#   --c2-host <host>        Proxmox host SSH target (default root@c2.localdomain)
#   --guest-url <url>       guest diag base URL (default http://192.168.0.160:9999)
#
# Exit status: 0 only when the requested phase itself produced real evidence
# that passed; 1 on phase failure; 2 on usage error.  Every invocation is
# recorded in <evidence>/commands.log; the verifier is run_game.py, which
# writes/updates verdict.json and the F2 evidence bundle.
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

APPID=""
PHASE=""
EVIDENCE=""
VM="214"
CLONE=""
NAS=""
INVENTORY=""
PASSTHRU=()

usage() {
  sed -n '2,30p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

need_val() {
  if [ "$#" -lt 2 ] || [ -z "${2:-}" ]; then
    echo "gate.sh: option $1 requires a value" >&2
    usage >&2
    exit 2
  fi
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --appid) need_val "$@"; APPID="$2"; shift 2 ;;
    --phase) need_val "$@"; PHASE="$2"; shift 2 ;;
    --evidence) need_val "$@"; EVIDENCE="$2"; shift 2 ;;
    --vm) need_val "$@"; VM="$2"; shift 2 ;;
    --clone) need_val "$@"; CLONE="$2"; shift 2 ;;
    --nas) need_val "$@"; NAS="$2"; shift 2 ;;
    --inventory) need_val "$@"; INVENTORY="$2"; shift 2 ;;
    --direct) need_val "$@"; PASSTHRU+=("$1" "$2"); shift 2 ;;
    --method) need_val "$@"; PASSTHRU+=("$1" "$2"); shift 2 ;;
    --play-seconds) need_val "$@"; PASSTHRU+=("$1" "$2"); shift 2 ;;
    --launch-timeout) need_val "$@"; PASSTHRU+=("$1" "$2"); shift 2 ;;
    --input-script) need_val "$@"; PASSTHRU+=("$1" "$2"); shift 2 ;;
    --save-path) need_val "$@"; PASSTHRU+=("$1" "$2"); shift 2 ;;
    --reboot-timeout) need_val "$@"; PASSTHRU+=("$1" "$2"); shift 2 ;;
    --timeout) need_val "$@"; PASSTHRU+=("$1" "$2"); shift 2 ;;
    --port) need_val "$@"; PASSTHRU+=("$1" "$2"); shift 2 ;;
    --ws-ip) need_val "$@"; PASSTHRU+=("$1" "$2"); shift 2 ;;
    --c2-host) need_val "$@"; PASSTHRU+=("$1" "$2"); shift 2 ;;
    --guest-url) need_val "$@"; PASSTHRU+=("$1" "$2"); shift 2 ;;
    --skip-install-check|--replace|--force) PASSTHRU+=("$1"); shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "gate.sh: unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done

if [ -z "$APPID" ] || ! [[ "$APPID" =~ ^[0-9]+$ ]]; then
  echo "gate.sh: --appid <numeric appid> is required" >&2; exit 2
fi
case "$PHASE" in
  install|launch|play|save) ;;
  *) echo "gate.sh: --phase must be install|launch|play|save (got '${PHASE}')" >&2; exit 2 ;;
esac
if [ -z "$EVIDENCE" ]; then
  echo "gate.sh: --evidence <dir> is required" >&2; exit 2
fi
if [ -n "$CLONE" ] && [ ! -d "$CLONE" ]; then
  echo "gate.sh: --clone directory not found: $CLONE" >&2; exit 2
fi

mkdir -p "$EVIDENCE" || { echo "gate.sh: cannot create evidence dir $EVIDENCE" >&2; exit 2; }
EVIDENCE="$(cd "$EVIDENCE" && pwd)"
COMMANDS_LOG="$EVIDENCE/commands.log"
[ -f "$COMMANDS_LOG" ] || : > "$COMMANDS_LOG"

START_TS="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
START_EPOCH="$(date +%s)"
GIT_REV="$(git -C "$REPO_ROOT" rev-parse HEAD 2>/dev/null || echo unknown)"

CMD=(python3 "$SCRIPT_DIR/run_game.py" "phase-$PHASE" --appid "$APPID" --evidence "$EVIDENCE" --vm "$VM")
[ -n "$CLONE" ] && CMD+=(--clone "$CLONE")
if [ -n "$NAS" ]; then CMD+=(--nas "$NAS"); fi
if [ -n "$INVENTORY" ]; then CMD+=(--inventory "$INVENTORY"); fi
if [ "${#PASSTHRU[@]}" -gt 0 ]; then CMD+=("${PASSTHRU[@]}"); fi

QUOTED_CMD="$(printf '%q ' "${CMD[@]}")"
{
  printf '[%s] phase=%s appid=%s vm=%s clone=%s git_rev=%s start\n' \
    "$START_TS" "$PHASE" "$APPID" "$VM" "${CLONE:--}" "$GIT_REV"
  printf '[%s] cwd=%s user=%s host=%s env={PYTHONUNBUFFERED:1,HOME:%s} cmd=%s\n' \
    "$START_TS" "$REPO_ROOT" "${USER:-?}" "$(hostname 2>/dev/null || echo ?)" "${HOME:-}" \
    "bash tools/games/gate.sh --appid $APPID --phase $PHASE --evidence $EVIDENCE --vm $VM"
  printf '[%s] exec=%s\n' "$START_TS" "$QUOTED_CMD"
} >> "$COMMANDS_LOG"

export PYTHONUNBUFFERED=1
"${CMD[@]}"
RC=$?
END_EPOCH="$(date +%s)"
END_TS="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
DUR=$((END_EPOCH - START_EPOCH))
printf '[%s] phase=%s appid=%s end rc=%d dur=%ss\n' "$END_TS" "$PHASE" "$APPID" "$RC" "$DUR" >> "$COMMANDS_LOG"
exit "$RC"
