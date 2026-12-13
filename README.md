# UltraAgent C++

UltraAgent C++ is a Windows terminal interface for an agent-style conversation. The public build connects to a **local loopback sample service** over HTTP and server-sent events. It includes a native TUI, editable prompt composer, conversation history, and test fixtures for protocol and terminal behavior.

This repository does not include a hosted model connection. The public executable requires `--sample-url` and `--no-tools`; its browser, workspace editing, and agent coordination source paths are present for study but are not enabled in sample mode.

## Features

- Native terminal interface with a conversation view, prompt editing, compact layout, and keyboard shortcuts.
- Local HTTP/SSE response streaming with bounded response sizes and explicit loopback URL validation.
- Conversation history saved in the workspace with redaction of common credential patterns.
- Agent coordination, workspace editing, browser, and command modules retained as source components. They are not callable through the public sample transport.
- Unit tests and Windows integration tests, including an HTTP fixture and a ConPTY smoke test.

## Architecture

`main.cpp` parses options and starts the runtime. `terminal.cpp` owns the Windows console interface and composes conversation events. `runtime.cpp` coordinates conversation state and tool calls. `model_protocol.cpp` parses streamed messages. `sample_transport.cpp` sends requests only to a validated `127.0.0.1` endpoint. `history.cpp` persists and recalls conversation entries. These modules are built together by CMake as one executable plus a protocol library.

## Build and test

Requirements: Windows, Visual Studio 2022 with C++ build tools, CMake 3.23+, and Python 3 for the integration tests.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

The tests start a local HTTP fixture for sample transport and exercise the TUI in a Windows ConPTY. The executable also supports `--self-test`. For an interactive session, supply your own compatible service on `127.0.0.1`, then run `ultraagent-cpp.exe --sample-url http://127.0.0.1:PORT/api/frame/sample/call?org=ORG --no-tools`. The local service credentials are read from `ULTRAAGENT_SAMPLE_SLUG` and `ULTRAAGENT_SAMPLE_TOKEN`.

The sample endpoint expects a service that accepts a POST containing the configured slug and token and returns compatible streamed messages. The test fixture in `test_sample_transport.py` demonstrates that contract. The terminal can launch without a running service, but submitting a prompt requires one.

## Source map

| Path | Purpose |
| --- | --- |
| `terminal.cpp`, `terminal_composer.hpp`, `tui_layout.hpp` | Native terminal interface, text editing, and layout |
| `runtime.cpp`, `collaboration.hpp`, `workspace.cpp` | Agent runtime and workspace primitives; unavailable in sample mode |
| `sample_transport.cpp`, `model_protocol.cpp` | Local HTTP/SSE transport and response parsing |
| `history.cpp` | Persistent conversation history with sensitive string redaction |
| `test_*.cpp`, `test_*.py` | Unit and Windows integration tests |

## Limitations and source boundaries

This is a source-only Windows build. It does not ship a model, hosted API connection, compiled executable, or deployable local service. The public sample mode disables tool use and cannot perform agent actions. The repository excludes workspace histories, credentials, logs, downloaded content, and unrelated projects.

`third_party/json.hpp` is nlohmann JSON 3.12.0, by Niels Lohmann and contributors, under the MIT license. Its license text is at `third_party/LICENSE.nlohmann-json`.
