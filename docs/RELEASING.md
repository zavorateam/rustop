# Release process

This document records the release versioning and binary artifact contract for the
`zavorateam/rustop` fork. A release is ready to publish only after the checklist
below is complete and the corresponding CI runs have passed.

## Versioning

The application version is defined by `Version` in `src/btop.cpp` and is shown by
`btop --version`. Use a `vMAJOR.MINOR.PATCH` Git tag that matches this value.
The Rust workspace crate `rustop-freebsd-zfs` has its own package version in
`crates/freebsd-zfs/Cargo.toml`; it is an internal, unpublished static library and
does not determine the application release version.

The source currently inherits version **1.4.8**; no fork release version has
been approved. This integration includes user-visible backend additions as well
as security fixes, so choose the appropriate semantic-version bump when the
release scope is finalized. Keep changes under `Unreleased` in `CHANGELOG.md`
until then; do not tag or publish using the inherited version by default.

## Binary artifact manifest

Follow the upstream static Linux release convention: one gzip-compressed tar
archive per supported musl target, named `btop-<target>.tar.gz`. Each archive
contains a top-level `btop/` directory with `bin/btop`, `themes/`, `Img/`,
`README.md`, `CHANGELOG.md`, `LICENSE`, `btop.desktop`, and `Makefile`. The fork's
CI build matrix covers these 22 Linux targets:

| Target | Architecture / ABI |
| --- | --- |
| `aarch64-unknown-linux-musl` | 64-bit ARM Linux |
| `arm-unknown-linux-musleabi` | 32-bit ARM Linux, soft-float ABI |
| `arm-unknown-linux-musleabihf` | 32-bit ARM Linux, hard-float ABI |
| `armv7-unknown-linux-musleabi` | ARMv7 Linux, soft-float ABI |
| `armv7-unknown-linux-musleabihf` | ARMv7 Linux, hard-float ABI |
| `i586-unknown-linux-musl` | 32-bit x86 Linux (i586) |
| `i686-unknown-linux-musl` | 32-bit x86 Linux (i686) |
| `m68k-unknown-linux-musl` | Motorola 680x0 Linux |
| `mips-unknown-linux-musl` | 32-bit MIPS Linux |
| `mips-unknown-linux-muslsf` | 32-bit MIPS Linux, soft-float ABI |
| `mips64-unknown-linux-musl` | 64-bit MIPS Linux |
| `mips64el-unknown-linux-musl` | 64-bit little-endian MIPS Linux |
| `mipsel-unknown-linux-musl` | 32-bit little-endian MIPS Linux |
| `mipsel-unknown-linux-muslsf` | 32-bit little-endian MIPS Linux, soft-float ABI |
| `powerpc-unknown-linux-musl` | 32-bit PowerPC Linux |
| `powerpc64-unknown-linux-musl` | 64-bit big-endian PowerPC Linux |
| `powerpc64le-unknown-linux-musl` | 64-bit little-endian PowerPC Linux |
| `powerpcle-unknown-linux-musl` | 32-bit little-endian PowerPC Linux |
| `riscv32-unknown-linux-musl` | 32-bit RISC-V Linux |
| `riscv64-unknown-linux-musl` | 64-bit RISC-V Linux |
| `s390x-ibm-linux-musl` | IBM Z Linux |
| `x86_64-unknown-linux-musl` | 64-bit x86 Linux |

macOS arm64 and x86_64 are covered by native CI build/test jobs. FreeBSD, NetBSD,
and OpenBSD are also covered by native CI; this fork does not currently promise
prebuilt macOS or BSD release binaries.

## Release checklist

- [ ] Confirm `Version` in `src/btop.cpp` matches the intended `vMAJOR.MINOR.PATCH` tag.
- [ ] Move completed entries from `Unreleased` into the matching version section in `CHANGELOG.md`.
- [ ] Run the Rust quality workflow, CMake tests, platform CI, and system smoke tests; verify every required job passed.
- [ ] Build each intended release target from the exact tagged commit.
- [ ] Package each Linux binary as `btop-<target>.tar.gz` with the executable at `btop/bin/btop` inside the archive.
- [ ] Inspect archive contents and executable format; run `btop --version` on each runnable target.
- [ ] Attach only verified artifacts and publish notes from the matching changelog section.
- [ ] Verify the published tag, release page, asset downloads, and checksums.

## Release evidence

The fork's CI workflows store bare `bin/btop` outputs as Actions artifacts.
Those CI artifacts are not release assets. No automated release-packaging
workflow is currently configured; create and inspect the planned archives
manually from the exact tagged commit before publishing a GitHub Release.
