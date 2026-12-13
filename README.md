# UltraAgent C++

UltraAgent C++ is a Windows terminal interface for an agent-style conversation. The public build connects to a **local loopback sample service** over HTTP and server-sent events. It includes a native TUI, editable prompt composer, conversation history, and test fixtures for protocol and terminal behavior.

This repository does not include a hosted model connection. The public executable requires `--sample-url` and `--no-tools`; its browser, workspace editing, and agent coordination source paths are present for study but are not enabled in sample mode.

## Features

- Native terminal conversation view with prompt editing, history navigation, a compact layout, and an agent overview. The composer handles UTF-16 surrogate pairs and word-level movement without splitting a character.
- Local HTTP/SSE streaming. The client accepts only a validated `127.0.0.1` URL, checks the response content type, and processes complete `data:` lines even when network reads split a UTF-8 character.
- Persistent conversation history in `.ultraagent/history.json` within the selected workspace. The history store trims entries and redacts several common credential patterns; `--no-history` disables disk persistence.
- Separate runtime, workspace edit, browser, command, and agent coordination modules. These modules compile and have source-level tests, but the public sample transport does not expose tools.
- Unit and integration tests for runtime behavior, protocol normalization, editing, terminal layout, local streaming, and native ConPTY input.

## Architecture

`main.cpp` parses options and starts the runtime. `terminal.cpp` owns the Windows console interface and consumes runtime events. `runtime.cpp` manages tasks, event queues, and model work. `model_protocol.cpp` builds instructions and normalizes model events. `sample_transport.cpp` sends a text-only request to a validated local endpoint and converts streamed text events into runtime deltas. `history.cpp` persists conversation entries. CMake builds one executable and a static protocol library.

```mermaid
flowchart LR
    Person[Terminal input] --> TUI[Terminal and composer]
    TUI --> Runtime[Runtime task and event queues]
    Runtime --> Model[Model session]
    Model --> Transport[Local sample transport]
    Transport <-->|HTTP POST and SSE| Service[Compatible service on 127.0.0.1]
    Runtime <--> History[Workspace history store]
    Runtime --> TUI
```

The source also defines browser, command, workspace edit, and agent coordination components. The public entry point requires `--no-tools`, so the request path above cannot call them. The model protocol library includes additional response handling logic that is exercised by its unit tests; the local sample service uses the narrower text-only contract below.

## Build and test

Requirements: Windows, Visual Studio 2022 with C++ build tools, CMake 3.23+, and Python 3 for the integration tests.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

The executable also supports `--self-test`. The eight CTest targets are `runtime`, `tui-layout`, `model-protocol`, `tui-composer`, `tui-command`, `collaboration`, `sample-transport`, and `tui-conpty`. The two integration targets start a local HTTP fixture and exercise the TUI in a Windows ConPTY.

## Running with a local service

Supply a compatible HTTP/SSE service on `127.0.0.1`, set its slug and token in your own environment, then launch the executable:

```powershell
$env:ULTRAAGENT_SAMPLE_SLUG = '<local service slug>'
$env:ULTRAAGENT_SAMPLE_TOKEN = '<local service token>'
.\build\Release\ultraagent-cpp.exe --workspace . --sample-url 'http://127.0.0.1:PORT/api/frame/sample/call?org=ORG' --no-tools
```

`PORT` must be between 1 and 65535. `ORG` accepts letters, digits, underscores, hyphens, and periods. An optional `ULTRAAGENT_SAMPLE_TIER` defaults to `default`; `--model` adds a model name to the request payload. `--task` can submit a prompt from the command line. The sample mode rejects `--system-prompt` and any launch without `--no-tools`.

The service receives a JSON POST with `slug`, `token`, `modelTier`, and `messages`. The first message contains the instructions and context; later messages carry conversation text. It must return HTTP 200 with `Content-Type: text/event-stream` and at least one `text` event followed by a `done` event:

```text
data: {"type":"text","text":"Hello from the local service."}

data: {"type":"done"}
```

```mermaid
sequenceDiagram
    participant UI as Terminal
    participant RT as Runtime
    participant ST as Sample transport
    participant LS as Local service
    UI->>RT: Submit text prompt
    RT->>ST: Build text-only request
    ST->>LS: HTTP POST to 127.0.0.1
    LS-->>ST: SSE text events
    ST-->>RT: Response text deltas
    RT-->>UI: Render streamed reply
    LS-->>ST: SSE done event
    ST-->>RT: Response completed
```

The fixture in `test_sample_transport.py` is the executable contract reference. It also checks malformed events, wrong content types, redirects, missing credentials, parallel tasks, and history across prompts. The terminal can open without a running service; sending a prompt requires one. The transport caps JSON requests at 225,000 bytes, reply text at 1 MiB, and total stream data at 4 MiB.

## Source map

| Path | Purpose |
| --- | --- |
| `main.cpp` | CLI options, startup checks, and executable self-tests |
| `terminal.cpp`, `terminal_composer.hpp`, `tui_layout.hpp` | Console rendering, text editing, and layout |
| `runtime.cpp`, `collaboration.hpp` | Task state, agent coordination, and event delivery |
| `sample_transport.cpp`, `model_protocol.cpp` | Local HTTP/SSE transport and model message handling |
| `history.cpp` | Persistent conversation history and pattern-based redaction |
| `workspace.cpp`, `browser.cpp`, `command.cpp` | Tool implementations compiled but unavailable through public sample mode |
| `test_*.cpp`, `test_*.py` | Unit and Windows integration tests |

## Limitations and source boundaries

This is a source-only Windows build. It does not ship a model, hosted API connection, compiled executable, or deployable local service. The public sample mode disables tool use and cannot perform agent actions. Its history redaction covers common patterns, not every possible secret; avoid storing sensitive prompts if that matters to your use. The repository excludes workspace histories, credentials, logs, downloaded content, and unrelated projects.

`third_party/json.hpp` is nlohmann JSON 3.12.0, by Niels Lohmann and contributors, under the MIT license. Its license text is at `third_party/LICENSE.nlohmann-json`.
