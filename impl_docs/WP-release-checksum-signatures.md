# WP-release-checksum-signatures

## Scope
- release tarball workflow signing/publication (`SHA256SUMS.sigstore`)
- Gentoo ebuild release digest (`BLAKE2B_256` + `SIZE`) and `verify-sig` verification
- release recipe pin helper, version sync checker (`stamp-version.sh --check`), and packaging tests
- install matrix release verification notes

## Why
The previous ebuild comments confused BLAKE2b-256 with SHA-256; the release workflow did not publish a verifiable signature for `SHA256SUMS`; stale ebuilds and `packaging/nix/default.nix` drifted behind tags; and `tools/test-packaging.sh` only ran `src_install()` without stubbing `inherit` or exercising `src_unpack()`.

## Design
- Keep a single current ebuild in `packaging/gentoo/`, sync `packaging/nix/default.nix` and `.github/workflows/release.yml` dispatch default in `packaging/stamp-version.sh`, and verify all recipe versions with `packaging/stamp-version.sh --check`.
- Pin `BLAKE2B_256` and `SIZE` in the Gentoo ebuild and verify them plus `SHA256SUMS` (and `verify-sig_verify_detached` when `USE=verify-sig`) in `src_unpack()`, using versioned `DISTDIR` filenames (`${MY_PN}-SHA256SUMS*`).
- Sign `dist/SHA256SUMS` with GitHub OIDC via `cosign` in `.github/workflows/release.yml` and publish `SHA256SUMS.sigstore`.
- Exercise `src_unpack()` (valid archive, tampered archive, and tampered `SHA256SUMS`) in `tools/test-packaging.sh`.

## Validation
- `sh packaging/stamp-version.sh --check`
- `bash tools/test-release-pins.sh`
- `INVFS_PKG_DEB=0 bash tools/test-packaging.sh`

## Out of scope
- Adding an unverified static OpenPGP key into the repository.
- Modifying `main` or deploying to the hardware stand without review.
