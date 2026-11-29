// IPC declarations for the single-rank Host ownership test; no IPC is simulated.
#pragma once
#include <cstddef>
#include <cstdint>
int rtIpcSetMemoryName(void*, size_t, char*, uint32_t);
int rtSetIpcMemPid(const char*, int32_t*, int32_t);
int rtIpcOpenMemory(void**, const char*);
int rtIpcCloseMemory(void*);
