/* SPDX-License-Identifier: MIT */
/* Offline endpoint model. It has no device/serial/network access. */
#include "CentauriPlatformCore.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(2); } } while (0)
struct block { struct cen_memory m; void *allocation; int live; };
struct model {
    struct block blocks[128];
    unsigned allocations, frees, writes, messages, barriers, prepares, cycles;
    unsigned quiet_one, quiet_all, frees_at_quiet_all;
    uint64_t next_pa, context, rings[6];
    uint32_t bar[3][0xa000 / 4], pci[3][0x1000 / 4], dart[0x20000 / 4];
    const char *fault;
    unsigned command_written;
    unsigned bitmap_reads, bitmap_readbacks, status_reads, acknowledgements;
    unsigned ack_barriers, block_reads, diagnostic_reads, unlocks, unlock_complete, delays, stream_scans;
};
static int dart_case(struct model *m) { return !strncmp(m->fault,"dart-",5); }
static int fault(struct model *m,const char *name) { return !strcmp(m->fault,name); }
static uint16_t u16(const void *p) { const unsigned char *b=p; return (uint16_t)(b[0]|b[1]<<8); }
static uint32_t u32(const void *p) { const unsigned char *b=p; return b[0]|(uint32_t)b[1]<<8|(uint32_t)b[2]<<16|(uint32_t)b[3]<<24; }
static uint64_t u64(const void *p) { return u32(p)|(uint64_t)u32((const char *)p+4)<<32; }
static void p16(void *p, unsigned v) { unsigned char *b=p;b[0]=(unsigned char)v;b[1]=(unsigned char)(v>>8); }
static void p32(void *p, uint32_t v) { unsigned char *b=p;unsigned i;for(i=0;i<4;i++)b[i]=(unsigned char)(v>>(8*i)); }
static void *physical(struct model *m, uint64_t pa, size_t size) {
    unsigned i;
    for (i=0;i<m->allocations;i++) {
        struct block *b=&m->blocks[i];
        if(b->live && pa>=b->m.pa && pa-b->m.pa<=b->m.size && size<=b->m.size-(pa-b->m.pa))
            return (char *)b->m.va+(size_t)(pa-b->m.pa);
    }
    return NULL;
}
/* Walk what was actually installed in DART, never the driver's bookkeeping. */
static void *dma(struct model *m, uint64_t addr, size_t size) {
    uint64_t rootpa=(uint64_t)(m->dart[0x1400/4]&~3u)<<12;
    uint64_t *root=physical(m,rootpa,CEN_CORE_PAGE), *leaf, pte, pa;
    if(!root || m->dart[0x1000/4]!=1 || size>CEN_CORE_PAGE-(addr&0x3fff))return NULL;
    pte=root[(addr>>25)&2047];
    if(!(pte&1))return NULL;
    leaf=physical(m,(pte&UINT64_C(0x3ffffffc00))<<4,CEN_CORE_PAGE);
    if(!leaf)return NULL;
    pte=leaf[(addr>>14)&2047];
    if((pte&UINT64_C(0xfff0000000001))!=UINT64_C(0xfff0000000001))return NULL;
    pa=((pte&UINT64_C(0x3ffffffc00))<<4)+(addr&0x3fff);
    return physical(m,pa,size);
}
static int alloc_mem(void *p,size_t size,struct cen_memory *out) {
    struct model *m=p;struct block *b;
    if(dart_case(m)) {
        unsigned version=m->dart[8/4]&0xffff,words=((m->dart[12/4]&511)+31)/32;
        CHECK(m->stream_scans>=1);
        if(version>=0x202) {
            CHECK(m->bitmap_reads==words && m->diagnostic_reads==1);
            CHECK(m->block_reads==(version>=0x203?1u:0u));
            if(m->acknowledgements)CHECK(m->status_reads==7 && m->bitmap_readbacks==words);
            if(m->dart[0x210/4]&2)CHECK(m->unlocks==1 && m->unlock_complete);
        } else CHECK(!m->bitmap_reads && !m->diagnostic_reads && !m->unlocks && !m->block_reads);
    }
    if(m->allocations==128 || !strcmp(m->fault,"allocation"))return -1;
    b=&m->blocks[m->allocations++];
    b->allocation=aligned_alloc(CEN_CORE_PAGE,size+CEN_CORE_PAGE);CHECK(b->allocation);
    b->m.va=b->allocation;
    /* A CPU view not aligned for 64-bit table entries must be refused. */
    if(!strcmp(m->fault,"va-alignment"))b->m.va=(char *)b->allocation+4;
    /* Windows ARM64 maps contiguous memory at 4 KiB: a VA not congruent with
     * the 16 KiB-aligned PA is valid (N1-11 failed allocation otherwise). */
    if(!strcmp(m->fault,"va-4k"))b->m.va=(char *)b->allocation+0x1000;
    b->m.pa=m->next_pa;m->next_pa+=size+CEN_CORE_PAGE;b->m.size=size;b->m.token=b;b->live=1;
    if(!strcmp(m->fault,"overlap") && m->allocations>1)b->m.pa=m->blocks[0].m.pa;
    if(!strcmp(m->fault,"alignment"))b->m.pa++;
    if(!strcmp(m->fault,"pa-width"))b->m.pa=UINT64_C(1)<<43;
    *out=b->m;return 0;
}
static void free_mem(void *p,struct cen_memory *mem) {
    struct model *m=p;struct block *b=mem->token;
    CHECK(b && b->live);b->live=0;free(b->allocation);m->frees++;
    printf("{\"event\":\"free\",\"pa\":%llu,\"size\":%zu}\n",(unsigned long long)mem->pa,mem->size);
}
static int read_reg(void *p,enum cen_space space,unsigned fn,uint32_t reg,uint32_t *v) {
    struct model *m=p;
    if(fn>2 || reg%4)return -1;
    if(space==CEN_DART) {
        if(reg>=0x20000)return -1;
        if(reg==0x1000+4*17 && (fault(m,"dart-stream-read-fail") ||
           (fault(m,"dart-pre-unlock-stream-read-fail") && m->diagnostic_reads)))return -1;
        if(reg>=0x1400 && reg<0x1800 && (reg-0x1400)/4+1==(m->dart[12/4]&511))m->stream_scans++;
        if(reg>=0x4000 && reg<0x4020) {
            unsigned word=(reg-0x4000)/4,words=((m->dart[12/4]&511)+31)/32;
            CHECK((m->dart[8/4]&0xffff)>=0x202 && word<words);
            if(m->acknowledgements) {
                CHECK(m->barriers>m->ack_barriers);m->bitmap_readbacks++;
                if(fault(m,"dart-ack-read-fail"))return -1;
                if(fault(m,"dart-new-foreign"))m->dart[0x4000/4]|=2;
            } else {
                m->bitmap_reads++;
                if(fault(m,"dart-bitmap-read-fail"))return -1;
            }
        }
        if(reg==0x8000 || reg==0x8008 || reg==0x800c) {
            CHECK(m->quiet_all==1 && !m->allocations && !m->acknowledgements);
            m->status_reads|=reg==0x8000?1:reg==0x8008?2:4;
            if((reg==0x8000 && fault(m,"dart-status-read-fail")) ||
               (reg==0x8008 && fault(m,"dart-address-low-fail")) ||
               (reg==0x800c && fault(m,"dart-address-high-fail")))return -1;
        }
        if(reg==0x704) {
            CHECK((m->dart[8/4]&0xffff)>=0x203);m->block_reads++;
            if(fault(m,"dart-block-read-fail"))return -1;
        }
        if(reg==0x210) {
            CHECK((m->dart[8/4]&0xffff)>=0x202);m->diagnostic_reads++;
            if(fault(m,"dart-changed-foreign"))m->dart[(0x1000+4*17)/4]=1;
            if(fault(m,"dart-changed-sid0"))m->dart[0x1000/4]=1;
            if(fault(m,"dart-diagnostic-read-fail"))return -1;
        }
        if(reg==0x80 && ((fault(m,"dart-unlock-pre-busy") && m->diagnostic_reads) ||
                        (fault(m,"dart-unlock-post-busy") && m->unlocks))) {
            *v=0x80000000;return 0;
        }
        if(reg==0x80 && (!strcmp(m->fault,"busy-pre") ||
            (!strcmp(m->fault,"busy-after") && m->command_written))) {*v=0x80000000;return 0;}
        if(reg==0x80 && m->unlocks)m->unlock_complete=1;
        *v=m->dart[reg/4];
        if(dart_case(m))printf("{\"event\":\"read32\",\"offset\":%u,\"value\":%u}\n",reg,*v);
    } else if(space==CEN_PCI) {if(reg>=0x1000)return -1;*v=m->pci[fn][reg/4];}
    else {if(reg>=0xa000)return -1;*v=m->bar[fn][reg/4];}
    return 0;
}
static int write_reg(void *p,enum cen_space space,unsigned fn,uint32_t reg,uint32_t v) {
    struct model *m=p;unsigned char *b,*h,*d,*payload;unsigned len,id,head;
    uint64_t address;
    if(fn>2 || reg%4)return -1;
    m->writes++;
    printf("{\"event\":\"write32\",\"space\":%u,\"function\":%u,\"offset\":%u,\"value\":%u}\n",(unsigned)space,fn,reg,v);
    if(space==CEN_DART) {
        if(reg>=0x20000)return -1;
        if(reg>=0x4000 && reg<0x4020) {
            CHECK(reg==0x4000 && v==1 && m->dart[reg/4]==1 && m->status_reads==7);
            CHECK(m->quiet_all==1 && !m->allocations && !m->acknowledgements);
            if(fault(m,"dart-ack-write-fail"))return -1;
            m->acknowledgements++;m->ack_barriers=m->barriers;
            if(!fault(m,"dart-sticky"))m->dart[reg/4]&=~v;
        } else if(reg==0x80) {
            if(v==0x400) {
                CHECK(m->dart[0x210/4]&2);CHECK(m->diagnostic_reads==1 && !m->allocations);
                CHECK(m->stream_scans>=2);
                for(unsigned sid=0;sid<(m->dart[12/4]&511);sid++)
                    CHECK(!m->dart[(0x1000+4*sid)/4] && !m->dart[(0x1400+4*sid)/4]);
                m->unlocks++;
                if(fault(m,"dart-unlock-write-fail"))return -1;
            } else CHECK(v==((m->dart[8/4]&0xffff)>=0x202?0x8100u:0x100u));
            m->command_written++;m->dart[reg/4]=0;
        }
        else if(reg==0x104 || reg==0x704 || reg==0x210)CHECK(0); /* No unowned acknowledgement/unmask. */
        else m->dart[reg/4]=v;
        return 0;
    }
    if(space==CEN_PCI) {if(reg>=0x1000)return -1;m->pci[fn][reg/4]=v;return 0;}
    if(reg>=0xa000)return -1;
    m->bar[fn][reg/4]=v;
    if(fn)return 0;
    if(reg==0x9000 && m->bar[0][0x8000/4]==0) {
        address=m->bar[0][0x8044/4]|(uint64_t)m->bar[0][0x8048/4]<<32;
        d=dma(m,address,32);CHECK(d && m->bar[0][0x804c/4]==32);
        b=dma(m,u64(d),0x30);CHECK(b && !memcmp(b+0x20,"rkosftab",8));
        CHECK(u32(d+8)==0x1000 && u32(d+12)==0 && u64(d+16)==0 && u64(d+24)==0);
        CHECK(m->bar[0][0x807c/4]==0x248142);
        m->bar[0][0x8040/4]=!strcmp(m->fault,"rom-timeout")?0:1;
        m->bar[0][0x8000/4]=!strcmp(m->fault,"rom")?3:4;
    } else if(reg==0x9070) {
        CHECK(v==1 && m->cycles==1 && m->prepares==4 && m->bar[0][0x8074/4]==0x62746632);
        address=m->pci[0][0xf88/4]|(uint64_t)m->pci[0][0xf8c/4]<<32;
        b=dma(m,address,0x60);CHECK(b && u32(b+0x28)==(!strcmp(m->fault,"crash-region")?4u:3u));
        if(!strcmp(m->fault,"crash-region"))CHECK(dma(m,address+0x4000,0x200)!=NULL); /* cras lies inside the handed-off buffer */
        for(id=0;id<3;id++) {unsigned off=u32(b+0x34+16*id);payload=dma(m,address+off,64);CHECK(payload);memset(payload,0xc0+id,64);}
        m->bar[0][0x8000/4]=!strcmp(m->fault,"os-stage")?3:2;
    } else if(reg==0x907c) {
        if(v==1)m->bar[0][0x8050/4]=!strcmp(m->fault,"ipc-timeout")?0:1;
        else {
            CHECK(v==2);m->context=m->bar[0][0x8054/4]|(uint64_t)m->bar[0][0x8058/4]<<32;
            h=dma(m,m->context,0x78);CHECK(h && u16(h)==768 && u16(h+0x30)==1 && u16(h+0x32)==13);
            CHECK(u64(h+8)==m->context+0x68 && u16(h+0x44)==16 && u16(h+0x46)==16);
            m->bar[0][0x8050/4]=2;
        }
    } else if(reg==0x9000 && m->bar[0][0x8000/4]==2) {
        CHECK(v==m->messages+1 && v<=4);h=dma(m,m->context,0x78);CHECK(h);
        d=dma(m,u64(h+0x3c)+(v-1)*16,16);CHECK(d && u16(d+12)==v);
        len=u32(d)>>8;payload=dma(m,u64(d+4),len);CHECK(payload);
        if(!m->messages)CHECK(len==4 && !memcmp(payload,"\11\0\377\377",4));
        else {
            id=u16(payload+4);CHECK(len==0x34 && payload[0]==1 && id==(m->messages==1?4:m->messages==2?3:5));
            CHECK(payload[2]==(id==5?4:16) && payload[3]==0x40 && u16(payload+0x18)==16);
            CHECK(u16(payload+0x1a)==0xffff && u16(payload+0x1c)==id);
            m->rings[id]=u64(payload+8);
        }
        b=dma(m,u64(h+0x18),2);CHECK(b);p16(b,v);m->messages++;
    } else if(reg==0x900c) {
        CHECK(v==1 && m->messages==4);b=dma(m,m->rings[3],80);CHECK(b && u32(b)==0x4001 && u16(b+16)==64);
        b=dma(m,m->rings[4],80);CHECK(b && u32(b)==0x40001);p32(b,0x4001);p16(b+16,64);
        b[18]=!strcmp(m->fault,"cchi")?1:0;
        h=dma(m,m->context,0x78);b=dma(m,u64(h+0x18)+8,2);CHECK(b);p16(b,!strcmp(m->fault,"cchi-timeout")?0:1);
        m->bar[1][8/4]=2;m->bar[2][0x18/4]=!strcmp(m->fault,"radio")?3:2;
        for(id=0;id<3;id++) {
            head=id==0?0:id==1?2:1;
            address=m->pci[id][0xf88/4]|(uint64_t)m->pci[id][0xf8c/4]<<32;
            b=dma(m,address,64);CHECK(b && b[0]==0xc0+head);
        }
    }
    return 0;
}
static int barrier(void *p) {
    struct model *m=p;m->barriers++;
    if(dart_case(m))printf("{\"event\":\"barrier\",\"count\":%u}\n",m->barriers);
    return fault(m,"dart-ack-barrier-fail") && m->acknowledgements && !m->bitmap_readbacks?-1:0;
}
static void delay(void *p,unsigned ms) {((struct model *)p)->delays+=ms;}
static int quiet(void *p,int fn) {struct model *m=p;if(fn<0){m->quiet_all++;m->frees_at_quiet_all=m->frees;return !strcmp(m->fault,"quiet-all") && m->quiet_all>1?-1:0;}m->quiet_one++;return !strcmp(m->fault,"quiet-one") || !strcmp(m->fault,"quiet-one-abandon")?-1:0;}
static int prepare(void *p,unsigned fn,uint64_t iova) {struct model *m=p;CHECK(fn<3 && dma(m,iova,4));m->prepares++;return 0;}
static int cycle(void *p) {struct model *m=p;m->cycles++;CHECK(m->bar[0][0x8000/4]==4);if(!strcmp(m->fault,"cycle"))return -1;m->bar[0][0x8000/4]=1;return 0;}
static int authenticate(void *p,const void *fw,size_t n) {(void)fw;CHECK(n==256);return !strcmp(((struct model *)p)->fault,"authentication")?-1:0;}
static void image(unsigned char fw[256]) {
    unsigned i;const char *tags[]={"mswc","mswb","msww"};memset(fw,0,256);
    memcpy(fw+0x20,"rkosftab",8);p32(fw+0x28,1);memcpy(fw+0x30,"2ftb",4);p32(fw+0x34,0x80);p32(fw+0x38,0x60);
    memcpy(fw+0x80+0x20,"rkosftab",8);p32(fw+0x80+0x28,3);
    for(i=0;i<3;i++){unsigned char *b=fw+0x80+0x30+i*16;memcpy(b,tags[i],4);p32(b+4,0x1000+i*0x1000);p32(b+8,64);}
}
int main(int argc,char **argv) {
    struct model *m=calloc(1,sizeof(*m));struct cen_core *c=calloc(1,sizeof(*c));
    struct cen_config cfg={0x8142,0x24,CEN_CORE_PROFILE,{0x100,0x101,0x102},0,0x20000000,0};
    struct cen_host host={m,alloc_mem,free_mem,read_reg,write_reg,barrier,delay,quiet,prepare,cycle,authenticate};
    struct cen_dma a,b,large,reused;unsigned char fw[256];unsigned i,before;int result;
    CHECK(argc==2 && m && c);m->fault=argv[1];m->next_pa=UINT64_C(0x10000000000);
    m->dart[0]=14u<<24;m->dart[8/4]=42u<<24|40u<<16|0x203;m->dart[12/4]=19;image(fw);
    if(!strcmp(m->fault,"crash-region")) {
        /* Secondary FTAB with a fourth, sparse "cras" entry past the others. */
        p32(fw+0x38,0x70);p32(fw+0x80+0x28,4);memcpy(fw+0x80+0x60,"cras",4);p32(fw+0x80+0x64,0x4000);p32(fw+0x80+0x68,0x200);
    }
    if(!strcmp(m->fault,"identity"))cfg.rid[2]=0x101;
    if(!strcmp(m->fault,"locked"))m->dart[0x200/4]=1;
    if(!strcmp(m->fault,"inherited"))m->dart[0x1400/4]=1;
    if(!strcmp(m->fault,"page-size"))m->dart[0]=12u<<24;
    if(dart_case(m)) {
        m->dart[8/4]=0x2a2a0204;m->dart[12/4]=0x11013;
        m->dart[0x8000/4]=0x3100;m->dart[0x8008/4]=0xdead0000;m->dart[0x800c/4]=1;
        if(!fault(m,"dart-v24-clean") && !fault(m,"dart-v21-legacy") &&
           !fault(m,"dart-max-streams") && !fault(m,"dart-no-pending-unlock"))m->dart[0x4000/4]=1;
        if(!fault(m,"dart-v24-clean") && !fault(m,"dart-v21-legacy") &&
           !fault(m,"dart-max-streams") && !fault(m,"dart-no-lock"))m->dart[0x210/4]=2;
        if(fault(m,"dart-v21-legacy"))m->dart[8/4]=0x2a2a0201;
        if(fault(m,"dart-v22-unlock"))m->dart[8/4]=0x2a2a0202;
        if(fault(m,"dart-max-streams") || fault(m,"dart-foreign-last-word"))m->dart[12/4]=256;
        if(fault(m,"dart-foreign-last-word")){m->dart[0x4000/4]=0;m->dart[0x401c/4]=0x80000000;}
        if(fault(m,"dart-foreign"))m->dart[0x4000/4]=1u<<18;
        if(fault(m,"dart-invalid-bitmap"))m->dart[0x4000/4]=1u<<19;
        if(fault(m,"dart-block-error"))m->dart[0x704/4]=0x101;
        if(fault(m,"dart-zero-streams"))m->dart[12/4]=0;
        if(fault(m,"dart-too-many-streams"))m->dart[12/4]=257;
        if(fault(m,"dart-old-version"))m->dart[8/4]=0x2a2a00ff;
        if(fault(m,"dart-new-version"))m->dart[8/4]=0x2a2a0300;
        if(fault(m,"dart-inherited"))m->dart[0x1000/4]=1;
        if(fault(m,"dart-protected"))m->dart[0x200/4]=1;
        if(fault(m,"dart-foreign-tcr"))m->dart[(0x1000+4*17)/4]=1;
        if(fault(m,"dart-foreign-ttbr"))m->dart[(0x1400+4*18)/4]=0x1400c000;
        if(fault(m,"dart-foreign-last-tcr")){m->dart[12/4]=256;m->dart[(0x1000+4*255)/4]=1;}
    }
    result=cen_core_init(c,&host,&cfg);
    if(dart_case(m)) {
        int success=fault(m,"dart-v24-clean") || fault(m,"dart-v24-unlock") ||
            fault(m,"dart-v22-unlock") || fault(m,"dart-v21-legacy") || fault(m,"dart-max-streams") ||
            fault(m,"dart-no-pending-unlock") || fault(m,"dart-no-lock");
        if(!success) {
            CHECK(result!=0 && c->phase==CEN_FAILED && !m->allocations && !m->prepares && !m->frees);
            CHECK(!m->dart[0x1400/4]);
            if(fault(m,"dart-inherited") || fault(m,"dart-protected") || fault(m,"dart-zero-streams") ||
               fault(m,"dart-too-many-streams") || fault(m,"dart-old-version") || fault(m,"dart-new-version"))
                CHECK(!m->bitmap_reads && !m->writes && !m->quiet_all);
            if(fault(m,"dart-foreign") || fault(m,"dart-invalid-bitmap") || fault(m,"dart-foreign-last-word"))
                CHECK(!m->writes && !m->acknowledgements && !m->unlocks);
            if(fault(m,"dart-foreign-tcr") || fault(m,"dart-foreign-ttbr") ||
               fault(m,"dart-foreign-last-tcr") || fault(m,"dart-stream-read-fail"))
                CHECK(!m->writes && !m->quiet_all);
            if(fault(m,"dart-changed-foreign") || fault(m,"dart-changed-sid0") ||
               fault(m,"dart-pre-unlock-stream-read-fail"))CHECK(!m->unlocks);
            if(fault(m,"dart-unlock-pre-busy") || fault(m,"dart-unlock-post-busy"))CHECK(m->delays==100);
            goto done;
        }
        CHECK(result==0);
    }
    if(!strcmp(m->fault,"identity") || !strcmp(m->fault,"locked") || !strcmp(m->fault,"busy-pre") ||
       !strcmp(m->fault,"allocation") || !strcmp(m->fault,"alignment") || !strcmp(m->fault,"va-alignment") || !strcmp(m->fault,"pa-width") ||
       !strcmp(m->fault,"inherited") || !strcmp(m->fault,"page-size")) {
        CHECK(result!=0 && m->writes==0);goto done;
    }
    if(!strcmp(m->fault,"busy-after")){CHECK(result!=0 && c->phase==CEN_FAILED && m->frees==0);goto done;}
    CHECK(result==0);
    if(!strcmp(m->fault,"duplicate"))memcpy(fw+0x80+0x40,"mswc",4);
    if(!strcmp(m->fault,"sparse-overlap"))p32(fw+0x80+0x44,0x1000);
    before=m->prepares;
    result=cen_core_boot(c,fw,sizeof(fw));
    if(!dart_case(m) && strcmp(m->fault,"success") && strcmp(m->fault,"quiet-one") && strcmp(m->fault,"quiet-one-abandon") && strcmp(m->fault,"crash-region") && strcmp(m->fault,"quiet-all") && strcmp(m->fault,"unmap-busy") && strcmp(m->fault,"va-4k")) {
        CHECK(result!=0 && cen_core_acquire(c,1)!=0);
        if(!strcmp(m->fault,"authentication") || !strcmp(m->fault,"duplicate") || !strcmp(m->fault,"sparse-overlap"))CHECK(m->prepares==before);
        goto done;
    }
    CHECK(result==0 && c->phase==CEN_READY && m->messages==4 && m->cycles==1);
    {
        /* The firmware crash region is exposed only when the secondary FTAB
         * names one, inside the secondary buffer handed to the firmware. */
        const uint8_t *crash=NULL;size_t crash_length=0;
        if(!strcmp(m->fault,"crash-region")) {
            CHECK(cen_core_crash(c,&crash,&crash_length)==0 && crash_length==0x200 &&
                  crash==(const uint8_t *)c->secondary.va+0x4000 && c->secondary.size>=0x4200);
        } else CHECK(cen_core_crash(c,&crash,&crash_length)!=0);
    }
    CHECK(cen_core_acquire(c,1)==0 && cen_core_acquire(c,1)!=0 && cen_core_acquire(c,2)==0);
    CHECK(cen_core_allocate(c,1,0x1000000,&a)==0 && cen_core_allocate(c,2,0x100000,&b)==0);
    CHECK(cen_core_allocate(c,1,0x4000000,&large)==0);
    for(i=0;i<large.size;i+=CEN_CORE_PAGE)CHECK(dma(m,large.iova+i,16)==(char *)large.va+i);
    CHECK(a.iova!=(uint64_t)(uintptr_t)a.va);
    CHECK(dma(m,a.iova,16)==a.va && dma(m,b.iova,16)==b.va);
    CHECK(cen_core_free(c,2,a.token)!=0 && cen_core_free(c,1,a.token)!=0);
    if(!strcmp(m->fault,"quiet-one")) {before=m->frees;CHECK(cen_core_quiesce(c,1)!=0 && cen_core_free(c,1,a.token)!=0 && m->frees==before);goto done;}
    /* Owner stop after a consumer's quiesce failed: shutdown refuses while the
     * quarantined lease is held; once the removed consumers' leases are
     * abandoned it quiets the whole device before releasing any page. */
    if(!strcmp(m->fault,"quiet-one-abandon")) {
        before=m->frees;
        CHECK(cen_core_quiesce(c,1)!=0 && c->phase==CEN_FAILED);
        CHECK(cen_core_shutdown(c)!=0 && m->frees==before);
        CHECK(cen_core_abandon_leases(c)==2 && c->acquired==0);
        CHECK(cen_core_shutdown(c)==0 && m->frees_at_quiet_all==before && m->frees==m->allocations);
        CHECK(m->dart[0x1400/4]==0 && m->dart[0x1000/4]==0 && c->phase==CEN_STOPPED);
        goto done;
    }
    CHECK(cen_core_quiesce(c,1)==0);
    if(!strcmp(m->fault,"unmap-busy")) {m->fault="busy-pre";before=m->frees;CHECK(cen_core_free(c,1,a.token)!=0 && m->frees==before);goto done;}
    CHECK(cen_core_release(c,1)!=0 && cen_core_free(c,1,a.token)==0 && cen_core_free(c,1,a.token)!=0);
    CHECK(cen_core_free(c,1,large.token)==0);
    CHECK(!dma(m,a.iova,16) && dma(m,b.iova,16)==b.va);
    CHECK(cen_core_release(c,1)==0 && cen_core_acquire(c,1)!=0);
    CHECK(cen_core_allocate(c,2,0x4000,&reused)==0 && reused.iova==a.iova && reused.token!=a.token);
    CHECK(cen_core_free(c,1,reused.token)!=0);
    CHECK(cen_core_quiesce(c,2)==0 && cen_core_free(c,2,b.token)==0 && cen_core_free(c,2,reused.token)==0 && cen_core_release(c,2)==0);
    before=m->frees;
    result=cen_core_shutdown(c);
    if(!strcmp(m->fault,"quiet-all"))CHECK(result!=0 && m->frees==before);
    else {
        const uint8_t *crash=NULL;size_t crash_length=0;
        CHECK(result==0 && m->frees==m->allocations && m->dart[0x1400/4]==0 && m->dart[0x1000/4]==0);
        CHECK(cen_core_crash(c,&crash,&crash_length)!=0);
    }
done:
    printf("{\"case\":\"%s\",\"result\":\"passed\",\"phase\":%d,\"allocations\":%u,\"frees\":%u,\"writes\":%u,\"messages\":%u,\"barriers\":%u}\n",argv[1],c->phase,m->allocations,m->frees,m->writes,m->messages,m->barriers);
    for(i=0;i<m->allocations;i++)if(m->blocks[i].live)free(m->blocks[i].allocation);
    free(m);free(c);return 0;
}
