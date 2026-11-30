# Repository Guidelines

Guidance for AI coding assistants working in this repository. Verified against the code; where docs and code disagree, the code wins.

## Project Overview

XiaoZhi (`xiaozhi-esp32`) is ESP-IDF C/C++ firmware for an MCP-based voice assistant on ESP32, ESP32-C3/C5/C6, ESP32-S3, ESP32-P4 and ESP32-S31 boards. One build targets exactly one board variant (`builds[].name` in that board's `config.json`). The device streams microphone audio (Opus) to a server over WebSocket or MQTT+UDP, plays returned TTS, and exposes device-side MCP tools (`self.*`) to the LLM. The server backend and the asset generator live in separate repositories.

- **SDK**: ESP-IDF >= 6.0.1 (enforced in `main/idf_component.yml`); use the `release/v6.1` branch, not the `v6.1` tag (`README.md`). IDF 5.x is unsupported; publishing a release requires >= 6.1.
- **Language**: GNU C++23 (`main/CMakeLists.txt`), exceptions and RTTI disabled (`sdkconfig.defaults`).
- **Version**: `PROJECT_VER` in the root `CMakeLists.txt` (`x.y.z`); release tag `v<x.y.z>`.

## Architecture & Data Flow

Layers, bottom to top: board hardware (`main/boards/<board>/`) -> `Board` interface and helpers (`main/boards/common/`) -> services (`main/audio/`, `main/protocols/`, `main/display/`, `main/led/`, `main/notify/`) -> `Application` (event loop + state machine) -> device MCP tools (`main/mcp_server.*`, `main/mcp_tools.cc`). Core modules depend only on the `Board` interface.

### Main loop and threading

- `app_main` (`main/main.cc`): `nvs_flash_init()` -> `Application::GetInstance().Initialize()` -> `Run()`, which never returns. `Run()` blocks on `xEventGroupWaitBits` over the `MAIN_EVENT_*` bits (`main/application.h`) in the `app_main` task (priority 10). There is no `esp_event` loop; bits coalesce and are serviced in a fixed order.
- Main task only: `Run()`, every `Application::Schedule()` callback, state-change effects, MCP tool bodies.
- Safe from any task: `Application::Schedule(std::function<void()>&&)`, the bit-setting `ToggleChatState()` / `StartListening()` / `StopListening()`, and `SetDeviceState()` (transition is atomic; effects apply later on main).
- Off the main task: protocol callbacks (`OnIncomingJson`, `OnIncomingAudio`, `OnNetworkError`) on the transport receive task; `AudioService` callbacks (`on_wake_word_detected`, `on_send_queue_available`, `on_playback_drained`, ...) on audio tasks; board network callbacks; `esp_timer` callbacks. `Application::Alert()` and `McpServer::ParseMessage()` execute directly in the caller's task.
- `Schedule()` is unbounded. A scheduled lambda capturing `this` of a destructible object must guard with an `alive_` flag or `weak_ptr` (see `MqttProtocol`).

### Startup

`Initialize()`: `Board::GetInstance()` -> `kDeviceStateStarting` -> display `SetupUI()` -> `AudioService::Initialize()/Start()` with callbacks -> assets check -> state listener -> 1 s clock timer -> `McpServer::AddCommonTools()/AddUserOnlyTools()` -> `board.StartNetwork()` (asynchronous). After the network connects, an activation task runs `CheckAssetsVersion -> CheckNewVersion` (OTA) `-> InitializeProtocol -> MAIN_EVENT_ACTIVATION_DONE`, then the device becomes `Idle`.

### Device state machine (`main/device_state_machine.*`)

All transitions go through `DeviceStateMachine::TransitionTo` via `Application::SetDeviceState()`. Same state is a no-op; anything not listed logs a warning and returns `false`.

| From | Allowed next |
|---|---|
| Unknown | Starting |
| Starting | WifiConfiguring, Activating |
| WifiConfiguring | Activating, AudioTesting |
| AudioTesting | WifiConfiguring |
| Activating | Upgrading, Idle, WifiConfiguring |
| Upgrading | Idle, Activating |
| Idle | Connecting, Listening, Speaking, Notifying, Activating, Upgrading, WifiConfiguring |
| Connecting | Idle, Listening |
| Listening | Speaking, Idle |
| Speaking | Listening, Idle |
| Notifying | Idle |
| FatalError | none (terminal) |

Conversation: `Idle -> Connecting -> Listening <-> Speaking -> Idle`. `Application::HandleStateChangedEvent` applies effects for the *current* state only; every change calls `Led::OnStateChanged()`.

### Protocol (`main/protocols/`)

- `Protocol` interface with `WebsocketProtocol` and `MqttProtocol` (MQTT control channel + AES-CTR UDP audio, optional `udp_probe.h` keepalive).
- Transport is chosen at **runtime** from the OTA response in `Application::InitializeProtocol()`: MQTT if `Ota::HasMqttConfig()`, else WebSocket, else MQTT with a warning. Connection settings come from the OTA check (`docs/ota.md`), not from Kconfig.
- Incoming JSON types handled in `Application::IncomingJson_`: `tts`, `stt`, `llm`, `mcp`, `notify`, `alert`, `system`, `custom` (needs `CONFIG_RECEIVE_CUSTOM_MESSAGE`). Outgoing `listen` / `abort` / `mcp` are built in `protocol.cc`; hello is built per transport.
- The `cJSON*` passed to `OnIncomingJson` is freed when the callback returns.

### Audio (`main/audio/`, `main/audio/README.md`)

- Uplink: codec -> `AudioInputTask` (10 ms frames) -> `AudioEngine::Feed()` -> encode queue -> `OpusCodecTask` -> send queue -> `on_send_queue_available` -> `Application` pops `PopPacketFromSendQueue()` -> `Protocol::SendAudio()`.
- Downlink: `OnIncomingAudio` -> `AudioService::PushPacketToDecodeQueue()` -> decode -> playback queue -> `AudioOutputTask` -> codec.
- Tasks: `audio_input` (priority 8), `audio_output` (4), `opus_codec` (2), plus the engine's own task. Queues are fixed-size `FixedQueue<T, N>`; encode/send queues drop the oldest frame instead of blocking. Opus: 16 kHz mono, 60 ms frames.
- Engine by target: `AfeAudioEngine` on S3/P4/S31, `LiteAudioEngine` elsewhere (`audio_service.cc`). `CONFIG_USE_AUDIO_PROCESSOR` enables AEC+VAD uplink (needs PSRAM on S3/P4/S31); `CONFIG_USE_DEVICE_AEC` needs a codec with `input_reference()`; `CONFIG_USE_SERVER_AEC` is experimental.
- Wake word is a user build option (`--wake-word`), never a board setting. `build.py` defaults to `nihaoxiaozhi` for zh-CN/zh-TW, `hiesp` otherwise, `disabled` on unsupported boards.

### Board abstraction (`main/boards/common/board.h`)

- `Board::GetInstance()` wraps the global `create_board()` that `DECLARE_BOARD(ClassName)` defines. CMake compiles exactly one board directory (`boards/${BOARD_DIR}/*.cc`, `*.c`, non-recursive), so a build contains exactly one `DECLARE_BOARD`.
- Optional capabilities: `GetBacklight()` and `GetCamera()` return `nullptr` by default (null-check them); `GetDisplay()` and `GetLed()` return static `NoDisplay` / `NoLed` (never null); `GetBatteryLevel()` and `GetTemperature()` return `bool`.
- Network base classes: `WifiBoard`, `Ml307Board`, `Nt26Board`, `DualNetworkBoard`, `EthernetBoard`, `RndisBoard` (S3/P4 only). `Ml307Board` / `Nt26Board` return `nullptr` from `GetAudioCodec()`, so subclasses must override it.

### MCP (`main/mcp_server.*`, `main/mcp_tools.cc`)

Common tools are registered in `McpServer::AddCommonTools()` (`mcp_tools.cc`), user-only tools in `AddUserOnlyTools()`, and board-specific tools in the board's `InitializeTools()` (a convention called from board constructors, not a `Board` virtual). Device -> server MCP traffic goes only through `Application::SendMcpMessage(raw_jsonrpc)`.

## Key Directories

| Path | Purpose |
|---|---|
| `main/application.*`, `main/device_state_machine.*`, `main/main.cc` | Event loop, state machine, entry point |
| `main/protocols/` | `Protocol` interface, WebSocket and MQTT+UDP transports |
| `main/audio/` | `AudioService`, `codecs/`, `engines/`, `wake_words/`, Ogg `demuxer/`, `fixed_queue.h` |
| `main/display/`, `main/led/`, `main/notify/` | Display hierarchy (LVGL, OLED, e-paper, emote), LEDs, notification player |
| `main/mcp_server.*`, `main/mcp_tools.cc` | Device-side MCP dispatch and common `self.*` tools |
| `main/ota.*`, `main/settings.*`, `main/system_info.*` | OTA/activation, NVS wrapper, device info JSON |
| `main/boards/common/` | `Board` interface, network base boards, button/knob/power-save/backlight/camera/PMIC/I2C helpers |
| `main/boards/<vendor>/<board>/` | One directory per board: `config.h`, `config.json`, `<name>_board.cc`, optional private drivers, `README.md` |
| `main/assets/` | `locales/<locale>/language.json` + `.ogg`, common sounds; `lang_config.h` is generated here |
| `main/Kconfig.projbuild`, `main/CMakeLists.txt`, `main/idf_component.yml` | Board choice, source/asset selection, managed dependencies |
| `partitions/v1/`, `partitions/v2/` | Partition tables; v2 adds the `assets` partition (default `v2/16m.csv`) |
| `sdkconfig.defaults`, `sdkconfig.defaults.<target>` | Tracked base defaults and target-only overrides |
| `scripts/` | `build.py` (canonical build entry), asset/language generators, release publishing, CI data |
| `scripts/tests/` | Host-side `unittest` suite |
| `docs/` | Protocol, board, MCP, OTA, style docs; `<name>_zh.md` mirrors `<name>.md` |
| `.github/workflows/` | `build.yml` (tests + build matrix), `release.yml`, `test-mcp.yml` |

## Development Commands

Run from the repo root. Build commands need a sourced ESP-IDF; `build.py` runs `$IDF_PATH/tools/idf.py`, so `idf.py` on `PATH` alone is not enough.

```sh
source $IDF_PATH/export.sh && idf.py --version

# Discovery (no IDF needed; lists variants for a fallback IDF version and warns)
python3 scripts/build.py --list-boards [--json]
python3 scripts/build.py --list-languages
python3 scripts/build.py --list-wake-words          # needs managed_components/

# Build one variant. Always pass --name for multi-variant boards: it prompts otherwise and exits 2 on non-tty stdin.
python3 scripts/build.py <board-dir> --name <variant> [--language zh-CN] [--wake-word <model>|disabled] [--zip]
python3 scripts/build.py all                        # every variant, sequentially

# Manual ESP-IDF flow (build.py never calls set-target; it passes -DIDF_TARGET -DBOARD_NAME -DSDKCONFIG_DEFAULTS to reconfigure)
idf.py build
idf.py -p <PORT> flash
idf.py -p <PORT> monitor
idf.py fullclean                                    # after switching SDK revisions
idf.py menuconfig                                   # edits sdkconfig

# Host tests
python3 -m unittest discover -s scripts/tests -v
python3 -m unittest discover -s scripts/tests -p test_mcp_server.py -v

# Format only touched C/C++ files
clang-format -i <files>
clang-format --dry-run -Werror <files>

# Release (maintainers; manual workflow, IDF >= 6.1)
gh workflow run release.yml --ref main -f publish=false
```

`build.py` side effects: regenerates `sdkconfig` (previous copy moved to `sdkconfig.old`), writes `build/` (one shared build dir; a different chip target triggers `idf.py fullclean`) and `build/xiaozhi-build.sdkconfig.defaults`, rewrites `IDF_TARGET` in `.vscode/settings.json` if present, and with `--zip` writes `releases/v<version>_<name>.zip`. It never modifies tracked `sdkconfig.defaults*`. Output: `build/merged-binary.bin`.

## Code Conventions & Common Patterns

### Formatting and naming

- `.clang-format`: Google base, 4-space indent, 100-column limit, attached braces, left pointer/reference alignment, sorted includes, access modifiers at -4.
- Files `snake_case.h` / `.cc`; classes `PascalCase` (`AudioService`, `WifiBoard`); methods `PascalCase` (`SetDeviceState`, `GetAudioCodec`); members `snake_case_`; constants and enumerators `kPascalCase` (`kDeviceStateIdle`, `kListeningModeAutoStop`); macros `UPPER_SNAKE`; `enum class` for new enums. Logging: `#define TAG "Name"` per `.cc` + `ESP_LOGx`.
- Identifiers and new comments in English (some legacy comments are Chinese). UI strings come from `Lang::Strings::*` / `Lang::Sounds::*` (generated `main/assets/lang_config.h`).

### Error handling

- No `throw`, `try`/`catch`, `dynamic_cast`, `typeid`.
- `ESP_ERROR_CHECK(x)` for must-succeed init; `bool` + `ESP_LOGE` for recoverable failures; `esp_err_t` for IDF-style APIs; `std::expected<T, std::string>` for tool and HTTP results (`return std::unexpected("reason")`; check before use, never unchecked `.value()`); `esp_system_abort` for invariant violations.
- RAII for IDF handles; raw pointers are non-owning. Build JSON text by appending to an owned string, not with `operator+` chains.
- `main/` compiles with `-Werror=frame-larger-than=1536 -Werror=vla -Werror=alloca`; do not raise task stacks to fit large locals.
- Audio paths: bounded `FixedQueue`s, drop-oldest, no repeated large allocations; add pools only after measurement.

### JSON and NVS

- Network input is untrusted: `cJSON_IsXxx` before reading; owned trees via `CJsonUniquePtr` / `CJsonStringUniquePtr` (`main/cjson_utils.h`); the `const cJSON*` in callbacks is borrowed. A `cJSON*` or `ImageContent*` returned from a tool transfers ownership to `McpTool::Call`.
- Settings go through `Settings("namespace", read_write)` (`main/settings.h`); getters return defaults when a key is missing, setters commit in the destructor. NVS keys survive firmware updates and there is **no migration framework**: renaming a key silently resets it to the default, so treat names as stable API. Namespaces: `wifi` (`ota_url`, `tavily_api_key`), `websocket` (`url`, `token`, `version`), `mqtt` (`endpoint`, `client_id`, `username`, `password`, `keepalive`, `publish_topic`), `assets` (`download_url`), `board` (device UUID).

### Wiring, state, callbacks

- No DI container: Meyer's singletons (`Application::GetInstance()`, `Board::GetInstance()`, `McpServer::GetInstance()`) plus `std::function` callbacks wired with `On*()` setters (`protocol_->OnIncomingJson(...)`, `audio_service_.on_wake_word_detected = ...`) or `DeviceStateMachine::AddStateChangeListener`.
- Copy callbacks under a lock, invoke them outside it.
- Gate optional code with `#if CONFIG_*`, `CONFIG_SOC_*`, `HAVE_LVGL`, and `CONFIG_IDF_TARGET_*` for chip differences; every `BOARD_TYPE_*` in Kconfig has `depends on IDF_TARGET_*`.

### Hard rules

- A build must export exactly one board factory through `DECLARE_BOARD(...)`.
- Never alter an existing board's pins or its `type` / `builds[].name` to support different hardware; add a uniquely named board directory or a `builds[]` variant. Board identity is reported to the OTA service, so existing identity must stay stable.
- Core code depends on `Board` interfaces, never on a concrete board class or a board `config.h` (`"config.h"` resolves to the selected board's file only under `main/boards/`).
- Treat camera, backlight, display, LED and battery as optional (null-check `GetCamera()` / `GetBacklight()`).
- Change runtime state only through `Application::SetDeviceState()`.
- Do not block the main loop or audio tasks; never send or block inside transport receive callbacks.
- Shared message semantics live in `Protocol`; verify WebSocket and MQTT/UDP whenever its contract changes.
- Do not manually edit generated or vendor output: `build/`, `releases/`, `managed_components/`, `components/`, `dependencies.lock`, `sdkconfig`, `sdkconfig.old`, `main/assets/lang_config.h`, `mmap_generate_*.h`. `sdkconfig.defaults*` are tracked source and are edited deliberately.
- `scripts/build.py` mutates local `sdkconfig` and `build/`; never assume `build/` still represents a previous target.

### Adding a board or variant

Chain: `config.json` -> `scripts/build.py` -> `main/Kconfig.projbuild` -> `main/CMakeLists.txt` -> board sources and `config.h`. Full walkthrough: `docs/custom-board.md`.

1. Create `main/boards/[vendor]-[model]/` (or `main/boards/<manufacturer>/<board>/`) with `config.h` (pins, `AUDIO_I2S_*`, `DISPLAY_*`), `config.json` (`type`, `target`, `builds[].name`, optional `manufacturer` equal to the vendor directory, `sdkconfig_append` only for real overrides), `<name>_board.cc` deriving from `WifiBoard` / `Ml307Board` / ... and ending with `DECLARE_BOARD(ClassName)`, and a `README.md`. `type` and `name` allow only lowercase letters, digits, `.` and `-`, and must be globally unique.
2. Add `config BOARD_TYPE_<NAME>` to `choice BOARD_TYPE` in `main/Kconfig.projbuild` with `depends on IDF_TARGET_<X>`.
3. Add the matching `elseif(CONFIG_BOARD_TYPE_<NAME>)` branch in `main/CMakeLists.txt` setting `BOARD_DIR`, `BUILTIN_TEXT_FONT`, `BUILTIN_ICON_FONT` and optional `DEFAULT_EMOJI_COLLECTION`. Entries are sorted and must match Kconfig 1:1 (test-pinned).
4. Variants of one hardware class are extra `builds[]` entries whose `sdkconfig_append` selects a Kconfig model symbol consumed by `#if CONFIG_LCD_*` / `CONFIG_OLED_*` blocks in `config.h`.
5. Never set language or wake-word symbols in `config.json` (test-pinned). Font names must be `font_noto_sans_basic_<px>_<bpp>`; emoji collections `noto-color-emoji_{32,64,128}` or `otto-gif` (older names in `docs/custom-board.md` are stale).
6. CI builds every variant of a board whose directory you touch; shared changes build the representative set in `scripts/ci/representative-variants.json`. A new chip target needs an entry there and an updated count in `scripts/tests/test_ci_selection.py`.

### Adding an MCP tool

Register in the board's `InitializeTools()` (board-specific) or `McpServer::AddCommonTools()` / `AddUserOnlyTools()` (generic). Names are typically `self.<group>.<name>`; duplicates are dropped with a warning.

```cpp
auto& server = McpServer::GetInstance();
server.AddTool(
    "self.audio_speaker.set_volume", "Set the volume of the audio speaker.",
    PropertyList({Property("volume", kPropertyTypeInteger, 0, 100)}),
    [](const PropertyList& properties) -> ReturnValue {
        Board::GetInstance().GetAudioCodec()->SetOutputVolume(properties["volume"].value<int>());
        return true;  // or: return std::unexpected("reason");
    });
```

Tool bodies run on the main task (`McpServer::DoToolCall` schedules them). `properties["x"].value<T>()` aborts on an undeclared name or wrong type, so declare every argument. A context-aware form takes `const McpRequestContext&` (`ContextToolCallback`). Details: `docs/mcp-usage.md`, `docs/mcp-protocol.md`.

## Important Files

| File | Role |
|---|---|
| `main/main.cc` | `app_main`: NVS -> `Application::Initialize()` -> `Run()` |
| `main/application.h` / `.cc` | Main loop, `MAIN_EVENT_*` bits, public API, `IncomingJson_` dispatch |
| `main/device_state_machine.cc` | Legal transitions |
| `main/boards/common/board.h` | `Board` interface, `DECLARE_BOARD`, `PowerSaveLevel`, `NetworkEvent` |
| `main/audio/audio_service.h` / `.cc` | Audio tasks, queues, callbacks |
| `main/protocols/protocol.h` / `.cc` | Transport-neutral API and message builders |
| `main/mcp_server.h`, `main/mcp_tools.cc` | `PropertyList`, `ReturnValue`, `ToolResult`, common tools |
| `main/cjson_utils.h`, `main/settings.h` | cJSON ownership helpers, NVS wrapper |
| `main/Kconfig.projbuild` | `BOARD_TYPE` choice, display / wake-word / AEC / language options |
| `main/CMakeLists.txt` | Board -> `BOARD_DIR` / fonts mapping, core `SOURCES`, compile flags, asset generation |
| `main/idf_component.yml` | Managed components and `idf >= 6.0.1` |
| `main/boards/<board>/config.json` | Board identity, target, variants |
| `scripts/build.py` | Canonical build entry; also imported by `publish_firmware.py` |
| `scripts/ci/representative-variants.json` | Variants CI builds for shared-code changes |
| `CMakeLists.txt` (root) | `PROJECT_VER` |

| Documentation | Authoritative for |
|---|---|
| `docs/custom-board.md` | Adding a board or variant |
| `docs/code_style.md` | C++ style, clang-format usage |
| `main/audio/README.md` | Audio architecture and constraints |
| `docs/websocket.md`, `docs/mqtt-udp.md` | Transport protocols |
| `docs/mcp-protocol.md`, `docs/mcp-usage.md` | Device MCP, registering IoT tools |
| `docs/ota.md` | OTA / activation HTTP contract (also supplies transport settings) |
| `docs/releasing.md` | Release process |
| `.github/workflows/build.yml` | CI matrix |

## Runtime/Tooling Preferences

- **Toolchain**: ESP-IDF `release/v6.1` (CI and `docker/firmware-builder` use `espressif/idf:release-v6.1`). After switching SDK revisions: `git submodule update --init --recursive` inside IDF, re-source `export.sh`, `idf.py fullclean`. CMake invokes `python` (not `python3`) for `scripts/gen_lang.py` and `scripts/build_default_assets.py`, so a `python` executable must exist.
- **Python**: 3.10+ (implied by test syntax; nothing declares it). No Node/Bun/npm, no `pyproject.toml`, no requirements file. Scripts under test are stdlib-only; `numpy` / `Pillow` / `packaging` are optional (only `test_spiffs_assets.py`, which skips without them). `scripts/versions.py` and `scripts/download_github_runs.py` need third-party packages and a gitignored `.env` and are not used by CI.
- **Dependencies**: all ESP-IDF components are resolved by the Component Manager into `managed_components/` at reconfigure. `dependencies.lock` is gitignored, so versions float within `~` / `^` constraints (`esp-sr` is the only `==` pin). There is no vendored `components/` directory.
- **Formatting**: `clang-format` with the repo `.clang-format` (`Standard: Latest`, needs a recent clang-format). Not enforced in CI; run it on touched files yourself.
- **Commits**: conventional-commit subjects in English with scopes (`fix(audio): ...`, `feat(board): ...`, `docs: ...`, `chore: bump firmware version to x.y.z`); PRs are usually squash-merged with `(#NNNN)` appended.
- **Deprecated**: `scripts/release.py` is a shim around `build.py`; do not use it.

## Testing & QA

- **Framework**: stdlib `unittest` only; no pytest, no coverage tooling, no `requirements.txt`. Run from the repo root: `python3 -m unittest discover -s scripts/tests -v`. CI runs the same command in `build.yml` (a failure cancels the build matrix) and in `release.yml`; `test-mcp.yml` runs `test_mcp_server.py` on MCP-path changes.
- **What the 24 `scripts/tests/test_*.py` modules cover**:
  1. Python logic of `scripts/build.py`, `build_default_assets.py`, `publish_firmware.py` and CI selection, loaded with `importlib.util.spec_from_file_location` and patched with `mock.patch.object`.
  2. Repository invariants as static assertions on `main/Kconfig.projbuild`, `main/CMakeLists.txt`, `config.json` files and board sources (Kconfig/CMake 1:1, target `sdkconfig.defaults` contain only overrides, no language or wake-word in `config.json`, ...). Adding a board or feature breaks pinned lists (representative variants, board names, protocol features): update them.
  3. Real C/C++ compiled on the host, either whole files with stub headers in a temp dir (`test_mcp_server.py`, `test_assets.py`) or functions spliced out by signature and brace counting next to hand-written fakes (`test_power_save_timer.py`, `test_lcd_emotion_visibility.py`). Compile once per class in `setUpClass`, one scenario per test; Python asserts on return code and stderr.
- **Host prerequisites**: `c++` / `cc` (C++23-capable), `libcjson-dev`, `libmbedtls-dev`, OpenSSL dev + `pkg-config` (one test), `git` / `bash`, and a `python` executable on `PATH` (`test_ci_selection.py` runs the `build.yml` selection shell, which calls `python`, not `python3`; without it the `WorkflowDiffTests` cases error). Other missing tools make tests **skip, not fail**: read the `skipped` count before trusting a green run.
- **Adding a test**: `scripts/tests/test_<subject>.py`, `ROOT = Path(__file__).resolve().parents[2]`, stdlib only; tests never fetch dependencies or modify `managed_components/`. `docker/firmware-builder/test_firmware_builder.py` is outside discovery.
- **Hardware validation is separate**: a successful build is not hardware validation.
  - Board-only change: build the affected variants and smoke-test the hardware.
  - Core, common-board, audio, protocol, display, Kconfig, CMake or dependency change: host tests plus builds of representative affected chip and network paths.
  - Protocol change: verify WebSocket and MQTT/UDP.
  - Audio change: capture, playback, wake/VAD, interruption, reconnect and applicable AEC modes.
  - UI/assets change: no-display, OLED and LVGL paths; the assets pack must fit its partition (`build_default_assets.py --max_size`).
