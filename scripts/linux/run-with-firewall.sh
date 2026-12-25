#!/usr/bin/env bash
# Wrapper that opens LAN-scoped ufw rules before launching LLGSS and reliably
# closes them on EXIT, INT, or TERM. The LLGSS daemon itself stays unprivileged.
#
# Usage:
#   run-with-firewall.sh [firewall options...] -- /path/to/llgss [llgss args...]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
FW_SCRIPT="${SCRIPT_DIR}/llgss-firewall.sh"

FW_ARGS=()
DOWN_ARGS=()
DRY_RUN=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --)
            shift
            break
            ;;
        --comment)
            [[ $# -ge 2 ]] || { echo "run-with-firewall: --comment requires a value" >&2; exit 1; }
            FW_ARGS+=("$1" "$2")
            DOWN_ARGS+=("$1" "$2")
            shift 2
            ;;
        --dry-run)
            DRY_RUN=1
            FW_ARGS+=("$1")
            DOWN_ARGS+=("$1")
            shift
            ;;
        --subnet|--http-port|--https-port|--udp-range)
            [[ $# -ge 2 ]] || { echo "run-with-firewall: $1 requires a value" >&2; exit 1; }
            FW_ARGS+=("$1" "$2")
            shift 2
            ;;
        -h|--help)
            echo "Usage: run-with-firewall.sh [--subnet CIDR] [--http-port P] [--https-port P] [--udp-range B:E] [--comment TAG] [--dry-run] -- <binary> [args...]"
            exit 0
            ;;
        *)
            echo "run-with-firewall: unexpected argument '$1' (separate binary with '--')" >&2
            exit 1
            ;;
    esac
done

if [[ $# -eq 0 ]]; then
    if [[ -x "${SCRIPT_DIR}/../../build/linux-release/llgss" ]]; then
        set -- "${SCRIPT_DIR}/../../build/linux-release/llgss"
    else
        echo "run-with-firewall: missing daemon binary; pass '-- /path/to/llgss'" >&2
        exit 1
    fi
fi

run_fw() {
    if (( DRY_RUN || EUID == 0 )); then
        "${FW_SCRIPT}" "$@"
    else
        sudo "${FW_SCRIPT}" "$@"
    fi
}

CLEANED_UP=0
cleanup() {
    local rc=$?
    if (( CLEANED_UP )); then
        return "${rc}"
    fi
    CLEANED_UP=1
    run_fw down "${DOWN_ARGS[@]}" || true
    return "${rc}"
}
trap cleanup EXIT INT TERM

run_fw up "${FW_ARGS[@]}"

# Run the daemon binary without elevated privileges.
if (( DRY_RUN )); then
    printf '[dry-run] exec %s\n' "$*"
else
    "$@"
fi
