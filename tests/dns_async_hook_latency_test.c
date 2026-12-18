#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#include "../windivert_relay_dns_async.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
typedef CRITICAL_SECTION test_lock_t;
typedef HANDLE test_thread_t;
static void test_lock_init(test_lock_t *p) { InitializeCriticalSection(p); }
static void test_lock_enter(test_lock_t *p) { EnterCriticalSection(p); }
static void test_lock_leave(test_lock_t *p) { LeaveCriticalSection(p); }
static void test_lock_destroy(test_lock_t *p) { DeleteCriticalSection(p); }
static void test_sleep_ms(unsigned ms) { Sleep(ms); }
static uint64_t test_now_us(void)
{
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return (uint64_t)((double)c.QuadPart * 1000000.0 / (double)f.QuadPart);
}
#else
#include <pthread.h>
#include <time.h>
typedef pthread_mutex_t test_lock_t;
typedef pthread_t test_thread_t;
static void test_lock_init(test_lock_t *p) { (void)pthread_mutex_init(p, NULL); }
static void test_lock_enter(test_lock_t *p) { (void)pthread_mutex_lock(p); }
static void test_lock_leave(test_lock_t *p) { (void)pthread_mutex_unlock(p); }
static void test_lock_destroy(test_lock_t *p) { (void)pthread_mutex_destroy(p); }
static void test_sleep_ms(unsigned ms)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    (void)nanosleep(&ts, NULL);
}
static uint64_t test_now_us(void)
{
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}
#endif

#define SAMPLE_COUNT 32u
#define DNS_EVERY_N 4u
#define RESOLVE_DELAY_MS 15u

typedef struct {
    RLY_DNS_ASYNC_QUEUE Queue;
    test_lock_t Lock;
    int Stop;
    uint32_t Processed;
} TEST_WORKER;

#ifdef _WIN32
static DWORD WINAPI test_worker_main(LPVOID opaque)
#else
static void *test_worker_main(void *opaque)
#endif
{
    TEST_WORKER *worker = (TEST_WORKER *)opaque;
    for (;;) {
        RLY_DNS_ASYNC_QUERY query;
        int have_query, stop;
        test_lock_enter(&worker->Lock);
        have_query = RlyDnsAsyncQueuePop(&worker->Queue, &query);
        stop = worker->Stop;
        test_lock_leave(&worker->Lock);
        if (!have_query) {
            if (stop) break;
            test_sleep_ms(1);
            continue;
        }
        test_sleep_ms(RESOLVE_DELAY_MS);
        test_lock_enter(&worker->Lock);
        RlyDnsAsyncQueueComplete(&worker->Queue, query.Domain);
        ++worker->Processed;
        test_lock_leave(&worker->Lock);
    }
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

#ifdef _WIN32
static int test_start_worker(TEST_WORKER *worker, test_thread_t *thread)
{
    *thread = CreateThread(NULL, 0, test_worker_main, worker, 0, NULL);
    return *thread != NULL;
}
static void test_join_worker(test_thread_t thread)
{
    (void)WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
}
#else
static int test_start_worker(TEST_WORKER *worker, test_thread_t *thread)
{
    return pthread_create(thread, NULL, test_worker_main, worker) == 0;
}
static void test_join_worker(test_thread_t thread) { (void)pthread_join(thread, NULL); }
#endif

static int compare_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static uint64_t percentile_99(uint64_t *samples, size_t count)
{
    size_t index;
    qsort(samples, count, sizeof(samples[0]), compare_u64);
    index = (count * 99u + 99u) / 100u;
    if (index == 0) index = 1;
    return samples[index - 1u];
}

static int test_queue_contract(void)
{
    RLY_DNS_ASYNC_QUEUE queue;
    RLY_DNS_ASYNC_QUERY item;
    uint32_t i;
    char domain[RLY_DNS_ASYNC_DOMAIN_MAX];
    memset(&queue, 0, sizeof(queue));
    if (RlyDnsAsyncQueueSubmit(&queue, "Game.Example", 100u) != RLY_DNS_ASYNC_ENQUEUED) return 0;
    if (RlyDnsAsyncQueueSubmit(&queue, "game.example", 101u) != RLY_DNS_ASYNC_COALESCED) return 0;
    if (!RlyDnsAsyncQueuePop(&queue, &item)) return 0;
    if (RlyDnsAsyncQueueSubmit(&queue, "GAME.EXAMPLE", 102u) != RLY_DNS_ASYNC_COALESCED) return 0;
    RlyDnsAsyncQueueComplete(&queue, item.Domain);
    if (RlyDnsAsyncQueueSubmit(&queue, "game.example", 103u) != RLY_DNS_ASYNC_ENQUEUED) return 0;
    RlyDnsAsyncQueueDiscardPending(&queue);
    if (queue.ShutdownDropped != 1u || queue.Count != 0u) return 0;

    memset(&queue, 0, sizeof(queue));
    for (i = 0; i < RLY_DNS_ASYNC_QUEUE_CAPACITY; ++i) {
        (void)snprintf(domain, sizeof(domain), "d%u.example", i);
        if (RlyDnsAsyncQueueSubmit(&queue, domain, i) != RLY_DNS_ASYNC_ENQUEUED) return 0;
    }
    if (RlyDnsAsyncQueueSubmit(&queue, "overflow.example", 999u) != RLY_DNS_ASYNC_REJECTED) return 0;
    if (queue.Rejected != 1u || queue.Count != RLY_DNS_ASYNC_QUEUE_CAPACITY) return 0;
    item.EnqueuedAtMs = 100u;
    if (!RlyDnsAsyncQueryExpired(&item, 5101u)) return 0;
    if (RlyDnsAsyncQueryExpired(&item, 5100u)) return 0;
    return 1;
}

static int test_hook_latency(void)
{
    uint64_t before[SAMPLE_COUNT], after[SAMPLE_COUNT];
    TEST_WORKER worker;
    test_thread_t thread;
    uint32_t i;
    uint64_t t0, before_p99, after_p99;
    memset(&worker, 0, sizeof(worker));
    test_lock_init(&worker.Lock);

    /* Baseline: a slow resolver runs inline in the packet-processing hook. */
    for (i = 0; i < SAMPLE_COUNT; ++i) {
        t0 = test_now_us();
        if ((i % DNS_EVERY_N) == 0) test_sleep_ms(RESOLVE_DELAY_MS);
        before[i] = test_now_us() - t0;
    }

    if (!test_start_worker(&worker, &thread)) {
        test_lock_destroy(&worker.Lock);
        return 0;
    }

    /* New path: DNS hook only enqueues; non-DNS hooks remain immediate. */
    for (i = 0; i < SAMPLE_COUNT; ++i) {
        t0 = test_now_us();
        if ((i % DNS_EVERY_N) == 0) {
            char domain[RLY_DNS_ASYNC_DOMAIN_MAX];
            int result;
            (void)snprintf(domain, sizeof(domain), "query-%u.example", i);
            test_lock_enter(&worker.Lock);
            result = RlyDnsAsyncQueueSubmit(&worker.Queue, domain, test_now_us() / 1000ULL);
            test_lock_leave(&worker.Lock);
            if (result != RLY_DNS_ASYNC_ENQUEUED) {
                test_lock_enter(&worker.Lock);
                worker.Stop = 1;
                test_lock_leave(&worker.Lock);
                test_join_worker(thread);
                test_lock_destroy(&worker.Lock);
                return 0;
            }
        }
        after[i] = test_now_us() - t0;
    }

    test_lock_enter(&worker.Lock);
    worker.Stop = 1;
    test_lock_leave(&worker.Lock);
    test_join_worker(thread);

    before_p99 = percentile_99(before, SAMPLE_COUNT);
    after_p99 = percentile_99(after, SAMPLE_COUNT);
    printf("DNS async hook latency (synthetic): before_p99=%llu us after_p99=%llu us worker_resolves=%u\n",
           (unsigned long long)before_p99, (unsigned long long)after_p99,
           worker.Processed);
    test_lock_destroy(&worker.Lock);
    return worker.Processed == (SAMPLE_COUNT / DNS_EVERY_N) &&
           before_p99 >= (uint64_t)RESOLVE_DELAY_MS * 1000ULL &&
           after_p99 < before_p99 / 5ULL && after_p99 < 5000ULL;
}

int main(void)
{
    if (!test_queue_contract()) {
        fprintf(stderr, "DNS async bounded queue contract: FAIL\n");
        return 1;
    }
    if (!test_hook_latency()) {
        fprintf(stderr, "DNS async hook latency: FAIL\n");
        return 1;
    }
    puts("DNS async queue and latency tests: PASS");
    return 0;
}
