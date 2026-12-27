// Save states of the running title. Ported from afeimod/Cemu-AZ (MPL-2.0) and
// reworked for the libretro core: the state is built in memory for
// retro_serialize instead of being written to a file, threads get new fibers
// on a load (see coreinit::SavestateRebuildSchedulerAfterLoad), and open files
// get their read position back but never their content.
#include "Cafe/Savestate/SaveState.h"

#include "Cafe/CafeSystem.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/LatteAsyncCommands.h"
#include "Cafe/HW/Espresso/Recompiler/PPCRecompiler.h"
#include "Cafe/IOSU/fsa/iosu_fsa.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/OS/libs/coreinit/coreinit_Alarm.h"
#include "Cafe/OS/libs/TCL/TCL.h"
#include "Cafe/OS/libs/gx2/GX2_Event.h"
#include "Cafe/OS/libs/snd_core/ax.h"
#include "Cemu/Logging/CemuLogging.h"

#include <zstd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <thread>

namespace
{
	constexpr uint32 kStateMagic = 0x314C5343; // "CSL1"
	constexpr uint32 kStateVersion = 1;

	// how long each part of the title gets to stop
	constexpr uint32 kThreadsStoppedTimeoutMs = 3000;
	constexpr uint32 kFsaIdleTimeoutMs = 5000;
	constexpr uint32 kGpuIdleTimeoutMs = 3000;
	constexpr uint32 kGpuSyncTimeoutMs = 5000;

	enum SectionType : uint32
	{
		kSectionAx = 1,
		kSectionAlarms = 2,
		kSectionFilePositions = 3,
		kSectionGpuRegisters = 4,
	};

	// one capture or load at a time
	std::atomic<bool> sOperationActive{ false };

	void LogInfo(std::string_view msg)
	{
		cemuLog_log(LogType::Force, "[SaveState] {}", msg);
	}

	void AppendU32(std::vector<uint8>& out, uint32 v)
	{
		for (uint32 i = 0; i < 4; ++i)
			out.push_back((uint8)(v >> (i * 8)));
	}

	void AppendU64(std::vector<uint8>& out, uint64 v)
	{
		for (uint32 i = 0; i < 8; ++i)
			out.push_back((uint8)(v >> (i * 8)));
	}

	struct Reader
	{
		const uint8* p;
		const uint8* end;

		bool U32(uint32& v)
		{
			if ((size_t)(end - p) < 4)
				return false;
			v = 0;
			for (uint32 i = 0; i < 4; ++i)
				v |= (uint32)p[i] << (i * 8);
			p += 4;
			return true;
		}

		bool U64(uint64& v)
		{
			if ((size_t)(end - p) < 8)
				return false;
			v = 0;
			for (uint32 i = 0; i < 8; ++i)
				v |= (uint64)p[i] << (i * 8);
			p += 8;
			return true;
		}

		bool Bytes(const uint8*& data, uint64 size)
		{
			if ((uint64)(end - p) < size)
				return false;
			data = p;
			p += size;
			return true;
		}
	};

	// zstd frame of src appended to out. Most of the emulated memory is zero
	// pages, which this makes almost nothing of
	bool CompressAppend(std::vector<uint8>& out, const void* src, size_t size)
	{
		ZSTD_CCtx* cctx = ZSTD_createCCtx();
		if (!cctx)
			return false;
		ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, 1);
		ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, 1);
		ZSTD_CCtx_setPledgedSrcSize(cctx, size);
		ZSTD_inBuffer in{ src, size, 0 };
		constexpr size_t kChunk = 4 * 1024 * 1024;
		bool ok = true;
		while (true)
		{
			const size_t pos = out.size();
			out.resize(pos + kChunk);
			ZSTD_outBuffer ob{ out.data() + pos, kChunk, 0 };
			const size_t r = ZSTD_compressStream2(cctx, &ob, &in, ZSTD_e_end);
			out.resize(pos + ob.pos);
			if (ZSTD_isError(r))
			{
				ok = false;
				break;
			}
			if (r == 0)
				break;
		}
		ZSTD_freeCCtx(cctx);
		return ok;
	}

	// Decoded data into emulated memory. A zero page is written only where
	// the memory is not zero already: a page that was never touched reads as
	// zero without being given memory of its own, and writing zeros to it would
	// give it one - the whole gigabyte of MEM2 at once
	void ApplyChunk(uint8* dst, const uint8* src, size_t len)
	{
		constexpr size_t kPage = 4096;
		auto isZero = [](const uint8* p, size_t n) {
			const uint64* q = (const uint64*)p;
			for (size_t i = 0; i < n / 8; ++i)
				if (q[i] != 0)
					return false;
			for (size_t i = n & ~(size_t)7; i < n; ++i)
				if (p[i] != 0)
					return false;
			return true;
		};
		size_t off = 0;
		while (off < len)
		{
			const size_t n = std::min(kPage, len - off);
			if (isZero(src + off, n))
			{
				if (!isZero(dst + off, n))
					memset(dst + off, 0, n);
			}
			else
				memcpy(dst + off, src + off, n);
			off += n;
		}
	}

	bool DecompressInto(uint8* dst, size_t dstSize, const uint8* src, size_t srcSize)
	{
		ZSTD_DCtx* dctx = ZSTD_createDCtx();
		if (!dctx)
			return false;
		constexpr size_t kChunk = 1024 * 1024;
		std::vector<uint8> chunk(kChunk);
		ZSTD_inBuffer in{ src, srcSize, 0 };
		size_t written = 0;
		bool ok = true;
		bool done = false;
		while (!done)
		{
			ZSTD_outBuffer ob{ chunk.data(), kChunk, 0 };
			const size_t r = ZSTD_decompressStream(dctx, &ob, &in);
			if (ZSTD_isError(r) || written + ob.pos > dstSize)
			{
				ok = false;
				break;
			}
			ApplyChunk(dst + written, chunk.data(), ob.pos);
			written += ob.pos;
			if (r == 0)
				done = true;
			else if (in.pos == in.size && ob.pos == 0)
			{
				ok = false; // truncated
				break;
			}
		}
		ZSTD_freeDCtx(dctx);
		return ok && written == dstSize;
	}

	bool DecompressToVector(std::vector<uint8>& out, size_t expectedSize, const uint8* src, size_t srcSize)
	{
		out.resize(expectedSize);
		const size_t r = ZSTD_decompress(out.data(), out.size(), src, srcSize);
		return !ZSTD_isError(r) && r == expectedSize;
	}

	// the memory ranges a state holds: every mapped one but the null guard
	std::vector<MMURange*> StateRanges()
	{
		std::vector<MMURange*> ranges;
		for (MMURange* range : memory_getMMURanges())
		{
			if (!range->isMapped() || range->getSize() == 0 || range->getBase() == 0)
				continue;
			ranges.emplace_back(range);
		}
		return ranges;
	}

	bool WaitFor(uint32 timeoutMs, const std::function<bool()>& done)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
		while (!done())
		{
			if (std::chrono::steady_clock::now() >= deadline)
				return done();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return true;
	}

	// Stops the title for a capture or a load and lets it go again
	class Freeze
	{
	public:
		~Freeze()
		{
			End(false);
		}

		bool Begin(std::string& error)
		{
			bool expected = false;
			if (!sOperationActive.compare_exchange_strong(expected, true))
			{
				error = "another save state operation is running";
				return false;
			}
			m_slotHeld = true;
			const auto start = std::chrono::steady_clock::now();
			auto elapsed = [&start]() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count(); };

			coreinit::SavestateSuspendAllThreads();
			m_suspended = true;
			// a thread on a core keeps it until its timeslice ends
			if (!WaitFor(kThreadsStoppedTimeoutMs, [] { return coreinit::SavestateAllThreadsStored(); }))
			{
				error = "the title's threads did not stop in time";
				return false;
			}
			coreinit::SavestateSetSchedulerHold(true);
			m_held = true;
			// a file request copies data in and out of emulated memory on its
			// own thread
			if (!iosu::fsa::SavestateWaitIdle(kFsaIdleTimeoutMs))
			{
				error = "a file request did not finish in time";
				return false;
			}
			// what the title submitted before it stopped
			if (!TCL::WaitForGPUIdle(kGpuIdleTimeoutMs))
			{
				error = "the GPU did not finish its work in time";
				return false;
			}
			// park the GPU thread, then let it write what it still owes the
			// memory (occlusion queries, readbacks). The sync is taken in the
			// park, so when it is done the GPU thread is standing still
			g_savestateFreezeGpuThread.store(true, std::memory_order_release);
			m_parked = true;
			LatteAsyncCommands_queueSaveStateGpuSync(false);
			if (!LatteAsyncCommands_waitUntilAllProcessedWithTimeout(kGpuSyncTimeoutMs))
			{
				error = "the GPU thread did not stop in time";
				return false;
			}
			LogInfo(fmt::format("title stopped in {} ms", elapsed()));
			return true;
		}

		// resetCaches after a load: nothing the GPU has from before it stays
		void End(bool resetCaches)
		{
			if (m_parked)
			{
				if (resetCaches)
				{
					LatteAsyncCommands_queueSaveStateGpuSync(true);
					if (!LatteAsyncCommands_waitUntilAllProcessedWithTimeout(kGpuSyncTimeoutMs))
						LogInfo("the GPU caches were not dropped in time");
				}
				g_savestateFreezeGpuThread.store(false, std::memory_order_release);
				m_parked = false;
			}
			if (m_held)
			{
				coreinit::SavestateSetSchedulerHold(false);
				m_held = false;
			}
			if (m_suspended)
			{
				coreinit::SavestateResumeAllThreads();
				m_suspended = false;
			}
			if (m_slotHeld)
			{
				sOperationActive.store(false, std::memory_order_release);
				m_slotHeld = false;
			}
		}

	private:
		bool m_slotHeld{ false };
		bool m_suspended{ false };
		bool m_held{ false };
		bool m_parked{ false };
	};

	void AppendSection(std::vector<uint8>& out, uint32 type, const std::vector<uint8>& data)
	{
		AppendU32(out, type);
		AppendU64(out, data.size());
		out.insert(out.end(), data.begin(), data.end());
	}
}

namespace CafeSaveState
{
	bool Capture(std::vector<uint8>& out, std::string& error)
	{
		out.clear();
		if (!CafeSystem::IsTitleRunning())
		{
			error = "no title is running";
			return false;
		}
		const auto start = std::chrono::steady_clock::now();
		Freeze freeze;
		if (!freeze.Begin(error))
		{
			LogInfo(fmt::format("not saved: {}", error));
			return false;
		}

		const std::vector<MMURange*> ranges = StateRanges();
		const uint64 titleId = CafeSystem::GetForegroundTitleId();
		out.reserve(64 * 1024 * 1024);
		AppendU32(out, kStateMagic);
		AppendU32(out, kStateVersion);
		AppendU64(out, titleId);
		AppendU32(out, (uint32)ranges.size());
		for (MMURange* range : ranges)
		{
			AppendU32(out, range->getBase());
			AppendU32(out, range->getSize());
			const size_t sizePos = out.size();
			AppendU64(out, 0);
			const size_t dataPos = out.size();
			if (!CompressAppend(out, range->getPtr(), range->getSize()))
			{
				error = fmt::format("memory at {:08x} could not be compressed", range->getBase());
				out.clear();
				return false;
			}
			const uint64 compressedSize = out.size() - dataPos;
			for (uint32 i = 0; i < 8; ++i)
				out[sizePos + i] = (uint8)(compressedSize >> (i * 8));
		}

		std::vector<std::vector<uint8>> sections(4);
		snd_core::SavestateCaptureHostState(sections[0]);
		coreinit::SavestateCaptureAlarms(sections[1]);
		{
			std::vector<std::pair<std::string, uint64>> positions;
			iosu::fsa::SavestateCollectFilePositions(positions);
			AppendU32(sections[2], (uint32)positions.size());
			for (const auto& [path, seek] : positions)
			{
				AppendU32(sections[2], (uint32)path.size());
				sections[2].insert(sections[2].end(), path.begin(), path.end());
				AppendU64(sections[2], seek);
			}
		}
		{
			// the GPU's registers live on the host; compressed, they are a few KB
			std::vector<uint8>& gpu = sections[3];
			AppendU32(gpu, LATTE_MAX_REGISTER);
			AppendU32(gpu, LatteGPUState.contextControl0);
			AppendU32(gpu, LatteGPUState.contextControl1);
			std::vector<uint8> raw(sizeof(LatteGPUState.contextRegister) + sizeof(LatteGPUState.contextRegisterShadowAddr));
			memcpy(raw.data(), LatteGPUState.contextRegister, sizeof(LatteGPUState.contextRegister));
			memcpy(raw.data() + sizeof(LatteGPUState.contextRegister), LatteGPUState.contextRegisterShadowAddr, sizeof(LatteGPUState.contextRegisterShadowAddr));
			AppendU64(gpu, raw.size());
			const size_t sizePos = gpu.size();
			AppendU64(gpu, 0);
			const size_t dataPos = gpu.size();
			if (!CompressAppend(gpu, raw.data(), raw.size()))
			{
				error = "the GPU registers could not be compressed";
				out.clear();
				return false;
			}
			const uint64 compressedSize = gpu.size() - dataPos;
			for (uint32 i = 0; i < 8; ++i)
				gpu[sizePos + i] = (uint8)(compressedSize >> (i * 8));
		}
		AppendU32(out, (uint32)sections.size());
		AppendSection(out, kSectionAx, sections[0]);
		AppendSection(out, kSectionAlarms, sections[1]);
		AppendSection(out, kSectionFilePositions, sections[2]);
		AppendSection(out, kSectionGpuRegisters, sections[3]);
		out.shrink_to_fit();

		freeze.End(false);
		LogInfo(fmt::format("saved title {:016x}: {:.1f} MB in {} ms", titleId, (double)out.size() / (1024.0 * 1024.0),
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()));
		return true;
	}

	bool Restore(const uint8* data, size_t size, std::string& error)
	{
		if (!CafeSystem::IsTitleRunning())
		{
			error = "no title is running";
			return false;
		}
		const auto start = std::chrono::steady_clock::now();
		// everything is checked before anything is changed
		Reader rd{ data, data + size };
		uint32 magic = 0, version = 0, rangeCount = 0;
		uint64 titleId = 0;
		if (!rd.U32(magic) || magic != kStateMagic || !rd.U32(version) || version != kStateVersion || !rd.U64(titleId) || !rd.U32(rangeCount))
		{
			error = "not a save state of this core";
			return false;
		}
		if (titleId != CafeSystem::GetForegroundTitleId())
		{
			error = fmt::format("the state is of another title ({:016x})", titleId);
			return false;
		}
		struct PendingRange
		{
			MMURange* range;
			const uint8* data;
			uint64 compressedSize;
		};
		std::vector<PendingRange> pending;
		const std::vector<MMURange*> current = StateRanges();
		if (rangeCount != current.size())
		{
			error = "the title's memory is laid out differently than when the state was saved";
			return false;
		}
		for (uint32 i = 0; i < rangeCount; ++i)
		{
			uint32 base = 0, rangeSize = 0;
			uint64 compressedSize = 0;
			const uint8* payload = nullptr;
			if (!rd.U32(base) || !rd.U32(rangeSize) || !rd.U64(compressedSize) || !rd.Bytes(payload, compressedSize))
			{
				error = "the state is cut short";
				return false;
			}
			MMURange* target = nullptr;
			for (MMURange* range : current)
				if (range->getBase() == base)
					target = range;
			if (!target || target->getSize() != rangeSize)
			{
				error = fmt::format("the memory at {:08x} is not as it was when the state was saved", base);
				return false;
			}
			const unsigned long long contentSize = ZSTD_getFrameContentSize(payload, (size_t)compressedSize);
			if (contentSize != rangeSize)
			{
				error = fmt::format("the memory at {:08x} in the state is damaged", base);
				return false;
			}
			pending.push_back({ target, payload, compressedSize });
		}
		uint32 sectionCount = 0;
		if (!rd.U32(sectionCount) || sectionCount > 64)
		{
			error = "the state is cut short";
			return false;
		}
		std::vector<std::pair<uint32, std::pair<const uint8*, uint64>>> sections;
		for (uint32 i = 0; i < sectionCount; ++i)
		{
			uint32 type = 0;
			uint64 sectionSize = 0;
			const uint8* sectionData = nullptr;
			if (!rd.U32(type) || !rd.U64(sectionSize) || !rd.Bytes(sectionData, sectionSize))
			{
				error = "the state is cut short";
				return false;
			}
			sections.push_back({ type, { sectionData, sectionSize } });
		}
		// the GPU registers, decoded before the title is stopped
		std::vector<uint8> gpuRegisters;
		uint32 contextControl0 = 0, contextControl1 = 0;
		for (const auto& [type, section] : sections)
		{
			if (type != kSectionGpuRegisters)
				continue;
			Reader sr{ section.first, section.first + section.second };
			uint32 registerCount = 0;
			uint64 rawSize = 0, compressedSize = 0;
			const uint8* payload = nullptr;
			if (!sr.U32(registerCount) || registerCount != LATTE_MAX_REGISTER || !sr.U32(contextControl0) || !sr.U32(contextControl1) ||
				!sr.U64(rawSize) || rawSize != sizeof(LatteGPUState.contextRegister) + sizeof(LatteGPUState.contextRegisterShadowAddr) ||
				!sr.U64(compressedSize) || !sr.Bytes(payload, compressedSize) || !DecompressToVector(gpuRegisters, (size_t)rawSize, payload, (size_t)compressedSize))
			{
				error = "the GPU state in the save state is damaged";
				return false;
			}
		}

		Freeze freeze;
		if (!freeze.Begin(error))
		{
			LogInfo(fmt::format("not loaded: {}", error));
			return false;
		}
		for (const PendingRange& range : pending)
		{
			if (!DecompressInto(range.range->getPtr(), range.range->getSize(), range.data, (size_t)range.compressedSize))
			{
				// the memory is partly overwritten now; carrying on is all that is left
				error = fmt::format("the memory at {:08x} in the state is damaged", range.range->getBase());
				LogInfo(error);
				break;
			}
		}
		for (const auto& [type, section] : sections)
		{
			const uint8* p = section.first;
			const uint8* end = section.first + section.second;
			if (type == kSectionAx)
			{
				if (!snd_core::SavestateRestoreHostState(p, end))
					LogInfo("the AX state in the save state is damaged");
			}
			else if (type == kSectionAlarms)
			{
				if (!coreinit::SavestateRestoreAlarms(p, end))
					LogInfo("the alarms in the save state are damaged");
			}
			else if (type == kSectionFilePositions)
			{
				Reader sr{ p, end };
				uint32 count = 0;
				std::vector<std::pair<std::string, uint64>> positions;
				if (sr.U32(count))
				{
					for (uint32 i = 0; i < count; ++i)
					{
						uint32 len = 0;
						const uint8* path = nullptr;
						uint64 seek = 0;
						if (!sr.U32(len) || !sr.Bytes(path, len) || !sr.U64(seek))
							break;
						positions.emplace_back(std::string((const char*)path, len), seek);
					}
				}
				iosu::fsa::SavestateRestoreFilePositions(positions);
			}
		}
		if (!gpuRegisters.empty())
		{
			memcpy(LatteGPUState.contextRegister, gpuRegisters.data(), sizeof(LatteGPUState.contextRegister));
			memcpy(LatteGPUState.contextRegisterShadowAddr, gpuRegisters.data() + sizeof(LatteGPUState.contextRegister), sizeof(LatteGPUState.contextRegisterShadowAddr));
			LatteGPUState.contextControl0 = contextControl0;
			LatteGPUState.contextControl1 = contextControl1;
		}
		// the flips the host counts as pending, from the loaded counters, or
		// the GPU executes flips the title never asked for
		if (LatteGPUState.sharedArea)
		{
			const uint32 requested = _swapEndianU32(LatteGPUState.sharedArea->flipRequestCountBE);
			const uint32 executed = _swapEndianU32(LatteGPUState.sharedArea->flipExecuteCountBE);
			LatteGPUState.flipRequestCount.store(requested > executed ? (uint64)(requested - executed) : 0ull);
		}
		GX2::ResetQueuedEventCallbacks();
		coreinit::SavestateRebuildSchedulerAfterLoad();
		// the loaded memory can hold other code than what was compiled
		PPCRecompiler_invalidateRange(0x00010000, 0x10000000);
		snd_core::AXIst_SavestateDrainFrames();
		snd_core::AXOut_SavestateResetAfterLoad();

		freeze.End(true);
		LogInfo(fmt::format("loaded title {:016x} in {} ms", titleId,
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()));
		return error.empty();
	}
}
