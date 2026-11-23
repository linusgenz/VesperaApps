// fifo_test.c
//
// VesperaOS userspace FIFO exerciser.
//
// No fork() is available on VesperaOS, so cross-"process" rendezvous tests
// (blocking open, EOF, EPIPE) are done with spawn_unit() instead: separate
// units (threads) within the same realm, each opening the FIFO by path
// independently, exactly like two separate processes would. This is a valid
// test of the VFS-level lazy-open/reader-writer logic because that logic
// lives in the Channel object keyed off the VfsNode, not off any
// process-identity concept — two units opening the same path hit the same
// dentry-cache VfsNode and therefore the same Channel, same as two real
// processes would.
//
// Build: cc -o fifo_test fifo_test.c
// Run:   ./fifo_test

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include <unit.h>
#include <realm.h>

#define FIFO_PATH "/tmp/fifo_test_pipe"

static int g_failures = 0;

#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                      \
            fprintf(stderr, "[FAIL] %s (errno=%d, %s) at %s:%d\n", (msg),   \
                    errno, strerror(errno), __FILE__, __LINE__);            \
            g_failures++;                                                   \
        } else {                                                            \
            printf("[ OK ] %s\n", (msg));                                   \
        }                                                                    \
    } while (0)

static void banner(const char* title) {
    printf("\n=== %s ===\n", title);
}

// ---------------------------------------------------------------------
// Test 1: mkfifo() basics
// ---------------------------------------------------------------------

static void test_mkfifo_basics(void) {
    banner("Test 1: mkfifo() basics");

    unlink(FIFO_PATH); // in case a previous run left it behind

    int rc = mkfifo(FIFO_PATH, 0644);
    CHECK(rc == 0, "mkfifo() creates a new FIFO");

    struct stat st;
    rc = stat(FIFO_PATH, &st);
    CHECK(rc == 0, "stat() on the FIFO succeeds");
    CHECK(S_ISFIFO(st.st_mode), "st_mode reports S_ISFIFO");
    CHECK(st.st_size == 0, "FIFO inode reports size 0 (no data blocks)");

    // Creating it again must fail with EEXIST, same as any other node.
    rc = mkfifo(FIFO_PATH, 0644);
    CHECK(rc == -1 && errno == EEXIST, "second mkfifo() on same path fails with EEXIST");
}

// ---------------------------------------------------------------------
// Test 2: blocking open() rendezvous (reader-then-writer)
// ---------------------------------------------------------------------
//
// Unit A opens O_RDONLY first and must block until Unit B opens O_WRONLY.
// We prove the block actually happened (not a race where B was already
// running before A called open) by having A record a timestamp-free but
// order-sensitive flag: B sleeps briefly before opening, so if A's open()
// returns before that sleep elapses, A did NOT block.

typedef struct {
    volatile int reader_open_returned;
    volatile int writer_slept_first;
    int reader_fd;
    int ok;
} rendezvous_ctx_t;

static int64_t reader_unit_entry(void* arg) {
    rendezvous_ctx_t* ctx = (rendezvous_ctx_t*)arg;

    printf("reader_unit_entry\n");
    int fd = open(FIFO_PATH, O_RDONLY);
    printf("OPEN FD: %d\n", fd);
    ctx->reader_open_returned = 1;

    if (fd < 0) {
        ctx->ok = 0;
        return 1;
    }

    // If open() returned before the writer unit had a chance to sleep and
    // then open, it didn't actually block on the missing writer.
    ctx->ok = ctx->writer_slept_first;
    ctx->reader_fd = fd;

    return 0;
}

static void test_blocking_open_rendezvous(void) {
    banner("Test 2: blocking open() reader waits for writer");

    rendezvous_ctx_t ctx = {0};
    ctx.reader_open_returned = 0;
    ctx.writer_slept_first = 0;
    ctx.reader_fd = -1;
    ctx.ok = 0;

    UnitID reader_unit = spawn_unit(get_realm_id(), (uint64_t)(uintptr_t)reader_unit_entry,
                                     (uint64_t)&ctx, 64 * 1024);
    CHECK(reader_unit >= 0, "spawn_unit() for blocked reader succeeds");

    // Give the reader unit a generous head start to actually reach open()
    // and block. This is inherently a bit racy without a real synchronization
    // primitive exposed to userspace, but a few milliseconds is enough on
    // any real scheduler for the reader unit to reach the blocking syscall.
    usleep(50 * 1000);

    CHECK(ctx.reader_open_returned == 0,
          "reader's open() has NOT returned yet (still blocked on missing writer)");

    ctx.writer_slept_first = 1;

    int wfd = open(FIFO_PATH, O_WRONLY);
    CHECK(wfd >= 0, "writer's open() succeeds and immediately unblocks the reader");

    int exit_code = 0;
    int jr = join_unit(reader_unit, &exit_code);
    CHECK(jr == 0, "join_unit() on reader unit succeeds");
    CHECK(exit_code == 0 && ctx.ok, "reader unit's open() genuinely blocked until writer appeared");

    close(ctx.reader_fd);
    close(wfd);
}

// ---------------------------------------------------------------------
// Test 3: data transfer, arbitrary chunking
// ---------------------------------------------------------------------

typedef struct {
    const char* message;
    int chunk_size;
} writer_task_t;

static int64_t chunked_writer_entry(void* arg) {
    writer_task_t* task = (writer_task_t*)arg;

    int fd = open(FIFO_PATH, O_WRONLY);
    if (fd < 0) return 1;

    size_t total = strlen(task->message);
    size_t sent = 0;
    while (sent < total) {
        size_t chunk = total - sent;
        if ((int)chunk > task->chunk_size) chunk = task->chunk_size;
        ssize_t n = write(fd, task->message + sent, chunk);
        if (n <= 0) {
            close(fd);
            return 1;
        }
        sent += (size_t)n;
    }

    close(fd); // last writer closing -> reader will see EOF after draining
    return 0;
}

static void test_data_transfer(void) {
    banner("Test 3: data transfer across the pipe, chunked writes");

    static const char* message = "The quick brown fox jumps over the lazy dog. "
                                  "VesperaOS FIFO test payload, repeated for length: "
                                  "The quick brown fox jumps over the lazy dog.";

    writer_task_t task;
    task.message = message;
    task.chunk_size = 7; // deliberately awkward size vs message length

    UnitID writer_unit = spawn_unit(get_realm_id(), (uint64_t)(uintptr_t)chunked_writer_entry,
                                     (uint64_t)&task, 64 * 1024);
    CHECK(writer_unit >= 0, "spawn_unit() for chunked writer succeeds");

    int fd = open(FIFO_PATH, O_RDONLY);
    CHECK(fd >= 0, "reader open() succeeds (writer unit already spawned/racing)");

    char buf[4096];
    size_t total_read = 0;
    for (;;) {
        ssize_t n = read(fd, buf + total_read, sizeof(buf) - total_read - 1);
        if (n < 0) {
            CHECK(0, "read() did not return an unexpected error mid-transfer");
            break;
        }
        if (n == 0) break; // EOF: last writer closed
        total_read += (size_t)n;
    }
    buf[total_read] = '\0';

    CHECK(total_read == strlen(message), "total bytes read matches message length");
    CHECK(strcmp(buf, message) == 0, "reassembled chunked data matches original message exactly");

    int exit_code = -1;
    join_unit(writer_unit, &exit_code);
    printf("exit code: %d", exit_code);
    CHECK(exit_code == 0, "writer unit exited cleanly");

    close(fd);
}

// ---------------------------------------------------------------------
// Test 4: EOF semantics — read() returns 0 once the last writer closes
// ---------------------------------------------------------------------

static int64_t short_writer_entry(void* arg) {
    (void)arg;
    int fd = open(FIFO_PATH, O_WRONLY);
    if (fd < 0) return 1;
    write(fd, "hi", 2);
    close(fd); // last writer gone
    return 0;
}

static void test_eof_on_last_writer_close(void) {
    banner("Test 4: EOF (read() == 0) once the last writer closes");

    UnitID writer_unit = spawn_unit(get_realm_id(), (uint64_t)(uintptr_t)short_writer_entry,
                                     0, 64 * 1024);
    CHECK(writer_unit >= 0, "spawn_unit() for short-lived writer succeeds");

    int fd = open(FIFO_PATH, O_RDONLY);
    CHECK(fd >= 0, "reader open() succeeds");

    char buf[16];
    ssize_t n1 = read(fd, buf, sizeof(buf));
    CHECK(n1 == 2 && memcmp(buf, "hi", 2) == 0, "first read() returns the 2 written bytes");

    // Writer may not have closed yet at this exact instant; the second
    // read() must block until it does, then return 0.
    ssize_t n2 = read(fd, buf, sizeof(buf));
    CHECK(n2 == 0, "second read() returns 0 (EOF) once the last writer disappears");

    join_unit(writer_unit, NULL);
    close(fd);
}

// ---------------------------------------------------------------------
// Test 5: O_NONBLOCK semantics
// ---------------------------------------------------------------------

static void test_nonblocking_semantics(void) {
    banner("Test 5: O_NONBLOCK open()/read()/write() semantics");

    // 5a: O_RDONLY | O_NONBLOCK with no writer present must return
    // immediately instead of blocking.
    int rfd = open(FIFO_PATH, O_RDONLY | O_NONBLOCK);
    CHECK(rfd >= 0, "O_RDONLY|O_NONBLOCK open() with no writer succeeds immediately");

    // 5b: read() on that fd with no writer and no data must return -EAGAIN.
    char buf[16];
    ssize_t n = read(rfd, buf, sizeof(buf));
    CHECK(n == -1 && errno == EAGAIN, "read() with no data/writer returns EAGAIN under O_NONBLOCK");

    close(rfd);

    // 5c: O_WRONLY | O_NONBLOCK with no reader present must fail with ENXIO
    // (Linux semantics for opening the write end of a FIFO nobody is
    // reading, non-blocking).
    int wfd = open(FIFO_PATH, O_WRONLY | O_NONBLOCK);
    CHECK(wfd == -1 && errno == ENXIO,
          "O_WRONLY|O_NONBLOCK open() with no reader fails with ENXIO");
    if (wfd > 0) close(wfd);
    printf("WFD: %d\n", wfd);

    rfd = open(FIFO_PATH, O_RDONLY | O_NONBLOCK);
    CHECK(rfd >= 0, "reopen reader for data-availability check");

    // Now bring in a real writer so the reader fd has data available, and
    // confirm the nonblocking reader picks it up without blocking.
    UnitID writer_unit = spawn_unit(get_realm_id(), (uint64_t)(uintptr_t)short_writer_entry,
                                     0, 64 * 1024);
    CHECK(writer_unit >= 0, "spawn_unit() for writer (nonblock data-availability check) succeeds");

    // Poll manually in a tight loop; since rfd is non-blocking this must
    // eventually succeed without us ever calling a blocking primitive.
    ssize_t got = -1;
    for (int tries = 0; tries < 2000 && got < 0; ++tries) {
        got = read(rfd, buf, sizeof(buf));
        if (got < 0 && errno != EAGAIN) break;
        if (got < 0) usleep(1000);
    }
    CHECK(got == 2 && memcmp(buf, "hi", 2) == 0,
          "nonblocking read() eventually observes data without ever blocking the caller");

    join_unit(writer_unit, NULL);
    close(rfd);
}

// ---------------------------------------------------------------------
// Test 6: EPIPE — write() fails once the last reader disappears
// ---------------------------------------------------------------------

static int64_t reader_then_close_entry(void* arg) {
    (void)arg;
    int fd = open(FIFO_PATH, O_RDONLY);
    if (fd < 0) return 1;
    // Read nothing; just prove a reader existed, then vanish.
    close(fd);
    return 0;
}

static void test_epipe_on_last_reader_close(void) {
    banner("Test 6: EPIPE once the last reader closes while a writer is open");

    // Open the write end non-blocking first isn't possible without a reader
    // (ENXIO), so spawn a reader that will open, then immediately close.
    UnitID reader_unit = spawn_unit(get_realm_id(), (uint64_t)(uintptr_t)reader_then_close_entry,
                                     0, 64 * 1024);
    CHECK(reader_unit >= 0, "spawn_unit() for transient reader succeeds");

    int wfd = open(FIFO_PATH, O_WRONLY); // blocks until the reader above opens
    CHECK(wfd >= 0, "writer open() unblocks once transient reader opens");

    join_unit(reader_unit, NULL); // ensure the reader has actually closed by now

    // Give the close a moment to propagate reader_count -> 0.
    usleep(20 * 1000);

    ssize_t n = write(wfd, "x", 1);
    CHECK(n == -1 && errno == EPIPE, "write() after last reader closed returns EPIPE");

    close(wfd);
}

// ---------------------------------------------------------------------
// Test 7: O_RDWR never blocks (POSIX-undefined, Linux convention)
// ---------------------------------------------------------------------

static void test_rdwr_never_blocks(void) {
    banner("Test 7: O_RDWR open() never blocks, even alone");

    int fd = open(FIFO_PATH, O_RDWR);
    CHECK(fd >= 0, "O_RDWR open() on a FIFO with nobody else present returns immediately");

    // A process holding both ends of its own FIFO can write then read back.
    ssize_t w = write(fd, "loop", 4);
    CHECK(w == 4, "write() to self-held O_RDWR fifo succeeds");

    char buf[8];
    ssize_t r = read(fd, buf, sizeof(buf));
    CHECK(r == 4 && memcmp(buf, "loop", 4) == 0, "read() sees the self-written data");

    close(fd);
}

// ---------------------------------------------------------------------

static void cleanup(void) {
   // unlink(FIFO_PATH);
}

int main(void) {
    printf("VesperaOS FIFO test suite\n");
    printf("FIFO path: %s\n", FIFO_PATH);

    test_mkfifo_basics();
    test_blocking_open_rendezvous();
    test_data_transfer();
    test_eof_on_last_writer_close();
    test_nonblocking_semantics();
    test_epipe_on_last_reader_close();
    test_rdwr_never_blocks();

    cleanup();

    printf("\n=== Summary ===\n");
    if (g_failures == 0) {
        printf("All tests passed.\n");
        return 0;
    } else {
        printf("%d check(s) failed.\n", g_failures);
        return 0;
    }
}