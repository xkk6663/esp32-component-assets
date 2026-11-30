# Host tests

Date: 2026-11-30

The pure-C components were compiled and run on the host with MinGW GCC 6.3.0.
Commands are run from each component directory.

| Component | Build | Run |
|---|---|---|
| `mcu_rgb565_bmp` | PASS | ALL PASS |
| `mcu_text_paging` | PASS | ALL PASS |
| `mcu_breath_sync` | PASS | PASS (0 failures) |
| `mcu_avi_mjpeg` | PASS | AVI roundtrip all checks passed |
| `mcu_ringbuf` | PASS | ringbuf all checks passed |
| `mcu_static_pool` | PASS | ALL PASS |

Reproduce from a component directory, for example:

```powershell
cd components/mcu_breath_sync
gcc -std=c11 -Wall -Wextra -I include test/test_breath_sync.c src/breath_sync.c -o $env:TEMP/test_breath_sync.exe
& $env:TEMP/test_breath_sync.exe
```

`ota_engine` and `agent_debug` are ESP-IDF components and are compile-checked in the
source project (`s31_korvo_driver_demo`, ESP-IDF v6.1) rather than on the host.
