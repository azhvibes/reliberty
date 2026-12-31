// The XDK and C runtime functions inside the game that the host replaces (kernel/guest_api.h).
#include <stdafx.h>
#include <kernel/function.h>
#include <kernel/guest_api.h>
#include <kernel/heap.h>
#include <kernel/memory.h>
#include <kernel/xam.h>

// Heap
GUEST_FUNCTION_HOOK(sub_82915668, XVirtualAlloc);
GUEST_FUNCTION_HOOK(sub_829156B8, XVirtualFree);

GUEST_FUNCTION_STUB(sub_82535588); // HeapCreate // replaced
// GUEST_FUNCTION_STUB(sub_82BD9250); // HeapDestroy

GUEST_FUNCTION_HOOK(sub_82535B38, RtlAllocateHeap); // repalced
GUEST_FUNCTION_HOOK(sub_82536420, RtlFreeHeap); // replaced
GUEST_FUNCTION_HOOK(sub_82536708, RtlReAllocateHeap); // replaced
GUEST_FUNCTION_HOOK(sub_82534DD0, RtlSizeHeap); // replaced

GUEST_FUNCTION_HOOK(sub_82537E70, XAllocMem); // replaced
GUEST_FUNCTION_HOOK(sub_82537F08, XFreeMem); // replaced

// Files
GUEST_FUNCTION_HOOK(sub_82537400, XCreateFileA); // replaced
GUEST_FUNCTION_HOOK(sub_826FD090, XGetFileSizeA); // replaced
GUEST_FUNCTION_HOOK(sub_826FDC88, XGetFileSizeExA); // replaced
GUEST_FUNCTION_HOOK(sub_82537118, XReadFile); // replaced
GUEST_FUNCTION_HOOK(sub_825372B8, XSetFilePointer); // replaced
// GUEST_FUNCTION_HOOK(sub_831CE888, XSetFilePointerEx);
GUEST_FUNCTION_HOOK(sub_826F2570, XFindFirstFileA); // replaced
GUEST_FUNCTION_HOOK(sub_826FD2B8, XFindNextFileA); // replaced
// GUEST_FUNCTION_HOOK(sub_831CDF40, XReadFileEx);
GUEST_FUNCTION_HOOK(sub_826FD250, XGetFileAttributesA); // replaced
// GUEST_FUNCTION_HOOK(sub_831CE3F8, XCreateFileA);
GUEST_FUNCTION_HOOK(sub_826FCBD0, XWriteFile); // replaced

// Threads
// GUEST_FUNCTION_HOOK(sub_82DFA2E8, SetThreadNameImpl);
// GUEST_FUNCTION_HOOK(sub_82BD57A8, GetThreadPriorityImpl);
GUEST_FUNCTION_HOOK(sub_82537F80, SetThreadIdealProcessorImpl);

// GUEST_FUNCTION_STUB(sub_82BD58F8); // Some function that updates the TEB, don't really care since the field is not set

// C runtime and time
GUEST_FUNCTION_HOOK(sub_826DF680, memcpy);
// GUEST_FUNCTION_HOOK(sub_831CCB98, memcpy);
// GUEST_FUNCTION_HOOK(sub_831CEAE0, memcpy);
// GUEST_FUNCTION_HOOK(sub_831CEE04, memcpy);
// GUEST_FUNCTION_HOOK(sub_831CF2D0, memcpy);
// GUEST_FUNCTION_HOOK(sub_831CF660, memcpy);
// GUEST_FUNCTION_HOOK(sub_826DFAA0, memcpy);
GUEST_FUNCTION_HOOK(sub_826DE940, memmove);
GUEST_FUNCTION_HOOK(sub_826DFD40, memset);
GUEST_FUNCTION_HOOK(sub_826DEA00, memcpy_s);
// GUEST_FUNCTION_HOOK(sub_831CCAA0, memset);

#ifdef _WIN32
GUEST_FUNCTION_HOOK(sub_82537770, OutputDebugStringA);
#else
GUEST_FUNCTION_STUB(sub_82537770);
#endif

GUEST_FUNCTION_HOOK(sub_826FCE58, QueryPerformanceCounterImpl); // replaced
GUEST_FUNCTION_HOOK(sub_826FC3C8, QueryPerformanceFrequencyImpl); // repalced
GUEST_FUNCTION_HOOK(sub_826FD790, GetTickCountImpl); // replaced

// GUEST_FUNCTION_HOOK(sub_82BD4BC0, GlobalMemoryStatusImpl);

// sprintf
// PPC_FUNC(sub_82BD4AE8)
// {
//     sub_831B1630(ctx, base);
// }

void XapiInitProcess()
{
    printf("XapiInitProcess Invoked\n");

    int *XapiProcessHeap = (int *)g_memory.Translate(0x82D57540);

    *XapiProcessHeap = 1;
}

GUEST_FUNCTION_HOOK(sub_825383D8, XapiInitProcess)

// Patch DLC enumeration format string to allow for whitespace
PPC_FUNC_IMPL(__imp__sub_825B14B8);
PPC_FUNC(sub_825B14B8) {
    const char* _str = (const char*)g_memory.Translate(ctx.r3.u32);
    uint32_t _1;
    char _str_end[255];
    sscanf(_str, "download:\\%08x\\%255[^\n\r]", &_1, _str_end);

    XCONTENT_DATA _data;
    _data.dwContentType = 2;
    _data.DeviceID = _1;

    memcpy(&_data.szFileName, &_str_end, strlen(_str_end) + 1);

    XamContentCreateEx(0, "download", &_data, 3, 0, 0, 0, 0, 0);
}
