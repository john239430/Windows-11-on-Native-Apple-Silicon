/* SPDX-License-Identifier: MIT */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include "../../../drivers/AppleCentauriBluetooth/CentauriBluetoothIoctl.h"
static void text(const char *s){DWORD n;WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),s,(DWORD)lstrlenA(s),&n,0);}
static void field(const char *name,ULONG v){char d[16];unsigned n=0;text(name);do{d[n++]=(char)('0'+v%10);v/=10;}while(v);while(n){char c[2]={d[--n],0};text(c);}text("\r\n");}
void mainCRTStartup(void)
{
    static CEN_BT_DIAGNOSTIC s;DWORD bytes=0,error;
    HANDLE h=CreateFileW(L"\\\\.\\AppleCentauriBluetooth",GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,0,OPEN_EXISTING,0,0);
    if(h==INVALID_HANDLE_VALUE){field("bt_diagnostic_open_error=",GetLastError());ExitProcess(1);}
    if(!DeviceIoControl(h,IOCTL_CEN_BT_DIAGNOSTIC,0,0,&s,sizeof(s),&bytes,0)) {
        error=GetLastError();CloseHandle(h);field("bt_diagnostic_ioctl_error=",error);ExitProcess(2);
    }
    CloseHandle(h);
    if(bytes!=sizeof(s)||s.Size!=sizeof(s)||s.Version!=1){text("bt_diagnostic_abi_mismatch\r\n");ExitProcess(3);}
#define FIELD(n) field(#n "=",s.n)
    FIELD(Ready);FIELD(Faulted);FIELD(LastStatus);FIELD(CommandsSent);FIELD(InquiryCommands);
    FIELD(LeLegacyParamCommands);FIELD(LeLegacyEnableCommands);FIELD(LeExtParamCommands);FIELD(LeExtEnableCommands);
    FIELD(ScanReplies);FIELD(LastScanOpcode);FIELD(LastScanStatus);FIELD(EventsQueued);FIELD(EventsDelivered);
    FIELD(ExtendedReports);FIELD(PhyFixedReports);FIELD(ScanResponseFixedReports);FIELD(TruncatedReportEvents);FIELD(FifoBackpressure);FIELD(Resets); FIELD(MalformedFrames); FIELD(UnsupportedFrames); FIELD(VoiceRouteFailed); FIELD(ExtendedLinks); FIELD(ExtendedSyncs); FIELD(BufferClamps); FIELD(AcceptListScans); FIELD(AcceptListConnects); FIELD(RecoveryRequested); FIELD(SecureConnections);
#undef FIELD
    text("AURORA_BT_DIAGNOSTIC_DONE\r\n");ExitProcess(0);
}
