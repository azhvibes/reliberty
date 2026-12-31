#pragma once

// Host versions of functions the games have linked in (the XDK's and the C runtime's). What they do
// is the same for every game; hooks/system_hooks.cpp says which guest functions they replace.

#include <kernel/xdm.h>
#include <cpu/guest_thread.h>

struct FileHandle;
struct FindHandle;

// kernel/heap.cpp
uint32_t RtlAllocateHeap(uint32_t heapHandle, uint32_t flags, uint32_t size);
uint32_t RtlReAllocateHeap(uint32_t heapHandle, uint32_t flags, uint32_t memoryPointer, uint32_t size);
uint32_t RtlFreeHeap(uint32_t heapHandle, uint32_t flags, uint32_t memoryPointer);
uint32_t RtlSizeHeap(uint32_t heapHandle, uint32_t flags, uint32_t memoryPointer);
uint32_t XAllocMem(uint32_t size, uint32_t flags);
void XFreeMem(uint32_t baseAddress, uint32_t flags);
uint32_t XVirtualAlloc(void* lpAddress, unsigned int dwSize, unsigned int flAllocationType, unsigned int flProtect);
uint32_t XVirtualFree(uint32_t lpAddress, unsigned int dwSize, unsigned int dwFreeType);

// kernel/io/file_system.cpp
FileHandle* XCreateFileA(const char* lpFileName, uint32_t dwDesiredAccess, uint32_t dwShareMode, void* lpSecurityAttributes,
    uint32_t dwCreationDisposition, uint32_t dwFlagsAndAttributes);
uint32_t XGetFileSizeA(FileHandle* hFile, be<uint32_t>* lpFileSizeHigh);
uint32_t XGetFileSizeExA(FileHandle* hFile, LARGE_INTEGER* lpFileSize);
uint32_t XReadFile(FileHandle* hFile, void* lpBuffer, uint32_t nNumberOfBytesToRead, be<uint32_t>* lpNumberOfBytesRead, XOVERLAPPED* lpOverlapped);
uint32_t XSetFilePointer(FileHandle* hFile, int32_t lDistanceToMove, be<int32_t>* lpDistanceToMoveHigh, uint32_t dwMoveMethod);
FindHandle* XFindFirstFileA(const char* lpFileName, WIN32_FIND_DATAA* lpFindFileData);
uint32_t XFindNextFileA(FindHandle* Handle, WIN32_FIND_DATAA* lpFindFileData);
uint32_t XGetFileAttributesA(const char* lpFileName);
uint32_t XWriteFile(FileHandle* hFile, const void* lpBuffer, uint32_t nNumberOfBytesToWrite, be<uint32_t>* lpNumberOfBytesWritten, void* lpOverlapped);

// cpu/guest_thread.cpp
uint32_t SetThreadIdealProcessorImpl(GuestThreadHandle* hThread, uint32_t dwIdealProcessor);

// misc_impl.cpp
uint32_t QueryPerformanceCounterImpl(LARGE_INTEGER* lpPerformanceCount);
uint32_t QueryPerformanceFrequencyImpl(LARGE_INTEGER* lpFrequency);
uint32_t GetTickCountImpl();
#ifndef _WIN32
int memcpy_s(void* dest, size_t dest_size, const void* src, size_t count);
#endif
