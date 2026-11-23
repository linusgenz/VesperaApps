// test_sock_server.c
//
// VesperaOS - AF_UNIX socket compliance test, SERVER side.
//
// Spawned by test_sock_client.c via spawn_realm() (no fork() on
// VesperaOS, so client and server are separate binaries rather than a
// forked copy of one source file). Runs every server-side scenario the
// client needs, one after another, each on its own socket path so a
// failure in one scenario can't leave stale state for the next.
//
// Exit code is the ONLY thing the client can observe about this process
// (wait_realm() returns it directly, no WIFEXITED/WEXITSTATUS encoding
// per Linus). Each scenario gets its own bit so a single run can report
// exactly which scenario(s) failed instead of collapsing everything into
// pass/fail:
//
//   bit 0 (1)  - roundtrip scenario failed
//   bit 1 (2)  - eof-on-close scenario failed
//   bit 2 (4)  - multiple-accepts scenario failed
//   bit 3 (8)  - msg_roundtrip (sendmsg/recvmsg, no ancillary data) failed
//   bit 4 (16) - fd_passing (sendmsg/recvmsg with SCM_RIGHTS) failed
//
// 0 means every scenario passed. Anything else is a bitmask of which
// scenario(s) failed -- printf output on this side additionally says
// exactly which internal step within a scenario went wrong, since the
// exit code alone only localizes to "which scenario", not "which check".

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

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

static void make_addr(struct sockaddr_un *addr, const char *path) {
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    strncpy(addr->sun_path, path, sizeof(addr->sun_path) - 1);
}

// Returns 0 on success, 1 on failure. Logs exactly where it failed.
static int run_roundtrip_server(void) {
    printf("[server] roundtrip: starting\n");
    unlink(ROUNDTRIP_PATH);

    int listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd < 0) { printf("[server] roundtrip: socket() failed errno=%d\n", errno); return 1; }

    struct sockaddr_un addr;
    make_addr(&addr, ROUNDTRIP_PATH);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        printf("[server] roundtrip: bind() failed errno=%d\n", errno);
        close(listen_fd);
        return 1;
    }
    if (listen(listen_fd, 1) < 0) {
        printf("[server] roundtrip: listen() failed errno=%d\n", errno);
        close(listen_fd);
        return 1;
    }

    printf("[server] roundtrip: listening, waiting for accept()\n");
    int conn_fd = accept(listen_fd, NULL, NULL);
    if (conn_fd < 0) {
        printf("[server] roundtrip: accept() failed errno=%d\n", errno);
        close(listen_fd);
        return 1;
    }

    char buf[128] = {0};
    ssize_t n = read(conn_fd, buf, sizeof(buf) - 1);
    if (n <= 0) {
        printf("[server] roundtrip: read() failed n=%zd errno=%d\n", n, errno);
        close(conn_fd);
        close(listen_fd);
        return 1;
    }
    if (strcmp(buf, CLIENT_MSG) != 0) {
        printf("[server] roundtrip: unexpected client message: \"%s\"\n", buf);
        close(conn_fd);
        close(listen_fd);
        return 1;
    }

    ssize_t w = write(conn_fd, SERVER_MSG, strlen(SERVER_MSG));
    if (w != (ssize_t)strlen(SERVER_MSG)) {
        printf("[server] roundtrip: write() short/failed w=%zd errno=%d\n", w, errno);
        close(conn_fd);
        close(listen_fd);
        return 1;
    }

    close(conn_fd);
    close(listen_fd);
    unlink(ROUNDTRIP_PATH);
    printf("[server] roundtrip: OK\n");
    return 0;
}

static int run_eof_server(void) {
    printf("[server] eof: starting\n");
    unlink(EOF_PATH);

    int listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd < 0) { printf("[server] eof: socket() failed errno=%d\n", errno); return 1; }

    struct sockaddr_un addr;
    make_addr(&addr, EOF_PATH);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        printf("[server] eof: bind() failed errno=%d\n", errno);
        close(listen_fd);
        return 1;
    }
    if (listen(listen_fd, 1) < 0) {
        printf("[server] eof: listen() failed errno=%d\n", errno);
        close(listen_fd);
        return 1;
    }

    printf("[server] eof: listening, waiting for accept()\n");
    int conn_fd = accept(listen_fd, NULL, NULL);
    if (conn_fd < 0) {
        printf("[server] eof: accept() failed errno=%d\n", errno);
        close(listen_fd);
        return 1;
    }

    // Orderly close, no data ever sent -- client's read() must observe EOF.
    close(conn_fd);
    close(listen_fd);
    unlink(EOF_PATH);
    printf("[server] eof: OK\n");
    return 0;
}

static int run_multi_accept_server(void) {
    printf("[server] multi_accept: starting\n");
    unlink(MULTI_PATH);

    int listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd < 0) { printf("[server] multi_accept: socket() failed errno=%d\n", errno); return 1; }

    struct sockaddr_un addr;
    make_addr(&addr, MULTI_PATH);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        printf("[server] multi_accept: bind() failed errno=%d\n", errno);
        close(listen_fd);
        return 1;
    }
    if (listen(listen_fd, 2) < 0) {
        printf("[server] multi_accept: listen() failed errno=%d\n", errno);
        close(listen_fd);
        return 1;
    }

    printf("[server] multi_accept: listening, waiting for first accept()\n");
    int conn1 = accept(listen_fd, NULL, NULL);
    if (conn1 < 0) {
        printf("[server] multi_accept: first accept() failed errno=%d\n", errno);
        close(listen_fd);
        return 1;
    }

    printf("[server] multi_accept: waiting for second accept()\n");
    int conn2 = accept(listen_fd, NULL, NULL);
    if (conn2 < 0) {
        printf("[server] multi_accept: second accept() failed errno=%d\n", errno);
        close(conn1);
        close(listen_fd);
        return 1;
    }

    if (conn1 == conn2) {
        printf("[server] multi_accept: accept() returned the same fd twice (%d)\n", conn1);
        close(conn1);
        close(listen_fd);
        return 1;
    }

    if (write(conn1, "A", 1) != 1) {
        printf("[server] multi_accept: write() to conn1 failed errno=%d\n", errno);
        close(conn1);
        close(conn2);
        close(listen_fd);
        return 1;
    }
    if (write(conn2, "B", 1) != 1) {
        printf("[server] multi_accept: write() to conn2 failed errno=%d\n", errno);
        close(conn1);
        close(conn2);
        close(listen_fd);
        return 1;
    }

    close(conn1);
    close(conn2);
    close(listen_fd);
    unlink(MULTI_PATH);
    printf("[server] multi_accept: OK\n");
    return 0;
}

// Payload-only sendmsg()/recvmsg() -- no SCM_RIGHTS, no msg_control at
// all. Verifies the framed message format round-trips correctly before
// the next scenario layers ancillary data on top of it.
static int run_msg_roundtrip_server(void) {
    printf("[server] msg_roundtrip: starting\n");
    unlink(MSG_ROUNDTRIP_PATH);

    int listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd < 0) { printf("[server] msg_roundtrip: socket() failed errno=%d\n", errno); return 1; }

    struct sockaddr_un addr;
    make_addr(&addr, MSG_ROUNDTRIP_PATH);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        printf("[server] msg_roundtrip: bind() failed errno=%d\n", errno);
        close(listen_fd);
        return 1;
    }
    if (listen(listen_fd, 1) < 0) {
        printf("[server] msg_roundtrip: listen() failed errno=%d\n", errno);
        close(listen_fd);
        return 1;
    }

    printf("[server] msg_roundtrip: listening, waiting for accept()\n");
    int conn_fd = accept(listen_fd, NULL, NULL);
    if (conn_fd < 0) {
        printf("[server] msg_roundtrip: accept() failed errno=%d\n", errno);
        close(listen_fd);
        return 1;
    }

    char buf[128] = {0};
    struct iovec recv_iov;
    recv_iov.iov_base = buf;
    recv_iov.iov_len = sizeof(buf) - 1;

    struct msghdr recv_msg;
    memset(&recv_msg, 0, sizeof(recv_msg));
    recv_msg.msg_iov = &recv_iov;
    recv_msg.msg_iovlen = 1;
    // msg_control left zeroed -- not expecting any ancillary data here.

    ssize_t n = recvmsg(conn_fd, &recv_msg, 0);
    if (n <= 0) {
        printf("[server] msg_roundtrip: recvmsg() failed n=%zd errno=%d\n", n, errno);
        close(conn_fd);
        close(listen_fd);
        return 1;
    }
    if (strcmp(buf, MSG_CLIENT_TEXT) != 0) {
        printf("[server] msg_roundtrip: unexpected client message: \"%s\"\n", buf);
        close(conn_fd);
        close(listen_fd);
        return 1;
    }
    if (recv_msg.msg_controllen != 0) {
        printf("[server] msg_roundtrip: unexpectedly received %u bytes of ancillary data\n",
               (unsigned)recv_msg.msg_controllen);
        close(conn_fd);
        close(listen_fd);
        return 1;
    }

    struct iovec send_iov;
    send_iov.iov_base = (void *)MSG_SERVER_TEXT;
    send_iov.iov_len = strlen(MSG_SERVER_TEXT);

    struct msghdr send_msg;
    memset(&send_msg, 0, sizeof(send_msg));
    send_msg.msg_iov = &send_iov;
    send_msg.msg_iovlen = 1;

    ssize_t w = sendmsg(conn_fd, &send_msg, 0);
    if (w != (ssize_t)strlen(MSG_SERVER_TEXT)) {
        printf("[server] msg_roundtrip: sendmsg() short/failed w=%zd errno=%d\n", w, errno);
        close(conn_fd);
        close(listen_fd);
        return 1;
    }

    close(conn_fd);
    close(listen_fd);
    unlink(MSG_ROUNDTRIP_PATH);
    printf("[server] msg_roundtrip: OK\n");
    return 0;
}

// sendmsg() with SCM_RIGHTS -- passes a freshly created, never-connected
// socket handle to the client alongside a short text tag. A fresh
// socket() (rather than e.g. HANDLE_STDIN) is used deliberately: it's
// guaranteed transferable without relying on any assumption about how
// stdio handles happen to be flagged, and it costs nothing to create
// purely for this test.
static int run_fd_passing_server(void) {
    printf("[server] fd_passing: starting\n");
    unlink(FD_PASSING_PATH);

    int listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd < 0) { printf("[server] fd_passing: socket() failed errno=%d\n", errno); return 1; }

    struct sockaddr_un addr;
    make_addr(&addr, FD_PASSING_PATH);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        printf("[server] fd_passing: bind() failed errno=%d\n", errno);
        close(listen_fd);
        return 1;
    }
    if (listen(listen_fd, 1) < 0) {
        printf("[server] fd_passing: listen() failed errno=%d\n", errno);
        close(listen_fd);
        return 1;
    }

    // The handle we're going to hand to the client. Deliberately never
    // bound/connected -- its only purpose here is to be a valid,
    // transferable handle whose identity the client can't have any
    // other way of already holding.
    int gift_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (gift_fd < 0) {
        printf("[server] fd_passing: socket() for gift handle failed errno=%d\n", errno);
        close(listen_fd);
        return 1;
    }

    printf("[server] fd_passing: listening, waiting for accept()\n");
    int conn_fd = accept(listen_fd, NULL, NULL);
    if (conn_fd < 0) {
        printf("[server] fd_passing: accept() failed errno=%d\n", errno);
        close(gift_fd);
        close(listen_fd);
        return 1;
    }

    struct iovec send_iov;
    send_iov.iov_base = (void *)FD_PASSING_TAG;
    send_iov.iov_len = strlen(FD_PASSING_TAG);

    union {
        struct cmsghdr align;
        unsigned char buf[128];
    } control_buf;
    memset(control_buf.buf, 0, sizeof(control_buf.buf));

    struct msghdr send_msg;
    memset(&send_msg, 0, sizeof(send_msg));
    send_msg.msg_iov = &send_iov;
    send_msg.msg_iovlen = 1;
    send_msg.msg_control = control_buf.buf;
    // SENDMSG_CMSG_SPACE, not plain CMSG_SPACE: socket.c's sendmsg()
    // grows each int-sized fd slot into an int64_t HandleId in place
    // before the syscall, so the buffer needs room for the wider value
    // even though only an int is written into it below.
    send_msg.msg_controllen = SENDMSG_CMSG_SPACE(1);

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&send_msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    // Standard int-sized cmsg_len here -- this is what a POSIX caller of
    // sendmsg() writes; socket.c's wrapper rewrites this to the
    // HandleId-sized length itself once it grows the payload.
    cmsg->cmsg_len = (socklen_t)CMSG_LEN(sizeof(int));

    // gift_fd is this process's own, perfectly ordinary userspace fd.
    // socket.c's sendmsg() wrapper does the fd -> HandleId translation
    // internally (via fd_table_get()) before the syscall -- this code
    // never touches fd_table or a raw handle id at all, exactly like a
    // normal SCM_RIGHTS sender on any POSIX system.
    memcpy(CMSG_DATA(cmsg), &gift_fd, sizeof(gift_fd));

    ssize_t w = sendmsg(conn_fd, &send_msg, 0);
    if (w != (ssize_t)strlen(FD_PASSING_TAG)) {
        printf("[server] fd_passing: sendmsg() short/failed w=%zd errno=%d\n", w, errno);
        close(conn_fd);
        close(gift_fd);
        close(listen_fd);
        return 1;
    }

    close(conn_fd);
    close(gift_fd);
    close(listen_fd);
    unlink(FD_PASSING_PATH);
    printf("[server] fd_passing: OK\n");
    return 0;
}

int main(void) {
    int result_mask = 0;

    if (run_roundtrip_server() != 0)      result_mask |= 1;
    if (run_eof_server() != 0)            result_mask |= 2;
    if (run_multi_accept_server() != 0)   result_mask |= 4;
    if (run_msg_roundtrip_server() != 0)  result_mask |= 8;
    if (run_fd_passing_server() != 0)     result_mask |= 16;

    printf("[server] done, exit mask=%d\n", result_mask);
    return result_mask;
}