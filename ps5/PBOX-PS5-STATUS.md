# PBOX for PlayStation 5 — v3.00.0 test status

This document records the test-build scope; it is not a claim that the app runs on every PS5 firmware.

## v3.00.0 package/build scope

- The PS5 build remains a directory-style app packaged under `PPSA99810`; it is built from the same source commit as the PS4 package.
- PS5 branding and `icon0.png` are kept aligned with the PS4 PBOX icon.
- The package remains clean: no trophy helper ELF or other extra payload ELF is included.
- The PS5 Actions workflow builds `xcloud_app`, links `eboot.bin`, packages the app folder, and checks ZIP structure and content. These are build/package checks, not physical-console compatibility tests.

## Firmware compatibility

- `requiredSystemSoftwareVersion` and `sdkVersion` in `ps5/sce_sys/param.json` are zero. That metadata does not prove support for any particular firmware range.
- The package does not include a homebrew loader or establish a firmware exploit. Whether it can be installed and launched depends on the loader/homebrew environment available on the console, in addition to app/runtime compatibility.
- Firmware 7.00 through 14.42 is **not yet verified as a range**. Do not advertise it as supported based only on a successful build, the package metadata, or a single console result.
- A verified matrix must record the exact PS5 system-software version and loader/runtime version, then separately pass installation, launch, and sustained streaming tests. Untested versions remain unknown.

## Test limitations and evidence

The current build sandbox has no connected PS5 target (`PS5_HOST`) or local PS5 SDK checkout, so it cannot perform a physical-console launch or capture screenshots/logs. GitHub Actions can produce the PS4 and PS5 artifacts from one commit, but that does not replace on-console tests. Keep the sanitized console log and exact error code for any failed launch; never attach account tokens or credentials.

## PS5 build entry points

```sh
cmake --build build-ps5 --target xcloud_app
XC_VERSION=v3.00.0 bash tools/ps5/link.sh build-ps5
bash tools/ps5/package.sh build-ps5 build-ps5/pkg
```

The official test artifacts are supplied by the corresponding GitHub Actions runs; no release is published by this status note.
