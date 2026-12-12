#define _POSIX_C_SOURCE 200809L
#include <sodium.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

enum { PAGE=4096, RUN=256, REPEATS=400 };
struct tag { unsigned char nonce[24], mac[16]; };
static unsigned char plain[RUN][PAGE], sealed[RUN][PAGE], key[32];
static struct tag tags[RUN];

// Keep key setup, nonce generation and filesystem I/O outside the AEAD timing.
static uint64_t now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec*1000000000+t.tv_nsec;
}

int main(void)
{
    if (sodium_init()<0) return 1;
    printf("libsodium %s, %zu-bit, microseconds per 4 KiB block\n", sodium_version_string(), sizeof(void *)*8);
    randombytes_buf(key, sizeof(key));
    randombytes_buf(plain, sizeof(plain));
    double divisor=(double)RUN*REPEATS*1000;
    for (int trial=0; trial<3; trial++)
    {
        uint64_t start=now();
        for (int r=0; r<REPEATS; r++)
            for (int i=0; i<RUN; i++) randombytes_buf(tags[i].nonce, sizeof(tags[i].nonce));
        double individual=(now()-start)/divisor;
        start=now();
        for (int r=0; r<REPEATS; r++) randombytes_buf(tags, sizeof(tags));
        double batch=(now()-start)/divisor;
        start=now();
        for (int r=0; r<REPEATS; r++)
            for (int i=0; i<RUN; i++)
            {
                uint64_t ad[2]={0,i};
                sodium_increment(tags[i].nonce, sizeof(tags[i].nonce));
                crypto_aead_xchacha20poly1305_ietf_encrypt_detached(sealed[i], tags[i].mac, NULL, plain[i], PAGE,
                    (const unsigned char *)ad, sizeof(ad), NULL, tags[i].nonce, key);
            }
        printf("encrypt+tag %.3f, per-block RNG %.3f, batched RNG %.3f\n",
               (now()-start)/divisor, individual, batch);
    }
    return 0;
}
