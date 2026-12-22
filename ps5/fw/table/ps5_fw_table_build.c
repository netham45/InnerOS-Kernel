/* Loader-side JSON -> complete, validated wire table. Caller frees *out. */
#include "ps5_fw_table.h"
#include "../../../core/include/lkl_kimports.h"
#include "../../../core/include/lkl_kabi.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define NAME_ROW(id, name) name,
static const char *const names[PS5_FW_COUNT] = { PS5_FW_ID_NAMES(NAME_ROW) };
#define OPTIONAL_ROW(name, id) [name] = 1,
static const uint8_t optional[PS5_FW_COUNT] = { PS5_FW_OPTIONAL_IDS(OPTIONAL_ROW) };
#undef NAME_ROW

typedef struct { const char *p; size_t n; int child, next; char type; } Tok;
typedef struct { const char *p, *end; Tok *t; size_t n, cap; } Parser;
static void space(Parser *d) { while (d->p < d->end && (*d->p == ' ' || *d->p == '\r' || *d->p == '\n' || *d->p == '\t')) d->p++; }
static int add(Parser *d, char type, const char *p)
{
    if (d->n == d->cap) {
        size_t cap = d->cap ? d->cap * 2 : 128;
        if (cap > INT_MAX || cap < d->cap) return -1;
        Tok *v = realloc(d->t, cap * sizeof(*v));
        if (!v) return -1;
        d->cap = cap; d->t = v;
    }
    int i = (int)d->n++;
    d->t[i] = (Tok){ .p = p, .child = -1, .next = -1, .type = type };
    return i;
}
static int parse(Parser *d, unsigned depth)
{
    int i, prev = -1;
    const char *start;
    space(d);
    if (depth > 64 || d->p == d->end) return -1;
    start = d->p;
    char type = *d->p++;
    if (type == '{' || type == '[') {
        i = add(d, type, start);
        if (i < 0) return -1;
        space(d);
        while (d->p < d->end && *d->p != (type == '{' ? '}' : ']')) {
            int k = parse(d, depth + 1);
            if (k < 0 || (type == '{' && d->t[k].type != '"')) return -1;
            if (prev < 0) d->t[i].child = k; else d->t[prev].next = k;
            prev = k;
            if (type == '{') {
                space(d);
                if (d->p == d->end || *d->p++ != ':') return -1;
                k = parse(d, depth + 1);
                if (k < 0) return -1;
                d->t[prev].next = k; prev = k;
            }
            space(d);
            if (d->p < d->end && *d->p == ',') { d->p++; space(d); if (d->p == d->end || *d->p == '}' || *d->p == ']') return -1; }
            else if (d->p == d->end || *d->p != (type == '{' ? '}' : ']')) return -1;
        }
        if (d->p == d->end) return -1;
        d->p++; d->t[i].n = (size_t)(d->p - start);
        return i;
    }
    if (type == '"') {
        while (d->p < d->end) {
            if (*d->p == '\\') {
                d->p++;
                if (d->p == d->end) return -1;
                if (*d->p == 'u') {
                    if (d->end - d->p < 5) return -1;
                    for (int j = 1; j <= 4; j++) if (!((* (d->p + j) >= '0' && *(d->p + j) <= '9') ||
                        (*(d->p + j) >= 'a' && *(d->p + j) <= 'f') || (*(d->p + j) >= 'A' && *(d->p + j) <= 'F'))) return -1;
                    d->p += 5;
                } else d->p++;
            } else if (*d->p == '"') {
                d->p++;
                i = add(d, type, start);
                if (i >= 0) d->t[i].n = (size_t)(d->p - start);
                return i;
            } else if ((unsigned char)*d->p < 32) return -1;
            else d->p++;
        }
        return -1;
    }
    if (type != '-' && (type < '0' || type > '9') && type != 't' && type != 'f' && type != 'n') return -1;
    while (d->p < d->end && *d->p != ',' && *d->p != '}' && *d->p != ']' && *d->p != ' ' &&
           *d->p != '\r' && *d->p != '\n' && *d->p != '\t') d->p++;
    i = add(d, type, start);
    if (i >= 0) d->t[i].n = (size_t)(d->p - start);
    return i;
}
static int eq(const Tok *t, const char *s)
{
    size_t n = strlen(s);
    return t->type == '"' && t->n == n + 2 && !memcmp(t->p + 1, s, n);
}
static int field(const Parser *d, int obj, const char *key)
{
    if (obj < 0 || d->t[obj].type != '{') return -1;
    for (int k = d->t[obj].child; k >= 0; ) {
        int v = d->t[k].next;
        if (v < 0) return -1;
        if (eq(&d->t[k], key)) return v;
        k = d->t[v].next;
    }
    return -1;
}
static int number(const Tok *t, uint64_t *out)
{
    const char *p = t->p, *end = p + t->n;
    unsigned base = 10;
    uint64_t n = 0;
    if (t->type == '"') {
        p++; end--;
        if (end - p < 3 || p[0] != '0' || p[1] != 'x') return -1;
        p += 2; base = 16;
    }
    if (p == end) return -1;
    for (; p < end; p++) {
        unsigned x = (unsigned char)*p;
        if (x >= '0' && x <= '9') x -= '0';
        else if (base == 16 && x >= 'a' && x <= 'f') x = x - 'a' + 10;
        else return -1;
        if (x >= base || n > (UINT64_MAX - x) / base) return -1;
        n = n * base + x;
    }
    *out = n; return 0;
}
static int hexbyte(char a, char b)
{
    int hi = a >= '0' && a <= '9' ? a - '0' : a >= 'a' && a <= 'f' ? a - 'a' + 10 : -1;
    int lo = b >= '0' && b <= '9' ? b - '0' : b >= 'a' && b <= 'f' ? b - 'a' + 10 : -1;
    return hi < 0 || lo < 0 ? -1 : hi * 16 + lo;
}
static int digest_token(const Tok *t, uint8_t out[32])
{
    if (t->type != '"' || t->n != 66) return -1;
    for (unsigned i=0;i<32;i++) {
        int x=hexbyte(t->p[1+2*i],t->p[2+2*i]);
        if (x<0) return -1;
        out[i]=(uint8_t)x;
    }
    return 0;
}
/* SHA-256 for the canonical identity JSON (or test-only key JSON) bytes. */
static const uint32_t sha_k[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};
static uint32_t ror(uint32_t x, unsigned b) { return x >> b | x << (32 - b); }
static void sha_block(uint32_t h[8], const uint8_t p[64])
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4*i] << 24 | (uint32_t)p[4*i+1] << 16 | (uint32_t)p[4*i+2] << 8 | p[4*i+3];
    for (int i = 16; i < 64; i++) w[i] = (ror(w[i-2],17) ^ ror(w[i-2],19) ^ (w[i-2] >> 10)) + w[i-7] +
        (ror(w[i-15],7) ^ ror(w[i-15],18) ^ (w[i-15] >> 3)) + w[i-16];
    uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],z=h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1=z+(ror(e,6)^ror(e,11)^ror(e,25))+((e&f)^(~e&g))+sha_k[i]+w[i];
        uint32_t t2=(ror(a,2)^ror(a,13)^ror(a,22))+((a&b)^(a&c)^(b&c));
        z=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2;
    }
    h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;h[5]+=f;h[6]+=g;h[7]+=z;
}
static void sha256(const uint8_t *p, size_t n, uint8_t out[32])
{
    uint32_t h[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    size_t i=0;
    for (; n-i >= 64; i+=64) sha_block(h,p+i);
    uint8_t tail[128]={0}; size_t rem=n-i, total=rem+9 <= 64 ? 64 : 128;
    memcpy(tail,p+i,rem);tail[rem]=0x80;
    uint64_t bits=(uint64_t)n*8;
    for (int j=0;j<8;j++)tail[total-1-j]=(uint8_t)(bits>>(8*j));
    sha_block(h,tail);if(total==128)sha_block(h,tail+64);
    for(int j=0;j<8;j++)for(int k=0;k<4;k++)out[4*j+k]=(uint8_t)(h[j]>>(24-8*k));
}

int ps5_fw_table_build(const char *json, size_t json_bytes, uint8_t **out, size_t *out_bytes)
{
    Parser d={.p=json,.end=json ? json+json_bytes : NULL};
    int result=-1, root, ids, key, cache;
    uint8_t *pool=NULL,*table=NULL;
    uint8_t key_digest[32];
    size_t pool_size=0,pool_cap=0;
    uint64_t *values=NULL,firmware,soc;
    static const uint8_t id_digest[32]=PS5_FW_ID_SET_SHA256_BYTES;
    if (!json || !out || !out_bytes) return -1;
    *out=NULL;*out_bytes=0;
    root=parse(&d,0);space(&d);
    if (root != 0 || d.p != d.end || d.t[root].type != '{') goto done;
    cache=field(&d,root,"values");
    key=field(&d,root,"key");
    ids=cache>=0 ? cache : field(&d,root,"ids");
    int identity=cache>=0 ? field(&d,root,"identity") : key;
    int schema=field(&d,root,"schema"), fw=field(&d,identity,"firmware"), so=field(&d,identity,"soc_id");
    uint64_t version;
    if (ids<0 || d.t[ids].type!='{' || key<0 || identity<0 || d.t[identity].type!='{' ||
        schema<0 || number(&d.t[schema],&version) || version!=1 || fw<0 || so<0 ||
        number(&d.t[fw],&firmware) || firmware>UINT32_MAX ||
        number(&d.t[so],&soc) || soc>UINT32_MAX) goto done;
    if (cache>=0) {
        int state=field(&d,root,"state");
        int hash=field(&d,identity,"id_set_sha256");
        int text_hash=field(&d,identity,"masked_text_sha256");
        int recipes_hash=field(&d,identity,"recipes_sha256");
        int build=field(&d,identity,"build");
        int table_schema=field(&d,identity,"table_schema");
        int imports=field(&d,identity,"kimports_version");
        int abi=field(&d,identity,"kabi_version");
        uint8_t identity_digest[32], other_digest[32];
        if (state<0 || !eq(&d.t[state],"verified") || hash<0 || text_hash<0 ||
            recipes_hash<0 || build<0 || d.t[build].type!='"' || d.t[build].n<=2 ||
            table_schema<0 || imports<0 || abi<0 ||
            digest_token(&d.t[key],key_digest) ||
            digest_token(&d.t[hash],other_digest) ||
            memcmp(other_digest,id_digest,32) ||
            digest_token(&d.t[text_hash],other_digest) ||
            digest_token(&d.t[recipes_hash],other_digest)) goto done;
        sha256((const uint8_t *)d.t[identity].p,d.t[identity].n,identity_digest);
        if (memcmp(key_digest,identity_digest,32) ||
            number(&d.t[table_schema],&version) || version!=PS5_FW_TABLE_VERSION ||
            number(&d.t[imports],&version) || version!=LKL_KIMPORTS_VERSION ||
            number(&d.t[abi],&version) || version!=LKL_KABI_VERSION) goto done;
    } else {
        /* Engine test input: resolved.json with a key object (not a verified cache). */
        sha256((const uint8_t *)d.t[key].p,d.t[key].n,key_digest);
    }
    values=calloc(PS5_FW_COUNT,sizeof(*values));
    if (!values) goto done;
    for (unsigned i=0;i<PS5_FW_COUNT;i++) {
        int row=field(&d,ids,names[i]);
        int status=cache>=0 ? -1 : field(&d,row,"status");
        int val=cache>=0 ? row : field(&d,row,"value");
        if (row<0 || (cache<0 && (status<0 || !eq(&d.t[status],"resolved"))) || val<0) {
            if (!optional[i]) goto done;
            values[i]=PS5_FW_ABSENT;    /* the feature that needs it stays off */
            continue;
        }
        unsigned kind=ps5_fw_kinds[i];
        if (kind != PS5_FW_KIND_BYTES && kind != PS5_FW_KIND_CFI_ROUTE) {
            if (number(&d.t[val],&values[i])) goto done;
            continue;
        }
        size_t n;
        if (kind==PS5_FW_KIND_CFI_ROUTE) n=32;
        else {
            if (d.t[val].type!='"' || d.t[val].n < 2 || (d.t[val].n-2)%2) goto done;
            n=(d.t[val].n-2)/2;
        }
        if (n > ps5_fw_pool_limits[i] || n > PS5_FW_TABLE_MAX_POOL_ITEM ||
            pool_size > UINT32_MAX-n || pool_size >= (UINT64_C(1)<<48)) goto done;
        if (pool_size+n > pool_cap) {
            size_t cap=pool_cap ? pool_cap*2 : 256;
            while(cap<pool_size+n) { if (cap>SIZE_MAX/2) goto done; cap*=2; }
            uint8_t *p=realloc(pool,cap);if(!p)goto done;pool=p;pool_cap=cap;
        }
        values[i]=(uint64_t)pool_size | (uint64_t)n << 48;
        if (kind==PS5_FW_KIND_BYTES) {
            for(size_t j=0;j<n;j++) {
                int x=hexbyte(d.t[val].p[1+2*j],d.t[val].p[2+2*j]);
                if (x < 0) goto done;
                pool[pool_size+j] = (uint8_t)x;
            }
        } else {
            const char *const fields[]={"table","entries","thunk","landing"};
            if (d.t[val].type!='{') goto done;
            for(unsigned j=0;j<4;j++) {
                int v=field(&d,val,fields[j]);uint64_t x;
                if(v<0 || number(&d.t[v],&x))goto done;
                ps5_fw_put64(pool+pool_size+8*j,x);
            }
        }
        pool_size+=n;
    }
    /* Reject duplicates and unknown IDs rather than accepting an earlier
     * resolved row and silently ignoring a conflicting one. Only engine input
     * may carry non-registry helper IDs. */
    uint8_t seen[PS5_FW_COUNT] = {0};
    for (int k=d.t[ids].child;k>=0;) {
        int v=d.t[k].next,found=0;
        if (v<0) goto done;
        for (unsigned i=0;i<PS5_FW_COUNT;i++) {
            if (eq(&d.t[k],names[i])) {
                if (seen[i]++) goto done;
                found=1;
                break;
            }
        }
        if (!found && (cache>=0 || !(d.t[k].n>=4 && d.t[k].p[1]=='h' && d.t[k].p[2]=='.'))) goto done;
        k=d.t[v].next;
    }
    size_t total=PS5_FW_TABLE_HEADER_BYTES+8u*(size_t)PS5_FW_COUNT+pool_size;
    if(total>UINT32_MAX)goto done;
    table=calloc(1,total);if(!table)goto done;
    ps5_fw_put64(table,PS5_FW_TABLE_MAGIC);ps5_fw_put32(table+8,PS5_FW_TABLE_VERSION);
    ps5_fw_put32(table+12,(uint32_t)total);memcpy(table+16,id_digest,32);
    ps5_fw_put32(table+48,(uint32_t)firmware);ps5_fw_put32(table+52,(uint32_t)soc);
    memcpy(table+56,key_digest,32);
    ps5_fw_put32(table+88,PS5_FW_COUNT);ps5_fw_put32(table+92,(uint32_t)pool_size);
    for(unsigned i=0;i<PS5_FW_COUNT;i++)ps5_fw_put64(table+96+8u*i,values[i]);
    if(pool_size)memcpy(table+96+8u*PS5_FW_COUNT,pool,pool_size);
    if(ps5_fw_table_validate(table,total))goto done;
    *out=table;*out_bytes=total;table=NULL;result=0;
done:
    free(table);free(pool);free(values);free(d.t);
    return result;
}
