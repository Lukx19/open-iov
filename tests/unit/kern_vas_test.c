// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 Open-IOV contributors
//
// kern_vas_test.c - checks the kernel CeUtils VA-space records
// (kernel/gsp_rm_kern_vas.h): a full table, colliding keys, both orders of
// FREE and handle reuse. Runs in userspace; no GPU needed.
//
// Build (from the repository root):
//   cc -std=gnu11 -Wall -Wextra -Werror -I kernel -o kern_vas_test tests/unit/kern_vas_test.c
// Exit 0 when every check passes, 1 otherwise.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t u32;

#include "gsp_rm_kern_vas.h"

#define N GSP_RM_KERN_VAS_MAX

static int failures;
static int checks;

static void check(bool ok, const char *what) {
    checks++;
    if (!ok) {
        failures++;
        printf("FAIL: %s\n", what);
    }
}

struct table {
    struct gsp_rm_kern_vas rec[N];
    u32 seq;
};

static void reset(struct table *t) {
    memset(t, 0, sizeof(*t));
}

static enum gsp_rm_kern_vas_rc note(struct table *t, u32 client, u32 vas) {
    return gsp_rm_kern_vas_tab_note(t->rec, N, &t->seq, client, vas);
}

static u32 lookup(const struct table *t, u32 client) {
    return gsp_rm_kern_vas_tab_lookup(t->rec, N, client);
}

static bool foreign(const struct table *t, u32 client, u32 key) {
    return gsp_rm_kern_vas_tab_foreign(t->rec, N, client, key);
}

static void retire(struct table *t, u32 client) {
    gsp_rm_kern_vas_tab_retire(t->rec, N, client);
}

static u32 used(const struct table *t) {
    u32 i, n = 0;

    for (i = 0; i < N; i++)
        n += t->rec[i].h_client != 0;
    return n;
}

// Guest client handles as R570 hands them out; consecutive values with a
// stride of 0x10 so that no two of them collide through 0xb and 0xc.
static u32 client(u32 i) {
    return 0xc1e00000u + i * 0x10u;
}

static void test_full_table(void) {
    struct table t;
    u32 i;

    reset(&t);
    for (i = 0; i < N; i++)
        check(note(&t, client(i), 0xcu) == GSP_RM_KERN_VAS_OK, "32 clients are recorded");
    check(used(&t) == N, "32 records in use");
    check(note(&t, client(N), 0xcu) == GSP_RM_KERN_VAS_FULL, "the 33rd client is refused");
    check(lookup(&t, client(N)) == 0, "the 33rd client has no record");
    check(!foreign(&t, client(0), client(N) ^ 0xcu), "a refused client owns no key");
    for (i = 0; i < N; i++)
        check(lookup(&t, client(i)) == 0xcu, "the first 32 keep their record");
    check(note(&t, client(5), 0xcu) == GSP_RM_KERN_VAS_OK,
          "a recorded client registers again in a full table");
    check(used(&t) == N, "registering again takes no record");
    retire(&t, client(7));
    check(note(&t, client(N), 0xcu) == GSP_RM_KERN_VAS_OK,
          "the 33rd client is recorded after a FREE");
    check(lookup(&t, client(N)) == 0xcu, "lookup finds the 33rd client");
}

// (h ^ 0xb) == (h' ^ 0xc) for h' = h ^ 7.
static void test_collision(void) {
    struct table t;
    u32 a = 0xc1e00013u, b = a ^ 7u;

    reset(&t);
    check(note(&t, a, 0xbu) == GSP_RM_KERN_VAS_OK, "client A registers 0xb");
    check(note(&t, b, 0xcu) == GSP_RM_KERN_VAS_COLLISION, "client B's 0xc has A's key: refused");
    check(lookup(&t, b) == 0, "B has no record");
    check(lookup(&t, a) == 0xbu, "A keeps its record");
    check(foreign(&t, b, a ^ 0xbu), "the key is foreign to B");
    check(!foreign(&t, a, a ^ 0xbu), "the key is A's own");
    check(used(&t) == 1, "the refusal takes no record");
    // The other orientation: B first.
    reset(&t);
    check(note(&t, b, 0xcu) == GSP_RM_KERN_VAS_OK, "client B registers 0xc first");
    check(note(&t, a, 0xbu) == GSP_RM_KERN_VAS_COLLISION, "then A's 0xb is refused");
    check(lookup(&t, a) == 0 && lookup(&t, b) == 0xcu, "B keeps the key");
    // R570: PMA (A) registers 0xc; kmemmgr (B) probes its 0xb key, which
    // is A's key, and must skip it. Its own 0xc key is free.
    reset(&t);
    check(note(&t, a, 0xcu) == GSP_RM_KERN_VAS_OK, "A registers 0xc");
    check(foreign(&t, b, b ^ 0xbu), "B's probe of 0xb finds A's key");
    check(!foreign(&t, b, b ^ 0xcu), "B's own 0xc key is free");
    check(note(&t, b, 0xcu) == GSP_RM_KERN_VAS_OK, "B registers its 0xc");
    check(lookup(&t, b) == 0xcu && lookup(&t, a) == 0xcu, "both keep their own record");
}

// Both FREE orders of a pair whose keys collide.
static void test_free_orders(void) {
    struct table t;
    u32 a = 0xc1d00021u, b = a ^ 7u;

    reset(&t);
    check(note(&t, a, 0xbu) == GSP_RM_KERN_VAS_OK, "A registered");
    check(note(&t, b, 0xcu) == GSP_RM_KERN_VAS_COLLISION, "B refused");
    retire(&t, b);
    check(lookup(&t, a) == 0xbu, "FREE of the refused client B keeps A");
    check(foreign(&t, b, a ^ 0xbu), "A's key stays foreign to B after B's FREE");
    retire(&t, a);
    check(used(&t) == 0, "B then A: the table is empty");
    check(!foreign(&t, b, a ^ 0xbu), "the key is free after both FREEs");

    reset(&t);
    check(note(&t, a, 0xbu) == GSP_RM_KERN_VAS_OK, "A registered again");
    check(note(&t, b, 0xcu) == GSP_RM_KERN_VAS_COLLISION, "B refused again");
    retire(&t, a);
    check(!foreign(&t, b, a ^ 0xbu), "A then B: A's FREE releases the key");
    check(note(&t, b, 0xcu) == GSP_RM_KERN_VAS_OK, "B registers after A's FREE");
    check(lookup(&t, b) == 0xcu, "B owns the key now");
    retire(&t, b);
    check(used(&t) == 0, "A then B: the table is empty");
}

// A freed client handle that the guest hands out again.
static void test_handle_reuse(void) {
    struct table t;
    u32 h = 0xc1e00040u;

    reset(&t);
    check(note(&t, h, 0xbu) == GSP_RM_KERN_VAS_OK, "first life registers 0xb");
    check(note(&t, h, 0xbu) == GSP_RM_KERN_VAS_OK, "registering the same VAS again");
    check(used(&t) == 1, "takes the same record");
    retire(&t, h);
    check(lookup(&t, h) == 0, "FREE drops the record");
    check(note(&t, h, 0xcu) == GSP_RM_KERN_VAS_OK, "second life registers 0xc");
    check(lookup(&t, h) == 0xcu, "lookup sees only the second life");
    check(used(&t) == 1, "one record for the second life");
    // A client with both handles: the newest registration wins a lookup.
    check(note(&t, h, 0xbu) == GSP_RM_KERN_VAS_OK, "the same client adds 0xb");
    check(lookup(&t, h) == 0xbu, "the newest handle wins");
    check(note(&t, h, 0xcu) == GSP_RM_KERN_VAS_OK, "and 0xc again");
    check(lookup(&t, h) == 0xcu, "the newest handle wins again");
    retire(&t, h);
    check(used(&t) == 0, "FREE drops both records");
}

int main(void) {
    test_full_table();
    test_collision();
    test_free_orders();
    test_handle_reuse();
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
