# AGENTS.md — Implementation Details

## Overview

`wsldockerbridge` bridges the WSL Docker Engine's Unix domain socket to a Windows Named Pipe so that Windows-native Docker CLI can talk to Docker running inside WSL.

**Flow:** WSL Docker (`/var/run/docker.sock`) → socat → localhost TCP port → Named Pipe (`\\.\pipe\docker_engine`) → Windows Docker CLI. Each pipe connection handles multiple HTTP requests via keep-alive; each request gets a fresh TCP connection to Docker.

## Architecture

```mermaid
flowchart LR
    A["Docker in WSL<br/>(/var/run/docker.sock)"] --> B["socat (wsl)<br/>TCP:2375"]
    B --> C["wsldockerbridge<br/>Named Pipe server"]
    C --> D["Windows<br/>Docker CLI"]
```

## Key Design Decisions

### Keep-Alive Aware Proxy

The bridge handles Docker CLI's keep-alive behaviour on the named pipe:
Docker CLI opens a pipe connection and keeps it alive across multiple
HTTP requests (request→response, request→response, …). The bridge
maintains one TCP connection per individual request (opening a fresh
socket to Docker for each request, closing it after the response drains).

- Each pipe connection runs one **bridge thread** that loops: read request →
  TCP connect → forward request → stream response back → detect the next
  keep-alive request (via `PeekNamedPipe` + 200ms drain timeout) and loop
  again, or disconnect.
- No separate relay threads — all forwarding is inline within the bridge
  thread's loop.
- The first response chunk is written to the pipe immediately (blocking
  recv→write) to beat Docker CLI's aggressive connection timeout.
- After the initial chunk, the TCP socket switches to non-blocking mode
  with a `select`-based drain loop that collects remaining data while
  watching for the client's next request (keep-alive) or disconnection
  (broken pipe).
- The bridge is protocol-agnostic — it forwards raw bytes without HTTP
  parsing or header injection.

This avoids all the problems of an HTTP-aware approach:
- No thread leaks from keep-alive — the bridge thread loops naturally on
  the same pipe until the client disconnects.
- No cache corruption from concurrent requests — each request gets its
  own TCP connection to Docker.

### socat Lifecycle

- On startup, the program checks if the target TCP port is already open. If so, it skips socat launch.
- Otherwise, it spawns `wsl socat TCP-LISTEN:<port>,bind=0.0.0.0,reuseaddr,fork UNIX-CONNECT:/var/run/docker.sock` as a hidden background process (`CREATE_NO_WINDOW`).
- It polls the port for up to `SOCAT_STARTUP_RETRIES` × `SOCAT_RETRY_DELAY_MS` (30 × 500ms = 15s) until socat is ready.
- If socat exits prematurely during startup, the program aborts.
- On shutdown (Ctrl-C or clean exit), socat is terminated via `TerminateProcess`.

### Threading Model

- **Main thread:** parses args, initialises Winsock, starts socat (if needed), spawns the pipe server thread, waits for the server's `g_ready_event` (so it can print "Ready" after the pipe is actually created), then blocks on `WaitForSingleObject(hSrv, INFINITE)`.
- **Pipe server thread:** loops creating and accepting named-pipe clients with `MAX_PIPE_INSTANCES` (unlimited). For each accepted client, it spawns a detached **bridge thread** and immediately goes back to accepting.
- **Bridge threads:** one per pipe client. Each runs a keep-alive loop:
  1. Read one HTTP request from the pipe (blocks until data arrives).
  2. Open a fresh TCP connection to Docker (`localhost:<port>`), with `TCP_NODELAY`.
  3. Forward the request to Docker over TCP.
  4. Read the first response chunk (blocking `recv`) and write it to the pipe immediately.
  5. Switch the TCP socket to non-blocking mode, then enter a `select`-based drain loop:
     - Collect any further response data from TCP and stream it to the pipe.
     - Every 50ms idle, check if the client has sent the next request (`PeekNamedPipe` with `DRAIN_TIMEOUT_MS`=200ms of no TCP data) — if so, set `keep_alive=1` and break the drain loop.
     - If the pipe is broken (client disconnected), set `ok=0` and exit.
     - If `recv` returns 0 (Docker closed the connection), exit the drain loop naturally.
  6. If `keep_alive`, loop back to step 1 to read the next request on the same pipe.
  7. If Docker closed (`recv==0`) or client disconnected, flush the pipe, close it, and exit the thread.

All threads are detached (handles closed after creation). The global `g_running` flag (interlocked) signals shutdown; the Ctrl-C handler sets it, signals `g_ready_event` (to unblock main if it's waiting), and pokes the pipe to unblock the accept loop.

## Key Constants

| Constant | Value | Meaning |
|---|---|---|
| `DEFAULT_PORT` | 2375 | Default TCP port for socat |
| `PIPE_NAME` | `\\.\pipe\docker_engine` | Named pipe path |
| `IO_BUF_SIZE` | 64 KB | Buffer for relay I/O |
| `SOCAT_STARTUP_RETRIES` | 30 | Max polls for socat ready |
| `SOCAT_RETRY_DELAY_MS` | 500 | Delay between socat polls |
| `MAX_PIPE_INSTANCES` | `PIPE_UNLIMITED_INSTANCES` | Max concurrent pipe clients |
| `DRAIN_TIMEOUT_MS` | 200 | Idle threshold before detecting keep-alive next request |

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
