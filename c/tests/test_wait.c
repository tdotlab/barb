// Tests for ops_wait (src/posix/ops.c): the main loop's wait, which is select(2) behind poll(2)'s
// interface because Apple's poll() cannot watch a terminal. It must report exactly what poll would
// for the cases the loop uses: readable, not readable, end of file, a timeout, and no timeout.
// Then what ops.c does with files and timers when things are not as usual.
#include "check.h"
#include "../src/posix/ops.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static struct pollfd want(int fd) {
    struct pollfd p;
    p.fd = fd; p.events = POLLIN; p.revents = 0;
    return p;
}

static void put(int fd) { if (write(fd, "x", 1) != 1) exit(2); }

static void test_nothing_ready(void) {
    int a[2];
    CHECK(pipe(a) == 0);
    struct pollfd p = want(a[0]);
    CHECK_INT(ops_wait(&p, 1, 0), 0);
    CHECK_INT(p.revents, 0);

    long long t0 = now_ms();
    CHECK_INT(ops_wait(&p, 1, 60), 0);
    long long dt = now_ms() - t0;
    CHECK(dt >= 50 && dt < 1000);

    t0 = now_ms();                      // more than a second: the seconds and the rest both count
    CHECK_INT(ops_wait(&p, 1, 1150), 0);
    dt = now_ms() - t0;
    CHECK(dt >= 1100 && dt < 2000);
    CHECK_INT(p.revents, 0);
    close(a[0]); close(a[1]);
}

static void test_ready(void) {
    int a[2], b[2];
    CHECK(pipe(a) == 0 && pipe(b) == 0);
    put(a[1]);
    struct pollfd p = want(a[0]);
    long long t0 = now_ms();
    CHECK_INT(ops_wait(&p, 1, 5000), 1);          // it does not sit out the timeout
    CHECK(now_ms() - t0 < 500);
    CHECK_INT(p.revents, POLLIN);
    CHECK_INT(ops_wait(&p, 1, -1), 1);            // and with no timeout at all it still returns
    CHECK_INT(p.revents, POLLIN);

    // Of two, only the one with data is reported, whichever comes first, and the highest descriptor
    // is watched like the others.
    struct pollfd two[2] = { want(a[0]), want(b[0]) };
    CHECK_INT(ops_wait(two, 2, 0), 1);
    CHECK_INT(two[0].revents, POLLIN);
    CHECK_INT(two[1].revents, 0);
    char c;
    CHECK(read(a[0], &c, 1) == 1);
    put(b[1]);
    two[0] = want(a[0]); two[1] = want(b[0]);
    CHECK_INT(ops_wait(two, 2, 0), 1);
    CHECK_INT(two[0].revents, 0);
    CHECK_INT(two[1].revents, POLLIN);
    put(a[1]);
    two[0] = want(a[0]); two[1] = want(b[0]);
    CHECK_INT(ops_wait(two, 2, 0), 2);
    CHECK_INT(two[0].revents, POLLIN);
    CHECK_INT(two[1].revents, POLLIN);
    close(a[0]); close(a[1]); close(b[0]); close(b[1]);
}

static void test_odd_descriptors(void) {
    int a[2];
    CHECK(pipe(a) == 0);

    close(a[1]);                                    // end of file is readable: the read says 0
    struct pollfd p = want(a[0]);
    CHECK_INT(ops_wait(&p, 1, 0), 1);
    CHECK(p.revents & POLLIN);
    close(a[0]);

    CHECK(pipe(a) == 0);
    put(a[1]);
    struct pollfd two[2] = { want(-1), want(a[0]) };    // a negative descriptor is skipped
    CHECK_INT(ops_wait(two, 2, 0), 1);
    CHECK_INT(two[0].revents, 0);
    CHECK_INT(two[1].revents, POLLIN);

    struct pollfd none = want(-1);                      // and with nothing else it only waits
    long long t0 = now_ms();
    CHECK_INT(ops_wait(&none, 1, 40), 0);
    CHECK(now_ms() - t0 >= 30);

    struct pollfd bad = want(900);                      // not open: an answer, not a hang (kernels differ:
    CHECK(fcntl(900, F_GETFD) < 0);                     // select says EBADF on some, "nothing" on others)
    int rb = ops_wait(&bad, 1, 0);
    CHECK(rb == 0 || (rb == 1 && bad.revents == POLLNVAL));

    int high = dup2(a[0], 1100);                        // too high for select: handed to poll
    if (high == 1100) {
        struct pollfd h = want(high);
        CHECK_INT(ops_wait(&h, 1, 0), 1);
        CHECK_INT(h.revents, POLLIN);
        close(high);
    }
    close(a[0]); close(a[1]);
}

// ---- files and timers ----

static ev_t got;
static int ngot;
static char got_note[200];
static void on_event(const ev_t* e) {
    got = *e;
    snprintf(got_note, sizeof got_note, "%.*s", (int)e->note.n, e->note.p ? e->note.p : "");
    ngot++;
}

static int mode_of(const char* p) { struct stat st; return stat(p, &st) == 0 ? (int)(st.st_mode & 07777) : -1; }

static void test_writes(void) {
    char d[] = "/tmp/barb-test-XXXXXX";
    CHECK(mkdtemp(d) != 0);
    CHECK(chdir(d) == 0);
    str_t x = str_z("x");
    umask(022);
    ops_write(1, str_z("sub/new.txt"), x);
    CHECK_INT(got.status, FS_OK);
    CHECK_INT(mode_of("sub/new.txt"), 0644);
    CHECK(chmod("sub/new.txt", 0751) == 0 && symlink("sub/new.txt", "link") == 0);
    ops_write(2, str_z("link"), str_z("through"));      // the link stays, and the mode
    struct stat st;
    CHECK(lstat("link", &st) == 0 && S_ISLNK(st.st_mode));
    CHECK(stat("sub/new.txt", &st) == 0 && st.st_size == 7);
    CHECK_INT(mode_of("sub/new.txt"), 0751);
    CHECK(mkfifo("pipe", 0600) == 0);                   // a pipe is not turned into a file
    ops_write(3, str_z("pipe"), x);
    CHECK_INT(got.status, FS_ERROR);
    CHECK(strstr(got_note, "not a regular file") != 0);
    CHECK(lstat("pipe", &st) == 0 && S_ISFIFO(st.st_mode));
    ops_write(4, str_z("sub"), x);                      // over a directory: it fails at the end...
    CHECK(got.status != FS_OK);
    CHECK_INT(ngot, 4);
    DIR* dir = opendir(".");                            // ...and leaves no temporary file (which was beside it)
    for (struct dirent* e; dir && (e = readdir(dir)) != 0;) CHECK(strstr(e->d_name, "barb-tmp") == 0);
    if (dir) closedir(dir);
    CHECK(unlink("sub/new.txt") == 0 && rmdir("sub") == 0 && unlink("link") == 0 && unlink("pipe") == 0);
    CHECK(chdir("/") == 0 && rmdir(d) == 0);
}

// With no room for another operation a timer goes off at once: one that never did would hang a retry.
static void test_too_many(void) {
    ngot = 0;
    for (int i = 0; i < 64; i++) ops_timer(100 + i, 100000);
    CHECK_INT(ngot, 0);
    ops_timer(7, 100000);
    CHECK_INT(ngot, 1);
    CHECK(got.kind == EV_TIMER && got.id == 7);
    ops_shutdown();
}

// A stopped background task's children get the grace period to clean up in, after its shell has gone.
static void test_stopped_task(void) {
    char d[] = "/tmp/barb-test-XXXXXX";
    CHECK(mkdtemp(d) != 0);
    CHECK(chdir(d) == 0);
    ngot = 0;
    ops_spawn(12, str_z("(trap 'sleep 0.3; touch tidied; exit' TERM; touch ready; while :; do sleep 0.05; done) & wait"),
              0, 1, str_z("log"));
    while (access("ready", F_OK) != 0) usleep(10000);
    ops_cancel(12);
    while (!ngot) {
        struct pollfd fds[8];
        int n = ops_nfds();
        ops_fill(fds);
        ops_wait(fds, (nfds_t)n, ops_timeout_ms());
        ops_service(fds);
    }
    CHECK(got.kind == EV_PROC && got.id == 12 && (got.flags & PROC_SIGNALED));
    CHECK(access("tidied", F_OK) == 0);
    unlink("tidied"); unlink("ready"); unlink("log");
    CHECK(chdir("/") == 0 && rmdir(d) == 0);
}

int main(void) {
    alarm(60);                          // a wait that never returns is a failure, not a hang
    test_nothing_ready();
    test_ready();
    test_odd_descriptors();
    ops_init(on_event, "", "");
    test_writes();
    test_too_many();
    test_stopped_task();
    return checks_report("test_wait");
}
