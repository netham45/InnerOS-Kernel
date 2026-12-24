/* core_gpu_host_guest_tests.inc - GPU memory that is guest memory (docs/PS5_GPU_GUEST_MEMORY.md): BOOT's subscription and the pool, SET_LIMITS, SIZE_3D, guest-page storage and Venus blobs with
 * their release proofs, imports into virgl contexts, the record (lkl_host_gpu_guest_bytes) and the device teardown.  #included by tests/core_gpu_host.c after core_gpu_host_virgl_tests.inc. */

#define GUEST_UNIT 16384u

static u64 guest_bytes(void) { return __atomic_load_n(&lkl_host_gpu_guest_bytes, __ATOMIC_SEQ_CST); }
static u64 srv_mapped(void) { u64 m; pthread_mutex_lock(&S.mu); m = G.mapped; pthread_mutex_unlock(&S.mu); return m; }
/* A knob of the mock's guest side, set while its connection threads run (they read it under S.mu). */
#define GSET(field, v) do { pthread_mutex_lock(&S.mu); G.field = (v); pthread_mutex_unlock(&S.mu); } while (0)

static u32 g_want_pool;
static int wf_pool_wanted(void) { return cfg_word(32) == g_want_pool && (cfg_word(0) & (1u << 8)) != 0; }

/* BOOT reads the pool subscription's first answer into the config before the guest's driver probes; a change raises the POOL event; GIVE / TAKE move whole 64 MiB chunks into and out of the
 * record; TAKE of a chunk still in use is refused (the guest keeps it); SET_LIMITS reaches the server. */
static void test_guest_pool(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct ment e[64];
    u8 *buf;
    u32 i, clear = 1u << 8;

    srv_reset();
    GSET(pool_wanted, 2);
    CHECK(gpu_up(&gc) == 0);
    CHECK(cfg_word(32) == 2 && cfg_word(36) == 0);                                   /* published at BOOT */
    CHECK(G.sub_conn == 1);                                                          /* the connection that read the capset (conn 0) is the subscription */
    buf = ram_alloc(1u << 20, GUEST_UNIT);
    memset(buf, 0x3c, 1u << 20);
    for (i = 0; i < 64; i++) {                                                       /* a chunk is 64 MiB: the test RAM is smaller, so its entries name one MiB 64 times */
        e[i].addr = (u64)(unsigned long)buf;
        e[i].len = 1u << 20;
        e[i].pad = 0;
    }
    CHECK(c_pool(VC_POOL_GIVE, 0, e, 63) == VR_BAD_PARAM && guest_bytes() == 0);      /* not a whole chunk */
    e[3].addr += 4096;
    CHECK(c_pool(VC_POOL_GIVE, 0, e, 64) == VR_BAD_PARAM && guest_bytes() == 0);      /* not 16 KiB aligned */
    e[3].addr -= 4096;
    CHECK(c_pool(VC_POOL_GIVE, 0, e, 64) == VR_OK);
    CHECK(guest_bytes() == 64ull << 20 && srv_mapped() == 64ull << 20 && G.last_first == 0x3c3c3c3cu);
    CHECK(c_pool(VC_POOL_GIVE, 1, e, 64) == VR_OK && guest_bytes() == 128ull << 20);
    GSET(create_status, ENOMEM);
    CHECK(c_pool(VC_POOL_GIVE, 2, e, 64) == VR_OOM && guest_bytes() == 128ull << 20);    /* refused: the pages are the guest's */
    g_want_pool = 1;
    srv_pool_want(1);
    CHECK(wait_for(wf_pool_wanted, 3000));
    CHECK(mmio_rc(R_CONFIG + 4, &clear, 4, 1) == 0 && (cfg_word(0) & (1u << 8)) == 0);
    GSET(pool_busy, 1);
    CHECK(c_pool(VC_POOL_TAKE, 1, NULL, 0) == VR_UNSPEC && guest_bytes() == 128ull << 20);   /* in use: the guest keeps it and asks again */
    CHECK(c_pool(VC_POOL_TAKE, 1, NULL, 0) == VR_OK && guest_bytes() == 64ull << 20 && srv_mapped() == 64ull << 20);
    CHECK(c_pool(VC_POOL_TAKE, 1, NULL, 0) == VR_BAD_PARAM);                          /* not given */
    CHECK(c_set_limits(5ull << 30, 3ull << 30) == VR_OK && G.limits_n == 1 && G.heap == 5ull << 30 && G.glvram == 3ull << 30);
    /* the device teardown takes every chunk back: the record is empty */
    gpu_down();
    CHECK(guest_bytes() == 0 && srv_mapped() == 0);
    check_baseline("guest-pool");
}

/* No server without guest memory: a server that does not answer GET_PARAM(VT_PARAM_GUEST_GPU) = [1, 1] refuses BOOT. */
static void test_guest_param_required(void)
{
    srv_reset();
    GSET(missing, 1);
    CHECK(gpu_up(&GC_DEFAULT) != 0);
    gpu_down();
    GSET(missing, 0);
    check_baseline("guest-param-required");
}

/* The PS5's server offers Venus only once it has the guest's limits: BOOT succeeds without the capset (and publishes the pool count), SET_LIMITS makes Venus and virgl available, and a server
 * that still offers no Venus then refuses the SET_LIMITS. */
static void test_guest_capset_after_limits(void)
{
    struct { struct vh hd; u32 index, pad; } ci;
    struct gcfg gc = GC_DEFAULT;
    struct vreq q;
    u32 used;

    srv_reset();
    GSET(venus_after_limits, 1);
    GSET(pool_wanted, 2);
    CHECK(gpu_up(&gc) == 0);
    CHECK(cfg_word(32) == 2 && cfg_word(12) == 1 && G.sub_conn == 1 && gs().capset_size == 0);
    mkh(&ci.hd, VC_CAPSET_INFO, 0, 0, 0, 0);
    ci.index = ci.pad = 0;
    q = vg_post(&ci, sizeof(ci), NULL, 0, 64);
    CHECK(vg_wait(&q, &used, 3000) == 0 && resp_type(&q) == VR_UNSPEC);              /* asked too early */
    CHECK(c_set_limits(5ull << 30, 3ull << 30) == VR_OK && gs().capset_size == 44);
    CHECK(c_ctx_create(1, 4) == VR_OK && c_ctx_destroy(1) == VR_OK);
    gpu_down();
    check_baseline("guest-capset-after-limits");

    srv_reset();
    GSET(venus_after_limits, 1);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    gc.flags = LKL_GPU_F_VIRGL | LKL_GPU_F_REQUIRE_SERVER;
    CHECK(gpu_up(&gc) == 0 && cfg_word(12) == 3);                                    /* gpu_up sends SET_LIMITS, as the guest's probe does */
    gpu_down();
    check_baseline("guest-capset-after-limits-virgl");

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    srv_misbehave(MB_CAPSET_INVALID, 16, 1);
    CHECK(c_set_limits(5ull << 30, 3ull << 30) == VR_UNSPEC);
    gpu_down();
    check_baseline("guest-capset-refused-at-limits");
}

/* The ids the guest learns through LKL_PROOFS (event 1 << 10) within `ms`, appended to ids[*n]. */
static void proofs_wait(u32 *ids, u32 *n, u32 want, int ms)
{
    u32 clear = 1u << 10;

    for (int t = 0; t <= ms && *n < want; t += 5) {
        if ((cfg_word(0) & (1u << 10)) != 0) {
            int k;

            CHECK(mmio_rc(R_CONFIG + 4, &clear, 4, 1) == 0);
            while ((k = c_proofs(ids + *n, 64)) > 0)
                *n += (u32)k;
            CHECK(k == 0);
        }
        if (*n < want)
            usleep(5000);
    }
}

/* Venus blobs over the guest's pages: created with the runs on the context's connection (the server reads what the guest wrote there), never MAP_BLOB.  The guest's UNREF is answered at once;
 * the pages come back through LKL_PROOFS once the server proved them unmapped (GUEST_BLOB on the server-global connection, by the blob's id): late proofs too, a lost or destroyed owner too.
 * A refused proof never comes back (the pages stay recorded); EIO on create leaks the pages, ENOMEM gives them back. */
static void test_guest_venus_blob(void)
{
    struct ment e;
    u32 srv = 0, info, ids[8], n = 0;
    u8 *buf;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    buf = ram_alloc(4 * 65536, GUEST_UNIT);
    memset(buf, 0x77, 4 * 65536);
    e.addr = (u64)(unsigned long)buf;
    e.len = 65536;
    e.pad = 0;
    CHECK(c_blob_pages(1, 50, 0, 9, 65536, &e, 1, &srv) == VR_OK && srv != 0);
    CHECK(guest_bytes() == 65536 && srv_mapped() == 65536 && G.last_first == 0x77777777u);
    CHECK(c_map(50, 0, &info) != VR_MAP_INFO);                                       /* the guest maps its own pages */
    GSET(proof_pending, 2);
    CHECK(c_res(VC_UNREF, 0, 50) == VR_OK);                                          /* answered at once */
    proofs_wait(ids, &n, 1, 3000);
    CHECK(n == 1 && ids[0] == 50 && guest_bytes() == 0 && srv_mapped() == 0);        /* proved after two PENDING answers */
    /* a blob bigger than its pages is malformed; a second create under a live id is refused */
    CHECK(c_blob_pages(1, 51, 0, 9, 2 * 65536, &e, 1, NULL) == VR_BAD_PARAM && guest_bytes() == 0);
    CHECK(c_blob_pages(1, 51, 0, 9, 65536, &e, 1, NULL) == VR_OK);
    CHECK(c_blob_pages(1, 51, 0, 9, 65536, &e, 1, NULL) == VR_BAD_RES && guest_bytes() == 65536);
    /* a late proof: nothing for longer than any old deadline, then the server proves it and the pages still come back */
    GSET(proof_pending, -1);
    n = 0;
    CHECK(c_res(VC_UNREF, 0, 51) == VR_OK);
    proofs_wait(ids, &n, 1, 3500);
    CHECK(n == 0 && guest_bytes() == 65536);
    GSET(proof_pending, 0);
    proofs_wait(ids, &n, 1, 3000);
    CHECK(n == 1 && ids[0] == 51 && guest_bytes() == 0);
    /* a context lost (its connection closed) with a live blob: the UNREF is still answered at once and proved by id */
    e.addr += 65536;
    CHECK(c_blob_pages(1, 52, 0, 9, 65536, &e, 1, NULL) == VR_OK && guest_bytes() == 65536);
    srv_kill_conn(1);
    CHECK(WAIT_STAT(ctx_lost, 1, 3000));
    n = 0;
    CHECK(c_res(VC_UNREF, 0, 52) == VR_OK);
    proofs_wait(ids, &n, 1, 3000);
    CHECK(n == 1 && ids[0] == 52 && guest_bytes() == 0);
    CHECK(c_ctx_destroy(1) == VR_OK && c_ctx_create(1, 4) == VR_OK);
    /* refused proof: the UNREF is answered, the id never comes back, the pages stay recorded */
    e.addr += 65536;
    CHECK(c_blob_pages(1, 53, 0, 9, 65536, &e, 1, NULL) == VR_OK && guest_bytes() == 65536);
    GSET(proof_refuse, 1);
    n = 0;
    CHECK(c_res(VC_UNREF, 0, 53) == VR_OK);
    proofs_wait(ids, &n, 1, 500);
    CHECK(n == 0 && guest_bytes() == 65536);
    /* create failures: ENOMEM = nothing stays mapped, EIO = the server could not unmap what it placed (UNSPEC: never reused) */
    e.addr += 65536;
    GSET(create_status, ENOMEM);
    CHECK(c_blob_pages(1, 54, 0, 9, 65536, &e, 1, NULL) == VR_OOM && guest_bytes() == 65536);
    GSET(create_status, 5);
    CHECK(c_blob_pages(1, 54, 0, 9, 65536, &e, 1, NULL) == VR_UNSPEC && guest_bytes() == 2 * 65536);
    /* a create on a context that is not live sends nothing: never UNSPEC */
    CHECK(c_blob_pages(77, 55, 0, 9, 65536, &e, 1, NULL) == VR_BAD_CTX && guest_bytes() == 2 * 65536);
    /* the device teardown's GUEST_PAGES_RELEASE proves the rest */
    CHECK(c_ctx_destroy(1) == VR_OK);
    gpu_down();
    CHECK(G.releases >= 1 && guest_bytes() == 0);
    check_baseline("guest-venus-blob");
}

/* A guest-page blob is created while the server maps its pages (each chunk answered 600 ms late): the device's worker does not wait for it, so another program's command is answered meanwhile;
 * a request of 130 runs goes out as two chunks, each after the previous one's answer, and the blob is whole. */
static void test_guest_blob_async(void)
{
    struct { struct vh h; u32 res, mem, flags, nr; u64 blob_id, size; } c;
    struct ment e[130];
    struct vreq rq;
    u32 used = 0, srv = 0, ids[4], n = 0, i;
    long long t0;
    u8 *buf;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    buf = ram_alloc(260 * GUEST_UNIT, GUEST_UNIT);
    memset(buf, 0x5a, 260 * GUEST_UNIT);
    for (i = 0; i < 130; i++) {                                                      /* every other unit: 130 runs that do not merge */
        e[i].addr = (u64)(unsigned long)(buf + 2u * i * GUEST_UNIT);
        e[i].len = GUEST_UNIT;
        e[i].pad = 0;
    }
    GSET(pages_delay_ms, 600);
    mkh(&c.h, VC_BLOB, 0, 0, 1, 0);
    c.res = 60; c.mem = 2; c.flags = 0x80000000u; c.nr = 130; c.blob_id = 3; c.size = 130ull * GUEST_UNIT;
    rq = vg_post(&c, sizeof(c), e, sizeof(e), 512);
    usleep(100 * 1000);                                                              /* the first chunk is inside the server */
    t0 = now_ns();
    CHECK(c_ctx_create(2, 4) == VR_OK && now_ns() - t0 < 400000000ll);               /* not behind the 1.2 s of mapping */
    CHECK(vg_wait(&rq, &used, 8000) == 0 && resp_type(&rq) == VR_OK);
    memcpy(&srv, rq.resp + sizeof(struct vh), 4);
    CHECK(srv != 0 && guest_bytes() == 130ull * GUEST_UNIT && srv_mapped() == 130ull * GUEST_UNIT && G.last_first == 0x5a5a5a5au);
    CHECK(srv_wait_count(-1, 0x123, 2, 3000));                                       /* two chunks */
    GSET(pages_delay_ms, 0);
    CHECK(c_res(VC_UNREF, 0, 60) == VR_OK);
    proofs_wait(ids, &n, 1, 3000);
    CHECK(n == 1 && ids[0] == 60 && guest_bytes() == 0 && srv_mapped() == 0);
    /* the context is lost while a chunk is being mapped: the create is uncertain (UNSPEC) and its pages stay recorded */
    GSET(pages_delay_ms, 600);
    c.res = 61;
    rq = vg_post(&c, sizeof(c), e, sizeof(e), 512);
    usleep(100 * 1000);
    srv_kill_conn(1);
    CHECK(vg_wait(&rq, &used, 8000) == 0 && resp_type(&rq) == VR_UNSPEC && guest_bytes() == 130ull * GUEST_UNIT);
    GSET(pages_delay_ms, 0);
    CHECK(c_ctx_destroy(1) == VR_OK && c_ctx_destroy(2) == VR_OK);
    gpu_down();
    CHECK(G.releases >= 1 && guest_bytes() == 0);
    check_baseline("guest-blob-async");
}

/* R8: a program frees a buffer while the server maps its next one (the context's connection owes that answer for 600 ms).  The guest's UNREF is answered at once (it would otherwise sit in the
 * control queue behind every create of that program); the server gets the RESOURCE_UNREF once the connection is free, and the pages come back through LKL_PROOFS after it. */
static void test_guest_unref_beside_create(void)
{
    struct { struct vh h; u32 res, mem, flags, nr; u64 blob_id, size; } c;
    struct ment e, e2;
    struct vreq rq;
    u32 used = 0, ids[4], n = 0;
    long long t0, dt;
    u8 *buf;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    buf = ram_alloc(2 * 65536, GUEST_UNIT);
    e.addr = (u64)(unsigned long)buf;
    e.len = 65536;
    e.pad = 0;
    e2 = e;
    e2.addr += 65536;
    CHECK(c_blob_pages(1, 50, 0, 9, 65536, &e, 1, NULL) == VR_OK);
    GSET(pages_delay_ms, 600);
    mkh(&c.h, VC_BLOB, 0, 0, 1, 0);
    c.res = 51; c.mem = 2; c.flags = 0x80000000u; c.nr = 1; c.blob_id = 10; c.size = 65536;
    rq = vg_post(&c, sizeof(c), &e2, sizeof(e2), 512);
    usleep(100 * 1000);                                                              /* the create is inside the server */
    t0 = now_ns();
    CHECK(c_res(VC_UNREF, 0, 50) == VR_OK);
    dt = (now_ns() - t0) / 1000000;
    CHECK(dt < 300 && !vq_done(0, rq.head));                                        /* answered while the create still owes its reply */
    CHECK(vg_wait(&rq, &used, 8000) == 0 && resp_type(&rq) == VR_OK);
    GSET(pages_delay_ms, 0);
    proofs_wait(ids, &n, 1, 3000);                                                   /* the RESOURCE_UNREF went out after the create's answer */
    CHECK(n == 1 && ids[0] == 50 && guest_bytes() == 65536);
    CHECK(c_res(VC_UNREF, 0, 51) == VR_OK);
    proofs_wait(ids, &n, 2, 3000);
    CHECK(n == 2 && ids[1] == 51 && guest_bytes() == 0);
    CHECK(c_ctx_destroy(1) == VR_OK);
    gpu_down();
    check_baseline("guest-unref-beside-create");
}

/* SIZE_3D, LKL_CREATE_3D_STORAGE and POOL_GIVE are answered while the server takes its renderer lock or maps pages (each answer 600 ms late): the device's worker does not wait for them, so
 * another program's commands are answered meanwhile; a second request for the same connection waits behind the first and both are answered in order. */
static void test_guest_mem_async(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct c3d s1, s2;
    struct { struct c3d c; u32 nr, pad; } st;
    struct { struct vh h; u32 chunk, nr; } pg;
    struct ment e[64], se;
    struct vreq q1, q2, q3;
    u32 used = 0, i;
    u64 b = 0;
    long long t0;
    u8 *buf;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    GSET(mem_delay_ms, 600);
    /* two size queries: the second waits behind the first, another program does not */
    c3d_init(&s1, VC_SIZE_3D, 0, 100, 100);
    c3d_init(&s2, VC_SIZE_3D, 0, 200, 100);
    q1 = vg_post(&s1, sizeof(s1), NULL, 0, 512);
    q2 = vg_post(&s2, sizeof(s2), NULL, 0, 512);
    usleep(100 * 1000);
    t0 = now_ns();
    CHECK(c_ctx_create(2, 4) == VR_OK && now_ns() - t0 < 400000000ll);
    CHECK(vg_wait(&q1, &used, 8000) == 0 && resp_type(&q1) == VR_LKL_SIZE);
    memcpy(&b, q1.resp + sizeof(struct vh), 8);
    CHECK(b == 65536);
    CHECK(vg_wait(&q2, &used, 8000) == 0 && resp_type(&q2) == VR_LKL_SIZE);
    memcpy(&b, q2.resp + sizeof(struct vh), 8);
    CHECK(b == 131072);
    /* guest-page storage on the anchor */
    buf = ram_alloc(1u << 20, GUEST_UNIT);
    memset(buf, 0x4d, 1u << 20);
    se.addr = (u64)(unsigned long)buf;
    se.len = 65536;
    se.pad = 0;
    c3d_init(&st.c, VC_STORAGE_3D, 0x7101, 100, 100);
    st.nr = 1;
    st.pad = 0;
    q3 = vg_post(&st, sizeof(st), &se, sizeof(se), 512);
    usleep(100 * 1000);
    t0 = now_ns();
    CHECK(c_ctx_create(3, 4) == VR_OK && now_ns() - t0 < 400000000ll);
    CHECK(vg_wait(&q3, &used, 8000) == 0 && resp_type(&q3) == VR_OK && guest_bytes() == 65536 && G.last_first == 0x4d4d4d4du);
    /* a pool chunk */
    for (i = 0; i < 64; i++) {
        e[i].addr = (u64)(unsigned long)buf;
        e[i].len = 1u << 20;
        e[i].pad = 0;
    }
    mkh(&pg.h, VC_POOL_GIVE, 0, 0, 0, 0);
    pg.chunk = 0;
    pg.nr = 64;
    q1 = vg_post(&pg, sizeof(pg), e, sizeof(e), 512);
    usleep(100 * 1000);
    t0 = now_ns();
    CHECK(c_ctx_create(4, 4) == VR_OK && now_ns() - t0 < 400000000ll);
    CHECK(vg_wait(&q1, &used, 8000) == 0 && resp_type(&q1) == VR_OK && guest_bytes() == 65536 + (64ull << 20));
    /* the anchor is lost while a storage chunk is being mapped: the create is uncertain (UNSPEC), its pages stay recorded */
    c3d_init(&st.c, VC_STORAGE_3D, 0x7102, 100, 100);
    se.addr += 65536;
    q3 = vg_post(&st, sizeof(st), &se, sizeof(se), 512);
    usleep(100 * 1000);
    srv_kill_conn(srv_nth(-1, 0x122, 0)->conn);
    CHECK(vg_wait(&q3, &used, 8000) == 0 && resp_type(&q3) == VR_UNSPEC && guest_bytes() == 2 * 65536 + (64ull << 20));
    GSET(mem_delay_ms, 0);
    for (i = 1; i <= 4; i++)
        CHECK(c_ctx_destroy(i) == VR_OK);
    gpu_down();
    CHECK(guest_bytes() == 0 && srv_mapped() == 0);
    check_baseline("guest-mem-async");
}

#if LKL_TARGET_RAM_DONATION
/* The PS5's branch (core_gpu_host.py --donation): the server is given offsets into the guest's RAM, and the page-ownership ledger sees every guest page it may map go GUEST -> GPU on the create
 * and back on its proof, in both views of the donation (the DMAP view: one run, no frame table; LKL_GPU_TEST_ARENA: two runs, the frames not consecutive at the seam).  A frame the core named
 * wrongly is a ledger violation (a page outside the donation, or one that is not the guest's). */
static void test_guest_donation(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct ment e;
    u32 srv = 0, ids[4], n = 0;
    const unsigned long long v0 = td_violations();
    u8 *buf;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK && c_ctx_create(31, 2) == VR_OK);
    (void)ram_alloc(RAM_BYTES / 2 - 32768 - g_ram_off, 1);
    buf = ram_alloc(3 * 65536, GUEST_UNIT);                                         /* 32 KiB before the middle of the RAM: in the arena view in both runs */
    memset(buf, 0x6b, 3 * 65536);
    CHECK(td_class(buf, 3 * 65536) == PGO_GUEST);
    e.addr = (u64)(uintptr_t)buf;
    e.len = 65536;
    e.pad = 0;
    CHECK(c_blob_pages(1, 50, 0, 9, 65536, &e, 1, &srv) == VR_OK && srv != 0 && G.last_first == 0x6b6b6b6bu);
    CHECK(td_class(buf, 65536) == PGO_GPU && td_class(buf + 65536, 2 * 65536) == PGO_GUEST);
    e.addr += 65536;
    memset(buf + 65536, 0x2c, 65536);
    CHECK(c_storage_3d(0x7201, 100, 100, &e, 1) == VR_OK && G.last_first == 0x2c2c2c2cu && td_class(buf + 65536, 65536) == PGO_GPU);
    CHECK(guest_bytes() == 2 * 65536 && td_violations() == v0);
    CHECK(c_res(VC_UNREF, 0, 50) == VR_OK && c_res(VC_UNREF, 0, 0x7201) == VR_OK);
    proofs_wait(ids, &n, 2, 3000);
    CHECK(n == 2 && guest_bytes() == 0 && td_class(buf, 3 * 65536) == PGO_GUEST);
    CHECK(c_ctx_destroy(1) == VR_OK && c_ctx_destroy(31) == VR_OK);
    gpu_down();
    CHECK(td_violations() == v0);
    check_baseline("guest-donation");
}
#endif

/* The guest's DRM file is closing: CONTEXT_CLOSING reaches that context's connection before its buffers' UNREFs, and those are proved at once (the server dropped the devices). */
static void test_guest_ctx_closing(void)
{
    struct { struct vh h; } cmd;
    struct ment e;
    u32 ids[4], n = 0;
    u8 *buf;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    buf = ram_alloc(65536, GUEST_UNIT);
    e.addr = (u64)(unsigned long)buf;
    e.len = 65536;
    e.pad = 0;
    CHECK(c_blob_pages(1, 50, 0, 9, 65536, &e, 1, NULL) == VR_OK);
    mkh(&cmd.h, VC_CTX_CLOSING, 0, 0, 1, 0);
    CHECK(vg_sync(&cmd, sizeof(cmd), NULL, 0, NULL, NULL) == VR_OK);
    CHECK(srv_wait_count(1, 0x128, 1, 3000) && G.closing == 1);
    mkh(&cmd.h, VC_CTX_CLOSING, 0, 0, 99, 0);
    CHECK(vg_sync(&cmd, sizeof(cmd), NULL, 0, NULL, NULL) == VR_BAD_CTX);
    CHECK(c_res(VC_UNREF, 0, 50) == VR_OK);
    proofs_wait(ids, &n, 1, 3000);
    CHECK(n == 1 && ids[0] == 50 && guest_bytes() == 0);
    CHECK(c_ctx_destroy(1) == VR_OK);
    gpu_down();
    check_baseline("guest-ctx-closing");
}

/* A Venus program frees memory while its ring sleeps: its ring notify (a SUBMIT_3D) must not wait behind that blob's proof, or the free never runs (RvGuestGpuAlloc #1). */
static void test_guest_free_idle_ring(void)
{
    struct ment e;
    u32 ids[4], n = 0;
    u8 *buf;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    buf = ram_alloc(65536, GUEST_UNIT);
    e.addr = (u64)(unsigned long)buf;
    e.len = 65536;
    e.pad = 0;
    CHECK(c_blob_pages(1, 50, 0, 9, 65536, &e, 1, NULL) == VR_OK);
    GSET(proof_pending, -1);                                                            /* the server keeps the memory until the program's vkFreeMemory, carried by the next submit */
    CHECK(c_res(VC_UNREF, 0, 50) == VR_OK);
    CHECK(c_submit(1, 0, 0, "abcd", 4) == VR_OK);                                    /* not parked behind the proof */
    GSET(proof_pending, 0);
    proofs_wait(ids, &n, 1, 3000);
    CHECK(n == 1 && guest_bytes() == 0);
    CHECK(c_ctx_destroy(1) == VR_OK);
    gpu_down();
    check_baseline("guest-free-idle-ring");
}

/* Test bed A4: a program holding many guest-page blobs is killed; the server keeps their pages mapped until it destroyed the context, then unmaps them all at once.  The proofs run side by side
 * (each blob polls on its own, at most GPU_RETIRE_RETRY_MS << 6 apart after a long wait), so every page is back within one poll interval of the unmap, however many blobs there are. */
static void test_guest_blob_proof_burst(void)
{
    enum { N = 24 };
    struct ment e;
    u32 ids[N + 4], n = 0, i;
    long long t0, dt;
    u8 *buf;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    buf = ram_alloc(N * 65536, GUEST_UNIT);
    for (i = 0; i < N; i++) {
        e.addr = (u64)(unsigned long)(buf + i * 65536);
        e.len = 65536;
        e.pad = 0;
        CHECK(c_blob_pages(1, 60 + i, 0, 9, 65536, &e, 1, NULL) == VR_OK);
    }
    GSET(proof_pending, -1);                                                            /* mapped until the context goes */
    for (i = 0; i < N; i++)
        CHECK(c_res(VC_UNREF, 0, 60 + i) == VR_OK);
    proofs_wait(ids, &n, 1, 3000);
    CHECK(n == 0 && guest_bytes() == (u64)N * 65536);
    GSET(proof_pending, 0);                                                             /* the server unmapped every one of them */
    t0 = now_ns();
    proofs_wait(ids, &n, N, 5000);
    dt = (now_ns() - t0) / 1000000;
    CHECK(n == N && guest_bytes() == 0);
    CHECK(dt < 1000);
    CHECK(c_ctx_destroy(1) == VR_OK);
    gpu_down();
    check_baseline("guest-blob-proof-burst");
}

/* Acceptance A4 beside a desktop: many GL contexts keep retiring resources (importer detaches whose REF proofs the renderer mostly answers "not yet", so every GL proof lane sends again
 * and again) while a killed program's guest-page blobs are proved.  The blob proofs ask the server-global connection, not a GL context's: they never wait for the GL proof traffic. */
static void test_guest_blob_proof_beside_gl(void)
{
    enum { N = 24, CTXS = 12, PER = 5, GL = CTXS * PER };      /* GL detaches posted at once: within the control queue */
    struct gcfg gc = GC_DEFAULT;
    struct { struct vh h; u32 id, pad; } det;
    struct ment e;
    u32 ids[N + 4], n = 0, i;
    long long t0, dt;
    u8 *buf;

    gc.flags = LKL_GPU_F_VIRGL;
    gc.max_ctx = CTXS + 4;
    srv_reset();
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(2, 2) == VR_OK);
    for (i = 0; i < CTXS; i++)
        CHECK(c_ctx_create(10 + i, 2) == VR_OK);
    for (i = 0; i < GL; i++)
        CHECK(virgl_create(500 + i, SF_XRGB, 16, 16) == VR_OK && c_res(VC_ATTACH, 2, 500 + i) == VR_OK &&
              c_res(VC_ATTACH, 10 + i / PER, 500 + i) == VR_OK);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    buf = ram_alloc(N * 65536, GUEST_UNIT);
    for (i = 0; i < N; i++) {
        e.addr = (u64)(unsigned long)(buf + i * 65536);
        e.len = 65536;
        e.pad = 0;
        CHECK(c_blob_pages(1, 60 + i, 0, 9, 65536, &e, 1, NULL) == VR_OK);
    }
    __atomic_store_n(&S.proof_jitter, 99, __ATOMIC_SEQ_CST);                             /* the GL renderers answer most REF proofs "not yet" */
    for (i = 0; i < GL; i++) {
        mkh(&det.h, VC_DETACH, 0, 0, 10 + i / PER, 0);
        det.id = 500 + i;
        det.pad = 0;
        CHECK(vg_post(&det, sizeof(det), NULL, 0, 24).head >= 0);
    }
    CHECK(srv_wait_count(-1, 0x110, CTXS, 2000));
    GSET(proof_pending, -1);
    for (i = 0; i < N; i++)                                                             /* the killed program's file closes: each buffer is detached, then unreffed */
        CHECK(c_res(VC_DETACH, 1, 60 + i) == VR_OK && c_res(VC_UNREF, 0, 60 + i) == VR_OK);
    proofs_wait(ids, &n, 1, 1000);
    CHECK(n == 0);
    GSET(proof_pending, 0);                                                             /* the killed program's pages are unmapped */
    t0 = now_ns();
    proofs_wait(ids, &n, N, 5000);
    dt = (now_ns() - t0) / 1000000;
    CHECK(n == N && dt < 1000);
    CHECK(ctrlq_outstanding() > 0);                                                     /* the GL retirements were still going on meanwhile */
    __atomic_store_n(&S.proof_jitter, 0, __ATOMIC_SEQ_CST);
    for (i = 0; i < 800 && ctrlq_outstanding() != 0; i++)                               /* (an early answer's descriptor is reused: wait for the queue, not for each request) */
        sleep_ms(10);
    CHECK(ctrlq_outstanding() == 0);
    for (i = 0; i < GL; i++)
        CHECK(c_res(VC_UNREF, 0, 500 + i) == VR_OK);
    CHECK(c_ctx_destroy(1) == VR_OK && c_ctx_destroy(2) == VR_OK);
    for (i = 0; i < CTXS; i++)
        CHECK(c_ctx_destroy(10 + i) == VR_OK);
    gpu_down();
    check_baseline("guest-blob-proof-beside-gl");
}

/* virgl storage in guest pages: SIZE_3D asks the server, CREATE_3D_STORAGE binds the resource to the pages (the server reads what the guest wrote), UNREF answers after the OWNER proof. */
static void test_guest_storage_3d(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct ment e;
    u64 bytes = 0;
    u32 align = 0, ids[4], n = 0;
    u8 *buf;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(G.limits_n == 1 && cfg_word(12) == 3);                                     /* virgl capsets after SET_LIMITS */
    CHECK(c_size_3d(100, 100, &bytes, &align) == VR_LKL_SIZE && bytes == 65536 && align == 65536);
    GSET(size_bytes, 0);
    CHECK(c_ctx_create(31, 2) == VR_OK);
    buf = ram_alloc(2 * 65536, GUEST_UNIT);
    memset(buf, 0x5e, 2 * 65536);
    e.addr = (u64)(unsigned long)buf;
    e.len = 65536;
    e.pad = 0;
    CHECK(c_storage_3d(0x7001, 100, 100, &e, 1) == VR_OK);
    CHECK(guest_bytes() == 65536 && srv_mapped() == 65536 && G.last_first == 0x5e5e5e5eu);
    CHECK(c_res(VC_ATTACH, 31, 0x7001) == VR_OK);
    CHECK(c_res(VC_UNREF, 0, 0x7001) == VR_OK);                                      /* answered at once, the OWNER proof follows */
    proofs_wait(ids, &n, 1, 3000);
    CHECK(n == 1 && ids[0] == 0x7001 && guest_bytes() == 0 && srv_mapped() == 0);
    /* EIO: the server could not unmap: UNSPEC, recorded until the teardown's release proves it */
    GSET(create_status, 5);
    CHECK(c_storage_3d(0x7002, 100, 100, &e, 1) == VR_UNSPEC && guest_bytes() == 65536);
    GSET(create_status, ENOMEM);
    CHECK(c_storage_3d(0x7002, 100, 100, &e, 1) == VR_OOM && guest_bytes() == 65536);
    CHECK(c_ctx_destroy(31) == VR_OK);
    gpu_down();
    CHECK(guest_bytes() == 0);
    check_baseline("guest-storage-3d");
}

/* A Venus guest-page blob imported into a virgl context (KWin showing a game's swapchain): the import is forwarded without a descriptor; DETACH keeps it (only a proof may drop a GL alias); the
 * guest's UNREF first proves the virgl import gone (OWNER on that context's connection), then the owner's BACKING. */
static void test_guest_blob_virgl_import(void)
{
    struct gcfg gc = GC_DEFAULT;
    const struct srv_log *l;
    struct ment e;
    u32 srv = 0, ids[4], n = 0;
    u8 *buf;
    int vconn;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.import_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK && c_ctx_create(31, 2) == VR_OK);
    buf = ram_alloc(65536, GUEST_UNIT);
    e.addr = (u64)(unsigned long)buf;
    e.len = 65536;
    e.pad = 0;
    CHECK(c_blob_pages(1, 50, 2 /* SHAREABLE */, 9, 65536, &e, 1, &srv) == VR_OK);
    CHECK(c_res(VC_ATTACH, 31, 50) == VR_OK);
    l = srv_nth(-1, 0x100, 0);
    CHECK(l != NULL && l->len == 4 && l->w[0] == srv && l->w[1] == 65536 && l->w[2] == 0 && l->w[3] == 1);
    vconn = l->conn;
    CHECK(c_res(VC_DETACH, 31, 50) == VR_OK && srv_count(vconn, 3) == 0);             /* no bare UNREF on the virgl connection */
    CHECK(c_res(VC_UNREF, 0, 50) == VR_OK);                                          /* answered at once: the proofs follow */
    proofs_wait(ids, &n, 1, 3000);
    CHECK(n == 1 && ids[0] == 50 && srv_wait_count(vconn, 0x110, 1, 3000));
    l = srv_nth(vconn, 0x110, 0);
    CHECK(l != NULL && l->w[0] == 3 && l->w[1] == srv && srv_count(vconn, 3) == 0);    /* OWNER on the importer's connection */
    CHECK(guest_bytes() == 0 && srv_mapped() == 0);
    CHECK(c_ctx_destroy(31) == VR_OK && c_ctx_destroy(1) == VR_OK);
    gpu_down();
    check_baseline("guest-blob-virgl-import");
}

/* A server that proves the release only later: the device teardown asks again (with every HALT waiting meanwhile) until it does; the record is then empty. */
static void *release_unstick(void *arg)
{
    (void)arg;
    usleep(600 * 1000);
    GSET(release_stuck, 0);
    GSET(pool_busy, 0);
    return NULL;
}

static void *server_killed_down(void *done)
{
    gpu_down();
    __atomic_store_n((int *)done, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* Test bed R7: gpud is killed while it maps guest pages (a Venus blob, a pool chunk).  Its pages cannot be proved over the wire any more; once its process has exited they are gone with it,
 * so the teardown ends and HALT can give the RAM back.  While the process still runs (unreachable, but its mappings may live) nothing is proved. */
static void test_guest_server_killed(void)
{
    struct ment e, pe[64];
    pthread_t th;
    int done = 0, i;
    u8 *buf, *pool;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    buf = ram_alloc(65536, GUEST_UNIT);
    e.addr = (u64)(unsigned long)buf;
    e.len = 65536;
    e.pad = 0;
    CHECK(c_blob_pages(1, 50, 0, 9, 65536, &e, 1, NULL) == VR_OK);
    pool = ram_alloc(1u << 20, GUEST_UNIT);
    for (i = 0; i < 64; i++) {
        pe[i].addr = (u64)(unsigned long)pool;
        pe[i].len = 1u << 20;
        pe[i].pad = 0;
    }
    CHECK(c_pool(VC_POOL_GIVE, 2, pe, 64) == VR_OK && guest_bytes() == 65536 + (64ull << 20));
    srv_stop();                                                                         /* SIGKILL: the listener and every connection close */
    srv_kill_all();
    CHECK(pthread_create(&th, NULL, server_killed_down, &done) == 0);
    sleep_ms(1500);
    CHECK(!__atomic_load_n(&done, __ATOMIC_ACQUIRE) && guest_bytes() == 65536 + (64ull << 20));
    __atomic_store_n(&g_srv_exited, 1, __ATOMIC_RELEASE);                               /* the process is gone */
    for (i = 0; i < 500 && !__atomic_load_n(&done, __ATOMIC_ACQUIRE); i++)
        sleep_ms(10);
    CHECK(__atomic_load_n(&done, __ATOMIC_ACQUIRE) && guest_bytes() == 0);
    if (!__atomic_load_n(&done, __ATOMIC_ACQUIRE)) {
        fprintf(stderr, "FAIL guest_server_killed: the device teardown never ended\n");
        _exit(1);
    }
    pthread_join(th, NULL);
    check_baseline("guest-server-killed");
}

/* A listener at the server's path that nobody serves: connections succeed, no request is answered. */
static int silent_listener(void)
{
    struct sockaddr_un un = { .sun_family = AF_UNIX };
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

    memcpy(un.sun_path, S.path, strlen(S.path) + 1);
    CHECK(fd >= 0 && bind(fd, (struct sockaddr *)&un, sizeof(un)) == 0 && listen(fd, 32) == 0);
    return fd;
}

/* The PS5 kills the app: gpud's threads are gone, but its sockets still accept and its process cannot become a zombie before the teardown ends, because its exit waits for the teardown
 * (lkl_host_donor_exiting).  A request that already waits for the dead server ends too. */
static void test_guest_donor_exiting(void)
{
    struct ment e, pe[64];
    pthread_t th;
    int done = 0, i, ls, mapped;
    u8 *buf, *pool;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    buf = ram_alloc(65536, GUEST_UNIT);
    e.addr = (u64)(unsigned long)buf;
    e.len = 65536;
    e.pad = 0;
    CHECK(c_blob_pages(1, 50, 0, 9, 65536, &e, 1, NULL) == VR_OK);
    pool = ram_alloc(1u << 20, GUEST_UNIT);
    for (i = 0; i < 64; i++) {
        pe[i].addr = (u64)(unsigned long)pool;
        pe[i].len = 1u << 20;
        pe[i].pad = 0;
    }
    CHECK(c_pool(VC_POOL_GIVE, 2, pe, 64) == VR_OK && guest_bytes() == 65536 + (64ull << 20));
    srv_stop();
    srv_kill_all();
    ls = silent_listener();
    CHECK(pthread_create(&th, NULL, server_killed_down, &done) == 0);
    sleep_ms(1500);
    mapped = guest_bytes() == 65536 + (64ull << 20);
    CHECK(!__atomic_load_n(&done, __ATOMIC_ACQUIRE) && mapped);                          /* silent, but not exiting: nothing is proved */
    __atomic_store_n(&lkl_host_donor_exiting, 1, __ATOMIC_RELEASE);
    for (i = 0; i < 100 && !__atomic_load_n(&done, __ATOMIC_ACQUIRE); i++)
        sleep_ms(10);
    CHECK(__atomic_load_n(&done, __ATOMIC_ACQUIRE) && guest_bytes() == 0);
    if (!__atomic_load_n(&done, __ATOMIC_ACQUIRE)) {
        fprintf(stderr, "FAIL guest_donor_exiting: the device teardown never ended\n");
        _exit(1);
    }
    pthread_join(th, NULL);
    __atomic_store_n(&lkl_host_donor_exiting, 0, __ATOMIC_RELEASE);
    close(ls);
    check_baseline("guest-donor-exiting");
}

static void test_guest_teardown_late(void)
{
    struct ment e[64];
    pthread_t th;
    long long t0;
    u8 *buf;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    buf = ram_alloc(1u << 20, GUEST_UNIT);
    for (u32 i = 0; i < 64; i++) {
        e[i].addr = (u64)(unsigned long)buf;
        e[i].len = 1u << 20;
        e[i].pad = 0;
    }
    CHECK(c_pool(VC_POOL_GIVE, 3, e, 64) == VR_OK && guest_bytes() == 64ull << 20);   /* any chunk index, not only the next one */
    GSET(release_stuck, 1);
    GSET(pool_busy, -1);                                                                /* the chunk is still in use: TAKE answers EBUSY */
    CHECK(pthread_create(&th, NULL, release_unstick, NULL) == 0);
    t0 = now_ns();
    gpu_down();
    pthread_join(th, NULL);
    CHECK(now_ns() - t0 >= 500ll * 1000000 && G.releases >= 2 && guest_bytes() == 0 && srv_mapped() == 0);   /* asked again until the server proved it */
    check_baseline("guest-teardown-late");
}
