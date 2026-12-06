# Quality assurance and CI coverage

The repository has several complementary CI layers. A successful build alone is
not treated as proof that the application is correct on a target operating
system or ABI.

## Required CI layers

| Layer | What it checks | Where it runs |
|---|---|---|
| Native build and unit tests | C++23 build, GoogleTest, CLI smoke tests | Linux, macOS, FreeBSD |
| Terminal lifecycle smoke test | Starts btop in a real pseudo-terminal, checks rendered CPU panel and alternate-screen/cursor setup/restoration, exits with `q`, samples peak RSS and enforces a generous 512 MiB ceiling | Linux, macOS, FreeBSD when Python 3 is available |
| Hostile process-name TUI test | Sets a process comm field containing an OSC 52 introducer, checks sanitized list/detail, signal chooser/confirmation and renice labels, and asserts no OSC 52 sequence reaches the PTY stream | Linux graphical E2E job |
| Process-action identity guard | Captures process start identity, detects PID reuse in cached process records, and revalidates before signal/renice actions; Linux signals use pidfd where supported | Linux, FreeBSD, OpenBSD, NetBSD, macOS |
| Cross-architecture builds | Compile compatibility across the existing musl target matrix | Linux cross toolchains |
| Compiler diagnostics | Baseline warnings plus optional conversion/sign/shadow diagnostics | Native Linux GCC quality job; all platform builds retain `-Wall -Wextra -Wpedantic` |
| Address/undefined behavior sanitizers | AddressSanitizer, LeakSanitizer where supported, UndefinedBehaviorSanitizer | Linux Clang and macOS matrix |
| Heap/leak check | Valgrind on the unit-test executable | Linux GCC |
| Coverage | gcovr XML and HTML line/branch coverage report | Linux GCC; uploaded as a workflow artifact |
| Static analysis | clang-tidy analyzer/bugprone/performance/portability checks and cppcheck warning/performance/portability checks | Linux; reports are initially advisory |
| Duplication analysis | jscpd report for repeated C++ fragments | Linux; report is initially advisory |
| CI configuration lint | actionlint for workflow expressions, schemas and shell blocks | Linux |
| Workflow security | zizmor analysis of GitHub Actions | Separate existing security workflow |

## Build options

The following CMake options are intended for CI and local quality runs:

```sh
cmake -S . -B build -G Ninja \
  -DBUILD_TESTING=ON \
  -DBTOP_GPU=OFF \
  -DBTOP_STRICT_WARNINGS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Memory and undefined-behavior instrumentation:

```sh
cmake -S . -B build-asan -G Ninja \
  -DBUILD_TESTING=ON -DBTOP_GPU=OFF \
  -DBTOP_ENABLE_SANITIZERS=ON
cmake --build build-asan --parallel
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
  ctest --test-dir build-asan --output-on-failure
```

Coverage instrumentation:

```sh
cmake -S . -B build-coverage -G Ninja \
  -DBUILD_TESTING=ON -DBTOP_GPU=OFF \
  -DBTOP_ENABLE_COVERAGE=ON
cmake --build build-coverage --parallel
ctest --test-dir build-coverage --output-on-failure
gcovr --root . --filter 'src/' --xml-pretty \
  -o build-coverage/coverage.xml \
  --html-details build-coverage/coverage.html
```

## Platform and ABI scope

- Linux: native glibc build/test, plus the existing broad cross-compile matrix
  for musl architectures and float/word-size variants. Cross-compilation is
  compile coverage, not runtime testing on each target CPU.
- macOS: native arm64 and Intel x86_64 jobs are declared separately.
- FreeBSD: native FreeBSD 15.1 VM jobs run tests with Clang and GCC; the existing
  build workflow also checks the FreeBSD collector with both compiler families.
- OpenBSD and NetBSD retain their existing compile jobs. The current CMake test
  matrix does not yet execute GoogleTest on those two systems.

These are distinct OS/libc/object-format ABI environments. The Linux musl
cross-builds do not establish glibc runtime compatibility, and the FreeBSD
amd64 VM does not establish FreeBSD arm64 compatibility. Those limits must not
be inferred away from a green CI badge.

## Interpreting reports and known gaps

- Coverage is collected and published as a baseline; there is deliberately no
  arbitrary global percentage gate yet. The current unit suite is small and a
  meaningful threshold must be set after reviewing the first complete report.
- clang-tidy and duplication reports are initially advisory. Existing
  platform-specific collector code contains repeated patterns; a hard DRY gate
  before reviewing that baseline would create noisy failures or encourage
  unsafe abstractions. Findings should be triaged and the gate ratcheted over
  time. cppcheck findings are also collected as an initial advisory baseline.
- `BTOP_STRICT_WARNINGS` enables additional diagnostics and makes selected
  correctness warnings fatal. It does not claim that every conversion warning
  has been eliminated.
- ASan/LSan/UBSan and Valgrind cover instrumented test execution. The PTY smoke
  test adds a generous 512 MiB peak-RSS ceiling, not a performance benchmark.
  These checks do not detect every long-duration leak in every collector/backend;
  a deterministic resource-usage benchmark needs a defined workload and
  platform-specific baseline before it can be a reliable gate.
- The PTY smoke test checks startup, key-driven shutdown and terminal mode
  restoration. The Linux graphical E2E test additionally renders a hostile
  process name through the detail, signal chooser/confirmation and renice
  views, and verifies the raw PTY stream contains no OSC 52 clipboard sequence.
  It is not a screenshot/golden-render test and does not validate
  every widget, locale, terminal emulator or process-list rendering path.
- Process signals are tied to the captured process identity with pidfd-backed
  signaling on supported Linux kernels. Linux builds/kernels without
  pidfd_send_signal support fail closed rather than falling back to a
  PID-only signal. BSD/macOS signal APIs and setpriority(2) accept numeric PIDs
  only, so their preflight identity checks narrow but cannot eliminate the
  check-to-syscall race. Renice therefore remains best-effort under extreme PID
  churn on every platform.
- Real ZFS/SUID integration and complete interactive renderer coverage require
  dedicated fixtures/privileges and remain separate follow-up work.

## Why DRY is not a single compiler check

The collectors intentionally use different kernel interfaces and data
structures on Linux, FreeBSD, macOS, OpenBSD and NetBSD. A duplication report is
useful for finding copied algorithms, but identical-looking code is not always
semantically interchangeable across OS APIs. Any extraction must retain
platform-specific tests and preserve behavior before the duplication threshold
is tightened.
