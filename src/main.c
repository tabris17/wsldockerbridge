/**
 * wsldockerbridge  --  Bridge WSL Docker Unix Socket to Windows Named Pipe
 *
 * Flow:
 *   1. Check TCP <port>, start wsl socat if needed.
 *   2. Accept clients on \\.\pipe\docker_engine.
 *   3. Each bridge thread reads one HTTP request, forwards it to Docker,
 *      streams the response back, and closes the pipe.  The client opens
 *      a new connection for each request — no keep-alive handling needed.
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
#define DRAIN_TIMEOUT_MS       200

/* ================================================================== */
/* Global state                                                       */
/* ================================================================== */

static volatile LONG g_running     = 1;
static HANDLE        g_socat_proc  = NULL;
static HANDLE        g_ready_event = NULL;
static DWORD         g_port        = DEFAULT_PORT;
static int           g_verbose     = 0;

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
/* Bridge thread — keeps pipe open for multiple HTTP keep-alive        */
/* requests                                                             */
/* ================================================================== */

static DWORD WINAPI bridge_thread(LPVOID param)
{
    HANDLE hPipe = (HANDLE)param;
    static volatile LONG s_id = 0;
    DWORD id = (DWORD)InterlockedIncrement(&s_id);

    DBG("[#%lu] bridge start", id);

    /* ---- Keep-alive loop: handle multiple requests on one pipe ---- */
    for (;;) {
        /* Read request from pipe. */
        BYTE req_buf[IO_BUF_SIZE];
        DWORD req_len = 0;
        {
            DWORD nr = 0;
            if (!ReadFile(hPipe, req_buf, sizeof(req_buf), &nr, NULL)
                || nr == 0) {
                DBG("[#%lu] client closed pipe", id);
                break;
            }
            req_len = nr;
            DBG("[#%lu] request: %lu bytes", id, req_len);
            dump_data("request", req_buf, req_len);
        }

        /* ---- Connect to Docker Engine via TCP --------------------- */
        SOCKET sk = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sk == INVALID_SOCKET) {
            ERR("[#%lu] socket: %d", id, WSAGetLastError());
            break;
        }
        {
            int nodelay = 1;
            setsockopt(sk, IPPROTO_TCP, TCP_NODELAY,
                       (const char *)&nodelay, sizeof(nodelay));
            struct sockaddr_in a; memset(&a,0,sizeof(a));
            a.sin_family=AF_INET; a.sin_port=htons((u_short)g_port);
            a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
            if (connect(sk,(struct sockaddr*)&a,sizeof(a))
                == SOCKET_ERROR) {
                ERR("[#%lu] connect: %d", id, WSAGetLastError());
                closesocket(sk);
                break;
            }
        }
        DBG("[#%lu] TCP connected", id);

        /* ---- Forward request to Docker --------------------------- */
        {
            char *p = (char*)req_buf;
            DWORD rem = req_len;
            while (rem > 0) {
                int s = send(sk, p, (int)(rem > INT_MAX ? INT_MAX : rem), 0);
                if (s == SOCKET_ERROR) {
                    DBG("[#%lu] send error %d", id, WSAGetLastError());
                    closesocket(sk);
                    break;
                }
                p += s; rem -= (DWORD)s;
            }
            if (rem > 0) break;  /* send failed */
        }

        DBG("[#%lu] request forwarded", id);

        /* ---- Stream response from Docker to pipe ----------------- */
        int keep_alive = 0;
        {
            BYTE  *buf     = (BYTE*)malloc(IO_BUF_SIZE);
            DWORD  cap     = IO_BUF_SIZE;
            DWORD  total   = 0;
            DWORD  written = 0;
            int    ok      = 1;

            if (!buf) { closesocket(sk); break; }

            /* First (blocking) recv. */
            {
                int n = recv(sk, (char*)buf, (int)(cap - total), 0);
                if (n <= 0) { free(buf); closesocket(sk); break; }
                total += (DWORD)n;
                DBG("[#%lu] resp: initial %d bytes", id, n);
            }

            /* Write first chunk to pipe immediately. */
            {
                DWORD nw = 0;
                if (WriteFile(hPipe, buf, total, &nw, NULL)
                    && nw == total) {
                    written = total;
                } else {
                    DBG("[#%lu] first write failed (err %lu)",
                        id, GetLastError());
                    ok = 0;
                }
            }

            /* Drain the rest. */
            {
                u_long nb = 1;
                ioctlsocket(sk, FIONBIO, &nb);

                DWORD drain_start = GetTickCount();
                for (;;) {
                    fd_set rfds;
                    struct timeval tv = {0, 50000};
                    FD_ZERO(&rfds);
                    FD_SET(sk, &rfds);

                    int sel = select(0, &rfds, NULL, NULL, &tv);
                    if (sel == 0) {
                        if (ok) {
                            DWORD avail = 0;
                            if (!PeekNamedPipe(hPipe, NULL, 0, NULL,
                                               &avail, NULL)
                                && GetLastError() == ERROR_BROKEN_PIPE) {
                                DBG("[#%lu] pipe client disconnected", id);
                                ok = 0;
                            } else if (avail > 0
                                       && GetTickCount() - drain_start
                                          >= DRAIN_TIMEOUT_MS) {
                                /* Client sent next request and no
                                 * response data for 200ms — keep-
                                 * alive loop-back. */
                                DBG("[#%lu] keep-alive next request", id);
                                keep_alive = 1;
                                break;
                            }
                        }
                        if (!ok && GetTickCount() - drain_start
                                   >= DRAIN_TIMEOUT_MS)
                            break;
                        continue;
                    }
                    if (sel < 0) break;

                    if (total >= cap) {
                        DWORD new_cap = cap * 2;
                        if (new_cap > 16 * 1024 * 1024) break;
                        BYTE *p = (BYTE*)realloc(buf, new_cap);
                        if (!p) break;
                        buf = p; cap = new_cap;
                    }

                    int n = recv(sk, (char*)buf + total,
                                 (int)(cap - total), 0);
                    if (n <= 0) break;
                    total += (DWORD)n;
                    DBG("[#%lu] resp: +%d bytes (total=%lu)", id, n, total);

                    if (ok) {
                        DWORD nw = 0;
                        if (WriteFile(hPipe, buf + written,
                                      total - written, &nw, NULL)
                            && nw == total - written) {
                            written = total;
                        } else {
                            DBG("[#%lu] mid-stream write failed (err %lu)",
                                id, GetLastError());
                            ok = 0;
                        }
                    }
                    drain_start = GetTickCount();
                }

                nb = 0;
                ioctlsocket(sk, FIONBIO, &nb);
            }
            closesocket(sk);

            DBG("[#%lu] response: %lu total, %lu streamed, ok=%d, ka=%d",
                id, total, written, ok, keep_alive);
            dump_data("response", buf, total);

            if (!ok) {
                free(buf);
                break;  /* client disconnected — exit keep-alive loop */
            }

            free(buf);

            if (keep_alive)
                continue;  /* loop back to read next request */

            /* Docker closed the connection naturally (recv=0).
             * Don't loop — wait a moment then disconnect. */
            FlushFileBuffers(hPipe);
            CloseHandle(hPipe);
            return 0;
        }
    }

    /* Client disconnected or error — clean up. */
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
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2,2), &wsa)) { ERR("WSAStartup"); return 1; }

    if (!SetConsoleCtrlHandler(ctrl_handler, TRUE))
        { ERR("SetConsoleCtrlHandler"); WSACleanup(); return 1; }

    if (tcp_port_is_open(g_port))
        LOG("Port %lu already open, skipping socat.", g_port);
    else if (start_socat(g_port) != 0)
        goto out_socat;

    g_ready_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    HANDLE hSrv = CreateThread(NULL, 0, pipe_server_thread, NULL, 0, NULL);
    if (!hSrv) { ERR("server thread"); goto out_socat; }

    {
        HANDLE handles[2] = { g_ready_event, hSrv };
        DWORD which = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (which == WAIT_OBJECT_0) {
            LOG("Ready.  %s  ->  127.0.0.1:%lu", PIPE_NAME, g_port);
            WaitForSingleObject(hSrv, INFINITE);
        }
    }

    CloseHandle(hSrv);
    CloseHandle(g_ready_event);

out_socat:
    stop_socat();
    WSACleanup();
    LOG("bye");
    return 0;
}
