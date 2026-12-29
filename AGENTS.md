## Emulator tests

- Test with ESP-IDF 5.5.7 locally, which is the default. Leave 6.1.1 to CI, which
  covers both versions. Run it locally only to look into a failure there.
- While developing, run only the tests that a change affects:
  `uv run --project host pytest tests/qemu -n 2 -k "test_log or test_levels"`
- Run the full suite once before merging:
  `uv run --project host pytest tests/qemu -n 4`
- Build first with `scripts/idf.sh tests/qemu/app build`, and for `test_simple_variant`
  as the README says under Testing. If a Kconfig default or
  `sdkconfig.defaults` has changed, delete `tests/qemu/app/sdkconfig` before that, or
  the old values stay in use.
