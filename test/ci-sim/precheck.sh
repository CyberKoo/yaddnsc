#!/usr/bin/env bash
# Local pre-push checks backed by CMakePresets.json.
# Automatically degrades when optional toolchains or container runtimes are absent.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
JOBS="${PRECHECK_JOBS:-$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"
STRICT=0
TARGET=""
MUSL_ARGS=()
SUMMARY=()

usage() {
    cat <<'EOF'
Usage:
  ./test/ci-sim/precheck.sh [--strict] [auto|dev|clang-libcxx|tsan|clang-tidy|musl [run.sh args]|all]

Targets:
  auto          Linux: run clang-libcxx if available, otherwise record SKIP and run dev.
                macOS: run dev (AppleClang + libc++ is the default toolchain).
  dev           Host default compiler (Debug + ASan/UBSan)
  clang-libcxx  Linux Clang 19+ + libc++ + lld
  tsan          ThreadSanitizer on Linux with a GCC 14+ or Clang 19+ TSan toolchain
  clang-tidy    Linux Clang 19+ + libc++ + lld with full clang-tidy (compile-only workflow)
  musl          Alpine/musl container check via test/ci-sim/run.sh --musl
                Extra arguments after the target are forwarded to run.sh.
  all           Run auto + tsan + musl (unavailable environments are skipped unless --strict)

Options:
  --strict      Forbid skipping or falling back when a required environment is unavailable

Notes:
  Specify at most one target. Extra arguments are accepted only after the musl target.
  all is fail-fast: the first failing step stops the run and the summary lists only executed steps.
  A missing prerequisite such as cmake exits non-zero without printing a summary.
EOF
}

print_summary() {
    if [ ${#SUMMARY[@]} -eq 0 ]; then
        return 0
    fi
    echo
    echo "=== Pre-check summary ==="
    for line in "${SUMMARY[@]}"; do
        echo "  ${line}"
    done
}

trap print_summary EXIT

export CPM_SOURCE_CACHE="${CPM_SOURCE_CACHE:-${HOME}/.cache/CPM}"
export CMAKE_BUILD_PARALLEL_LEVEL="${JOBS}"
export CTEST_PARALLEL_LEVEL="${JOBS}"

if [ -z "${CMAKE_GENERATOR:-}" ] && command -v ninja >/dev/null 2>&1; then
    export CMAKE_GENERATOR="Ninja"
fi
if [ -z "${CMAKE_C_COMPILER_LAUNCHER:-}" ] && command -v ccache >/dev/null 2>&1; then
    export CMAKE_C_COMPILER_LAUNCHER="ccache"
    export CMAKE_CXX_COMPILER_LAUNCHER="ccache"
fi

has_clang_libcxx() {
    [ "$(uname -s)" = "Linux" ] || return 1
    command -v clang >/dev/null 2>&1 || return 1
    command -v clang++ >/dev/null 2>&1 || return 1
    command -v lld >/dev/null 2>&1 || return 1
    printf '#if !defined(__clang__) || __clang_major__ < 19\n#error "Clang 19+ required"\n#endif\n#include <vector>\nint main() { return 0; }\n' \
        | clang++ -x c++ -std=c++23 -stdlib=libc++ -fuse-ld=lld - -o /dev/null >/dev/null 2>&1
}

has_docker() {
    command -v docker >/dev/null 2>&1 && docker info >/dev/null 2>&1
}

has_clang_tidy() {
    has_clang_libcxx || return 1
    for bin in clang-tidy clang-tidy-21 clang-tidy-20 clang-tidy-19 clang-tidy-18; do
        command -v "${bin}" >/dev/null 2>&1 && return 0
    done
    return 1
}

has_tsan_runtime() {
    local cc="${CC:-cc}"
    local cxx="${CXX:-c++}"
    command -v "${cc}" >/dev/null 2>&1 || return 1
    command -v "${cxx}" >/dev/null 2>&1 || return 1

    local probe_bin
    probe_bin="$(mktemp "${TMPDIR:-/tmp}/yaddnsc-tsan-probe.XXXXXX")" || return 1

    if ! printf '%s\n' \
        '#if defined(__clang__)' \
        '#  if __clang_major__ < 19' \
        '#    error "Clang 19+ required"' \
        '#  endif' \
        '#elif defined(__GNUC__)' \
        '#  if __GNUC__ < 14' \
        '#    error "GCC 14+ required"' \
        '#  endif' \
        '#else' \
        '#  error "GCC 14+ or Clang 19+ required"' \
        '#endif' \
        'int main() { return 0; }' \
        | "${cxx}" -x c++ -std=c++23 -fsanitize=thread - -o "${probe_bin}" >/dev/null 2>&1; then
        rm -f "${probe_bin}"
        return 1
    fi

    if ! "${probe_bin}" >/dev/null 2>&1; then
        rm -f "${probe_bin}"
        return 1
    fi

    rm -f "${probe_bin}"
    return 0
}

record_skip() {
    local name="$1"
    local reason="$2"
    if [ "${STRICT}" -eq 1 ]; then
        echo "precheck: ${name} unavailable (${reason}) and --strict is set" >&2
        SUMMARY+=("FAIL  ${name} (${reason})")
        exit 1
    fi
    echo "=== Skipping ${name}: ${reason} ==="
    SUMMARY+=("SKIP  ${name} (${reason})")
}

run_preset() {
    local preset="$1"
    echo "=== Running CMake workflow preset: ${preset} ==="
    if (cd "${REPO_ROOT}" && cmake --workflow --preset "${preset}"); then
        SUMMARY+=("PASS  ${preset}")
    else
        SUMMARY+=("FAIL  ${preset}")
        return 1
    fi
}

run_auto() {
    case "$(uname -s)" in
        Darwin)
            run_preset "dev"
            ;;
        *)
            if has_clang_libcxx; then
                run_preset "clang-libcxx"
            else
                record_skip "clang-libcxx" "requires Linux with Clang 19+, libc++-dev, and lld"
                run_preset "dev"
            fi
            ;;
    esac
}

run_tsan() {
    if [ "$(uname -s)" != "Linux" ]; then
        record_skip "tsan" "supported on Linux only"
        return 0
    fi

    if [ -z "${CC:-}" ] && [ -z "${CXX:-}" ] \
        && command -v gcc-14 >/dev/null 2>&1 && command -v g++-14 >/dev/null 2>&1; then
        export CC=gcc-14
        export CXX=g++-14
    fi

    if ! has_tsan_runtime; then
        record_skip "tsan" "no working GCC 14+ or Clang 19+ ThreadSanitizer toolchain"
        return 0
    fi

    run_preset "tsan"
}

run_musl() {
    if ! has_docker; then
        record_skip "musl" "docker daemon not available"
        return 0
    fi
    echo "=== Running Alpine/musl container check ==="
    if [ ${#MUSL_ARGS[@]} -gt 0 ]; then
        if "${SCRIPT_DIR}/run.sh" --musl "${MUSL_ARGS[@]}"; then
            SUMMARY+=("PASS  musl")
        else
            SUMMARY+=("FAIL  musl")
            return 1
        fi
    else
        if "${SCRIPT_DIR}/run.sh" --musl; then
            SUMMARY+=("PASS  musl")
        else
            SUMMARY+=("FAIL  musl")
            return 1
        fi
    fi
}

while [ $# -gt 0 ]; do
    case "$1" in
        -h|--help)
            usage
            exit 0
            ;;
        --strict)
            STRICT=1
            ;;
        auto|dev|clang-libcxx|tsan|clang-tidy|musl|all)
            if [ -n "${TARGET}" ]; then
                echo "precheck: only one target may be specified" >&2
                usage >&2
                exit 2
            fi
            TARGET="$1"
            ;;
        *)
            MUSL_ARGS+=("$1")
            ;;
    esac
    shift
done

if [ -z "${TARGET}" ]; then
    TARGET="auto"
fi

if [ ${#MUSL_ARGS[@]} -gt 0 ] && [ "${TARGET}" != "musl" ]; then
    echo "precheck: extra arguments are only supported with the musl target" >&2
    usage >&2
    exit 2
fi

if ! command -v cmake >/dev/null 2>&1; then
    echo "precheck: cmake not found" >&2
    exit 1
fi

case "${TARGET}" in
    auto)
        run_auto
        ;;
    dev)
        run_preset "dev"
        ;;
    clang-libcxx)
        if has_clang_libcxx; then
            run_preset "clang-libcxx"
        else
            record_skip "clang-libcxx" "requires Linux with Clang 19+, libc++-dev, and lld"
        fi
        ;;
    tsan)
        run_tsan
        ;;
    clang-tidy)
        if has_clang_tidy; then
            run_preset "clang-tidy"
        else
            record_skip "clang-tidy" "requires Linux with Clang 19+, libc++-dev, lld, and clang-tidy"
        fi
        ;;
    musl)
        run_musl
        ;;
    all)
        run_auto
        run_tsan
        run_musl
        ;;
esac
