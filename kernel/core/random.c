/*
 * EagleOS v0.20.0 — Kernel Cryptographic PRNG (ChaCha20 + RDRAND/RDSEED/RDTSC)
 * Backs /dev/urandom, /dev/random, SYS_GETRANDOM (79), and mlibc getentropy().
 * Pure integer C11 (zero SSE/x87), SMP-safe spinlock, periodic forward-secure rekey.
 */
#include <eagleos/random.h>
#include <eagleos/rtc.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>
#include <eagleos/timer.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RANDOM_REKEY_BYTES 65536U

static spinlock_t rng_lock = SPINLOCK_INIT;
static uint32_t rng_key[8];
static uint32_t rng_nonce[2];
static uint64_t rng_counter = 0ULL;
static uint32_t rng_bytes_since_rekey = 0U;
static bool rng_has_rdrand = false;
static bool rng_has_rdseed = false;
static bool rng_ready = false;

static inline uint32_t rotl32(uint32_t v, uint32_t c)
{
    return (v << c) | (v >> (32U - c));
}

static inline uint64_t read_tsc(void)
{
#if defined(__x86_64__)
    uint32_t lo = 0U, hi = 0U;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
#else
    return 0x123456789ABCDEF0ULL;
#endif
}

static void probe_hw_rng(void)
{
#if defined(__x86_64__) && defined(EAGLEOS_KERNEL)
    uint32_t a = 0U, b = 0U, c = 0U, d = 0U;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1U), "c"(0U));
    rng_has_rdrand = ((c & (1U << 30)) != 0U);

    uint32_t max_leaf = 0U;
    __asm__ volatile ("cpuid" : "=a"(max_leaf), "=b"(b), "=c"(c), "=d"(d) : "a"(0U), "c"(0U));
    if (max_leaf >= 7U) {
        __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7U), "c"(0U));
        rng_has_rdseed = ((b & (1U << 18)) != 0U);
    }
#else
    rng_has_rdrand = false;
    rng_has_rdseed = false;
#endif
}

static bool hw_random_u64(uint64_t *out)
{
#if defined(__x86_64__) && defined(EAGLEOS_KERNEL)
    if (rng_has_rdseed) {
        for (int tries = 0; tries < 16; tries++) {
            uint64_t val = 0ULL;
            unsigned char ok = 0U;
            __asm__ volatile ("rdseed %0; setc %1" : "=r"(val), "=qm"(ok) : : "cc");
            if (ok != 0U) { *out = val; return true; }
        }
    }
    if (rng_has_rdrand) {
        for (int tries = 0; tries < 16; tries++) {
            uint64_t val = 0ULL;
            unsigned char ok = 0U;
            __asm__ volatile ("rdrand %0; setc %1" : "=r"(val), "=qm"(ok) : : "cc");
            if (ok != 0U) { *out = val; return true; }
        }
    }
#else
    (void)out;
#endif
    return false;
}

static inline void chacha_qr(uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    *a += *b; *d ^= *a; *d = rotl32(*d, 16U);
    *c += *d; *b ^= *c; *b = rotl32(*b, 12U);
    *a += *b; *d ^= *a; *d = rotl32(*d, 8U);
    *c += *d; *b ^= *c; *b = rotl32(*b, 7U);
}

static void chacha20_block(uint32_t out[16], const uint32_t key[8],
                           uint64_t counter, const uint32_t nonce[2])
{
    uint32_t st[16];
    st[0]  = 0x61707865U;
    st[1]  = 0x3320646EU;
    st[2]  = 0x79622D32U;
    st[3]  = 0x6B206574U;
    for (int i = 0; i < 8; i++) { st[4 + i] = key[i]; }
    st[12] = (uint32_t)(counter & 0xFFFFFFFFULL);
    st[13] = (uint32_t)(counter >> 32);
    st[14] = nonce[0];
    st[15] = nonce[1];

    uint32_t x[16];
    for (int i = 0; i < 16; i++) { x[i] = st[i]; }

    for (int r = 0; r < 10; r++) {
        chacha_qr(&x[0], &x[4], &x[8],  &x[12]);
        chacha_qr(&x[1], &x[5], &x[9],  &x[13]);
        chacha_qr(&x[2], &x[6], &x[10], &x[14]);
        chacha_qr(&x[3], &x[7], &x[11], &x[15]);
        chacha_qr(&x[0], &x[5], &x[10], &x[15]);
        chacha_qr(&x[1], &x[6], &x[11], &x[12]);
        chacha_qr(&x[2], &x[7], &x[8],  &x[13]);
        chacha_qr(&x[3], &x[4], &x[9],  &x[14]);
    }

    for (int i = 0; i < 16; i++) { out[i] = x[i] + st[i]; }
}

static void rekey_locked(void)
{
    uint32_t blk[16];
    chacha20_block(blk, rng_key, rng_counter++, rng_nonce);

    for (int i = 0; i < 4; i++) {
        uint64_t hw = 0ULL;
        if (!hw_random_u64(&hw)) {
            uint64_t t1 = read_tsc();
            uint64_t tk = timer_get_ticks();
            hw = t1 ^ (tk * 0x9E3779B97F4A7C15ULL) ^ ((uint64_t)(uint32_t)i << 32);
        }
        blk[i * 2]     ^= (uint32_t)(hw & 0xFFFFFFFFULL);
        blk[i * 2 + 1] ^= (uint32_t)(hw >> 32);
    }

    for (int i = 0; i < 8; i++) { rng_key[i] = blk[i]; }
    rng_nonce[0] ^= blk[8];
    rng_nonce[1] ^= blk[9];
    rng_bytes_since_rekey = 0U;
}

void random_init(void)
{
    spinlock_init(&rng_lock);
    probe_hw_rng();

    uint64_t flags = spinlock_irq_save(&rng_lock);
    int64_t sec = 0, nsec = 0;
    rtc_get_realtime(&sec, &nsec);
    uint64_t tsc0 = read_tsc();
    uint64_t ticks = timer_get_ticks();

    rng_key[0] = (uint32_t)((uint64_t)sec & 0xFFFFFFFFULL) ^ 0xA5A5F00DU;
    rng_key[1] = (uint32_t)((uint64_t)sec >> 32) ^ (uint32_t)((uint64_t)nsec);
    rng_key[2] = (uint32_t)(tsc0 & 0xFFFFFFFFULL);
    rng_key[3] = (uint32_t)(tsc0 >> 32);
    rng_key[4] = (uint32_t)(ticks & 0xFFFFFFFFULL) ^ 0xCAFEBABEU;
    rng_key[5] = (uint32_t)(ticks >> 32) ^ 0x517CC1B7U;
    rng_key[6] = (uint32_t)((uintptr_t)&rng_key & 0xFFFFFFFFULL);
    rng_key[7] = (uint32_t)((uintptr_t)&rng_key >> 32) ^ 0x9E3779B9U;

    uint64_t tsc1 = read_tsc();
    rng_nonce[0] = (uint32_t)(tsc1 & 0xFFFFFFFFULL) ^ 0x13579BDFU;
    rng_nonce[1] = (uint32_t)(tsc1 >> 32) ^ 0x2468ACE0U;
    rng_counter  = 1ULL;

    rekey_locked();
    rekey_locked();
    rng_ready = true;
    spinlock_irq_restore(&rng_lock, flags);
}

bool random_is_initialized(void)
{
    return rng_ready;
}

bool random_has_hw_rdrand(void)
{
    return rng_has_rdrand || rng_has_rdseed;
}

void random_add_entropy(const void *data, size_t len)
{
    if (data == NULL || len == 0U) { return; }
    if (!rng_ready) { random_init(); }

    const uint8_t *p = (const uint8_t *)data;
    uint64_t flags = spinlock_irq_save(&rng_lock);
    for (size_t i = 0U; i < len; i++) {
        uint32_t shift = (uint32_t)((i & 3U) * 8U);
        rng_key[(i >> 2) & 7U] ^= ((uint32_t)p[i] << shift);
        if ((i & 31U) == 31U) {
            rekey_locked();
        }
    }
    rekey_locked();
    spinlock_irq_restore(&rng_lock, flags);
}

void random_bytes(void *out, size_t len)
{
    if (out == NULL || len == 0U) { return; }
    if (!rng_ready) { random_init(); }

    uint8_t *dst = (uint8_t *)out;
    size_t done = 0U;

    while (done < len) {
        uint32_t blk[16];
        uint64_t flags = spinlock_irq_save(&rng_lock);
        if (rng_bytes_since_rekey >= RANDOM_REKEY_BYTES) {
            rekey_locked();
        }
        chacha20_block(blk, rng_key, rng_counter++, rng_nonce);
        size_t chunk = len - done;
        if (chunk > sizeof(blk)) { chunk = sizeof(blk); }
        rng_bytes_since_rekey += (uint32_t)chunk;
        spinlock_irq_restore(&rng_lock, flags);

        memcpy(dst + done, blk, chunk);
        done += chunk;
    }
}
