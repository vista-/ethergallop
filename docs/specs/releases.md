# Firmware releases

Push a new tag such as `v1.0.0` to run [Release firmware](../../.github/workflows/release.yml). Each GitHub Release contains one application image per [board](boards.md). The workflow copies each image unchanged and includes the full tag in its filename.

| Build preset | Application image | Release asset for `v1.0.0` |
| --- | --- | --- |
| `default` | `build/v067-yb/ethergallop.bin` | `ethergallop-v1.0.0-yb-v067.bin` |
| `dev-ws-s3-eth` | `build/dev-ws-s3-eth/ethergallop.bin` | `ethergallop-v1.0.0-dev-ws-s3-eth.bin` |
| `dev-ws-p4-eth` | `build/dev-ws-p4-eth/ethergallop.bin` | `ethergallop-v1.0.0-dev-ws-p4-eth.bin` |

`v0.67-YB` aliases `default`. Build it once. Keep the two S3 images distinct because their pin assignments differ. Exclude bootloaders, partition tables and merged flash images.

## Release process

1. **Check the tag.** Only new tags pushed to GitHub trigger the jobs. Branch pushes, tag updates and deletions skip them. Tags must match `^v[0-9]+\.[0-9]+\.[0-9]+$`. Invalid tags, including prerelease suffixes, fail before any build. Run `sh tests/run.sh` once.
2. **Build all three boards.** Each matrix job checks out only the triggering tag and uses [Espressif’s ESP-IDF action](https://github.com/espressif/esp-idf-ci-action) with `espressif/idf:v6.1.1`, the target lock file and `idf.py --preset <preset> build`. Check the commit, the exact version in `ethergallop_version.h` and the nonempty image before uploading each workflow artifact.
3. **Publish once.** Wait for all builds. Check all three files, upload them to a draft and verify the asset count and current tag commit before publishing. Only this job has `contents: write`. It uses the built-in `GITHUB_TOKEN` through GitHub CLI. No additional secrets are required.

The build command clears the action's `IDF_TARGET` override. Otherwise `idf.py` compares it against the legacy S3 `sdkconfig` at the repository root before loading the P4 preset. Each preset selects its own chip and configuration.

Push tags individually. [GitHub skips tag push events](https://docs.github.com/en/actions/reference/workflows-and-actions/events-that-trigger-workflows#push) when more than three tags are pushed together. After a failure, rerun the workflow from Actions. It resumes a draft for the same tag, replacing its matching binaries, and leaves published releases untouched.

## Acceptance checks

- Build each preset from a clean checkout with ESP-IDF v6.1.1. Check for zero CMake, compiler and linker warnings or errors, unchanged lock files and an application image that fits its partition.
- Push `v1.0.0` in a test repository. Verify one published release, the three names above and byte-for-byte matches with the corresponding build outputs.
- Check both lightweight and annotated tags. If two tags share a commit, each build must report its own tag. The [version generator](../../cmake/firmware_version.cmake) uses `git describe --tags --exact-match HEAD`, so expose only the triggering tag in each checkout.
- Check a branch push, a tag deletion and a malformed tag. None should publish.
- Force a failed board build and an interrupted upload. Verify no partial release becomes public. Retry and verify a single complete release.

Follow the existing [build and hardware checks](../refactor/verification.md). Automated publication provides build evidence only. Hardware and OTA verification remain separate.
