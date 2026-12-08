/*
 * EagleOS v0.9.0-9.3 dynamic pthread + futex + TLS verification app.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define NUM_WORKERS 4
#define ITERS_PER_WORKER 2000

static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int g_counter = 0;
static int g_ready = 0;
static int g_go = 0;
static __thread int tls_slot = 0;

static void *worker_fn(void *arg)
{
    int id = (int)(intptr_t)arg;
    tls_slot = 100 + id;

    pthread_mutex_lock(&g_mtx);
    g_ready++;
    pthread_cond_broadcast(&g_cv);
    while (!g_go) {
        pthread_cond_wait(&g_cv, &g_mtx);
    }
    pthread_mutex_unlock(&g_mtx);

    for (int i = 0; i < ITERS_PER_WORKER; i++) {
        pthread_mutex_lock(&g_mtx);
        g_counter++;
        pthread_mutex_unlock(&g_mtx);
    }

    if (tls_slot != 100 + id) {
        return (void *)(intptr_t)-1;
    }
    return (void *)(intptr_t)(id * 10 + 7);
}

int main(void)
{
    printf("=== EagleOS pthreads + Futex + Per-Thread TLS Verification ===\n");
    tls_slot = 999;

    pthread_t th[NUM_WORKERS];
    for (int i = 0; i < NUM_WORKERS; i++) {
        int rc = pthread_create(&th[i], NULL, worker_fn, (void *)(intptr_t)(i + 1));
        if (rc != 0) {
            fprintf(stderr, "FAIL: pthread_create(%d) -> %d\n", i, rc);
            return 1;
        }
    }

    pthread_mutex_lock(&g_mtx);
    while (g_ready < NUM_WORKERS) {
        pthread_cond_wait(&g_cv, &g_mtx);
    }
    g_go = 1;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mtx);

    for (int i = 0; i < NUM_WORKERS; i++) {
        void *ret = NULL;
        int rc = pthread_join(th[i], &ret);
        int val = (int)(intptr_t)ret;
        if (rc != 0 || val != (i + 1) * 10 + 7) {
            fprintf(stderr, "FAIL: pthread_join(%d) rc=%d ret=%d\n", i, rc, val);
            return 1;
        }
    }

    int expected = NUM_WORKERS * ITERS_PER_WORKER;
    printf("mutex counter = %d (expected %d), main tls_slot = %d\n", g_counter, expected, tls_slot);
    if (g_counter != expected || tls_slot != 999) {
        fprintf(stderr, "FAIL: counter or TLS mismatch!\n");
        return 1;
    }

    printf("=== pthreads + Futex verification PASSED! ===\n");
    return 0;
}
