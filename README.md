# WSLDockerBridge

Bridge the WSL Docker Engine's Unix socket to a Windows Named Pipe, so the Windows-native Docker CLI can talk to Docker running inside WSL.

## How It Works

```mermaid
flowchart LR
    A["Docker in WSL<br/>(/var/run/docker.sock)"] -->|"socat"| B["TCP :2375"]
    B -->|"wsldockerbridge"| C["Named Pipe<br/>\\\\.\\pipe\\docker_engine"]
    C -->|"docker.exe"| D["Windows Docker CLI"]
```

1. **Check TCP port.** If port 2375 is not open, launch `wsl socat` to expose Docker's Unix socket on that port.
2. **Listen on Named Pipe.** Accept clients on `\\.\pipe\docker_engine`, the pipe that Docker CLI on Windows expects.
3. **Bridge requests.** Each incoming request is forwarded to the Docker Engine over TCP, and the response is sent back to the pipe client.

A **response cache** handles Docker CLI's aggressive connect/disconnect pattern: if the CLI disconnects before the Docker daemon replies, the response is cached and delivered on the next connection.

## Usage

```
wsldockerbridge.exe [-v] [port]
```

| Argument | Description |
|---|---|
| `-v`, `--verbose` | Enable debug output to stderr |
| `-h`, `--help` | Print usage and exit |
| `port` | TCP port for the Docker socket relay (default: `2375`) |

The program runs in the foreground. Press **Ctrl+C** to stop.

## Requirements

- **Windows 10+** (or Windows Server 2016+)
- **WSL** with Docker Engine installed and running
- **socat** available inside WSL (`sudo apt install socat`)
- **CMake 3.10+** and a C compiler (MSVC or MinGW) to build

## Build

```bash
# Configure and build (outputs to build/ directory)
cmake -B build && cmake --build build
```

### MSVC (Visual Studio)

Run from a **Developer Command Prompt** or **Developer PowerShell**:

```bash
cmake -B build
cmake --build build --config Release
```

The binary will be at `out\Release\wsldockerbridge.exe`.

### MinGW / GCC

```bash
cmake -B build -G "MinGW Makefiles"
cmake --build build
```

The binary will be at `out\wsldockerbridge.exe`.

## Docker CLI Configuration

Verify the Docker CLI uses the named pipe (this is the default on Windows):

```powershell
docker info
```

If Docker is configured to use a different endpoint, set:

```powershell
$env:DOCKER_HOST = "npipe:////./pipe/docker_engine"
```

## License

MIT