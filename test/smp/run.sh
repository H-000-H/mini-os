#!/usr/bin/env bash
# Configure, build, and run the mini-os 4-core Cortex-M7 SMP suite on Renode (nxp-s32k388).
# Usage:
#   ./test/smp/run.sh                      # run all cases
#   ./test/smp/run.sh --list               # list available case names
#   ./test/smp/run.sh case_smp_bringup     # run selected case(s)
#   ./test/smp/run.sh --case a,b           # run comma-separated cases
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BUILD_DIR="${SCRIPT_DIR}/build"
REPL_PATH="${SCRIPT_DIR}/board/renode/s32k388-smp.repl"
RESC_PATH="${SCRIPT_DIR}/board/renode/s32k388-smp.resc"
REGISTRY_CC="${SCRIPT_DIR}/cases/src/case-registry.cc"
TIMEOUT_SEC="${TIMEOUT_SEC:-90}"

if [[ "${1:-}" == "--list" ]]; then
    grep -E '\{"case_[a-z0-9_]+"' "${REGISTRY_CC}" | \
        sed -E 's/^[[:space:]]*\{"([^"]+)",[[:space:]]*"([^"]+)".*/  \1 - \2/'
    exit 0
fi

CASES=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --case|--cases)
            shift
            [[ $# -gt 0 ]] || { echo "ERROR: --case requires an argument" >&2; exit 2; }
            CASES="${CASES:+${CASES},}$1"
            ;;
        --help|-h)
            echo "Usage: $0 [--list] [--case a,b] [case_name ...]"
            exit 0
            ;;
        *)
            CASES="${CASES:+${CASES},}$1"
            ;;
    esac
    shift
done

for tool in cmake arm-none-eabi-gcc arm-none-eabi-g++ renode; do
    command -v "$tool" >/dev/null || { echo "ERROR: $tool not found in PATH" >&2; exit 2; }
done

cmake -S "${SCRIPT_DIR}" -B "${BUILD_DIR}" -DTEST_CASES="${CASES}" >/dev/null
cmake --build "${BUILD_DIR}" -j"$(nproc)" >/dev/null

ELF_PATH="${BUILD_DIR}/app/mini_os_smp_renode"
[[ -f "${ELF_PATH}" ]] || { echo "ERROR: missing ELF ${ELF_PATH}" >&2; exit 2; }

UART_LOG="$(mktemp /tmp/mini_os_smp_uart.XXXXXX)"
RENODE_LOG="$(mktemp /tmp/mini_os_smp_renode.XXXXXX)"
cleanup() {
    rm -f "${UART_LOG}" "${RENODE_LOG}"
}
trap cleanup EXIT

set +e
timeout -k 5 "${TIMEOUT_SEC}" renode --disable-gui --plain --port -1 \
    -e "\$repl=@${REPL_PATH}; \$elf=@${ELF_PATH}; \$uart_log=@${UART_LOG}; i @${RESC_PATH}" \
    </dev/null >"${RENODE_LOG}" 2>&1
RC=$?
set -e

if [[ -s "${UART_LOG}" ]]; then
    cat "${UART_LOG}" | tr -d '\r'
else
    echo "ERROR: UART log is empty (Renode output follows):" >&2
    cat "${RENODE_LOG}" >&2
    exit 1
fi

if [[ "${RC}" -ne 0 ]]; then
    echo "ERROR: Renode exited with status ${RC}" >&2
    cat "${RENODE_LOG}" >&2
    exit "${RC}"
fi

if grep -qE '^RESULT: .* 0 fail ' "${UART_LOG}"; then
    exit 0
fi

echo "ERROR: SMP test suite failed or did not reach RESULT summary" >&2
exit 1
