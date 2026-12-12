// Bounded CDSChecker model of the SAME announce/E/scan/count protocol.
// Build with CDSChecker's include/ and libmodel; not the system atomics.
#include <stdatomic.h>
#include <threads.h>
#include "model-assert.h"

static atomic_int E, announce, active, issued[3], done[3], applied, omega;
static int tag, closed, applied_at_close;
static void io(void* unused) {
    (void)unused;
    if (!atomic_load_explicit(&active,memory_order_relaxed))
        atomic_store_explicit(&active,1,memory_order_seq_cst);
    int e0=atomic_load_explicit(&E,memory_order_seq_cst);
    atomic_store_explicit(&announce,e0,memory_order_seq_cst);
    tag=atomic_load_explicit(&E,memory_order_seq_cst);
    MODEL_ASSERT(tag>atomic_load_explicit(&omega,memory_order_seq_cst)); // I2
#ifdef COMPLETE_BEFORE_SEAL
    atomic_store_explicit(&applied,1,memory_order_relaxed);
    atomic_fetch_add_explicit(&done[tag],1,memory_order_seq_cst);
#endif
    atomic_store_explicit(&issued[tag],1,memory_order_relaxed);
    atomic_store_explicit(&announce,0,memory_order_release);
#ifndef COMPLETE_BEFORE_SEAL
    atomic_store_explicit(&applied,1,memory_order_relaxed);
    atomic_fetch_add_explicit(&done[tag],1,memory_order_seq_cst);
#endif
}
static void steward(void* unused) {
    (void)unused;
    int et=atomic_load_explicit(&E,memory_order_seq_cst)+1;
#ifdef STRICTORDER_NEGATIVE_CONTROL
    atomic_store_explicit(&E,et,memory_order_release); // negative-control
#else
    atomic_store_explicit(&E,et,memory_order_seq_cst);
    atomic_thread_fence(memory_order_seq_cst);
#endif
    int first=et;
    if (atomic_load_explicit(&active,memory_order_seq_cst)) {
        int a=atomic_load_explicit(&announce,memory_order_seq_cst);
        if (a && a<first) first=a;
        for (int e=1;e<first;++e)
            if (atomic_load_explicit(&done[e],memory_order_seq_cst)!=
                atomic_load_explicit(&issued[e],memory_order_relaxed)) { first=e; break; }
    }
    atomic_store_explicit(&omega,first-1,memory_order_seq_cst);
    closed=first-1;
    applied_at_close=atomic_load_explicit(&applied,memory_order_acquire);
}
int user_main(int argc,char** argv) {
    (void)argc; (void)argv; thrd_t a,b;
    atomic_init(&E,1); atomic_init(&announce,0);
#ifdef ACTIVE_ALREADY_SET
    atomic_init(&active,1);
#else
    atomic_init(&active,0);
#endif
    atomic_init(&applied,0); atomic_init(&omega,0);
    for (int i=0;i<3;++i) { atomic_init(&issued[i],0); atomic_init(&done[i],0); }
    thrd_create(&a,io,0); thrd_create(&b,steward,0);
    thrd_join(a); thrd_join(b);
    MODEL_ASSERT(closed<tag || applied_at_close); // I1
    return 0;
}
