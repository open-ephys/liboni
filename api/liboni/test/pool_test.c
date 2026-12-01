// Tests the pool that read buffers are taken from, by reading frames from the
// test driver. Includes oni.c to inspect the pool.
//
// The test driver must be loadable: on Windows, libonidriver_test.dll in the
// same directory as this program, which building the solution does, and on
// Linux, libonidriver_test.so on the library search path, e.g.
// LD_LIBRARY_PATH=../drivers/test ./pool-test

#include <stdio.h>

#include "../oni.c" // Access the read buffer pool

#ifndef _WIN32
#include <pthread.h>
#include <sched.h>
#include <time.h>
#endif

static int failures = 0;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            printf("  FAIL line %d: ", __LINE__);                              \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static int64_t load64(volatile int64_t *value)
{
#ifdef _WIN32
    return InterlockedCompareExchange64((volatile LONG64 *)value, 0, 0);
#else
    return __atomic_load_n(value, __ATOMIC_ACQUIRE);
#endif
}

static void store64(volatile int64_t *value, int64_t new_value)
{
#ifdef _WIN32
    InterlockedExchange64((volatile LONG64 *)value, new_value);
#else
    __atomic_store_n(value, new_value, __ATOMIC_RELEASE);
#endif
}

static void yield(void)
{
#ifdef _WIN32
    YieldProcessor();
#else
    sched_yield();
#endif
}

static void sleep_ms(int ms)
{
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
#endif
}

static int spare_count(struct oni_rbuf_pool *pool)
{
    int n = 0;
    for (int i = 0; i < ONI_MAXSPARERBUFFERS; i++)
        n += pool->spares[i] != NULL;
    return n;
}

static struct oni_buf_impl *buffer_of(oni_frame_t *frame)
{
    return ((oni_frame_impl_t *)frame)->private.buffer;
}

static void set_running(oni_ctx ctx, oni_reg_val_t run)
{
    int rc = oni_set_opt(ctx, ONI_OPT_RUNNING, &run, sizeof(run));
    if (rc) { printf("Error setting ONI_OPT_RUNNING: %s\n", oni_error_str(rc)); exit(1); }
}

static void set_block_read_size(oni_ctx ctx, oni_size_t size)
{
    int rc = oni_set_opt(ctx, ONI_OPT_BLOCKREADSIZE, &size, sizeof(size));
    if (rc) { printf("Error setting ONI_OPT_BLOCKREADSIZE: %s\n", oni_error_str(rc)); exit(1); }
}

static oni_ctx open_ctx(oni_size_t block_read_size)
{
    oni_ctx ctx = oni_create_ctx("test");
    if (!ctx) { printf("Error creating a context with the test driver\n"); exit(1); }

    int rc = oni_init_ctx(ctx, 0);
    if (rc) { printf("Error initializing the context: %s\n", oni_error_str(rc)); exit(1); }

    set_block_read_size(ctx, block_read_size);
    set_running(ctx, 1);
    return ctx;
}

// Reads a frame and checks that frame times continue from the last one, which
// they do only if the bytes carried over between buffers are intact. NB: A
// last time of -1 accepts any time.
static oni_frame_t *read_checked(oni_ctx ctx, oni_fifo_time_t *last_time)
{
    oni_frame_t *frame = NULL;
    int rc = oni_read_frame(ctx, &frame);
    if (rc < 0) { printf("Error reading a frame: %s\n", oni_error_str(rc)); exit(1); }

    CHECK(*last_time == (oni_fifo_time_t)-1 || frame->time == *last_time + 1,
          "frame time %llu after %llu", (unsigned long long)frame->time, (unsigned long long)*last_time);
    *last_time = frame->time;
    return frame;
}

// Adds buf to the n buffers in seen if it is not there yet, and returns the
// new count
static int add_distinct(struct oni_buf_impl **seen, int n, struct oni_buf_impl *buf)
{
    for (int i = 0; i < n; i++)
        if (seen[i] == buf) return n;
    seen[n] = buf;
    return n + 1;
}

// Two buffers alternate when every frame is released before the next refill
static void steady_state(void)
{
    printf("steady_state\n");
    oni_ctx ctx = open_ctx(4096);
    oni_fifo_time_t last = (oni_fifo_time_t)-1;

    struct oni_buf_impl *seen[64];
    int n = 0;
    for (int i = 0; i < 200000; i++) {
        oni_frame_t *frame = read_checked(ctx, &last);
        if (n < 64) n = add_distinct(seen, n, buffer_of(frame));
        oni_destroy_frame(frame);
    }

    CHECK(n == 2, "%d buffers used, expected 2", n);
    CHECK(spare_count(ctx->rbuf_pool) == 1, "%d spares, expected 1", spare_count(ctx->rbuf_pool));
    oni_destroy_ctx(ctx);
}

// After a backlog, the pool keeps its maximum number of spares, and reading
// uses them rather than allocating
static void backlog_then_reuse(void)
{
    printf("backlog_then_reuse\n");
    oni_ctx ctx = open_ctx(4096);
    oni_fifo_time_t last = (oni_fifo_time_t)-1;

    enum { HELD = 20000 };
    oni_frame_t **held = malloc(HELD * sizeof(oni_frame_t *));
    for (int i = 0; i < HELD; i++)
        held[i] = read_checked(ctx, &last);

    struct oni_buf_impl *seen[HELD];
    int n = 0;
    for (int i = 0; i < HELD; i++)
        n = add_distinct(seen, n, buffer_of(held[i]));
    CHECK(n > ONI_MAXSPARERBUFFERS + 1, "backlog spans only %d buffers", n);

    for (int i = 0; i < HELD; i++)
        oni_destroy_frame(held[i]);
    free(held);

    CHECK(spare_count(ctx->rbuf_pool) == ONI_MAXSPARERBUFFERS,
          "%d spares after the backlog, expected %d", spare_count(ctx->rbuf_pool), ONI_MAXSPARERBUFFERS);

    struct oni_buf_impl *known[ONI_MAXSPARERBUFFERS + 1];
    int k = 0;
    for (int i = 0; i < ONI_MAXSPARERBUFFERS; i++)
        if (ctx->rbuf_pool->spares[i] != NULL)
            known[k++] = ctx->rbuf_pool->spares[i];
    known[k++] = ctx->shared_rbuf;

    int allocated = 0;
    for (int i = 0; i < 100000; i++) {
        oni_frame_t *frame = read_checked(ctx, &last);
        allocated += add_distinct(known, k, buffer_of(frame)) != k;
        oni_destroy_frame(frame);
    }

    CHECK(allocated == 0, "%d frames in buffers allocated after the backlog", allocated);
    oni_destroy_ctx(ctx);
}

static uint64_t checksum(oni_frame_t **frames, int count)
{
    uint64_t sum = 0;
    for (int i = 0; i < count; i++)
        for (oni_size_t j = 0; j < frames[i]->data_sz; j++)
            sum = sum * 31 + (uint8_t)frames[i]->data[j];
    return sum;
}

// Frames released after their context is destroyed still hold their data.
// NB: A memory checker (e.g. AddressSanitizer) also catches buffers freed with
// the context whose memory has not been reused yet.
static void frames_outlive_context(void)
{
    printf("frames_outlive_context\n");
    oni_ctx ctx = open_ctx(4096);
    oni_fifo_time_t last = (oni_fifo_time_t)-1;

    enum { HELD = 5000 };
    oni_frame_t **held = malloc(HELD * sizeof(oni_frame_t *));
    for (int i = 0; i < HELD; i++)
        held[i] = read_checked(ctx, &last);
    uint64_t before = checksum(held, HELD);

    set_running(ctx, 0);
    oni_destroy_ctx(ctx);

    CHECK(checksum(held, HELD) == before, "frame data changed after the context was destroyed");

    for (int i = 0; i < HELD; i++)
        oni_destroy_frame(held[i]);
    free(held);
}

// Changing the block read size replaces the pool, and buffers of the old pool
// are freed as they are released
static void block_size_change(void)
{
    printf("block_size_change\n");
    oni_ctx ctx = open_ctx(4096);
    oni_fifo_time_t last = (oni_fifo_time_t)-1;

    enum { HELD = 3000 };
    oni_frame_t **held = malloc(HELD * sizeof(oni_frame_t *));
    for (int i = 0; i < HELD; i++)
        held[i] = read_checked(ctx, &last);

    struct oni_rbuf_pool *old_pool = ctx->rbuf_pool;
    size_t old_capacity = old_pool->capacity;

    set_running(ctx, 0);
    set_block_read_size(ctx, 8192);
    set_running(ctx, 1);

    // NB: Stopping flushes the partial frame, so times restart from the next
    // whole frame
    last = (oni_fifo_time_t)-1;
    for (int i = 0; i < 50000; i++)
        oni_destroy_frame(read_checked(ctx, &last));

    CHECK(ctx->rbuf_pool != old_pool, "the pool was not replaced");
    CHECK(ctx->rbuf_pool->capacity == old_capacity + 4096,
          "capacity %zu, expected %zu", ctx->rbuf_pool->capacity, old_capacity + 4096);

    for (int i = 0; i < HELD; i++)
        oni_destroy_frame(held[i]);
    free(held);
    oni_destroy_ctx(ctx);
}

// Frames are read on one thread and released on another, as bonsai-onix1 does
enum { QUEUE_LEN = 1 << 16 };
static oni_frame_t *queue[QUEUE_LEN];
static volatile int64_t head = 0;
static volatile int64_t tail = 0;
static volatile int64_t done = 0;

static void release_frames(void)
{
    for (;;) {
        int64_t t = load64(&tail);
        if (t == load64(&head)) {
            if (load64(&done) && t == load64(&head))
                return;
            yield();
            continue;
        }
        oni_destroy_frame(queue[t % QUEUE_LEN]);
        store64(&tail, t + 1);
    }
}

#ifdef _WIN32
static DWORD WINAPI release_thread(LPVOID arg) { (void)arg; release_frames(); return 0; }
#else
static void *release_thread(void *arg) { (void)arg; release_frames(); return NULL; }
#endif

static void two_threads(void)
{
    printf("two_threads\n");
    oni_ctx ctx = open_ctx(4096);
    oni_fifo_time_t last = (oni_fifo_time_t)-1;

#ifdef _WIN32
    HANDLE releaser = CreateThread(NULL, 0, release_thread, NULL, 0, NULL);
#else
    pthread_t releaser;
    pthread_create(&releaser, NULL, release_thread, NULL);
#endif

    for (int i = 0; i < 2000000; i++) {
        oni_frame_t *frame = read_checked(ctx, &last);
        int64_t h = load64(&head);
        while (h - load64(&tail) >= QUEUE_LEN - 1)
            yield();
        queue[h % QUEUE_LEN] = frame;
        store64(&head, h + 1);

        // NB: A pause now and then lets a backlog build up
        if (i % 250000 == 0)
            sleep_ms(5);
    }

    store64(&done, 1);
#ifdef _WIN32
    WaitForSingleObject(releaser, INFINITE);
    CloseHandle(releaser);
#else
    pthread_join(releaser, NULL);
#endif

    CHECK(spare_count(ctx->rbuf_pool) <= ONI_MAXSPARERBUFFERS, "%d spares", spare_count(ctx->rbuf_pool));
    oni_destroy_ctx(ctx);
}

int main(void)
{
    steady_state();
    backlog_then_reuse();
    frames_outlive_context();
    block_size_change();
    two_threads();

    if (failures)
        printf("%d checks failed\n", failures);
    else
        printf("All checks passed\n");

    return failures != 0;
}
