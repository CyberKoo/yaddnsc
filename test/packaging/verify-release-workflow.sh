#!/usr/bin/env bash
set -euo pipefail

if [[ $# -ne 1 ]]; then
    echo "Usage: $0 <project-dir>" >&2
    exit 2
fi

PROJECT_DIR=$1
RELEASE_WORKFLOW="${PROJECT_DIR}/.github/workflows/release-packages.yml"
NIGHTLY_WORKFLOW="${PROJECT_DIR}/.github/workflows/nightly.yml"

extract_matrix() {
    local workflow=$1
    local job=$2
    awk -v job="${job}" '
        $0 == "  " job ":" { in_job = 1; next }
        in_job && /^  [[:alnum:]_-]+:$/ { exit }
        in_job && /^        include:$/ { in_include = 1; next }
        in_include && /^    steps:$/ { exit }
        in_include { print }
    ' "${workflow}"
}

for job in native-packages native-packages-arm64; do
    release_matrix="$(extract_matrix "${RELEASE_WORKFLOW}" "${job}")"
    nightly_matrix="$(extract_matrix "${NIGHTLY_WORKFLOW}" "${job}")"
    if [[ -z "${release_matrix}" || "${release_matrix}" != "${nightly_matrix}" ]]; then
        echo "Release workflow ${job} matrix must match the nightly matrix" >&2
        exit 1
    fi
done

WORKFLOW_CODE="$(sed '/^[[:space:]]*#/d' "${RELEASE_WORKFLOW}")"
require_count() {
    local expected=$1
    local text=$2
    local actual
    actual="$(grep -Fc -- "${text}" <<<"${WORKFLOW_CODE}" || true)"
    if [[ "${actual}" -ne "${expected}" ]]; then
        echo "Expected ${expected} occurrence(s) of '${text}', found ${actual}" >&2
        exit 1
    fi
}

require_count 1 'types: [released]'
require_count 1 'workflow_dispatch:'
require_count 1 'github.event.release.prerelease == false'
require_count 1 'github.event.release.draft == false'
require_count 1 "github.event_name == 'workflow_dispatch' && github.ref == 'refs/heads/master'"
require_count 1 "format('refs/tags/{0}', github.event.release.tag_name)"
require_count 3 'ref: ${{ needs.prepare.outputs.sha }}'
require_count 2 'YADDNSC_PACKAGE_VERSION=${PACKAGE_VERSION}'
require_count 2 'CMAKE_EXTRA_ARGS=-DYADDNSC_DEVELOPMENT=OFF'
require_count 2 'needs: [prepare, native-packages, native-packages-arm64]'
require_count 2 "if: needs.prepare.outputs.publish == 'true'"
require_count 1 'contents: write'
require_count 1 'sha256sum -- * > SHA256SUMS'
require_count 1 'gh release upload "${RELEASE_TAG}" release-artifacts/*'
require_count 1 'gh release delete-asset "${RELEASE_TAG}" "${asset}"'
require_count 1 'yaddnsc-*.deb|yaddnsc-*.rpm|yaddnsc-*.apk|SHA256SUMS)'
require_count 2 'name: release-packages-alpine-3'
require_count 1 'name: release-packages-alpine-3-arm64'
require_count 1 'file: docker/Dockerfile.runtime'
require_count 1 "push: \${{ needs.prepare.outputs.publish == 'true' }}"

[[ ! -e "${PROJECT_DIR}/.github/workflows/release-docker.yml" ]]

WORK_DIR="$(mktemp -d)"
trap 'rm -rf "${WORK_DIR}"' EXIT

VALIDATION_SCRIPT="${WORK_DIR}/validate-release.sh"
awk '
    $0 == "      - name: Validate release version" { in_step = 1; next }
    in_step && $0 == "        run: |" { in_run = 1; next }
    in_run && /^          / { sub(/^          /, ""); print; next }
    in_run { exit }
' "${RELEASE_WORKFLOW}" > "${VALIDATION_SCRIPT}"
[[ -s "${VALIDATION_SCRIPT}" ]]

PROJECT_VERSION="$(sed -n 's/^project(yaddnsc VERSION \([0-9][0-9.]*\)).*/\1/p' "${PROJECT_DIR}/CMakeLists.txt")"
mkdir -p "${WORK_DIR}/bin" "${WORK_DIR}/repo"
cp "${PROJECT_DIR}/CMakeLists.txt" "${WORK_DIR}/repo/CMakeLists.txt"
printf '%s\n' \
    '#!/usr/bin/env bash' \
    'set -euo pipefail' \
    '[[ "$*" == "rev-parse HEAD" ]] || exit 1' \
    'printf "%s\n" "0123456789abcdef0123456789abcdef01234567"' \
    > "${WORK_DIR}/bin/git"
chmod +x "${WORK_DIR}/bin/git"

(
    cd "${WORK_DIR}/repo"
    PATH="${WORK_DIR}/bin:${PATH}" \
        EVENT_NAME=release RELEASE_TAG="v${PROJECT_VERSION}" GITHUB_OUTPUT="${WORK_DIR}/version-output" \
        bash "${VALIDATION_SCRIPT}"
)
grep -Fxq "tag=v${PROJECT_VERSION}" "${WORK_DIR}/version-output"
grep -Fxq "version=${PROJECT_VERSION}" "${WORK_DIR}/version-output"
grep -Fxq 'sha=0123456789abcdef0123456789abcdef01234567' "${WORK_DIR}/version-output"
grep -Fxq 'publish=true' "${WORK_DIR}/version-output"

(
    cd "${WORK_DIR}/repo"
    PATH="${WORK_DIR}/bin:${PATH}" \
        EVENT_NAME=workflow_dispatch RELEASE_TAG="" GITHUB_OUTPUT="${WORK_DIR}/dry-run-output" \
        bash "${VALIDATION_SCRIPT}"
)
grep -Fxq 'tag=dry-run' "${WORK_DIR}/dry-run-output"
grep -Fxq "version=${PROJECT_VERSION}" "${WORK_DIR}/dry-run-output"
grep -Fxq 'sha=0123456789abcdef0123456789abcdef01234567' "${WORK_DIR}/dry-run-output"
grep -Fxq 'publish=false' "${WORK_DIR}/dry-run-output"

if (
    cd "${WORK_DIR}/repo"
    PATH="${WORK_DIR}/bin:${PATH}" \
        EVENT_NAME=release RELEASE_TAG=v0.0.0 GITHUB_OUTPUT="${WORK_DIR}/mismatch-output" \
        bash "${VALIDATION_SCRIPT}"
) >"${WORK_DIR}/mismatch-stdout" 2>"${WORK_DIR}/mismatch-stderr"; then
    echo "Accepted a release tag that does not match the project version" >&2
    exit 1
fi
grep -Fq 'does not match project version' "${WORK_DIR}/mismatch-stderr"

mkdir -p "${WORK_DIR}/deb-input" "${WORK_DIR}/rpm-input" "${WORK_DIR}/apk-input"
touch \
    "${WORK_DIR}/deb-input/yaddnsc_1.2.0_amd64.deb" \
    "${WORK_DIR}/deb-input/yaddnsc-dev_1.2.0_amd64.deb" \
    "${WORK_DIR}/rpm-input/yaddnsc-1.2.0-1.x86_64.rpm" \
    "${WORK_DIR}/rpm-input/yaddnsc-devel-1.2.0-1.x86_64.rpm" \
    "${WORK_DIR}/apk-input/yaddnsc-1.2.0-r0.apk" \
    "${WORK_DIR}/apk-input/yaddnsc-dev-1.2.0-r0.apk" \
    "${WORK_DIR}/apk-input/yaddnsc-openrc-1.2.0-r0.apk"

"${PROJECT_DIR}/docker/prepare-nightly-assets.sh" deb ubuntu-24.04 \
    "${WORK_DIR}/deb-input" "${WORK_DIR}/deb-output"
"${PROJECT_DIR}/docker/prepare-nightly-assets.sh" rpm fedora-43 \
    "${WORK_DIR}/rpm-input" "${WORK_DIR}/rpm-output"
"${PROJECT_DIR}/docker/prepare-nightly-assets.sh" apk alpine-3 \
    "${WORK_DIR}/apk-input" "${WORK_DIR}/apk-output"

for asset in \
    "${WORK_DIR}/deb-output/yaddnsc-ubuntu-24.04_amd64.deb" \
    "${WORK_DIR}/deb-output/yaddnsc-dev-ubuntu-24.04_amd64.deb" \
    "${WORK_DIR}/rpm-output/yaddnsc-fedora-43-x86_64.rpm" \
    "${WORK_DIR}/rpm-output/yaddnsc-devel-fedora-43-x86_64.rpm" \
    "${WORK_DIR}/apk-output/yaddnsc-alpine-3.apk" \
    "${WORK_DIR}/apk-output/yaddnsc-dev-alpine-3.apk" \
    "${WORK_DIR}/apk-output/yaddnsc-openrc-alpine-3.apk"; do
    [[ -f "${asset}" ]]
done

echo "Release package workflow checks passed"
