/*
 * Sends the DSX packets that the NMS proxy writes into shared memory.
 *
 * Started by the proxy, runs while the game runs, exits when the game process
 * ends or the proxy stops touching the heartbeat (game closed) and drops the
 * mod effects.  A named mutex keeps a single helper alive.
 *
 * Transports, in this order:
 *   1. named pipe \\.\pipe\DSX.Mod.v1 (DSX Settings > Networking > Mod System)
 *   2. UDP 127.0.0.1:<port> from %LOCALAPPDATA%\DSX\DSX_UDP_PortNumber.txt
 *
 * Build: gcc dsxhelper.c -o nms-dsx-helper.exe -lws2_32 -static -mwindows
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <winsock2.h>

#include "dsx_queue.h"

#define ALIVE_MS 10000
#define PING_MS 5000
#define PIPE_NAME "\\\\.\\pipe\\DSX.Mod.v1"
#define IO_TIMEOUT_MS 400
#define FALLBACK_PORT 6969
#define MOD_ID "nms-dsx"
#define HELPER_MUTEX "Local\\NMSDsxHelper"

static unsigned short read_port(void)
{
    char path[MAX_PATH];
    const char *base = getenv("LOCALAPPDATA");
    snprintf(path, sizeof(path), "%s\\DSX\\DSX_UDP_PortNumber.txt", base ? base : ".");
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    int port = 0;
    int ok = fscanf(f, "%d", &port);
    fclose(f);
    if (ok != 1 || port <= 0 || port > 65535)
        return 0;
    return (unsigned short)port;
}

static FILE *g_log = NULL;
static void log_line(const char *fmt, ...)
{
    if (!g_log)
        return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "%02d:%02d:%02d.%03d ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    fputc('\n', g_log);
    fflush(g_log);
    va_end(ap);
}

/* ---------- pipe ---------- */

static HANDLE g_pipe = INVALID_HANDLE_VALUE;
static HANDLE g_event = NULL;

static int pipe_drain(DWORD size);

static int io_write(HANDLE pipe, const void *buf, DWORD len)
{
    DWORD offset = 0;
    while (offset < len) {
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        ResetEvent(g_event);
        ov.hEvent = g_event;
        DWORD done = 0;
        BOOL ok = WriteFile(pipe, (const char *)buf + offset, len - offset, &done, &ov);
        if (!ok) {
            if (GetLastError() != ERROR_IO_PENDING)
                return 0;
            if (WaitForSingleObject(g_event, IO_TIMEOUT_MS) != WAIT_OBJECT_0) {
                CancelIoEx(pipe, &ov);
                DWORD ignored;
                GetOverlappedResult(pipe, &ov, &ignored, TRUE);
                return 0;
            }
            if (!GetOverlappedResult(pipe, &ov, &done, FALSE))
                return 0;
        }
        if (done == 0)
            return 0;
        offset += done;
    }
    return 1;
}

static int io_read(HANDLE pipe, void *buf, DWORD len)
{
    DWORD offset = 0;
    while (offset < len) {
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        ResetEvent(g_event);
        ov.hEvent = g_event;
        DWORD done = 0;
        BOOL ok = ReadFile(pipe, (char *)buf + offset, len - offset, &done, &ov);
        if (!ok) {
            if (GetLastError() != ERROR_IO_PENDING)
                return 0;
            if (WaitForSingleObject(g_event, IO_TIMEOUT_MS) != WAIT_OBJECT_0) {
                CancelIoEx(pipe, &ov);
                DWORD ignored;
                GetOverlappedResult(pipe, &ov, &ignored, TRUE);
                return 0;
            }
            if (!GetOverlappedResult(pipe, &ov, &done, FALSE))
                return 0;
        }
        if (done == 0)
            return 0;
        offset += done;
    }
    return 1;
}

static int pipe_request(const char *json, char *reply, int cap)
{
    int length = (int)strlen(json);
    if (length <= 0 || length > 65000)
        return 0;
    unsigned char head[4];
    head[0] = (unsigned char)(length & 0xff);
    head[1] = (unsigned char)((length >> 8) & 0xff);
    head[2] = (unsigned char)((length >> 16) & 0xff);
    head[3] = (unsigned char)((length >> 24) & 0xff);
    if (!io_write(g_pipe, head, 4) || !io_write(g_pipe, json, (DWORD)length))
        return 0;
    unsigned char raw[4];
    if (!io_read(g_pipe, raw, 4))
        return 0;
    DWORD size = (DWORD)raw[0] | ((DWORD)raw[1] << 8) | ((DWORD)raw[2] << 16) |
                 ((DWORD)raw[3] << 24);
    if (size == 0 || size > 65007)
        return 0;
    if (!reply)
        return pipe_drain(size);
    if ((int)size >= cap)
        return 0;
    if (!io_read(g_pipe, reply, size))
        return 0;
    reply[size] = 0;
    return 1;
}

static int pipe_drain(DWORD size)
{
    char scratch[512];
    while (size > 0) {
        DWORD chunk = size > sizeof(scratch) ? (DWORD)sizeof(scratch) : size;
        if (!io_read(g_pipe, scratch, chunk))
            return 0;
        size -= chunk;
    }
    return 1;
}

static int pipe_open(void)
{
    if (!g_event)
        g_event = CreateEventA(NULL, TRUE, FALSE, NULL);
    g_pipe = CreateFileA(PIPE_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                         OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    return g_pipe != INVALID_HANDLE_VALUE;
}

static void pipe_close(void)
{
    if (g_pipe != INVALID_HANDLE_VALUE) {
        CloseHandle(g_pipe);
        g_pipe = INVALID_HANDLE_VALUE;
    }
}

/* ---------- diagnostics ---------- */

/* The reply lists the controllers with IsSupportHaptics. Store it: on a pad
 * without haptics the proxy sends Rumble (9) instead of Haptics (10). */
static void read_devices(const char *reply, DsxQueue *queue)
{
    static int told = -1;
    const char *devices = strstr(reply, "\"Devices\"");
    if (!devices)
        return;
    const char *flag = strstr(devices, "\"IsSupportHaptics\"");
    if (!flag)
        return;
    const char *value = flag + strlen("\"IsSupportHaptics\"");
    while (*value == ' ' || *value == ':')
        value++;
    int on = (*value == 't' || *value == 'T' || *value == '1');
    queue->haptics = on ? 1 : 0;
    if (on != told) {
        told = on;
        log_line("devices: haptics=%s, using type %d for the effects",
                 on ? "yes" : "no", on ? 10 : 9);
    }
}

static void log_reply(const char *tag, const char *reply)
{
    static int first = 0;
    static char last_diag[400];
    const char *diag = strstr(reply, "\"Diagnostics\":[");
    if (diag) {
        const char *body = diag + 15;
        if (*body != ']') {
            if (strncmp(last_diag, body, sizeof(last_diag) - 1) != 0) {
                strncpy(last_diag, body, sizeof(last_diag) - 1);
                last_diag[sizeof(last_diag) - 1] = 0;
                log_line("%s diagnostics: %.300s", tag, body);
            }
            return;
        }
    }
    if (!first) {
        first = 1;
        log_line("%s reply: %.400s", tag, reply);
    }
}

int main(void)
{
    HANDLE mutex = NULL;
    for (int attempt = 0; attempt < 60 && !mutex; attempt++) {
        HANDLE m = CreateMutexA(NULL, TRUE, HELPER_MUTEX);
        if (!m)
            break;
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            CloseHandle(m);
            Sleep(50);
        } else {
            mutex = m;
        }
    }
    if (!mutex)
        return 0;

    char path[MAX_PATH];
    const char *base = getenv("LOCALAPPDATA");
    snprintf(path, sizeof(path), "%s\\nms-dsxhelper.log", base ? base : ".");
    g_log = fopen(path, "w");
    log_line("helper started");

    WSADATA data;
    int udp_ready = WSAStartup(MAKEWORD(2, 2), &data) == 0;

    HANDLE mapping = NULL;
    DsxQueue *queue = NULL;
    for (int i = 0; i < 400 && !queue; i++) {
        mapping = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, DSX_QUEUE_NAME);
        if (mapping)
            queue = (DsxQueue *)MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                              sizeof(DsxQueue));
        if (!queue)
            Sleep(50);
    }
    if (!queue) {
        log_line("no shared memory, exit");
        if (mutex)
            CloseHandle(mutex);
        return 1;
    }
    if (queue->magic != DSXQ_MAGIC) {
        log_line("shared memory magic mismatch (%ld), exit", (long)queue->magic);
        if (mutex)
            CloseHandle(mutex);
        return 1;
    }

    LONG game_pid = 0;
    HANDLE game = NULL;
    if (queue->pid > 0) {
        game = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)queue->pid);
        game_pid = queue->pid;
        log_line("game pid %ld", game_pid);
    }

    unsigned short port = read_port();
    if (!port) {
        port = FALLBACK_PORT;
        log_line("DSX port file not readable, using %d", port);
    } else {
        log_line("DSX port %u (from DSX_UDP_PortNumber.txt)", port);
    }

    SOCKET sock = INVALID_SOCKET;
    struct sockaddr_in address;
    if (udp_ready) {
        sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        memset(&address, 0, sizeof(address));
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = inet_addr("127.0.0.1");
        int timeout = 200;
        if (sock != INVALID_SOCKET)
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout,
                       sizeof(timeout));
    }

    DWORD next_pipe_try = 0;
    int pipe_tried = 0;
    const char *off = "{\"ModId\":\"" MOD_ID "\",\"Diagnostics\":true,"
                      "\"Instructions\":[{\"Type\":7,\"Parameters\":[0]},"
                      "{\"Type\":10,\"Parameters\":[0,0]},"
                      "{\"Type\":9,\"Parameters\":[0,0,0,100]}]}";
    const char *ping = "{\"ModId\":\"" MOD_ID "\",\"Diagnostics\":true,"
                       "\"Instructions\":[{\"Type\":0,\"Parameters\":[0]}]}";
    char buffer[DSXQ_ENTRY];
    char reply[1024];
    DWORD last_ping = 0;
    int sent = 0;

    for (;;) {
        LONG pid = queue->pid;
        if (pid != game_pid) {
            if (game)
                CloseHandle(game);
            game_pid = pid;
            game = (pid > 0) ? OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid) : NULL;
            if (pid > 0)
                log_line("game pid %ld", pid);
        }
        if (game && WaitForSingleObject(game, 0) == WAIT_OBJECT_0) {
            log_line("game process exited");
            break;
        }
        if ((DWORD)GetTickCount() - (DWORD)queue->heartbeat > ALIVE_MS)
            break;

        DWORD now = GetTickCount();
        if (g_pipe == INVALID_HANDLE_VALUE && (int)(now - next_pipe_try) >= 0) {
            next_pipe_try = now + 2000;
            if (pipe_open()) {
                log_line("pipe open, using %s", PIPE_NAME);
            } else if (!pipe_tried) {
                pipe_tried = 1;
                log_line("pipe not available (error %lu), using UDP",
                         (unsigned long)GetLastError());
            }
        }

        /* Consume at most one packet per loop. The pending count is clamped
         * to the queue size: a stale tail must never send the tail into a
         * runaway loop. InterlockedCompareExchange makes each entry be sent
         * by one helper only. */
        LONG head = queue->head;
        LONG tail = queue->tail;
        LONG pending = head - tail;
        if (pending < 0 || pending > DSXQ_SLOTS) {
            queue->tail = head;
            pending = 0;
        }
        if (pending > 0) {
            LONG index = tail;
            if (InterlockedCompareExchange(&queue->tail, index + 1, index) != index)
                continue;
            memcpy(buffer, queue->entries[index % DSXQ_SLOTS], DSXQ_ENTRY);
            buffer[DSXQ_ENTRY - 1] = 0;

            if (g_pipe != INVALID_HANDLE_VALUE && buffer[0]) {
                if (pipe_request(buffer, reply, sizeof(reply))) {
                    sent++;
                    log_reply("packet", reply);
                } else {
                    log_line("pipe write failed, back to UDP");
                    pipe_close();
                    next_pipe_try = GetTickCount() + 1000;
                }
            }
            if (g_pipe == INVALID_HANDLE_VALUE && sock != INVALID_SOCKET && buffer[0])
                sendto(sock, buffer, (int)strlen(buffer), 0,
                       (struct sockaddr *)&address, sizeof(address));
            continue;
        }

        if (now - last_ping > PING_MS) {
            last_ping = now;
            if (g_pipe != INVALID_HANDLE_VALUE) {
                if (pipe_request(ping, reply, sizeof(reply))) {
                    queue->connected = 1;
                    read_devices(reply, queue);
                    log_reply("status", reply);
                } else {
                    queue->connected = 0;
                    log_line("status failed, pipe closed");
                    pipe_close();
                }
            } else if (sock != INVALID_SOCKET) {
                sendto(sock, ping, (int)strlen(ping), 0,
                       (struct sockaddr *)&address, sizeof(address));
                char udp_reply[512];
                int got = recvfrom(sock, udp_reply, sizeof(udp_reply) - 1, 0, NULL, NULL);
                queue->connected = got > 0 ? 1 : 0;
                if (got > 0) {
                    udp_reply[got] = 0;
                    read_devices(udp_reply, queue);
                    log_reply("status udp", udp_reply);
                }
            }
        }
        Sleep(5);
    }

    if (g_pipe != INVALID_HANDLE_VALUE) {
        pipe_request(off, NULL, 0);
        pipe_close();
    }
    if (sock != INVALID_SOCKET) {
        sendto(sock, off, (int)strlen(off), 0, (struct sockaddr *)&address,
               sizeof(address));
        closesocket(sock);
    }
    log_line("helper stop, %d packets", sent);
    if (game)
        CloseHandle(game);
    UnmapViewOfFile((LPCVOID)queue);
    CloseHandle(mapping);
    if (udp_ready)
        WSACleanup();
    if (mutex)
        CloseHandle(mutex);
    return 0;
}
