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

### Streaming Response Delivery (The "Timeout" Problem)

Docker CLI's named-pipe behaviour is the reason this tool exists:
1. Docker CLI opens the named pipe, writes the request, and immediately disconnects.
2. The CLI has a short timeout waiting for a response; if the upstream Docker Engine takes too long, the CLI times out before the response arrives.
3. On the next connection, the CLI re-sends the same request — expecting the prior response.

The bridge solves this by **streaming** the response instead of buffering it:

- After receiving the first chunk of the response from Docker (blocking `recv`), the bridge thread **immediately writes it to the pipe** before waiting for more data. As long as Docker responds within the CLI's timeout window, this first chunk lands on the pipe in time and the client gets its response on the first attempt.
- The bridge then switches the socket to non-blocking mode and drains the remaining response data, streaming each additional chunk to the pipe as it arrives (checking every 50ms, up to `DRAIN_TIMEOUT_MS` = 200ms of silence before stopping).
- If the pipe client disconnects mid-stream, the bridge switches to accumulation mode: it continues reading and buffering the response, then **caches** the complete accumulated data for the next retry.

### Response Cache (The "Retry" Fallback)

Even with streaming, the pipe client may still disconnect before the first chunk arrives (e.g. slow Docker Engine, or re-sending a request from a previous timeout). A single-entry cache bridges this gap:

- Each bridge thread first checks the cache (**fast path**). If there's a cached response, it delivers it immediately without connecting to TCP.
- If the fast-path delivery also fails, the response is re-cached and the thread falls through to the normal TCP flow.
- After a successful streamed delivery, no caching occurs — the cache is only populated when a bridge thread couldn't finish delivering to the pipe.
- The cache is guarded by `CRITICAL_SECTION g_cache_lock`.

### socat Lifecycle

- On startup, the program checks if the target TCP port is already open. If so, it skips socat launch.
- Otherwise, it spawns `wsl socat TCP-LISTEN:<port>,bind=0.0.0.0,reuseaddr,fork UNIX-CONNECT:/var/run/docker.sock` as a hidden background process (`CREATE_NO_WINDOW`).
- It polls the port for up to `SOCAT_STARTUP_RETRIES` × `SOCAT_RETRY_DELAY_MS` (30 × 500ms = 15s) until socat is ready.
- If socat exits prematurely during startup, the program aborts.
- On shutdown (Ctrl-C or clean exit), socat is terminated via `TerminateProcess`.

### Threading Model

- **Main thread:** parses args, initialises Winsock and the response cache, starts socat (if needed), spawns the pipe server thread, waits for the server's `g_ready_event` (so it can print "Ready" after the pipe is actually created), then blocks on `WaitForSingleObject(hSrv, INFINITE)`.
- **Pipe server thread:** loops creating and accepting named-pipe clients with `MAX_PIPE_INSTANCES` (unlimited). For each accepted client, it spawns a detached **bridge thread** and immediately goes back to accepting.
- **Bridge threads:** one per client connection. Each:
  1. Checks the cache and tries to deliver a cached response (fast path).
  2. Reads the HTTP request from the pipe.
  3. Connects to the Docker Engine over TCP, forwards the request.
  4. Receives the first chunk (blocking) and writes it to the pipe immediately.
  5. Switches the socket to non-blocking and drains remaining data, streaming each chunk to the pipe.
  6. If delivery fails at any point, accumulates the full response and caches it.

All threads are detached (handles closed after creation). The global `g_running` flag (interlocked) signals shutdown; the Ctrl-C handler sets it, signals `g_ready_event` (to unblock main if it's waiting), and pokes the pipe to unblock the accept loop.

## Key Constants

| Constant | Value | Meaning |
|---|---|---|
| `DEFAULT_PORT` | 2375 | Default TCP port for socat |
| `PIPE_NAME` | `\\.\pipe\docker_engine` | Named pipe path |
| `IO_BUF_SIZE` | 64 KB | Buffer for request/response I/O |
| `SOCAT_STARTUP_RETRIES` | 30 | Max polls for socat ready |
| `SOCAT_RETRY_DELAY_MS` | 500 | Delay between socat polls |
| `MAX_PIPE_INSTANCES` | `PIPE_UNLIMITED_INSTANCES` | Max concurrent pipe clients |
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