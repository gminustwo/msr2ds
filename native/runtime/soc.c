/* soc:U: the 3DS's sockets, as libctru's soc_*.c asks for them, on the host's. A Randovania seed's code
 * (msr-remote-connector, in the seed's code.bin) starts a TCP server on port 42069 when the seed has Randovania's game
 * connection on: Randovania connects to it for its tracker and multiworld, sends Lua for the game to run and gets the
 * pickups back. Nothing else in the game uses sockets.
 *
 * Each guest socket is a host socket, always non-blocking on the host: a call the guest makes blocking waits outside
 * the run token (the game's other threads go on, as on a 3DS while a thread waits on the network) and gives up for a
 * save state being loaded. On a PC the server listens on this computer only (127.0.0.1) unless the player lets other
 * devices connect (Randovania on another computer): the guest asks for every address (INADDR_ANY), which on a PC would
 * open the game's Lua to the network and bring up the firewall's question. Android listens on every address: Randovania
 * runs on a PC there. After a save state loads, connections the game accepted are closed, so Randovania connects again
 * to the game as the state left it.
 *
 * 3DS values (libctru include/sys/socket.h, soc_common.c): AF_INET 2, SOCK_STREAM 1, SOCK_DGRAM 2, MSG_DONTWAIT 4,
 * O_NONBLOCK 4 (fcntl F_GETFL 3, F_SETFL 4), SOL_SOCKET 0xFFFF; errors are negative indices into libctru's
 * _net_error_code_map (EAGAIN 6, EBADF 8, EINTR 27, ...); an address is 8 bytes: length, family, port and address in
 * network order. */
#include "kernel.h"
#include "runtime.h"
#include "cpu.h"
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET HostSock;
#define BAD_SOCK INVALID_SOCKET
#define host_close closesocket
#define host_poll WSAPoll
#define last_error() WSAGetLastError()
#define E_(x) WSA##x
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
typedef int HostSock;
#define BAD_SOCK (-1)
#define host_close close
#define host_poll poll
#define last_error() errno
#define E_(x) x
#endif
void k_wait_outside_begin(const char *what), k_wait_outside_end(void);
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define HDR(id, normal, translate) (((uint32_t)(id) << 16) | ((normal) << 6) | (translate))
#define STATIC_DESC(size, index) (((uint32_t)(size) << 14) | ((uint32_t)(index) << 10) | 2u)
#define MAX_SOCKS 32

static struct Sock { int used, nonblock, accepted, stream; HostSock s; uint32_t peer; uint16_t peer_port; } socks[MAX_SOCKS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

/* 3DS error index for a host error (libctru's table: the guest's errno is table[-index]) */
static int32_t soc_error(int e) {
    switch (e) {
    case E_(EWOULDBLOCK): return -6;
#if !defined(_WIN32) && EAGAIN != EWOULDBLOCK
    case EAGAIN: return -6;
#endif
    case E_(EACCES): return -2;
    case E_(EADDRINUSE): return -3;
    case E_(EADDRNOTAVAIL): return -4;
    case E_(EAFNOSUPPORT): return -5;
    case E_(EALREADY): return -7;
    case E_(EBADF): return -8;
    case E_(ECONNABORTED): return -13;
    case E_(ECONNREFUSED): return -14;
    case E_(ECONNRESET): return -15;
    case E_(EHOSTUNREACH): return -23;
    case E_(EINPROGRESS): return -26;
    case E_(EINTR): return -27;
    case E_(EINVAL): return -28;
    case E_(EISCONN): return -30;
    case E_(EMFILE): return -33;
    case E_(EMSGSIZE): return -35;
    case E_(ENETDOWN): return -38;
    case E_(ENETUNREACH): return -40;
    case E_(ENOBUFS): return -42;
    case E_(ENOTCONN): return -56;
    case E_(ENOTSOCK): return -59;
    case E_(EOPNOTSUPP): return -63;
    case E_(ETIMEDOUT): return -76;
#ifdef _WIN32
    case WSAESHUTDOWN: return -66;   /* EPIPE */
#else
    case EPIPE: return -66;
#endif
    default: return -29;             /* EIO */
    }
}
static int would_block(int e) {
#ifdef _WIN32
    return e == WSAEWOULDBLOCK;
#else
    return e == EWOULDBLOCK || e == EAGAIN;
#endif
}

static void host_nonblock(HostSock s) {
#ifdef _WIN32
    u_long on = 1; ioctlsocket(s, FIONBIO, &on);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    fcntl(s, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int one = 1; setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
#endif
}

/* other devices may connect: Android always (Randovania runs on a PC), a PC when the player said so */
static int lan(void) {
#ifdef __ANDROID__
    return 1;
#else
    extern int msr_settings_randovania_lan(void);
    return msr_settings_randovania_lan() || getenv("MSR_RANDOVANIA_LAN") != NULL;
#endif
}

static struct Sock *get(uint32_t h) {
    if (h < 1 || h > MAX_SOCKS || !socks[h - 1].used) return NULL;
    return &socks[h - 1];
}
static void close_sock(struct Sock *k) {
    if (k->accepted) fprintf(stderr, "soc: the connection from %u.%u.%u.%u closed\n", k->peer >> 24, (k->peer >> 16) & 255, (k->peer >> 8) & 255, k->peer & 255);
    host_close(k->s); memset(k, 0, sizeof *k);
}

/* waits until the socket is ready for `events` (POLLIN, POLLOUT) outside the run token; 0 when ready, else a 3DS error
   (EINTR: a save state is loading) */
static int32_t wait_ready(HostSock s, short events) {
    k_wait_outside_begin("waiting for a network connection (Randovania)");
    int32_t r = 0;
    for (;;) {
        if (k_abandoned()) { r = -27; break; }
        struct pollfd p = { .fd = s, .events = events };
        const int n = host_poll(&p, 1, 50);
        if (n > 0) break;
        if (n < 0) { r = soc_error(last_error()); break; }
    }
    k_wait_outside_end();
    return r;
}

/* a guest address (8 bytes) <-> the host's */
static int read_addr(uint32_t ptr, uint32_t size, struct sockaddr_in *a) {
    if (!ptr || size < 8 || rd8(ptr + 1) != 2) return 0;
    memset(a, 0, sizeof *a);
    a->sin_family = AF_INET;
    memcpy(&a->sin_port, g_mem + ptr + 2, 2);
    memcpy(&a->sin_addr, g_mem + ptr + 4, 4);
    return 1;
}
static uint32_t write_addr(uint32_t ptr, uint32_t room, const struct sockaddr_in *a) {
    if (!ptr || room < 8) return 0;
    wr8(ptr, 8); wr8(ptr + 1, 2);
    memcpy(g_mem + ptr + 2, &a->sin_port, 2);
    memcpy(g_mem + ptr + 4, &a->sin_addr, 4);
    return 8;
}

static void reply2(uint32_t *cmd, uint32_t id, int32_t value) { cmd[0] = HDR(id, 2, 0); cmd[1] = RES_OK; cmd[2] = (uint32_t)value; }

static void soc_request(uint32_t *cmd) {
    const uint32_t id = cmd[0] >> 16;
    uint32_t *recv_static = cmd + 0x40;   /* the thread's receive static buffers (TLS + 0x180): descriptor, address */
    switch (id) {
    case 0x01: cmd[0] = HDR(1, 1, 0); cmd[1] = RES_OK; return;   /* Initialize(size, process, memory block) */
    case 0x02: {   /* Socket(domain, type, protocol) -> handle */
        const uint32_t domain = cmd[1], type = cmd[2];
        if (domain != 2 || (type != 1 && type != 2)) { reply2(cmd, 2, domain != 2 ? -5 : -68); return; }
#ifdef _WIN32
        static int wsa; if (!wsa) { WSADATA d; wsa = WSAStartup(MAKEWORD(2, 2), &d) == 0 ? 1 : -1; }
#endif
        HostSock s = socket(AF_INET, type == 1 ? SOCK_STREAM : SOCK_DGRAM, 0);
        if (s == BAD_SOCK) { reply2(cmd, 2, soc_error(last_error())); return; }
        host_nonblock(s);
        pthread_mutex_lock(&lock);
        int i = 0; while (i < MAX_SOCKS && socks[i].used) i++;
        if (i == MAX_SOCKS) { pthread_mutex_unlock(&lock); host_close(s); reply2(cmd, 2, -33); return; }
        socks[i] = (struct Sock){ .used = 1, .s = s, .stream = type == 1 };
        pthread_mutex_unlock(&lock);
        reply2(cmd, 2, i + 1);
        return;
    }
    case 0x03: {   /* Listen(handle, backlog) */
        struct Sock *k = get(cmd[1]);
        reply2(cmd, 3, !k ? -8 : listen(k->s, (int)cmd[2]) == 0 ? 0 : soc_error(last_error()));
        return;
    }
    case 0x05: {   /* Bind(handle, address size; address: static buffer at cmd[5], cmd[6]) */
        struct Sock *k = get(cmd[1]); struct sockaddr_in a;
        if (!k) { reply2(cmd, 5, -8); return; }
        if (!read_addr(cmd[6], cmd[2], &a)) { reply2(cmd, 5, -28); return; }
        const int any = a.sin_addr.s_addr == htonl(INADDR_ANY), open = lan();
        if (any && !open) a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#ifndef _WIN32
        if (k->stream) { int one = 1; setsockopt(k->s, SOL_SOCKET, SO_REUSEADDR, (const void *)&one, sizeof one); }
#endif
        const int r = bind(k->s, (struct sockaddr *)&a, sizeof a) == 0 ? 0 : soc_error(last_error());
        const unsigned port = ntohs(a.sin_port);
        if (r == 0 && k->stream)
            fprintf(stderr, "soc: the game listens on port %u (Randovania's game connection: %s)\n", port,
                    !any ? "the address the game asked for" : open ? "this device's every address, other devices may connect"
                                                                   : "this computer only; the Game tab's Randovania from other devices lets others connect");
        else if (r) {
            static int told; if (!told++) fprintf(stderr, "soc: the game cannot listen on port %u (error %d%s)\n", port, -r,
                                                   r == -3 ? ": another program has it, perhaps another copy of the game or an emulator" : "");
        }
        reply2(cmd, 5, r);
        return;
    }
    case 0x04: {   /* Accept(handle, address size) -> handle; the peer's address to receive static buffer 0 */
        struct Sock *k = get(cmd[1]);
        if (!k) { reply2(cmd, 4, -8); return; }
        struct sockaddr_in a; socklen_t al = sizeof a; HostSock s;
        for (;;) {
            s = accept(k->s, (struct sockaddr *)&a, &al);
            if (s != BAD_SOCK) break;
            const int e = last_error();
            if (!would_block(e) || k->nonblock) { reply2(cmd, 4, soc_error(e)); return; }
            const int32_t w = wait_ready(k->s, POLLIN);
            if (w) { reply2(cmd, 4, w); return; }
        }
        host_nonblock(s);
        pthread_mutex_lock(&lock);
        int i = 0; while (i < MAX_SOCKS && socks[i].used) i++;
        if (i == MAX_SOCKS) { pthread_mutex_unlock(&lock); host_close(s); reply2(cmd, 4, -33); return; }
        socks[i] = (struct Sock){ .used = 1, .s = s, .stream = 1, .accepted = 1, .nonblock = k->nonblock,   /* (BSD: inherited) */
                                  .peer = ntohl(a.sin_addr.s_addr), .peer_port = ntohs(a.sin_port) };
        pthread_mutex_unlock(&lock);
        fprintf(stderr, "soc: a connection from %u.%u.%u.%u (Randovania)\n", socks[i].peer >> 24, (socks[i].peer >> 16) & 255,
                (socks[i].peer >> 8) & 255, socks[i].peer & 255);
        const uint32_t n = write_addr(recv_static[1], recv_static[0] >> 14, &a);
        cmd[0] = HDR(4, 2, 2); cmd[1] = RES_OK; cmd[2] = (uint32_t)(i + 1); cmd[3] = STATIC_DESC(n, 0); cmd[4] = recv_static[1];
        return;
    }
    case 0x07: case 0x08: {   /* RecvFromOther (a mapped buffer: cmd[7], cmd[8]) / RecvFrom (receive static buffer 0)
                                 (handle, size, flags, address size) -> bytes; the sender's address to static buffer 0 or 1 */
        struct Sock *k = get(cmd[1]);
        const uint32_t size = cmd[2], flags = cmd[3];
        const uint32_t buf = id == 7 ? cmd[8] : recv_static[1], room = id == 7 ? size : recv_static[0] >> 14;
        uint32_t *addr_static = id == 7 ? recv_static : recv_static + 2;
        if (!k) { reply2(cmd, id, -8); return; }
        const uint32_t want = size < room ? size : room;
        struct sockaddr_in a; memset(&a, 0, sizeof a); socklen_t al = sizeof a;
        int n;
        for (;;) {
            n = (int)recvfrom(k->s, (char *)(g_mem + buf), (int)want, (flags & 2) ? MSG_PEEK : 0, (struct sockaddr *)&a, &al);
            if (n >= 0) break;
            const int e = last_error();
            if (!would_block(e) || k->nonblock || (flags & 4)) { reply2(cmd, id, soc_error(e)); return; }
            const int32_t w = wait_ready(k->s, POLLIN);
            if (w) { reply2(cmd, id, w); return; }
        }
        const uint32_t an = cmd[4] ? write_addr(addr_static[1], addr_static[0] >> 14, &a) : 0;
        cmd[0] = HDR(id, 2, 4); cmd[1] = RES_OK; cmd[2] = (uint32_t)n;
        if (id == 7) { cmd[3] = STATIC_DESC(an, 0); cmd[4] = addr_static[1]; cmd[5] = (size << 4) | 0xC; cmd[6] = buf; }
        else { cmd[3] = STATIC_DESC((uint32_t)n, 0); cmd[4] = buf; cmd[5] = STATIC_DESC(an, 1); cmd[6] = addr_static[1]; }
        return;
    }
    case 0x09: case 0x0A: {   /* SendToOther (data: mapped buffer cmd[9], cmd[10]; address: cmd[7], cmd[8]) / SendTo (data:
                                 static buffer cmd[7], cmd[8]; address: cmd[9], cmd[10]) (handle, size, flags, address size) */
        struct Sock *k = get(cmd[1]);
        const uint32_t size = cmd[2], flags = cmd[3], addr_size = cmd[4];
        const uint32_t buf = id == 9 ? cmd[10] : cmd[8], addr = id == 9 ? cmd[8] : cmd[10];
        if (!k) { reply2(cmd, id, -8); return; }
        struct sockaddr_in a; const int to = addr_size && read_addr(addr, addr_size, &a);
        int n;
        for (;;) {
            n = (int)sendto(k->s, (const char *)(g_mem + buf), (int)size, MSG_NOSIGNAL, to ? (struct sockaddr *)&a : NULL, to ? (socklen_t)sizeof a : 0);
            if (n >= 0) break;
            const int e = last_error();
            if (!would_block(e) || k->nonblock || (flags & 4)) { reply2(cmd, id, soc_error(e)); return; }
            const int32_t w = wait_ready(k->s, POLLOUT);
            if (w) { reply2(cmd, id, w); return; }
        }
        reply2(cmd, id, n);
        return;
    }
    case 0x0B: {   /* Close(handle) */
        pthread_mutex_lock(&lock);
        struct Sock *k = get(cmd[1]);
        if (k) close_sock(k);
        pthread_mutex_unlock(&lock);
        reply2(cmd, 0xB, k ? 0 : -8);
        return;
    }
    case 0x0C: {   /* Shutdown(handle, how) */
        struct Sock *k = get(cmd[1]);
        reply2(cmd, 0xC, !k ? -8 : shutdown(k->s, (int)cmd[2]) == 0 ? 0 : soc_error(last_error()));
        return;
    }
    case 0x11: {   /* GetSockOpt(handle, level, name, size) -> the value (zeros) to receive static buffer 0 */
        struct Sock *k = get(cmd[1]);
        if (!k) { reply2(cmd, 0x11, -8); return; }
        const uint32_t room = recv_static[0] >> 14, size = cmd[4] < room ? cmd[4] : room;
        if (recv_static[1] && size) memset(g_mem + recv_static[1], 0, size);
        cmd[0] = HDR(0x11, 3, 2); cmd[1] = RES_OK; cmd[2] = 0; cmd[3] = size; cmd[4] = STATIC_DESC(size, 0); cmd[5] = recv_static[1];
        return;
    }
    case 0x12: reply2(cmd, 0x12, get(cmd[1]) ? 0 : -8); return;   /* SetSockOpt: taken (SO_REUSEADDR is set at bind) */
    case 0x13: {   /* Fcntl(handle, F_GETFL 3 / F_SETFL 4, flags): O_NONBLOCK 4 */
        struct Sock *k = get(cmd[1]);
        if (!k) { reply2(cmd, 0x13, -8); return; }
        if (cmd[2] == 4) { k->nonblock = (cmd[3] & 4) != 0; reply2(cmd, 0x13, 0); return; }
        reply2(cmd, 0x13, cmd[2] == 3 ? (k->nonblock ? 4 : 0) : -28);
        return;
    }
    case 0x16: reply2(cmd, 0x16, (int32_t)0x0100007F); return;   /* GetHostId: 127.0.0.1 */
    case 0x19:   /* ShutdownSockets */
        pthread_mutex_lock(&lock);
        for (int i = 0; i < MAX_SOCKS; i++) if (socks[i].used) close_sock(&socks[i]);
        pthread_mutex_unlock(&lock);
        cmd[0] = HDR(0x19, 1, 0); cmd[1] = RES_OK;
        return;
    default: {
        static uint32_t told[8]; static int ntold;
        int seen = 0; for (int i = 0; i < ntold; i++) seen |= told[i] == cmd[0];
        if (!seen) { if (ntold < 8) told[ntold++] = cmd[0]; fprintf(stderr, "svc: unhandled soc:U command %08x (replying EOPNOTSUPP)\n", cmd[0]); }
        reply2(cmd, id, -63);
    }
    }
}

/* PWR_SOC_TRACE=1: each request (its command, socket and size) and its result */
void soc_handle(KThread *t, uint32_t *cmd, KObject *session) {
    (void)session;
    static int trace = -1; if (trace < 0) trace = getenv("PWR_SOC_TRACE") != NULL;
    const uint32_t c0 = cmd[0], c1 = cmd[1], c2 = cmd[2];
    soc_request(cmd);
    if (trace) fprintf(stderr, "soc: [k%d] %08x (%u, %u) -> %d\n", t ? t->index : -1, c0, c1, c2, (int32_t)cmd[2]);
}

/* services.c, after a save state loads: the connections accepted are closed (the game in the state knows nothing of
   them; Randovania connects again), the server sockets stay */
void soc_state_loaded(void) {
    pthread_mutex_lock(&lock);
    for (int i = 0; i < MAX_SOCKS; i++) if (socks[i].used && socks[i].accepted) close_sock(&socks[i]);
    pthread_mutex_unlock(&lock);
}
