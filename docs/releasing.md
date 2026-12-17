# Releasing

Pushing a `v*` tag runs the [release workflow](../.github/workflows/release.yml), which publishes
a [GitHub release](../../../releases) with the source tarball, Android, Linux, macOS and Windows
binaries, and a `SHA256SUMS` file. The matching [changelog](../CHANGELOG.md) section supplies
the notes.

Fork releases keep the upstream version and add `+xN` as [SemVer](https://semver.org/) build
metadata. For example, `v0.7.0+x1` is the first extended build of `v0.7.0`. Increment `N` for
each release on that base and restart at `1` when the upstream version changes.

To cut a release:

1. Retitle the `## [Unreleased]` section in `CHANGELOG.md` to `## [X.Y.Z+xN] - YYYY-MM-DD` and
   set `version:` in `meson.build` to `X.Y.Z+xN`. Start a fresh `## [Unreleased]` section on top.
2. Commit (e.g. "Release v0.7.0+x1") and push; wait for CI to go green.
3. Tag and push the tag:

   ```sh
   git tag -a vX.Y.Z+xN -m "hax vX.Y.Z+xN"
   git push origin vX.Y.Z+xN
   ```

The tag push runs the full CI matrix and, in parallel, the release workflow: it fails early if
the tag does not match the `meson.build` version, builds and tests every artifact, then publishes
the release. Prerelease tags (`-rc.N`) are published as GitHub prereleases.

## Android binary

Pushes and pull requests build the `binary-android-aarch64` artifact for testing in Termux.
[`scripts/build_android.sh`](../scripts/build_android.sh) cross-compiles the Termux binary on
x86_64 Debian or Ubuntu. Install `curl meson ninja-build pkg-config` and set `ANDROID_NDK_HOME`
to the Android NDK directory. The script downloads the ARM64 libraries from Termux's signed
repository, links jansson statically and checks the Android loader and shared libraries.

To smoke-test `hax-X.Y.Z+xN-android-aarch64.tar.gz`, follow the
[Termux installation instructions](../README.md#android-arm64-termux). Run `hax`, choose
`/login codex` and select **device code**. A code should appear without setting `SSL_CERT_FILE`
or configuring DNS.

## Windows binaries

CI builds `hax.exe` and `HaxPortable.exe` for Windows x64 on pushes and pull requests. To run
just the [Windows workflow](../../../actions/workflows/windows.yml), use the Actions tab.
Download `binary-windows-x86_64` or `binary-windows-x86_64-portable` from the run's artifacts.
[`scripts/build_windows.sh`](../scripts/build_windows.sh) cross-compiles on Ubuntu. The Windows job
runs both executables with only System32 on `PATH`.

For a `v*` tag, the release workflow tests the executables from `hax-X.Y.Z+xN-windows-x86_64.zip`
and `hax-X.Y.Z+xN-windows-x86_64-portable.zip`, then publishes both archives with their checksums
in `SHA256SUMS`.

## Version pins

These versions are pinned in-tree and never move on their own. Check them before a release:

- libcurl and jansson: `CURL_*` in `scripts/build_linux.sh`, `JANSSON_*` in
  `scripts/build_macos.sh`, and both in `scripts/windows_deps.cmake`. Bump when upstream has
  shipped security fixes, along with the checksum. Other Linux libraries come from Alpine's
  current packages.
- The Codex CLI version in the `codex` provider's User-Agent (`src/providers/registry.c`). The
  backend's routing has depended on client identity before, so keep it close to the latest
  `codex` release.
- The FreeBSD and OpenBSD versions in `.github/workflows/ci.yml`, and the
  `cross-platform-actions` release that boots them: track current OS releases before the old
  ones lose support.

## Downstream repositories

Forks skip the downstream jobs. These target the upstream Homebrew tap, AUR package and website
manual and require separate credentials. Each script can also be run by hand:

| Target | Script | Secret |
| --- | --- | --- |
| Homebrew tap | `scripts/maint/bump_homebrew.py` | `HOMEBREW_TAP_TOKEN` |
| AUR | `scripts/maint/bump_aur.py` | `AUR_SSH_KEY` |
| Website manual | `scripts/maint/bump_site.py` | `SITE_TOKEN` |

`HOMEBREW_TAP_TOKEN` and `SITE_TOKEN` are PATs with push access to their repositories; the
default workflow token only reaches this one. The workflow hands each to its script as
`GH_TOKEN`, which is the name a hand-run needs — `GH_TOKEN=$(gh auth token)` will do when that
login can push to the target.

`AUR_SSH_KEY` is an SSH private key whose public half sits on the AUR account. AUR keys are
account-scoped — there are no per-package deploy keys — so that key can write every package the
account maintains.

## When a run fails

Up to the publish step, a failed run leaves nothing external behind — for a transient failure
(a flaked test), just re-run the job from the Actions UI. Only when the fix needs new commits
must the tag be deleted and re-created on the fixed commit. If the publish step itself dies
mid-upload, delete the half-made GitHub release before re-running. If only a downstream bump
fails, the release itself is complete and self-contained and that target merely lags one
version: re-run the job, or run its script by hand. Re-runs are safe — the scripts refuse to
move a target backwards, and report a green no-op when it is already current.
