/**
 * wsldockerbridge  --  Bridge WSL Docker Unix Socket to Windows Named Pipe
 *
 * Flow:
 *   1. Check TCP <port>, start wsl socat if needed.
 *   2. Accept clients on \\.\pipe\docker_engine.
 *   3. Each bridge thread:
 *      a) Try to deliver a previously-cached response first (fast path).
 *      b) Otherwise, read the request, forward it to the Docker Engine
 *         over TCP, then STREAM the response to the pipe as chunks
 *         arrive.  If the pipe client disconnects mid-stream, the
 *         remainder is collected and cached for the next retry.
 *
 * This model works around Docker CLI's behaviour of opening a named
 * pipe, writing a request, and quickly timing out before the WSL
 * Docker Engine can reply.  By writing the first response chunk to
 * the pipe immediately (rather than buffering the whole response),
 * we beat the CLI timeout on the first attempt whenever Docker
 * responds within the timeout window.
 *
 * Build:          cmake -B build && cmake --build build
 */

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma comment(lib, "ws2_32.lib")

/* ================================================================== */
/* Constants                                                           */
/* ================================================================== */

#define DEFAULT_PORT           2375
#define PIPE_NAME              "\\\\.\\pipe\\docker_engine"
#define IO_BUF_SIZE            (64 * 1024)
#define SOCAT_STARTUP_RETRIES  30
#define SOCAT_RETRY_DELAY_MS   500
#define MAX_PIPE_INSTANCES     PIPE_UNLIMITED_INSTANCES
#define DRAIN_TIMEOUT_MS       200       /* wait up to 200ms for more data */

/* ================================================================== */
/* Global state                                                       */
/* ================================================================== */

static volatile LONG g_running     = 1;
static HANDLE        g_socat_proc  = NULL;
static HANDLE        g_ready_event = NULL;
static DWORD         g_port        = DEFAULT_PORT;
static int           g_verbose     = 0;

/* ================================================================== */
/* Response cache -- shared between bridge threads                      */
/* ================================================================== */

static CRITICAL_SECTION g_cache_lock;
static BYTE            *g_cached_data = NULL;
static DWORD            g_cached_len  = 0;

/* ================================================================== */
/* Logging                                                            */
/* ================================================================== */

#define LOG(fmt, ...) fprintf(stderr, "[*] " fmt "\n", ##__VA_ARGS__)
#define ERR(fmt, ...) fprintf(stderr, "[!] " fmt "\n", ##__VA_ARGS__)
#define DBG(fmt, ...) do { if (g_verbose) fprintf(stderr, "[-] " fmt "\n", ##__VA_ARGS__); } while(0)

/* ================================================================== */
/* Hex dump helper (verbose mode)                                      */
/* ================================================================== */

static void dump_data(const char *label, const BYTE *data, DWORD len)
{
    if (!g_verbose || !data || len == 0) return;

    fprintf(stderr, "[-] --- %s (%lu bytes) ---\n", label, len);
    fwrite(data, 1, len, stderr);
    fprintf(stderr, "\n[-] --- end %s ---\n", label);
}

/* ================================================================== */
/* Forward declarations                                                */
/* ================================================================== */

static BOOL WINAPI ctrl_handler(DWORD ctrl_type);
static void print_usage(const char *prog);
static int  parse_args(int argc, char **argv);
static int  tcp_port_is_open(DWORD port);
static int  start_socat(DWORD port);
static void stop_socat(void);
static void cache_put(BYTE *data, DWORD len);
static int  cache_get(BYTE **data, DWORD *len);
static DWORD WINAPI pipe_server_thread(LPVOID param);
static DWORD WINAPI bridge_thread(LPVOID param);

/* ================================================================== */
/* Ctrl-C handler                                                      */
/* ================================================================== */

static BOOL WINAPI ctrl_handler(DWORD ctrl_type)
{
    (void)ctrl_type;
    InterlockedExchange(&g_running, 0);
    if (g_ready_event) SetEvent(g_ready_event);
    HANDLE h = CreateFileA(PIPE_NAME, GENERIC_READ, 0, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    return TRUE;
}

/* ================================================================== */
/* Usage / args                                                        */
/* ================================================================== */

static void print_usage(const char *prog)
{
    fprintf(stderr, "wsldockerbridge  --  Bridge WSL Docker socket to Named Pipe\n"
                    "Usage: %s [-v] [port]\n", prog);
}

static int parse_args(int argc, char **argv)
{
    int pos = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i],"-v")==0 || strcmp(argv[i],"--verbose")==0) g_verbose=1;
        else if (strcmp(argv[i],"-h")==0||strcmp(argv[i],"--help")==0)
            { print_usage(argv[0]); exit(0); }
        else if (argv[i][0]=='-') { fprintf(stderr,"Unknown: %s\n",argv[i]); return -1; }
        else {
            if (pos++>0) return -1;
            char *e; long p=strtol(argv[i],&e,10);
            if (*e||p<1||p>65535) return -1;
            g_port=(DWORD)p;
        }
    }
    return 0;
}

/* ================================================================== */
/* TCP port check                                                      */
/* ================================================================== */

static int tcp_port_is_open(DWORD port)
{
    SOCKET s=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
    if (s==INVALID_SOCKET) return 0;
    struct sockaddr_in a; memset(&a,0,sizeof(a));
    a.sin_family=AF_INET; a.sin_port=htons((u_short)port);
    a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    int ok=(connect(s,(struct sockaddr*)&a,sizeof(a))==0);
    closesocket(s); return ok;
}

/* ================================================================== */
/* socat management                                                    */
/* ================================================================== */

static int start_socat(DWORD port)
{
    char cmd[512];
    snprintf(cmd,sizeof(cmd),
        "wsl socat TCP-LISTEN:%lu,bind=0.0.0.0,reuseaddr,fork UNIX-CONNECT:/var/run/docker.sock",port);
    STARTUPINFOA si; memset(&si,0,sizeof(si));
    si.cb=sizeof(si); si.dwFlags=STARTF_USESHOWWINDOW; si.wShowWindow=SW_HIDE;
    PROCESS_INFORMATION pi; memset(&pi,0,sizeof(pi));
    LOG("Starting WSL socat on port %lu ...",port);
    if (!CreateProcessA(NULL,cmd,NULL,NULL,FALSE,CREATE_NO_WINDOW,NULL,NULL,&si,&pi))
        { ERR("CreateProcess: %lu",GetLastError()); return -1; }
    CloseHandle(pi.hThread); g_socat_proc=pi.hProcess;
    for (int i=0;i<SOCAT_STARTUP_RETRIES;i++) {
        Sleep(SOCAT_RETRY_DELAY_MS);
        DWORD c=STILL_ACTIVE;
        if (GetExitCodeProcess(g_socat_proc,&c)&&c!=STILL_ACTIVE)
            { ERR("socat exited (%lu)",c); CloseHandle(g_socat_proc); g_socat_proc=NULL; return -1; }
        if (tcp_port_is_open(port)) { LOG("socat ready"); return 0; }
    }
    ERR("socat timeout"); stop_socat(); return -1;
}

static void stop_socat(void)
{
    if (!g_socat_proc) return;
    LOG("Stopping socat ...");
    TerminateProcess(g_socat_proc,0);
    WaitForSingleObject(g_socat_proc,5000);
    CloseHandle(g_socat_proc); g_socat_proc=NULL;
}

/* ================================================================== */
/* Response cache                                                      */
/* ================================================================== */

static void cache_put(BYTE *data, DWORD len)
{
    EnterCriticalSection(&g_cache_lock);
    free(g_cached_data);
    g_cached_data = data;   /* takes ownership */
    g_cached_len  = len;
    LeaveCriticalSection(&g_cache_lock);
    DBG("cache: stored %lu bytes", len);
}

/* Returns 1 on success (caller must free *data), 0 if empty. */
static int cache_get(BYTE **data, DWORD *len)
{
    EnterCriticalSection(&g_cache_lock);
    if (g_cached_data) {
        *data = g_cached_data;
        *len  = g_cached_len;
        g_cached_data = NULL;
        g_cached_len  = 0;
        LeaveCriticalSection(&g_cache_lock);
        DBG("cache: hit -- %lu bytes", *len);
        return 1;
    }
    LeaveCriticalSection(&g_cache_lock);
    return 0;
}


/* ================================================================== */
/* Bridge thread                                                       */
/*                                                                     */
/* 1. Try to deliver a cached response (fast path for retries).        */
/* 2. Read the HTTP request from the pipe.                             */
/* 3. Forward to Docker Engine via TCP, then STREAM the response       */
/*    back: recv each chunk and WriteFile it to the pipe immediately.   */
/* 4. If the pipe client disconnects mid-stream, collect remaining     */
/*    chunks and cache the full response for the next retry.           */
/* ================================================================== */

static DWORD WINAPI bridge_thread(LPVOID param)
{
    HANDLE hPipe = (HANDLE)param;
    static volatile LONG s_id = 0;
    DWORD id = (DWORD)InterlockedIncrement(&s_id);

    DBG("[#%lu] bridge start", id);

    /* ---- Fast path: deliver cached response ----------------------- */
    {
        BYTE  *cached = NULL;
        DWORD  clen   = 0;
        if (cache_get(&cached, &clen)) {
            DBG("[#%lu] delivering cached response (%lu bytes)", id, clen);
            dump_data("response (cached)", cached, clen);

            DWORD nw = 0;
            if (WriteFile(hPipe, cached, clen, &nw, NULL) && nw == clen) {
                DBG("[#%lu] cached response delivered", id);
                free(cached);
                FlushFileBuffers(hPipe);
                DisconnectNamedPipe(hPipe);
                CloseHandle(hPipe);
                return 0;
            }

            /* Delivery failed -- re-cache and fall through. */
            DBG("[#%lu] cached delivery failed (err %lu), re-caching",
                id, GetLastError());
            cache_put(cached, clen);
        }
    }

    /* ---- Read request from pipe ----------------------------------- */
    BYTE *req_buf = (BYTE*)malloc(IO_BUF_SIZE);
    if (!req_buf) goto fail;

    DWORD req_len = 0;
    {
        /* Read initial data (Docker CLI sends the full request in one write). */
        DWORD nr = 0;
        if (!ReadFile(hPipe, req_buf, IO_BUF_SIZE, &nr, NULL) || nr == 0) {
            DBG("[#%lu] no request data on pipe", id);
            free(req_buf);
            goto fail;
        }
        req_len = nr;
        DBG("[#%lu] request: %lu bytes", id, req_len);
        dump_data("request", req_buf, req_len);
    }

    /* ---- Connect to Docker Engine via TCP ------------------------- */
    SOCKET sk = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sk == INVALID_SOCKET) {
        ERR("[#%lu] socket: %d", id, WSAGetLastError());
        free(req_buf);
        goto fail;
    }

    {
        int nodelay = 1;
        setsockopt(sk, IPPROTO_TCP, TCP_NODELAY,
                   (const char *)&nodelay, sizeof(nodelay));

        struct sockaddr_in a; memset(&a,0,sizeof(a));
        a.sin_family=AF_INET; a.sin_port=htons((u_short)g_port);
        a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
        if (connect(sk,(struct sockaddr*)&a,sizeof(a)) == SOCKET_ERROR) {
            ERR("[#%lu] connect: %d", id, WSAGetLastError());
            free(req_buf); closesocket(sk);
            goto fail;
        }
    }

    DBG("[#%lu] TCP connected", id);

    /* ---- Forward request to Docker Engine ------------------------- */
    {
        char *p = (char*)req_buf;
        DWORD rem = req_len;
        while (rem > 0) {
            int s = send(sk, p, (int)(rem > INT_MAX ? INT_MAX : rem), 0);
            if (s == SOCKET_ERROR) {
                DBG("[#%lu] send error %d", id, WSAGetLastError());
                free(req_buf); closesocket(sk);
                goto fail;
            }
            p += s; rem -= (DWORD)s;
        }
    }
    free(req_buf); req_buf = NULL;

    DBG("[#%lu] request forwarded, streaming response", id);

    /* ---- Stream: recv from TCP, write to pipe as data arrives ----- */
    {
        BYTE  *buf     = (BYTE*)malloc(IO_BUF_SIZE);
        DWORD  cap     = IO_BUF_SIZE;
        DWORD  total   = 0;
        DWORD  written = 0;   /* bytes successfully delivered to pipe */
        int    ok      = 1;   /* still delivering, or just collecting? */

        if (!buf) { closesocket(sk); goto fail; }

        /* First (blocking) recv. */
        {
            int n = recv(sk, (char*)buf, (int)(cap - total), 0);
            if (n <= 0) { free(buf); closesocket(sk); goto fail; }
            total += (DWORD)n;
            DBG("[#%lu] resp: initial %d bytes", id, n);
        }

        /* Write first chunk to pipe immediately — beats the timeout. */
        {
            DWORD nw = 0;
            if (WriteFile(hPipe, buf, total, &nw, NULL) && nw == total) {
                written = total;
            } else {
                DBG("[#%lu] first write failed (err %lu), "
                    "accumulating for cache", id, GetLastError());
                ok = 0;
            }
        }

        /* Drain: read the rest, streaming to pipe as it arrives. */
        {
            u_long nb = 1;
            ioctlsocket(sk, FIONBIO, &nb);

            DWORD drain_start = GetTickCount();
            for (;;) {
                fd_set rfds;
                struct timeval tv = {0, 50000};   /* 50 ms */
                FD_ZERO(&rfds);
                FD_SET(sk, &rfds);

                int sel = select(0, &rfds, NULL, NULL, &tv);
                if (sel == 0) {
                    if (GetTickCount() - drain_start >= DRAIN_TIMEOUT_MS)
                        break;
                    continue;
                }
                if (sel < 0) break;

                /* Grow buffer if needed. */
                if (total >= cap) {
                    DWORD new_cap = cap * 2;
                    if (new_cap > 16 * 1024 * 1024) break;
                    BYTE *p = (BYTE*)realloc(buf, new_cap);
                    if (!p) break;
                    buf = p; cap = new_cap;
                }

                int n = recv(sk, (char*)buf + total, (int)(cap - total), 0);
                if (n <= 0) break;
                total += (DWORD)n;
                DBG("[#%lu] resp: +%d bytes (total=%lu)", id, n, total);

                /* Stream unwritten tail to pipe. */
                if (ok) {
                    DWORD nw = 0;
                    if (WriteFile(hPipe, buf + written,
                                  total - written, &nw, NULL)
                        && nw == total - written) {
                        written = total;
                    } else {
                        DBG("[#%lu] mid-stream write failed (err %lu), "
                            "accumulating rest for cache", id, GetLastError());
                        ok = 0;
                    }
                }

                /* Reset timeout — still getting data. */
                drain_start = GetTickCount();
            }

            nb = 0;
            ioctlsocket(sk, FIONBIO, &nb);
        }
        closesocket(sk);

        DBG("[#%lu] response: %lu bytes total, %lu streamed, ok=%d",
            id, total, written, ok);
        dump_data("response", buf, total);

        if (ok) {
            DBG("[#%lu] response streamed successfully", id);
            FlushFileBuffers(hPipe);
            DisconnectNamedPipe(hPipe);
            CloseHandle(hPipe);
            free(buf);
            return 0;
        }

        /* Delivery failed — cache the full accumulated response. */
        DBG("[#%lu] caching full response (%lu bytes)", id, total);
        cache_put(buf, total);
    }

fail:
    FlushFileBuffers(hPipe);
    DisconnectNamedPipe(hPipe);
    CloseHandle(hPipe);
    DBG("[#%lu] bridge done", id);
    return 0;
}

/* ================================================================== */
/* Pipe server -- accept loop                                           */
/* ================================================================== */

static DWORD WINAPI pipe_server_thread(LPVOID param)
{
    (void)param;
    int signaled = 0;

    while (g_running) {
        HANDLE hPipe = CreateNamedPipeA(
            PIPE_NAME,
            PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            MAX_PIPE_INSTANCES,
            IO_BUF_SIZE, IO_BUF_SIZE,
            0, NULL);

        if (hPipe == INVALID_HANDLE_VALUE) {
            ERR("CreateNamedPipe: %lu", GetLastError());
            Sleep(500);
            continue;
        }

        if (!signaled) {
            signaled = 1;
            SetEvent(g_ready_event);
        }

        BOOL ok = ConnectNamedPipe(hPipe, NULL);
        if (!ok && GetLastError() != ERROR_PIPE_CONNECTED) {
            CloseHandle(hPipe);
            if (!g_running) break;
            Sleep(50);
            continue;
        }

        if (!g_running) {
            DisconnectNamedPipe(hPipe);
            CloseHandle(hPipe);
            break;
        }

        DBG("client connected");

        HANDLE h = CreateThread(NULL, 0, bridge_thread, (LPVOID)hPipe, 0, NULL);
        if (!h) {
            ERR("bridge thread: %lu", GetLastError());
            DisconnectNamedPipe(hPipe);
            CloseHandle(hPipe);
        } else {
            CloseHandle(h);
        }
    }

    LOG("Pipe server stopped.");
    return 0;
}

/* ================================================================== */
/* Entry point                                                         */
/* ================================================================== */

int main(int argc, char **argv)
{
    if (parse_args(argc, argv) != 0) return 1;

    LOG("wsldockerbridge  port=%lu%s", g_port, g_verbose?" (verbose)":"");

    /* Init response cache. */
    InitializeCriticalSection(&g_cache_lock);

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2,2), &wsa)) { ERR("WSAStartup"); return 1; }

    if (!SetConsoleCtrlHandler(ctrl_handler, TRUE))
        { ERR("SetConsoleCtrlHandler"); WSACleanup(); return 1; }

    if (tcp_port_is_open(g_port))
        LOG("Port %lu already open, skipping socat.", g_port);
    else if (start_socat(g_port) != 0)
        goto out_wsa;

    g_ready_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    HANDLE hSrv = CreateThread(NULL, 0, pipe_server_thread, NULL, 0, NULL);
    if (!hSrv) { ERR("server thread"); goto out_socat; }

    /* Wait until the pipe server thread has actually created the pipe. */
    {
        HANDLE handles[2] = { g_ready_event, hSrv };
        DWORD which = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (which == WAIT_OBJECT_0) {
            LOG("Ready.  %s  ->  127.0.0.1:%lu", PIPE_NAME, g_port);
            WaitForSingleObject(hSrv, INFINITE);
        }
        /* else: thread exited before ready — error, clean up */
    }

    CloseHandle(hSrv);
    CloseHandle(g_ready_event);

out_socat:
    stop_socat();
out_wsa:
    WSACleanup();
    free(g_cached_data);
    DeleteCriticalSection(&g_cache_lock);
    LOG("bye");
    return 0;
}
