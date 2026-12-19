# Terminal mode: `malgrind-cli`

The same package installs `malgrind-cli`, the engine with a localhost live page, for terminals and servers:

```bash
malgrind-cli devices          # list connected serial devices and debug probes (--probe checks for a running agent)
malgrind-cli run              # build your project with the agent, flash it, open the live flamegraph in the browser
malgrind-cli attach           # the board already runs the agent: just show it
malgrind-cli detect           # identify which chip is connected (resets the board)
malgrind-cli restore          # write back the backup `run` took before it flashed the agent
```

Everything is detected, and each choice is printed. Runs go into the same history the app shows.

| detected | how | override |
|---|---|---|
| serial device | the only USB serial device found (none or several: lists ids/paths/names or search hint) | `--device` (matches id, path, or name; `--port` is still accepted) |
| PlatformIO project | `.` or the only `firmware/*/platformio.ini` | `--project` |
| environment | the project's `default_envs` | `--env` |
| firmware ELF (function names) | the agent build, else the newest `.pio/build/*/firmware.elf` or `build/*.elf` matching the chip | `--elf` |
| viewer port | 8000, or the next free one | `--http-port` |

Also `--name`, `--no-open`, `--folded FILE` (folded stacks for `flamegraph.pl` / Speedscope), `--data-dir`, `--agent-dir`,
`--baud`, `--transport`, `--tx-pin`, `--rx-pin`, and `--telemetry-device` (`--telemetry-port`).
