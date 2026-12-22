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
static char g_err[256], g_key[65], g_entry[1024], g_state[80], g_prev[200];
static const char *g_out;
/* Set when the console snapshot was bounded by preload_metadata; the
 * resolved ps5.const.kernel_image_bytes must then equal the image size. */
static int g_image_bounded;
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
/* Atomically replace <dir>/<name> (tmp + fsync + rename + directory fsync). */
static int write_atomic(const char *dir,const char *name,const char *body,size_t n){
    char path[1100],tmp[1200];
    if(snprintf(path,sizeof(path),"%s/%s",dir,name)>=(int)sizeof(path)||
       snprintf(tmp,sizeof(tmp),"%s.tmp.XXXXXX",path)>=(int)sizeof(tmp))return -1;
    mkdir(dir,0755);
    int fd=mkstemp(tmp);if(fd<0)return -1;
    size_t done=0;int ok=1;
    while(done<n){ssize_t written=write(fd,body+done,n-done);if(written<=0){ok=0;break;}done+=(size_t)written;}
    if(ok&&fsync(fd))ok=0;
    if(close(fd))ok=0;
    if(ok&&rename(tmp,path)==0){
        int d=open(dir,O_RDONLY|O_DIRECTORY);
        if(d<0)return -1;
        ok=fsync(d)==0;
        if(close(d))ok=0;
        return ok?0:-1;
    }
    unlink(tmp);return -1;
}
static void last_run(const char *dir,int rc){
    if(!dir)return;
    if(rc&&!g_err[0]){
        if(g_state[0])snprintf(g_err,sizeof(g_err),"cache entry state %s; see the entry's report",g_state);
        else snprintf(g_err,sizeof(g_err),"discovery failed (exit %d)",rc);
    }
    char key[160],entry[2200],state[200],err[1600],prev[600],body[5000];
    if(json_string(key,sizeof(key),g_key)>=sizeof(key)||json_string(entry,sizeof(entry),g_entry)>=sizeof(entry)||
       json_string(state,sizeof(state),g_state)>=sizeof(state)||json_string(err,sizeof(err),g_err)>=sizeof(err)||
       json_string(prev,sizeof(prev),g_prev)>=sizeof(prev))return;
    int n=snprintf(body,sizeof(body),
        "{\"schema\":1,\"finished_unix\":%lld,\"pid\":%ld,\"exit\":%d,\"key\":%s,\"entry\":%s,\"state\":%s,\"error\":%s,\"previous_unfinished\":%s}\n",
        (long long)time(NULL),(long)getpid(),rc,key,entry,state,err,prev);
    if(n>0&&(size_t)n<sizeof(body))write_atomic(dir,"last-run.json",body,(size_t)n);
}
/* A run that wedged the console leaves snapshot-progress naming its pid and
 * position but never writes last-run.json. The next run reports it. */
static void check_previous(const char *dir){
    char path[1100],buf[4096];long progress_pid=0,last_pid=0;size_t at=0,end=0;
    if(snprintf(path,sizeof(path),"%s/snapshot-progress",dir)>=(int)sizeof(path))return;
    int fd=open(path,O_RDONLY|O_CLOEXEC);if(fd<0)return;
    ssize_t n=read(fd,buf,sizeof(buf)-1);close(fd);if(n<=0)return;buf[n]=0;
    if(sscanf(buf,"pid %ld reading raw 0x%zx of 0x%zx",&progress_pid,&at,&end)!=3)return;
    if(snprintf(path,sizeof(path),"%s/last-run.json",dir)<(int)sizeof(path)&&(fd=open(path,O_RDONLY|O_CLOEXEC))>=0){
        n=read(fd,buf,sizeof(buf)-1);close(fd);
        if(n>0){buf[n]=0;const char *p=strstr(buf,"\"pid\":");if(p)last_pid=strtol(p+6,NULL,10);}
    }
    if(at!=end&&progress_pid!=last_pid)
        snprintf(g_prev,sizeof(g_prev),"discover pid %ld never finished: last progress raw 0x%zx of 0x%zx (see last-snapshot.json)",progress_pid,at,end);
}

#ifndef DISCOVER_HOST
static char g_layout_digest[65];
static size_t g_layout_digest_image;
static void masked_text_digest(unsigned char *img,size_t text,size_t size,uint64_t base,char digest[65]);
static int build_string(const unsigned char *img,size_t size,char out[160]);
static void sanitize_build(char *s);
/* Offsets are relative to the live SDK text base. A snapshot pointer is
 * emitted only after this run has fsynced last-snapshot.json. */
static int last_layout(uint64_t base,uint32_t fw,uint32_t soc,const unsigned char *mem,
                       size_t text,size_t image,size_t mapped,size_t readable,
                       const char *why,int snapshot_ready){
    char build[160]="",escaped_build[1000],escaped_why[1000],body[3200];
    char text_json[40]="null",image_json[40]="null",mapped_json[40]="null";
    if(text)snprintf(text_json,sizeof(text_json),"\"0x%zx\"",text);
    if(image)snprintf(image_json,sizeof(image_json),"\"0x%zx\"",image);
    if(mapped)snprintf(mapped_json,sizeof(mapped_json),"\"0x%zx\"",mapped);
    if(mem&&readable&&build_string(mem,readable,build))sanitize_build(build);
    if(mem&&text&&image&&g_layout_digest_image!=image){
        masked_text_digest((unsigned char *)mem,text,image,base,g_layout_digest);
        if(g_layout_digest[0])g_layout_digest_image=image;
    }
    if(json_string(escaped_build,sizeof(escaped_build),build)>=sizeof(escaped_build)||
       json_string(escaped_why,sizeof(escaped_why),why?why:"")>=sizeof(escaped_why))return -1;
    int n=snprintf(body,sizeof(body),
        "{\"schema\":1,\"firmware\":\"0x%08x\",\"soc_id\":\"0x%08x\",\"build\":%s,"
        "\"text_base\":\"0x%llx\",\"text_end\":%s,\"image_end\":%s,\"image_end_reason\":%s,"
        "\"mapped_end\":%s,\"masked_text_sha256\":%s%s%s,"
        "\"recipes_sha256\":\"%s\",\"id_set_sha256\":\"%s\",\"snapshot\":%s,"
        "\"pid\":%ld,\"written_unix\":%lld}\n",
        fw,soc,escaped_build,(unsigned long long)base,text_json,image_json,escaped_why,
        mapped_json,g_layout_digest[0]?"\"":"",g_layout_digest[0]?g_layout_digest:"null",
        g_layout_digest[0]?"\"":"",
        fw_recipe_digest,PS5_FW_ID_SET_SHA256,snapshot_ready?"\"last-snapshot.json\"":"null",
        (long)getpid(),(long long)time(NULL));
    return n>0&&(size_t)n<sizeof(body)?write_atomic(g_out,"last-layout.json",body,(size_t)n):-1;
}
#endif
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
/* -1: page-table read failed (never silently treat as absent), 0: unmapped.
 * *large is set for 1 GiB / 2 MiB leaves (their PAT bit is bit 12, not 7). */
static int mapped(uint64_t va,uint64_t dmap,uint64_t cr3,uint64_t *flags,int *large){
    uint64_t e;*large=1;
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
    *flags=e;*large=0;return 1;
}
/* Ordinary kernel memory is write-back: PWT, PCD and the PAT bit all clear.
 * Anything else is a device/special mapping and is never read. */
static int write_back(uint64_t e,int large){return !(e&(1ULL<<3))&&!(e&(1ULL<<4))&&!(e&(large?(1ULL<<12):(1ULL<<7)));}
enum { PG_ABSENT=0, PG_READ=1, PG_NX=2, PG_UC=4 };
/* Diagnostics survive a wedge: the page map is fsynced before any page is
 * read, and progress is fsynced every MiB while reading. */
static int snapshot_progress(int fd,size_t offset,size_t end){
    if(fd<0)return 0;
    char line[96];int n=snprintf(line,sizeof(line),"pid %ld reading raw 0x%zx of 0x%zx\n",(long)getpid(),offset,end);
    return n>0&&n<(int)sizeof(line)&&pwrite(fd,line,(size_t)n,0)==n&&
           ftruncate(fd,n)==0&&fsync(fd)==0;
}
static int snapshot(uint64_t base,uint32_t fw,uint32_t soc,unsigned char **image,unsigned char **pages,
                    size_t *size,size_t *text_end,char *reason,size_t whylen){
    size_t te=0,end=0,mapped_end=0,image_end=0;
    int text_ready=0,snapshot_ready=0;
    uint64_t proc=(uint64_t)kernel_get_proc(0),vmspace=0,pmap=0,pml4=0,cr3=0;
    if(!proc||!qword(proc+(uint64_t)KERNEL_OFFSET_PROC_P_VMSPACE,&vmspace)||!vmspace||
       !(pmap=vmspace+(uint64_t)KERNEL_OFFSET_VMSPACE_VM_PMAP)||
       !qword(pmap+0x20,&pml4)||!qword(pmap+0x28,&cr3)||!cr3||pml4<cr3||
       ((pml4-cr3)>>47)!=0x1ffffULL||(cr3&0xfffULL)){
        snprintf(reason,whylen,"pmap bootstrap failure: SDK proc/vmspace offsets, embedded pmap+0x20/+0x28 "
                 "(pml4=0x%llx cr3=0x%llx)",(unsigned long long)pml4,(unsigned long long)cr3);
        if(g_out)last_layout(base,fw,soc,NULL,0,0,0,0,reason,0);
        return 0;
    }
    uint64_t dmap=pml4-cr3;unsigned char *mem=calloc(1,LIMIT),*bitmap=calloc(1,LIMIT/PAGE),*kind=calloc(1,LIMIT/PAGE);
    char *map=malloc(32768);int progress=-1;
    if(!mem||!bitmap||!kind||!map){snprintf(reason,whylen,"allocation failure: 128 MiB image bound and page maps");goto fail;}
    if(!g_out){snprintf(reason,whylen,"snapshot diagnostics directory missing");goto fail;}
    if(mkdir(g_out,0755)&&errno!=EEXIST){snprintf(reason,whylen,"snapshot diagnostics directory creation failed: %s",strerror(errno));goto fail;}
    char path[1100];
    if(snprintf(path,sizeof(path),"%s/snapshot-progress",g_out)>=(int)sizeof(path)||
       (progress=open(path,O_WRONLY|O_CREAT|O_CLOEXEC,0644))<0){
        snprintf(reason,whylen,"snapshot progress open failed: %s",strerror(errno));goto fail;
    }
    if(!snapshot_progress(progress,0,LIMIT)){
        snprintf(reason,whylen,"snapshot progress fsync failed: %s",strerror(errno));goto fail;
    }
    int directory=open(g_out,O_RDONLY|O_DIRECTORY);
    if(directory<0){snprintf(reason,whylen,"snapshot directory open failed: %s",strerror(errno));goto fail;}
    int synced=fsync(directory),closed=close(directory);
    if(synced||closed){snprintf(reason,whylen,"snapshot directory fsync failed: %s",strerror(errno));goto fail;}
    /* Pass 1 reads page tables only (through the direct map), never the pages. */
    int saw_text=0;const char *stop="unmapped page after the text/data transition";
    for(size_t offset=0;offset<LIMIT;offset+=PAGE){uint64_t flags;int large;
        int state=mapped(base+offset,dmap,cr3,&flags,&large);
        if(state<0){snprintf(reason,whylen,"page-table read failed at raw 0x%zx",offset);goto fail;}
        if(!state)continue;
        kind[offset/PAGE]=(unsigned char)(PG_READ|((flags>>63)?PG_NX:0)|(write_back(flags,large)?0:PG_UC));
    }
    if(!(kind[0]&PG_READ)){snprintf(reason,whylen,"text base unmapped");goto fail;}
    /* The kernel image is the write-back run from the base. It ends at the
     * first unmapped page after the text/data (NX) transition, or at the first
     * non-write-back page. Nothing beyond the image is ever read. */
    for(size_t page=0;page<LIMIT/PAGE;page++){unsigned char k=kind[page];
        if(k&PG_UC){end=page*PAGE;stop="non-write-back (device) mapping";break;}
        if(!(k&PG_READ)){if(te){end=page*PAGE;break;}continue;}
        if(!te&&(k&PG_NX)&&saw_text)te=page*PAGE;
        if(!(k&PG_NX))saw_text=1;
        end=(page+1)*PAGE;
    }
    mapped_end=end;
    size_t cap=32768,used=(size_t)snprintf(map,cap,
        "{\"schema\":1,\"pid\":%ld,\"base\":\"0x%llx\",\"text_end\":\"0x%zx\",\"image_end\":\"0x%zx\",\"stop\":\"%s\",\"runs\":[",
        (long)getpid(),(unsigned long long)base,te,end,stop);
    for(size_t page=0,runs=0;page<LIMIT/PAGE;){size_t first=page;unsigned char k=kind[page];
        while(page<LIMIT/PAGE&&kind[page]==k)page++;
        if(!k)continue;
        if(used+128>cap){
            size_t next=cap*2;char *expanded=realloc(map,next);
            if(!expanded){snprintf(reason,whylen,"snapshot page-run allocation failed");goto fail;}
            map=expanded;cap=next;
        }
        used+=(size_t)snprintf(map+used,cap-used,"%s[\"0x%zx\",\"0x%zx\",\"%s%s\"]",
                               runs++?",":"",first*PAGE,page*PAGE,k&PG_NX?"nx":"x",k&PG_UC?"-uc":"");
    }
    memcpy(map+used,"]}\n",4);
    if(write_atomic(g_out,"last-snapshot.json",map,strlen(map))){
        snprintf(reason,whylen,"snapshot page-map fsync failed: %s",strerror(errno));goto fail;
    }
    snapshot_ready=1;
    if(!te||te<0x100000||end>=LIMIT){snprintf(reason,whylen,"text/data envelope cannot be established within 128 MiB (see last-snapshot.json)");goto fail;}
    /* Pass 2a reads the text (KNOWN_FACTS 58: kernel text is readable). */
    for(size_t offset=0;offset<te;offset+=PAGE){
        if(!(offset&0xfffff)&&!snapshot_progress(progress,offset,te)){
            snprintf(reason,whylen,"text progress fsync failed at raw 0x%zx: %s",offset,strerror(errno));goto fail;
        }
        if(!(kind[offset/PAGE]&PG_READ))continue;
        if(kind[offset/PAGE]&PG_UC){snprintf(reason,whylen,"non-write-back text page at raw 0x%zx",offset);goto fail;}
        if(!kread(base+offset,mem+offset,PAGE)){snprintf(reason,whylen,"mapped text page unreadable at raw 0x%zx",offset);goto fail;}
        bitmap[offset/PAGE]=1;
    }
    text_ready=1;
    /* The mapped extent can continue past the image into boot allocations
     * (fwdisc.4: mapped to 0x5fb0000, image 0x3c8c000). Bound the data read
     * by the image itself: hammer_time stores preload_metadata (the loader
     * metadata placed right after the image) with this unique sequence; the
     * recipe ps5.const.kernel_image_bytes resolves the same value and the
     * two are cross-checked after resolution. Bootstrap assumption. */
    static const unsigned char hammer[]={0x48,0xc1,0xe0,0x1e,0x48,0x01,0xc7,0x48,0x89,0x3d};
    size_t found=0,hits=0;
    for(size_t at=0;at+sizeof(hammer)+4<=te;at++)if(!memcmp(mem+at,hammer,sizeof(hammer))){found=at;hits++;}
    if(hits!=1){snprintf(reason,whylen,"preload_metadata store not unique in text (%zu matches)",hits);goto fail;}
    int32_t rel;memcpy(&rel,mem+found+sizeof(hammer),4);
    int64_t global=(int64_t)(found+sizeof(hammer)+4)+rel;uint64_t metadata=0;
    if(global<(int64_t)te||(uint64_t)global+8>end||!(kind[(size_t)global/PAGE]&PG_READ)||
       (kind[(size_t)global/PAGE]&PG_UC)||
       ((size_t)global+7)/PAGE!=(size_t)global/PAGE||!qword(base+(uint64_t)global,&metadata)||
       metadata<base||metadata-base<=te||metadata-base>end||((metadata-base)&(PAGE-1))){
        snprintf(reason,whylen,"preload_metadata global raw 0x%llx value 0x%llx outside the mapped image",(long long)global,(unsigned long long)metadata);goto fail;}
    image_end=(size_t)(metadata-base);end=image_end;
    /* Persist the bound BEFORE the first data-page read. A failure below
     * leaves an actionable layout even without a cache entry. */
    if(last_layout(base,fw,soc,mem,te,image_end,mapped_end,te,NULL,snapshot_ready)){
        snprintf(reason,whylen,"layout record fsync failed: %s",strerror(errno));goto fail;
    }
    /* Pass 2b reads only mapped write-back pages inside the image. */
    for(size_t offset=te;offset<end;offset+=PAGE){
        if(!(offset&0xfffff)&&!snapshot_progress(progress,offset,end)){
            snprintf(reason,whylen,"data progress fsync failed at raw 0x%zx: %s",offset,strerror(errno));goto fail;
        }
        if(!(kind[offset/PAGE]&PG_READ))continue;
        if(kind[offset/PAGE]&PG_UC){snprintf(reason,whylen,"non-write-back image page at raw 0x%zx",offset);goto fail;}
        if(!kread(base+offset,mem+offset,PAGE)){snprintf(reason,whylen,"mapped image page unreadable at raw 0x%zx",offset);goto fail;}
        bitmap[offset/PAGE]=1;
    }
    if(!snapshot_progress(progress,end,end)){
        snprintf(reason,whylen,"completed snapshot progress fsync failed: %s",strerror(errno));goto fail;
    }
    if(last_layout(base,fw,soc,mem,te,image_end,mapped_end,end,NULL,snapshot_ready)){
        snprintf(reason,whylen,"layout record fsync failed: %s",strerror(errno));goto fail;
    }
    if(progress>=0)close(progress);
    free(kind);free(map);
    *image=mem;*pages=bitmap;*size=end;*text_end=te;g_image_bounded=1;
    snprintf(reason,whylen,"bootstrap: SDK proc/vmspace offsets and embedded pmap+0x20/+0x28; NX transition 0x%zx; "
             "image end 0x%zx from preload_metadata; mapped extent 0x%zx (%s); write-back image pages only",te,end,mapped_end,stop);
    return 1;
fail:
    if(g_out)last_layout(base,fw,soc,text_ready?mem:NULL,te,image_end,mapped_end,
                         text_ready?te:0,image_end?NULL:reason,snapshot_ready);
    if(progress>=0)close(progress);free(mem);free(bitmap);free(kind);free(map);return 0;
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
    /* A session earlier in this boot leaves its route stubs in kernel text;
     * the snapshot copy gets the original bytes back before anything is
     * hashed or scanned (the kernel itself is never written). */
    size_t restored=fwscan_restore_landings(img,size,text,base,pages,PAGE);
    if(restored)fprintf(stderr,"discover: %zu resident route landing(s) read as stock int3\n",restored);
    if(!build_string(img,size,build)){FAIL("no build string from kernel image");return 1;}
    sanitize_build(build);
    fwscan_sha256(img,size,image_hash);
    fwscan *scan=fwscan_init(img,size,base,text,text);
    if(!scan){FAIL("invalid image envelope");return 1;}
    if((pages&&fwscan_pages(scan,pages,(size+PAGE-1)/PAGE,PAGE))||fwscan_env(scan,"firmware",fw)){
        FAIL("scanner setup: %s",fwscan_error(scan));fwscan_free(scan);return 1;}
    for(size_t i=0;i<fw_recipe_count;i++)if(fwscan_load(scan,(const char *)fw_recipes[i].json,fw_recipes[i].size)){
        FAIL("recipe %s: %s",fw_recipes[i].name,fwscan_error(scan));fwscan_free(scan);return 1;}
    if(fwscan_registry(scan,(const char *)fw_registry,fw_registry_size)||fwscan_resolve(scan)){
        FAIL("scan: %s",fwscan_error(scan));fwscan_free(scan);return 1;}
    char *report=fwscan_emit(scan,image_hash);fwscan_free(scan);
    if(!report){FAIL("resolution report allocation failed");return 1;}
    int pmap_ok=expected_offset(report,"ps5.off.pmap.pm_pml4",0x20)&&
                expected_offset(report,"ps5.off.pmap.pm_cr3",0x28)&&
                (!g_image_bounded||expected_offset(report,"ps5.const.kernel_image_bytes",size));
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
    if(restored){size_t used=strlen(detail);
        snprintf(detail+used,sizeof(detail)-used,"; %zu resident route landing(s) read as stock int3",restored);}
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
            go?detail:!pmap_ok?"bootstrap not confirmed by resolved IDs (pmap +0x20/+0x28, or kernel_image_bytes vs the preload_metadata image end)":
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
    g_out=out;check_previous(g_out);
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
    g_out="/data/inneros/core/fw";check_previous(g_out);
    uint64_t base=(uint64_t)KERNEL_ADDRESS_TEXT_BASE;unsigned char *mem=NULL,*pages=NULL;
    size_t size=0,text=0;char bootstrap[256];
    if(!snapshot(base,fw,soc,&mem,&pages,&size,&text,bootstrap,sizeof(bootstrap))){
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
