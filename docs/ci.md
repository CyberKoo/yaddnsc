# CI and static analysis

The CI job matrix, local CI reproduction, and the formatting, static-analysis and include-hygiene setup those jobs enforce. Running the test suites is covered in [testing.md](testing.md); build configuration in [development.md](development.md).

## CI and warning gates

End-user build instructions live in the README. The workflows currently cover the following jobs; their existence does not establish branch-protection rules or an all-platforms-before-merge requirement. Markdown-only changes are excluded by `ci.yml` path filters.

`ci.yml` (push/PR):

- `linux-amd64` — GCC Debug + full test suite (includes the plugin contract tests and the `architecture_guard` boundary checks);
- `linux-amd64-musl`, `macos-arm64` — platform matrix (glibc/musl/macOS);
- `coverage` — GCC coverage build + full test suite, the two-track coverage gate, and Codecov upload (including reports from failed tests/gates);
- `thread-sanitizer` — `ThreadSanitizer` build type + full test suite minus `test_stop_signals` (see "Sanitizers" for the exclusion and the platform rationale);
- `conversion-gate` (PRs and `master` pushes) — `-Wconversion -Wsign-conversion` build;
- `benchmark` (PRs and `master` pushes) — Google Benchmark smoke run, with no stored historical baseline, comparison step, or performance-regression threshold;
- `plugin-contract` — builds the whiteboard test plugin and runs the dlopen / Host Services ABI contract tests explicitly; also verifies the frozen ABI 1.0 baseline header by sha256 and runs the frozen-plugin compatibility test (`test_abi_freeze_compat`);
- `sdk-package` — builds the Ubuntu DEB development package, installs it in a clean container, and runs SDK consumer checks;
- `release-build`, `clang-lint`, `docker-image` (`master` pushes and PRs targeting `master`) — pre-flight release checks covering Release builds with `-DYADDNSC_DEVELOPMENT=OFF` (bundled and system spdlog), Clang + `clang-tidy` static analysis, and a dry-run build of the root `Dockerfile`.

`nightly.yml`:

- Linux arm64 Debug tests, Release builds with bundled/system spdlog (tests disabled), and the dedicated `Sanitizer` build/tests;
- `native-packages` — x86_64 package generation on Debian 13, Ubuntu 24.04/26.04, Fedora 43, openSUSE Leap 16.0 / Tumbleweed, and Alpine;
- `native-packages-arm64` — AArch64 package generation on Debian 13, Ubuntu 24.04/26.04, Fedora 43, openSUSE Leap 16.0 / Tumbleweed, and Alpine. Both matrices run installation, SDK consumer, and configuration-upgrade checks before exporting packages;
- `nightly-release` — after the complete nightly test, lint, and package matrix passes, updates the same `nightly` pre-release in place with the pinned commit, notes, and x86_64 / AArch64 assets, and force-updates the `nightly` Git tag to the pinned commit so GitHub's generated source archives stay in sync. Fixed asset names replace the previous build, and stale assets are removed before retargeting the tag and updating the release metadata. Asset names start with `yaddnsc-` and include the distribution and architecture, for example `yaddnsc-ubuntu-24.04_arm64.deb` and `yaddnsc-dev-ubuntu-24.04_arm64.deb`;
- `docker-hub` — after the same complete matrix passes, assembles the Alpine-based image for `linux/amd64` and `linux/arm64` from the built Alpine APK packages via `docker/Dockerfile.runtime` and pushes it as `cyberkoo/yaddnsc:nightly`;
- `linux-amd64-lint` — compile-only static analysis under upstream Clang (no tests run): compiler warnings fail the build via `-Werror`; clang-tidy findings fail it only for the defect-prone families (`bugprone-*`, `clang-analyzer-*`, `cert-*`), the rest are warnings. macOS uses AppleClang.

`release-packages.yml` (stable release and `master` dry-run):

- runs when a stable GitHub Release is published (drafts and prereleases are skipped), or when manually dispatched via `workflow_dispatch` on `master` as a pre-release dry-run;
- validates that the release tag matches the CMake project version on release events (or uses the CMake project version directly on `master` dry-runs) and pins every build to the resolved commit;
- builds the same DEB/RPM/APK x86_64 and AArch64 matrix as Nightly with stable package versions and development version metadata disabled;
- on stable release events, uploads all packages and a `SHA256SUMS` file to the release (re-running replaces current assets and removes stale package assets from earlier runs), and assembles the Alpine-based `linux/amd64` and `linux/arm64` container image from the built Alpine APK packages via `docker/Dockerfile.runtime`, pushing `cyberkoo/yaddnsc:<release-tag>` and `cyberkoo/yaddnsc:latest` using the `DOCKER_USERNAME` and `DOCKER_PASSWORD` Actions secrets; manual `workflow_dispatch` runs build the image in dry-run mode and skip both GitHub Release upload and Docker Hub push.

The package workflow runs after publication. It does not replace pre-release CI, and a failed package build does not unpublish the release; fix the failure and re-run the workflow. Merge the workflow to the default branch before publishing a release, because release events use the default branch's workflow definition.

Scheduled nightly builds run only when the recent-commit check passes; manual runs bypass that check. Scheduled runs execute from the default branch's workflow file but check out, build, and test the `dev` branch (`NIGHTLY_REF`); manual dispatch is accepted only from `dev`, and dispatches from other branches skip the entire matrix. Every job uses the same commit selected by `should_run`. Only untagged `dev` commits can update the public nightly. Linux arm64 is nightly/manual coverage, not a PR check.

Nightly versions derive from the source, not workflow run numbers. The first-parent commit count is the snapshot sequence, so skipped runs consume no number and rerunning a commit reproduces its version. DEB/RPM use `<version>~dev.<count>.g<sha>`; APK uses `<version>_alpha0_git<count>-r0`. APK `pkgrel` and RPM `Release` therefore reset normally for each new source version, and a stable release sorts above every nightly of the same minor version. Official alpha/rc tags and nightly are separate pre-release channels and do not promise automatic cross-channel upgrades.

`yaddnsc_warnings` supplies `-Wall -Wextra -Wpedantic -Wshadow -Werror` to production modules, the executable, header checks, and tests that link the shared warning interfaces. SDK/C ABI/plugin-crypto targets carry their own warning options. `BuildOptions.cmake` also suppresses `maybe-uninitialized` in `Sanitizer` and `ThreadSanitizer` builds and demotes `array-bounds` for system fmt below version 10. The conversion job adds `-Wconversion -Wsign-conversion` on top of the defaults above.

## Local CI simulation

`CMakePresets.json` defines the host-side configure, build, test, and workflow presets shared by the command line and IDEs: `dev` (host compiler, Debug with ASan/UBSan), `clang-libcxx` (Linux Clang 19+ with libc++ and lld), `tsan` (ThreadSanitizer, using `CC`/`CXX` or the host default compiler), and `clang-tidy` (Clang + libc++ + lld with the full clang-tidy build, compile-only workflow). Every non-tidy preset disables clang-tidy through an empty `CLANG_TIDY_EXE` cache entry. A local `CMakeUserPresets.json` can override compiler paths or platform settings such as `OPENSSL_ROOT_DIR` and is ignored by git.

`test/ci-sim/precheck.sh` is a thin wrapper around those presets. Its default `auto` target runs `clang-libcxx` on Linux when a Clang 19+ / libc++ / lld compile-and-link probe succeeds; otherwise it records `SKIP clang-libcxx` and runs `dev`, or fails without falling back under `--strict`. On macOS, where AppleClang with libc++ is the default toolchain, `auto` runs `dev` directly. `all` runs `auto`, then `tsan`, then `musl`. `tsan` runs only on Linux, prefers `gcc-14`/`g++-14` when `CC`/`CXX` are not set, compiles and runs a small ThreadSanitizer probe, and otherwise skips. `musl` runs `test/ci-sim/run.sh --musl` when a Docker daemon is available and otherwise skips. Any skip is a failure with `--strict`. The script prints a `PASS`, `SKIP`, or `FAIL` summary when it exits. `all` is fail-fast: the first failing step stops the run and the summary lists only executed steps. Extra arguments are accepted only after the `musl` target and are forwarded to `run.sh --musl`; other targets reject them. A missing prerequisite such as `cmake` exits non-zero without printing a summary. Switching compilers or generators requires removing the corresponding `build-<preset>` directory because CMake caches the toolchain and generator there.

```bash
./test/ci-sim/precheck.sh                 # auto: clang-libcxx on Linux, dev on macOS
./test/ci-sim/precheck.sh --strict all    # verify every available environment, no skips
./test/ci-sim/precheck.sh tsan
./test/ci-sim/precheck.sh clang-tidy
./test/ci-sim/precheck.sh musl
```

The full container simulations remain available:

```bash
./test/ci-sim/run.sh          # linux-amd64
./test/ci-sim/run.sh --musl   # linux-amd64-musl
./test/ci-sim/run.sh --all    # both
```

The TSan test preset uses the same 300-second per-test timeout, excludes `^test_stop_signals$`, and sets the CI `TSAN_OPTIONS`; the clang-tidy workflow contains only configure and build, matching the compile-only `clang-lint` job. The local presets may use different tool versions than the CI `ubuntu-26.04` image; they approximate the `macos-arm64`, `clang-lint`, and `conversion-gate` classes but do not replace the CI jobs for Darwin SDK/AppleClang, GCC 14 `-Wconversion`, or the full Ubuntu clang-tidy run.

The optional pre-push hook is not enabled by a checkout:

```bash
git config core.hooksPath .githooks
# run only if the executable bit was not preserved:
chmod +x .githooks/pre-push
```

`.githooks/pre-push` blocks direct pushes to `master` and otherwise runs `precheck.sh auto`; it maintains no stamp or path-routing state. Bypass it with `git push --no-verify`.

## Formatting and static analysis

`.clang-format` is the formatting source of truth. Formatting is applied from it during development; CI enforces compilation and tests rather than style.

`cmake/ClangTidy.cmake` attaches clang-tidy when a `clang-tidy` executable is found — the unversioned name is preferred, versioned `clang-tidy-N` names are accepted as fallback — and the compiler ID matches Clang (including AppleClang). Otherwise analysis is skipped. `.clang-tidy` enables a long `Checks` list of roughly 150 entries across bugprone, clang-analyzer, cert, cppcoreguidelines, google, hicpp, misc, modernize, performance, readability and concurrency — including `bugprone-use-after-move` and `clang-analyzer-cplusplus.InnerPointer`, but not `readability-identifier-naming` or `clang-analyzer-cplusplus.Move`. It does not automatically enforce the naming rules. `WarningsAsErrors: 'bugprone-*,clang-analyzer-*,cert-*'` promotes only the defect-prone families to errors: a bugprone, clang-analyzer or cert finding fails the build, while the suggestion-style families (modernize, readability, performance, hicpp, google, misc) are reported at warning severity. That split keeps the checks that catch real defects fatal and takes the noisy, toolchain-version-dependent findings out of the gate. Intentional constructs (ld `--wrap` symbol names, coroutine promise protocol methods, moved-from state assertions) are annotated in source with a check-named `NOLINT` and a reason. clang-tidy is invoked with `--extra-arg=-Wno-error` so that the project's `-Werror`, which reaches it through the shared compile command, does not turn the compiler warnings it re-reports into a build failure — the real compile already enforces those. Tool execution/parsing errors may still fail the build. `cmake/BuildOptions.cmake` activates clang-tidy only after every bundled third-party target has been created, including the test-only GoogleTest/GoogleMock and Google Benchmark targets in `test/Dependencies.cmake`. Static analysis therefore applies to first-party translation units without package-specific suppressions.

## Include hygiene

- **Header self-containment**: in non-Release builds, `yaddnsc_header_checks` compiles individual headers matching `src/*.{h,hpp}`, `include/*.{h,hpp}`, `driver/*/*.{h,hpp}` recursively (including signing under the SDK tree). `xml_raii.hpp` is excluded when LibXml2 is unavailable. Combined with the multi-platform CI matrix (glibc/libstdc++, glibc/libc++, musl/libstdc++, Darwin/libc++), this enforces header completeness without IWYU.
- **Deprecated C headers**: the `architecture_guard` ctest rejects the C spelling (`<stdint.h>` and friends) in every C++ translation unit under `src/`, `include/`, `driver/`, and `test/` — clang-tidy's `modernize-deprecated-headers` only inspects the main file, so this check covers the rest. The plugin C ABI header (compiled as C11) and the frozen ABI baseline copy are exempt.
- **Cross-platform POSIX portability**: `architecture_guard` also rejects Linux/GNU-only headers and socket/syscall extensions (such as `SOCK_NONBLOCK`, `SOCK_CLOEXEC`, `accept4`, `pipe2`, `MSG_NOSIGNAL`, `epoll_*`, and `<linux/...>`) across `src/`, `include/`, `driver/`, and `test/` outside the designated platform-adapter files so macOS portability regressions fail locally in `precheck.sh` before reaching CI.
- **Editor feedback**: `.clangd` sets `UnusedIncludes` and `MissingIncludes` to `Strict`; editor diagnostics are not CI gates.
