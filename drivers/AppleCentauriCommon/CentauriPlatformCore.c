/* SPDX-License-Identifier: MIT */
/* Independent Windows-facing implementation of the measured N1 wire contract.
 * References, ownership requirements and evidence limits: PLATFORM.md. */
#include "CentauriPlatformCore.h"
#include <string.h>

#define LIMIT (64u * 1024u * 1024u)
#define PAGE_COUNT (CEN_CORE_APERTURE / CEN_CORE_PAGE)
#define PHYSICAL_LIMIT (UINT64_C(1) << 42)
#define LEAF_FLAGS UINT64_C(0x000fff0000000001)

static uint16_t get16(const void *p) {
    const volatile uint8_t *b=p; return (uint16_t)(b[0] | (uint16_t)b[1]<<8);
}
static uint32_t get32(const void *p) {
    const uint8_t *b=p; return b[0] | (uint32_t)b[1]<<8 | (uint32_t)b[2]<<16 | (uint32_t)b[3]<<24;
}
static void put16(void *p,uint16_t v) {uint8_t *b=p;b[0]=(uint8_t)v;b[1]=(uint8_t)(v>>8);}
static void put32(void *p,uint32_t v) {
    uint8_t *b=p;unsigned i;for(i=0;i<4;i++)b[i]=(uint8_t)(v>>(i*8));
}
static void put64(void *p,uint64_t v) {put32(p,(uint32_t)v);put32((uint8_t *)p+4,(uint32_t)(v>>32));}
static int fail(struct cen_core *c,int error) {c->phase=CEN_FAILED;c->error=error;return error;}
static int read32(struct cen_core *c,enum cen_space s,unsigned f,uint32_t off,uint32_t *v) {
    return c->host.read32(c->host.context,s,f,off,v)?CEN_IO:CEN_OK;
}
static int write32(struct cen_core *c,enum cen_space s,unsigned f,uint32_t off,uint32_t v) {
    return c->host.write32(c->host.context,s,f,off,v)?CEN_IO:CEN_OK;
}
static int fence(struct cen_core *c) {return c->host.barrier(c->host.context)?CEN_IO:CEN_OK;}
static int idle(struct cen_core *c) {
    unsigned i;uint32_t v;
    if(c->dart_version>=0x300)return CEN_OK;
    for(i=0;i<100;i++) {
        if(read32(c,CEN_DART,0,0x80,&v))return CEN_IO;
        if(!(v&0x80000000u))return CEN_OK;
        c->host.delay_ms(c->host.context,1);
    }
    return CEN_TIMEOUT;
}
static int command(struct cen_core *c,uint32_t value) {
    int result=fence(c);
    if(!result)result=idle(c);
    if(!result)result=write32(c,CEN_DART,0,0x80,value);
    if(!result)result=idle(c);
    return result;
}
static int flush(struct cen_core *c) {
    if(c->dart_version>=0x300) {
        int result=fence(c);
        return result?result:write32(c,CEN_DART,0,CEN_DART_GEN3_TLBI_REG,c->config.sid);
    }
    return command(c,c->tlb_command);
}
static int admit_stream_state(struct cen_core *c) {
    unsigned sid;uint32_t tcr,ttbr;
    for(sid=0;sid<c->dart_streams;sid++) {
        if(read32(c,CEN_DART,0,0x1000+4*sid,&tcr) ||
           read32(c,CEN_DART,0,0x1400+4*sid,&ttbr))return CEN_IO;
        if(tcr || ttbr) {
            c->inherited_sid=sid;c->inherited_tcr=tcr;c->inherited_ttbr=ttbr;
            return CEN_QUARANTINED;
        }
    }
    return CEN_OK;
}
static int admit_fault_state(struct cen_core *c) {
    unsigned i,words;uint32_t lo,hi,pending;int result;
    if(c->dart_version<0x202)return CEN_OK;
    words=(c->dart_streams+31)/32;
    for(i=0;i<words;i++)
        if(read32(c,CEN_DART,0,0x4000+4*i,&c->exception_bitmap[i]))return CEN_IO;
    /* Whole-controller Linux reset can drain every stream. This provider owns
     * SID0 only; foreign or out-of-range exception bits cannot be acknowledged. */
    for(i=0;i<words;i++)
        if(c->exception_bitmap[i]&(i?UINT32_MAX:~1u))return CEN_QUARANTINED;
    if(c->exception_bitmap[0]&1) {
        if(read32(c,CEN_DART,0,0x8000,&c->exception_status) ||
           read32(c,CEN_DART,0,0x8008,&lo) || read32(c,CEN_DART,0,0x800c,&hi))return CEN_IO;
        c->exception_address=(uint64_t)lo|((uint64_t)hi<<32);
        if(write32(c,CEN_DART,0,0x4000,1))return CEN_IO;
        result=fence(c);if(result)return result;
        for(i=0;i<words;i++) {
            if(read32(c,CEN_DART,0,0x4000+4*i,&pending))return CEN_IO;
            if(pending)return CEN_QUARANTINED;
        }
    }
    if(c->dart_version>=0x300)return CEN_OK;
    if(c->dart_version>=0x203) {
        if(read32(c,CEN_DART,0,0x704,&c->block_error))return CEN_IO;
        if(c->block_error&0x777)return CEN_QUARANTINED;
    }
    if(read32(c,CEN_DART,0,0x210,&c->diagnostic_lock))return CEN_IO;
    /* Unlock affects the controller. Recheck every stream immediately before
     * issuing it; an empty foreign exception bitmap does not prove inactivity.
     * FLUSH_UNLOCK is opcode 4; only FLUSH_SID takes the v2 bit. Keep ERROR_MASK
     * unchanged: this polled provider has no DART IRQ handler. */
    if(!(c->diagnostic_lock&2))return CEN_OK;
    result=admit_stream_state(c);if(result)return result;
    return command(c,0x400);
}
static int waitreg(struct cen_core *c,unsigned f,uint32_t reg,uint32_t want,unsigned ms,int stage) {
    unsigned i;uint32_t v;
    for(i=0;i<ms;i++) {
        if(read32(c,CEN_BAR,f,reg,&v))return CEN_IO;
        if(v==want)return CEN_OK;
        if(v==UINT32_MAX || (stage && v==3))return CEN_PROTOCOL;
        c->host.delay_ms(c->host.context,1);
    }
    return CEN_TIMEOUT;
}
static int waitindex(struct cen_core *c,const void *p,uint16_t want) {
    unsigned i;
    for(i=0;i<2000;i++) {
        if(fence(c))return CEN_IO;
        if(get16(p)==want)return CEN_OK;
        c->host.delay_ms(c->host.context,1);
    }
    return CEN_TIMEOUT;
}
static int validmem(const struct cen_memory *m,size_t bytes) {
    /* Only the PA is DMA-visible; the CPU view needs natural alignment. */
    return m->va && !((uintptr_t)m->va&7u) &&
        bytes<=UINTPTR_MAX-(uintptr_t)m->va && m->token && m->size==bytes &&
        m->pa && !(m->pa&(CEN_CORE_PAGE-1)) && m->pa<PHYSICAL_LIMIT && bytes<=PHYSICAL_LIMIT-m->pa;
}
static int overlap(const struct cen_memory *a,const struct cen_memory *b) {
    uintptr_t av=(uintptr_t)a->va,bv=(uintptr_t)b->va;
    if(!b->va)return 0;
    return (a->pa<=b->pa ? b->pa-a->pa<a->size : a->pa-b->pa<b->size) ||
        (av<=bv ? bv-av<a->size : av-bv<b->size) || a->token==b->token;
}
static uint64_t *leaf(struct cen_core *c,unsigned page) {
    return (uint64_t *)((uint8_t *)c->tables.va+CEN_CORE_PAGE)+page;
}
static int used(struct cen_core *c,unsigned page) {return (c->pages[page/8]>>(page%8))&1;}
static void mark(struct cen_core *c,unsigned page,int value) {
    if(value)c->pages[page/8]|=(uint8_t)(1u<<(page%8));
    else c->pages[page/8]&=(uint8_t)~(1u<<(page%8));
}
static int allocate(struct cen_core *c,unsigned owner,size_t bytes,struct cen_dma *out) {
    struct cen_memory mem={0};struct cen_slot *slot=NULL;
    unsigned i,start=0,run=0,pages;int result;
    if(!out || !bytes || bytes>LIMIT)return CEN_ARGUMENT;
    memset(out,0,sizeof(*out));bytes=(bytes+CEN_CORE_PAGE-1)&~(size_t)(CEN_CORE_PAGE-1);
    pages=(unsigned)(bytes/CEN_CORE_PAGE);
    for(i=0;i<CEN_CORE_SLOTS;i++)if(!c->slots[i].token){slot=&c->slots[i];break;}
    if(!slot || c->serial==UINT64_MAX)return CEN_CAPACITY;
    for(i=0;i<PAGE_COUNT;i++) {
        run=used(c,i)?0:run+1;
        if(run==pages){start=i+1-pages;break;}
    }
    if(run!=pages)return CEN_CAPACITY;
    if(c->host.allocate(c->host.context,bytes,&mem))return CEN_MEMORY;
    if(!validmem(&mem,bytes) || overlap(&mem,&c->tables))result=CEN_MEMORY;
    else {
        result=CEN_OK;
        for(i=0;i<CEN_CORE_SLOTS;i++)if(overlap(&mem,&c->slots[i].memory)){result=CEN_MEMORY;break;}
    }
    if(result) {c->rejected=mem;return fail(c,CEN_QUARANTINED);}
    memset(mem.va,0,bytes);
    slot->memory=mem;slot->page=start;slot->pages=pages;slot->owner=owner;slot->token=++c->serial;
    for(i=0;i<pages;i++) {
        *leaf(c,start+i)=((mem.pa+(uint64_t)i*CEN_CORE_PAGE)>>4)|LEAF_FLAGS;
        mark(c,start+i,1);
    }
    result=flush(c);
    if(result)return fail(c,result); /* Retain storage even if publication was partial. */
    out->va=mem.va;out->iova=c->config.iova_base+(uint64_t)start*CEN_CORE_PAGE;
    out->size=bytes;out->token=slot->token;
    return CEN_OK;
}

int cen_core_init(struct cen_core *c,const struct cen_host *h,const struct cen_config *cfg) {
    uint32_t p1,p3,p4,protect,tcr,ttbr;unsigned i;int result;
    struct cen_memory tables={0};uint64_t *root;
    if(!c || !h || !cfg || c->phase!=CEN_NEW || c->tables.va)return CEN_ARGUMENT;
    if(!h->allocate || !h->release || !h->read32 || !h->write32 || !h->barrier || !h->delay_ms ||
       !h->quiet || !h->prepare || !h->cycle || !h->authenticate)return CEN_ARGUMENT;
    if(!((cfg->chip==0x8142 && (cfg->board==0x24 || cfg->board==0x26)) ||
         (cfg->chip==0x8152 && cfg->board==0x22) ||
         (cfg->chip==0x6050 && cfg->board!=0 && cfg->board<=0xffu)) ||
       cfg->profile!=CEN_CORE_PROFILE || cfg->sid ||
       cfg->rid[0]!=0x100 || cfg->rid[1]!=0x101 || cfg->rid[2]!=0x102 ||
       cfg->iova_base<0x2000000 || cfg->iova_base>UINT64_C(0x100000000)-CEN_CORE_APERTURE ||
       (cfg->iova_base&0x1ffffff))return CEN_IDENTITY;
    c->host=*h;c->config=*cfg;c->inherited_sid=UINT32_MAX;
    if(read32(c,CEN_DART,0,0,&p1) || read32(c,CEN_DART,0,8,&p3) || read32(c,CEN_DART,0,12,&p4) ||
       read32(c,CEN_DART,0,0x200,&protect) || read32(c,CEN_DART,0,0x1000,&tcr) ||
        read32(c,CEN_DART,0,0x1400,&ttbr))return fail(c,CEN_IO);
    if(tcr || ttbr) {
        c->inherited_sid=0;c->inherited_tcr=tcr;c->inherited_ttbr=ttbr;
        return fail(c,CEN_IDENTITY);
    }
    if(((p1>>24)&15)!=14 || ((p3>>24)&63)!=42 || ((p3>>16)&63)<36 || ((p3>>16)&63)>42 ||
       (cfg->chip==0x8152 ? (p3&0xffff)!=0x300 : ((p3&0xffff)<0x100 || (p3&0xffff)>=0x300)) ||
       !(p4&511) || (p4&511)>256 || (protect&1))return fail(c,CEN_IDENTITY);
    c->tlb_command=0x100 | ((p3&0xffff)>=0x202?0x8000:0);
    c->dart_version=p3&0xffff;c->dart_streams=p4&511;
    result=idle(c);if(result)return fail(c,result);
    result=admit_stream_state(c);if(result)return fail(c,result);
    if(h->quiet(h->context,-1))return fail(c,CEN_QUARANTINED);
    result=admit_fault_state(c);if(result)return fail(c,result);
    if(h->allocate(h->context,CEN_CORE_TABLE_BYTES,&tables))return fail(c,CEN_MEMORY);
    if(!validmem(&tables,CEN_CORE_TABLE_BYTES)) {c->rejected=tables;return fail(c,CEN_QUARANTINED);}
    c->tables=tables;memset(tables.va,0,tables.size);root=tables.va;
    for(i=0;i<8;i++)root[(cfg->iova_base>>25)+i]=((tables.pa+(uint64_t)(i+1)*CEN_CORE_PAGE)>>4)|1;
    result=fence(c);if(result)return fail(c,result);
    c->installed=1; /* Any attempted hardware publication requires a drained detach. */
    if(write32(c,CEN_DART,0,0x1400,(uint32_t)(tables.pa>>12)|1) ||
       write32(c,CEN_DART,0,0x1000,1) || write32(c,CEN_DART,0,0xc00,1))return fail(c,CEN_IO);
    result=flush(c);if(result)return fail(c,result);
    if(read32(c,CEN_DART,0,0x1000,&tcr) || read32(c,CEN_DART,0,0x1400,&ttbr) ||
       tcr!=1 || ttbr!=((uint32_t)(tables.pa>>12)|1))return fail(c,CEN_IO);
    c->phase=CEN_DOMAIN;return CEN_OK;
}

struct region {uint32_t offset,length;};
static int find(const uint8_t *b,size_t size,const char tag[4],struct region *r,int sparse) {
    uint32_t n,i,hits=0;size_t header;
    if(size<0x30 || memcmp(b+0x24,"ftab",4))return CEN_FIRMWARE;
    n=get32(b+0x28);if(!n || n>256)return CEN_FIRMWARE;header=0x30+(size_t)n*16;
    if(header>size)return CEN_FIRMWARE;
    for(i=0;i<n;i++)if(!memcmp(b+0x30+i*16,tag,4)) {
        const uint8_t *p=b+0x30+i*16;uint32_t off=get32(p+4),len=get32(p+8);
        if(++hits>1 || off<header || !len || (uint64_t)off+len>(sparse?LIMIT:size))return CEN_FIRMWARE;
        r->offset=off;r->length=len;
    }
    return hits==1?CEN_OK:CEN_FIRMWARE;
}
static int secondary(const uint8_t *fw,size_t size,struct region *seed,struct region msw[3],size_t *expanded) {
    const uint8_t *b;uint32_t n,i,j;size_t required;
    if(find(fw,size,"2ftb",seed,0))return CEN_FIRMWARE;
    b=fw+seed->offset;
    if(seed->length<0x30 || memcmp(b+0x24,"ftab",4))return CEN_FIRMWARE;
    n=get32(b+0x28);
    if(!n || n>256 || seed->length!=0x30+n*16)return CEN_FIRMWARE;
    required=seed->length;
    for(i=0;i<n;i++) {
        const uint8_t *p=b+0x30+i*16;uint32_t off=get32(p+4),len=get32(p+8);
        uint64_t end=(uint64_t)off+len;
        if(!len || off<seed->length || end>LIMIT)return CEN_FIRMWARE;
        for(j=0;j<i;j++) {
            const uint8_t *q=b+0x30+j*16;uint32_t other=get32(q+4),otherlen=get32(q+8);
            if(!memcmp(p,q,4) || ((uint64_t)off< (uint64_t)other+otherlen && (uint64_t)other<end))return CEN_FIRMWARE;
        }
        if(end>required)required=(size_t)end;
    }
    if(find(b,seed->length,"mswc",&msw[0],1) || find(b,seed->length,"msww",&msw[1],1) ||
       find(b,seed->length,"mswb",&msw[2],1))return CEN_FIRMWARE;
    *expanded=required;return CEN_OK;
}
static int address(struct cen_core *c,enum cen_space s,unsigned f,uint32_t off,uint64_t dma) {
    return write32(c,s,f,off,(uint32_t)dma) || write32(c,s,f,off+4,(uint32_t)(dma>>32))?CEN_IO:CEN_OK;
}
static int handoff(struct cen_core *c,unsigned f,const struct cen_dma *b,size_t size) {
    if(fence(c) || address(c,CEN_PCI,f,0xf88,b->iova) || write32(c,CEN_PCI,f,0xf90,(uint32_t)size))return CEN_IO;
    return CEN_OK;
}
static void context_init(struct cen_dma *ctx) {
    uint8_t *b=ctx->va;unsigned i;const uint32_t index[4]={0x78,0x7a,0x94,0x96};
    put16(b,768);put16(b+2,0x68);put64(b+8,ctx->iova+0x68);
    for(i=0;i<4;i++)put64(b+0x10+i*8,ctx->iova+index[i]);
    put16(b+0x30,1);put16(b+0x32,13);put64(b+0x34,ctx->iova+0x1b0);put64(b+0x3c,ctx->iova+0xb0);
    put16(b+0x44,16);put16(b+0x46,16);put64(b+0x58,ctx->iova+0x2b0);
}
static int message(struct cen_core *c,const struct cen_dma *ctx,const struct cen_dma *messages,
                   unsigned *head,const void *payload,size_t len) {
    uint8_t *entry;unsigned next=*head+1;
    if(next>15 || !len || len>512 || get16((uint8_t *)ctx->va+0x7a)!=*head)return CEN_PROTOCOL;
    memcpy((uint8_t *)messages->va+next*512,payload,len);
    entry=(uint8_t *)ctx->va+0xb0+*head*16;
    put32(entry,1|((uint32_t)len<<8));put64(entry+4,messages->iova+next*512);put32(entry+12,next);
    if(fence(c) || write32(c,CEN_BAR,0,0x9000,next))return CEN_IO;
    if(waitindex(c,(uint8_t *)ctx->va+0x7a,(uint16_t)next))return CEN_TIMEOUT;
    *head=next;return CEN_OK;
}
static int transfer(struct cen_core *c,const struct cen_dma *ctx,const struct cen_dma *messages,
                    unsigned *head,unsigned id,const struct cen_dma *buffer,unsigned footer) {
    uint8_t m[0x34]={0};m[0]=1;m[2]=(uint8_t)(footer/64);m[3]=0x40;
    put16(m+4,(uint16_t)id);put64(m+8,buffer->iova);put64(m+0x10,UINT64_MAX);
    put16(m+0x18,16);put16(m+0x1a,0xffff);put16(m+0x1c,(uint16_t)id);put16(m+0x1e,0x40);
    return message(c,ctx,messages,head,m,sizeof(m));
}

int cen_core_boot(struct cen_core *c,const void *firmware,size_t size) {
    const uint8_t *fw=firmware;struct region seed={0},msw[3]={{0}};
    struct cen_dma image={0},desc={0},msi={0},sec={0},ctx={0},messages={0},rx={0},tx={0},debug={0},working={0};
    uint8_t *b;uint32_t stage;size_t expanded=0;unsigned i,head=0;int result;
    const uint8_t config[4]={9,0,255,255};const unsigned order[3]={0,2,1};
    if(!c || c->phase!=CEN_DOMAIN)return CEN_STATE;
    if(!fw || size<0x30 || size>LIMIT || memcmp(fw+0x20,"rkosftab",8) ||
       secondary(fw,size,&seed,msw,&expanded) || c->host.authenticate(c->host.context,fw,size))
        return fail(c,CEN_FIRMWARE);
    if(read32(c,CEN_BAR,0,0x8000,&stage) || stage!=0)return fail(c,CEN_STATE);
    c->phase=CEN_BOOTING;
#define STEP(expr) do {result=(expr);if(result)return fail(c,result);} while(0)
    STEP(allocate(c,0,size,&image));memcpy(image.va,fw,size);
    STEP(allocate(c,0,CEN_CORE_PAGE,&desc));STEP(allocate(c,0,CEN_CORE_PAGE,&msi));
    put64(desc.va,image.iova);put32((uint8_t *)desc.va+8,(uint32_t)((size+4095)&~(size_t)4095));
    STEP(c->host.prepare(c->host.context,0,msi.iova)?CEN_IO:CEN_OK);
    STEP(write32(c,CEN_BAR,0,0x807c,(c->config.board<<16)|c->config.chip));STEP(write32(c,CEN_BAR,0,0x803c,0));
    STEP(address(c,CEN_BAR,0,0x8044,desc.iova));STEP(write32(c,CEN_BAR,0,0x804c,0x20));
    STEP(fence(c));STEP(write32(c,CEN_BAR,0,0x9000,1));
    for(i=0;i<20000;i++) {
        STEP(read32(c,CEN_BAR,0,0x8040,&stage));if(stage)break;c->host.delay_ms(c->host.context,1);
    }
    if(!stage || stage==UINT32_MAX)return fail(c,CEN_TIMEOUT);
    STEP(waitreg(c,0,0x8000,4,20000,1));
    STEP(c->host.cycle(c->host.context)?CEN_IO:CEN_OK);
    STEP(waitreg(c,0,0x8000,1,2000,1));
    for(i=0;i<3;i++)STEP(c->host.prepare(c->host.context,i,msi.iova+0x400*i)?CEN_IO:CEN_OK);
    STEP(allocate(c,0,expanded,&sec));memcpy(sec.va,fw+seed.offset,seed.length);STEP(handoff(c,0,&sec,expanded));
    {
        struct region crash;
        c->secondary=sec;c->crash_offset=c->crash_length=0;
        if(!find(fw+seed.offset,seed.length,"cras",&crash,1) && (size_t)crash.offset+crash.length<=expanded) {
            c->crash_offset=crash.offset;c->crash_length=crash.length;
        }
    }
    STEP(allocate(c,0,0x8000,&ctx));STEP(allocate(c,0,0x4000,&messages));context_init(&ctx);
    STEP(address(c,CEN_BAR,0,0x8044,desc.iova));STEP(write32(c,CEN_BAR,0,0x804c,0x20));
    STEP(write32(c,CEN_BAR,0,0x8074,0x62746632));STEP(fence(c));STEP(write32(c,CEN_BAR,0,0x9070,1));
    STEP(waitreg(c,0,0x8000,2,3000,1));STEP(write32(c,CEN_BAR,0,0x907c,1));
    STEP(waitreg(c,0,0x8050,1,2000,0));STEP(address(c,CEN_BAR,0,0x8054,ctx.iova));
    STEP(fence(c));STEP(write32(c,CEN_BAR,0,0x907c,2));STEP(waitreg(c,0,0x8050,2,2000,0));STEP(fence(c));
    for(i=0;i<3;i++) {
        unsigned f=order[i];STEP(allocate(c,0,msw[f].length,&working));
        memcpy(working.va,(uint8_t *)sec.va+msw[f].offset,msw[f].length);
        STEP(handoff(c,f,&working,msw[f].length));
    }
    STEP(allocate(c,0,0x8000,&rx));STEP(allocate(c,0,0x8000,&tx));STEP(allocate(c,0,0x4000,&debug));
    STEP(message(c,&ctx,&messages,&head,config,sizeof(config)));
    STEP(transfer(c,&ctx,&messages,&head,4,&rx,1024));STEP(transfer(c,&ctx,&messages,&head,3,&tx,1024));
    STEP(transfer(c,&ctx,&messages,&head,5,&debug,256));
    for(i=0;i<15;i++) {
        b=(uint8_t *)rx.va+i*1040;put32(b,1|(1024u<<8));put32(b+12,i+1);
        b=(uint8_t *)debug.va+i*272;put32(b,1|(256u<<8));put32(b+12,i+1);
    }
    STEP(fence(c));STEP(write32(c,CEN_BAR,0,0x9010,15));STEP(write32(c,CEN_BAR,0,0x9014,15));
    b=tx.va;put32(b,1|(64u<<8));put32(b+12,1);put16(b+16,64);
    STEP(fence(c));STEP(write32(c,CEN_BAR,0,0x900c,1));STEP(waitindex(c,(uint8_t *)ctx.va+0x82,1));
    b=rx.va;stage=get32(b)>>8;
    if(stage<8 || stage>1024 || b[18] || b[19])return fail(c,CEN_PROTOCOL);
    for(i=1;i<3;i++) {
        STEP(waitreg(c,i,i==1?8:0x18,2,2000,1));STEP(read32(c,CEN_BAR,i,i==1?12:0,&stage));
        if(stage)return fail(c,CEN_STATE);
    }
    c->phase=CEN_READY;return CEN_OK;
#undef STEP
}

int cen_core_acquire(struct cen_core *c,unsigned function) {
    uint32_t stage,ipc;unsigned bit;
    if(!c || (function!=1 && function!=2))return CEN_ARGUMENT;
    bit=1u<<function;
    if(c->phase!=CEN_READY || (c->used&bit))return CEN_STATE;
    if(read32(c,CEN_BAR,function,function==1?8:0x18,&stage) ||
       read32(c,CEN_BAR,function,function==1?12:0,&ipc))return fail(c,CEN_IO);
    if(stage!=2 || ipc)return CEN_STATE;
    c->used|=bit;c->acquired|=bit;return CEN_OK;
}
int cen_core_allocate(struct cen_core *c,unsigned function,size_t size,struct cen_dma *out) {
    if(!c || (function!=1 && function!=2))return CEN_ARGUMENT;
    if(c->phase!=CEN_READY || !(c->acquired&(1u<<function)) || (c->quiet&(1u<<function)))return CEN_STATE;
    return allocate(c,function,size,out);
}
int cen_core_quiesce(struct cen_core *c,unsigned function) {
    unsigned bit;
    if(!c || (function!=1 && function!=2))return CEN_ARGUMENT;
    bit=1u<<function;
    if(c->phase!=CEN_READY || !(c->acquired&bit))return CEN_STATE;
    if(c->quiet&bit)return CEN_OK;
    if(c->host.quiet(c->host.context,(int)function))return fail(c,CEN_QUARANTINED);
    c->quiet|=bit;return CEN_OK;
}
int cen_core_free(struct cen_core *c,unsigned function,uint64_t token) {
    unsigned i,j;struct cen_slot *s=NULL;int result;
    if(!c || (function!=1 && function!=2) || !token)return CEN_ARGUMENT;
    if(c->phase!=CEN_READY || !(c->quiet&(1u<<function)) || !(c->acquired&(1u<<function)))return CEN_STATE;
    for(i=0;i<CEN_CORE_SLOTS;i++)if(c->slots[i].token==token){s=&c->slots[i];break;}
    if(!s || s->owner!=function)return CEN_ARGUMENT;
    result=idle(c);if(result)return fail(c,result);
    for(j=0;j<s->pages;j++)*leaf(c,s->page+j)=0;
    result=flush(c);if(result)return fail(c,result);
    for(j=0;j<s->pages;j++)mark(c,s->page+j,0);
    c->host.release(c->host.context,&s->memory);memset(s,0,sizeof(*s));return CEN_OK;
}
int cen_core_release(struct cen_core *c,unsigned function) {
    unsigned i,bit;
    if(!c || (function!=1 && function!=2))return CEN_ARGUMENT;
    bit=1u<<function;
    if(c->phase!=CEN_READY || !(c->quiet&bit) || !(c->acquired&bit))return CEN_STATE;
    for(i=0;i<CEN_CORE_SLOTS;i++)if(c->slots[i].token && c->slots[i].owner==function)return CEN_STATE;
    c->acquired&=~bit;return CEN_OK;
}
int cen_core_crash(struct cen_core *c,const uint8_t **data,size_t *length) {
    if(!c || !data || !length)return CEN_ARGUMENT;
    if((c->phase!=CEN_READY && c->phase!=CEN_FAILED) || !c->secondary.va || !c->crash_length)return CEN_STATE;
    *data=(const uint8_t *)c->secondary.va+c->crash_offset;*length=c->crash_length;return CEN_OK;
}
unsigned cen_core_abandon_leases(struct cen_core *c) {
    unsigned dropped=0,f;
    if(!c)return 0;
    for(f=1;f<=2;f++)if(c->acquired&(1u<<f))dropped++;
    c->acquired=0;
    return dropped;
}
int cen_core_shutdown(struct cen_core *c) {
    unsigned i;uint32_t tcr,ttbr;int result;
    if(!c || !c->host.quiet || c->phase==CEN_STOPPED)return CEN_STATE;
    if(c->rejected.va || c->rejected.token)return fail(c,CEN_QUARANTINED);
    if(c->acquired)return CEN_STATE; /* Interface references must outlive their consumers. */
    if(c->host.quiet(c->host.context,-1))return fail(c,CEN_QUARANTINED);
    if(c->installed) {
        result=idle(c);if(result)return fail(c,result);
        if(write32(c,CEN_DART,0,0xc20,1) || write32(c,CEN_DART,0,0x1000,0))return fail(c,CEN_IO);
        result=flush(c);if(result)return fail(c,result);
        if(write32(c,CEN_DART,0,0x1400,0) || fence(c) || read32(c,CEN_DART,0,0x1000,&tcr) ||
           read32(c,CEN_DART,0,0x1400,&ttbr) || tcr || ttbr)return fail(c,CEN_IO);
    }
    for(i=0;i<CEN_CORE_SLOTS;i++)if(c->slots[i].token)c->host.release(c->host.context,&c->slots[i].memory);
    if(c->tables.token)c->host.release(c->host.context,&c->tables);
    memset(c->slots,0,sizeof(c->slots));memset(&c->tables,0,sizeof(c->tables));memset(c->pages,0,sizeof(c->pages));
    memset(&c->secondary,0,sizeof(c->secondary));c->crash_offset=c->crash_length=0;
    c->installed=0;c->phase=CEN_STOPPED;return CEN_OK;
}
