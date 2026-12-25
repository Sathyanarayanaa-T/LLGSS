#!/usr/bin/env bash
# Manage LAN-scoped, comment-tagged ufw rules for LLGSS without granting the
# daemon binary root privileges.
#
# Usage:
#   llgss-firewall.sh up     [--subnet CIDR] [--http-port PORT] [--https-port PORT] [--udp-range BEGIN:END] [--comment TAG] [--dry-run]
#   llgss-firewall.sh down   [--comment TAG] [--dry-run]
#   llgss-firewall.sh status [--comment TAG] [--dry-run]
set -euo pipefail

HTTP_PORT=8080
HTTPS_PORT=8443
UDP_RANGE="50000:50031"
SUBNET=""
COMMENT="LLGSS-MANAGED"
DRY_RUN=0
ACTION=""

usage() {
    cat <<'EOF'
Usage: llgss-firewall.sh <up|down|status> [options]

Actions:
  up       Add LAN-scoped ufw allow rules tagged with the comment marker.
  down     Remove ONLY ufw rules tagged with the comment marker (never touches user rules).
  status   Show active ufw rules tagged with the comment marker.

Options:
  --subnet CIDR         RFC1918 IPv4 CIDR (e.g. 192.168.1.0/24). Auto-detected from
                        default route if omitted during 'up'.
  --http-port PORT      TCP HTTP signaling port (default: 8080).
  --https-port PORT     TCP HTTPS/WSS signaling port (default: 8443).
  --udp-range BEG:END   WebRTC UDP port range (default: 50000:50031).
  --comment TAG         Rule tag comment (default: LLGSS-MANAGED).
  --dry-run             Validate inputs and print ufw commands without executing them.
  -h, --help            Show this help message.
EOF
}

die() {
    echo "llgss-firewall: error: $*" >&2
    exit 1
}

validate_port() {
    local name="$1"
    local val="$2"
    [[ "${val}" =~ ^[0-9]+$ ]] || die "${name} must be an integer port (got '${val}')"
    [[ "${val}" != 0* ]] || die "${name} must not have leading zeros (got '${val}')"
    (( val >= 1 && val <= 65535 )) || die "${name} must be in 1..65535 (got '${val}')"
}

validate_udp_range() {
    local range="$1"
    [[ "${range}" =~ ^([0-9]+):([0-9]+)$ ]] || die "udp-range must be BEGIN:END (got '${range}')"
    local begin="${BASH_REMATCH[1]}"
    local end="${BASH_REMATCH[2]}"
    validate_port "udp-range begin" "${begin}"
    validate_port "udp-range end" "${end}"
    (( begin <= end )) || die "udp-range begin (${begin}) must be <= end (${end})"
    UDP_BEGIN="${begin}"
    UDP_END="${end}"
}

validate_comment() {
    local tag="$1"
    [[ "${tag}" =~ ^[A-Za-z0-9._-]+$ ]] || die "comment tag must match [A-Za-z0-9._-]+ (got '${tag}')"
}

in_rfc1918_block() {
    local ip="$1"
    local block="$2"
    case "${block}" in
        10)  (( (ip & 0xFF000000) == 0x0A000000 )) ;;
        172) (( (ip & 0xFFF00000) == 0xAC100000 )) ;;
        192) (( (ip & 0xFFFF0000) == 0xC0A80000 )) ;;
        *)   return 1 ;;
    esac
}

validate_rfc1918_cidr() {
    local cidr="$1"
    if [[ "${cidr}" == "0.0.0.0/0" || "${cidr}" == "::/0" || "${cidr}" == "any" ]]; then
        die "refusing wildcard subnet '${cidr}'; only RFC1918 LAN CIDRs are allowed"
    fi
    if [[ ! "${cidr}" =~ ^([0-9]{1,3})\.([0-9]{1,3})\.([0-9]{1,3})\.([0-9]{1,3})/([0-9]{1,2})$ ]]; then
        die "invalid IPv4 CIDR '${cidr}'"
    fi

    local o0="${BASH_REMATCH[1]}"
    local o1="${BASH_REMATCH[2]}"
    local o2="${BASH_REMATCH[3]}"
    local o3="${BASH_REMATCH[4]}"
    local prefix="${BASH_REMATCH[5]}"

    local oct
    for oct in "${o0}" "${o1}" "${o2}" "${o3}"; do
        if [[ ${#oct} -gt 1 && "${oct}" == 0* ]]; then
            die "invalid leading zero in CIDR '${cidr}'"
        fi
        (( oct >= 0 && oct <= 255 )) || die "octet out of range in CIDR '${cidr}'"
    done

    if [[ ${#prefix} -gt 1 && "${prefix}" == 0* ]]; then
        die "invalid leading zero in prefix length '${cidr}'"
    fi
    (( prefix >= 8 && prefix <= 32 )) || die "refusing prefix /${prefix} in '${cidr}'; must be /8../32 within RFC1918"

    local ip=$(( (10#${o0} << 24) | (10#${o1} << 16) | (10#${o2} << 8) | 10#${o3} ))
    local mask=0xFFFFFFFF
    if (( prefix < 32 )); then
        mask=$(( (0xFFFFFFFF << (32 - prefix)) & 0xFFFFFFFF ))
    fi

    if (( (ip & mask) != ip )); then
        die "CIDR '${cidr}' has non-canonical host bits set"
    fi

    local last_ip=$(( ip | (~mask & 0xFFFFFFFF) ))
    if (in_rfc1918_block "${ip}" 10 && in_rfc1918_block "${last_ip}" 10) ||
       (in_rfc1918_block "${ip}" 172 && in_rfc1918_block "${last_ip}" 172) ||
       (in_rfc1918_block "${ip}" 192 && in_rfc1918_block "${last_ip}" 192); then
        return 0
    fi

    die "subnet '${cidr}' is not strictly within an RFC1918 private LAN range (10.0.0.0/8, 172.16.0.0/12, 192.168.0.0/16)"
}

detect_lan_subnet() {
    command -v ip >/dev/null 2>&1 || die "'ip' command not found; pass --subnet explicitly"
    local iface
    iface="$(ip -4 route show default | awk '/^default / { for (i=1; i<=NF; ++i) if ($i=="dev") { print $(i+1); exit } }')"
    [[ -n "${iface}" ]] || die "could not determine default route interface; pass --subnet explicitly"

    local detected
    detected="$(ip -4 route show dev "${iface}" proto kernel scope link | awk 'NR==1 { print $1 }')"
    [[ -n "${detected}" ]] || die "could not determine LAN CIDR on interface '${iface}'; pass --subnet explicitly"

    echo "${detected}"
}

run_cmd() {
    if (( DRY_RUN )); then
        printf '[dry-run]'
        local arg
        for arg in "$@"; do
            printf ' %s' "${arg}"
        done
        printf '\n'
    else
        "$@"
    fi
}

require_root_and_ufw() {
    if (( DRY_RUN )); then
        return 0
    fi
    command -v ufw >/dev/null 2>&1 || die "'ufw' command not found"
    if (( EUID != 0 )); then
        die "live ufw operation requires root privileges (run via sudo or systemd ExecStartPre=+)"
    fi
}

extract_tagged_rule_numbers_desc() {
    local status_output="$1"
    local tag="$2"
    # Match exact comment token `# <tag>` at end of line or followed by whitespace.
    printf '%s\n' "${status_output}" | awk -v tag="${tag}" '
        /^\[[ ]*[0-9]+\]/ {
            idx = index($0, "# " tag)
            if (idx > 0) {
                after = substr($0, idx + length("# " tag), 1)
                if (after == "" || after == " " || after == "\t") {
                    line = $0
                    sub(/^\[[ ]*/, "", line)
                    sub(/\].*$/, "", line)
                    print line + 0
                }
            }
        }
    ' | sort -rn
}

cmd_up() {
    validate_port "http-port" "${HTTP_PORT}"
    validate_port "https-port" "${HTTPS_PORT}"
    (( HTTP_PORT != HTTPS_PORT )) || die "http-port and https-port must differ (${HTTP_PORT})"
    validate_udp_range "${UDP_RANGE}"
    validate_comment "${COMMENT}"

    if [[ -z "${SUBNET}" ]]; then
        SUBNET="$(detect_lan_subnet)"
    fi
    validate_rfc1918_cidr "${SUBNET}"
    require_root_and_ufw

    run_cmd ufw allow in proto tcp from "${SUBNET}" to any port "${HTTP_PORT}" comment "${COMMENT}"
    run_cmd ufw allow in proto tcp from "${SUBNET}" to any port "${HTTPS_PORT}" comment "${COMMENT}"
    run_cmd ufw allow in proto udp from "${SUBNET}" to any port "${UDP_BEGIN}:${UDP_END}" comment "${COMMENT}"
}

cmd_down() {
    validate_comment "${COMMENT}"
    require_root_and_ufw

    if (( DRY_RUN )); then
        if [[ -n "${LLGSS_MOCK_UFW_STATUS:-}" ]]; then
            local nums
            nums="$(extract_tagged_rule_numbers_desc "${LLGSS_MOCK_UFW_STATUS}" "${COMMENT}")"
            if [[ -z "${nums}" ]]; then
                echo "[dry-run] no rules tagged '${COMMENT}' to delete"
                return 0
            fi
            local n
            while IFS= read -r n; do
                [[ -n "${n}" ]] || continue
                run_cmd ufw --force delete "${n}"
            done <<< "${nums}"
        else
            echo "[dry-run] ufw status numbered | select exact comment '# ${COMMENT}' | delete in descending order"
            echo "[dry-run] ufw --force delete <rule_num>"
        fi
        return 0
    fi

    local status_output
    status_output="$(ufw status numbered)"
    local nums
    nums="$(extract_tagged_rule_numbers_desc "${status_output}" "${COMMENT}")"
    if [[ -z "${nums}" ]]; then
        return 0
    fi

    local n
    while IFS= read -r n; do
        [[ -n "${n}" ]] || continue
        ufw --force delete "${n}"
    done <<< "${nums}"
}

cmd_status() {
    validate_comment "${COMMENT}"
    require_root_and_ufw

    if (( DRY_RUN )); then
        echo "[dry-run] ufw status numbered (filter comment '# ${COMMENT}')"
        return 0
    fi

    ufw status numbered | awk -v tag="${COMMENT}" '
        /^\[[ ]*[0-9]+\]/ {
            idx = index($0, "# " tag)
            if (idx > 0) {
                after = substr($0, idx + length("# " tag), 1)
                if (after == "" || after == " " || after == "\t") {
                    print
                }
            }
        }
    '
}

if [[ $# -eq 0 ]]; then
    usage >&2
    exit 1
fi

ACTION="$1"
shift

while [[ $# -gt 0 ]]; do
    case "$1" in
        --subnet)
            [[ $# -ge 2 ]] || die "--subnet requires a value"
            SUBNET="$2"
            shift 2
            ;;
        --http-port)
            [[ $# -ge 2 ]] || die "--http-port requires a value"
            HTTP_PORT="$2"
            shift 2
            ;;
        --https-port)
            [[ $# -ge 2 ]] || die "--https-port requires a value"
            HTTPS_PORT="$2"
            shift 2
            ;;
        --udp-range)
            [[ $# -ge 2 ]] || die "--udp-range requires a value"
            UDP_RANGE="$2"
            shift 2
            ;;
        --comment)
            [[ $# -ge 2 ]] || die "--comment requires a value"
            COMMENT="$2"
            shift 2
            ;;
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            die "unknown option '$1'"
            ;;
    esac
done

case "${ACTION}" in
    up)     cmd_up ;;
    down)   cmd_down ;;
    status) cmd_status ;;
    -h|--help) usage ;;
    *)      die "unknown action '${ACTION}' (expected up, down, or status)" ;;
esac
