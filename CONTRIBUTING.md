# Contributing

Issues and pull requests are welcome. Run the checks below before opening a pull request; CI runs the same on
Linux, macOS and Windows.

## Build from source

Prerequisites:

- **C++20 engine (`malgrind-cli`):** CMake >= 3.20 and a C++20 standard library with `<format>`:
  - **Linux:** GCC >= 13
  - **macOS:** Apple Clang 15+ (Xcode 15) or LLVM 17+ on macOS 13.3+
  - **Windows:** Visual Studio 2022 / MSVC Build Tools (17.8+) with C++20 `<format>`
- **Desktop app (`malgrind`):** Node (22 in CI) with `pnpm`, a Rust toolchain, and:
  - **Linux:** `libwebkit2gtk-4.1-dev`, `libxdo-dev`, `libssl-dev`, `libayatana-appindicator3-dev`, `librsvg2-dev`
  - **Windows:** Microsoft Edge WebView2 Runtime (built into Windows 11; bootstrapped by the installer on Windows 10)

```bash
# Engine and tests (no board needed)
cmake -B build && cmake --build build -j && ctest --test-dir build --output-on-failure

# Desktop app
cd app && pnpm install
pnpm test                                    # UI unit tests
pnpm check                                   # svelte-check
pnpm tauri dev                               # run the app (builds malgrind-cli sidecar first)
pnpm tauri build --bundles deb               # or --bundles dmg (macOS) / --bundles nsis (Windows)

# Portability & C++ share checks (run from repo root)
node scripts/check-portability.mjs
node scripts/cpp-share.mjs
```

`malgrind-cli` finds the agent sources next to itself (`agent-src` / app resources) or in `$MALGRIND_AGENT_DIR`; a source
build falls back to this repository.

## Releasing

One version for everything: the `VERSION` file. `scripts/version.mjs` writes it into the app, the Rust shell, and the lock
file (the C++ engine reads `VERSION` when it is built), and CI checks that they agree.

```bash
node scripts/version.mjs set 0.2.0          # or 0.2.0-rc.1 for a pre-release
git commit -am "release 0.2.0"
git tag -a v0.2.0 -m "0.2.0" && git push --follow-tags   # annotated: --follow-tags skips plain tags
```

Pushing the tag starts `.github/workflows/release.yml`: it verifies that the tag matches `v` + `VERSION`, builds the Linux
`.deb` (Ubuntu 24.04), macOS `.dmg` (Apple silicon), and Windows NSIS `.exe` (`windows-latest`) in parallel, smoke-tests
each package (version, `malgrind-cli` starts, and `agent/{esp32,stm32,rp2040}/{family.json,inject.py}` are present), and publishes all three
with `SHA256SUMS` as a GitHub Release. A tag with a dash is marked a pre-release; re-running the workflow replaces the files.

## Architecture

See [docs/architecture.md](docs/architecture.md) for how the pieces fit, the source layout, and how to add a chip family.
