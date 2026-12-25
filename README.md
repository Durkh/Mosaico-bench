# Bench companion

Firmware that turns an ESP-Mosaico into a serial adapter with a memory: it records a
target board's console from power-on and shows it on its own screen and on a web page,
where you can also type into the target.

**This firmware has not been run on hardware yet.** It is tested on a PC only. Do section 0
of the [hardware acceptance checklist](docs/hardware-acceptance.md) before connecting any
wire.

The wire to the target's RX (GPIO10, header pin 8) is connected last, with the target already
on. GND (pin 20) and the target's TX (pin 6) are enough to read.

- [User guide](docs/user-guide.md): wiring, connecting, the page and the screen, limits
- [Hardware acceptance](docs/hardware-acceptance.md): what remains to be checked, and how

## Build, simulate and install

From the workspace root:

```sh
python3 mosaico.py project sim --project projects/bench_companion --interactive
python3 mosaico.py iris system-update --project projects/bench_companion
```

The second command builds and installs. Run `python3 mosaico.py recover` before the first
install only on a blank or unverified device. `iris app-update` is enough for later changes
to code alone, with the same partition table and resources.

The build warns that the image does not fit the partition `vibe_mode`. That is expected:
the application goes into `main_app`, and Vibe Mode's own firmware stays where it is.

To add an Iris UART link, run from the generated project directory with ESP-IDF
activated:

```sh
idf.py -B build-uart -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.application.defaults;sdkconfig.uart.defaults" build
```

For USB Serial/JTAG, replace `uart` with `usj` in the build directory and overlay
filename. These optional overlays retain the default transports. UART uses the
UART0 console pins at 115200 baud. Separate build directories keep each generated
`sdkconfig` independent; changing defaults does not override an existing config.

## Components

`main` creates these and connects them. None of them depends on `main`; each has a README
with its contract.

| Component | Responsibility |
| --- | --- |
| [`app_record`](components/app_record/README.md) | The recording: a ring of entries, any number of readers |
| [`app_uart`](components/app_uart/README.md) | The serial port to the target |
| [`app_auth`](components/app_auth/README.md) | PIN and sessions |
| [`app_net`](components/app_net/README.md) | Saved network or own network |
| [`app_web`](components/app_web/README.md) | Web server and page |
| [`app_text`](components/app_text/README.md) | Serial output as rows of plain text |
| [`app_panel`](components/app_panel/README.md) | Device screen, also in the simulator |
| [`app_display`](components/app_display/README.md) | Display and touch hardware for the screen |
| [`app_config`](components/app_config/README.md) | Reads the Wi-Fi network saved by Vibe Mode |

## Tests

```sh
cmake -S tests/host -B build/host && cmake --build build/host -j8 && ctest --test-dir build/host
python3 tools/fetch_web_deps.py && node --test tests/web/
```

The second line needs Node 18 or later and Chrome. `tools/soak.mjs` checks a real device for
lost output; see the acceptance checklist.

## Conventions

When adding behavior, keep `main` as a composition root. Add cohesive `app_*`
components only for independent responsibilities, declare public/private CMake
dependencies explicitly, and keep the graph acyclic. Avoid cross-module globals;
pass handles, context and value snapshots. Keep each public API comment within
three lines, describing its purpose and key preconditions/results. Put detailed
ownership, lifecycle, threading and timeout contracts in the component README;
document units and ranges beside fields.
Third-party dependencies retain upstream names. Pins and workspace overrides live
in `main/idf_component.yml` and the root CMake configuration. Apply local patches
in a dedicated dependency checkout and select it with `override_path`; never edit
`managed_components/` in place.

Projects created with older templates may need to register their local Iris
checkout explicitly so ESP-IDF trusts its `idf.py` extension. Before
`include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/mosaico_idf_project.cmake")`, add:

```cmake
set(MOSAICO_ESP_IRIS_ROOT "${MOSAICO_UTILS_ROOT}/ESP-Iris")
list(APPEND EXTRA_COMPONENT_DIRS "${MOSAICO_ESP_IRIS_ROOT}/components/esp_iris")
```

For a separate Iris checkout, set `MOSAICO_ESP_IRIS_ROOT` to its actual path,
matching `main/idf_component.yml`. Then run `idf.py reconfigure` in the activated
ESP-IDF environment and retry `mosaico.py iris system-update` from the workspace.

Git, editor and hook entry files stay at the root; format rules, project policy
and setup instructions live in `tools/quality/`. See its README to enable hooks.
The `tools/quality/policy.json` prefix rule checks local application component names.
Architecture and API semantics also require code review; formatter/static-analysis
success alone does not establish those contracts.
