# `--config` leaks path-directory allocations

## Status

Confirmed by LeakSanitizer on 2026-12-10. Ownership bug; exact intended owner is
not yet established.

## Evidence

Running a native UI regression with an explicit configuration path:

```sh
xvfb-run -a env -u HAVEL_HEADLESS \
  /host/havel/build-native/havel --config /tmp/native-ui-test.cfg run \
  /host/havel/scripts/tests/ui/native_backend.hv
```

The script printed `native backend: PASS`, but the process exited 1 when
LeakSanitizer reported:

```text
SUMMARY: AddressSanitizer: 98 byte(s) leaked in 3 allocation(s).
```

The three allocations were:

- 36 bytes in `getPathDir`, `src/c/Config.c:279`.
- 35 bytes in `getPathDir`, `src/c/Config.c:282`.
- 27 bytes in `defaultConfigDir`, `src/c/Config.c:267`.

All three passed through `HavelConfig_setConfigPath` at `src/c/Config.c:297`,
called by `HavelConfig_setPath` at `src/c/Config.c:1426` and
`Configs::SetPath` from `--config` parsing.

## Next step

Trace ownership of the strings returned by `defaultConfigDir` and `getPathDir`
through `HavelConfig_setConfigPath`. Free or replace them according to the C
configuration object's ownership contract, then rerun the command above and
require exit 0 with no LeakSanitizer report. The UI script itself succeeds; the
nonzero exit is from the configuration-path allocations.
