#pragma once

#include <atomic>

// save states: while set the GPU command processor stands still between
// commands and touches no emulated memory
extern std::atomic<bool> g_savestateFreezeGpuThread;

struct LatteSurfaceCopyParam;
struct LatteSurfaceCopyRect;

void LatteAsyncCommands_queueForceTextureReadback(MPTR physAddr, MPTR mipAddr, uint32 swizzle, sint32 format, sint32 width, sint32 height, sint32 depth, uint32 pitch, uint32 slice, sint32 dim, Latte::E_HWTILEMODE tilemode, sint32 aa, sint32 level);
void LatteAsyncCommand_queueTextureCopy(const LatteSurfaceCopyParam& src, const LatteSurfaceCopyParam& dst, const LatteSurfaceCopyRect& rect);
void LatteAsyncCommands_queueDeleteShader(uint64 shaderBaseHash, uint64 shaderAuxHash, LatteConst::ShaderType shaderType);
void LatteAsyncCommands_waitUntilAllProcessed();
void LatteAsyncCommands_queueSaveStateGpuSync(bool unloadCaches);
bool LatteAsyncCommands_waitUntilAllProcessedWithTimeout(uint32 timeoutMs);

void LatteAsyncCommands_checkAndExecute();
