# AGENTS.md — Implementation Details

## Overview

`wsldockerbridge` bridges the WSL Docker Engine's Unix domain socket to a Windows Named Pipe so that Windows-native Docker CLI can talk to Docker running inside WSL.

**Flow:** WSL Docker (`/var/run/docker.sock`) → socat TCP bridge → localhost TCP port → Named Pipe (`\\.\pipe\docker_engine`) → Windows Docker CLI.

## Architecture

```mermaid
flowchart LR
    A["Docker in WSL<br/>(/var/run/docker.sock)"] --> B["socat (wsl)<br/>TCP:2375"]
    B --> C["wsldockerbridge<br/>Named Pipe server"]
    C --> D["Windows<br/>Docker CLI"]
```

## Key Design Decisions

### Request/Response Caching (The "Retry" Problem)

Docker CLI's named-pipe behavior is the reason this tool exists:
1. Docker CLI opens the named pipe, writes the request, and immediately disconnects.
2. The upstream Docker Engine may not have replied yet by the time the client disconnects.
3. On the next connection, the CLI re-sends the same request — expecting the prior response.

The cache bridges this gap:
- When a bridge thread gets a complete response from Docker but fails to deliver it to the pipe client (client already disconnected), it **caches** the response.
- The next bridge thread first checks the cache (fast path). If there's a cached response, it delivers it immediately without touching TCP.
- If the fast-path delivery also fails, the response is re-cached and the thread falls through to the normal flow.
- Cache is single-entry (one response at a time), guarded by `CRITICAL_SECTION g_cache_lock`.

### Complete Response Reading

`read_full_response()` does not just call `recv()` once. After the first blocking recv, it switches the socket to non-blocking mode and drains all data arriving within `DRAIN_TIMEOUT_MS` (200ms), checking every 50ms. This ensures chunked transfer-encoded HTTP responses are fully gathered before delivery/caching.

### socat Lifecycle

- On startup, the program checks if the target TCP port is already open. If so, it skips socat launch.
- Otherwise, it spawns `wsl socat TCP-LISTEN:<port>,bind=0.0.0.0,reuseaddr,fork UNIX-CONNECT:/var/run/docker.sock` as a hidden background process.
- It polls the port for up to `SOCAT_STARTUP_RETRIES` × `SOCAT_RETRY_DELAY_MS` (30 × 500ms = 15s) until socat is ready.
- If socat exits prematurely during startup, the program aborts.
- On shutdown (Ctrl-C or clean exit), socat is terminated via `TerminateProcess`.

### Threading Model

- **Main thread:** sets up Winsock, starts socat (if needed), spawns the pipe server thread, then blocks on `WaitForSingleObject`.
- **Pipe server thread:** loops accepting named-pipe clients. For each client, it spawns a **bridge thread** and immediately goes back to accepting.
- **Bridge threads:** one per client connection. Each reads the request, forwards to TCP, reads the response, and delivers or caches it.

All threads are detached (handles closed after creation). The global `g_running` flag (interlocked) signals shutdown; the Ctrl-C handler sets it and pokes the pipe to unblock the accept loop.

## Key Constants

| Constant | Value | Meaning |
|---|---|---|
| `DEFAULT_PORT` | 2375 | Default TCP port for socat |
| `PIPE_NAME` | `\\.\pipe\docker_engine` | Named pipe path |
| `IO_BUF_SIZE` | 64 KB | Buffer for request/response I/O |
| `SOCAT_STARTUP_RETRIES` | 30 | Max polls for socat ready |
| `SOCAT_RETRY_DELAY_MS` | 500 | Delay between socat polls |
| `DRAIN_TIMEOUT_MS` | 200 | Max wait for additional response data |

## Build

```bash
cmake -B build && cmake --build build
```

- **MSVC:** `/W3` warnings enabled. Requires Visual Studio with C++ desktop workload.
- **MinGW / GCC:** `-Wall -Wextra` enabled.
- Only link dependency: `ws2_32` (Windows Sockets).

Binary outputs to `out/<config>/wsldockerbridge.exe` (or `out/wsldockerbridge.exe` for single-config generators like MinGW Makefiles).

## File Layout

```
src/main.c          — Entire program (single translation unit)
CMakeLists.txt      — CMake build definition
README.md           — User-facing documentation
AGENTS.md           — This file (implementation notes for AI agents)
build/              — Build output directory (generated, gitignored)
```