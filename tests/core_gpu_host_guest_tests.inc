/* core_gpu_host_guest_tests.inc - GPU memory that is guest memory (docs/PS5_GPU_GUEST_MEMORY.md): BOOT's subscription and the pool, SET_LIMITS, SIZE_3D, guest-page storage and Venus blobs with
 * their release proofs, imports into virgl contexts, the record (lkl_host_gpu_guest_bytes) and the device teardown.  #included by tests/core_gpu_host.c after core_gpu_host_virgl_tests.inc. */

#define GUEST_UNIT 16384u

static u64 guest_bytes(void) { return __atomic_load_n(&lkl_host_gpu_guest_bytes, __ATOMIC_SEQ_CST); }
static u64 srv_mapped(void) { u64 m; pthread_mutex_lock(&S.mu); m = G.mapped; pthread_mutex_unlock(&S.mu); return m; }
/* A knob of the mock's guest side, set while its connection threads run (they read it under S.mu). */
#define GSET(field, v) do { pthread_mutex_lock(&S.mu); G.field = (v); pthread_mutex_unlock(&S.mu); } while (0)

static u32 g_want_pool;
static int wf_pool_wanted(void) { return cfg_word(32) == g_want_pool && (cfg_word(0) & (1u << 8)) != 0; }

/* BOOT reads the pool subscription's first answer into the config before the guest's driver probes; a change raises the POOL event; GIVE / TAKE move whole 2 MiB chunks into and out of the
 * record; TAKE of a chunk still in use is refused (the guest keeps it); SET_LIMITS reaches the server. */
static void test_guest_pool(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct ment e[2];
    u8 *buf;
    u32 i, given, clear = 1u << 8;

    srv_reset();
    GSET(pool_wanted, 2);
    CHECK(gpu_up(&gc) == 0);
    CHECK(cfg_word(32) == 2 && cfg_word(36) == 0);                                   /* published at BOOT */
    CHECK(G.sub_conn == 1);                                                          /* the connection that read the capset (conn 0) is the subscription */
    buf = ram_alloc(1u << 20, GUEST_UNIT);
    memset(buf, 0x3c, 1u << 20);
    for (i = 0; i < 2; i++) {                                                       /* one MiB twice */
        e[i].addr = (u64)(unsigned long)buf;
        e[i].len = 1u << 20;
        e[i].pad = 0;
    }
    CHECK(c_pool(VC_POOL_GIVE, 0, e, 1) == VR_BAD_PARAM && guest_bytes() == 0);      /* not a whole chunk */
    e[1].addr += 4096;
    CHECK(c_pool(VC_POOL_GIVE, 0, e, 2) == VR_BAD_PARAM && guest_bytes() == 0);      /* not 16 KiB aligned */
    e[1].addr -= 4096;
    CHECK(c_pool(VC_POOL_GIVE, 0, e, 2) == VR_OK);
    CHECK(guest_bytes() == 2ull << 20 && srv_mapped() == 2ull << 20 && G.last_first == 0x3c3c3c3cu);
    CHECK(c_pool(VC_POOL_GIVE, 1, e, 2) == VR_OK && guest_bytes() == 4ull << 20);
    GSET(create_status, ENOMEM);
    CHECK(c_pool(VC_POOL_GIVE, 2, e, 2) == VR_OOM && guest_bytes() == 4ull << 20);    /* refused: the pages are the guest's */
    g_want_pool = 1;
    srv_pool_want(1);
    CHECK(wait_for(wf_pool_wanted, 3000));
    CHECK(mmio_rc(R_CONFIG + 4, &clear, 4, 1) == 0 && (cfg_word(0) & (1u << 8)) == 0);
    GSET(pool_busy, 1);
    CHECK(c_pool_take(1, 0, &given) == VR_UNSPEC && guest_bytes() == 4ull << 20);       /* in use: the guest keeps it and asks again */
    CHECK(c_pool_take(1, 0, &given) == VR_LKL_POOL_CHUNK && given == 1 && guest_bytes() == 2ull << 20 && srv_mapped() == 2ull << 20);
    CHECK(c_pool_take(1, 0, &given) == VR_BAD_PARAM);                                /* not given */
    /* the guest is short of memory: the server chooses what it gives back, and stops at what it may keep */
    CHECK(c_pool(VC_POOL_GIVE, 4095, e, 2) == VR_OK && c_pool(VC_POOL_GIVE, 4096, e, 2) == VR_BAD_PARAM && guest_bytes() == 4ull << 20);
    CHECK(c_pool_take(~0u, 1, &given) == VR_LKL_POOL_CHUNK && given == 4095 && guest_bytes() == 2ull << 20);
    CHECK(c_pool_take(~0u, 1, &given) == VR_OK && guest_bytes() == 2ull << 20 && srv_mapped() == 2ull << 20);
    CHECK(c_set_limits(5ull << 30, 3ull << 30) == VR_OK && G.limits_n == 1 && G.heap == 5ull << 30 && G.glvram == 3ull << 30);
    /* the device teardown takes every chunk back: the record is empty */
    gpu_down();
    CHECK(guest_bytes() == 0 && srv_mapped() == 0);
    check_baseline("guest-pool");
}

/* No server without guest memory: a server that does not answer GET_PARAM(VT_PARAM_GUEST_GPU) = [1, 2] refuses BOOT. */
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

/* A game's Vulkan contexts share one memory budget: a server that can do that is told which guest process each is for, another one sees the plain request. */
static int wf_two_context_inits(void) { return srv_nth(-1, 17, 1) != NULL; }
static void test_context_program(void)
{
    struct { struct vh h; u32 nlen, init; char name[64]; } c = { .nlen = 4, .init = 4, .name = "game" };
    int offered, conn, named, plain;

    for (offered = 0; offered < 2; offered++) {
        srv_reset();
        __atomic_store_n(&S.programs, offered, __ATOMIC_SEQ_CST);
        CHECK(gpu_up(&GC_DEFAULT) == 0 && c_set_limits(5ull << 30, 3ull << 30) == VR_OK);
        mkh(&c.h, VC_CTX_CREATE, 0, 4711, 1, 0);
        CHECK(vg_sync(&c, sizeof(c), NULL, 0, NULL, NULL) == VR_OK);
        CHECK(c_ctx_create(2, 4) == VR_OK);                                          /* no program */
        CHECK(wait_for(wf_two_context_inits, 3000));                                 /* it has no answer */
        for (conn = named = plain = 0; conn < 8; conn++) {
            const struct srv_log *l = srv_nth(conn, 17, 0);

            if (l != NULL && l->len == 3 && l->w[0] == 4 && l->w[1] == 4711 && l->w[2] == 0)
                named++;
            if (l != NULL && l->len == 1 && l->w[0] == 4)
                plain++;
        }
        CHECK(named == offered && plain == 2 - offered);
        CHECK(c_ctx_destroy(1) == VR_OK && c_ctx_destroy(2) == VR_OK);
        gpu_down();
        check_baseline("context-program");
    }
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
#if !LKL_TARGET_RAM_DONATION
    /* a game's allocation of more than 1 GiB.  The test guest has 16 MiB: the same 4 MiB again and again (with the donation the ownership ledger would refuse that) */
    {
        const u64 big = 257ull << 22;
        struct ment *many = calloc(257, sizeof(*many));
        u8 *piece = ram_alloc(4u << 20, GUEST_UNIT);

        for (u32 i = 0; i < 257; i++) {
            many[i].addr = (u64)(unsigned long)piece;
            many[i].len = 4u << 20;
        }
        CHECK(c_blob_pages(1, 56, 0, 9, big, many, 257, NULL) == VR_OK && guest_bytes() == big + 65536 && srv_mapped() == big + 65536);
        n = 0;
        CHECK(c_res(VC_UNREF, 0, 56) == VR_OK);
        proofs_wait(ids, &n, 1, 3000);
        CHECK(n == 1 && ids[0] == 56 && guest_bytes() == 65536 && srv_mapped() == 65536);
        free(many);
    }
#endif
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

/* The guest puts other pages behind parts of blobs in use (LKL_MOVE): the record and the blob follow, a refusal changes nothing, and an uncertain answer keeps both. */
static void test_guest_move(void)
{
    struct ment e, m[260];
    u32 ids[4], n = 0, i;
    u8 *buf;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    buf = ram_alloc(600 * GUEST_UNIT, GUEST_UNIT);
    memset(buf, 0x11, 600 * GUEST_UNIT);
    memset(buf + 3 * GUEST_UNIT, 0x22, GUEST_UNIT);
#define UNIT_AT(k) ((u64)(unsigned long)(buf + (u64)(k) * GUEST_UNIT))
#define MOVE_OF(slot, from, id, half, to) do { m[slot] = (struct ment){ UNIT_AT(from), GUEST_UNIT, id }; m[(half) + (slot)] = (struct ment){ UNIT_AT(to), GUEST_UNIT, 0 }; } while (0)
    e = (struct ment){ UNIT_AT(0), 8 * GUEST_UNIT, 0 };
    CHECK(c_blob_pages(1, 50, 0, 9, 8 * GUEST_UNIT, &e, 1, NULL) == VR_OK);
    e.addr = UNIT_AT(8);
    CHECK(c_blob_pages(1, 51, 0, 10, 8 * GUEST_UNIT, &e, 1, NULL) == VR_OK && guest_bytes() == 16 * GUEST_UNIT);
    /* the middle of one, the end of the other */
    MOVE_OF(0, 3, 50, 2, 20);
    MOVE_OF(1, 15, 51, 2, 22);
    CHECK(c_pool(VC_MOVE, 0, m, 4) == VR_OK && G.moves == 1 && G.last_first == 0x22222222u && guest_bytes() == 16 * GUEST_UNIT);
    CHECK(c_pool(VC_MOVE, 0, m, 4) == VR_BAD_PARAM && G.moves == 1);                  /* they are not there any more */
    CHECK(c_pool(VC_MOVE, 0, m, 3) == VR_BAD_PARAM && G.moves == 1);
    MOVE_OF(0, 20, 50, 1, 3);
    CHECK(c_pool(VC_MOVE, 0, m, 2) == VR_OK && G.moves == 2);                         /* back again */
    MOVE_OF(0, 9, 50, 1, 24);
    CHECK(c_pool(VC_MOVE, 0, m, 2) == VR_BAD_PARAM && G.moves == 2);                  /* the other blob's page */
    MOVE_OF(0, 3, 50, 1, 20);
    GSET(create_status, EAGAIN);
    CHECK(c_pool(VC_MOVE, 0, m, 2) == VR_OOM && guest_bytes() == 16 * GUEST_UNIT);    /* the GPU did not come to rest: nothing moved */
    CHECK(c_pool(VC_MOVE, 0, m, 2) == VR_OK && G.moves == 3);
    /* more than one chunk on the wire, while a chunk of the pool waits for the same connection */
    e = (struct ment){ UNIT_AT(30), 130 * GUEST_UNIT, 0 };
    CHECK(c_blob_pages(1, 52, 0, 11, 130 * GUEST_UNIT, &e, 1, NULL) == VR_OK);
    for (i = 0; i < 130; i++)
        MOVE_OF(i, 30 + i, 52, 130, 200 + 2 * i);
    CHECK(c_pool(VC_MOVE, 0, m, 260) == VR_OK && G.moves == 4 && guest_bytes() == 146 * GUEST_UNIT);
    GSET(create_status, EIO);
    MOVE_OF(0, 1, 50, 1, 25);
    CHECK(c_pool(VC_MOVE, 0, m, 2) == VR_UNSPEC && guest_bytes() == 147 * GUEST_UNIT);
#undef MOVE_OF
#undef UNIT_AT
    for (i = 50; i < 53; i++)
        CHECK(c_res(VC_UNREF, 0, i) == VR_OK);
    proofs_wait(ids, &n, 3, 3000);
    CHECK(n == 3 && guest_bytes() == GUEST_UNIT);                                     /* what may be in either place is never the guest's again */
    CHECK(c_ctx_destroy(1) == VR_OK);
    gpu_down();
    CHECK(guest_bytes() == 0);
    check_baseline("guest-move");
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
    struct ment e[2], se;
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
    for (i = 0; i < 2; i++) {
        e[i].addr = (u64)(unsigned long)buf;
        e[i].len = 1u << 20;
        e[i].pad = 0;
    }
    mkh(&pg.h, VC_POOL_GIVE, 0, 0, 0, 0);
    pg.chunk = 0;
    pg.nr = 2;
    q1 = vg_post(&pg, sizeof(pg), e, sizeof(e), 512);
    usleep(100 * 1000);
    t0 = now_ns();
    CHECK(c_ctx_create(4, 4) == VR_OK && now_ns() - t0 < 400000000ll);
    CHECK(vg_wait(&q1, &used, 8000) == 0 && resp_type(&q1) == VR_OK && guest_bytes() == 65536 + (2ull << 20));
    /* the anchor is lost while a storage chunk is being mapped: the create is uncertain (UNSPEC), its pages stay recorded */
    c3d_init(&st.c, VC_STORAGE_3D, 0x7102, 100, 100);
    se.addr += 65536;
    q3 = vg_post(&st, sizeof(st), &se, sizeof(se), 512);
    usleep(100 * 1000);
    srv_kill_conn(srv_nth(-1, 0x122, 0)->conn);
    CHECK(vg_wait(&q3, &used, 8000) == 0 && resp_type(&q3) == VR_UNSPEC && guest_bytes() == 2 * 65536 + (2ull << 20));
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
    unsigned long long v0;
    u8 *buf;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    td_ledger_boot();
    v0 = td_violations();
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

/* The answer of a job of a sliding window: descriptor heads are reused as soon as a job is answered, so the head's completion count tells, not vq_done. */
static u32 model_answer(const struct vreq *r)
{
    for (int t = 0; t < 40000; t++) {
        vq_reap(0);
        if (g_vq[r->q].turn[r->head] != r->turn)
            return resp_type(r);
        usleep(200);
    }
    return 0;
}

/* A Venus program's jobs reach the server in the order the guest posted them, whatever waits in between: buffers mapped in chunks, fences, full sockets, UNREFs and proofs.  (Its command ring waits for a
 * stream that the control queue carries, and a later stream waits for that ring: a stream or a create that overtakes hangs the renderer for good.) */
static void test_venus_order_model(void)
{
    enum { NCTX = 3, GL = 9, JOBS = 1500, WINDOW = 48, UNITS = 260, LIVE = 64 };
    struct gcfg gc = GC_DEFAULT;
    const char *env = getenv("LKL_GPU_MODEL_SEED");
    u32 seed = env != NULL ? (u32)strtoul(env, NULL, 0) : (u32)now_ns() ^ ((u32)getpid() * 2654435761u), seed0 = seed;
    struct { struct vh h; u32 res, mem, flags, nr; u64 blob_id, size; } c;
    struct { struct vh h; u32 a, b; } ab;
    struct ment e[130];
    struct vreq q[WINDOW];
    struct { u32 id, ctx; int attached; } live[LIVE];
    u32 seq[NCTX + 1] = { 0 }, seen[NCTX + 1] = { 0 }, next_id = 7000, nlive = 0, i, bad = 0;
    u64 fence = 0;
    u8 *buf;

    fprintf(stderr, "model: seed=%u (LKL_GPU_MODEL_SEED=%u replays the operations)\n", seed0, seed0);
    __atomic_store_n(&model_jit_state, seed0 ^ 0x5bd1e995u, __ATOMIC_RELAXED);
    __atomic_store_n(&gpu_test_hook, model_jitter, __ATOMIC_RELAXED);
    virgl_up(&gc);
    __atomic_store_n(&gpu_staging, LKL_GPU_STAGING, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, !LKL_GPU_STAGING, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    for (i = 1; i <= NCTX; i++)
        CHECK(c_ctx_create(i, 4) == VR_OK);
    CHECK(c_ctx_create(GL, 2) == VR_OK && virgl_create(6990, SF_XRGB, 16, 8) == VR_OK && virgl_attach_runs_n(6990, ram_alloc(4096, 4096), 1, 16 * 8 * 4) == VR_OK && c_res(VC_ATTACH, GL, 6990) == VR_OK);
    buf = ram_alloc(UNITS * GUEST_UNIT, GUEST_UNIT);
    for (i = 0; i < 130; i++) {
        e[i].addr = (u64)(unsigned long)(buf + 2u * i * GUEST_UNIT);
        e[i].len = GUEST_UNIT;
        e[i].pad = 0;
    }
    __atomic_store_n(&g_send_full_pct, 40, __ATOMIC_RELAXED);
    for (u32 n = 0; n < JOBS + WINDOW && bad == 0;) {          /* WINDOW jobs in the control queue at any time */
        if ((n & 63u) == 0)
            GSET(pages_delay_ms, (int)(n >> 6 & 1u));
        if (n >= WINDOW && model_answer(&q[n % WINDOW]) != VR_OK) {
            fprintf(stderr, "model: job %u of the window: no OK answer (0x%x)\n", n, resp_type(&q[n % WINDOW]));
            bad++;
        }
        if (n >= JOBS) {
            n++;
            continue;
        }
        {
            u32 ctx, op, w[2];
            static u32 gl[14];

            seed = seed * 1103515245u + 12345u;
            ctx = 1 + (seed >> 12) % NCTX;
            op = (seed >> 24) % 8u;
            if (op < 3 && nlive < LIVE) {
                const u32 nr = (seed >> 16 & 7u) == 0 ? 130 : 1 + (seed >> 16) % 6u;

                mkh(&c.h, VC_BLOB, 0, 0, ctx, 0);
                c.res = next_id++; c.mem = 2; c.flags = 0x80000000u; c.nr = nr; c.size = (u64)nr * GUEST_UNIT;
                c.blob_id = 0x5a000000u | ctx << 20 | ++seq[ctx];
                live[nlive].id = c.res; live[nlive].ctx = ctx; live[nlive++].attached = 1;
                q[n++ % WINDOW] = vg_post(&c, sizeof(c), e, nr * sizeof(e[0]), 512);
            } else if (op == 3 && nlive != 0) {                                  /* the guest closes a buffer: DETACH, UNREF */
                const u32 k = (seed >> 16) % nlive;

                mkh(&ab.h, VC_DETACH, 0, 0, live[k].ctx, 0);
                ab.a = live[k].id; ab.b = 0;
                q[n++ % WINDOW] = vg_post(&ab, sizeof(ab), NULL, 0, 24);
                if (n >= WINDOW && model_answer(&q[n % WINDOW]) != VR_OK)
                    bad++;
                mkh(&ab.h, VC_UNREF, 0, 0, 0, 0);
                q[n++ % WINDOW] = vg_post(&ab, sizeof(ab), NULL, 0, 24);
                live[k] = live[--nlive];
            } else if (op == 4) {                                                 /* a desktop program's frame: a stream whose status the server owes */
                virgl_stream_cmd(gl, 6990, 0, 0, 16, 8, 16 * 4, 0, 1);
                q[n++ % WINDOW] = c_submit_post(GL, 0, 0, 0, gl, sizeof(gl), sizeof(gl), 1);
            } else {
                w[0] = w[1] = 0x5a000000u | ctx << 20 | ++seq[ctx];
                q[n++ % WINDOW] = c_submit_post(ctx, op & 1u, op == 7 ? VF_FENCE | VF_RING : 0, op == 7 ? ++fence : 0, w, sizeof(w), sizeof(w), 1);
            }
        }
    }
    CHECK(bad == 0 && gs().ctx_lost == 0);
    __atomic_store_n(&g_send_full_pct, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gpu_test_hook, NULL, __ATOMIC_RELAXED);
    GSET(pages_delay_ms, 0);
    usleep(20000);
    pthread_mutex_lock(&S.mu);
    for (int l = 0; l < S.nlog; l++) {
        const struct srv_log *L = &S.log[l];
        u32 m = 0;

        if ((L->cmd == 0x123 && L->w[7] + L->w[8] == L->w[6]) || (L->cmd == 0x12A && L->w[8] + L->w[9] == L->w[7]))
            m = L->w[4];
        else if (L->cmd == 24)
            for (i = 0; i < L->len && m == 0; i++)
                if (L->w[i] >> 24 == 0x5au)
                    m = L->w[i];
        if (m == 0)
            continue;
        if ((m & 0xfffffu) != seen[m >> 20 & 0xfu] + 1u && bad++ < 4)
            fprintf(stderr, "context %u: job %u reached the server after job %u\n", m >> 20 & 0xfu, m & 0xfffffu, seen[m >> 20 & 0xfu]);
        seen[m >> 20 & 0xfu] = m & 0xfffffu;
    }
    pthread_mutex_unlock(&S.mu);
    CHECK(bad == 0 && S.nlog < SRV_MAXLOG);
    for (i = 1; i <= NCTX; i++) {
        CHECK(seen[i] == seq[i]);
        CHECK(c_ctx_destroy(i) == VR_OK);
    }
    CHECK(c_ctx_destroy(GL) == VR_OK);
    gpu_down();
    check_baseline("venus-order-model");
}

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
    CHECK(srv_wait_count(-1, 0x110, srv_count(-1, 0x110) + 20, 2000));                  /* the GL retirements are still going on (their detaches were answered) */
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
static void test_guest_storage_3d(void);
static void test_guest_storage_held(void);
static void test_guest_storage_lost(void);
static void test_guest_storage_detach_busy(void);
static void test_guest_blob_virgl_import(void);

/* A program frees many buffers at once: their proofs are pending together, more than one list holds, and every page is the guest's again within a second. */
static void test_guest_blobs_freed_together(void)
{
    enum { MANY = 100 };
    struct gcfg gc = GC_DEFAULT;
    struct ment e = { .len = GUEST_UNIT };
    u32 ids[MANY + 64], n = 0;
    u8 *buf;

    gc.flags = LKL_GPU_F_VIRGL;                                                      /* the core asks for lists with the virgl proofs */
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
    buf = ram_alloc(MANY * GUEST_UNIT, GUEST_UNIT);
    for (u32 i = 0; i < MANY; i++) {
        e.addr = (u64)(unsigned long)buf + i * GUEST_UNIT;
        CHECK(c_blob_pages(1, 100 + i, 0, 9, GUEST_UNIT, &e, 1, NULL) == VR_OK);
    }
    GSET(proof_pending, -1);                                                         /* the GPU still uses them all */
    for (u32 i = 0; i < MANY; i++)
        CHECK(c_res(VC_UNREF, 0, 100 + i) == VR_OK);
    CHECK(guest_bytes() == MANY * GUEST_UNIT);
    GSET(proof_pending, 0);
    proofs_wait(ids, &n, MANY, 1000);
    CHECK(n == MANY && guest_bytes() == 0 && srv_mapped() == 0 && srv_count(-1, 0x129) > 0);
    CHECK(c_ctx_destroy(1) == VR_OK);
    gpu_down();
    check_baseline("guest-blobs-freed-together");
}

/* The same with a server that takes proof lists (gpud since RETIRE_LIST); everywhere else the mock server is an older one. */
static void test_retire_lists_rerun(void)
{
    g_srv_lists = 1;
    test_coalesce();
    test_attach_between_storage_chunks();
    test_guest_venus_blob();
    test_guest_storage_3d();
    test_guest_storage_held();
    test_guest_storage_lost();
    test_guest_storage_detach_busy();
    test_guest_blob_virgl_import();
    test_guest_blobs_freed_together();
    g_srv_lists = 0;
}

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

/* One texture's pages stay in use for good: every other freed texture's pages come back, whatever number of them, and nothing holds a control-queue slot. */
static void test_guest_storage_held(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct ment e;
    u32 ids[4], n = 0;
    u8 *buf;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(31, 2) == VR_OK);
    buf = ram_alloc(2 * 65536, GUEST_UNIT);
    e.len = 65536;
    e.pad = 0;
    GSET(pages_hold, 0x7001);
    e.addr = (u64)(unsigned long)buf;
    CHECK(c_storage_3d(0x7001, 100, 100, &e, 1) == VR_OK);
    CHECK(c_res(VC_ATTACH, 31, 0x7001) == VR_OK && c_res(VC_DETACH, 31, 0x7001) == VR_OK && c_res(VC_UNREF, 0, 0x7001) == VR_OK);
    e.addr += 65536;
    for (u32 i = 0; i < 150; i++) {                     /* more than the control queue has slots */
        CHECK(c_storage_3d(0x7100 + i, 100, 100, &e, 1) == VR_OK);
        CHECK(c_res(VC_ATTACH, 31, 0x7100 + i) == VR_OK && c_res(VC_DETACH, 31, 0x7100 + i) == VR_OK && c_res(VC_UNREF, 0, 0x7100 + i) == VR_OK);
        n = 0;
        proofs_wait(ids, &n, 1, 3000);
        CHECK(n == 1 && ids[0] == 0x7100 + i);
    }
    CHECK(guest_bytes() == 65536 && srv_mapped() == 65536);   /* only the held one's */
    GSET(pages_hold, 0);
    n = 0;
    proofs_wait(ids, &n, 1, 3000);
    CHECK(n == 1 && ids[0] == 0x7001 && guest_bytes() == 0 && srv_mapped() == 0);
    CHECK(c_ctx_destroy(31) == VR_OK);
    gpu_down();
    check_baseline("guest-storage-held");
}

/* The connection that created the textures is lost.  What the guest frees then, storage and in-place backing alike, comes back once the server has let go of it (LOST), also what it was freeing when the
 * connection went; other GPU memory the server keeps mapped (every pool chunk and Vulkan buffer) delays none of it. */
static void test_guest_storage_lost(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct ment e;
    struct { struct vh h; u32 a, b; } dt;
    struct vreq q;
    const struct srv_log *an;
    u32 ids[4], n = 0, used;
    u8 *buf, *ram;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.retire_lost, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    lkl_host_ram_exports_live = exports_live_hook;
    __atomic_store_n(&g_exports_live, 7, __ATOMIC_SEQ_CST);                          /* the other GPU memory's windows: they stay */
    CHECK(c_ctx_create(31, 2) == VR_OK);
    ram = ram_alloc(64 * 1024, 4096);
    CHECK(virgl_create(0x7000, SF_XRGB, 16, 8) == VR_OK && virgl_attach_runs_n(0x7000, ram, 2, 4096) == VR_OK);
    buf = ram_alloc(4 * 65536, GUEST_UNIT);
    e.len = 65536;
    e.pad = 0;
    for (u32 i = 0; i < 3; i++) {
        e.addr = (u64)(unsigned long)buf + i * 65536;
        CHECK(c_storage_3d(0x7001 + i, 100, 100, &e, 1) == VR_OK && c_res(VC_ATTACH, 31, 0x7001 + i) == VR_OK);
    }
    an = srv_nth(-1, 0x102, 0);
    CHECK(an != NULL);
    if (an == NULL)
        goto out;
    srv_gpu_hold(an->conn);                                                          /* 0x7001's proof is on the wire when the connection goes */
    __atomic_store_n(&S.retire_hold_conn, an->conn, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.retire_hold_kind, VT_RET_OWNER, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.list_stuck, 0x7001, __ATOMIC_SEQ_CST);
    GSET(pages_hold, 0x7002);                                                        /* the driver goes on using 0x7002 for a while */
    CHECK(c_res(VC_UNREF, 0, 0x7001) == VR_OK);
    proofs_wait(ids, &n, 1, 100);
    CHECK(n == 0 && guest_bytes() == 3 * 65536);
    srv_kill_conn(an->conn);
    CHECK(WAIT_STAT32(ctx_lost, 1, 3000));
    CHECK(c_res(VC_UNREF, 0, 0x7002) == VR_OK && c_res(VC_UNREF, 0, 0x7003) == VR_OK);
    while (n < 2) {
        const u32 before = n;

        proofs_wait(ids, &n, n + 1, 3000);
        if (n == before)
            break;
    }
    CHECK(n == 2 && ids[0] + ids[1] == 0x7001 + 0x7003 && guest_bytes() == 65536 && srv_mapped() == 65536);
    mkh(&dt.h, VC_DETACH_BACKING, 0, 0, 0, 0);
    dt.a = 0x7000;
    dt.b = 0;
    q = vg_post(&dt, sizeof(dt), NULL, 0, 24);
    CHECK(vg_wait(&q, &used, 3000) == 0 && resp_type(&q) == VR_OK);
    proofs_wait(ids, &n, 3, 100);
    CHECK(n == 2);                                                                   /* not before the server lets go */
    GSET(pages_hold, 0);
    proofs_wait(ids, &n, 3, 3000);
    CHECK(n == 3 && ids[2] == 0x7002 && guest_bytes() == 0 && srv_mapped() == 0);
out:
    lkl_host_ram_exports_live = NULL;
    __atomic_store_n(&g_exports_live, 0, __ATOMIC_SEQ_CST);
    gpu_down();
    check_baseline("guest-storage-lost");
}

/* An importer whose GPU work does not end: its detaches and the UNREFs that follow are answered at once, the pages come back only after its proofs. */
static void test_guest_storage_detach_busy(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct ment e;
    u32 ids[4], n = 0;
    u8 *buf;
    const struct srv_log *at;
    u32 nop = 0;
    int conn;

    gc.flags = LKL_GPU_F_VIRGL;
    srv_reset();
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.virgl_mode, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.fence_auto, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(31, 2) == VR_OK && c_ctx_create(32, 2) == VR_OK);
    buf = ram_alloc(4 * 65536, GUEST_UNIT);
    e.len = 65536;
    e.pad = 0;
    for (u32 i = 0; i < 3; i++) {
        e.addr = (u64)(unsigned long)buf + i * 65536;
        CHECK(c_storage_3d(0x7001 + i, 100, 100, &e, 1) == VR_OK);
        CHECK(c_res(VC_ATTACH, 31, 0x7001 + i) == VR_OK && c_res(VC_ATTACH, 32, 0x7001 + i) == VR_OK);
    }
    at = srv_nth(-1, 0x101, 0);
    conn = at != NULL ? at->conn : -1;
    srv_gpu_hold(conn);
    CHECK(c_submit(31, 0, 0, &nop, 4) == VR_OK);
    for (u32 i = 0; i < 3; i++)
        CHECK(c_res(VC_DETACH, 31, 0x7001 + i) == VR_OK && c_res(VC_DETACH, 32, 0x7001 + i) == VR_OK && c_res(VC_UNREF, 0, 0x7001 + i) == VR_OK);
    proofs_wait(ids, &n, 1, 100);
    CHECK(n == 0 && guest_bytes() == 3 * 65536);           /* answered, not given back: the importer's work can still reach them */
    srv_gpu_release();
    while (n < 3) {
        u32 before = n;
        proofs_wait(ids, &n, n + 1, 3000);
        if (n == before)
            break;
    }
    CHECK(n == 3 && guest_bytes() == 0 && srv_mapped() == 0);
    CHECK(SS_LOAD(retire_held_total) == 0);                /* a detach and the UNREF ask for the same reference: neither is taken for refused */
    CHECK(c_ctx_destroy(31) == VR_OK && c_ctx_destroy(32) == VR_OK);
    gpu_down();
    check_baseline("guest-storage-detach-busy");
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

/* An X server that showed a Vulkan program's buffer: the program frees the buffer but its memory stays mapped (another allocation of the program holds it).  The X server's jobs wait for its own proof (its
 * GL work with the buffer), never for the pages', and run in order. */
static void test_guest_blob_importer_goes_on(void)
{
    struct gcfg gc = GC_DEFAULT;
    static u32 gl[14];
    struct vreq q[4], dt;
    struct { struct vh h; u32 a, b; } ab;
    struct ment e;
    u32 srv = 0, ids[4], n = 0, used, i;
    u8 *buf;

    virgl_up(&gc);
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.import_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK && c_ctx_create(31, 2) == VR_OK);
    CHECK(virgl_create(90, SF_XRGB, 16, 8) == VR_OK && virgl_attach_runs_n(90, ram_alloc(4096, 4096), 1, 16 * 8 * 4) == VR_OK && c_res(VC_ATTACH, 31, 90) == VR_OK);
    buf = ram_alloc(65536, GUEST_UNIT);
    e.addr = (u64)(unsigned long)buf;
    e.len = 65536;
    e.pad = 0;
    CHECK(c_blob_pages(1, 50, 2 /* SHAREABLE */, 9, 65536, &e, 1, &srv) == VR_OK && c_res(VC_ATTACH, 31, 50) == VR_OK);
    virgl_stream_cmd(gl, 90, 0, 0, 16, 8, 16 * 4, 0, 1);
    GSET(proof_pending, -1);                                                         /* the pages stay mapped */
    srv_misbehave(MB_DELAY, 0x110, 1);                                               /* the X server's own proof takes 300 ms */
    CHECK(c_res(VC_UNREF, 0, 50) == VR_OK && srv_wait_count(-1, 0x110, 1, 3000));
    for (i = 0; i < 3; i++)
        q[i] = c_submit_post(31, 0, 0, 0, gl, sizeof(gl), sizeof(gl), 1);
    mkh(&ab.h, VC_DETACH, 0, 0, 31, 0);
    ab.a = 50; ab.b = 0;
    dt = vg_post(&ab, sizeof(ab), NULL, 0, 24);
    for (i = 0; i < 3; i++)
        CHECK(vg_wait(&q[i], &used, 2000) == 0 && resp_type(&q[i]) == VR_OK);
    CHECK(vg_wait(&dt, &used, 2000) == 0 && resp_type(&dt) == VR_OK);
    CHECK(c_res(VC_DETACH, 31, 90) == VR_OK && c_ctx_destroy(31) == VR_OK);          /* the X server ends: nothing of it is left behind */
    CHECK(gs().resp_err == 0 && gs().ctx_lost == 0 && guest_bytes() == 65536);
    GSET(proof_pending, 0);
    proofs_wait(ids, &n, 1, 3000);
    CHECK(n == 1 && ids[0] == 50 && guest_bytes() == 0);
    CHECK(c_ctx_destroy(1) == VR_OK);
    gpu_down();
    check_baseline("guest-blob-importer-goes-on");
}

/* A Vulkan window gets new images: the X server still has to prove that it is done with an old one, so its attach of a new image waits, and with it the compositor's attach of the same image.  What the
 * compositor sends next names that image: it waits too. */
static void test_guest_blob_attach_order(void)
{
    struct gcfg gc = GC_DEFAULT;
    static u32 gl[14];
    struct vreq q[3];
    const struct srv_log *l;
    struct ment e;
    u32 ids[4], n = 0, used, i;
    u8 *buf;

    virgl_up(&gc);
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.import_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(&gc) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK && c_ctx_create(31, 2) == VR_OK && c_ctx_create(32, 2) == VR_OK);
    CHECK(virgl_create(90, SF_XRGB, 16, 8) == VR_OK && virgl_attach_runs_n(90, ram_alloc(4096, 4096), 1, 16 * 8 * 4) == VR_OK && c_res(VC_ATTACH, 32, 90) == VR_OK);
    buf = ram_alloc(2 * 65536, GUEST_UNIT);
    e.addr = (u64)(unsigned long)buf;
    e.len = 65536;
    e.pad = 0;
    CHECK(c_blob_pages(1, 50, 2 /* SHAREABLE */, 9, 65536, &e, 1, NULL) == VR_OK && c_res(VC_ATTACH, 31, 50) == VR_OK);
    l = srv_nth(-1, 0x100, 0);
    CHECK(l != NULL);
    __atomic_store_n(&S.retire_hold_conn, l != NULL ? l->conn : -1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.retire_hold_kind, VT_RET_OWNER, __ATOMIC_SEQ_CST);            /* the X server's GL work with the old image goes on */
    CHECK(c_res(VC_UNREF, 0, 50) == VR_OK && srv_wait_count(-1, 0x110, 1, 3000));
    e.addr += 65536;
    CHECK(c_blob_pages(1, 51, 2, 10, 65536, &e, 1, NULL) == VR_OK);
    virgl_stream_cmd(gl, 90, 0, 0, 16, 8, 16 * 4, 0, 1);
    q[0] = c_res_post(VC_ATTACH, 31, 51);
    q[1] = c_res_post(VC_ATTACH, 32, 51);
    q[2] = c_submit_post(32, 0, 0, 0, gl, sizeof(gl), sizeof(gl), 1);
    CHECK(vg_wait(&q[2], &used, 300) != 0 && srv_count(-1, 0x100) == 1);              /* not before the attach in front of it */
    __atomic_store_n(&S.retire_hold_kind, 0, __ATOMIC_SEQ_CST);
    for (i = 0; i < 3; i++)
        CHECK(vg_wait(&q[i], &used, 3000) == 0 && resp_type(&q[i]) == VR_OK);
    CHECK(srv_count(-1, 0x100) == 3 && gs().resp_err == 0 && gs().ctx_lost == 0);
    proofs_wait(ids, &n, 1, 3000);
    CHECK(n == 1 && ids[0] == 50);
    CHECK(c_ctx_destroy(31) == VR_OK && c_ctx_destroy(32) == VR_OK && c_ctx_destroy(1) == VR_OK);
    gpu_down();
    check_baseline("guest-blob-attach-order");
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
    struct ment e, pe[2];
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
    for (i = 0; i < 2; i++) {
        pe[i].addr = (u64)(unsigned long)pool;
        pe[i].len = 1u << 20;
        pe[i].pad = 0;
    }
    CHECK(c_pool(VC_POOL_GIVE, 2, pe, 2) == VR_OK && guest_bytes() == 65536 + (2ull << 20));
    srv_stop();                                                                         /* SIGKILL: the listener and every connection close */
    srv_kill_all();
    CHECK(pthread_create(&th, NULL, server_killed_down, &done) == 0);
    sleep_ms(1500);
    CHECK(!__atomic_load_n(&done, __ATOMIC_ACQUIRE) && guest_bytes() == 65536 + (2ull << 20));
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
    struct ment e, pe[2];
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
    for (i = 0; i < 2; i++) {
        pe[i].addr = (u64)(unsigned long)pool;
        pe[i].len = 1u << 20;
        pe[i].pad = 0;
    }
    CHECK(c_pool(VC_POOL_GIVE, 2, pe, 2) == VR_OK && guest_bytes() == 65536 + (2ull << 20));
    srv_stop();
    srv_kill_all();
    ls = silent_listener();
    CHECK(pthread_create(&th, NULL, server_killed_down, &done) == 0);
    sleep_ms(1500);
    mapped = guest_bytes() == 65536 + (2ull << 20);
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
    struct ment e[2];
    pthread_t th;
    long long t0;
    u8 *buf;

    srv_reset();
    CHECK(gpu_up(&GC_DEFAULT) == 0);
    buf = ram_alloc(1u << 20, GUEST_UNIT);
    for (u32 i = 0; i < 2; i++) {
        e[i].addr = (u64)(unsigned long)buf;
        e[i].len = 1u << 20;
        e[i].pad = 0;
    }
    CHECK(c_pool(VC_POOL_GIVE, 3, e, 2) == VR_OK && guest_bytes() == 2ull << 20);   /* any chunk index, not only the next one */
    GSET(release_stuck, 1);
    GSET(pool_busy, -1);                                                                /* the chunk is still in use: TAKE answers EBUSY */
    CHECK(pthread_create(&th, NULL, release_unstick, NULL) == 0);
    t0 = now_ns();
    gpu_down();
    pthread_join(th, NULL);
    CHECK(now_ns() - t0 >= 500ll * 1000000 && G.releases >= 2 && guest_bytes() == 0 && srv_mapped() == 0);   /* asked again until the server proved it */
    check_baseline("guest-teardown-late");
}

/* ---- tickets: blobs whose program does not wait for the answer (kernel/drivers/gpu/drm/virtio/virtgpu_tickets.c) ---- */
struct tk { u32 ids[64], n, units; };

static struct vreq tk_create(u32 ctx, u32 res, u32 flags, u32 blob_id, const struct ment *e, u32 ticket)
{
    struct { struct vh h; u32 res, mem, flags, nr; u64 blob_id, size; } c;

    mkh(&c.h, VC_BLOB, 0, ticket, ctx, 0);
    c.res = res; c.mem = 2; c.flags = flags | 0x80000000u | (ticket != 0 ? 0x40000000u : 0); c.nr = 1; c.blob_id = blob_id; c.size = e->len;
    return vg_post(&c, sizeof(c), e, sizeof(*e), 40);
}

/* The answer of a create: {server id, n, first, units}; its new tickets go to t.  The id, 0 = refused. */
static u32 tk_answer(struct tk *t, const struct vreq *r)
{
    u32 a[4];

    if (resp_type(r) != VR_OK)
        return 0;
    memcpy(a, r->resp + sizeof(struct vh), sizeof(a));
    CHECK(t->n + a[1] <= 64);
    for (u32 i = 0; i < a[1] && t->n < 64; i++)
        t->ids[t->n++] = a[2] + i;
    t->units += a[3];
    return a[0];
}

static u32 tk_take(struct tk *t, u32 units)
{
    if (t->n == 0 || t->units < units)
        return 0;
    t->units -= units;
    return t->ids[--t->n];
}

static void tk_up(struct gcfg *gc)
{
    g_srv_tickets = 1;
    virgl_up(gc);
    g_srv_tickets = 0;
    __atomic_store_n(&gpu_staging, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.runs_support, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&S.import_support, 1, __ATOMIC_SEQ_CST);
    CHECK(gpu_up(gc) == 0);
    CHECK(c_ctx_create(1, 4) == VR_OK);
}

/* A program sends eight buffers, each with the stream that follows it, without an answer to any of them, and a desktop program uses the last one at once.  The server gets every stream after the buffer
 * before it and before the next one, and the desktop program's attach after the buffer was made, its frame after that.  Others are served meanwhile.  Then the order model with such a server. */
static void test_blob_tickets_order(void)
{
    enum { N = 8 };
    struct gcfg gc = GC_DEFAULT;
    struct tk t = { .n = 0 };
    struct vreq c[N], a[N], s[N], ga, gs_;
    struct ment e = { .len = 65536 };
    static u32 gl[14];
    u32 ids[N + 1], id[N], srv, n = 0, used, stage = 0, made = 0, imported = 0, drawn = 0;
    int glconn = -1;
    long long t0;
    u8 *buf;

    tk_up(&gc);
    CHECK(c_ctx_create(31, 2) == VR_OK);
    CHECK(virgl_create(90, SF_XRGB, 16, 8) == VR_OK && virgl_attach_runs_n(90, ram_alloc(4096, 4096), 1, 16 * 8 * 4) == VR_OK && c_res(VC_ATTACH, 31, 90) == VR_OK);
    virgl_stream_cmd(gl, 90, 0, 0, 16, 8, 16 * 4, 0, 1);
    buf = ram_alloc((N + 1) * 65536, GUEST_UNIT);
    e.addr = (u64)(unsigned long)buf;
    c[0] = tk_create(1, 200, 0, 0x5c0000ff, &e, 0);
    CHECK(vg_wait(&c[0], &used, 8000) == 0 && tk_answer(&t, &c[0]) != 0 && t.n == 64 && t.units == 4096);

    GSET(pages_delay_ms, 40);
    for (u32 k = 0; k < N; k++) {
        const u32 w = 0x5d000000u | k;

        e.addr += 65536;
        id[k] = tk_take(&t, 1);
        c[k] = tk_create(1, 201 + k, 2 /* SHAREABLE */, 0x5c000000u | k, &e, id[k]);
        a[k] = c_res_post(VC_ATTACH, 1, 201 + k);
        s[k] = c_submit_post(1, 0, 0, 0, &w, 4, 4, 1);
    }
    ga = c_res_post(VC_ATTACH, 31, 200 + N);
    gs_ = c_submit_post(31, 0, 0, 0, gl, sizeof(gl), sizeof(gl), 1);
    t0 = now_ns();
    CHECK(c_ctx_create(5, 4) == VR_OK && now_ns() - t0 < 160000000ll && !vq_done(0, c[N - 1].head));
    for (u32 k = 0; k < N; k++) {
        CHECK(model_answer(&c[k]) == VR_OK && (srv = tk_answer(&t, &c[k])) == id[k]);
        CHECK(model_answer(&a[k]) == VR_OK && model_answer(&s[k]) == VR_OK);
    }
    CHECK(model_answer(&ga) == VR_OK && model_answer(&gs_) == VR_OK && t.n == 64 && t.units == 4096);
    CHECK(gs().ctx_lost == 0 && guest_bytes() == (N + 1) * 65536 && srv_mapped() == (N + 1) * 65536);
    pthread_mutex_lock(&S.mu);
    for (int l = 0; l < S.nlog; l++) {
        const struct srv_log *L = &S.log[l];

        if (L->cmd == 0x12A && L->w[4] >> 8 == 0x5c0000u && (L->w[4] & 0xffu) < N) {
            CHECK(L->w[4] == (0x5c000000u | stage / 2) && stage % 2 == 0 && L->w[6] == id[stage / 2]);
            stage++;
            made += L->w[4] == (0x5c000000u | (N - 1));
        } else if (L->cmd == 0x100) {
            CHECK(made == 1 && L->w[0] == id[N - 1]);
            imported++;
            glconn = L->conn;
        } else if (L->cmd == 24 && L->conn == glconn) {
            drawn++;
        } else if (L->cmd == 24) {
            for (u32 i = 0; i < L->len; i++)
                if (L->w[i] >> 24 == 0x5du) {
                    CHECK((L->w[i] & 0xffu) == stage / 2 && stage % 2 == 1);
                    stage++;
                }
        }
    }
    pthread_mutex_unlock(&S.mu);
    CHECK(stage == 2 * N && imported == 1 && drawn == 1);
    GSET(pages_delay_ms, 0);
    CHECK(c_res(VC_DETACH, 31, 200 + N) == VR_OK);
    for (u32 k = 0; k <= N; k++)
        CHECK(c_res(VC_UNREF, 0, 200 + k) == VR_OK);
    proofs_wait(ids, &n, N + 1, 3000);
    CHECK(n == N + 1 && guest_bytes() == 0 && srv_mapped() == 0);
    CHECK(c_ctx_destroy(1) == VR_OK && c_ctx_destroy(5) == VR_OK && c_ctx_destroy(31) == VR_OK);
    gpu_down();
    check_baseline("blob-tickets-order");

    g_srv_tickets = 1;
    test_venus_order_model();
    g_srv_tickets = 0;
}

/* A refusal: without a ticket it is that create's answer and the program goes on; with one the program may use the buffer already, so its context ends, and what it sent behind it fails without reaching the
 * server.  Pages the server did not map are the guest's in every case.  A ticket nobody gave is refused. */
static void test_blob_tickets_refused(void)
{
    struct gcfg gc = GC_DEFAULT;
    struct tk t = { .n = 0 };
    struct vreq q[4];
    struct ment e = { .len = 65536 };
    const u32 w = 0x5d000001u;
    u32 used;
    u8 *buf;

    tk_up(&gc);
    buf = ram_alloc(4 * 65536, GUEST_UNIT);
    e.addr = (u64)(unsigned long)buf;
    GSET(create_status, ENOMEM);
    q[0] = tk_create(1, 300, 0, 9, &e, 0);
    CHECK(vg_wait(&q[0], &used, 8000) == 0 && resp_type(&q[0]) == VR_OOM && gs().ctx_lost == 0 && guest_bytes() == 0);
    q[0] = tk_create(1, 301, 0, 9, &e, 0);
    CHECK(vg_wait(&q[0], &used, 8000) == 0 && tk_answer(&t, &q[0]) != 0 && t.n == 64);
    GSET(pages_delay_ms, 50);
    GSET(create_status, ENOMEM);
    e.addr += 65536;
    q[0] = tk_create(1, 302, 0, 0x5c0002, &e, tk_take(&t, 1));
    e.addr += 65536;
    q[1] = tk_create(1, 303, 0, 0x5c0003, &e, tk_take(&t, 1));
    q[2] = c_submit_post(1, 0, 0, 0, &w, 4, 4, 1);
    CHECK(model_answer(&q[0]) == VR_OOM && model_answer(&q[1]) == VR_BAD_CTX && model_answer(&q[2]) != VR_OK);
    GSET(pages_delay_ms, 0);
    CHECK(gs().ctx_lost == 1 && guest_bytes() == 65536 && srv_count(-1, 0x12A) == 3);
    q[0] = tk_create(1, 304, 0, 9, &e, 0);
    CHECK(vg_wait(&q[0], &used, 8000) == 0 && resp_type(&q[0]) == VR_BAD_CTX);
    CHECK(c_ctx_destroy(1) == VR_OK && c_ctx_create(2, 4) == VR_OK);
    q[0] = tk_create(2, 305, 0, 9, &e, 0x80001234u);
    CHECK(vg_wait(&q[0], &used, 8000) == 0 && resp_type(&q[0]) == VR_BAD_PARAM && guest_bytes() == 65536);
    CHECK(c_ctx_destroy(2) == VR_OK);
    gpu_down();
    CHECK(guest_bytes() == 0);
    check_baseline("blob-tickets-refused");
}

static int tk_answered(const struct vreq *r)
{
    vq_reap(0);
    return g_vq[0].turn[r->head] != r->turn;
}

/* A level of a game: 4,400 buffers, each followed by its attach and a stream, `work_us` of the program's own work between two of them, at a server that takes 150 us or more for each.  The time the program
 * spends per create, in us: with `ahead` as virtgpu_tickets.c does it, else waiting for each answer.  *worst: the longest. */
static double tk_level(int ahead, int work_us, double *worst)
{
    enum { N = 4400, WIN = 64 };
    static struct { struct vreq create, attach, stream; } slot[WIN];
    static u32 ids[N + 64];
    struct gcfg gc = GC_DEFAULT;
    struct tk t = { .n = 0 };
    struct ment e = { .len = 65536 };
    const u32 w = 0x5d000000u;
    long long total = 0, most = 0;
    u32 n = 0, seen = 0, bad = 0;                        /* seen: the creates whose answers were read */

    tk_up(&gc);
    e.addr = (u64)(unsigned long)ram_alloc(65536, GUEST_UNIT);
    GSET(pages_delay_us, 150);
    for (u32 i = 0; i < N + WIN; i++) {
        const u32 k = i % WIN;
        u32 ticket = 0;
        long long t0, dt;

        if (i >= WIN) {                                  /* the buffer of WIN creates ago is freed */
            for (; seen <= i - WIN; seen++)
                bad += model_answer(&slot[seen % WIN].create) != VR_OK || tk_answer(&t, &slot[seen % WIN].create) == 0;
            bad += model_answer(&slot[k].attach) != VR_OK || model_answer(&slot[k].stream) != VR_OK || c_res(VC_UNREF, 0, 1000 + i - WIN) != VR_OK;
        }
        if (i >= N)
            continue;
        t0 = now_ns();
        while (ahead) {
            for (; seen < i && tk_answered(&slot[seen % WIN].create); seen++)
                bad += tk_answer(&t, &slot[seen % WIN].create) == 0;
            if ((ticket = tk_take(&t, 1)) != 0 || seen == i)
                break;                                   /* (no ticket and no answer to come: this one waits) */
            sched_yield();
        }
        slot[k].create = tk_create(1, 1000 + i, 0, 9, &e, ticket);
        if (ticket == 0) {
            while (!tk_answered(&slot[k].create))
                sched_yield();
            bad += tk_answer(&t, &slot[k].create) == 0;
            seen = i + 1;
            if (!ahead)
                t.n = 0;
        }
        dt = now_ns() - t0;
        total += dt;
        most = dt > most ? dt : most;
        slot[k].attach = c_res_post(VC_ATTACH, 1, 1000 + i);
        slot[k].stream = c_submit_post(1, 0, 0, 0, &w, 4, 4, 1);
        for (t0 = now_ns() + work_us * 1000ll; now_ns() < t0;)
            sched_yield();
    }
    CHECK(bad == 0 && gs().ctx_lost == 0);
    proofs_wait(ids, &n, N, 5000);
    CHECK(n == N && guest_bytes() == 0 && srv_mapped() == 0);
    CHECK(c_ctx_destroy(1) == VR_OK);
    gpu_down();
    check_baseline("blob-tickets-time");
    *worst = (double)most / 1000.0;
    return (double)total / N / 1000.0;
}

static void test_blob_tickets_time(void)
{
    double w0, w1, w2, w3;
    const double wait = tk_level(0, 400, &w0), ahead = tk_level(1, 400, &w1), burst0 = tk_level(0, 0, &w2), burst1 = tk_level(1, 0, &w3);

    fprintf(stderr, "4400 creates, us per create (longest): waiting for the answer %.1f (%.0f), with tickets %.1f (%.0f); without work between them %.1f (%.0f) and %.1f (%.0f)\n",
            wait, w0, ahead, w1, burst0, w2, burst1, w3);
    CHECK(ahead * 4 < wait);
}
