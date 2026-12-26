/* SPDX-License-Identifier: MIT */
/* Exclusive ACPI N1 bus owner. Firmware requirements: ../AppleCentauriCommon/BUS.md. */
#include "../AppleCentauriCommon/CentauriPlatformWdf.h"
#include "../AppleCentauriCommon/CentauriPcieCore.h"
#include "../../common/adt/AppleAdtCore.h"
#include <bcrypt.h>
#if defined(_M_ARM64) || defined(__aarch64__)
#include <intrin.h>
#endif

static const GUID BusGuid={0x496b8280,0x6f25,0x11d0,{0xbe,0xaf,0x08,0,0x2b,0xe2,9,0x2f}};
static const GUID PlatformGuid={0xcf29579d,0x3b50,0x4662,{0xa4,0xb1,0xc2,0x76,0x0c,0xe8,0x22,0x61}};
static const UINT64 Bases[]={0x1cb0000000,0x488000000,0x488028000,0x48f010000,0x39a000300,0xb80000000};
static const ULONG Sizes[]={0x200000,0x20000,0x4000,0x1000,4,0x600000};
typedef struct _BUS_CONTEXT {
    WDFDEVICE Device,Children[2]; WDFWAITLOCK Lock;
    CEN_PLATFORM_PROVIDER Provider; struct cen_pcie Pcie;
    PUCHAR Mapped[5],Bars[3]; SIZE_T BarLengths[3];
    PUCHAR Firmware; ULONG FirmwareLength; UCHAR FirmwareHash[32];
    ULONG ChipId; ULONG BoardId;
    CHAR TargetType[24];
    BOOLEAN InitialDrain,ColdAdmitted,Closing,ResourcesHeld;
    volatile LONG ConfigReferences;
    ULONG StopCount,StopTrail[12][2]; /* AppleCentauriBusStopV1: step, status */
    volatile LONG RecoveryRequested; /* one owner restart per start */
    BOOLEAN Suspended; /* D3 hibernate: the N1 is clamped, D0 must reload */
    BOOLEAN WarmSuspended; /* D3 warm S0ix: N1 kept alive; D0 verifies hardware liveness */
    WDFWORKITEM ResumeWork;
} BUS_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BUS_CONTEXT,BusContext)
typedef struct _CHILD_CONTEXT {
    BUS_CONTEXT *Bus;WDFDEVICE Device;ULONG Function;
    CEN_PLATFORM_INTERFACE Platform;BUS_INTERFACE_STANDARD Config;
    UCHAR Identity[PCI_COMMON_HDR_LENGTH];
} CHILD_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CHILD_CONTEXT,ChildContext)
typedef struct _ALLOCATION {PVOID Base;} ALLOCATION;
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD BusAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE BusPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE BusRelease;
EVT_WDF_DEVICE_D0_ENTRY BusD0Entry;
EVT_WDF_DEVICE_D0_EXIT BusD0Exit;
EVT_WDF_DEVICE_QUERY_STOP BusQueryStop;
EVT_WDF_DEVICE_QUERY_REMOVE BusQueryRemove;
EVT_WDF_DEVICE_SURPRISE_REMOVAL BusSurpriseRemoval;
EVT_WDF_DEVICE_PROCESS_QUERY_INTERFACE_REQUEST ChildQuery;

static VOID DelayUs(void *Context,unsigned Us) {
    LARGE_INTEGER interval;UNREFERENCED_PARAMETER(Context);
    if(Us<50){KeStallExecutionProcessor(Us);return;}
    interval.QuadPart=-(LONGLONG)Us*10;KeDelayExecutionThread(KernelMode,FALSE,&interval);
}
/* Bounds PCIe waits in wall time; a 100 us sleep can last a whole tick. */
static uint64_t NowUs(void *Context){UNREFERENCED_PARAMETER(Context);return KeQueryInterruptTime()/10;}
/* Aura N1 guest calls (src/hv/windows/windows_n1.h in the Aura tree). */
#define N1_READ_CALL    0x4e3152443332ULL /* "N1RD32" */
#define N1_READ_ACK     0x4e3141434b31ULL /* "N1ACK1" */
#define N1_CAPS_ADDRESS 0x4e3143415053ULL /* "N1CAPS" */
#define N1_RELINK_CALL  0x4e31524c4e4bULL /* "N1RLNK" */
#define N1_RELINK_ACK   0x4e31524c414bULL /* "N1RLAK" */
#define N1_TLBI_CALL    0x4e31544c4249ULL /* "N1TLBI" */
#define N1_TLBI_ACK     0x4e31544c414bULL /* "N1TLAK" */
static VOID Hvc(UINT64 X[4]) {
    register UINT64 x0 __asm__("x0")=X[0];register UINT64 x1 __asm__("x1")=X[1];
    register UINT64 x2 __asm__("x2")=X[2];register UINT64 x3 __asm__("x3")=X[3];
    __asm__ __volatile__("hvc #0":"+r"(x0),"+r"(x1),"+r"(x2),"+r"(x3)::"memory");
    X[0]=x0;X[1]=x1;X[2]=x2;X[3]=x3;
}
/* Ask EL2 to re-run the N1 handoff bring-up. The capability is probed through
 * the census call first: every census-capable Aura answers it, and images
 * without relink answer INVALID, so they never receive the relink call. Aura
 * serves N1 calls on the boot CPU only, hence the affinity. */
static int Relink(void *Context,uint32_t Info[4]) {
    UINT64 x[4];KAFFINITY old;int result=1;
    UNREFERENCED_PARAMETER(Context);
    old=KeSetSystemAffinityThreadEx((KAFFINITY)1);
    x[0]=N1_READ_CALL;x[1]=N1_CAPS_ADDRESS;x[2]=1;x[3]=0;Hvc(x);
    Info[0]=(uint32_t)x[1];Info[1]=(uint32_t)x[2];Info[2]=Info[3]=0;
    if(x[0]==N1_READ_ACK && x[1]==0 && (x[2]&1)) {
        x[0]=N1_RELINK_CALL;x[1]=0;x[2]=1;x[3]=0;Hvc(x);
        Info[2]=(uint32_t)x[1];Info[3]=(uint32_t)x[2];
        result=x[0]==N1_RELINK_ACK && x[1]==0?0:-1;
    }
    KeRevertToUserAffinityThreadEx(old);
    return result;
}
/* T8152 Gen3 DART TLB invalidation via Aura EL2 (shared TLBI aperture stays
 * outside guest Stage-2). Only SID 0 is permitted; boot CPU affinity matches
 * the census/relink HVC contract. */
static int Gen3Tlbi(BUS_CONTEXT *b,uint32_t Sid) {
    UINT64 x[4];KAFFINITY old;int result;
    UNREFERENCED_PARAMETER(b);
    if(Sid!=0)return -1;
    old=KeSetSystemAffinityThreadEx((KAFFINITY)1);
    x[0]=N1_TLBI_CALL;x[1]=Sid;x[2]=1;x[3]=0;Hvc(x);
    result=(x[0]==N1_TLBI_ACK && x[1]==0)?0:-1;
    KeRevertToUserAffinityThreadEx(old);
    return result;
}
static PUCHAR Register(BUS_CONTEXT *b,enum cen_pcie_space Space,unsigned Function,ULONG Offset,unsigned Width) {
    ULONG index;SIZE_T delta=Offset;
    if((Width!=2 && Width!=4) || (Offset&(Width-1)))return NULL;
    switch(Space) {
    case CEN_ECAM:
        if(Function>3 || Offset>0x1000-Width)return NULL;
        index=0;delta+=(Function==3?0:0x100000+Function*0x1000);break;
    case CEN_PORT:index=2;break;
    case CEN_PHY:index=3;break;
    case CEN_PAD:index=4;break;
    default:return NULL;
    }
    return b->Mapped[index] && delta<=Sizes[index]-Width?b->Mapped[index]+delta:NULL;
}
static int ReadPcie(void *Context,enum cen_pcie_space Space,unsigned Function,uint32_t Offset,unsigned Width,uint32_t *Value) {
    PUCHAR r=Register(Context,Space,Function,Offset,Width);if(!r)return -1;
    *Value=Width==2?READ_REGISTER_USHORT((PUSHORT)r):READ_REGISTER_ULONG((PULONG)r);return 0;
}
static int WritePcie(void *Context,enum cen_pcie_space Space,unsigned Function,uint32_t Offset,unsigned Width,uint32_t Value) {
    PUCHAR r=Register(Context,Space,Function,Offset,Width);if(!r)return -1;
    if(Width==2)WRITE_REGISTER_USHORT((PUSHORT)r,(USHORT)Value);else WRITE_REGISTER_ULONG((PULONG)r,Value);
    KeMemoryBarrier();return 0;
}
static int ReadCore(void *Context,enum cen_space Space,unsigned Function,uint32_t Offset,uint32_t *Value) {
    BUS_CONTEXT *b=Context;PUCHAR r;
    if(Space==CEN_PCI)return ReadPcie(b,CEN_ECAM,Function,Offset,4,Value);
    if(Offset&3)return -1;
    if(Space==CEN_DART) {if(Offset>Sizes[1]-4 || !b->Mapped[1])return -1;r=b->Mapped[1]+Offset;}
    else {if(Function>2 || !b->Bars[Function] || Offset>b->BarLengths[Function]-4)return -1;r=b->Bars[Function]+Offset;}
    *Value=READ_REGISTER_ULONG((PULONG)r);return 0;
}
static int WriteCore(void *Context,enum cen_space Space,unsigned Function,uint32_t Offset,uint32_t Value) {
    BUS_CONTEXT *b=Context;PUCHAR r;
    if(Space==CEN_PCI)return WritePcie(b,CEN_ECAM,Function,Offset,4,Value);
    if(Offset&3)return -1;
    if(Space==CEN_DART) {
        if(Offset==CEN_DART_GEN3_TLBI_REG)return Gen3Tlbi(b,Value);
        if(Offset>Sizes[1]-4 || !b->Mapped[1])return -1;
        r=b->Mapped[1]+Offset;
    }
    else {if(Function>2 || !b->Bars[Function] || Offset>b->BarLengths[Function]-4)return -1;r=b->Bars[Function]+Offset;}
    WRITE_REGISTER_ULONG((PULONG)r,Value);KeMemoryBarrier();return 0;
}
static int Barrier(void *Context){UNREFERENCED_PARAMETER(Context);KeMemoryBarrier();return 0;}
static void DelayMs(void *Context,unsigned Ms){DelayUs(Context,Ms*1000);}
static int Allocate(void *Context,size_t Bytes,struct cen_memory *Memory) {
    BUS_CONTEXT *b=Context;
    PHYSICAL_ADDRESS low={0},high,boundary={0},pa;ALLOCATION *a;
    MEMORY_CACHING_TYPE cache;
    high.QuadPart=(1LL<<42)-1;
    if(!Bytes || Bytes>64*1024*1024 || (Bytes&0x3fff))return -1;
    a=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*a),CEN_TAG);if(!a)return -1;
    /* The DART sees only the physical address, which must be 16 KiB aligned.
     * Windows maps contiguous memory with 4 KiB pages at an unrelated VA, and
     * freeing then reallocating returns the same block, so demanding a
     * congruent VA failed deterministically on J813 (N1-11, CEN_MEMORY).
     * Keep DART page tables (allocated during cen_core_init before tables.va is
     * populated) MmNonCached so the DART walker sees PTEs without cache cleans,
     * while endpoint DMA buffers use MmCached (pcie@1cb0000000 is hardware
     * dma-coherent) so ring descriptors and packet buffers stay in CPU cache. */
    cache=(!b || !b->Provider.Core.tables.va)?MmNonCached:MmCached;
    a->Base=MmAllocateContiguousMemorySpecifyCacheNode(Bytes+0x4000,low,high,boundary,cache,MM_ANY_NODE_OK);
    if(a->Base) {
        SIZE_T offset;pa=MmGetPhysicalAddress(a->Base);
        offset=(SIZE_T)(-(UINT64)pa.QuadPart)&0x3fff;
        Memory->va=(PUCHAR)a->Base+offset;Memory->pa=pa.QuadPart+offset;Memory->size=Bytes;Memory->token=a;return 0;
    }
    ExFreePoolWithTag(a,CEN_TAG);return -1;
}
static void Free(void *Context,struct cen_memory *Memory) {
    ALLOCATION *a=Memory->token;UNREFERENCED_PARAMETER(Context);
    MmFreeContiguousMemory(a->Base);ExFreePoolWithTag(a,CEN_TAG);
}
static int MapBar(BUS_CONTEXT *b,unsigned Function) {
    PHYSICAL_ADDRESS pa;SIZE_T length=b->Pcie.bar_size[Function];
    if(length<0x4000 || length>0x200000)return -1;
    if(b->Bars[Function]) {
        if(b->BarLengths[Function]==length)return 0;
        if(b->Children[0] || b->Children[1])return -1;
        MmUnmapIoSpace(b->Bars[Function],b->BarLengths[Function]);b->Bars[Function]=NULL;
    }
    pa.QuadPart=Bases[5]+Function*0x200000;
    b->Bars[Function]=MmMapIoSpaceEx(pa,length,PAGE_READWRITE|PAGE_NOCACHE);
    if(!b->Bars[Function])return -1;b->BarLengths[Function]=length;return 0;
}
static int PrepareRadio(void *Context,unsigned Function,uint64_t Msi) {
    BUS_CONTEXT *b=Context;if(cen_pcie_prepare(&b->Pcie,Function,Msi))return -1;return MapBar(b,Function);
}
static int Cycle(void *Context){return cen_pcie_cycle(&((BUS_CONTEXT *)Context)->Pcie);}
static int Quiet(void *Context,int Function) {
    BUS_CONTEXT *b=Context;
    /* The first drain also returns the cold endpoint to ROM with BME clear. */
    if(Function<0 && !b->InitialDrain) {
        uint32_t stage;
        /* Cold ROM straight from Aura's handoff or EL2 relink, BME clear on
         * every function: admit it as drained, as Linux does. The measured
         * port cycle runs at ROM stage 4 during boot instead. */
        if(!cen_pcie_cold(&b->Pcie) && !ReadCore(b,CEN_BAR,0,0x8000,&stage) && !stage) {
            b->InitialDrain=TRUE;b->ColdAdmitted=TRUE;return 0;
        }
        if(cen_pcie_cycle(&b->Pcie))return -1;b->InitialDrain=TRUE;return 0;
    }
    return cen_pcie_quiet(&b->Pcie,Function);
}
static int Authenticate(void *Context,const void *Firmware,size_t Length) {
    BUS_CONTEXT *b=Context;BCRYPT_ALG_HANDLE alg=NULL;UCHAR digest[32];NTSTATUS status;
    if(Firmware!=b->Firmware || Length!=b->FirmwareLength)return -1;
    status=BCryptOpenAlgorithmProvider(&alg,BCRYPT_SHA256_ALGORITHM,NULL,0);
    if(NT_SUCCESS(status))status=BCryptHash(alg,NULL,0,(PUCHAR)Firmware,(ULONG)Length,digest,sizeof(digest));
    if(alg)BCryptCloseAlgorithmProvider(alg,0);
    return NT_SUCCESS(status) && RtlCompareMemory(digest,b->FirmwareHash,32)==32?0:-1;
}
static VOID BusReadLiveAdtIdentity(BUS_CONTEXT *b,ULONG *AdtBoardIdOut) {
    if(AdtBoardIdOut)*AdtBoardIdOut=0;
    b->TargetType[0]='\0';
#if defined(_M_ARM64) || defined(__aarch64__)
    {
        PHYSICAL_ADDRESS adtPhys;
        uint64_t mmfr0=(uint64_t)_ReadStatusReg(ARM64_SYSREG(3,0,0,7,0));
        uint64_t adtPa=AppleAdtAuraEl2PaFromMmfr0(mmfr0);
        const uint8_t *probe;const uint8_t *full;uint32_t chipId,mapBytes,boardId=0;
        adtPhys.QuadPart=(LONGLONG)adtPa;
        probe=(const uint8_t *)MmMapIoSpaceEx(adtPhys,APPLE_ADT_PROBE_BYTES,PAGE_READONLY);
        if(!probe)return;
        chipId=AppleAdtDetectChipId(probe,APPLE_ADT_PROBE_BYTES);
        (void)AppleAdtQueryTargetType(probe,APPLE_ADT_PROBE_BYTES,b->TargetType,sizeof(b->TargetType),1u);
        MmUnmapIoSpace((PVOID)probe,APPLE_ADT_PROBE_BYTES);
        if(chipId!=0u && AdtBoardIdOut) {
            mapBytes=AppleAdtMapBytesForChip(chipId);
            full=(const uint8_t *)MmMapIoSpaceEx(adtPhys,mapBytes,PAGE_READONLY);
            if(full) {
                if(AppleAdtDetectBoardId(full,mapBytes,&boardId))*AdtBoardIdOut=boardId;
                MmUnmapIoSpace((PVOID)full,mapBytes);
            }
        }
    }
#else
    UNREFERENCED_PARAMETER(b);UNREFERENCED_PARAMETER(AdtBoardIdOut);
#endif
}
static NTSTATUS TryLoadFirmwarePath(BUS_CONTEXT *b,PCWSTR PathStr,ULONG BoardId) {
    UNICODE_STRING path;OBJECT_ATTRIBUTES attributes;HANDLE file=NULL;
    IO_STATUS_BLOCK io;FILE_STANDARD_INFORMATION info;NTSTATUS status;
    RtlInitUnicodeString(&path,PathStr);
    InitializeObjectAttributes(&attributes,&path,OBJ_KERNEL_HANDLE|OBJ_CASE_INSENSITIVE,NULL,NULL);
    status=ZwCreateFile(&file,FILE_READ_DATA|SYNCHRONIZE,&attributes,&io,NULL,FILE_ATTRIBUTE_NORMAL,FILE_SHARE_READ,
        FILE_OPEN,FILE_NON_DIRECTORY_FILE|FILE_SYNCHRONOUS_IO_NONALERT,NULL,0);
    if(!NT_SUCCESS(status))return status;
    status=ZwQueryInformationFile(file,&io,&info,sizeof(info),FileStandardInformation);
    if(NT_SUCCESS(status) && (info.EndOfFile.QuadPart<0x30 || info.EndOfFile.QuadPart>64*1024*1024))status=STATUS_INVALID_IMAGE_FORMAT;
    if(NT_SUCCESS(status)) {
        b->FirmwareLength=(ULONG)info.EndOfFile.QuadPart;
        b->Firmware=ExAllocatePool2(POOL_FLAG_NON_PAGED,b->FirmwareLength,CEN_TAG);
        if(!b->Firmware)status=STATUS_INSUFFICIENT_RESOURCES;
        else {
            status=ZwReadFile(file,NULL,NULL,NULL,&io,b->Firmware,b->FirmwareLength,NULL,NULL);
            if(NT_SUCCESS(status) && io.Information!=b->FirmwareLength)status=STATUS_END_OF_FILE;
        }
    }
    ZwClose(file);
    if(NT_SUCCESS(status) && Authenticate(b,b->Firmware,b->FirmwareLength)==0) {
        b->BoardId=BoardId;
        return STATUS_SUCCESS;
    }
    if(NT_SUCCESS(status))status=STATUS_INVALID_IMAGE_HASH;
    if(b->Firmware){ExFreePoolWithTag(b->Firmware,CEN_TAG);b->Firmware=NULL;}
    b->FirmwareLength=0;
    return status;
}
static NTSTATUS LoadFirmware(BUS_CONTEXT *b) {
    DECLARE_CONST_UNICODE_STRING(name,L"FirmwareSha256");
    /* Each FTAB is board-specific; authenticate inside the candidate loop so a
     * universal multi-board Windows image carrying multiple *-ftab.bin files
     * tries the live ADT target-type first and falls through on hash mismatch. */
    typedef struct { PCWSTR Path; ULONG BoardId; } FTAB_PATH;
    static const FTAB_PATH j813Paths[3]={
        {L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\j815-ftab.bin",0x26},
        {L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\j813-ftab.bin",0x24},
        {L"\\SystemRoot\\System32\\drivers\\AppleN1-25G76.ftab",0x24},
    };
    static const FTAB_PATH j804Paths[3]={
        {L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\j804-ftab.bin",0x22},
        {L"\\SystemRoot\\System32\\drivers\\j804-ftab-ticket.bin",0x22},
        {L"\\SystemRoot\\System32\\drivers\\j804-ftab.bin",0x22},
    };
    static const FTAB_PATH t6050Paths[8]={
        {L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\j714s-ftab.bin",0x22},
        {L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\j716s-ftab.bin",0x22},
        {L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\j714c-ftab.bin",0x22},
        {L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\j716c-ftab.bin",0x22},
        {L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\k114s-ftab.bin",0x22},
        {L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\k116s-ftab.bin",0x22},
        {L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\k114c-ftab.bin",0x22},
        {L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\k116c-ftab.bin",0x22},
    };
    const FTAB_PATH *paths=(b->ChipId==0x6050u)?t6050Paths:(b->Pcie.t8152?j804Paths:j813Paths);
    ULONG pathCount=(b->ChipId==0x6050u)?RTL_NUMBER_OF(t6050Paths):(b->Pcie.t8152?RTL_NUMBER_OF(j804Paths):RTL_NUMBER_OF(j813Paths));
    WDFKEY key;ULONG length=0,type=0,i,adtBoardId=0;
    NTSTATUS status,lastStatus=STATUS_OBJECT_NAME_NOT_FOUND;
    b->BoardId=(b->ChipId==0x6050u || b->Pcie.t8152)?0x22:0x24;
    BusReadLiveAdtIdentity(b,&adtBoardId);
    status=WdfDeviceOpenRegistryKey(b->Device,PLUGPLAY_REGKEY_DEVICE,KEY_READ,WDF_NO_OBJECT_ATTRIBUTES,&key);
    if(!NT_SUCCESS(status))return status;
    status=WdfRegistryQueryValue(key,&name,sizeof(b->FirmwareHash),b->FirmwareHash,&length,&type);WdfRegistryClose(key);
    if(!NT_SUCCESS(status) || type!=REG_BINARY || length!=32)return STATUS_INVALID_IMAGE_HASH;
    if(b->TargetType[0]!='\0') {
        static const WCHAR kPrefix[]=L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\";
        static const WCHAR kSuffix[]=L"-ftab.bin";
        WCHAR dynPath[160];size_t pos=0,k;
        ULONG dynBoardId=adtBoardId?adtBoardId:b->BoardId;
        if(b->ChipId==0x8142u && dynBoardId!=0x24u && dynBoardId!=0x26u)
            dynBoardId=(b->TargetType[0]=='j' && b->TargetType[1]=='8' && b->TargetType[2]=='1' && b->TargetType[3]=='5')?0x26u:0x24u;
        for(k=0;kPrefix[k]!=L'\0' && pos+1<RTL_NUMBER_OF(dynPath);k++)dynPath[pos++]=kPrefix[k];
        for(k=0;b->TargetType[k]!='\0' && pos+1<RTL_NUMBER_OF(dynPath);k++)dynPath[pos++]=(WCHAR)(unsigned char)b->TargetType[k];
        for(k=0;kSuffix[k]!=L'\0' && pos+1<RTL_NUMBER_OF(dynPath);k++)dynPath[pos++]=kSuffix[k];
        dynPath[pos]=L'\0';
        status=TryLoadFirmwarePath(b,dynPath,dynBoardId);
        if(NT_SUCCESS(status))return STATUS_SUCCESS;
        if(status!=STATUS_OBJECT_NAME_NOT_FOUND)lastStatus=status;
    }
    for(i=0;i<pathCount;i++) {
        ULONG candidateBoardId=(b->ChipId==0x6050u && adtBoardId!=0u)?adtBoardId:paths[i].BoardId;
        status=TryLoadFirmwarePath(b,paths[i].Path,candidateBoardId);
        if(NT_SUCCESS(status))return STATUS_SUCCESS;
        if(status!=STATUS_OBJECT_NAME_NOT_FOUND || lastStatus==STATUS_OBJECT_NAME_NOT_FOUND)lastStatus=status;
    }
    return lastStatus;
}
/* The Wi-Fi image names its own build: "Rev a.b.c" (e.g. "Rev 92.4.10" or
 * "Rev 72.129.725"). Returns (a << 16) | (min(b,255) << 8) | min(c,255) from
 * the first well-formed occurrence, 0 if none. Minor and patch are clamped
 * rather than rejected when > 255 so real Apple N1 builds (such as J813 25G76
 * "Rev 72.129.725") do not fail parsing and fall back to 0. */
static ULONG FirmwareRevision(const UCHAR *Image, ULONG Length) {
    ULONG i,j,part,value[3],digits;
    for(i=0;Image && i+8<=Length;i++) {
        if(Image[i]!='R'||Image[i+1]!='e'||Image[i+2]!='v'||Image[i+3]!=' ')continue;
        j=i+4;
        for(part=0;part<3;part++) {
            value[part]=0;digits=0;
            while(j<Length && Image[j]>='0' && Image[j]<='9' && digits<5){value[part]=value[part]*10+(Image[j]-'0');j++;digits++;}
            if(!digits)break;
            if(part==0 && value[0]>65535)break;
            if(part<2){if(j>=Length||Image[j]!='.')break;j++;}
            else if(j<Length && Image[j]>='0' && Image[j]<='9')break;
        }
        if(part==3) {
            ULONG minor=value[1]>255?255:value[1];
            ULONG patch=value[2]>255?255:value[2];
            return (value[0]<<16)|(minor<<8)|patch;
        }
    }
    return 0;
}
static VOID ConfigReference(PVOID Context) {
    CHILD_CONTEXT *c=Context;
    WdfObjectReference(c->Device);WdfObjectReference(c->Bus->Device);
    InterlockedIncrement(&c->Bus->ConfigReferences);
}
static VOID ConfigDereference(PVOID Context) {
    CHILD_CONTEXT *c=Context;WDFDEVICE child=c->Device,parent=c->Bus->Device;
    InterlockedDecrement(&c->Bus->ConfigReferences);
    WdfObjectDereference(parent);WdfObjectDereference(child);
}
static ULONG ConfigRead(PVOID Context,ULONG Which,PVOID Buffer,ULONG Offset,ULONG Length) {
    CHILD_CONTEXT *c=Context;
    if(Which!=PCI_WHICHSPACE_CONFIG || !Buffer || Offset>sizeof(c->Identity) || Length>sizeof(c->Identity)-Offset)return 0;
    /* This is the immutable identity/header interface used by CenPrepare.
     * Never access ECAM from a consumer during reset, power-down or removal. */
    RtlCopyMemory(Buffer,c->Identity+Offset,Length);
    return Length;
}
static ULONG ConfigWrite(PVOID Context,ULONG Which,PVOID Buffer,ULONG Offset,ULONG Length) {
    UNREFERENCED_PARAMETER(Context);UNREFERENCED_PARAMETER(Which);UNREFERENCED_PARAMETER(Buffer);
    UNREFERENCED_PARAMETER(Offset);UNREFERENCED_PARAMETER(Length);return 0;
}
NTSTATUS ChildQuery(WDFDEVICE Device,LPGUID Guid,PINTERFACE Interface,PVOID Data) {
    CHILD_CONTEXT *c=ChildContext(Device);UNREFERENCED_PARAMETER(Guid);UNREFERENCED_PARAMETER(Interface);UNREFERENCED_PARAMETER(Data);
    return c->Bus->Closing?STATUS_DELETE_PENDING:STATUS_SUCCESS;
}
static NTSTATUS MakeChildren(BUS_CONTEXT *b) {
    unsigned i;NTSTATUS status;WDF_QUERY_INTERFACE_CONFIG query;
    for(i=0;i<2;i++) {
        PWDFDEVICE_INIT init=WdfPdoInitAllocate(b->Device);WDF_OBJECT_ATTRIBUTES a;WDF_PDO_EVENT_CALLBACKS callbacks;
        UNICODE_STRING id,instance;CHILD_CONTEXT *c;
        if(!init)return STATUS_INSUFFICIENT_RESOURCES;
        RtlInitUnicodeString(&id,i?L"AURORA\\N1BETA":L"AURORA\\N1ALPHA");RtlInitUnicodeString(&instance,i?L"2":L"1");
        status=WdfPdoInitAssignDeviceID(init,&id);if(NT_SUCCESS(status))status=WdfPdoInitAddHardwareID(init,&id);
        if(NT_SUCCESS(status))status=WdfPdoInitAssignInstanceID(init,&instance);
        if(!NT_SUCCESS(status)){WdfDeviceInitFree(init);return status;}
        /* No PnP resources for a radio PDO: its BAR lies inside this device's
         * exclusive BAR-window grant and would fail arbitration (Code 12). The
         * platform interface carries the sub-allocated range instead. */
        WDF_PDO_EVENT_CALLBACKS_INIT(&callbacks);WdfPdoInitSetEventCallbacks(init,&callbacks);
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a,CHILD_CONTEXT);a.ExecutionLevel=WdfExecutionLevelPassive;
        status=WdfDeviceCreate(&init,&a,&b->Children[i]);if(!NT_SUCCESS(status)){if(init)WdfDeviceInitFree(init);return status;}
        c=ChildContext(b->Children[i]);c->Bus=b;c->Device=b->Children[i];c->Function=i+1;
        READ_REGISTER_BUFFER_UCHAR(b->Mapped[0]+0x100000+c->Function*0x1000,c->Identity,sizeof(c->Identity));
        status=CenPlatformProviderBindRadio(&b->Provider,i+1,WdfDeviceWdmGetDeviceObject(b->Children[i]));if(!NT_SUCCESS(status))return status;
    }
    for(i=0;i<2;i++) {
        CHILD_CONTEXT *c=ChildContext(b->Children[i]);
        status=CenPlatformProviderDescribe(&b->Provider,&c->Platform);if(!NT_SUCCESS(status))return status;
        if(!b->Bars[c->Function] || b->BarLengths[c->Function]<0x4000)return STATUS_DEVICE_CONFIGURATION_ERROR;
        c->Platform.BarStart.QuadPart=(LONGLONG)(Bases[5]+c->Function*0x200000);c->Platform.BarLength=(ULONG)b->BarLengths[c->Function];
        WDF_QUERY_INTERFACE_CONFIG_INIT(&query,(PINTERFACE)&c->Platform,&PlatformGuid,ChildQuery);
        status=WdfDeviceAddQueryInterface(b->Children[i],&query);if(!NT_SUCCESS(status))return status;
        c->Config.Size=sizeof(c->Config);c->Config.Version=1;c->Config.Context=c;c->Config.InterfaceReference=ConfigReference;
        c->Config.InterfaceDereference=ConfigDereference;c->Config.GetBusData=ConfigRead;c->Config.SetBusData=ConfigWrite;
        WDF_QUERY_INTERFACE_CONFIG_INIT(&query,(PINTERFACE)&c->Config,&BusGuid,ChildQuery);
        status=WdfDeviceAddQueryInterface(b->Children[i],&query);if(!NT_SUCCESS(status))return status;
    }
    for(i=0;i<2;i++){status=WdfFdoAddStaticChild(b->Device,b->Children[i]);if(!NT_SUCCESS(status))return status;}
    return STATUS_SUCCESS;
}
static VOID Unmap(BUS_CONTEXT *b) {
    unsigned i;
    for(i=0;i<3;i++)if(b->Bars[i]){MmUnmapIoSpace(b->Bars[i],b->BarLengths[i]);b->Bars[i]=NULL;}
    for(i=0;i<5;i++)if(b->Mapped[i]){MmUnmapIoSpace(b->Mapped[i],Sizes[i]);b->Mapped[i]=NULL;}
    if(b->Firmware){ExFreePoolWithTag(b->Firmware,CEN_TAG);b->Firmware=NULL;}b->ResourcesHeld=FALSE;
}
/* One bounded record per start, success or failure, so a hardware start
 * names its stage: phase 0 ok, 1 PCIe init, 2 BAR map, 3 ROM stage,
 * 4 core init (first drain), 5 firmware boot, 6 children. */
static VOID RecordStart(WDFDEVICE Device,BUS_CONTEXT *b,ULONG Phase,NTSTATUS Status) {
    DECLARE_CONST_UNICODE_STRING(name,L"AppleCentauriBusStartV1");
    WDFKEY key;ULONG rec[12];uint32_t pad=0;
    (void)ReadPcie(b,CEN_PAD,0,0,4,&pad);
    rec[0]=0x31534243u;rec[1]=Phase;rec[2]=(ULONG)Status;rec[3]=b->Pcie.step;
    rec[4]=b->Pcie.last;rec[5]=b->Pcie.advisory;rec[6]=pad;rec[7]=b->Pcie.lanes;
    rec[8]=(ULONG)b->Provider.Core.phase;rec[9]=(ULONG)b->Provider.Core.error;
    rec[10]=(b->Pcie.clamped?1u:0)|(b->Pcie.link_up?2u:0)|(b->Pcie.failed?4u:0)|(b->InitialDrain?8u:0)|
        (b->Pcie.recovery?16u:0)|(b->Pcie.recovery==2?32u:0)|(b->Pcie.relinked<<6)|(b->ColdAdmitted?256u:0);
    rec[11]=b->Pcie.pad;
    if(!NT_SUCCESS(WdfDeviceOpenRegistryKey(Device,PLUGPLAY_REGKEY_DEVICE,KEY_READ|KEY_WRITE,
        WDF_NO_OBJECT_ATTRIBUTES,&key)))return;
    (void)WdfRegistryAssignValue(key,&name,REG_BINARY,sizeof(rec),rec);
    if(b->Pcie.snapped) {
        /* Magic CBN1, then cen_pcie.snap[16]: the state that made init recover. */
        DECLARE_CONST_UNICODE_STRING(snapName,L"AppleCentauriBusSnapV1");
        ULONG snap[17];unsigned i;
        snap[0]=0x314e4243u;for(i=0;i<16;i++)snap[i+1]=b->Pcie.snap[i];
        (void)WdfRegistryAssignValue(key,&snapName,REG_BINARY,sizeof(snap),snap);
    }
    if(b->Pcie.relinked) {
        /* Magic CBR1, outcome (1 not offered, 2 failed, 3 relinked), then
         * caps status, caps value, relink status, relink detail from EL2. */
        DECLARE_CONST_UNICODE_STRING(relinkName,L"AppleCentauriBusRelinkV1");
        ULONG relink[6];unsigned i;
        relink[0]=0x31524243u;relink[1]=b->Pcie.relinked;
        for(i=0;i<4;i++)relink[i+2]=b->Pcie.relink_info[i];
        (void)WdfRegistryAssignValue(key,&relinkName,REG_BINARY,sizeof(relink),relink);
    }
    WdfRegistryClose(key);
}
/* Teardown trail, written and flushed at every step so the last step before a
 * refused stop/remove or a crash survives it: AppleCentauriBusStopV1 = {CBT1,
 * steps, config references, provider references, core phase, core error,
 * provider last status, Closing | ResourcesHeld << 8 | OwnerHeld << 16, PCIe
 * step and last wait value, abandoned consumer references and leases, then up
 * to 12 (step, status) pairs oldest first}. Steps: 0x01 query stop, 0x02
 * query remove, 0x03 surprise removal, 0x10 D0 exit (status = target state),
 * 0x20 release, 0x21 config references held, 0x22 provider stop, 0x23 PCIe
 * quiet (no provider owner), 0x24 released, 0x30 prepare after a stop. */
static VOID BusMark(BUS_CONTEXT *b,ULONG Step,NTSTATUS Status) {
    DECLARE_CONST_UNICODE_STRING(name,L"AppleCentauriBusStopV1");
    WDFKEY key;ULONG r[12+24],i,n,count;
    n=++b->StopCount;b->StopTrail[(n-1)%12][0]=Step;b->StopTrail[(n-1)%12][1]=(ULONG)Status;
    r[0]=0x31544243u;r[1]=n;r[2]=(ULONG)InterlockedCompareExchange(&b->ConfigReferences,0,0);
    r[3]=(ULONG)InterlockedCompareExchange(&b->Provider.References,0,0);
    r[4]=(ULONG)b->Provider.Core.phase;r[5]=(ULONG)b->Provider.Core.error;r[6]=(ULONG)b->Provider.LastStatus;
    r[7]=(b->Closing?1u:0)|(b->ResourcesHeld?0x100u:0)|(b->Provider.OwnerHeld?0x10000u:0);
    r[8]=b->Pcie.step;r[9]=b->Pcie.last;r[10]=b->Provider.AbandonedReferences;r[11]=b->Provider.AbandonedLeases;
    count=n<12?n:12;
    for(i=0;i<12;i++){ULONG k=(n-count+i)%12;r[12+2*i]=i<count?b->StopTrail[k][0]:0;r[13+2*i]=i<count?b->StopTrail[k][1]:0;}
    if(!NT_SUCCESS(WdfDeviceOpenRegistryKey(b->Device,PLUGPLAY_REGKEY_DEVICE,KEY_READ|KEY_WRITE,
        WDF_NO_OBJECT_ATTRIBUTES,&key)))return;
    (void)WdfRegistryAssignValue(key,&name,REG_BINARY,sizeof(r),r);
    (void)ZwFlushKey(WdfRegistryWdmGetHandle(key));
    WdfRegistryClose(key);
}
/* Recovery requested by a radio consumer (RequestRecovery): restart this
 * device, which removes the radios, quiets the whole N1 (clamp/PERST) and
 * reloads the firmware on the next prepare. At most once per start and three
 * times per hour. AppleCentauriBusRecoveryV1 = {CBY1, requests, refused, last
 * function, last reason, last outcome (1 restart requested, 2 refused by the
 * hourly limit, 3 already requested this start), then the last four request
 * times (100 ns, low|high pairs)}. When the consumer allows it, the firmware
 * crash region is recorded first: AppleCentauriBusCrashV1 = {CBC1, function,
 * reason, region length, captured length, then up to 16 KiB of the region};
 * the region bytes only with the administrator opt-in described below. */
#define BUS_RECOVERY_WINDOW (3600LL*10000000LL)
#define BUS_RECOVERY_LIMIT 3
#define BUS_CRASH_CAPTURE 0x4000u
static VOID BusRecordCrash(BUS_CONTEXT *b,ULONG Function,ULONG Reason) {
    DECLARE_CONST_UNICODE_STRING(name,L"AppleCentauriBusCrashV1");
    DECLARE_CONST_UNICODE_STRING(optInName,L"AppleCentauriBusCaptureCrash");
    const uint8_t *data=NULL;size_t length=0;ULONG captured,*rec,optIn=0;WDFKEY key;int result;
    /* Device keys under Enum are readable by unprivileged accounts, so firmware
     * bytes are recorded only when an administrator opted in for diagnosis
     * (DWORD AppleCentauriBusCaptureCrash=1 on this device's key; clear it
     * afterwards). Without it only the header (lengths, reason) is kept. */
    if(NT_SUCCESS(WdfDeviceOpenRegistryKey(b->Device,PLUGPLAY_REGKEY_DEVICE,KEY_READ,WDF_NO_OBJECT_ATTRIBUTES,&key))) {
        if(!NT_SUCCESS(WdfRegistryQueryULong(key,&optInName,&optIn)))optIn=0;
        WdfRegistryClose(key);
    }
    WdfWaitLockAcquire(b->Lock,NULL);
    result=cen_core_crash(&b->Provider.Core,&data,&length);
    captured=result==CEN_OK && optIn==1?(ULONG)min(length,(size_t)BUS_CRASH_CAPTURE):0;
    rec=ExAllocatePool2(POOL_FLAG_NON_PAGED,5*sizeof(ULONG)+captured,CEN_TAG);
    if(rec) {
        rec[0]=0x31434243u;rec[1]=Function;rec[2]=Reason;rec[3]=result==CEN_OK?(ULONG)length:0;rec[4]=captured;
        if(captured)RtlCopyMemory(rec+5,data,captured);
    }
    WdfWaitLockRelease(b->Lock);
    if(!rec)return;
    if(NT_SUCCESS(WdfDeviceOpenRegistryKey(b->Device,PLUGPLAY_REGKEY_DEVICE,KEY_READ|KEY_WRITE,WDF_NO_OBJECT_ATTRIBUTES,&key))) {
        (void)WdfRegistryAssignValue(key,&name,REG_BINARY,5*sizeof(ULONG)+captured,rec);
        (void)ZwFlushKey(WdfRegistryWdmGetHandle(key));WdfRegistryClose(key);
    }
    ExFreePoolWithTag(rec,CEN_TAG);
}
static VOID BusRecover(PVOID Context,ULONG Function,ULONG Reason,BOOLEAN CaptureCrash) {
    DECLARE_CONST_UNICODE_STRING(name,L"AppleCentauriBusRecoveryV1");
    BUS_CONTEXT *b=Context;WDFKEY key=NULL;ULONG rec[14]={0},length=0,type=0,recent=0,outcome,i;LARGE_INTEGER now;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
    KeQuerySystemTimePrecise(&now);
    if(NT_SUCCESS(WdfDeviceOpenRegistryKey(b->Device,PLUGPLAY_REGKEY_DEVICE,KEY_READ|KEY_WRITE,WDF_NO_OBJECT_ATTRIBUTES,&key))) {
        if(!NT_SUCCESS(WdfRegistryQueryValue(key,&name,sizeof(rec),rec,&length,&type)) || type!=REG_BINARY ||
           length!=sizeof(rec) || rec[0]!=0x31594243u)RtlZeroMemory(rec,sizeof(rec));
    }
    rec[0]=0x31594243u;rec[1]++;rec[3]=Function;rec[4]=Reason;
    for(i=0;i<4;i++){LONGLONG t=(LONGLONG)rec[6+2*i]|((LONGLONG)rec[7+2*i]<<32);if(t && now.QuadPart-t<BUS_RECOVERY_WINDOW)recent++;}
    if(InterlockedExchange(&b->RecoveryRequested,1))outcome=3;
    else if(recent>=BUS_RECOVERY_LIMIT)outcome=2;
    else outcome=1;
    if(outcome!=1)rec[2]++;
    else{for(i=3;i>0;i--){rec[6+2*i]=rec[4+2*i];rec[7+2*i]=rec[5+2*i];}rec[6]=now.LowPart;rec[7]=(ULONG)now.HighPart;}
    rec[5]=outcome;
    if(key){(void)WdfRegistryAssignValue(key,&name,REG_BINARY,sizeof(rec),rec);(void)ZwFlushKey(WdfRegistryWdmGetHandle(key));WdfRegistryClose(key);}
    if(outcome!=1)return;
    if(CaptureCrash)BusRecordCrash(b,Function,Reason);
    WdfDeviceSetFailed(b->Device,WdfDeviceFailedAttemptRestart);
}
NTSTATUS BusQueryStop(WDFDEVICE Device){BusMark(BusContext(Device),0x01,STATUS_SUCCESS);return STATUS_SUCCESS;}
NTSTATUS BusQueryRemove(WDFDEVICE Device){BusMark(BusContext(Device),0x02,STATUS_SUCCESS);return STATUS_SUCCESS;}
VOID BusSurpriseRemoval(WDFDEVICE Device){BusMark(BusContext(Device),0x03,STATUS_SUCCESS);}
NTSTATUS BusPrepare(WDFDEVICE Device,WDFCMRESLIST Raw,WDFCMRESLIST Translated) {
    static const UINT64 j804Bases[6]={0x1cb0000000,0x388000000,0x388028000,0x38f010000,0x31a00000c,0xb80000000};
    UINT64 t6050Bases[6]={0x1cb0000000,0x410000000,0x410028000,0x417010000,0,0xb80000000};
    BUS_CONTEXT *b=BusContext(Device);ULONG i,j,count,seenJ813=0,seenJ804=0,seenT6050=0,memCount=0,phase;NTSTATUS status;
    BOOLEAN isJ804,isT6050;const UINT64 *bases;
    struct cen_pcie_io io={b,ReadPcie,WritePcie,DelayUs,NowUs,Relink};
    struct cen_host host={b,Allocate,Free,ReadCore,WriteCore,Barrier,DelayMs,Quiet,PrepareRadio,Cycle,Authenticate};
    struct cen_config config={0x8142,0x24,CEN_CORE_PROFILE,{0x100,0x101,0x102},0,0x20000000,0};
    if(b->ResourcesHeld)return STATUS_INVALID_DEVICE_STATE;
    /* A completed stop (resources released) may be followed by a new start on
     * the same device object, e.g. a PnP stop/start; it starts clean. */
    if(b->Closing){BusMark(b,0x30,STATUS_SUCCESS);b->Closing=FALSE;(void)InterlockedExchange(&b->RecoveryRequested,0);}
    count=WdfCmResourceListGetCount(Translated);
    if(count<6 || count>24 || WdfCmResourceListGetCount(Raw)!=count)return STATUS_DEVICE_CONFIGURATION_ERROR;
    for(i=0;i<count;i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR raw=WdfCmResourceListGetDescriptor(Raw,i),r=WdfCmResourceListGetDescriptor(Translated,i);
        UINT64 start;
        BOOLEAN matched=FALSE;
        if(!raw || !r || raw->Type!=r->Type)return STATUS_DEVICE_CONFIGURATION_ERROR;
        /* ACPI private metadata is opaque, not another owned address range. */
        if(r->Type==CmResourceTypeDevicePrivate)continue;
        if(r->Type!=CmResourceTypeMemory ||
           raw->u.Memory.Start.QuadPart!=r->u.Memory.Start.QuadPart || raw->u.Memory.Length!=r->u.Memory.Length ||
           raw->Flags!=CM_RESOURCE_MEMORY_READ_WRITE || r->Flags!=CM_RESOURCE_MEMORY_READ_WRITE ||
           raw->ShareDisposition!=CmResourceShareDeviceExclusive ||
           r->ShareDisposition!=CmResourceShareDeviceExclusive)return STATUS_DEVICE_CONFIGURATION_ERROR;
        memCount++;
        start=(UINT64)r->u.Memory.Start.QuadPart;
        for(j=0;j<6;j++)if(start==Bases[j] && r->u.Memory.Length==Sizes[j]) {
            if(seenJ813&(1u<<j))return STATUS_DEVICE_CONFIGURATION_ERROR;
            seenJ813|=1u<<j;matched=TRUE;break;
        }
        for(j=0;j<6;j++)if(start==j804Bases[j] && r->u.Memory.Length==Sizes[j]) {
            if(seenJ804&(1u<<j))return STATUS_DEVICE_CONFIGURATION_ERROR;
            seenJ804|=1u<<j;matched=TRUE;break;
        }
        for(j=0;j<6;j++) {
            BOOLEAN t6050Match=(j==4)
                ? (r->u.Memory.Length==Sizes[4] && (start&3u)==0u &&
                   start>=0x29c000000ULL && start<0x29c044000ULL)
                : (start==t6050Bases[j] && r->u.Memory.Length==Sizes[j]);
            if(t6050Match) {
                if(seenT6050&(1u<<j))return STATUS_DEVICE_CONFIGURATION_ERROR;
                if(j==4)t6050Bases[4]=start;
                seenT6050|=1u<<j;matched=TRUE;break;
            }
        }
        if(!matched)return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if(memCount!=6 || (seenJ813!=0x3f && seenJ804!=0x3f && seenT6050!=0x3f))return STATUS_DEVICE_CONFIGURATION_ERROR;
    isJ804=(seenJ804==0x3f);
    isT6050=(seenT6050==0x3f);
    bases=isT6050?t6050Bases:(isJ804?j804Bases:Bases);
    b->Pcie.t8152=isJ804?1u:0u;
    b->ChipId=isT6050?0x6050u:(isJ804?0x8152u:0x8142u);
    if(isJ804){config.chip=0x8152;config.board=0x22;}
    else if(isT6050){config.chip=0x6050;config.board=0x22;}
    status=LoadFirmware(b);if(!NT_SUCCESS(status)){Unmap(b);return status;}
    config.board=b->BoardId;
    config.fw_rev=FirmwareRevision(b->Firmware,b->FirmwareLength);
    for(i=0;i<5;i++) {PHYSICAL_ADDRESS pa;pa.QuadPart=bases[i];b->Mapped[i]=MmMapIoSpaceEx(pa,Sizes[i],PAGE_READWRITE|PAGE_NOCACHE);
        if(!b->Mapped[i]){Unmap(b);return STATUS_INSUFFICIENT_RESOURCES;}}
    b->ResourcesHeld=TRUE;
    /* Pin all transport resources before the first hardware mutation. */
    WdfObjectReference(Device);
    if(cen_pcie_init(&b->Pcie,&io)){phase=1;status=STATUS_DEVICE_HARDWARE_ERROR;}
    else if(MapBar(b,0)){phase=2;status=STATUS_DEVICE_HARDWARE_ERROR;}
    else {
        uint32_t stage;
        if(ReadCore(b,CEN_BAR,0,0x8000,&stage) || stage!=0){phase=3;status=STATUS_DEVICE_NOT_READY;}
        else {
            phase=4;status=CenPlatformProviderInitialize(&b->Provider,Device,b->Lock,&host,&config);
            b->Provider.Recover=BusRecover;b->Provider.RecoverContext=b;
            if(NT_SUCCESS(status)){phase=5;status=CenPlatformProviderBoot(&b->Provider,b->Firmware,b->FirmwareLength);}
            if(NT_SUCCESS(status)){phase=6;status=MakeChildren(b);}
            if(NT_SUCCESS(status))phase=0;
        }
    }
    RecordStart(Device,b,phase,status);
    return status;
}
NTSTATUS BusRelease(WDFDEVICE Device,WDFCMRESLIST Resources) {
    BUS_CONTEXT *b=BusContext(Device);NTSTATUS status;UNREFERENCED_PARAMETER(Resources);b->Closing=TRUE;
    BusMark(b,0x20,STATUS_SUCCESS);
    if(!b->ResourcesHeld){Unmap(b);BusMark(b,0x24,STATUS_SUCCESS);return STATUS_SUCCESS;}
    if(InterlockedCompareExchange(&b->ConfigReferences,0,0)){BusMark(b,0x21,STATUS_DEVICE_BUSY);return STATUS_DEVICE_BUSY;}
    if(!b->Provider.OwnerHeld) {
        status=cen_pcie_quiet(&b->Pcie,-1)?STATUS_DEVICE_HARDWARE_ERROR:STATUS_SUCCESS;
        BusMark(b,0x23,status);if(!NT_SUCCESS(status))return status;
    } else {
        status=CenPlatformProviderStop(&b->Provider);BusMark(b,0x22,status);if(!NT_SUCCESS(status))return status;
    }
    Unmap(b);WdfObjectDereference(Device);BusMark(b,0x24,STATUS_SUCCESS);return STATUS_SUCCESS;
}
/* Sleep and hibernation (BUS.md S1-S9). The radios enter D3 first and quiet
 * their functions but keep their leases and pages, so D3 here never frees the
 * core (S1). It clamps the whole N1 the way release does, which stops the
 * Control firmware's DMA before the hibernation image is written (S4). The
 * firmware cannot start a function twice on one load (S2), so D0 after that
 * D3, warm or cold, reloads it the only way there is: this device restarts,
 * which re-runs prepare (relink included, S7) and enumerates both radios
 * again. The restart is queued from a work item (S6) and does not count
 * against the crash-recovery budget (S5). */
static BOOLEAN BusHardwarePowerLost(BUS_CONTEXT *b) {
    uint32_t vidDid=0u,cmd=0u,stage=0u;
    if(ReadPcie(b,CEN_ECAM,0,0,4,&vidDid)!=0 || (vidDid&0xffffu)!=0x106bu)return TRUE;
    if(ReadPcie(b,CEN_ECAM,0,4,2,&cmd)!=0 || (cmd&0x6u)!=0x6u)return TRUE;
    if(ReadCore(b,CEN_BAR,0,0x8000,&stage)!=0 || stage==0u || stage==0xffffffffu)return TRUE;
    return FALSE;
}
static VOID BusResumeRestart(WDFWORKITEM Item) {
    BUS_CONTEXT *b=BusContext(WdfWorkItemGetParentObject(Item));
    BusMark(b,0x13,STATUS_SUCCESS);
    WdfDeviceSetFailed(b->Device,WdfDeviceFailedAttemptRestart);
}
NTSTATUS BusD0Entry(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Previous) {
    BUS_CONTEXT *b=BusContext(Device);
    BOOLEAN needReload=FALSE;
    if(b->Suspended) {
        b->Suspended=FALSE;b->WarmSuspended=FALSE;needReload=TRUE;
    } else if(b->WarmSuspended) {
        b->WarmSuspended=FALSE;
        WdfWaitLockAcquire(b->Lock,NULL);
        needReload=BusHardwarePowerLost(b);
        WdfWaitLockRelease(b->Lock);
        if(!needReload) {
            BusMark(b,0x15,(NTSTATUS)Previous);
            return STATUS_SUCCESS;
        }
    }
    if(needReload) {
        /* No new leases and no consumer recovery calls on this load. */
        WdfWaitLockAcquire(b->Lock,NULL);b->Provider.Closing=TRUE;WdfWaitLockRelease(b->Lock);
        if(!InterlockedExchange(&b->RecoveryRequested,1) && b->ResumeWork) {
            WdfWorkItemEnqueue(b->ResumeWork);BusMark(b,0x11,(NTSTATUS)Previous);
        } else BusMark(b,0x14,(NTSTATUS)Previous);
        return STATUS_SUCCESS;
    }
    /* S8: a start that never reached READY has nothing to reload. */
    return !b->Closing && b->Provider.Core.phase==CEN_READY?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
}
NTSTATUS BusD0Exit(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Target) {
    BUS_CONTEXT *b=BusContext(Device);NTSTATUS status;
    BusMark(b,0x10,(NTSTATUS)Target);
    if(Target==WdfPowerDeviceD3Final) {
        b->Closing=TRUE;
    } else if(b->ResourcesHeld && !b->Closing && b->Provider.OwnerHeld && b->Provider.Core.phase==CEN_READY) {
        if(WdfDeviceGetSystemPowerAction(Device)==PowerActionHibernate ||
           WdfDeviceGetSystemPowerAction(Device)==PowerActionShutdownOff) {
            WdfWaitLockAcquire(b->Lock,NULL);
            status=Quiet(b,-1)?STATUS_DEVICE_HARDWARE_ERROR:STATUS_SUCCESS;
            WdfWaitLockRelease(b->Lock);
            /* S9: a failed clamp still reloads on D0; release retries the drain. */
            b->Suspended=TRUE;b->WarmSuspended=FALSE;BusMark(b,0x12,status);
        } else {
            /* Warm S0ix / Modern Standby: keep N1 alive; BusD0Entry probes liveness. */
            b->WarmSuspended=TRUE;BusMark(b,0x16,STATUS_SUCCESS);
        }
    }
    return STATUS_SUCCESS;
}
NTSTATUS BusAdd(WDFDRIVER Driver,PWDFDEVICE_INIT Init) {
    WDF_OBJECT_ATTRIBUTES a;WDF_PNPPOWER_EVENT_CALLBACKS pnp;WDFDEVICE device;BUS_CONTEXT *b;NTSTATUS status;
    UNREFERENCED_PARAMETER(Driver);WdfDeviceInitSetDeviceType(Init,FILE_DEVICE_BUS_EXTENDER);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);pnp.EvtDevicePrepareHardware=BusPrepare;pnp.EvtDeviceReleaseHardware=BusRelease;
    pnp.EvtDeviceD0Entry=BusD0Entry;pnp.EvtDeviceD0Exit=BusD0Exit;pnp.EvtDeviceQueryStop=BusQueryStop;
    pnp.EvtDeviceQueryRemove=BusQueryRemove;pnp.EvtDeviceSurpriseRemoval=BusSurpriseRemoval;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init,&pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a,BUS_CONTEXT);a.ExecutionLevel=WdfExecutionLevelPassive;
    status=WdfDeviceCreate(&Init,&a,&device);if(!NT_SUCCESS(status))return status;b=BusContext(device);b->Device=device;
    {
        WDF_WORKITEM_CONFIG work;WDF_WORKITEM_CONFIG_INIT(&work,BusResumeRestart);
        WDF_OBJECT_ATTRIBUTES_INIT(&a);a.ParentObject=device;
        status=WdfWorkItemCreate(&work,&a,&b->ResumeWork);if(!NT_SUCCESS(status))return status;
    }
    WDF_OBJECT_ATTRIBUTES_INIT(&a);a.ParentObject=device;return WdfWaitLockCreate(&a,&b->Lock);
}
NTSTATUS DriverEntry(PDRIVER_OBJECT Driver,PUNICODE_STRING Registry) {
    WDF_DRIVER_CONFIG config;WDF_DRIVER_CONFIG_INIT(&config,BusAdd);
    return WdfDriverCreate(Driver,Registry,WDF_NO_OBJECT_ATTRIBUTES,&config,WDF_NO_HANDLE);
}
