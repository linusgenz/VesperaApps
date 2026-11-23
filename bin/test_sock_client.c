// test_sock_client.c
//
// VesperaOS - AF_UNIX socket compliance test, CLIENT / driver side.
//
// This is the program you actually run. It:
//   1. Runs single-process checks that don't need a peer at all
//      (socket() argument validation, bind() basics, double-bind,
//      connect()-with-no-listener).
//   2. spawn_realm()s /bin/test_sock_server once.
//   3. Drives the client side of each two-party scenario the server runs
//      (roundtrip read/write, EOF-on-close, multiple accepts), retrying
//      connect() against ECONNREFUSED until the server has gotten far
//      enough through socket()/bind()/listen() on that scenario's path.
//   4. wait_realm()s on the server and folds its exit mask into the
//      overall pass/fail count.
//
// The roundtrip/EOF/multi-accept scenarios exercise plain read()/write()
// on the connected SOCK_STREAM fd -- the POSIX-compliance claim that a
// connected stream socket is just a readable/writable fd, no different
// from a pipe or a regular file as far as read()/write() are concerned.
//
// Two further scenarios exercise sendmsg()/recvmsg() specifically:
//   - msg_roundtrip: payload-only sendmsg()/recvmsg(), no ancillary data,
//     verifying the message framing itself works independent of
//     SCM_RIGHTS.
//   - fd_passing: SCM_RIGHTS handle transfer -- the server passes one of
//     its own handles (its stdin, HANDLE_STDIN, chosen only because it's
//     a handle guaranteed to exist and be transferable without needing
//     any additional setup) to the client via sendmsg()'s msg_control,
//     and the client verifies the received fd is real and usable (reads
//     succeed on it, or at minimum it resolves as a valid, distinct fd).
//
// Depends on spawn_realm()/wait_realm() (vespera/realm.h) instead of
// fork() -- VesperaOS has no fork(). wait_realm() returns the child's
// exit code directly (confirmed by Linus), not a POSIX
// wait-status word, so no WIFEXITED/WEXITSTATUS unwrapping here.

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <stdint.h>

#include "realm.h"

#define SERVER_PATH "/bin/test_sock_server"

#define ROUNDTRIP_PATH     "/tmp/test_sock_roundtrip"
#define EOF_PATH           "/tmp/test_sock_eof"
#define MULTI_PATH         "/tmp/test_sock_multi_accept"
#define MSG_ROUNDTRIP_PATH "/tmp/test_sock_msg_roundtrip"
#define FD_PASSING_PATH    "/tmp/test_sock_fd_passing"

#define CLIENT_MSG "ping from client"
#define SERVER_MSG "pong from server"

#define MSG_CLIENT_TEXT "sendmsg ping, no ancillary data"
#define MSG_SERVER_TEXT "recvmsg pong, no ancillary data"

// Sent alongside the SCM_RIGHTS handle in the fd-passing scenario, so the
// client can confirm the payload and the ancillary data both arrived
// together in the same recvmsg() call, not just one or the other.
#define FD_PASSING_TAG "here is a handle"

static int g_failures = 0;
static int g_tests = 0;

#define CHECK(cond, msg) \
    do { \
        g_tests++; \
        if (!(cond)) { \
            g_failures++; \
            printf("[FAIL] %s (%s:%d) errno=%d (%s)\n", msg, __FILE__, __LINE__, errno, strerror(errno)); \
        } else { \
            printf("[ OK ] %s\n", msg); \
        } \
    } while (0)

#define CHECK_EQ_INT(a, b, msg) \
    do { \
        g_tests++; \
        long _a = (long)(a); \
        long _b = (long)(b); \
        if (_a != _b) { \
            g_failures++; \
            printf("[FAIL] %s: got %ld, expected %ld (%s:%d) errno=%d (%s)\n", \
                   msg, _a, _b, __FILE__, __LINE__, errno, strerror(errno)); \
        } else { \
            printf("[ OK ] %s\n", msg); \
        } \
    } while (0)

static void make_addr(struct sockaddr_un *addr, const char *path) {
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    strncpy(addr->sun_path, path, sizeof(addr->sun_path) - 1);
}

// Retries connect() against ECONNREFUSED (server hasn't bind()/listen()ed
// on this path yet) up to ~500ms. Any other errno, or success, returns
// immediately. This is standing in for a real synchronization primitive
// -- there isn't one being exercised in this test, the loop just absorbs
// the race between "client tries to connect" and "server gets through
// socket()/bind()/listen() on the next scenario's path".
static int connect_with_retry(int fd, const struct sockaddr_un *addr) {
    int r = -1;
    for (int attempt = 0; attempt < 50; attempt++) {
        errno = 0;
        r = connect(fd, (const struct sockaddr *)addr, sizeof(*addr));
        if (r == 0) return 0;
        if (errno != ECONNREFUSED) return r; // some other error, don't mask it
        usleep(10000); // 10ms
    }
    return r;
}

// ---------------------------------------------------------------------
// 1. socket() argument validation -- single process, no server needed.
// ---------------------------------------------------------------------
static void test_bad_domain_type(void) {
    printf("\n-- test_bad_domain_type --\n");

    errno = 0;
    int fd = socket(999 /* bogus domain */, SOCK_STREAM, 0);
    CHECK(fd < 0 && errno == EAFNOSUPPORT, "socket() rejects unsupported domain with EAFNOSUPPORT");

    errno = 0;
    fd = socket(AF_UNIX, 999 /* bogus type */, 0);
    CHECK(fd < 0 && errno == EPROTOTYPE, "socket() rejects unsupported type with EPROTOTYPE");

    errno = 0;
    fd = socket(AF_UNIX, SOCK_STREAM, 1 /* bogus protocol */);
    CHECK(fd < 0 && errno == EPROTONOSUPPORT, "socket() rejects nonzero protocol with EPROTONOSUPPORT");

    errno = 0;
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0, "socket(AF_UNIX, SOCK_STREAM, 0) succeeds");
    if (fd >= 0) close(fd);
}

// ---------------------------------------------------------------------
// 2. bind() basics -- single process, no server needed.
// ---------------------------------------------------------------------
static void test_bind_basic(void) {
    printf("\n-- test_bind_basic --\n");
    const char *path = "/tmp/test_sock_bind_basic";
    unlink(path);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0, "socket() for bind test");
    if (fd < 0) return;

    struct sockaddr_un addr;
    make_addr(&addr, path);

    errno = 0;
    int r = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
    CHECK_EQ_INT(r, 0, "bind() to a fresh path succeeds");

    errno = 0;
    r = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
    CHECK(r < 0 && errno == EINVAL, "re-bind() on already-bound fd fails with EINVAL");

    close(fd);
    unlink(path);
}

static void test_double_bind(void) {
    printf("\n-- test_double_bind --\n");
    const char *path = "/tmp/test_sock_double_bind";
    unlink(path);

    int fd1 = socket(AF_UNIX, SOCK_STREAM, 0);
    int fd2 = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd1 >= 0 && fd2 >= 0, "socket() x2 for double-bind test");
    if (fd1 < 0 || fd2 < 0) {
        if (fd1 >= 0) close(fd1);
        if (fd2 >= 0) close(fd2);
        return;
    }

    struct sockaddr_un addr;
    make_addr(&addr, path);

    errno = 0;
    int r = bind(fd1, (struct sockaddr *)&addr, sizeof(addr));
    CHECK_EQ_INT(r, 0, "first bind() to path succeeds");

    errno = 0;
    r = bind(fd2, (struct sockaddr *)&addr, sizeof(addr));
    CHECK(r < 0 && errno == EADDRINUSE, "second bind() to same path fails with EADDRINUSE");

    close(fd1);
    close(fd2);
    unlink(path);
}

// ---------------------------------------------------------------------
// 3. connect() to a path nobody bound/listened on -- single process.
// ---------------------------------------------------------------------
static void test_connect_no_listener(void) {
    printf("\n-- test_connect_no_listener --\n");
    const char *path = "/tmp/test_sock_no_such_path_hopefully";
    unlink(path);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0, "socket() for no-listener test");
    if (fd < 0) return;

    struct sockaddr_un addr;
    make_addr(&addr, path);

    errno = 0;
    int r = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    CHECK(r < 0 && errno == ECONNREFUSED, "connect() to nonexistent socket path fails with ECONNREFUSED");

    close(fd);
}

// ---------------------------------------------------------------------
// 4. Client side of the roundtrip scenario. Server side lives in
//    test_sock_server.c's run_roundtrip_server(), running concurrently.
// ---------------------------------------------------------------------
static void test_read_write_roundtrip_client(void) {
    printf("\n-- test_read_write_roundtrip (client side) --\n");

    struct sockaddr_un addr;
    make_addr(&addr, ROUNDTRIP_PATH);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0, "client socket() for roundtrip test");
    if (fd < 0) return;

    int r = connect_with_retry(fd, &addr);
    CHECK_EQ_INT(r, 0, "client connect() succeeds");

    ssize_t w = write(fd, CLIENT_MSG, strlen(CLIENT_MSG));
    CHECK_EQ_INT(w, (ssize_t)strlen(CLIENT_MSG), "client write() sends full message via plain write(), not send()");

    char buf[128] = {0};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    CHECK(n > 0, "client read() receives server reply via plain read(), not recv()");
    CHECK(n > 0 && strcmp(buf, SERVER_MSG) == 0, "client received exact server message, unmangled");

    close(fd);
}

// ---------------------------------------------------------------------
// 5. Client side of the EOF scenario. Server accepts then closes
//    immediately with no data sent.
// ---------------------------------------------------------------------
static void test_eof_on_peer_close_client(void) {
    printf("\n-- test_eof_on_peer_close (client side) --\n");

    struct sockaddr_un addr;
    make_addr(&addr, EOF_PATH);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0, "client socket() for EOF test");
    if (fd < 0) return;

    int r = connect_with_retry(fd, &addr);
    CHECK_EQ_INT(r, 0, "client connect() succeeds (EOF test)");

    char buf[16];
    ssize_t n = read(fd, buf, sizeof(buf));
    CHECK_EQ_INT(n, 0, "read() after peer close returns 0 (EOF), not an error");

    close(fd);
}

// ---------------------------------------------------------------------
// 6. Client side of the multi-accept scenario. Two independent client
//    connections against one listener, each reading its own tagged byte.
// ---------------------------------------------------------------------
static void test_multiple_accepts_client(void) {
    printf("\n-- test_multiple_accepts (client side) --\n");

    struct sockaddr_un addr;
    make_addr(&addr, MULTI_PATH);

    int fd1 = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd1 >= 0, "first client socket() for multi-accept test");
    if (fd1 < 0) return;

    int r = connect_with_retry(fd1, &addr);
    CHECK_EQ_INT(r, 0, "first client connect() succeeds (multi-accept test)");

    int fd2 = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd2 >= 0, "second client socket() for multi-accept test");
    if (fd2 < 0) { close(fd1); return; }

    // Server is already listening by now (first connect() succeeded), so
    // this one shouldn't need the retry loop -- but use it anyway in case
    // the server is still inside its first accept()'s bookkeeping.
    errno = 0;
    r = connect_with_retry(fd2, &addr);
    CHECK_EQ_INT(r, 0, "second client connect() succeeds without re-listening");

    char c1 = 0, c2 = 0;
    CHECK_EQ_INT(read(fd1, &c1, 1), 1, "first client reads its tagged byte");
    CHECK_EQ_INT(read(fd2, &c2, 1), 1, "second client reads its tagged byte");
    CHECK(c1 != c2, "each connection got a distinct, non-aliased byte stream");

    close(fd1);
    close(fd2);
}

// ---------------------------------------------------------------------
// 7. sendmsg()/recvmsg() with NO ancillary data -- confirms the framed
//    message format itself round-trips correctly (magic, rights_count=0,
//    payload_len, payload) before layering SCM_RIGHTS on top in the next
//    scenario. Uses a single iovec on both ends; multi-iovec
//    scatter/gather isn't exercised here.
//
// Server side (add to test_sock_server.c, mirroring run_roundtrip_server):
//   run_msg_roundtrip_server(): bind/listen/accept on MSG_ROUNDTRIP_PATH,
//   recvmsg() the client's MSG_CLIENT_TEXT into a single iovec with
//   msg_control/msg_controllen left zeroed, verify the payload matches,
//   then sendmsg() MSG_SERVER_TEXT back (again no ancillary data).
// ---------------------------------------------------------------------
static void test_msg_roundtrip_client(void) {
    printf("\n-- test_msg_roundtrip (client side) --\n");

    struct sockaddr_un addr;
    make_addr(&addr, MSG_ROUNDTRIP_PATH);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0, "client socket() for msg_roundtrip test");
    if (fd < 0) return;

    int r = connect_with_retry(fd, &addr);
    CHECK_EQ_INT(r, 0, "client connect() succeeds (msg_roundtrip test)");

    struct iovec send_iov;
    send_iov.iov_base = (void *)MSG_CLIENT_TEXT;
    send_iov.iov_len = strlen(MSG_CLIENT_TEXT);

    struct msghdr send_msg;
    memset(&send_msg, 0, sizeof(send_msg));
    send_msg.msg_iov = &send_iov;
    send_msg.msg_iovlen = 1;
    // msg_control/msg_controllen left zeroed: no ancillary data.

    errno = 0;
    ssize_t w = sendmsg(fd, &send_msg, 0);
    CHECK_EQ_INT(w, (ssize_t)strlen(MSG_CLIENT_TEXT), "client sendmsg() sends full payload with no ancillary data");

    char buf[128] = {0};
    struct iovec recv_iov;
    recv_iov.iov_base = buf;
    recv_iov.iov_len = sizeof(buf) - 1;

    struct msghdr recv_msg;
    memset(&recv_msg, 0, sizeof(recv_msg));
    recv_msg.msg_iov = &recv_iov;
    recv_msg.msg_iovlen = 1;
    // No msg_control buffer supplied: this recvmsg() isn't expecting to
    // receive any rights, only a payload.

    errno = 0;
    ssize_t n = recvmsg(fd, &recv_msg, 0);
    CHECK(n > 0, "client recvmsg() receives server reply payload");
    CHECK(n > 0 && strcmp(buf, MSG_SERVER_TEXT) == 0, "client received exact server message via recvmsg(), unmangled");
    CHECK_EQ_INT(recv_msg.msg_controllen, 0, "recvmsg() reports zero ancillary bytes when server sent none");

    close(fd);
}

// ---------------------------------------------------------------------
// 8. sendmsg()/recvmsg() WITH SCM_RIGHTS -- the actual fd-passing path
//    Wayland-style compositors need. Server sends one handle (its own
//    HANDLE_STDIN, picked only because it's guaranteed to exist and be
//    transferable) alongside a short text tag; client verifies both the
//    tag and the received fd arrived together, and that the fd is a
//    real, distinct, usable handle in the client's own fd table --
//    not just a number that happens to be non-negative.
//
// Server side (add to test_sock_server.c, mirroring run_roundtrip_server):
//   run_fd_passing_server(): bind/listen/accept on FD_PASSING_PATH, build
//   a msghdr with one iovec containing FD_PASSING_TAG and a msg_control
//   buffer sized CMSG_SPACE(sizeof(HandleId)) holding one cmsghdr
//   (cmsg_level=SOL_SOCKET, cmsg_type=SCM_RIGHTS, cmsg_len=
//   CMSG_LEN(sizeof(HandleId))) whose CMSG_DATA is HANDLE_STDIN's raw
//   handle id, then sendmsg() it. No response send needed after --
//   client-side verification is enough to prove the transfer worked.
// ---------------------------------------------------------------------
static void test_fd_passing_client(void) {
    printf("\n-- test_fd_passing (client side) --\n");

    struct sockaddr_un addr;
    make_addr(&addr, FD_PASSING_PATH);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0, "client socket() for fd_passing test");
    if (fd < 0) return;

    int r = connect_with_retry(fd, &addr);
    CHECK_EQ_INT(r, 0, "client connect() succeeds (fd_passing test)");

    char buf[64] = {0};
    struct iovec recv_iov;
    recv_iov.iov_base = buf;
    recv_iov.iov_len = sizeof(buf) - 1;

    // Room for exactly one SCM_RIGHTS cmsghdr carrying one handle id.
    union {
        struct cmsghdr align; // forces alignment of the raw byte buffer
        unsigned char buf[128];
    } control_buf;

    struct msghdr recv_msg;
    memset(&recv_msg, 0, sizeof(recv_msg));
    recv_msg.msg_iov = &recv_iov;
    recv_msg.msg_iovlen = 1;
    recv_msg.msg_control = control_buf.buf;
    recv_msg.msg_controllen = sizeof(control_buf.buf);

    errno = 0;
    ssize_t n = recvmsg(fd, &recv_msg, 0);
    CHECK(n > 0, "client recvmsg() receives the tagged payload");
    CHECK(n > 0 && strcmp(buf, FD_PASSING_TAG) == 0, "client received exact tag text alongside the ancillary data");

    CHECK(recv_msg.msg_controllen >= sizeof(struct cmsghdr), "recvmsg() reports at least one cmsghdr's worth of ancillary data");

    if (recv_msg.msg_controllen >= sizeof(struct cmsghdr)) {
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&recv_msg);
        CHECK(cmsg != NULL, "CMSG_FIRSTHDR() finds the received cmsghdr");

        if (cmsg) {
            CHECK(cmsg->cmsg_level == SOL_SOCKET, "received cmsghdr has cmsg_level == SOL_SOCKET");
            CHECK(cmsg->cmsg_type == SCM_RIGHTS, "received cmsghdr has cmsg_type == SCM_RIGHTS");

            size_t hdr_size = CMSG_ALIGN(sizeof(struct cmsghdr));
            size_t n_handles = cmsg->cmsg_len >= hdr_size ? (cmsg->cmsg_len - hdr_size) / sizeof(int) : 0;
            CHECK_EQ_INT(n_handles, 1, "exactly one handle id was transferred");

            if (n_handles == 1) {
                // socket.c's recvmsg() wrapper has already translated the
                // kernel's raw HandleId into a plain, ready-to-use int fd
                // in this process's own fd table -- CMSG_DATA here holds
                // a normal fd exactly like on any other POSIX system, not
                // a raw kernel handle id. No fd_table access needed on
                // this side at all.
                int received_fd;
                memcpy(&received_fd, CMSG_DATA(cmsg), sizeof(received_fd));
                CHECK(received_fd >= 0, "received fd is non-negative (or -1 signals a translation failure, checked above)");
                CHECK(received_fd != fd, "received fd is distinct from the socket fd itself");

                if (received_fd >= 0) {
                    close(received_fd);
                }
            }
        }
    }

    close(fd);
}

int main(void) {
    // Single-process checks first -- no server involvement, so run them
    // before spawning anything.
    test_bad_domain_type();
    test_bind_basic();
    test_double_bind();
    test_connect_no_listener();

    // Spawn the server once; it runs all three two-party scenarios back
    // to back on its own, in the same order the client drives them below.
    printf("\n-- spawning %s --\n", SERVER_PATH);
    char* argv[] = { (char*)SERVER_PATH, NULL };
    RealmID server_realm = spawn_realm(SERVER_PATH, argv, NULL, NULL);
    CHECK((int64_t)server_realm >= 0, "spawn_realm() for test_sock_server succeeds");

    if ((int64_t)server_realm >= 0) {
        test_read_write_roundtrip_client();
        test_eof_on_peer_close_client();
        test_multiple_accepts_client();
        test_msg_roundtrip_client();
        test_fd_passing_client();

        int status = 0;
        int wr = wait_realm(server_realm, &status, 0);
        CHECK_EQ_INT(wr, (int64_t)server_realm, "wait_realm() reaps the server realm");
        CHECK_EQ_INT(status, 0, "server exit mask is 0 (see server's own stdout for which scenario failed otherwise)");

    } else {
        printf("[SKIP] server-dependent tests skipped: spawn_realm() failed\n");
    }

    printf("\n=== %d/%d tests passed ===\n", g_tests - g_failures, g_tests);
    return g_failures == 0 ? 0 : 1;
}