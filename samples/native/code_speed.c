// How fast translated integer, branch, call and floating-point code runs. The
// same source builds for Windows (cl /O2), so both times can be compared.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#define NOINLINE __declspec(noinline)
static double seconds(void) { LARGE_INTEGER t, f; QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f); return (double)t.QuadPart / (double)f.QuadPart; }
#else
#include <pthread.h>
#include <time.h>
#define NOINLINE __attribute__((noinline))
static double seconds(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }
#endif

static const char *const words[] = {"texture", "Material", "mesh_", "/Game/Maps/", "Landscape", "0001", "Weapon", "\n"};
static uint32_t seed;
static uint32_t random32(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }

// --- Byte oriented compression, like the containers of games -----------------
enum { kInput = 1 << 20 };
static uint8_t input[kInput], packed[kInput * 2], output[kInput + 64];

NOINLINE static size_t pack(const uint8_t *in, size_t size, uint8_t *out) {
    static uint32_t table[1 << 14];
    memset(table, 0, sizeof table);
    uint8_t *start = out;
    size_t at = 0, literal = 0;
    while (at + 8 < size) {
        uint32_t word;
        memcpy(&word, in + at, 4);
        const uint32_t slot = (word * 2654435761u) >> 18;
        const size_t before = table[slot];
        table[slot] = (uint32_t)at;
        if (before < at && at - before < 65536 && !memcmp(in + before, in + at, 4)) {
            size_t length = 4;
            while (at + length < size && length < 270 && in[before + length] == in[at + length]) ++length;
            size_t run = at - literal;
            *out++ = (uint8_t)((run < 15 ? run : 15) << 4 | (length - 4 < 15 ? length - 4 : 15));
            if (run >= 15) *out++ = (uint8_t)(run - 15);
            memcpy(out, in + literal, run);
            out += run;
            *out++ = (uint8_t)(at - before);
            *out++ = (uint8_t)((at - before) >> 8);
            if (length - 4 >= 15) *out++ = (uint8_t)(length - 4 - 15);
            at += length;
            literal = at;
        } else {
            ++at;
            if (at - literal == 200) { // short literal runs only
                *out++ = 0xf0; *out++ = 185;
                memcpy(out, in + literal, 200);
                out += 200;
                *out++ = 0; *out++ = 0; // no match
                literal = at;
            }
        }
    }
    const size_t run = size - literal;
    *out++ = (uint8_t)((run < 15 ? run : 15) << 4);
    if (run >= 15) *out++ = (uint8_t)(run - 15);
    memcpy(out, in + literal, run);
    out += run;
    *out++ = 0; *out++ = 0;
    return (size_t)(out - start);
}
NOINLINE static size_t unpack(const uint8_t *in, const uint8_t *end, uint8_t *out) {
    uint8_t *const start = out;
    while (in < end) {
        const unsigned token = *in++;
        size_t run = token >> 4, length = (token & 15) + 4;
        if (run == 15) run += *in++;
        for (size_t i = 0; i < run; i += 8) { uint64_t v; memcpy(&v, in + i, 8); memcpy(out + i, &v, 8); }
        in += run;
        out += run;
        const size_t distance = in[0] | (size_t)in[1] << 8;
        in += 2;
        if (!distance) continue;
        if (length == 19) length += *in++;
        const uint8_t *from = out - distance;
        if (distance >= 8) for (size_t i = 0; i < length; i += 8) { uint64_t v; memcpy(&v, from + i, 8); memcpy(out + i, &v, 8); }
        else for (size_t i = 0; i < length; ++i) out[i] = from[i];
        out += length;
    }
    return (size_t)(out - start);
}
static size_t packed_size;
static uint64_t test_pack(void) { return packed_size = pack(input, kInput, packed); }
static uint64_t test_unpack(void) { return unpack(packed, packed + packed_size, output) + output[12345]; }

// --- Names and tables ---------------------------------------------------------
typedef struct Entry { struct Entry *next; uint32_t hash, value; char name[24]; } Entry;
static Entry *buckets[4096], entries[20000];
NOINLINE static uint32_t hash_name(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; ++s) { char c = *s; if (c >= 'A' && c <= 'Z') c += 32; h = (h ^ (uint8_t)c) * 16777619u; }
    return h;
}
NOINLINE static int same_name(const char *a, const char *b) {
    for (;; ++a, ++b) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
        if (!x) return 1;
    }
}
NOINLINE static Entry *find_name(const char *name) {
    const uint32_t h = hash_name(name);
    for (Entry *e = buckets[h & 4095]; e; e = e->next) if (e->hash == h && same_name(e->name, name)) return e;
    return NULL;
}
static uint64_t test_names(void) {
    uint64_t sum = 0;
    for (int i = 0; i < 20000; ++i) { const Entry *e = find_name(entries[(i * 7919) % 20000].name); sum += e ? e->value : 1; }
    return sum;
}

// --- Sorting through a comparison function -------------------------------------
static uint32_t order[65536];
NOINLINE static int less(const uint32_t *a, const uint32_t *b) { return *a < *b; }
static int (*volatile comparison)(const uint32_t *, const uint32_t *) = less;
NOINLINE static void sort(uint32_t *a, int low, int high, int (*compare)(const uint32_t *, const uint32_t *)) {
    while (low < high) {
        uint32_t pivot = a[(low + high) / 2];
        int i = low, j = high;
        while (i <= j) {
            while (compare(&a[i], &pivot)) ++i;
            while (compare(&pivot, &a[j])) --j;
            if (i <= j) { const uint32_t t = a[i]; a[i++] = a[j]; a[j--] = t; }
        }
        if (j - low < high - i) { sort(a, low, j, compare); low = i; } else { sort(a, i, high, compare); high = j; }
    }
}
static uint64_t test_sort(void) {
    seed = 99;
    for (int i = 0; i < 65536; ++i) order[i] = random32();
    sort(order, 0, 65535, comparison);
    return order[1000];
}

// --- Objects with small functions, a tree and reference counts -------------------
typedef struct Node { struct Node *child[2]; uint64_t key; int references; uint64_t (*visit)(struct Node *, uint64_t); } Node;
static Node nodes[4096];
static int node_count;
NOINLINE static Node *retain(Node *n) { if (n) ++n->references; return n; }
NOINLINE static void release(Node *n) { if (n && !--n->references) n->key = 0; }
NOINLINE static uint64_t visit_even(Node *n, uint64_t x) { return x * 31 + n->key; }
NOINLINE static uint64_t visit_odd(Node *n, uint64_t x) { return (x ^ n->key) + (x >> 7); }
static uint64_t test_objects(void) {
    uint64_t sum = 1;
    for (int i = 0; i < 20000; ++i) {
        const uint64_t key = (uint64_t)(uint32_t)(i * 2654435761u);
        Node *n = retain(&nodes[0]);
        while (n) {
            sum = n->visit(n, sum);
            Node *next = retain(n->child[key > n->key]);
            release(n);
            n = next;
        }
    }
    return sum;
}

// --- A matrix library in plain C -----------------------------------------------
typedef struct { float m[4][4]; } Matrix;
static Matrix matrices[256];
NOINLINE static void multiply(Matrix *out, const Matrix *a, const Matrix *b) {
    Matrix r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            float sum = 0;
#pragma clang loop vectorize(disable) unroll(disable)
            for (int k = 0; k < 4; ++k) sum += a->m[i][k] * b->m[k][j];
            r.m[i][j] = sum > 1000.0f ? sum * 0.001f : sum;
        }
    *out = r;
}
static uint64_t test_matrix(void) {
    Matrix r = matrices[0];
    for (int i = 0; i < 20000; ++i) multiply(&r, &r, &matrices[i & 255]);
    uint32_t bits;
    memcpy(&bits, &r.m[1][2], 4);
    return bits != 0;
}

// --- Bits and state machines ------------------------------------------------------
NOINLINE static uint64_t huffman(const uint8_t *in, size_t size) {
    uint64_t bits = 0, sum = 0;
    int available = 0;
    const uint8_t *end = in + size;
    while (in < end) {
        while (available <= 56 && in < end) { bits |= (uint64_t)*in++ << available; available += 8; }
        while (available >= 12) {
            const unsigned peek = bits & 4095;
            int length;
            if (peek & 1) length = 1 + (peek >> 1 & 3); else if (peek & 2) length = 5; else if (peek & 4) length = 7; else length = 12;
            sum = sum * 3 + (peek & ((1u << length) - 1));
            bits >>= length;
            available -= length;
        }
    }
    return sum;
}
static uint64_t test_bits(void) { return huffman(input, 300000); }

// --- Calls much deeper than any return predictor of a translator -------------------
NOINLINE static uint64_t descend(const Node *n, int depth, uint64_t x) {
    if (!depth || !n) return x;
    const uint64_t y = descend(n->child[x & 1], depth - 1, x * 5 + n->key);
    return n->visit((Node *)n, y) + (uint64_t)depth;
}
static Node chain[64];
static uint64_t test_deep(void) {
    uint64_t sum = 1;
    for (int i = 0; i < 20000; ++i) sum = descend(&chain[0], 10 + (i & 31), sum);
    return sum;
}

// --- The C library: formatted names, small allocations and locks ---------------------
#ifdef _WIN32
static SRWLOCK guard = SRWLOCK_INIT;
#define LOCK() AcquireSRWLockExclusive(&guard)
#define UNLOCK() ReleaseSRWLockExclusive(&guard)
#else
static pthread_mutex_t guard = PTHREAD_MUTEX_INITIALIZER;
#define LOCK() pthread_mutex_lock(&guard)
#define UNLOCK() pthread_mutex_unlock(&guard)
#endif
static uint64_t test_library(void) {
    static char *kept[64];
    uint64_t sum = 0;
    for (int i = 0; i < 10000; ++i) {
        char text[160];
        const int length = snprintf(text, sizeof text, "../../../Game/Saved/%s/library_%s-%d.%s", words[i & 3], words[i >> 2 & 3], i, "metallib");
        char *copy = malloc((size_t)length + 1);
        memcpy(copy, text, (size_t)length + 1);
        LOCK();
        free(kept[i & 63]);
        kept[i & 63] = copy;
        UNLOCK();
        sum += (uint64_t)(strrchr(copy, '/') - copy) + strlen(copy);
    }
    return sum;
}
static uint64_t test_locks(void) {
    static volatile uint64_t count;
    for (int i = 0; i < 100000; ++i) { LOCK(); ++count; UNLOCK(); }
    return 1;
}

static const struct { const char *name; uint64_t (*run)(void); } tests[] = {
    {"compress", test_pack}, {"decompress", test_unpack}, {"names", test_names}, {"sort", test_sort},
    {"objects", test_objects}, {"matrix", test_matrix}, {"bits", test_bits}, {"deep", test_deep}, {"library", test_library}, {"locks", test_locks}};

int main(int argc, char **argv) {
    const int rounds = argc > 1 ? atoi(argv[1]) : 20;
    seed = 12345;
    for (size_t at = 0; at < kInput;) {
        const char *w = words[random32() & 7];
        for (; *w && at < kInput; ++w) input[at++] = (uint8_t)*w;
        for (unsigned n = random32() & 7; n-- && at < kInput;) input[at++] = (uint8_t)(random32() >> 24);
    }
    for (int i = 0; i < 20000; ++i) {
        Entry *e = &entries[i];
        snprintf(e->name, sizeof e->name, "%s_%d", words[i & 3], i);
        e->hash = hash_name(e->name);
        e->value = (uint32_t)i;
        e->next = buckets[e->hash & 4095];
        buckets[e->hash & 4095] = e;
    }
    for (node_count = 0; node_count < 4096; ++node_count) {
        Node *n = &nodes[node_count];
        n->key = random32();
        n->references = 1;
        n->visit = n->key & 1 ? visit_odd : visit_even;
        for (Node **at = NULL, *p = node_count ? &nodes[0] : NULL; p; p = *at) {
            at = &p->child[n->key > p->key];
            if (!*at) { *at = n; break; }
        }
    }
    for (int i = 0; i < 64; ++i) {
        chain[i] = (Node){{&chain[(i * 7 + 1) & 63], &chain[(i * 5 + 3) & 63]}, random32(), 1, i & 1 ? visit_odd : visit_even};
    }
    for (int i = 0; i < 256; ++i)
        for (int j = 0; j < 16; ++j) matrices[i].m[j / 4][j % 4] = (float)(random32() & 1023) / 1024.0f;
    uint64_t check = 0;
    double total = 0;
    for (size_t t = 0; t < sizeof tests / sizeof tests[0]; ++t) {
        double best = 1e9;
        uint64_t value = 0;
        for (int i = 0; i < rounds; ++i) {
            const double begin = seconds();
            value = tests[t].run();
            const double time = seconds() - begin;
            if (time < best) best = time;
        }
        check = check * 1000003 + value;
        total += best;
        printf("%-10s %8.3f ms\n", tests[t].name, best * 1000);
    }
    if (memcmp(input, output, kInput)) { puts("decompression differs"); return 1; }
    printf("total %.3f ms, check %016llx\n", total * 1000, (unsigned long long)check);
    return 0;
}
