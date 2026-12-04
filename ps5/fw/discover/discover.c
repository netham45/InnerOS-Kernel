#define _POSIX_C_SOURCE 200809L
#include "fwcache.h"
#include "fwscan.h"
#include "fw_contract.h"
#include "ps5_fw_ids.h"
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#ifdef DISCOVER_HOST
#include <sys/mman.h>
#else
#include <ps5/kernel.h>
extern int sceKernelGetMainSocId(void);
#endif

#define PAGE 4096u
#define LIMIT (128u*1024u*1024u)
struct fw_recipe { const char *name; const unsigned char *json; size_t size; };
extern const struct fw_recipe fw_recipes[];
extern const size_t fw_recipe_count, fw_registry_size;
extern const unsigned char fw_registry[];
extern const char fw_recipe_digest[];

/* <cache-dir>/last-run.json is rewritten atomically when every run ends,
 * including failures that never reach a cache entry: the launcher's proof
 * that discovery ran and what it concluded. */
static char g_err[256], g_key[65], g_entry[1024], g_state[80];
static const char *g_out;
#define FAIL(...) (snprintf(g_err,sizeof(g_err),__VA_ARGS__),fprintf(stderr,"%s\n",g_err))
static void note_entry(const char *key,const char *path,const char *state){
    snprintf(g_key,sizeof(g_key),"%s",key);snprintf(g_entry,sizeof(g_entry),"%s",path);
    snprintf(g_state,sizeof(g_state),"%s",state?state:"");
}
static size_t json_string(char *out,size_t cap,const char *s){
    size_t n=0;
    if(!*s){if(cap>4)memcpy(out,"null",5);return 4;}
    if(n+1<cap)out[n]='"';n++;
    for(;*s;s++){unsigned char c=(unsigned char)*s;
        if(c=='"'||c=='\\'){if(n+2<cap){out[n]='\\';out[n+1]=(char)c;}n+=2;}
        else if(c<32){if(n+6<cap)snprintf(out+n,7,"\\u%04x",c);n+=6;}
        else{if(n+1<cap)out[n]=(char)c;n++;}}
    if(n+1<cap)out[n]='"';n++;
    if(n<cap)out[n]=0;return n;
}
static void last_run(const char *dir,int rc){
    if(!dir)return;
    if(rc&&!g_err[0]){
        if(g_state[0])snprintf(g_err,sizeof(g_err),"cache entry state %s; see the entry's report",g_state);
        else snprintf(g_err,sizeof(g_err),"discovery failed (exit %d)",rc);
    }
    char key[160],entry[2200],state[200],err[1600],body[4400],path[1100],tmp[1200];
    if(json_string(key,sizeof(key),g_key)>=sizeof(key)||json_string(entry,sizeof(entry),g_entry)>=sizeof(entry)||
       json_string(state,sizeof(state),g_state)>=sizeof(state)||json_string(err,sizeof(err),g_err)>=sizeof(err))return;
    int n=snprintf(body,sizeof(body),
        "{\"schema\":1,\"finished_unix\":%lld,\"pid\":%ld,\"exit\":%d,\"key\":%s,\"entry\":%s,\"state\":%s,\"error\":%s}\n",
        (long long)time(NULL),(long)getpid(),rc,key,entry,state,err);
    if(n<0||(size_t)n>=sizeof(body)||snprintf(path,sizeof(path),"%s/last-run.json",dir)>=(int)sizeof(path)||
       snprintf(tmp,sizeof(tmp),"%s.tmp.XXXXXX",path)>=(int)sizeof(tmp))return;
    mkdir(dir,0755);
    int fd=mkstemp(tmp);if(fd<0)return;
    int ok=write(fd,body,(size_t)n)==n&&!fsync(fd);
    if(close(fd))ok=0;
    if(ok&&!rename(tmp,path)){int d=open(dir,O_RDONLY|O_DIRECTORY);if(d>=0){fsync(d);close(d);}}
    else unlink(tmp);
}

/* Bootstrap follows the SDK's own kernel_proc_getpaddr: struct pmap is
 * embedded in struct vmspace at KERNEL_OFFSET_VMSPACE_VM_PMAP (no pointer to
 * follow), and pm_pml4/pm_cr3 sit at pmap+0x20/+0x28. These are a bootstrap
 * assumption, not silently a firmware ID; the derived direct map must be
 * canonical and the resolved pmap IDs must confirm +0x20/+0x28. */
#ifndef DISCOVER_HOST
static int kread(uint64_t addr,void *out,size_t size){return kernel_copyout((intptr_t)addr,out,size)==0;}
static int qword(uint64_t addr,uint64_t *v){return kread(addr,v,sizeof(*v));}
static int entry(uint64_t dmap,uint64_t table,unsigned index,uint64_t *out){
    if(table>UINT64_MAX-dmap-(uint64_t)index*8)return 0;
    return qword(dmap+table+(uint64_t)index*8,out);
}
/* -1: page-table read failed (never silently treat as absent), 0: unmapped. */
static int mapped(uint64_t va,uint64_t dmap,uint64_t cr3,uint64_t *flags){
    uint64_t e;
    if(!entry(dmap,cr3&0x000ffffffffff000ULL,(unsigned)((va>>39)&511),&e))return -1;
    if(!(e&1))return 0;
    if(!entry(dmap,e&0x000ffffffffff000ULL,(unsigned)((va>>30)&511),&e))return -1;
    if(!(e&1))return 0;
    if(e&(1u<<7)){*flags=e;return 1;}
    if(!entry(dmap,e&0x000ffffffffff000ULL,(unsigned)((va>>21)&511),&e))return -1;
    if(!(e&1))return 0;
    if(e&(1u<<7)){*flags=e;return 1;}
    if(!entry(dmap,e&0x000ffffffffff000ULL,(unsigned)((va>>12)&511),&e))return -1;
    if(!(e&1))return 0;
    *flags=e;return 1;
}
static int snapshot(uint64_t base,unsigned char **image,unsigned char **pages,
                    size_t *size,size_t *text_end,char *reason,size_t whylen){
    uint64_t proc=(uint64_t)kernel_get_proc(0),vmspace=0,pmap=0,pml4=0,cr3=0;
    if(!proc||!qword(proc+(uint64_t)KERNEL_OFFSET_PROC_P_VMSPACE,&vmspace)||!vmspace||
       !(pmap=vmspace+(uint64_t)KERNEL_OFFSET_VMSPACE_VM_PMAP)||
       !qword(pmap+0x20,&pml4)||!qword(pmap+0x28,&cr3)||!cr3||pml4<cr3||
       ((pml4-cr3)>>47)!=0x1ffffULL||(cr3&0xfffULL)){
        snprintf(reason,whylen,"pmap bootstrap failure: SDK proc/vmspace offsets, embedded pmap+0x20/+0x28 "
                 "(pml4=0x%llx cr3=0x%llx)",(unsigned long long)pml4,(unsigned long long)cr3);return 0;
    }
    uint64_t dmap=pml4-cr3;unsigned char *mem=calloc(1,LIMIT),*bitmap=calloc(1,LIMIT/PAGE);
    if(!mem||!bitmap){snprintf(reason,whylen,"allocation failure: 128 MiB image bound and page bitmap");free(mem);free(bitmap);return 0;}
    size_t last=0,te=0;int saw_text=0;
    /* Conservative 128 MiB address envelope. No unmapped page is copied;
     * retain holes in the bitmap and trim the image after its final mapped
     * page. If mappings reach the cap, we cannot prove the envelope. */
    for(size_t offset=0;offset<LIMIT;offset+=PAGE){uint64_t flags;
        int state=mapped(base+offset,dmap,cr3,&flags);
        if(state<0){snprintf(reason,whylen,"page-table read failed at raw 0x%zx",offset);goto fail;}
        if(!state){if(offset<PAGE){snprintf(reason,whylen,"text base unmapped");goto fail;}continue;}
        if(!te&&(flags&(1ULL<<63))&&saw_text)te=offset;
        if(!(flags&(1ULL<<63)))saw_text=1;
        if(!kread(base+offset,mem+offset,PAGE)){snprintf(reason,whylen,"mapped page unreadable at raw 0x%zx",offset);goto fail;}
        bitmap[offset/PAGE]=1;last=offset+PAGE;
    }
    if(!te||te<0x100000||last==LIMIT){snprintf(reason,whylen,"text/data envelope cannot be established within 128 MiB");goto fail;}
    *image=mem;*pages=bitmap;*size=last;*text_end=te;
    snprintf(reason,whylen,"bootstrap: SDK proc/vmspace offsets and pmap+0x20/+0x28; NX transition 0x%zx; mapped pages only; 128 MiB upper bound",te);
    return 1;
fail:free(mem);free(bitmap);return 0;
}
#endif
static void masked_text_digest(unsigned char *img,size_t text,size_t size,uint64_t base,char digest[65]){
    /* Hash a scratch text copy; retain original bytes for the engine. */
    unsigned char *snapshot=malloc(text);if(!snapshot){digest[0]=0;return;}
    memcpy(snapshot,img,text);
    for(size_t at=0;at+8<=text;at+=8){
        uint64_t p;memcpy(&p,snapshot+at,8);
        if(p>=base&&p-base<size)memset(snapshot+at,0,8);
    }
    fwscan_sha256(snapshot,text,digest);free(snapshot);
}
/* Build identity from the copied image on both platforms; sysctl output is
 * not interchangeable with the bytes pinned in the cache key. */
static int build_string(const unsigned char *img,size_t size,char out[160]){
    for(size_t i=0;i+30<size;i++){
        if(img[i]!='r'||img[i+1]<'0'||img[i+1]>'9')continue;
        size_t j=i+1;while(j<i+12&&img[j]>='0'&&img[j]<='9')j++;
        if(j==i+1||j+10>=size||memcmp(img+j,"/releases/",10))continue;
        size_t n=0;while(n<158&&i+n<size&&img[i+n]>=32&&img[i+n]<127)n++;
        if(n<22||n>=158)continue;memcpy(out,img+i,n);out[n]=0;return 1;
    }
    return 0;
}
static void sanitize_build(char *s){
    for(;*s;s++)if((unsigned char)*s<32||*s=='"'||*s=='\\')*s='_';
}
static int directory(const char *path){char *tmp=malloc(strlen(path)+1);if(!tmp)return -1;strcpy(tmp,path);
    for(char *p=tmp+1;*p;p++){if(*p=='/'){*p=0;if(mkdir(tmp,0755)&&errno!=EEXIST){free(tmp);return -1;}*p='/';}}
    free(tmp);return 0;}
static int expected_offset(const char *report,const char *id,uint64_t expected){
    char needle[100];snprintf(needle,sizeof(needle),"\"%s\":{\"status\":\"resolved\",\"value\":\"0x",id);
    const char *p=strstr(report,needle);if(!p)return 0;p+=strlen(needle);
    char *end;unsigned long long value=strtoull(p,&end,16);
    return end!=p&&*end=='"'&&value==expected;
}
#ifndef DISCOVER_HOST
/* Without a text snapshot the normal key cannot be computed. Use a distinct
 * diagnostic-only identity with an explicitly unavailable digest; its state
 * can never be verified or consumed by the loader. */
static int bootstrap_failure(uint32_t fw,uint32_t soc,const char *why){
    char build[160]="unavailable",identity[640],key[65],path[1024];
    /* A failed bootstrap cannot safely read the image's build string. */
    int n=snprintf(identity,sizeof(identity),
        "{\"firmware\":\"0x%08x\",\"soc_id\":\"0x%08x\",\"build\":\"%s\",\"masked_text_sha256\":\"unavailable\",\"recipes_sha256\":\"%s\",\"id_set_sha256\":\"%s\",\"kimports_version\":%u,\"kabi_version\":%u,\"table_schema\":1}",
        fw,soc,build,fw_recipe_digest,PS5_FW_ID_SET_SHA256,LKL_KIMPORTS_VERSION,LKL_KABI_VERSION);
    if(n<0||(size_t)n>=sizeof(identity))return -1;
    fwscan_sha256((const unsigned char *)identity,(size_t)n,key);
    if(snprintf(path,sizeof(path),"/data/inneros/core/fw/%s.json",key)>=(int)sizeof(path)||directory(path))return -1;
    fwcache *cache=fwcache_open(path,key,identity,"{}","[]");if(!cache)return -1;
    int rc=!strcmp(fwcache_state(cache),"discovering")?fwcache_discovered(cache,0,why):0;
    note_entry(key,path,fwcache_state(cache));
    fwcache_close(cache);return rc;
}
#endif
static int resolve(unsigned char *img,const unsigned char *pages,size_t size,size_t text,uint64_t base,
                   uint32_t fw,uint32_t soc,const char *out,const char *bootstrap){
    char text_hash[65],image_hash[65],key[65],build[160];
    if(!build_string(img,size,build)){FAIL("no build string from kernel image");return 1;}
    sanitize_build(build);
    fwscan_sha256(img,size,image_hash);
    fwscan *scan=fwscan_init(img,size,base,text,text);
    if(!scan){FAIL("invalid image envelope");return 1;}
    if((pages&&fwscan_pages(scan,pages,(size+PAGE-1)/PAGE,PAGE))||fwscan_env(scan,"firmware",fw)||
       fwscan_env(scan,"soc_id",soc)){FAIL("scanner setup: %s",fwscan_error(scan));fwscan_free(scan);return 1;}
    for(size_t i=0;i<fw_recipe_count;i++)if(fwscan_load(scan,(const char *)fw_recipes[i].json,fw_recipes[i].size)){
        FAIL("recipe %s: %s",fw_recipes[i].name,fwscan_error(scan));fwscan_free(scan);return 1;}
    if(fwscan_registry(scan,(const char *)fw_registry,fw_registry_size)||fwscan_resolve(scan)){
        FAIL("scan: %s",fwscan_error(scan));fwscan_free(scan);return 1;}
    char *report=fwscan_emit(scan,image_hash);fwscan_free(scan);
    if(!report){FAIL("resolution report allocation failed");return 1;}
    int pmap_ok=expected_offset(report,"ps5.off.pmap.pm_pml4",0x20)&&
                expected_offset(report,"ps5.off.pmap.pm_cr3",0x28);
    masked_text_digest(img,text,size,base,text_hash);
    if(!text_hash[0]){FAIL("masked text digest allocation failed");free(report);return 1;}
    char material[640];int n=snprintf(material,sizeof(material),
        "{\"firmware\":\"0x%08x\",\"soc_id\":\"0x%08x\",\"build\":\"%s\",\"masked_text_sha256\":\"%s\",\"recipes_sha256\":\"%s\",\"id_set_sha256\":\"%s\",\"kimports_version\":%u,\"kabi_version\":%u,\"table_schema\":1}",
        fw,soc,build,text_hash,fw_recipe_digest,PS5_FW_ID_SET_SHA256,LKL_KIMPORTS_VERSION,LKL_KABI_VERSION);
    if(n<0||(size_t)n>=sizeof(material)){FAIL("cache identity too long");free(report);return 1;}
    fwscan_sha256((const unsigned char *)material,(size_t)n,key);
    char path[1024];if(snprintf(path,sizeof(path),"%s/%s.json",out,key)>=(int)sizeof(path)||directory(path)){
        FAIL("cannot make cache directory %s",out);free(report);return 1;}
    fwcache *cache=fwcache_open(path,key,material,"{}","[]");
    if(!cache){FAIL("cannot open cache entry %s (unreadable, malformed or identity changed)",path);free(report);return 1;}
    int go=strstr(report,"\"go\":true")!=NULL&&pmap_ok;
    /* A reference applies to the same firmware, SoC and kernel build. The
     * masked text digest is NOT part of the match: the live text can differ
     * from the dump the reference came from (runtime patches, a different
     * mapped extent), and the value-by-value comparison below is the actual
     * safety check. The digest outcome is still recorded in the report. */
    const struct fw_reference *reference=NULL;
    char note[768]="";
    for(size_t i=0;i<fw_reference_count;i++){
        const struct fw_reference *r=&fw_references[i];
        if(r->firmware!=fw)continue;
        if(r->soc_id!=soc){snprintf(note,sizeof(note),"; reference %s not applied: soc_id 0x%08x differs from 0x%08x",r->name,soc,r->soc_id);continue;}
        if(strcmp(r->build,build)){snprintf(note,sizeof(note),"; reference %s not applied: build \"%s\" differs from \"%s\"",r->name,build,r->build);continue;}
        reference=r;
        snprintf(note,sizeof(note),"; reference %s applies; masked text sha256 %s %s",r->name,text_hash,
                 strcmp(r->masked_text_sha256,text_hash)?"differs from the reference dump":"equals the reference dump");
        break;
    }
    if(!reference&&!note[0])snprintf(note,sizeof(note),"; no reference for firmware 0x%08x",fw);
    char detail[1100];snprintf(detail,sizeof(detail),"%s%s",bootstrap,note);
    const char *state=fwcache_state(cache);
    if(strcmp(state,"discovering")&&strcmp(state,"discovered")){
        int ready=!strcmp(state,"verified");
        note_entry(key,path,state);
        printf("%s\n",path);fwcache_close(cache);free(report);return ready?0:1;
    }
    int rc=0;
    if(!strcmp(state,"discovering")){
        rc=fwcache_resolution(cache,report);
        char *failure=go?NULL:fwcache_discovery_report(cache);
        if(!rc)rc=fwcache_discovered(cache,go,
            go?detail:!pmap_ok?"pmap bootstrap +0x20/+0x28 not confirmed by resolved IDs":
            failure?failure:"discovery failed; see resolution report");
        free(failure);
    }
    if(!rc&&go&&reference){
        char *order=fwcache_reference_order(cache,reference);
        if(!order)rc=-1;
        else {rc=fwcache_order(cache,order);free(order);}
        if(!rc)rc=fwcache_begin(cache,0);
        if(!rc){
            char *compare_detail=NULL;
            int compared=fwcache_reference_compare(cache,reference,&compare_detail);
            if(compared<0)rc=-1;
            else {
                rc=fwcache_complete_reference(cache,0,compared==0,compare_detail);
                if(!rc&&compared==0)rc=fwcache_verified(cache);
                if(compared!=0&&rc==0)rc=1;
            }
            free(compare_detail);
        }
    }
    note_entry(key,path,fwcache_state(cache));
    /* Unverified but successful: say why no reference verified it. */
    if(!rc&&!strcmp(fwcache_state(cache),"discovered"))snprintf(g_err,sizeof(g_err),"%s",note+2);
    if(rc<0)FAIL("cache entry write failed");
    printf("%s\n",path);fwcache_close(cache);free(report);return rc?1:!go;
}
static int run(int argc,char **argv){
#ifdef DISCOVER_HOST
    const char *path=NULL,*out=NULL,*sidecar=NULL;uint64_t base=0,fw=0,soc=0,text=0;
    for(int i=1;i+1<argc;i+=2){const char *k=argv[i],*v=argv[i+1];uint64_t *slot=NULL;
        if(!strcmp(k,"--image"))path=v;else if(!strcmp(k,"--cache-dir"))out=v;
        else if(!strcmp(k,"--page-sidecar"))sidecar=v;
        else if(!strcmp(k,"--base"))slot=&base;else if(!strcmp(k,"--firmware"))slot=&fw;
        else if(!strcmp(k,"--soc-id"))slot=&soc;else if(!strcmp(k,"--text-end"))slot=&text;else return 2;
        if(slot){char *end;*slot=strtoull(v,&end,0);if(!v[0]||*end)return 2;}}
    if(!path||!out||!base||!fw||!text||argc%2==0)return 2;
    g_out=out;
    int fd=open(path,O_RDONLY);if(fd<0){perror(path);return 1;}struct stat st;
    if(fstat(fd,&st)||st.st_size<=0||(uint64_t)st.st_size>LIMIT||text>(uint64_t)st.st_size){close(fd);return 1;}
    size_t size=(size_t)st.st_size;unsigned char *mem=mmap(NULL,size,PROT_READ|PROT_WRITE,MAP_PRIVATE,fd,0);close(fd);
    if(mem==MAP_FAILED){perror("mmap");return 1;}
    unsigned char *pages=NULL;if(sidecar){int f=open(sidecar,O_RDONLY);if(f<0){munmap(mem,size);return 1;}
        struct stat ps;size_t count=(size+PAGE-1)/PAGE,prefix=(size_t)text/PAGE;
        pages=calloc(count,1);
        if(!pages||fstat(f,&ps)||ps.st_size<0){close(f);munmap(mem,size);free(pages);return 1;}
        size_t supplied=(size_t)ps.st_size,offset=0;
        if(supplied==count-prefix){memset(pages,1,prefix);offset=prefix;}
        else if(supplied!=count){close(f);munmap(mem,size);free(pages);return 1;}
        if(read(f,pages+offset,supplied)!=(ssize_t)supplied){close(f);munmap(mem,size);free(pages);return 1;}close(f);}
    int rc=resolve(mem,pages,size,(size_t)text,base,(uint32_t)fw,(uint32_t)soc,out,"host fake image backend");
    free(pages);munmap(mem,size);return rc;
#else
    (void)argc;(void)argv;uint32_t fw=kernel_get_fw_version(),soc=(uint32_t)sceKernelGetMainSocId();
    g_out="/data/inneros/core/fw";
    uint64_t base=(uint64_t)KERNEL_ADDRESS_TEXT_BASE;unsigned char *mem=NULL,*pages=NULL;
    size_t size=0,text=0;char bootstrap[256];
    if(!snapshot(base,&mem,&pages,&size,&text,bootstrap,sizeof(bootstrap))){
        int logged=bootstrap_failure(fw,soc,bootstrap);
        FAIL("discovery: %s (report %s)",bootstrap,logged?"write failed":"fsynced");
        return 1;
    }
    int rc=resolve(mem,pages,size,text,base,fw,soc,"/data/inneros/core/fw",bootstrap);
    free(mem);free(pages);return rc;
#endif
}
int main(int argc,char **argv){
    int rc=run(argc,argv);
    last_run(g_out,rc);
    return rc;
}
