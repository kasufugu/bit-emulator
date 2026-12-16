/*  This file is part of BitN64.

	BitN64 is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	BitN64 is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with BitN64.  If not, see <http://www.gnu.org/licenses/> */

module;
#include "libretro.h"
#include <cstdio>
#include <cmath>
#include <cstring>
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdarg>
#include <csignal>
#include <ctime>
#include <fcntl.h>
#include <sys/system_properties.h>
#include <jni.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <vulkan/vulkan.h> // af-diag: types only, libvulkan is dlopen'd
#include <vulkan/vulkan_android.h> // ao-diag: AHB external-memory types
#include <EGL/eglext.h> // ao-diag: EGLImage / native-buffer constants
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

module system;

namespace EmuEx
{

extern "C++" std::string_view EmuSystem::shortSystemName() const { return "N64"; }
extern "C++" std::string_view EmuSystem::systemName() const { return "Nintendo 64"; }

// See system.ccm: free/Pro share this binary, so Pro-only
// features (Resolution 2x/4x) key off the Android process
// name, which is the package name optionally followed by a
// ":process" suffix. Cached after the first read; a failed
// read counts as free so the gate fails closed.
bool isProPackage()
{
	static int cached{-1};
	if(cached >= 0)
		return cached;
	cached = 0;
	if(FILE *f = std::fopen("/proc/self/cmdline", "rb"))
	{
		char buff[256]{};
		size_t n = std::fread(buff, 1, sizeof(buff) - 1, f);
		std::fclose(f);
		if(n)
		{
			std::string_view name{buff, std::strlen(buff)};
			if(auto colon = name.find(':'); colon != std::string_view::npos)
				name = name.substr(0, colon);
			cached = name == "app.bitn64pro.android";
		}
	}
	return cached;
}

namespace
{

N64System *gN64{};

// Applied RSP / VI overlay values. ad-diag: core rebuilt
// with HAVE_PARALLEL_RSP=1, so Parallel (mode 0) is the
// default and CXD4 (mode 1) is the fallback; see rspMode
// in system.ccm.
// ar-diag: renderer switch values. 0 = Angrylion
// (fallback), 1 = paraLLEl-RDP (Vulkan, default).
// GLideN64 stays cut.
const char *rendererPluginValue(int mode)
{
	return mode == 1 ? "parallel" : "angrylion";
}
const char *rendererLabel(int mode)
{
	return mode == 1 ? "paraLLEl-RDP (Vulkan)" : "Angrylion";
}
// ai-diag: short filesystem-safe ROM slug for report names.
// Keep only ASCII letters/digits, collapse every other run to
// one '-', drop the extension, and cap the length so the
// timestamp/renderer suffix stays readable in a file picker.
const char *rspPluginValue(int mode)
{
	return mode == 1 ? "cxd4" : "parallel";
}
const char *cpuCoreValue(int appliedMode)
{
	return appliedMode == 1 ? "cached_interpreter" : "dynamic_recompiler";
}
// bt: libdragon homebrew detection from the ROM header.
// libdragon-built ROMs carry a zero header CRC (offset
// 0x10, both words) and the "NED" game code (offset
// 0x3B); commercial ROMs have a real CRC and a title
// game code. Verified on device-failing titles (Junk
// Runner, BotBoy, GameJam2024, Uncharted Terra, Driving
// Strikers, Flappy Bird: all zero CRC + NED) vs libultra
// test ROMs (real CRC, no NED). Byte order is normalised
// from the header magic so .v64/.n64 dumps also match.
bool isLibdragonHomebrew(const std::vector<uint8_t> &rom)
{
	if(rom.size() < 0x40)
		return false;
	// byte index mapping into big-endian (.z64) order
	int map[4] = {0, 1, 2, 3};
	uint32_t magic = (uint32_t(rom[0]) << 24) | (uint32_t(rom[1]) << 16)
		| (uint32_t(rom[2]) << 8) | rom[3];
	if(magic == 0x37804012) // .v64 byteswapped pairs
		map[0] = 1, map[1] = 0, map[2] = 3, map[3] = 2;
	else if(magic == 0x40123780) // .n64 little endian words
		map[0] = 3, map[1] = 2, map[2] = 1, map[3] = 0;
	else if(magic != 0x80371240)
		return false;
	auto byteAt = [&](size_t off) { return rom[(off & ~size_t(3)) + map[off & 3]]; };
	for(size_t i = 0x10; i < 0x18; i++)
		if(byteAt(i) != 0)
			return false;
	return byteAt(0x3B) == 'N' && byteAt(0x3C) == 'E' && byteAt(0x3D) == 'D';
}
const char *viOverlayValue(int mode)
{
	return mode == 1 ? "Filtered" : mode == 2 ? "Unfiltered" : "AA only";
}
// ae-diag: Angrylion thread count / Expansion Pak switches.
const char *threadValue(int mode)
{
	return mode == 1 ? "4" : mode == 2 ? "6" : mode == 3 ? "2" : "all threads";
}
const char *extraMemValue(bool disable)
{
	return disable ? "True" : "False";
}

// f-diag: NEVER call EmuApp::postMessage from the emu thread (or
// from any thread while the emu thread may be inside runFrame).
// postMessage() suspends the emulation thread and waits for its
// command handler, which only runs on the emu thread's event loop
// between frames -- calling it from runFrame deadlocks the emu
// thread against itself before core.run() is even reached. That
// was the c/d/e "Diag 6/7" hang on both renderers: the 7/7 toast
// in runFrame blocked forever, draw events were disabled by
// systemTask.start(), so the last presented frame (the 6/7
// LoadProgress label) stayed on screen and no E-stage toast or
// watchdog message could ever be drawn (the watchdog blocked in
// the same suspend). Notifications from the emu thread must go
// through the main thread asynchronously.
void postMessageAsync(N64System *sys, int secs, bool error, const char *msg)
{
	sys->appContext().runOnMainThread([secs, error, msg](ApplicationContext ctx) // msg: string literal only (16-byte delegate)
	{
		EmuApp::get(ctx).postMessage(secs, error, msg);
	});
}

// i/j-diag breadcrumbs: GLideN64 crashes sometime after the
// magenta frame; which toast was last is unreadable on device
// (small text, crash right after), so keep the last stage in a
// file in the save directory, updated before/after each risky
// step. Page cache survives a process crash, so the next load
// can show where the previous run died. j-diag fixes the i-diag
// display bug: the prev-run label was overwritten by the next
// loading stage immediately, so it flashed unreadably. Now the
// prev stage is prepended to every loading label and repeated
// as a long toast on frame 1. A signal handler also records
// "CRASH signal N at <stage>" so a native crash is bracketed
// even if the last breadcrumb write raced it. Written from
// loader/emu/GL threads, serialized by the frame flow.
// k-diag crash report: core log is mirrored to a file (truncated
// each load) so it survives a crash and can be bundled into the
// report; GL strings are cached on the GL thread for the same
// reason (report generation runs on UI/loader threads).
// Product build: diagnostic breadcrumb/report file output removed.
void diagBreadcrumb(N64System *, const char *) {}
void diagEnvironBreadcrumb(const char *) {}

char diagGlInfo[512]{"(GL context not created yet)"};
// l-diag: last HW FBO pixel statistics, cached on the GL thread
// so the crash report (UI thread) can include whether the core
// FBO actually contains a picture.
char diagHwStats[1536]{"(no HW frame sampled yet this session)"};


// ac-diag: breadcrumb load-time environ calls so a crash
// inside retro_load_game (ab: null RSP plugin call) can be
// bracketed from the report alone. Load-only (diagInCoreLoad)
// and de-duplicated against the previous environ breadcrumb,
// so per-frame environ traffic can never flood the diag log.






// bs: the same libmain.so ships in the free and Pro packages, so
// the crash report must not hardcode the free package name. The
// Android process name is the package name (optionally followed
// by a ":process" suffix).


// s-diag: write a file into Download/BitN64 through MediaStore so
// the standard Android file picker / Files app can reach it. The
// save directory lives under Android/data/<package>/, which the
// default picker cannot browse. MediaStore Downloads needs no
// permission on API 29+; older devices keep the save-dir copy.
//
// t-diag: s-diag crashed on Save Crash Report and wrote nothing
// to Downloads. Root cause: ContentValues.put(String,String)
// returns void, but the JNI signature asked for an Object return,
// so GetMethodID failed with a pending NoSuchMethodError. The
// code then kept making JNI calls (GetStaticFieldID, more
// GetMethodIDs, GetObjectClass) with that exception still
// pending, which ART aborts on. Fix the signature, check and
// clear the exception after EVERY lookup/call and bail out
// immediately on failure; the save-dir copy is written before
// this runs, so a MediaStore failure can never lose the report
// or crash the app.


} // namespace

// u-diag: preserve the most recent real session separately from
// the current process/load counters. The t report had every
// counter at zero because it was generated after game end and
// loadContent reset the counters before reporting the previous
// run. This summary is refreshed periodically, on close, and on
// report generation, and is stored in the save directory so it
// survives process restart/crash.
const char *vkPacingLabel(int mode)
{
	return mode == 1 ? "smooth-2frame (ai)" : "stable-1frame (aj default)";
}

// al-diag: see vkRdpSyncMode in system.ccm.
const char *vkRdpSyncLabel(int mode)
{
	return mode == 1 ? "synchronous (ak)" : "async (al default)";
}

// am-diag: paraLLEl-RDP upscaling. Core option values are
// 1x/2x/4x/8x only; 8x is not offered (readback cost).
const char *vkUpscaleValue(int mode)
{
	return mode == 2 ? "4x" : mode == 1 ? "2x" : "1x";
}

// ao-diag: see vkPresentMode in system.ccm.
const char *vkPresentLabel(int mode)
{
	return mode == 1 ? "direct-gl-interop (aq diag)" : "readback (default)";
}

// av-diag: SSAA doubles the internal render factor over the
// Upscaling output setting and downscales 1/2 after VI, so
// 1x+SSAA renders 2x and presents 1x. Effective internal
// factors are therefore 2x/4x/8x for Upscaling 1x/2x/4x.
const char *vkEffectiveUpscaleValue(int upscaleMode, int ssaaMode)
{
	// Resolution 2x/4x and SSAA are Pro-only; clamp here
	// as well as in readConfig and the menu so no path
	// can apply either in the free package.
	if(!isProPackage())
	{
		upscaleMode = 0;
		ssaaMode = 0;
	}
	if(ssaaMode != 1)
		return vkUpscaleValue(upscaleMode);
	return upscaleMode == 2 ? "8x" : upscaleMode == 1 ? "4x" : "2x";
}

const char *vkSsaaLabel(int upscaleMode, int ssaaMode)
{
	if(ssaaMode != 1)
		return "off (default)";
	return upscaleMode == 2 ? "on (8x render -> 4x output)"
		: upscaleMode == 1 ? "on (4x render -> 2x output)"
		: "on (2x render -> 1x output)";
}

// bc-diag: paraLLEl VI filter bitmask label (see
// vkViFilterMask in system.ccm).
std::string vkViFilterLabel(int mask)
{
	auto onOff = [](int m, int bit) { return (m & bit) ? "on" : "off"; };
	return std::format("aa:{} bilinear:{} divot:{} gamma:{} dither:{}",
		onOff(mask, 1), onOff(mask, 2), onOff(mask, 4),
		onOff(mask, 8), onOff(mask, 16));
}

// az-diag: coreRun internal breakdown helpers (see the
// diagAz fields in system.ccm). Two steady_clock reads per
// frontend callback; input polling is the most frequent
// callback (~tens per frame), so the added cost is well
// under 0.01ms/frame and cannot move the speed it measures.
// Nested callbacks (none expected) would double-count the
// inner span as gap; the totals still sum to ~coreRun, so
// any such distortion is visible in the report itself.
int64_t diagAzNowNs()
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct DiagAzCb
{
	N64System *sys{};
	int cat{};
	int64_t startNs{};
	bool active{};
	DiagAzCb(N64System *sys_, int cat_): sys{sys_}, cat{cat_}
	{
		if(!sys || !sys->diagAzInCoreRun)
			return;
		active = true;
		startNs = diagAzNowNs();
		double gapMs = double(startNs - sys->diagAzMarkNs) / 1e6;
		if(gapMs < 0)
			gapMs = 0;
		if(!sys->diagAzSeenCallback)
		{
			sys->diagAzFrameFirstGapMs = gapMs;
			sys->diagAzSeenCallback = true;
		}
		else
			sys->diagAzFrameInternalGapMs += gapMs;
		sys->diagAzFrameLongestGapMs =
			std::max(sys->diagAzFrameLongestGapMs, gapMs);
		sys->diagAzFrameGapCount++;
	}
	~DiagAzCb()
	{
		if(!active)
			return;
		int64_t endNs = diagAzNowNs();
		double ms = double(endNs - startNs) / 1e6;
		if(ms < 0)
			ms = 0;
		sys->diagAzFrameCbMs[cat] += ms;
		sys->diagAzFrameCbCount[cat]++;
		sys->diagAzMarkNs = endNs;
	}
};

void diagAzBegin(N64System *sys)
{
	sys->diagAzFrameCbMs = {};
	sys->diagAzFrameCbCount = {};
	sys->diagAzFrameFirstGapMs = 0;
	sys->diagAzFrameInternalGapMs = 0;
	sys->diagAzFrameLongestGapMs = 0;
	sys->diagAzFrameGapCount = 0;
	sys->diagAzSeenCallback = false;
	sys->diagAzInCoreRun = true;
	sys->diagAzMarkNs = diagAzNowNs();
}

void diagAzEnd(N64System *sys, double coreMs)
{
	double tailMs = sys->diagAzSeenCallback
		? double(diagAzNowNs() - sys->diagAzMarkNs) / 1e6 : 0;
	if(tailMs < 0)
		tailMs = 0;
	if(!sys->diagAzSeenCallback)
		sys->diagAzFrameFirstGapMs = coreMs; // no boundary seen
	sys->diagAzInCoreRun = false;
	if(coreMs > 50.0)
		return; // trimmed out, same rule as coreRun stats
	sys->diagAzFrames++;
	if(sys->diagAzSeenCallback)
		sys->diagAzCallbackFrames++;
	for(int i = 0; i < 7; i++)
	{
		sys->diagAzCbMsTotal[i] += sys->diagAzFrameCbMs[i];
		sys->diagAzCbCount[i] += sys->diagAzFrameCbCount[i];
		// per-frame category total as the max sample; a
		// single callback longer than that cannot hide
		sys->diagAzCbMsMax[i] = std::max(sys->diagAzCbMsMax[i],
			sys->diagAzFrameCbMs[i]);
	}
	sys->diagAzFirstGapMsTotal += sys->diagAzFrameFirstGapMs;
	sys->diagAzInternalGapMsTotal += sys->diagAzFrameInternalGapMs;
	sys->diagAzTailGapMsTotal += tailMs;
	sys->diagAzLongestGapMsTotal += sys->diagAzFrameLongestGapMs;
	sys->diagAzLongestGapMsMax = std::max(sys->diagAzLongestGapMsMax,
		sys->diagAzFrameLongestGapMs);
	sys->diagAzGapCountTotal += sys->diagAzFrameGapCount;
	if(coreMs > 14.0)
	{
		sys->diagAzSlowFrames++;
		sys->diagAzSlowCoreMsTotal += coreMs;
		for(int i = 0; i < 7; i++)
			sys->diagAzSlowCbMsTotal[i] += sys->diagAzFrameCbMs[i];
		sys->diagAzSlowFirstGapMsTotal += sys->diagAzFrameFirstGapMs;
		sys->diagAzSlowInternalGapMsTotal += sys->diagAzFrameInternalGapMs;
		sys->diagAzSlowTailGapMsTotal += tailMs;
		sys->diagAzSlowLongestGapMsTotal += sys->diagAzFrameLongestGapMs;
	}
}

std::string diagAzLines(const N64System &sys, const char *prefix)
{
	double n = sys.diagAzFrames > 0 ? sys.diagAzFrames : 1;
	double sn = sys.diagAzSlowFrames > 0 ? sys.diagAzSlowFrames : 1;
	auto cb = [&](const std::array<double, 7> &totals, double denom)
	{
		return std::format(
			"env:{:.3f} video:{:.3f} audio:{:.3f} input:{:.3f} vkIface:{:.3f} waitSync:{:.3f} lockQueue:{:.3f}",
			totals[0] / denom, totals[1] / denom, totals[2] / denom,
			totals[3] / denom, totals[4] / denom, totals[5] / denom,
			totals[6] / denom);
	};
	return std::format(
		"{}coreRun breakdown (bg, trimmed n:{} cbFrames:{}): firstGap:{:.3f} internalGap:{:.3f} tailGap:{:.3f} longestGap avg:{:.3f} max:{:.3f} gaps/frame:{:.1f} cb ms/frame {}\n"
		"{}coreRun cb counts/frame (bi): env:{:.2f} video:{:.2f} audio:{:.2f} input:{:.2f} vkIface:{:.2f} waitSync:{:.2f} lockQueue:{:.2f} cb frame-total max ms env:{:.2f} video:{:.2f} audio:{:.2f} input:{:.2f} vkIface:{:.2f} waitSync:{:.2f} lockQueue:{:.2f}\n"
		"{}coreRun slow frames (bg, >14ms n:{} core avg:{:.2f}): firstGap:{:.3f} internalGap:{:.3f} tailGap:{:.3f} longestGap:{:.3f} cb ms/frame {}\n",
		prefix, sys.diagAzFrames, sys.diagAzCallbackFrames,
		sys.diagAzFirstGapMsTotal / n,
		sys.diagAzInternalGapMsTotal / n,
		sys.diagAzTailGapMsTotal / n,
		sys.diagAzLongestGapMsTotal / n,
		sys.diagAzLongestGapMsMax,
		double(sys.diagAzGapCountTotal) / n,
		cb(sys.diagAzCbMsTotal, n),
		prefix,
		double(sys.diagAzCbCount[0]) / n,
		double(sys.diagAzCbCount[1]) / n,
		double(sys.diagAzCbCount[2]) / n,
		double(sys.diagAzCbCount[3]) / n,
		double(sys.diagAzCbCount[4]) / n,
		double(sys.diagAzCbCount[5]) / n,
		double(sys.diagAzCbCount[6]) / n,
		sys.diagAzCbMsMax[0], sys.diagAzCbMsMax[1],
		sys.diagAzCbMsMax[2], sys.diagAzCbMsMax[3],
		sys.diagAzCbMsMax[4], sys.diagAzCbMsMax[5],
		sys.diagAzCbMsMax[6],
		prefix, sys.diagAzSlowFrames,
		sys.diagAzSlowCoreMsTotal / sn,
		sys.diagAzSlowFirstGapMsTotal / sn,
		sys.diagAzSlowInternalGapMsTotal / sn,
		sys.diagAzSlowTailGapMsTotal / sn,
		sys.diagAzSlowLongestGapMsTotal / sn,
		cb(sys.diagAzSlowCbMsTotal, sn));
}

// ak-diag: trimmed jitter lines shared by the session summary
// and the crash report. Samples over 50ms (menu/pause/state
// save) are excluded from the averages and counted separately;
// drawn/skip separates presented frames from catch-up skip
// frames, which is where repeat-then-jump judder shows up.
std::string diagVkTrimmedLines(const N64System &sys, const char *prefix)
{
	auto stats = [](int count, double total, double sqTotal)
	{
		double n = count > 0 ? count : 1;
		double mean = total / n;
		double var = sqTotal / n - mean * mean;
		return std::pair{mean, var > 0 ? std::sqrt(var) : 0.0};
	};
	auto [intMean, intSd] = stats(sys.diagVkIntervalTrimCount,
		sys.diagVkIntervalTrimMsTotal, sys.diagVkIntervalTrimMsSqTotal);
	auto [coreMean, coreSd] = stats(sys.diagVkCoreRunTrimCount,
		sys.diagVkCoreRunTrimMsTotal, sys.diagVkCoreRunTrimMsSqTotal);
	auto [workMean, workSd] = stats(sys.diagVkWorkTrimCount,
		sys.diagVkWorkTrimMsTotal, sys.diagVkWorkTrimMsSqTotal);
	double frames = sys.diagFrameCount > 0 ? sys.diagFrameCount : 1;
	return std::format(
		"{}jitter trimmed (<=50ms, drawn-to-drawn): interval avg:{:.2f}ms sd:{:.2f} max:{:.2f} over20ms:{} over25ms:{} n:{} excluded:{} hist<=17/20/25/34/50:{}/{}/{}/{}/{} coreRun avg:{:.2f} sd:{:.2f} max:{:.2f} excluded:{} work avg:{:.2f} sd:{:.2f} max:{:.2f} excluded:{} audioFlush avg:{:.3f} max:{:.2f}\n"
		"{}frames drawn:{} skip:{} harvested:{} seqGap:{} unchanged:{}\n",
		prefix, intMean, intSd, sys.diagVkIntervalTrimMsMax,
		sys.diagVkIntervalTrimOver20, sys.diagVkIntervalTrimOver25,
		sys.diagVkIntervalTrimCount, sys.diagVkIntervalExcluded,
		sys.diagVkIntervalHist[0], sys.diagVkIntervalHist[1],
		sys.diagVkIntervalHist[2], sys.diagVkIntervalHist[3],
		sys.diagVkIntervalHist[4],
		coreMean, coreSd, sys.diagVkCoreRunTrimMsMax,
		sys.diagVkCoreRunExcluded,
		workMean, workSd, sys.diagVkWorkTrimMsMax,
		sys.diagVkWorkExcluded,
		sys.diagVkAudioFlushMsTotal / frames,
		sys.diagVkAudioFlushMsMax,
		prefix, sys.diagVkDrawnFrames, sys.diagVkSkipFrames,
		sys.diagVkHarvested, sys.diagVkSeqGapFrames,
		sys.diagVkUnchangedPresents);
}

std::string N64System::diagSessionSummary(const char *why) const
{
	std::time_t now = std::time(nullptr);
	char timeBuff[64]{};
	std::strftime(timeBuff, sizeof(timeBuff), "%Y-%m-%d %H:%M:%S %z",
		std::localtime(&now));
	std::string out;
	out += std::format("snapshot: {} ({})\n", timeBuff, why ? why : "");
	out += std::format("content: {}\n",
		diagSessionContent.size() ? diagSessionContent
			: contentFileName().size() ? std::string{contentFileName()}
			: "(none loaded)");
	out += std::format("renderer: {} rsp: {} vi overlay: {} threads: {} extraMemDisabled: {} gl state restore: {} depth mode: {} present mode: {} glide preset: {} isolation: {}\n",
		rendererLabel(diagSessionRendererMode),
		rspPluginValue(diagSessionRspMode),
		viOverlayValue(diagSessionViOverlayMode),
		threadValue(diagSessionThreadMode),
		extraMemValue(diagSessionDisableExtraMem),
		diagSessionGlStateRestore ? "on" : "off (A/B)",
		diagSessionDepthMode, diagSessionPresentMode, diagSessionGlidePreset,
		diagSessionIsolationMode);
	out += std::format("game loaded: {} core started: {} frames: {}\n",
		gameLoaded, coreStarted, diagFrameCount);
	out += std::format("presented: {} near-black: {} unpresented: {} dupe(NULL): {} black held: {} max black streak: {}\n",
		diagPresentedFrames, diagBlackFrames, diagUnpresentedRuns,
		diagDupeFrames, diagBlackHeld, diagBlackStreakMax);
	out += std::format("nominal fps: {:.3f} core sample rate: {:.1f} frontend forced rate: 44100\n",
		fps, coreSampleRate);
	out += std::format("effective speed (last window): {:.2f} fps ({:.1f}%) audio {:.0f} frames/sec\n",
		diagSpeedFps, diagSpeedPct, diagAudioFramesPerSec);
	out += std::format("effective speed (session): {:.2f} fps ({:.1f}%) over {:.1f}s audio {:.0f} frames/sec\n",
		diagSessionFps, diagSessionSpeedPct, diagSessionElapsedSec,
		diagSessionAudioFramesPerSec);
	out += std::format("audio frames total: {} last run: {} max run: {} zero-audio runs: {} (late {})\n",
		diagAudioFramesTotal, diagAudioFramesLast, diagAudioFramesMax,
		diagAudioZeroRuns, diagAudioZeroRunsLate);
	out += std::format("audio peak: {} clipped samples: {} buffer fill max: {}% capacity: {} frames overrun writes: {} dropped frames: {}\n",
		diagAudioPeak, diagAudioClippedSamples,
		diagAudioBufferFillMaxPct, diagAudioBufferCapacityFrames,
		diagAudioOverrunWrites, diagAudioDroppedFrames);
	out += std::format("audio pop guard (as): splice fades: {} underrun suspects: {} silence inserted: {} buffer fill min: {}% last: {}%\n",
		diagAudioSpliceFades, diagAudioUnderrunSuspects,
		diagAudioSilenceInserted, diagAudioBufferFillMinPct,
		diagAudioBufferFillLastPct);
	out += std::format("audio drc (as): chunks: {} frames delta: {} ratio permille min: {} max: {} last: {}\n",
		diagAudioDrcChunks, diagAudioDrcFramesDelta,
		diagAudioDrcRatioMinPermille, diagAudioDrcRatioMaxPermille,
		int(audioDrcRatio * 1000.));
	out += std::format("hw stats: {}\n", diagHwStats);
	out += std::format("vulkan: status:{} set_image:{} readback ok:{} fail:{} last:{}x{} format:{} present:async-ring pacing:{} rdpSync:{} upscale:{} ssaa:{} viFilter:{} harvested:{} inFlight:{} delay:{} waits:{} pollHits:{} pollMisses:{} shortWaits:{}/{} waitSyncCalls:{} droppedStale:{} unchangedPresents:{} stagingCached:{} stagingCoherent:{} memType:{} memFlags:{:#x}\n",
		diagVkStatus, diagVkSetImageCount, diagVkReadbackOk,
		diagVkReadbackFail, diagVkLastWidth, diagVkLastHeight,
		diagVkLastFormat, vkPacingLabel(vkPacingMode), vkRdpSyncLabel(diagSessionVkRdpSyncMode), vkUpscaleValue(diagSessionVkUpscaleMode), vkSsaaLabel(diagSessionVkUpscaleMode, diagSessionVkSsaaMode), vkViFilterLabel(diagSessionVkViFilterMask),
		diagVkHarvested, diagVkInFlight,
		diagVkPresentDelay, diagVkFenceWaits, diagVkFencePollHits,
		diagVkPollMisses, diagVkShortWaitHits, diagVkShortWaits,
		diagVkWaitSyncCalls, diagVkDroppedStale,
		diagVkUnchangedPresents, diagVkStagingCached,
		diagVkStagingCoherent, diagVkMemoryType, diagVkMemoryFlags);
	out += std::format("vulkan direct present: mode:{} active:{} slots:{} submitted:{} presented:{} dropped:{} waits:{} waitMs:{:.1f} pollHits:{} pollMisses:{} probe:{} fallback:{}\n",
		vkPresentLabel(diagSessionVkPresentMode), diagVkDirectActive,
		diagVkDirectSlots, diagVkDirectSubmitted, diagVkDirectPresented,
		diagVkDirectDropped, diagVkDirectWaits, diagVkDirectWaitMsTotal,
		diagVkDirectPollHits, diagVkDirectPollMisses,
		diagVkDirectProbe, diagVkDirectFallback);
	{
		double frames = diagFrameCount > 0 ? diagFrameCount : 1;
		double harvested = diagVkHarvested > 0 ? diagVkHarvested : 1;
		out += std::format("vulkan timing avg ms: coreRun:{:.3f} capture:{:.3f} fenceWait:{:.3f} convert:{:.3f} waitSync:{:.3f} (per frame; convert per harvested)\n",
			diagVkCoreRunMsTotal / frames, diagVkCaptureMsTotal / frames,
			diagVkFenceWaitMsTotal / frames,
			diagVkConvertMsTotal / harvested,
			diagVkWaitSyncMsTotal / frames);
	}
	{
		double n = diagVkFrameIntervalCount > 0 ? diagVkFrameIntervalCount : 1;
		double mean = diagVkFrameIntervalMsTotal / n;
		double var = diagVkFrameIntervalMsSqTotal / n - mean * mean;
		double sd = var > 0 ? std::sqrt(var) : 0;
		double coreMean = diagVkCoreRunMsTotal / (diagFrameCount > 0 ? diagFrameCount : 1);
		double coreVar = diagVkCoreRunMsSqTotal / (diagFrameCount > 0 ? diagFrameCount : 1)
			- coreMean * coreMean;
		double coreSd = coreVar > 0 ? std::sqrt(coreVar) : 0;
		out += std::format("vulkan jitter: frameInterval avg:{:.2f}ms sd:{:.2f} max:{:.2f} over20ms:{} over25ms:{} n:{} coreRun sd:{:.2f} max:{:.2f}\n",
			mean, sd, diagVkFrameIntervalMsMax,
			diagVkFrameIntervalOver20, diagVkFrameIntervalOver25,
			diagVkFrameIntervalCount, coreSd, diagVkCoreRunMsMax);
	}
	out += diagVkTrimmedLines(*this, "vulkan ");
	out += diagAzLines(*this, "vulkan ");
	return out;
}




namespace
{

// ---- libretro callbacks ----

void retroLog(enum retro_log_level level, const char *fmt, ...)
{
	char buff[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buff, sizeof(buff), fmt, ap);
	va_end(ap);
	// core is chatty at debug/info; keep warnings and above, plus
	// anything that looks like an error at info level is lost, so
	// also keep info during the spike for device diagnosis
	if(level >= RETRO_LOG_INFO)
		N64System::log.info("[core:{}] {}", (int)level, buff);
}

[[maybe_unused]] uintptr_t getCurrentFramebuffer()
{
	return gN64 ? uintptr_t(gN64->hwFbo) : 0;
}

[[maybe_unused]] retro_proc_address_t getProcAddress(const char *sym)
{
	// i/j-diag: eglGetProcAddress on some Android drivers returns
	// a non-null stub even for unsupported names, which can send
	// glsm/GLideN64 down extension paths that crash when called.
	// Prefer the real GLES3 library symbols; use EGL only for
	// EXT/OES/ANDROID entry points. Also gate ES 3.1/3.2 core
	// entry points on the actual context version: libGLESv3.so
	// exports them even when imagine created an ES 3.0 context,
	// and calling them there is undefined.
	std::string_view name{sym};
	static int glMinor = -1;
	if(glMinor < 0)
	{
		glMinor = 0;
		if(auto *v = (const char*)glGetString(GL_VERSION))
		{
			int major{}, minor{};
			if(std::sscanf(v, "OpenGL ES %d.%d", &major, &minor) == 2
				&& major == 3)
				glMinor = minor;
		}
		N64System::log.info("diag J getProcAddress GL ES 3.{}", glMinor);
	}
	static constexpr const char *es31Names[]{
		"glBindImageTexture", "glMemoryBarrier",
		"glTexStorage2DMultisample", "glDispatchCompute",
		"glGetProgramInterfaceiv", "glGetProgramResourceIndex"};
	static constexpr const char *es32Names[]{
		"glCopyImageSubData", "glDrawRangeElementsBaseVertex",
		"glDrawElementsBaseVertex", "glEnablei", "glDisablei",
		"glBlendEquationi", "glColorMaski", "glTexBuffer",
		"glPrimitiveBoundingBox"};
	if(glMinor < 1)
		for(auto *n : es31Names)
			if(name == n)
				return nullptr;
	if(glMinor < 2)
		for(auto *n : es32Names)
			if(name == n)
				return nullptr;
	static void *gles3 = dlopen("libGLESv3.so", RTLD_NOW | RTLD_LOCAL);
	if(gles3)
		if(auto addr = dlsym(gles3, sym))
			return (retro_proc_address_t)addr;
	if(name.contains("EXT") || name.contains("OES")
		|| name.contains("ANDROID") || name.contains("NV")
		|| name.contains("ARM") || name.contains("KHR"))
		return (retro_proc_address_t)eglGetProcAddress(sym);
	return nullptr;
}

// ---- af-diag: paraLLEl-RDP (Vulkan) diagnostic frontend ----
//
// Entry-check spike only: Angrylion remains the default and
// this path is reachable solely when the Renderer menu switch
// selects paraLLEl-RDP for a load. libvulkan is dlopen'd and
// every entry point resolved through vkGetInstanceProcAddr /
// vkGetDeviceProcAddr, so libmain gains no link dependency
// and devices without Vulkan simply fail the probe and fall
// back to Angrylion. Presentation is a CPU readback
// (VkImage -> staging buffer -> existing software pixmap
// path); ag-diag made it an async ring (submit frame N,
// present frame N-1) after af's same-frame fence wait
// measured slower than Angrylion on device. A Vulkan
// surface / GL interop present would need common-framework
// surface plumbing, so it is out of scope for this diag.
//
// Struct layouts mirror libretro_vulkan.h (HW render
// interface version 5, negotiation interface version 2 with
// the v1 create_device entry point used; create_instance /
// create_device2 are not implemented and are reported as
// negotiation version 1 support).

struct RetroVulkanImage
{
	VkImageView image_view;
	VkImageLayout image_layout;
	VkImageViewCreateInfo create_info;
};

struct RetroVulkanContext
{
	VkPhysicalDevice gpu;
	VkDevice device;
	VkQueue queue;
	uint32_t queue_family_index;
	VkQueue presentation_queue;
	uint32_t presentation_queue_family_index;
};

using RetroVulkanCreateDeviceFn = bool (*)(RetroVulkanContext *context,
	VkInstance instance, VkPhysicalDevice gpu, VkSurfaceKHR surface,
	PFN_vkGetInstanceProcAddr get_instance_proc_addr,
	const char **required_device_extensions,
	unsigned num_required_device_extensions,
	const char **required_device_layers,
	unsigned num_required_device_layers,
	const VkPhysicalDeviceFeatures *required_features);

struct RetroVulkanNegotiation
{
	int interface_type;
	unsigned interface_version;
	const VkApplicationInfo *(*get_application_info)();
	RetroVulkanCreateDeviceFn create_device;
	void (*destroy_device)();
	void *create_instance; // v2, not implemented
	void *create_device2; // v2, not implemented
};

struct RetroHwInterfaceVulkan
{
	int interface_type; // RETRO_HW_RENDER_INTERFACE_VULKAN = 0
	unsigned interface_version; // 5
	void *handle;
	VkInstance instance;
	VkPhysicalDevice gpu;
	VkDevice device;
	PFN_vkGetDeviceProcAddr get_device_proc_addr;
	PFN_vkGetInstanceProcAddr get_instance_proc_addr;
	VkQueue queue;
	unsigned queue_index;
	void (*set_image)(void *handle, const RetroVulkanImage *image,
		uint32_t num_semaphores, const VkSemaphore *semaphores,
		uint32_t src_queue_family);
	uint32_t (*get_sync_index)(void *handle);
	uint32_t (*get_sync_index_mask)(void *handle);
	void (*set_command_buffers)(void *handle, uint32_t num_cmd,
		const VkCommandBuffer *cmd);
	void (*wait_sync_index)(void *handle);
	void (*lock_queue)(void *handle);
	void (*unlock_queue)(void *handle);
	void (*set_signal_semaphore)(void *handle, VkSemaphore semaphore);
};

constexpr uint32_t vkSyncSlots{4}; // get_sync_index_mask = 0b1111

// ao-diag: imagine Texture carrier for a direct-present GL
// texture. makeTexture() would allocate immutable storage
// (glTexStorage2D), which glEGLImageTargetTexture2DOES cannot
// redefine, so the slot texture starts as a bare name adopted
// on the GL thread and backed by the EGLImage instead. The
// imagine deleter still owns GL deletion via the renderer
// task. N64-only; no common-framework change.
struct DirectGlTexture : Gfx::Texture
{
	using Gfx::Texture::Texture;
	void adoptName(GLuint name, int w, int h)
	{
		texName_.get() = name;
		pixDesc = {{w, h}, PixelFmtRGBA8888};
		levels_ = 1;
		type_ = Gfx::TextureType::T2D_4;
	}
};

struct VkFrontend
{
	N64System *sys{};
	void *lib{}; // libvulkan.so, intentionally never dlclose'd
	PFN_vkGetInstanceProcAddr getInstanceProcAddr{};
	PFN_vkCreateInstance createInstance{};
	PFN_vkGetDeviceProcAddr getDeviceProcAddr{};

	VkInstance instance{};
	VkPhysicalDevice gpu{};
	VkDevice device{};
	VkQueue queue{};
	uint32_t queueFamily{UINT32_MAX};
	bool deviceCreatedByCore{};
	bool ready{};
	std::string deviceName;
	uint32_t deviceApiVersion{};
	uint32_t driverVersion{};
	uint32_t instanceApiVersion{};

	bool hasNegotiation{};
	RetroVulkanNegotiation negotiation{};
	RetroHwInterfaceVulkan iface{};

	// instance functions
	PFN_vkDestroyInstance destroyInstance{};
	PFN_vkEnumeratePhysicalDevices enumeratePhysicalDevices{};
	PFN_vkGetPhysicalDeviceProperties getPhysicalDeviceProperties{};
	PFN_vkGetPhysicalDeviceQueueFamilyProperties getQueueFamilyProperties{};
	PFN_vkGetPhysicalDeviceMemoryProperties getMemoryProperties{};
	PFN_vkGetPhysicalDeviceFeatures getPhysicalDeviceFeatures{};
	PFN_vkEnumerateDeviceExtensionProperties enumerateDeviceExtensions{};
	PFN_vkCreateDevice createDevice{};
	// device functions
	PFN_vkDestroyDevice destroyDevice{};
	PFN_vkGetDeviceQueue getDeviceQueue{};
	PFN_vkDeviceWaitIdle deviceWaitIdle{};
	PFN_vkQueueSubmit queueSubmit{};
	PFN_vkQueueWaitIdle queueWaitIdle{};
	PFN_vkCreateCommandPool createCommandPool{};
	PFN_vkDestroyCommandPool destroyCommandPool{};
	PFN_vkAllocateCommandBuffers allocateCommandBuffers{};
	PFN_vkResetCommandPool resetCommandPool{};
	PFN_vkBeginCommandBuffer beginCommandBuffer{};
	PFN_vkEndCommandBuffer endCommandBuffer{};
	PFN_vkCmdPipelineBarrier cmdPipelineBarrier{};
	PFN_vkCmdCopyImageToBuffer cmdCopyImageToBuffer{};
	PFN_vkCreateBuffer createBuffer{};
	PFN_vkDestroyBuffer destroyBuffer{};
	PFN_vkGetBufferMemoryRequirements getBufferMemoryRequirements{};
	PFN_vkAllocateMemory allocateMemory{};
	PFN_vkFreeMemory freeMemory{};
	PFN_vkBindBufferMemory bindBufferMemory{};
	PFN_vkMapMemory mapMemory{};
	PFN_vkUnmapMemory unmapMemory{};
	PFN_vkInvalidateMappedMemoryRanges invalidateMappedMemoryRanges{};
	PFN_vkCreateFence createFence{};
	PFN_vkDestroyFence destroyFence{};
	PFN_vkWaitForFences waitForFences{};
	PFN_vkResetFences resetFences{};
	PFN_vkGetFenceStatus getFenceStatus{};
	// ao-diag: direct GL interop (optional; resolved when the
	// device was created with the AHB external-memory ext)
	PFN_vkGetPhysicalDeviceFormatProperties getFormatProperties{};
	PFN_vkCreateImage createImage{};
	PFN_vkDestroyImage destroyImage{};
	PFN_vkGetImageMemoryRequirements getImageMemoryRequirements{};
	PFN_vkBindImageMemory bindImageMemory{};
	PFN_vkCmdCopyImage cmdCopyImage{};
	PFN_vkCmdBlitImage cmdBlitImage{};
	PFN_vkGetMemoryAndroidHardwareBufferANDROID getMemoryAHB{};

	std::mutex queueMutex;
	uint32_t syncIndex{};

	// pending frame state from set_image / set_command_buffers /
	// set_signal_semaphore, consumed by the readback submit
	VkImage pendingImage{};
	VkImageLayout pendingLayout{VK_IMAGE_LAYOUT_UNDEFINED};
	VkFormat pendingFormat{VK_FORMAT_UNDEFINED};
	uint32_t pendingSrcQueueFamily{VK_QUEUE_FAMILY_IGNORED};
	std::vector<VkSemaphore> pendingWaitSemaphores;
	std::vector<VkCommandBuffer> pendingCmdBuffers;
	VkSemaphore pendingSignalSemaphore{};

	// ag-diag: async readback ring (emu thread only). af
	// submitted the copy and waited on its fence in the same
	// frame, serializing GPU copy + CPU convert behind every
	// core.run (Mario 64 86-93% vs Angrylion 96-100%). Each
	// slot now owns its pool/buffer/staging/fence; a frame is
	// submitted into a free slot and the oldest in-flight
	// slot is harvested for presentation, so the copy of
	// frame N overlaps core.run/convert of frame N+1.
	// ai-diag: ah still waited on a fence every frame at
	// delay 1 (staging was coherent-but-uncached), so the
	// ring is 4 slots and harvest is poll-first; blocking
	// waits happen only when the ring is actually full.
	// ak-diag: submit-before-harvest + trimmed stats.
	// aj-diag: ai's ~2-frame target delay measured fast
	// (fenceWaits 0) but felt unstable on device (Mario 64
	// ~90% by feel vs 103% last-window). A poll miss left
	// the backlog one frame deeper forever, so delay and
	// repeat-frame judder accumulated. Stable mode targets
	// a 1-frame delay and drops ready stale frames to
	// resync instead of presenting the whole backlog.
	static constexpr uint32_t vkRingSlots{4};
	struct ReadbackSlot
	{
		VkCommandPool cmdPool{};
		VkCommandBuffer cmdBuffer{};
		VkFence fence{};
		VkBuffer stagingBuffer{};
		VkDeviceMemory stagingMemory{};
		VkDeviceSize stagingSize{};
		void *stagingMapped{};
		bool stagingCoherent{};
		bool stagingCached{};
		bool inFlight{};
		int width{}, height{};
		bool bgra{};
		uint64_t seq{};
	};
	std::array<ReadbackSlot, vkRingSlots> ring{};
	uint32_t ringHead{}; // oldest in-flight slot
	uint32_t ringTail{}; // next slot to submit into
	uint32_t ringInFlight{};
	uint64_t ringSeq{};
	// last readback fence submitted per core sync index, so
	// wait_sync_index still waits the copy that read the
	// image the core is about to reuse (handles not owned)
	std::array<VkFence, vkSyncSlots> syncFences{};

	// ao-diag: direct GL interop ring. Each slot is an
	// AHB-backed exportable VkImage (RGBA8) imported into GL
	// as an EGLImage texture owned by an imagine Texture
	// object (so TextureSpan/setExternalImage work unchanged).
	// The core image is GPU-copied/blitted into a slot and
	// the oldest landed slot is presented, mirroring the
	// readback ring's pacing without the CPU convert/upload.
	// Sync is the slot fence (poll-first, like readback);
	// a slot is never rewritten while it is the presented
	// one. directFailed latches readback fallback for the
	// session after any probe/setup failure.
	bool directExtEnabled{}; // device created with AHB ext
	bool directFailed{}; // latched fallback to readback
	bool directReady{}; // slots created at directW x directH
	int directW{}, directH{};
	// ap-diag: ao's 4-slot ring (one slot held by the
	// presented picture, so 3 usable) filled whenever the
	// 2x GPU copy lagged a frame behind, and the harvest
	// then blocked the emu thread on a fence (223 waits /
	// 1503 submits on Mali-G57). The direct ring is now
	// 6 slots, absorbing copy-latency variance without a
	// stall; huge frames (4x of 640x480) stay at 4 slots
	// so AHB memory does not balloon (~20MB per slot).
	static constexpr uint32_t vkDirectRingSlots{6};
	uint32_t directSlotCount{4}; // live slots, set at setup
	struct DirectSlot
	{
		VkCommandPool cmdPool{};
		VkCommandBuffer cmdBuffer{};
		VkFence fence{};
		VkImage image{};
		VkDeviceMemory memory{};
		void *ahb{}; // AHardwareBuffer*, released at teardown
		void *eglImage{}; // EGLImageKHR, destroyed on GL thread
		DirectGlTexture glTexture{};
		bool layoutGeneral{}; // false = UNDEFINED (first use)
		bool inFlight{};
		uint64_t seq{};
	};
	std::array<DirectSlot, vkDirectRingSlots> direct{};
	uint32_t directHead{}; // oldest in-flight slot
	uint32_t directTail{}; // next slot to submit into
	uint32_t directInFlight{};
	uint64_t directSeq{};
	int directPresentedSlot{-1}; // slot currently on screen
	// EGL entry points resolved on the GL thread at setup
	void *eglDisplay{}; // EGLDisplay
	void *eglCreateImageFn{};
	void *eglDestroyImageFn{};
};

VkFrontend *vkOf(N64System *sys)
{
	return sys ? static_cast<VkFrontend*>(sys->vkState) : nullptr;
}

void vkSetStatus(N64System *sys, std::string status, bool breadcrumb = false)
{
	if(!sys)
		return;
	sys->diagVkStatus = status;
	N64System::log.info("af-diag Vulkan: {}", status);
	if(breadcrumb)
		diagBreadcrumb(sys, ("Vulkan: " + status).c_str());
}

bool vkLoadLoader(N64System *sys, VkFrontend &vk)
{
	if(vk.lib && vk.getInstanceProcAddr && vk.createInstance)
		return true;
	vk.lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
	if(!vk.lib)
	{
		vkSetStatus(sys, std::format("dlopen libvulkan.so failed: {}",
			dlerror() ? dlerror() : "?"), true);
		return false;
	}
	vk.getInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
		dlsym(vk.lib, "vkGetInstanceProcAddr"));
	vk.createInstance = reinterpret_cast<PFN_vkCreateInstance>(
		dlsym(vk.lib, "vkCreateInstance"));
	if(!vk.getInstanceProcAddr || !vk.createInstance)
	{
		vkSetStatus(sys, "libvulkan.so missing vkGetInstanceProcAddr/vkCreateInstance", true);
		return false;
	}
	if(auto enumerateVersion = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
			dlsym(vk.lib, "vkEnumerateInstanceVersion")))
		enumerateVersion(&vk.instanceApiVersion);
	return true;
}

template <class T>
bool vkResolveInstanceFn(VkFrontend &vk, T &fn, const char *name)
{
	fn = reinterpret_cast<T>(vk.getInstanceProcAddr(vk.instance, name));
	if(!fn)
		N64System::log.error("af-diag Vulkan: missing instance function {}", name);
	return fn != nullptr;
}

template <class T>
bool vkResolveDeviceFn(VkFrontend &vk, T &fn, const char *name)
{
	fn = reinterpret_cast<T>(vk.getDeviceProcAddr(vk.device, name));
	if(!fn)
		N64System::log.error("af-diag Vulkan: missing device function {}", name);
	return fn != nullptr;
}

// Creates a throwaway instance to check that Vulkan exists and
// offers a graphics+compute queue, before load_game is asked
// to start paraLLEl. Failure here falls back to Angrylion
// without involving the core at all.
bool vkProbe(N64System *sys, VkFrontend &vk)
{
	if(!vkLoadLoader(sys, vk))
		return false;
	VkApplicationInfo appInfo{};
	appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	appInfo.pApplicationName = "BitN64";
	appInfo.applicationVersion = 1;
	appInfo.pEngineName = "BitN64";
	appInfo.engineVersion = 1;
	appInfo.apiVersion = VK_API_VERSION_1_1;
	VkInstanceCreateInfo createInfo{};
	createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	createInfo.pApplicationInfo = &appInfo;
	VkInstance instance{};
	if(auto result = vk.createInstance(&createInfo, nullptr, &instance);
		result != VK_SUCCESS || !instance)
	{
		vkSetStatus(sys, std::format("probe vkCreateInstance failed VkResult:{}", int(result)), true);
		return false;
	}
	auto destroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(
		vk.getInstanceProcAddr(instance, "vkDestroyInstance"));
	auto enumerateDevices = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
		vk.getInstanceProcAddr(instance, "vkEnumeratePhysicalDevices"));
	auto getQueueFamilies = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
		vk.getInstanceProcAddr(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
	auto getProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
		vk.getInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties"));
	bool ok{};
	std::string detail{"no physical device with graphics+compute queue"};
	if(enumerateDevices && getQueueFamilies)
	{
		uint32_t count{};
		enumerateDevices(instance, &count, nullptr);
		std::vector<VkPhysicalDevice> devices(count);
		if(count && enumerateDevices(instance, &count, devices.data()) == VK_SUCCESS)
		{
			for(auto device : devices)
			{
				uint32_t familyCount{};
				getQueueFamilies(device, &familyCount, nullptr);
				std::vector<VkQueueFamilyProperties> families(familyCount);
				getQueueFamilies(device, &familyCount, families.data());
				for(uint32_t i = 0; i < familyCount && !ok; i++)
				{
					if(families[i].queueCount
						&& (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
						&& (families[i].queueFlags & VK_QUEUE_COMPUTE_BIT))
					{
						ok = true;
						if(getProperties)
						{
							VkPhysicalDeviceProperties props{};
							getProperties(device, &props);
							detail = std::format("{} api:{}.{}.{} queueFamily:{}",
								props.deviceName,
								VK_VERSION_MAJOR(props.apiVersion),
								VK_VERSION_MINOR(props.apiVersion),
								VK_VERSION_PATCH(props.apiVersion), i);
						}
					}
				}
				if(ok)
					break;
			}
		}
	}
	if(destroyInstance)
		destroyInstance(instance, nullptr);
	vkSetStatus(sys, std::format("probe {}: {}", ok ? "ok" : "failed", detail), true);
	return ok;
}

void vkSetImage(void *handle, const RetroVulkanImage *image,
	uint32_t numSemaphores, const VkSemaphore *semaphores,
	uint32_t srcQueueFamily)
{
	auto *vk = static_cast<VkFrontend*>(handle);
	DiagAzCb azCb{vk ? vk->sys : nullptr, 4};
	if(!vk || !vk->sys)
		return;
	vk->sys->diagVkSetImageCount++;
	vk->pendingWaitSemaphores.clear();
	if(semaphores)
		for(uint32_t i = 0; i < numSemaphores; i++)
			if(semaphores[i])
				vk->pendingWaitSemaphores.push_back(semaphores[i]);
	vk->pendingSrcQueueFamily = srcQueueFamily;
	if(!image || !image->create_info.image)
	{
		vk->pendingImage = VK_NULL_HANDLE;
		vkSetStatus(vk->sys, "set_image called with no image");
		return;
	}
	vk->pendingImage = image->create_info.image;
	vk->pendingLayout = image->image_layout;
	vk->pendingFormat = image->create_info.format;
	vk->sys->diagVkLastFormat = int(image->create_info.format);
	if(vk->sys->diagVkSetImageCount <= 3)
		N64System::log.info(
			"af-diag Vulkan set_image #{} format:{} layout:{} semaphores:{} srcQueueFamily:{}",
			vk->sys->diagVkSetImageCount, int(vk->pendingFormat),
			int(vk->pendingLayout), numSemaphores, srcQueueFamily);
}

uint32_t vkGetSyncIndex(void *handle)
{
	auto *vk = static_cast<VkFrontend*>(handle);
	DiagAzCb azCb{vk ? vk->sys : nullptr, 4};
	return vk ? vk->syncIndex : 0;
}

uint32_t vkGetSyncIndexMask(void *)
{
	return (1u << vkSyncSlots) - 1;
}

void vkSetCommandBuffers(void *handle, uint32_t numCmd,
	const VkCommandBuffer *cmd)
{
	auto *vk = static_cast<VkFrontend*>(handle);
	DiagAzCb azCb{vk ? vk->sys : nullptr, 4};
	if(!vk)
		return;
	vk->pendingCmdBuffers.clear();
	if(cmd)
		for(uint32_t i = 0; i < numCmd; i++)
			if(cmd[i])
				vk->pendingCmdBuffers.push_back(cmd[i]);
}

void vkWaitSyncIndex(void *handle)
{
	auto *vk = static_cast<VkFrontend*>(handle);
	DiagAzCb azCb{vk ? vk->sys : nullptr, 5};
	if(!vk || !vk->ready || !vk->waitForFences)
		return;
	auto fence = vk->syncFences[vk->syncIndex % vkSyncSlots];
	if(fence)
	{
		if(vk->sys)
			vk->sys->diagVkWaitSyncCalls++;
		auto waitStart = std::chrono::steady_clock::now();
		vk->waitForFences(vk->device, 1, &fence, VK_TRUE, 5'000'000'000ull);
		if(vk->sys)
			vk->sys->diagVkWaitSyncMsTotal += std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - waitStart).count();
	}
}

void vkLockQueue(void *handle)
{
	auto *vk = static_cast<VkFrontend*>(handle);
	DiagAzCb azCb{vk ? vk->sys : nullptr, 6};
	if(vk)
		vk->queueMutex.lock();
}

void vkUnlockQueue(void *handle)
{
	auto *vk = static_cast<VkFrontend*>(handle);
	if(vk)
		vk->queueMutex.unlock();
}

void vkSetSignalSemaphore(void *handle, VkSemaphore semaphore)
{
	auto *vk = static_cast<VkFrontend*>(handle);
	DiagAzCb azCb{vk ? vk->sys : nullptr, 4};
	if(vk)
		vk->pendingSignalSemaphore = semaphore;
}

// Submits any core command buffers handed over through
// set_command_buffers, then an empty submit signalling the
// set_signal_semaphore semaphore if one is still pending.
// Used on frames with no readback (dupe / unsupported format)
// so the sync contract is honoured every frame. The readback
// path folds both into its own submit instead.
bool vkFlushPendingWork(N64System *sys, VkFrontend &vk)
{
	if(!vk.ready || !vk.queueSubmit)
		return false;
	bool ok{true};
	if(vk.pendingCmdBuffers.size())
	{
		VkSubmitInfo submit{};
		submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submit.commandBufferCount = uint32_t(vk.pendingCmdBuffers.size());
		submit.pCommandBuffers = vk.pendingCmdBuffers.data();
		VkResult result;
		{
			std::lock_guard lock{vk.queueMutex};
			result = vk.queueSubmit(vk.queue, 1, &submit, VK_NULL_HANDLE);
		}
		vk.pendingCmdBuffers.clear();
		if(result != VK_SUCCESS)
		{
			vkSetStatus(sys, std::format(
				"set_command_buffers submit failed VkResult:{}", int(result)));
			ok = false;
		}
	}
	if(vk.pendingSignalSemaphore || vk.pendingWaitSemaphores.size())
	{
		VkSubmitInfo submit{};
		submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		if(vk.pendingSignalSemaphore)
		{
			submit.signalSemaphoreCount = 1;
			submit.pSignalSemaphores = &vk.pendingSignalSemaphore;
		}
		// wait semaphores from set_image are consumed by this
		// submit too when no readback happens
		std::vector<VkPipelineStageFlags> waitStages(
			vk.pendingWaitSemaphores.size(), VK_PIPELINE_STAGE_TRANSFER_BIT);
		submit.waitSemaphoreCount = uint32_t(vk.pendingWaitSemaphores.size());
		submit.pWaitSemaphores = vk.pendingWaitSemaphores.data();
		submit.pWaitDstStageMask = waitStages.data();
		VkResult result;
		{
			std::lock_guard lock{vk.queueMutex};
			result = vk.queueSubmit(vk.queue, 1, &submit, VK_NULL_HANDLE);
		}
		vk.pendingSignalSemaphore = VK_NULL_HANDLE;
		vk.pendingWaitSemaphores.clear();
		if(result != VK_SUCCESS)
		{
			vkSetStatus(sys, std::format(
				"signal semaphore submit failed VkResult:{}", int(result)));
			ok = false;
		}
	}
	vk.pendingImage = VK_NULL_HANDLE;
	return ok;
}

bool envCallbackInner(unsigned cmd, void *data)
{
	switch(cmd)
	{
		case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
		{
			if(!data)
				return false;
			auto fmt = *(retro_pixel_format*)data;
			{
				char buff[96];
				std::snprintf(buff, sizeof(buff),
					"environ SET_PIXEL_FORMAT fmt:%d accepted:%d",
					int(fmt),
					fmt == RETRO_PIXEL_FORMAT_XRGB8888
						|| fmt == RETRO_PIXEL_FORMAT_RGB565);
				diagEnvironBreadcrumb(buff);
			}
			if(fmt != RETRO_PIXEL_FORMAT_XRGB8888 && fmt != RETRO_PIXEL_FORMAT_RGB565)
				return false;
			if(gN64)
				gN64->pixelFormat = int(fmt);
			return true;
		}
		case RETRO_ENVIRONMENT_GET_CAN_DUPE:
			// s-diag: MUST be true for this core. With false the
			// core may not pass NULL for duplicated frames, so
			// GLideN64 presents the blank-VI frame as a valid HW
			// frame with a cleared (black) FBO. Mario 64 renders
			// at 30fps against 60 VI/s, so ~half the presented
			// frames were near-black (r-diag device report:
			// presented 812, near-black 396, unpresented 0) and
			// alternated with real frames = the flicker. With
			// true, blank frames arrive as NULL, hwFrameValid
			// stays false and the previous frame is held.
			// (BitPS keeps false for FF phase-lock reasons; that
			// trade-off does not apply here, black swaps are
			// strictly worse.)
			if(data)
				*(bool*)data = true;
			return true;
		case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
			if(data)
				*(const char**)data = gN64 ? gN64->systemDir.data() : nullptr;
			return gN64 != nullptr;
		case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
			if(data)
				*(const char**)data = gN64 ? gN64->saveDir.data() : nullptr;
			return gN64 != nullptr;
		case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
			if(data)
				((retro_log_callback*)data)->log = retroLog;
			return true;
		case RETRO_ENVIRONMENT_SET_HW_RENDER:
		{
			// af-diag: Vulkan HW rendering is accepted only for
			// a load that selected paraLLEl-RDP. Every other
			// request (GLideN64/OpenGL, or Vulkan while
			// Angrylion is selected) is refused exactly as in
			// ab-ae, so the dormant GL path stays unreachable
			// and the Angrylion path is unchanged.
			auto *hw = (retro_hw_render_callback*)data;
			int type = hw ? int(hw->context_type) : -1;
			if(gN64 && hw && gN64->appliedRendererMode == 1
				&& hw->context_type == RETRO_HW_CONTEXT_VULKAN)
			{
				gN64->hwRender = *hw;
				gN64->hwRenderRequested = true;
				gN64->vkActive = true;
				gN64->diagHwRenderType = type;
				char buff[160];
				std::snprintf(buff, sizeof(buff),
					"environ SET_HW_RENDER accepted Vulkan versionRaw:%u depth:%d stencil:%d bottomLeft:%d cache:%d",
					hw->version_major,
					int(hw->depth), int(hw->stencil),
					int(hw->bottom_left_origin), int(hw->cache_context));
				diagEnvironBreadcrumb(buff);
				N64System::log.info("SET_HW_RENDER accepted Vulkan (paraLLEl diag) versionRaw:{}",
					hw->version_major);
				return true;
			}
			if(gN64)
			{
				gN64->diagHwRenderRefused = true;
				gN64->diagHwRenderType = type;
			}
			char buff[192];
			std::snprintf(buff, sizeof(buff),
				"environ SET_HW_RENDER refused type:%d depth:%d stencil:%d bottomLeft:%d cache:%d appliedRenderer:%s",
				type, hw ? int(hw->depth) : -1,
				hw ? int(hw->stencil) : -1,
				hw ? int(hw->bottom_left_origin) : -1,
				hw ? int(hw->cache_context) : -1,
				gN64 ? rendererPluginValue(gN64->appliedRendererMode) : "?");
			diagEnvironBreadcrumb(buff);
			N64System::log.info("SET_HW_RENDER refused type:{} (GLideN64 cut; Vulkan only for paraLLEl diag load)",
				type);
			return false;
		}
		case RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE:
		{
			// af-diag: paraLLEl passes its negotiation interface
			// right after SET_HW_RENDER, inside load_game. Store
			// it and create the Vulkan instance/device now (via
			// the core's create_device when provided) so a
			// failure can still fall back to Angrylion before
			// context_reset / first frame.
			auto *negotiation = (RetroVulkanNegotiation*)data;
			if(!gN64 || !negotiation || gN64->appliedRendererMode != 1
				|| negotiation->interface_type
					!= RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN)
			{
				diagEnvironBreadcrumb(
					"environ SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE refused");
				return false;
			}
			if(!gN64->vkState)
			{
				auto *vk = new VkFrontend{};
				vk->sys = gN64;
				gN64->vkState = vk;
			}
			auto &vk = *vkOf(gN64);
			vk.negotiation = *negotiation;
			vk.hasNegotiation = true;
			char buff[192];
			std::snprintf(buff, sizeof(buff),
				"environ SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE v%u getAppInfo:%d createDevice:%d destroyDevice:%d",
				negotiation->interface_version,
				negotiation->get_application_info != nullptr,
				negotiation->create_device != nullptr,
				negotiation->destroy_device != nullptr);
			diagEnvironBreadcrumb(buff);
			bool created = gN64->createVulkanContextForDiag();
			// Report acceptance of the interface itself; device
			// creation failure is in diagVkStatus/breadcrumb and
			// triggers the Angrylion fallback after load_game.
			(void)created;
			return true;
		}
		case RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE:
		{
			if(!gN64 || !data || !gN64->vkActive)
				return false;
			if(!gN64->vkReady)
				gN64->createVulkanContextForDiag();
			if(!gN64->vkReady)
			{
				diagEnvironBreadcrumb(
					"environ GET_HW_RENDER_INTERFACE failed: Vulkan context not ready");
				*(void**)data = nullptr;
				return false;
			}
			*(void**)data = &vkOf(gN64)->iface;
			diagEnvironBreadcrumb(
				"environ GET_HW_RENDER_INTERFACE returned Vulkan interface v5");
			return true;
		}
		case RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT:
		{
			// We implement negotiation v1 (create_device);
			// a v2 core still works through its v1 entry point.
			auto *support = (retro_hw_render_context_negotiation_interface*)data;
			if(!support)
				return false;
			support->interface_version =
				support->interface_type
					== RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN
					&& gN64 && gN64->appliedRendererMode == 1 ? 1 : 0;
			return true;
		}
		case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER:
		{
			if(data)
				*(unsigned*)data = gN64 && gN64->appliedRendererMode == 1
					? unsigned(RETRO_HW_CONTEXT_VULKAN)
					: unsigned(RETRO_HW_CONTEXT_NONE);
			return true;
		}
		case RETRO_ENVIRONMENT_GET_VARIABLE:
		{
			if(!data || !gN64)
				return false;
			auto *var = (retro_variable*)data;
			// explicit options: defaults in this core are not all
			// safe to omit (pak type, alt-map), so pin the set the
			// spike is validated with
			struct Opt { std::string_view key; const char *value; };
			// v-diag depth A/B (see diagDepthMode): defaults are
			// fragment depth write on / N64 depth compare off.
			const char *fragDepthWrite =
				gN64->diagDepthMode == 2 ? "False" : "True";
			const char *n64DepthCompare =
				gN64->diagDepthMode == 1 ? "True" : "False";
			// x-diag preset (see diagGlidePreset), extended in
			// y-diag: preset 1 (no FB emulation) restored most
			// geometry on device, so presets 4-7 isolate which
			// sub-option is responsible while keeping FB
			// emulation itself on. Note the valid values are
			// Async/Sync/Off and Software/FromMem/Off; x-diag
			// passed "False" for both copies, which is not a
			// valid value, so preset 1 may in effect have
			// isolated FBEmulation alone (copies inert or
			// defaulted under FB off). y-diag uses "Off".
			// z-diag: preset 4 confirmed on device (color copy
			// Off restores geometry; Async and Sync both break
			// it), so it is the default and presets 2/3/8-13
			// layer their axis on top of it. Only presets 0
			// (RA defaults) and 6 keep Async, 5 keeps Sync, as
			// broken controls.
			const int preset = gN64->diagGlidePreset;
			const char *screen43 =
				preset == 3 || preset == 11 ? "320x240" : "640x480";
			const char *screen169 =
				preset == 3 || preset == 11 ? "320x180" : "640x360";
			const char *fbEmu = preset == 1 ? "False" : "True";
			const char *copyColorTo =
				preset == 5 ? "Sync" :
				preset == 0 || preset == 6 ? "Async" : "Off";
			const char *copyDepthTo =
				preset == 1 || preset == 6 || preset == 7 ? "Off" : "Software";
			const char *copyAuxTo = preset == 9 ? "True" : "False";
			const char *copyColorFrom = preset == 8 ? "True" : "False";
			const char *backgroundMode =
				preset == 13 ? "Stripped" : "OnePiece";
			const char *correctTexrect =
				preset == 12 ? "Auto" : "Off";
			const char *nativeResTexrects =
				preset == 12 ? "Optimized" : "Disabled";
			const char *shaderStorage =
				preset == 2 || preset == 10 ? "False" : "True";
			const char *texCache =
				preset == 2 || preset == 10 ? "False" : "True";
			const Opt opts[]
			{
				{"mupen64plus-rdp-plugin", rendererPluginValue(gN64->appliedRendererMode)}, // af-diag: Angrylion default / paraLLEl diag; GLideN64 cut
				{"mupen64plus-rsp-plugin", rspPluginValue(gN64->appliedRspMode)},
				{"mupen64plus-cpucore", cpuCoreValue(gN64->appliedCpuMode)},
				{"mupen64plus-43screensize", screen43},
				{"mupen64plus-169screensize", screen169},
				{"mupen64plus-aspect", "4:3"},
				{"mupen64plus-ThreadedRenderer", "False"},
				// t-diag: was False. With duping off the core never
				// sends NULL for a no-new-frame VI (retro_run only
				// calls video_cb(NULL) when EnableFrameDuping), and
				// s-diag device report confirmed dupe(NULL)=0 while
				// ~half the presented frames were near-black.
				// True is the Switch/RetroArch smoothing setting;
				// blank VIs then arrive as NULL and the previous
				// frame is held instead of a cleared black FBO.
				{"mupen64plus-FrameDuping", "True"},
				{"mupen64plus-alt-map", "True"},
				{"mupen64plus-pak1", "memory"},
				{"mupen64plus-pak2", "memory"},
				{"mupen64plus-pak3", "none"},
				{"mupen64plus-pak4", "none"},
				// j-diag: pin EVERY GLideN64 option to the
				// RetroArch core-option default (the tested
				// Android configuration). Before this, unpinned
				// options fell back to core globals = 0, an
				// untested combination (FBEmulation off,
				// CopyColor/Depth off, LOD off, texture cache
				// off, shader storage off, overscan off...)
				// and GLideN64 crashed right after the first
				// frames on device while Angrylion ran.
				// Deviations from defaults kept: dynarec,
				// alt-map, pak2=memory, 640x480, threaded
				// renderer off (= default), frame duping off.
				{"mupen64plus-EnableNativeResFactor", "0"},
				{"mupen64plus-BilinearMode", "standard"},
				{"mupen64plus-HybridFilter", "True"},
				{"mupen64plus-DitheringPattern", "False"},
				{"mupen64plus-DitheringQuantization", "False"},
				{"mupen64plus-RDRAMImageDitheringMode", "False"},
				{"mupen64plus-MultiSampling", "0"},
				{"mupen64plus-FXAA", "0"},
				{"mupen64plus-EnableLODEmulation", "True"},
				{"mupen64plus-EnableFBEmulation", fbEmu},
				{"mupen64plus-EnableCopyAuxToRDRAM", copyAuxTo},
				{"mupen64plus-EnableCopyColorToRDRAM", copyColorTo},
				{"mupen64plus-EnableCopyColorFromRDRAM", copyColorFrom},
				{"mupen64plus-EnableCopyDepthToRDRAM", copyDepthTo},
				{"mupen64plus-BackgroundMode", backgroundMode},
				{"mupen64plus-EnableHWLighting", "False"},
				{"mupen64plus-CorrectTexrectCoords", correctTexrect},
				{"mupen64plus-EnableInaccurateTextureCoordinates", "False"},
				{"mupen64plus-EnableTexCoordBounds", "False"},
				{"mupen64plus-EnableNativeResTexrects", nativeResTexrects},
				{"mupen64plus-EnableLegacyBlending", "False"},
				{"mupen64plus-EnableFragmentDepthWrite", fragDepthWrite},
				{"mupen64plus-EnableN64DepthCompare", n64DepthCompare},
				{"mupen64plus-EnableShadersStorage", shaderStorage},
				{"mupen64plus-EnableTextureCache", texCache},
				{"mupen64plus-EnableOverscan", "Enabled"},
				{"mupen64plus-OverscanTop", "0"},
				{"mupen64plus-OverscanLeft", "0"},
				{"mupen64plus-OverscanRight", "0"},
				{"mupen64plus-OverscanBottom", "0"},
				{"mupen64plus-MaxHiResTxVramLimit", "0"},
				{"mupen64plus-MaxTxCacheSize", "8000"},
				{"mupen64plus-txFilterMode", "None"},
				{"mupen64plus-txEnhancementMode", "None"},
				{"mupen64plus-txFilterIgnoreBG", "True"},
				{"mupen64plus-txHiresEnable", "False"},
				{"mupen64plus-txCacheCompression", "True"},
				{"mupen64plus-txHiresFullAlphaChannel", "False"},
				{"mupen64plus-EnableEnhancedTextureStorage", "False"},
				{"mupen64plus-EnableHiResAltCRC", "False"},
				{"mupen64plus-EnableEnhancedHighResStorage", "False"},
				{"mupen64plus-GLideN64IniBehaviour", "late"},
				{"mupen64plus-Framerate", "Original"},
				{"mupen64plus-virefresh", "Auto"},
				{"mupen64plus-ForceDisableExtraMem", extraMemValue(gN64->disableExtraMem)},
				{"mupen64plus-IgnoreTLBExceptions", "False"},
				{"mupen64plus-CountPerOp", "0"},
				{"mupen64plus-CountPerOpDenomPot", "0"},
				// p-diag: analog stick was dead on device because
				// astick-sensitivity was unpinned: the core global
				// stays 0 and GetKeys scales the stick radius by
				// sensitivity/100, i.e. always 0. Deadzone 0 here
				// (touch element and physical pad already apply
				// their own deadzones in the frontend).
				{"mupen64plus-astick-deadzone", "0"},
				{"mupen64plus-astick-sensitivity", "100"},
				// remaining unpinned options pinned to core-option
				// defaults for the same reason (globals = 0 is an
				// untested combination; cbutton ids 0 would all
				// alias JOYPAD_B)
				{"mupen64plus-r-cbutton", "C1"},
				{"mupen64plus-l-cbutton", "C2"},
				{"mupen64plus-d-cbutton", "C3"},
				{"mupen64plus-u-cbutton", "C4"},
				{"mupen64plus-angrylion-vioverlay", viOverlayValue(gN64->viOverlayMode)},
				{"mupen64plus-angrylion-sync", "Low"},
				{"mupen64plus-angrylion-multithread", threadValue(gN64->threadMode)},
				{"mupen64plus-angrylion-overscan", "disabled"},
				// af-diag: pin paraLLEl-RDP to native resolution
				// for the entry check (core defaults, made
				// explicit for reports).
				// al-diag: synchronous RDP made the CPU wait for
				// RDP completion inside core.run (ak coreRun avg
				// 12.92ms sd 11.21, interval over20ms 669/2059).
				// Async is the new default; synchronous (ak)
				// stays selectable for titles that read the
				// framebuffer back mid-frame.
				{"mupen64plus-parallel-rdp-synchronous", gN64->vkRdpSyncMode == 1 ? "True" : "False"},
				{"mupen64plus-parallel-rdp-upscaling", vkEffectiveUpscaleValue(gN64->vkUpscaleMode, gN64->vkSsaaMode)},
				{"mupen64plus-parallel-rdp-super-sampled-read-back", "False"},
				{"mupen64plus-parallel-rdp-downscaling", gN64->vkSsaaMode == 1 && isProPackage() ? "1/2" : "disable"},
				{"mupen64plus-parallel-rdp-overscan", "0"},
				// bc-diag: VI filters individually. Unpinned,
				// the core enabled all five; pin each to its
				// bit in vkViFilterMask (all on by default).
				{"mupen64plus-parallel-rdp-divot-filter", (gN64->vkViFilterMask & 4) ? "True" : "False"},
				{"mupen64plus-parallel-rdp-gamma-dither", (gN64->vkViFilterMask & 8) ? "True" : "False"},
				{"mupen64plus-parallel-rdp-vi-aa", (gN64->vkViFilterMask & 1) ? "True" : "False"},
				{"mupen64plus-parallel-rdp-vi-bilinear", (gN64->vkViFilterMask & 2) ? "True" : "False"},
				{"mupen64plus-parallel-rdp-dither-filter", (gN64->vkViFilterMask & 16) ? "True" : "False"},
			};
			for(auto &opt : opts)
			{
				if(var->key && opt.key == var->key)
				{
					var->value = opt.value;
					// ac-diag: breadcrumb only the plugin
					// selection values applied during load
					// (the ab crash was decided by the rsp
					// value); the full option set would
					// flood the diag log.
					if(opt.key == "mupen64plus-rdp-plugin"
						|| opt.key == "mupen64plus-rsp-plugin"
						|| opt.key == "mupen64plus-angrylion-vioverlay"
						|| opt.key == "mupen64plus-angrylion-multithread"
						|| opt.key == "mupen64plus-ForceDisableExtraMem"
					|| opt.key == "mupen64plus-parallel-rdp-synchronous"
					|| opt.key == "mupen64plus-parallel-rdp-upscaling"
					|| opt.key == "mupen64plus-parallel-rdp-downscaling"
					|| opt.key == "mupen64plus-parallel-rdp-vi-aa")
					{
						char buff[128];
						std::snprintf(buff, sizeof(buff),
							"environ GET_VARIABLE %.*s=%s",
							int(opt.key.size()), opt.key.data(),
							opt.value);
						diagEnvironBreadcrumb(buff);
					}
					return true;
				}
			}
			var->value = nullptr;
			return false;
		}
		case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
			if(data)
				*(bool*)data = false;
			return true;
		case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
		{
			auto *av = (retro_system_av_info*)data;
			if(gN64 && av->timing.fps > 1.)
			{
				gN64->fps = av->timing.fps;
				gN64->onFrameRateChanged();
			}
			return true;
		}
		case RETRO_ENVIRONMENT_SET_GEOMETRY:
		{
			auto *geo = (retro_game_geometry*)data;
			N64System::log.info("SET_GEOMETRY base:{}x{} max:{}x{} aspect:{}",
				geo->base_width, geo->base_height, geo->max_width,
				geo->max_height, geo->aspect_ratio);
			return true;
		}
		case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS:
			if(data)
				*(bool*)data = true;
			return true;
		case RETRO_ENVIRONMENT_GET_MESSAGE_INTERFACE_VERSION:
			if(data)
				*(unsigned*)data = 1;
			return true;
		case RETRO_ENVIRONMENT_SET_MESSAGE:
		case RETRO_ENVIRONMENT_SET_MESSAGE_EXT:
		case RETRO_ENVIRONMENT_SET_CORE_OPTIONS:
		case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_INTL:
		case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2:
		case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2_INTL:
		case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY:
		case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_UPDATE_DISPLAY_CALLBACK:
		case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
		case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
		case RETRO_ENVIRONMENT_SET_MEMORY_MAPS:
		case RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL:
		case RETRO_ENVIRONMENT_SET_MINIMUM_AUDIO_LATENCY:
		case RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK:
			return true; // accept-and-ignore, core proceeds with defaults
		default:
			return false;
	}
}

bool envCallback(unsigned cmd, void *data)
{
	DiagAzCb azCb{gN64, 0};
	return envCallbackInner(cmd, data);
}

void videoCallback(const void *data, unsigned width, unsigned height, size_t pitch)
{
	DiagAzCb azCb{gN64, 1};
	if(!gN64)
		return;
	if(!data)
	{
		gN64->diagDupeFrames++;
		return; // duplicated frame, previous frame is held
	}
	if(data == RETRO_HW_FRAME_BUFFER_VALID)
	{
		gN64->hwFrameValid = true;
		gN64->hwFrameSize = {(int)width, (int)height};
		gN64->framePresented = true;
		return;
	}
	gN64->presentFrame(data, width, height, pitch);
}

void audioSampleCallback(int16_t left, int16_t right)
{
	DiagAzCb azCb{gN64, 2};
	if(gN64)
	{
		gN64->audioBuff.push_back(left);
		gN64->audioBuff.push_back(right);
	}
}

size_t audioBatchCallback(const int16_t *data, size_t frames)
{
	DiagAzCb azCb{gN64, 2};
	if(gN64 && data && frames)
		gN64->audioBuff.insert(gN64->audioBuff.end(), data, data + frames * 2);
	return frames;
}

void inputPollCallback()
{
	DiagAzCb azCb{gN64, 3};
}

int16_t inputStateCallback(unsigned port, unsigned device, unsigned index, unsigned id)
{
	DiagAzCb azCb{gN64, 3};
	if(!gN64 || port >= 2)
		return 0;
	if(device == RETRO_DEVICE_ANALOG)
	{
		// left stick = N64 analog stick; right stick is read by the
		// core as C buttons, but we map C buttons digitally
		// (alt-map), so report the right stick as centered
		if(index != RETRO_DEVICE_INDEX_ANALOG_LEFT || id > 1)
			return 0;
		float touch = gN64->touchAnalog[port][id];
		float phys = gN64->physAnalog[port][id];
		constexpr float deadzone = .10f;
		if(std::abs(phys) < deadzone)
			phys = 0.f;
		else
			phys = (phys - std::copysign(deadzone, phys)) / (1.f - deadzone);
		float v = std::abs(touch) >= std::abs(phys) ? touch : phys;
		v = std::clamp(v, -1.f, 1.f);
		return int16_t(v * 32767.f);
	}
	if(device != RETRO_DEVICE_JOYPAD)
		return 0;
	// N64Key code (1..14) -> retro joypad id, matching the core's
	// alt-map=True descriptor table
	static constexpr int keyToRetro[] =
	{
		RETRO_DEVICE_ID_JOYPAD_UP, RETRO_DEVICE_ID_JOYPAD_RIGHT,
		RETRO_DEVICE_ID_JOYPAD_DOWN, RETRO_DEVICE_ID_JOYPAD_LEFT,
		RETRO_DEVICE_ID_JOYPAD_START,
		RETRO_DEVICE_ID_JOYPAD_B, // N64 A
		RETRO_DEVICE_ID_JOYPAD_Y, // N64 B
		RETRO_DEVICE_ID_JOYPAD_SELECT, // N64 L
		RETRO_DEVICE_ID_JOYPAD_R2, // N64 R
		RETRO_DEVICE_ID_JOYPAD_L2, // N64 Z
		RETRO_DEVICE_ID_JOYPAD_X, // C-Up
		RETRO_DEVICE_ID_JOYPAD_R, // C-Right
		RETRO_DEVICE_ID_JOYPAD_A, // C-Down
		RETRO_DEVICE_ID_JOYPAD_L, // C-Left
	};
	uint32_t bits = gN64->padBits[port];
	if(gN64->frameRateMultiplier > 1.)
		bits |= gN64->latchedBits[port];
	if(id == RETRO_DEVICE_ID_JOYPAD_MASK)
	{
		uint32_t mask{};
		for(int i = 0; i < 14; i++)
			if(bits & (1u << i))
				mask |= 1u << keyToRetro[i];
		return (int16_t)mask;
	}
	for(int i = 0; i < 14; i++)
		if(keyToRetro[i] == (int)id)
			return (bits & (1u << i)) ? 1 : 0;
	return 0;
}

template <class T>
bool resolveSym(void *handle, T &fn, const char *name)
{
	fn = reinterpret_cast<T>(dlsym(handle, name));
	if(!fn)
		N64System::log.error("missing core symbol:{}", name);
	return fn != nullptr;
}

// Save/restore the GL state imagine relies on between draws.
// RendererCommands re-establishes most state per draw (fresh cache),
// but viewport is only set when the drawable changes, and depth /
// stencil / cull / masks / clear color are assumed untouched.
// Restoring the pre-retro_run state wholesale is the safe option.
struct GlStateSave
{
	// i-diag: save/restore the full state imagine's RendererCommands
	// cache assumes is untouched between its draws. The earlier
	// partial save (viewport/program/VAO/tex0/...) left texture
	// bindings on units >0, sampler bindings, depth/stencil/blend
	// details and pixel-store state at whatever GLideN64 set, so
	// imagine's next draw could run with state its cache did not
	// expect. Restoring everything below makes the core's GL work
	// invisible to imagine.
	// u-diag: the t screenshot (sky/letter correct, Peach geometry
	// mostly missing with a few huge polygons) points at vertex /
	// transform state rather than the final blit. The previous
	// snapshot did not save default-VAO attrib enables/pointers,
	// generic attrib values, clear depth/stencil, draw/read buffer
	// selection, several buffer bindings, indexed UBO bindings, or
	// the sRGB/debug caps imagine toggles. GLideN64's UnbufferedDrawer
	// caches attrib enables and client-array pointer addresses, and
	// glsm caches other state, so any of those leaking across the
	// imagine/core boundary can make cache-hit calls skip the real
	// GL call that would have repaired the state.
	static constexpr GLenum capFramebufferSrgb{0x8DB9};
	static constexpr GLenum capDebugOutput{0x92E0};
	static constexpr GLenum capDebugOutputSynchronous{0x8242};
	// v-diag: state the u snapshot still did not cover. Imagine
	// and GLideN64 share one context; anything either side sets
	// that the other side's cache assumes untouched can desync
	// in the same way the earlier leaks did.
	static constexpr GLenum capRasterizerDiscard{0x8C89}; // ES 3.0
	static constexpr GLenum capSampleMask{0x8E51}; // ES 3.1
	static constexpr GLenum capSampleShading{0x8C36}; // ES 3.2
	static int glMinorVersion()
	{
		static int minor{-1};
		if(minor < 0)
		{
			GLint major{}, min{};
			glGetIntegerv(GL_MAJOR_VERSION, &major);
			glGetIntegerv(GL_MINOR_VERSION, &min);
			minor = major > 3 ? 2 : int(min);
		}
		return minor;
	}
	static bool isCapSupported(GLenum cap)
	{
		if(cap == capSampleMask)
			return glMinorVersion() >= 1;
		if(cap == capSampleShading)
			return glMinorVersion() >= 2;
		if(cap != capFramebufferSrgb && cap != capDebugOutput
			&& cap != capDebugOutputSynchronous)
			return true;
		static int supportedMask{-1};
		if(supportedMask < 0)
		{
			supportedMask = 0;
			GLint major{}, minor{};
			glGetIntegerv(GL_MAJOR_VERSION, &major);
			glGetIntegerv(GL_MINOR_VERSION, &minor);
			bool es32 = major > 3 || (major == 3 && minor >= 2);
			if(es32)
				supportedMask = 0b111;
			else
			{
				GLint count{};
				glGetIntegerv(GL_NUM_EXTENSIONS, &count);
				for(GLint i = 0; i < count; i++)
				{
					auto *name = (const char*)glGetStringi(GL_EXTENSIONS, GLuint(i));
					if(!name)
						continue;
					if(!std::strcmp(name, "GL_EXT_sRGB_write_control"))
						supportedMask |= 0b001;
					else if(!std::strcmp(name, "GL_KHR_debug"))
						supportedMask |= 0b110;
				}
			}
		}
		if(cap == capFramebufferSrgb)
			return supportedMask & 0b001;
		if(cap == capDebugOutput)
			return supportedMask & 0b010;
		return supportedMask & 0b100;
	}

	GLint viewport[4]{};
	GLint scissor[4]{};
	GLfloat clearColor[4]{};
	GLfloat clearDepth{1.f};
	GLint clearStencil{};
	GLfloat blendColor[4]{};
	GLfloat depthRange[2]{};
	GLfloat lineWidth{};
	GLfloat polygonOffset[2]{};
	GLfloat sampleCoverageValue{1.f};
	GLboolean sampleCoverageInvert{};
	static constexpr int capCount{16};
	GLboolean caps[capCount]{};
	bool capSupported[capCount]{};
	static constexpr GLenum capList[capCount]{
		GL_BLEND, GL_SCISSOR_TEST, GL_DEPTH_TEST, GL_STENCIL_TEST,
		GL_CULL_FACE, GL_DITHER, GL_POLYGON_OFFSET_FILL,
		GL_SAMPLE_ALPHA_TO_COVERAGE, GL_SAMPLE_COVERAGE,
		GL_PRIMITIVE_RESTART_FIXED_INDEX,
		capFramebufferSrgb, capDebugOutput, capDebugOutputSynchronous,
		capRasterizerDiscard, capSampleMask, capSampleShading};
	GLint blendSrc{}, blendDst{}, blendSrcA{}, blendDstA{}, blendEq{}, blendEqA{};
	GLboolean colorMask[4]{};
	GLboolean depthMask{};
	GLint depthFunc{}, stencilFunc{}, stencilRef{}, stencilValueMask{};
	GLint stencilFail{}, stencilDepthFail{}, stencilDepthPass{};
	GLint stencilBackFunc{}, stencilBackRef{}, stencilBackValueMask{};
	GLint stencilBackFail{}, stencilBackDepthFail{}, stencilBackDepthPass{};
	GLint stencilWriteMask{}, stencilBackWriteMask{};
	GLint cullMode{}, frontFace{};
	GLint activeTexture{};
	GLint program{};
	GLint vao{};
	GLint arrayBuffer{}, elementBuffer{}, uniformBuffer{};
	GLint unpackBuffer{}, packBuffer{};
	GLint copyReadBuffer{}, copyWriteBuffer{}, transformFeedbackBuffer{};
	GLint drawFbo{}, readFbo{}, renderbuffer{};
	static constexpr int maxDrawBuffers{8};
	GLint drawBufferCount{};
	GLenum drawBuffers[maxDrawBuffers]{};
	GLint readBuffer{};
	static constexpr int maxUniformBindings{16};
	GLint uniformBindingCount{};
	GLint uniformBindingBuffer[maxUniformBindings]{};
	GLint64 uniformBindingStart[maxUniformBindings]{};
	GLint64 uniformBindingSize[maxUniformBindings]{};
	GLint pixelStore[10]{};
	static constexpr GLenum pixelStoreList[10]{
		GL_PACK_ALIGNMENT, GL_UNPACK_ALIGNMENT, GL_PACK_ROW_LENGTH,
		GL_UNPACK_ROW_LENGTH, GL_PACK_SKIP_PIXELS, GL_UNPACK_SKIP_PIXELS,
		GL_PACK_SKIP_ROWS, GL_UNPACK_SKIP_ROWS,
		GL_UNPACK_IMAGE_HEIGHT, GL_UNPACK_SKIP_IMAGES};
	static constexpr int maxTexUnits{32};
	GLint texUnits{};
	GLint texBinding[maxTexUnits]{};
	// t-diag: GLideN64 also binds cube/3D/array (multisample omitted:
	// MultiSampling is pinned 0 and the target needs ES 3.1)
	// textures; saving only TEXTURE_2D bindings let those leak
	// between imagine and the core (and vice versa), so a sampler
	// could read a texture bound by the other side.
	GLint texBindingMs[maxTexUnits]{};
	GLint texBindingCube[maxTexUnits]{};
	GLint texBinding3D[maxTexUnits]{};
	GLint texBindingArray[maxTexUnits]{};
	GLint samplerBinding[maxTexUnits]{};
	// Default-VAO vertex attrib state. Imagine normally uses its
	// own VAOs, but it sets generic attrib 2 (color), which is
	// GLideN64's triangle texcoord index; UnbufferedDrawer relies
	// on default-VAO client-array pointers and caches addresses.
	static constexpr int maxAttribs{16};
	GLint attribCount{};
	GLint defaultElementBuffer{};
	GLint attribEnabled[maxAttribs]{};
	GLint attribSize[maxAttribs]{};
	GLint attribType[maxAttribs]{};
	GLint attribNormalized[maxAttribs]{};
	GLint attribInteger[maxAttribs]{};
	GLint attribStride[maxAttribs]{};
	GLint attribDivisor[maxAttribs]{};
	GLint attribBuffer[maxAttribs]{};
	const void *attribPointer[maxAttribs]{};
	GLfloat genericAttrib[maxAttribs][4]{};
	// v-diag extra state (see capRasterizerDiscard comment)
	GLint sampleMaskValue[2]{};
	GLint sampleMaskWords{};
	GLfloat minSampleShading{};
	// w-diag: GL_GENERATE_MIPMAP_HINT (0x8192) does not exist in
	// GLES; querying/hinting it is INVALID_ENUM. Only the
	// derivative hint is valid ES 3.0 state.
	GLint hints[1]{};
	static constexpr GLenum hintList[1]{0x8B8B};
	// w-diag: first GL error seen inside save()/restore(), with
	// the group that produced it. v-diag reports showed
	// errStage:snapshot glErr:501 with no location; a failed
	// query leaves the saved value garbage, so the restore then
	// writes wrong state back into the core.
	static inline std::string lastErrorInfo;
	static void checkErr(const char *where)
	{
		if(auto err = glGetError(); err != GL_NO_ERROR
			&& lastErrorInfo.empty())
			lastErrorInfo = std::format("{} glErr:{:X}", where,
				unsigned(err));
	}
	// ab-diag: TEXTURE_BUFFER_BINDING (0x8C2C) / glBindBuffer
	// (TEXTURE_BUFFER 0x8C2A) and indexed blend state
	// (glBlendFuncSeparatei & friends, glGetIntegeri_v of
	// GL_BLEND_SRC_RGB etc.) are NOT GLES core at any version;
	// they need GL_EXT_texture_buffer / GL_EXT_draw_buffers_
	// indexed (or OES variants). Querying them unconditionally
	// was the save:indexed glErr:500 (INVALID_ENUM) in every
	// z/aa report. Gate both on the extension actually being
	// present; neither imagine nor GLideN64 uses them, and
	// this whole path is dormant since ab-diag cut GLideN64.
	static bool hasGlExtension(const char *name)
	{
		static std::string extList;
		if(extList.empty())
		{
			GLint count{};
			glGetIntegerv(GL_NUM_EXTENSIONS, &count);
			for(GLint i = 0; i < count; i++)
				if(auto *ext = (const char*)glGetStringi(
						GL_EXTENSIONS, GLuint(i)))
				{
					extList += ' ';
					extList += ext;
				}
			extList += ' ';
		}
		return extList.contains(std::format(" {} ", name));
	}
	static bool textureBufferSupported()
	{
		return hasGlExtension("GL_EXT_texture_buffer")
			|| hasGlExtension("GL_OES_texture_buffer");
	}
	static bool drawBuffersIndexedSupported()
	{
		return hasGlExtension("GL_EXT_draw_buffers_indexed")
			|| hasGlExtension("GL_OES_draw_buffers_indexed");
	}
	bool textureBufferValid{};
	bool indexedBlendValid{};
	GLint programPipeline{}, transformFeedback{};
	GLint drawIndirectBuffer{}, dispatchIndirectBuffer{};
	GLint shaderStorageBuffer{}, atomicCounterBuffer{}, textureBuffer{};
	GLint texBindingMsArr[maxTexUnits]{};
	static constexpr int maxIndexedBuffers{16};
	GLint ssboCount{}, atomicCount{};
	GLint ssboBuffer[maxIndexedBuffers]{};
	GLint64 ssboStart[maxIndexedBuffers]{};
	GLint64 ssboSize[maxIndexedBuffers]{};
	GLint atomicBuffer[maxIndexedBuffers]{};
	GLint64 atomicStart[maxIndexedBuffers]{};
	GLint64 atomicSize[maxIndexedBuffers]{};
	static constexpr int maxImageUnits{8};
	GLint imageCount{};
	GLint imageName[maxImageUnits]{};
	GLint imageLevel[maxImageUnits]{};
	GLint imageLayered[maxImageUnits]{};
	GLint imageLayer[maxImageUnits]{};
	GLint imageAccess[maxImageUnits]{};
	GLint imageFormat[maxImageUnits]{};
	// indexed blend/mask (ES 3.2), per draw buffer
	GLboolean blendEnabledI[maxDrawBuffers]{};
	GLint blendSrcI[maxDrawBuffers]{}, blendDstI[maxDrawBuffers]{};
	GLint blendSrcAI[maxDrawBuffers]{}, blendDstAI[maxDrawBuffers]{};
	GLint blendEqI[maxDrawBuffers]{}, blendEqAI[maxDrawBuffers]{};
	GLboolean colorMaskI[maxDrawBuffers][4]{};

	// ES 3.1/3.2 entry points resolved at runtime so the binary
	// still loads on ES 3.0-only devices/contexts.
	using BindImageTextureFn = void (*)(GLuint, GLuint, GLint,
		GLboolean, GLint, GLenum, GLenum);
	using EnableiFn = void (*)(GLenum, GLuint);
	using BlendFuncSeparateiFn = void (*)(GLuint, GLenum, GLenum,
		GLenum, GLenum);
	using BlendEquationSeparateiFn = void (*)(GLuint, GLenum, GLenum);
	using ColorMaskiFn = void (*)(GLuint, GLboolean, GLboolean,
		GLboolean, GLboolean);
	using GetBooleaniVFn = void (*)(GLenum, GLuint, GLboolean*);
	using IsEnablediFn = GLboolean (*)(GLenum, GLuint);
	using BindPipelineFn = void (*)(GLuint);
	using SampleMaskiFn = void (*)(GLuint, GLuint);
	using MinSampleShadingFn = void (*)(GLfloat);
	template <class T> static T glProc(const char *name)
	{
		return reinterpret_cast<T>(eglGetProcAddress(name));
	}

	void save()
	{
		lastErrorInfo.clear();
		(void)glGetError(); // drain pre-existing error; not ours
		glGetIntegerv(GL_VIEWPORT, viewport);
		glGetIntegerv(GL_SCISSOR_BOX, scissor);
		glGetFloatv(GL_COLOR_CLEAR_VALUE, clearColor);
		glGetFloatv(GL_DEPTH_CLEAR_VALUE, &clearDepth);
		glGetIntegerv(GL_STENCIL_CLEAR_VALUE, &clearStencil);
		glGetFloatv(GL_BLEND_COLOR, blendColor);
		glGetFloatv(GL_DEPTH_RANGE, depthRange);
		glGetFloatv(GL_LINE_WIDTH, &lineWidth);
		glGetFloatv(GL_POLYGON_OFFSET_FACTOR, &polygonOffset[0]);
		glGetFloatv(GL_POLYGON_OFFSET_UNITS, &polygonOffset[1]);
		glGetFloatv(GL_SAMPLE_COVERAGE_VALUE, &sampleCoverageValue);
		glGetBooleanv(GL_SAMPLE_COVERAGE_INVERT, &sampleCoverageInvert);
		for(int i = 0; i < capCount; i++)
		{
			capSupported[i] = isCapSupported(capList[i]);
			caps[i] = capSupported[i] ? glIsEnabled(capList[i]) : GL_FALSE;
		}
		glGetIntegerv(GL_BLEND_SRC_RGB, &blendSrc);
		glGetIntegerv(GL_BLEND_DST_RGB, &blendDst);
		glGetIntegerv(GL_BLEND_SRC_ALPHA, &blendSrcA);
		glGetIntegerv(GL_BLEND_DST_ALPHA, &blendDstA);
		glGetIntegerv(GL_BLEND_EQUATION_RGB, &blendEq);
		glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &blendEqA);
		glGetBooleanv(GL_COLOR_WRITEMASK, colorMask);
		glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
		glGetIntegerv(GL_DEPTH_FUNC, &depthFunc);
		glGetIntegerv(GL_STENCIL_FUNC, &stencilFunc);
		glGetIntegerv(GL_STENCIL_REF, &stencilRef);
		glGetIntegerv(GL_STENCIL_VALUE_MASK, &stencilValueMask);
		glGetIntegerv(GL_STENCIL_FAIL, &stencilFail);
		glGetIntegerv(GL_STENCIL_PASS_DEPTH_FAIL, &stencilDepthFail);
		glGetIntegerv(GL_STENCIL_PASS_DEPTH_PASS, &stencilDepthPass);
		glGetIntegerv(GL_STENCIL_BACK_FUNC, &stencilBackFunc);
		glGetIntegerv(GL_STENCIL_BACK_REF, &stencilBackRef);
		glGetIntegerv(GL_STENCIL_BACK_VALUE_MASK, &stencilBackValueMask);
		glGetIntegerv(GL_STENCIL_BACK_FAIL, &stencilBackFail);
		glGetIntegerv(GL_STENCIL_BACK_PASS_DEPTH_FAIL, &stencilBackDepthFail);
		glGetIntegerv(GL_STENCIL_BACK_PASS_DEPTH_PASS, &stencilBackDepthPass);
		glGetIntegerv(GL_STENCIL_WRITEMASK, &stencilWriteMask);
		glGetIntegerv(GL_STENCIL_BACK_WRITEMASK, &stencilBackWriteMask);
		glGetIntegerv(GL_CULL_FACE_MODE, &cullMode);
		glGetIntegerv(GL_FRONT_FACE, &frontFace);
		glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTexture);
		glGetIntegerv(GL_CURRENT_PROGRAM, &program);
		glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
		glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &arrayBuffer);
		glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &elementBuffer);
		glGetIntegerv(GL_UNIFORM_BUFFER_BINDING, &uniformBuffer);
		glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpackBuffer);
		glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &packBuffer);
		glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &copyReadBuffer);
		glGetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &copyWriteBuffer);
		glGetIntegerv(GL_TRANSFORM_FEEDBACK_BUFFER_BINDING, &transformFeedbackBuffer);
		glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawFbo);
		glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readFbo);
		glGetIntegerv(GL_RENDERBUFFER_BINDING, &renderbuffer);
		glGetIntegerv(GL_MAX_DRAW_BUFFERS, &drawBufferCount);
		drawBufferCount = std::clamp(drawBufferCount, 0, maxDrawBuffers);
		for(int i = 0; i < drawBufferCount; i++)
		{
			GLint value{};
			glGetIntegerv(GLenum(GL_DRAW_BUFFER0 + i), &value);
			drawBuffers[i] = GLenum(value);
		}
		glGetIntegerv(GL_READ_BUFFER, &readBuffer);
		glGetIntegerv(GL_MAX_UNIFORM_BUFFER_BINDINGS, &uniformBindingCount);
		uniformBindingCount = std::clamp(uniformBindingCount, 0, maxUniformBindings);
		for(int i = 0; i < uniformBindingCount; i++)
		{
			glGetIntegeri_v(GL_UNIFORM_BUFFER_BINDING, GLuint(i),
				&uniformBindingBuffer[i]);
			glGetInteger64i_v(GL_UNIFORM_BUFFER_START, GLuint(i),
				&uniformBindingStart[i]);
			glGetInteger64i_v(GL_UNIFORM_BUFFER_SIZE, GLuint(i),
				&uniformBindingSize[i]);
		}
		for(int i = 0; i < 10; i++)
			glGetIntegerv(pixelStoreList[i], &pixelStore[i]);
		glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &texUnits);
		texUnits = std::clamp(texUnits, 0, maxTexUnits);
		for(int i = 0; i < texUnits; i++)
		{
			glActiveTexture(GL_TEXTURE0 + i);
			glGetIntegerv(GL_TEXTURE_BINDING_2D, &texBinding[i]);
			glGetIntegerv(GL_TEXTURE_BINDING_CUBE_MAP, &texBindingCube[i]);
			glGetIntegerv(GL_TEXTURE_BINDING_3D, &texBinding3D[i]);
			glGetIntegerv(GL_TEXTURE_BINDING_2D_ARRAY, &texBindingArray[i]);
			glGetIntegerv(GL_SAMPLER_BINDING, &samplerBinding[i]);
		}
		// v-diag extra state
		if(glMinorVersion() >= 1)
		{
			// w-diag: MAX_SAMPLE_MASK_WORDS is 1 on Mali-G57;
			// querying word 1 is INVALID_VALUE (501) -- the
			// snapshot error in every v-diag report.
			glGetIntegerv(0x8E59, &sampleMaskWords);
			sampleMaskWords = std::clamp(sampleMaskWords, 0, 2);
			for(int i = 0; i < sampleMaskWords; i++)
				glGetIntegeri_v(0x8E52, GLuint(i),
					&sampleMaskValue[i]);
		}
		checkErr("save:extra1");
		if(glMinorVersion() >= 2)
			glGetFloatv(0x8C37, &minSampleShading);
		glGetIntegerv(hintList[0], &hints[0]);
		if(glMinorVersion() >= 1)
			glGetIntegerv(0x825A, &programPipeline);
		glGetIntegerv(0x8E25, &transformFeedback);
		if(glMinorVersion() >= 1)
			glGetIntegerv(0x8F43, &drawIndirectBuffer);
		checkErr("save:extra2");
		if(glMinorVersion() >= 1)
		{
			glGetIntegerv(0x90EF, &dispatchIndirectBuffer); // DISPATCH_INDIRECT_BUFFER_BINDING
			glGetIntegerv(0x90D3, &shaderStorageBuffer);
			glGetIntegerv(0x92C1, &atomicCounterBuffer);
			textureBufferValid = textureBufferSupported();
			if(textureBufferValid)
				glGetIntegerv(0x8C2C, &textureBuffer);
			glGetIntegerv(0x90DD, &ssboCount);
			ssboCount = std::clamp(ssboCount, 0, maxIndexedBuffers);
			for(int i = 0; i < ssboCount; i++)
			{
				glGetIntegeri_v(0x90D3, GLuint(i), &ssboBuffer[i]);
				glGetInteger64i_v(0x90D4, GLuint(i), &ssboStart[i]);
				glGetInteger64i_v(0x90D5, GLuint(i), &ssboSize[i]);
			}
			glGetIntegerv(0x92DC, &atomicCount);
			atomicCount = std::clamp(atomicCount, 0, maxIndexedBuffers);
			for(int i = 0; i < atomicCount; i++)
			{
				glGetIntegeri_v(0x92C1, GLuint(i), &atomicBuffer[i]);
				glGetInteger64i_v(0x92C2, GLuint(i), &atomicStart[i]);
				glGetInteger64i_v(0x92C3, GLuint(i), &atomicSize[i]);
			}
			glGetIntegerv(0x8F38, &imageCount);
			imageCount = std::clamp(imageCount, 0, maxImageUnits);
			for(int i = 0; i < imageCount; i++)
			{
				glGetIntegeri_v(0x8F3A, GLuint(i), &imageName[i]);
				glGetIntegeri_v(0x8F3B, GLuint(i), &imageLevel[i]);
				glGetIntegeri_v(0x8F3C, GLuint(i), &imageLayered[i]);
				glGetIntegeri_v(0x8F3D, GLuint(i), &imageLayer[i]);
				glGetIntegeri_v(0x8F3E, GLuint(i), &imageAccess[i]);
				glGetIntegeri_v(0x8F3F, GLuint(i), &imageFormat[i]);
			}
			for(int i = 0; i < texUnits; i++)
			{
				glActiveTexture(GL_TEXTURE0 + i);
				// 0x9104 = TEXTURE_BINDING_2D_MULTISAMPLE,
				// restored via target 0x9100 below
				glGetIntegerv(0x9104, &texBindingMsArr[i]);
			}
			glActiveTexture(GLenum(activeTexture));
			checkErr("save:indexedBuffers");
		}
		indexedBlendValid = drawBuffersIndexedSupported();
		if(indexedBlendValid)
		{
			auto getBooleani = glProc<GetBooleaniVFn>("glGetBooleani_v");
			if(!getBooleani)
				getBooleani = glProc<GetBooleaniVFn>("glGetBooleani_vEXT");
			auto isEnabledi = glProc<IsEnablediFn>("glIsEnabledi");
			for(int i = 0; i < drawBufferCount; i++)
			{
				blendEnabledI[i] = isEnabledi
					? isEnabledi(GL_BLEND, GLuint(i)) : GL_FALSE;
				glGetIntegeri_v(GL_BLEND_SRC_RGB, GLuint(i), &blendSrcI[i]);
				glGetIntegeri_v(GL_BLEND_DST_RGB, GLuint(i), &blendDstI[i]);
				glGetIntegeri_v(GL_BLEND_SRC_ALPHA, GLuint(i), &blendSrcAI[i]);
				glGetIntegeri_v(GL_BLEND_DST_ALPHA, GLuint(i), &blendDstAI[i]);
				glGetIntegeri_v(GL_BLEND_EQUATION_RGB, GLuint(i), &blendEqI[i]);
				glGetIntegeri_v(GL_BLEND_EQUATION_ALPHA, GLuint(i), &blendEqAI[i]);
				if(getBooleani)
					getBooleani(GL_COLOR_WRITEMASK, GLuint(i), colorMaskI[i]);
			}
			checkErr("save:indexedBlend");
		}
		// Default-VAO attrib state is separate from whichever VAO
		// is currently bound; query it explicitly, then put the
		// original VAO/active texture back so save() is neutral.
		checkErr("save:indexed");
		glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &attribCount);
		attribCount = std::clamp(attribCount, 0, maxAttribs);
		glBindVertexArray(0);
		glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &defaultElementBuffer);
		for(int i = 0; i < attribCount; i++)
		{
			glGetVertexAttribiv(GLuint(i), GL_VERTEX_ATTRIB_ARRAY_ENABLED,
				&attribEnabled[i]);
			glGetVertexAttribiv(GLuint(i), GL_VERTEX_ATTRIB_ARRAY_SIZE,
				&attribSize[i]);
			glGetVertexAttribiv(GLuint(i), GL_VERTEX_ATTRIB_ARRAY_TYPE,
				&attribType[i]);
			glGetVertexAttribiv(GLuint(i), GL_VERTEX_ATTRIB_ARRAY_NORMALIZED,
				&attribNormalized[i]);
			glGetVertexAttribiv(GLuint(i), GL_VERTEX_ATTRIB_ARRAY_INTEGER,
				&attribInteger[i]);
			glGetVertexAttribiv(GLuint(i), GL_VERTEX_ATTRIB_ARRAY_STRIDE,
				&attribStride[i]);
			glGetVertexAttribiv(GLuint(i), GL_VERTEX_ATTRIB_ARRAY_DIVISOR,
				&attribDivisor[i]);
			glGetVertexAttribiv(GLuint(i), GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING,
				&attribBuffer[i]);
			glGetVertexAttribPointerv(GLuint(i),
				GL_VERTEX_ATTRIB_ARRAY_POINTER,
				const_cast<void**>(&attribPointer[i]));
			glGetVertexAttribfv(GLuint(i), GL_CURRENT_VERTEX_ATTRIB,
				genericAttrib[i]);
		}
		glBindVertexArray(GLuint(vao));
		glActiveTexture(GLenum(activeTexture));
		checkErr("save:attribs");
	}

	void restore() const
	{
		lastErrorInfo.clear();
		(void)glGetError(); // drain pre-existing error; not ours
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(drawFbo));
		glBindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(readFbo));
		glBindRenderbuffer(GL_RENDERBUFFER, GLuint(renderbuffer));
		// v-diag: only restore buffer selection when it is valid
		// for the target. COLOR_ATTACHMENT0 on the default
		// framebuffer (or BACK on an FBO) is GL_INVALID_OPERATION
		// and leaves an error pending for whoever checks next --
		// a candidate source of the glErr 502/506 in reports.
		auto validForTarget = [](GLenum buf, GLint fbo)
		{
			if(fbo)
				return buf == GL_NONE
					|| (buf >= GL_COLOR_ATTACHMENT0
						&& buf < GL_COLOR_ATTACHMENT0 + 8);
			return buf == GL_NONE || buf == GL_BACK
				|| buf == GL_FRONT;
		};
		if(drawBufferCount > 0
			&& validForTarget(drawBuffers[0], drawFbo))
			glDrawBuffers(drawFbo ? drawBufferCount : 1, drawBuffers);
		if(validForTarget(GLenum(readBuffer), readFbo))
			glReadBuffer(GLenum(readBuffer));
		glUseProgram(GLuint(program));
		// Restore default-VAO attribs first. This is the state
		// GLideN64's UnbufferedDrawer and imagine's generic color
		// attrib share; the bound VAO's own attrib state is object
		// state and is not touched here.
		glBindVertexArray(0);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, GLuint(defaultElementBuffer));
		for(int i = 0; i < attribCount; i++)
		{
			glBindBuffer(GL_ARRAY_BUFFER, GLuint(attribBuffer[i]));
			int attribSizeClamped = std::clamp(attribSize[i], 1, 4);
			int stride = std::max(attribStride[i], 0);
			// ab-diag hardening: a failed query leaves type 0,
			// and re-enabling an attrib with an invalid type or
			// a null client-array pointer (no buffer bound)
			// makes the next draw read through a stale/null
			// address in the driver. Only restore/enable
			// attribs whose type is valid for the pointer kind
			// and that have a buffer or a non-null pointer.
			bool intType = attribType[i] == GL_BYTE
				|| attribType[i] == GL_UNSIGNED_BYTE
				|| attribType[i] == GL_SHORT
				|| attribType[i] == GL_UNSIGNED_SHORT
				|| attribType[i] == GL_INT
				|| attribType[i] == GL_UNSIGNED_INT;
			bool floatType = intType || attribType[i] == GL_FLOAT
				|| attribType[i] == GL_HALF_FLOAT;
			bool usable = (attribInteger[i] ? intType : floatType)
				&& (attribBuffer[i] || attribPointer[i]);
			if(usable)
			{
				if(attribInteger[i])
					glVertexAttribIPointer(GLuint(i), attribSizeClamped,
						GLenum(attribType[i]), stride, attribPointer[i]);
				else
					glVertexAttribPointer(GLuint(i), attribSizeClamped,
						GLenum(attribType[i]), GLboolean(attribNormalized[i]),
						stride, attribPointer[i]);
			}
			glVertexAttribDivisor(GLuint(i), GLuint(std::max(attribDivisor[i], 0)));
			if(attribEnabled[i] && usable)
				glEnableVertexAttribArray(GLuint(i));
			else
				glDisableVertexAttribArray(GLuint(i));
			glVertexAttrib4f(GLuint(i), genericAttrib[i][0],
				genericAttrib[i][1], genericAttrib[i][2], genericAttrib[i][3]);
		}
		checkErr("restore:attribs");
		glBindVertexArray(GLuint(vao));
		glBindBuffer(GL_ARRAY_BUFFER, GLuint(arrayBuffer));
		// element buffer binding is VAO state; only touch it when
		// no VAO is bound so imagine's VAO is not mutated
		if(!vao)
			glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, GLuint(elementBuffer));
		for(int i = 0; i < uniformBindingCount; i++)
		{
			if(uniformBindingBuffer[i] && uniformBindingSize[i] > 0)
				glBindBufferRange(GL_UNIFORM_BUFFER, GLuint(i),
					GLuint(uniformBindingBuffer[i]),
					GLintptr(uniformBindingStart[i]),
					GLsizeiptr(uniformBindingSize[i]));
			else
				glBindBufferBase(GL_UNIFORM_BUFFER, GLuint(i),
					GLuint(uniformBindingBuffer[i]));
		}
		glBindBuffer(GL_UNIFORM_BUFFER, GLuint(uniformBuffer));
		glBindBuffer(GL_PIXEL_UNPACK_BUFFER, GLuint(unpackBuffer));
		glBindBuffer(GL_PIXEL_PACK_BUFFER, GLuint(packBuffer));
		glBindBuffer(GL_COPY_READ_BUFFER, GLuint(copyReadBuffer));
		glBindBuffer(GL_COPY_WRITE_BUFFER, GLuint(copyWriteBuffer));
		glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER,
			GLuint(transformFeedbackBuffer));
		for(int i = 0; i < texUnits; i++)
		{
			glActiveTexture(GL_TEXTURE0 + i);
			glBindTexture(GL_TEXTURE_2D, GLuint(texBinding[i]));
			glBindTexture(GL_TEXTURE_CUBE_MAP, GLuint(texBindingCube[i]));
			glBindTexture(GL_TEXTURE_3D, GLuint(texBinding3D[i]));
			glBindTexture(GL_TEXTURE_2D_ARRAY, GLuint(texBindingArray[i]));
			glBindSampler(i, GLuint(samplerBinding[i]));
		}
		glActiveTexture(activeTexture >= GL_TEXTURE0
			&& activeTexture < GL_TEXTURE0 + 64
				? GLenum(activeTexture) : GL_TEXTURE0);
		glViewport(viewport[0], viewport[1],
			std::max(viewport[2], 0), std::max(viewport[3], 0));
		glScissor(scissor[0], scissor[1],
			std::max(scissor[2], 0), std::max(scissor[3], 0));
		glClearColor(clearColor[0], clearColor[1], clearColor[2], clearColor[3]);
		glClearDepthf(clearDepth);
		glClearStencil(clearStencil);
		glBlendColor(blendColor[0], blendColor[1], blendColor[2], blendColor[3]);
		glDepthRangef(depthRange[0], depthRange[1]);
		glLineWidth(lineWidth > 0.f ? lineWidth : 1.f);
		glPolygonOffset(polygonOffset[0], polygonOffset[1]);
		glSampleCoverage(sampleCoverageValue, sampleCoverageInvert);
		for(int i = 0; i < capCount; i++)
		{
			if(!capSupported[i])
				continue;
			if(caps[i])
				glEnable(capList[i]);
			else
				glDisable(capList[i]);
		}
		glBlendFuncSeparate(GLenum(blendSrc), GLenum(blendDst),
			GLenum(blendSrcA), GLenum(blendDstA));
		glBlendEquationSeparate(GLenum(blendEq), GLenum(blendEqA));
		glColorMask(colorMask[0], colorMask[1], colorMask[2], colorMask[3]);
		glDepthMask(depthMask);
		glDepthFunc(GLenum(depthFunc));
		glStencilFuncSeparate(GL_FRONT, GLenum(stencilFunc), stencilRef,
			GLuint(stencilValueMask));
		glStencilFuncSeparate(GL_BACK, GLenum(stencilBackFunc), stencilBackRef,
			GLuint(stencilBackValueMask));
		glStencilOpSeparate(GL_FRONT, GLenum(stencilFail),
			GLenum(stencilDepthFail), GLenum(stencilDepthPass));
		glStencilOpSeparate(GL_BACK, GLenum(stencilBackFail),
			GLenum(stencilBackDepthFail), GLenum(stencilBackDepthPass));
		glStencilMaskSeparate(GL_FRONT, GLuint(stencilWriteMask));
		glStencilMaskSeparate(GL_BACK, GLuint(stencilBackWriteMask));
		glCullFace(GLenum(cullMode));
		glFrontFace(GLenum(frontFace));
		for(int i = 0; i < 10; i++)
			glPixelStorei(pixelStoreList[i], pixelStore[i]);
		// v-diag extra state
		if(hints[0] == GL_DONT_CARE || hints[0] == GL_FASTEST
			|| hints[0] == GL_NICEST)
			glHint(hintList[0], GLenum(hints[0]));
		if(glMinorVersion() >= 1)
			if(auto bindPipeline = glProc<BindPipelineFn>(
					"glBindProgramPipeline"))
				bindPipeline(GLuint(programPipeline));
		glBindTransformFeedback(0x8E22, GLuint(transformFeedback));
		if(glMinorVersion() >= 1)
			glBindBuffer(0x8F3F, GLuint(drawIndirectBuffer));
		if(glMinorVersion() >= 1)
		{
			if(auto sampleMaski = glProc<SampleMaskiFn>(
					"glSampleMaski"))
				for(int i = 0; i < sampleMaskWords; i++)
					sampleMaski(GLuint(i),
						GLuint(sampleMaskValue[i]));
			glBindBuffer(0x90EE, GLuint(dispatchIndirectBuffer));
			if(textureBufferValid)
				glBindBuffer(0x8C2A, GLuint(textureBuffer));
			for(int i = 0; i < ssboCount; i++)
			{
				if(ssboBuffer[i] && ssboSize[i] > 0)
					glBindBufferRange(0x90D2, GLuint(i),
						GLuint(ssboBuffer[i]), GLintptr(ssboStart[i]),
						GLsizeiptr(ssboSize[i]));
				else
					glBindBufferBase(0x90D2, GLuint(i),
						GLuint(ssboBuffer[i]));
			}
			glBindBuffer(0x90D2, GLuint(shaderStorageBuffer));
			for(int i = 0; i < atomicCount; i++)
			{
				if(atomicBuffer[i] && atomicSize[i] > 0)
					glBindBufferRange(0x92C0, GLuint(i),
						GLuint(atomicBuffer[i]), GLintptr(atomicStart[i]),
						GLsizeiptr(atomicSize[i]));
				else
					glBindBufferBase(0x92C0, GLuint(i),
						GLuint(atomicBuffer[i]));
			}
			glBindBuffer(0x92C0, GLuint(atomicCounterBuffer));
			if(auto bindImage = glProc<BindImageTextureFn>(
					"glBindImageTexture"))
				for(int i = 0; i < imageCount; i++)
					bindImage(GLuint(i), GLuint(imageName[i]),
						imageLevel[i], GLboolean(imageLayered[i]),
						imageLayer[i],
						imageName[i] ? GLenum(imageAccess[i])
							: GLenum(0x88BA), // GL_READ_ONLY
						imageName[i] ? GLenum(imageFormat[i])
							: GLenum(GL_RGBA8));
			for(int i = 0; i < texUnits; i++)
			{
				glActiveTexture(GL_TEXTURE0 + i);
				glBindTexture(0x9100, GLuint(texBindingMsArr[i]));
			}
			glActiveTexture(GLenum(activeTexture));
		}
		if(glMinorVersion() >= 2)
			if(auto minShading = glProc<MinSampleShadingFn>(
					"glMinSampleShading"))
				minShading(minSampleShading);
		if(indexedBlendValid)
		{
			auto enablei = glProc<EnableiFn>("glEnablei");
			if(!enablei)
				enablei = glProc<EnableiFn>("glEnableiEXT");
			auto disablei = glProc<EnableiFn>("glDisablei");
			if(!disablei)
				disablei = glProc<EnableiFn>("glDisableiEXT");
			auto blendFuncI = glProc<BlendFuncSeparateiFn>(
				"glBlendFuncSeparatei");
			if(!blendFuncI)
				blendFuncI = glProc<BlendFuncSeparateiFn>(
					"glBlendFuncSeparateiEXT");
			auto blendEqIFn = glProc<BlendEquationSeparateiFn>(
				"glBlendEquationSeparatei");
			if(!blendEqIFn)
				blendEqIFn = glProc<BlendEquationSeparateiFn>(
					"glBlendEquationSeparateiEXT");
			auto colorMaskI_ = glProc<ColorMaskiFn>("glColorMaski");
			if(!colorMaskI_)
				colorMaskI_ = glProc<ColorMaskiFn>("glColorMaskiEXT");
			for(int i = 0; i < drawBufferCount; i++)
			{
				if(enablei && disablei)
					(blendEnabledI[i] ? enablei : disablei)(
						GL_BLEND, GLuint(i));
				if(blendFuncI)
					blendFuncI(GLuint(i), GLenum(blendSrcI[i]),
						GLenum(blendDstI[i]), GLenum(blendSrcAI[i]),
						GLenum(blendDstAI[i]));
				if(blendEqIFn)
					blendEqIFn(GLuint(i), GLenum(blendEqI[i]),
						GLenum(blendEqAI[i]));
				if(colorMaskI_)
					colorMaskI_(GLuint(i), colorMaskI[i][0],
						colorMaskI[i][1], colorMaskI[i][2],
						colorMaskI[i][3]);
			}
		}
		checkErr("restore:end");
	}
};

// n-diag: two-way GL state isolation between imagine and the core.
//
// m-diag proved the core FBO itself is black (red strip) while
// frames and audio run. The likely cause is glsm cache desync:
// GLideN64 goes through libretro-common's glsm state cache, which
// skips real GL calls when its cached value already matches
// (rglBindTexture, rglViewport, rglEnable/Disable, ...), and
// glsm_state_bind() at retro_run entry only re-applies part of
// that cache (it enables caps that are on but never disables caps
// that are off, and restores only the active texture unit).
// Between core frames imagine draws the presented frame and the
// overlay, and our GlStateSave restore additionally rebinds
// imagine's textures/samplers on ALL 32 units every frame. So the
// real GL state entering retro_run (blend on with imagine's blend
// func, cull/depth/scissor left enabled, texture units holding
// imagine textures or 0) no longer matches glsm's cache, the core
// skips the calls that would fix it, and its final blit can be
// blended away (N64 frame alpha is often 0), culled, clipped, or
// sample the wrong texture -- a black FBO with running audio.
//
// Fix: snapshot the GL state as the core left it at the end of
// each core entry (run/serialize/reset) and restore exactly that
// before the next entry, after saving imagine's state and before
// restoring it afterwards. Imagine's draws between frames then
// cannot leak into the core, and the core's state cannot leak
// into imagine. The first entry (context_reset) starts from a
// neutral state matching glsm's zeroed cache.
GlStateSave coreGlState;
bool coreGlStateValid{};

void resetNeutralGlState()
{
	// GL thread only; matches glsm_state_setup's zeroed cache
	for(auto cap : GlStateSave::capList)
		if(GlStateSave::isCapSupported(cap))
			glDisable(cap);
	glBlendFuncSeparate(GL_ONE, GL_ZERO, GL_ONE, GL_ZERO);
	glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
	glBlendColor(0.f, 0.f, 0.f, 0.f);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glDepthMask(GL_TRUE);
	glDepthFunc(GL_LESS);
	glDepthRangef(0.f, 1.f);
	glStencilMask(0xFF);
	glStencilFunc(GL_ALWAYS, 0, 0xFF);
	glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
	glCullFace(GL_BACK);
	glFrontFace(GL_CCW);
	glClearColor(0.f, 0.f, 0.f, 0.f);
	glClearDepthf(1.f);
	glClearStencil(0);
	glLineWidth(1.f);
	glPolygonOffset(0.f, 0.f);
	glSampleCoverage(1.f, GL_FALSE);
	glUseProgram(0);
	glBindVertexArray(0);
	for(int i = 0; i < GlStateSave::maxAttribs; i++)
	{
		glDisableVertexAttribArray(GLuint(i));
		glVertexAttrib4f(GLuint(i), 0.f, 0.f, 0.f, 1.f);
	}
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
	glBindBuffer(GL_UNIFORM_BUFFER, 0);
	glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	glBindBuffer(GL_COPY_READ_BUFFER, 0);
	glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
	glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, 0);
	glPixelStorei(GL_PACK_ALIGNMENT, 4);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glPixelStorei(GL_PACK_ROW_LENGTH, 0);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
	glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
	glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
	glPixelStorei(GL_PACK_SKIP_ROWS, 0);
	glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
	glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, 0);
	glPixelStorei(GL_UNPACK_SKIP_IMAGES, 0);
	GLint texUnits{};
	glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &texUnits);
	texUnits = std::min(texUnits, GlStateSave::maxTexUnits);
	for(int i = 0; i < texUnits; i++)
	{
		glActiveTexture(GL_TEXTURE0 + i);
		glBindTexture(GL_TEXTURE_2D, 0);
		glBindTexture(GL_TEXTURE_CUBE_MAP, 0);
		glBindTexture(GL_TEXTURE_3D, 0);
		glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
		glBindSampler(i, 0);
	}
	glActiveTexture(GL_TEXTURE0);
}

// Call on the GL thread after saving imagine's state (and after
// setupHwContextInGL when it just ran: context_reset leaves the
// core's initial state in place, which becomes the baseline).
// u-diag A/B: restoreCoreState=false skips only this restore; the
// snapshot is still refreshed after the core entry, and imagine's
// state is still restored afterwards.
// aa-diag: RetroArch-like core entry. glsm_state_bind() does not
// restore a full snapshot; it binds the HW framebuffer and
// re-applies part of its cache, and the core sets the rest as it
// draws. Our full snapshot/restore (mode 0) rebinds every texture
// unit, attrib pointer, buffer and cap every frame, which is the
// one frontend behaviour with no RetroArch counterpart left that
// could interact with GLideN64's color-copy pass (the pass whose
// enabling destroys geometry here, Async and Sync alike, while
// disabling it loses the Peach face/dialog -- plausibly drawn
// through that same framebuffer path). Modes 1/2 isolate it:
// combine with glide preset 0 (color copy Async) on device.
void enterCoreGlStateMinimal(unsigned hwFbo, int w, int h)
{
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(hwFbo));
	glBindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(hwFbo));
	const GLenum drawBuf = GL_COLOR_ATTACHMENT0;
	glDrawBuffers(1, &drawBuf);
	glReadBuffer(GL_COLOR_ATTACHMENT0);
	glDisable(GL_BLEND);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_CULL_FACE);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glDepthMask(GL_TRUE);
	glUseProgram(0);
	glBindVertexArray(0);
	glActiveTexture(GL_TEXTURE0);
	glViewport(0, 0, w, h);
	glScissor(0, 0, w, h);
	glPixelStorei(GL_PACK_ALIGNMENT, 4);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
}

void enterCoreGlState(bool justSetupContext, bool restoreCoreState,
	int isolationMode = 0, unsigned hwFbo = 0, int w = 640, int h = 480)
{
	if(justSetupContext)
	{
		coreGlState.save();
		coreGlStateValid = true;
	}
	else if(isolationMode == 1)
	{
		// neutral reset (matches glsm's zeroed cache) + hwFbo
		resetNeutralGlState();
		enterCoreGlStateMinimal(hwFbo, w, h);
	}
	else if(isolationMode == 2)
	{
		// minimal entry only; textures/attribs/buffers are
		// left exactly as imagine's last draw left them
		enterCoreGlStateMinimal(hwFbo, w, h);
	}
	else if(!restoreCoreState)
	{
		// A/B off: leave imagine's state in place for this entry
	}
	else if(coreGlStateValid)
		coreGlState.restore();
	else
		resetNeutralGlState();
}

// r-diag: snapshot the state exactly as the core left it, BEFORE
// any frontend GL work (FBO readback binds hwFbo and sets
// PACK_ALIGNMENT=1). q-diag snapshotted after the readback, so the
// next entry restored draw/read FBO = hwFbo and pack alignment 1
// while GLideN64's CachedBindFramebuffer and glsm's pixel-store
// cache still held the core's own values (internal framebuffer,
// alignment 4). Cache-hit binds/viewport/scissor/mask calls were
// then skipped against a different real state, so draws could land
// in the display FBO instead of the internal one (or with the wrong
// viewport/clip) -- game-dependent flicker and glitchy patches on
// device (Mario 64 flickering, Ocarina parts flickering), while
// the core options themselves match RetroArch defaults.
void snapshotCoreGlState()
{
	coreGlState.save();
	coreGlStateValid = true;
}

// Call on the GL thread after the core entry returns, before
// restoring imagine's saved state. Only for entries with no
// frontend GL work between the core return and this call.
void leaveCoreGlState(const GlStateSave &imagineState)
{
	snapshotCoreGlState();
	imagineState.restore();
}

// ---- ao-diag: direct GL interop present helpers ----
//
// GPU copy of the paraLLEl image into an AHB-backed exportable
// VkImage, imported as an EGLImage GL texture and presented
// through EmuVideo::setExternalImage (the GLideN64 HW path's
// API). No CPU readback/convert/upload. Every failure here
// latches directFailed and the caller falls back to the
// readback ring for the rest of the session, starting with
// the frame that hit the failure when it is still pending.

void vkDirectFallback(N64System *sys, VkFrontend &vk, std::string reason)
{
	if(vk.directFailed)
		return;
	vk.directFailed = true;
	sys->diagVkDirectActive = false;
	sys->diagVkDirectFallback = reason;
	N64System::log.warn("ao-diag direct present fallback to readback: {}", reason);
	diagBreadcrumb(sys, ("direct present fallback: " + reason).c_str());
}

void vkDestroyDirectSlots(N64System *sys, VkFrontend &vk)
{
	bool any{};
	for(auto &slot : vk.direct)
		any |= slot.image || slot.memory || slot.ahb || slot.eglImage
			|| slot.cmdPool || slot.fence || bool(slot.glTexture);
	if(!any)
	{
		vk.directReady = false;
		vk.directPresentedSlot = -1;
		return;
	}
	// Wait out in-flight copies before freeing their targets.
	if(vk.device && vk.waitForFences)
		for(auto &slot : vk.direct)
			if(slot.inFlight && slot.fence)
				vk.waitForFences(vk.device, 1, &slot.fence, VK_TRUE,
					5'000'000'000ull);
	// GL side first: dropping the imagine Texture posts the GL
	// delete to the renderer task; the runSync below is queued
	// after it, so the EGLImage is destroyed only once no GL
	// texture references it.
	bool hasGl{};
	for(auto &slot : vk.direct)
	{
		hasGl |= bool(slot.glTexture) || slot.eglImage;
		slot.glTexture = {};
	}
	if(hasGl && vk.eglDestroyImageFn && vk.eglDisplay)
	{
		using DestroyImageFn = EGLBoolean (*)(EGLDisplay, EGLImageKHR);
		auto destroyImage = reinterpret_cast<DestroyImageFn>(vk.eglDestroyImageFn);
		auto destroyAll = [&]()
		{
			for(auto &slot : vk.direct)
				if(slot.eglImage)
				{
					destroyImage(static_cast<EGLDisplay>(vk.eglDisplay),
						static_cast<EGLImageKHR>(slot.eglImage));
					slot.eglImage = nullptr;
				}
		};
		if(sys->rTask)
			sys->rTask->runSync(destroyAll);
		else
			destroyAll();
	}
	// AHardwareBuffer_release via libandroid (no link dep).
	using ReleaseFn = void (*)(void *);
	static ReleaseFn releaseAHB = []() -> ReleaseFn
	{
		if(auto *lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL))
			return reinterpret_cast<ReleaseFn>(dlsym(lib, "AHardwareBuffer_release"));
		return nullptr;
	}();
	for(auto &slot : vk.direct)
	{
		if(vk.device)
		{
			if(slot.image && vk.destroyImage)
				vk.destroyImage(vk.device, slot.image, nullptr);
			if(slot.memory && vk.freeMemory)
				vk.freeMemory(vk.device, slot.memory, nullptr);
			if(slot.fence && vk.destroyFence)
				vk.destroyFence(vk.device, slot.fence, nullptr);
			if(slot.cmdPool && vk.destroyCommandPool)
				vk.destroyCommandPool(vk.device, slot.cmdPool, nullptr);
		}
		if(slot.ahb && releaseAHB)
			releaseAHB(slot.ahb);
		slot.image = VK_NULL_HANDLE;
		slot.memory = VK_NULL_HANDLE;
		slot.ahb = nullptr;
		slot.eglImage = nullptr;
		slot.cmdPool = VK_NULL_HANDLE;
		slot.cmdBuffer = VK_NULL_HANDLE;
		slot.fence = VK_NULL_HANDLE;
		slot.layoutGeneral = false;
		slot.inFlight = false;
		slot.seq = 0;
	}
	vk.directReady = false;
	vk.directW = vk.directH = 0;
	vk.directHead = vk.directTail = vk.directInFlight = 0;
	vk.directSeq = 0;
	vk.directPresentedSlot = -1;
	sys->diagVkDirectActive = false;
}

// Creates the direct ring at w x h. Vulkan objects are made on
// the emu thread; EGLImage import + GL texture setup runs on
// the renderer (GL) thread via runSync. Returns false (with
// fallback latched) on any failure; slots are cleaned up.
bool vkSetupDirectSlots(N64System *sys, VkFrontend &vk, EmuVideo &video,
	int w, int h, VkFormat srcFormat)
{
	if(!vk.directExtEnabled || !vk.getMemoryAHB || !vk.createImage
		|| !vk.cmdBlitImage || !vk.cmdCopyImage)
	{
		vkDirectFallback(sys, vk,
			"AHB external-memory device extension not enabled "
			"(see direct probe)");
		return false;
	}
	// Format feature gate: blit (BGRA->RGBA) or copy (RGBA).
	if(vk.getFormatProperties)
	{
		VkFormatProperties srcProps{}, dstProps{};
		vk.getFormatProperties(vk.gpu, srcFormat, &srcProps);
		vk.getFormatProperties(vk.gpu, VK_FORMAT_R8G8B8A8_UNORM, &dstProps);
		bool blit = srcFormat != VK_FORMAT_R8G8B8A8_UNORM;
		auto needSrc = blit ? VK_FORMAT_FEATURE_BLIT_SRC_BIT
			: VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
		auto needDst = blit ? VK_FORMAT_FEATURE_BLIT_DST_BIT
			: VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
		if(!(srcProps.optimalTilingFeatures & needSrc)
			|| !(dstProps.optimalTilingFeatures & needDst)
			|| !(dstProps.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
		{
			vkDirectFallback(sys, vk, std::format(
				"format features missing src:{} optimal:{:#x} rgba8 optimal:{:#x}",
				int(srcFormat), unsigned(srcProps.optimalTilingFeatures),
				unsigned(dstProps.optimalTilingFeatures)));
			return false;
		}
	}
	sys->rTask = &video.renderer().task();
	// ap-diag: see vkDirectRingSlots. 2x frames get the
	// full 6-slot ring; only very large frames stay at 4.
	vk.directSlotCount = int64_t(w) * h <= int64_t(1280) * 960
		? VkFrontend::vkDirectRingSlots : 4;
	sys->diagVkDirectSlots = int(vk.directSlotCount);
	for(uint32_t slotIdx = 0; slotIdx < vk.directSlotCount; slotIdx++)
	{
		auto &slot = vk.direct[slotIdx];
		VkCommandPoolCreateInfo poolInfo{};
		poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		poolInfo.queueFamilyIndex = vk.queueFamily;
		VkCommandBufferAllocateInfo cmdAllocInfo{};
		cmdAllocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		cmdAllocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cmdAllocInfo.commandBufferCount = 1;
		bool cmdOk = vk.createCommandPool(vk.device, &poolInfo, nullptr,
			&slot.cmdPool) == VK_SUCCESS;
		if(cmdOk)
		{
			cmdAllocInfo.commandPool = slot.cmdPool;
			cmdOk = vk.allocateCommandBuffers(vk.device, &cmdAllocInfo,
				&slot.cmdBuffer) == VK_SUCCESS;
		}
		if(!cmdOk)
		{
			vkDirectFallback(sys, vk, "direct command pool/buffer creation failed");
			vkDestroyDirectSlots(sys, vk);
			return false;
		}
		VkFenceCreateInfo fenceInfo{};
		fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
		fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
		if(vk.createFence(vk.device, &fenceInfo, nullptr, &slot.fence) != VK_SUCCESS)
		{
			vkDirectFallback(sys, vk, "direct fence creation failed");
			vkDestroyDirectSlots(sys, vk);
			return false;
		}
		VkExternalMemoryImageCreateInfo extInfo{};
		extInfo.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
		extInfo.handleTypes =
			VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
		VkImageCreateInfo imageInfo{};
		imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		imageInfo.pNext = &extInfo;
		imageInfo.imageType = VK_IMAGE_TYPE_2D;
		imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
		imageInfo.extent = {uint32_t(w), uint32_t(h), 1};
		imageInfo.mipLevels = 1;
		imageInfo.arrayLayers = 1;
		imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
		imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
		imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT
			| VK_IMAGE_USAGE_SAMPLED_BIT;
		imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		auto result = vk.createImage(vk.device, &imageInfo, nullptr, &slot.image);
		if(result != VK_SUCCESS || !slot.image)
		{
			vkDirectFallback(sys, vk, std::format(
				"exportable vkCreateImage {}x{} failed VkResult:{}", w, h, int(result)));
			vkDestroyDirectSlots(sys, vk);
			return false;
		}
		VkMemoryRequirements requirements{};
		vk.getImageMemoryRequirements(vk.device, slot.image, &requirements);
		VkPhysicalDeviceMemoryProperties memProps{};
		vk.getMemoryProperties(vk.gpu, &memProps);
		uint32_t memoryType = UINT32_MAX;
		for(int pass = 0; pass < 2 && memoryType == UINT32_MAX; pass++)
			for(uint32_t i = 0; i < memProps.memoryTypeCount; i++)
				if((requirements.memoryTypeBits & (1u << i))
					&& (pass == 1
						|| (memProps.memoryTypes[i].propertyFlags
							& VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)))
				{
					memoryType = i;
					break;
				}
		if(memoryType == UINT32_MAX)
		{
			vkDirectFallback(sys, vk, "no memory type for exportable image");
			vkDestroyDirectSlots(sys, vk);
			return false;
		}
		VkExportMemoryAllocateInfo exportInfo{};
		exportInfo.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
		exportInfo.handleTypes =
			VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
		VkMemoryDedicatedAllocateInfo dedicatedInfo{};
		dedicatedInfo.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
		dedicatedInfo.image = slot.image;
		exportInfo.pNext = &dedicatedInfo;
		VkMemoryAllocateInfo allocInfo{};
		allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		allocInfo.pNext = &exportInfo;
		allocInfo.allocationSize = requirements.size;
		allocInfo.memoryTypeIndex = memoryType;
		result = vk.allocateMemory(vk.device, &allocInfo, nullptr, &slot.memory);
		if(result != VK_SUCCESS || !slot.memory
			|| vk.bindImageMemory(vk.device, slot.image, slot.memory, 0)
				!= VK_SUCCESS)
		{
			vkDirectFallback(sys, vk, std::format(
				"exportable memory allocate/bind failed VkResult:{}", int(result)));
			vkDestroyDirectSlots(sys, vk);
			return false;
		}
		VkMemoryGetAndroidHardwareBufferInfoANDROID ahbInfo{};
		ahbInfo.sType =
			VK_STRUCTURE_TYPE_MEMORY_GET_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
		ahbInfo.memory = slot.memory;
		struct AHardwareBuffer *ahb{};
		result = vk.getMemoryAHB(vk.device, &ahbInfo, &ahb);
		if(result != VK_SUCCESS || !ahb)
		{
			vkDirectFallback(sys, vk, std::format(
				"vkGetMemoryAndroidHardwareBufferANDROID failed VkResult:{}",
				int(result)));
			vkDestroyDirectSlots(sys, vk);
			return false;
		}
		slot.ahb = ahb;
		// Bare imagine Texture carrier; the GL name is created
		// and backed by the EGLImage on the GL thread below.
		slot.glTexture = DirectGlTexture{video.renderer().task()};
	}
	// EGL probe + import on the GL thread.
	std::string glError;
	sys->rTask->runSync([&]()
	{
		auto display = eglGetCurrentDisplay();
		if(display == EGL_NO_DISPLAY)
		{
			glError = "eglGetCurrentDisplay returned EGL_NO_DISPLAY";
			return;
		}
		vk.eglDisplay = display;
		auto hasExt = [](const char *list, const char *name)
		{
			if(!list)
				return false;
			std::string_view view{list};
			std::string_view needle{name};
			for(size_t pos = 0; (pos = view.find(needle, pos))
					!= std::string_view::npos; pos += needle.size())
			{
				bool leftOk = pos == 0 || view[pos - 1] == ' ';
				size_t end = pos + needle.size();
				bool rightOk = end == view.size() || view[end] == ' ';
				if(leftOk && rightOk)
					return true;
			}
			return false;
		};
		const char *eglExts = eglQueryString(display, EGL_EXTENSIONS);
		bool eglNativeBuffer = hasExt(eglExts, "EGL_ANDROID_image_native_buffer");
		bool eglImageBase = hasExt(eglExts, "EGL_KHR_image_base")
			|| hasExt(eglExts, "EGL_KHR_image");
		bool eglDmaBuf = hasExt(eglExts, "EGL_EXT_image_dma_buf_import");
		bool glEglImage{};
		GLint extCount{};
		glGetIntegerv(GL_NUM_EXTENSIONS, &extCount);
		for(GLint i = 0; i < extCount && !glEglImage; i++)
			if(auto *name = glGetStringi(GL_EXTENSIONS, GLuint(i)))
				glEglImage = std::string_view{(const char*)name}
					== "GL_OES_EGL_image";
		sys->diagVkDirectProbe += std::format(
			" eglNativeBuffer:{} eglImageBase:{} eglDmaBufImport:{} glOesEglImage:{}",
			eglNativeBuffer, eglImageBase, eglDmaBuf, glEglImage);
		if(!eglNativeBuffer || !eglImageBase || !glEglImage)
		{
			glError = "EGL/GL image import extensions missing (see direct probe)";
			return;
		}
		using CreateImageFn = EGLImageKHR (*)(EGLDisplay, EGLContext,
			EGLenum, EGLClientBuffer, const EGLint *);
		using DestroyImageFn = EGLBoolean (*)(EGLDisplay, EGLImageKHR);
		using NativeClientBufferFn = EGLClientBuffer (*)(const void *);
		using TargetTextureFn = void (*)(GLenum, void *);
		auto createImage = reinterpret_cast<CreateImageFn>(
			eglGetProcAddress("eglCreateImageKHR"));
		auto destroyImage = reinterpret_cast<DestroyImageFn>(
			eglGetProcAddress("eglDestroyImageKHR"));
		auto nativeClientBuffer = reinterpret_cast<NativeClientBufferFn>(
			eglGetProcAddress("eglGetNativeClientBufferANDROID"));
		auto targetTexture = reinterpret_cast<TargetTextureFn>(
			eglGetProcAddress("glEGLImageTargetTexture2DOES"));
		if(!createImage || !destroyImage || !nativeClientBuffer || !targetTexture)
		{
			glError = "eglCreateImageKHR/eglDestroyImageKHR/"
				"eglGetNativeClientBufferANDROID/glEGLImageTargetTexture2DOES "
				"unresolved";
			return;
		}
		vk.eglCreateImageFn = reinterpret_cast<void*>(createImage);
		vk.eglDestroyImageFn = reinterpret_cast<void*>(destroyImage);
		GLint prevBinding{};
		glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevBinding);
		while(glGetError() != GL_NO_ERROR)
			;
		for(uint32_t slotIdx = 0; slotIdx < vk.directSlotCount; slotIdx++)
		{
			auto &slot = vk.direct[slotIdx];
			EGLint attribs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
			auto eglImage = createImage(display, EGL_NO_CONTEXT,
				EGL_NATIVE_BUFFER_ANDROID, nativeClientBuffer(slot.ahb), attribs);
			if(eglImage == EGL_NO_IMAGE_KHR)
			{
				glError = std::format("eglCreateImageKHR failed eglError:{:#x}",
					unsigned(eglGetError()));
				break;
			}
			slot.eglImage = eglImage;
			GLuint texName{};
			glGenTextures(1, &texName);
			slot.glTexture.adoptName(texName, w, h);
			glBindTexture(GL_TEXTURE_2D, texName);
			targetTexture(GL_TEXTURE_2D, eglImage);
			// paraLLEl alpha is not meaningful; force opaque
			// like the readback convert does.
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_ONE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
			if(auto err = glGetError(); err != GL_NO_ERROR)
			{
				glError = std::format(
					"glEGLImageTargetTexture2DOES glError:{:#x}", unsigned(err));
				break;
			}
		}
		glBindTexture(GL_TEXTURE_2D, GLuint(prevBinding));
	});
	if(glError.size())
	{
		vkDirectFallback(sys, vk, glError);
		vkDestroyDirectSlots(sys, vk);
		return false;
	}
	vk.directReady = true;
	vk.directW = w;
	vk.directH = h;
	vk.directHead = vk.directTail = vk.directInFlight = 0;
	vk.directSeq = 0;
	vk.directPresentedSlot = -1;
	sys->diagVkDirectActive = true;
	N64System::log.info("ao-diag direct present ready {}x{} probe:{}",
		w, h, sys->diagVkDirectProbe);
	diagBreadcrumb(sys, std::format("direct present ready {}x{}", w, h).c_str());
	return true;
}

// Presents the newest landed in-flight direct slot.
// ap-diag: ao always presented the oldest slot and, under
// ring pressure, blocked on its fence even when a newer
// frame had already landed; stale ready frames in front
// of the newest one are dropped instead, so presentation
// delay stays bounded and a blocking wait only happens
// when nothing has landed at all. wait=false polls only.
bool vkDirectHarvest(N64System *sys, VkFrontend &vk, EmuVideo &video, bool wait)
{
	if(!vk.directInFlight)
		return false;
	auto newestReady = [&]() -> int
	{
		int found = -1;
		for(uint32_t i = 0; i < vk.directInFlight; i++)
		{
			uint32_t idx = (vk.directHead + i) % vk.directSlotCount;
			auto &candidate = vk.direct[idx];
			if(candidate.inFlight
				&& vk.getFenceStatus(vk.device, candidate.fence) == VK_SUCCESS)
				found = int(i);
		}
		return found;
	};
	int readyOffset = newestReady();
	if(readyOffset < 0)
	{
		if(!wait)
		{
			sys->diagVkDirectPollMisses++;
			return false;
		}
		auto &oldest = vk.direct[vk.directHead];
		if(!oldest.inFlight)
			return false;
		sys->diagVkDirectWaits++;
		auto waitStart = std::chrono::steady_clock::now();
		auto result = vk.waitForFences(vk.device, 1, &oldest.fence,
			VK_TRUE, 5'000'000'000ull);
		sys->diagVkDirectWaitMsTotal += std::chrono::duration<double,
			std::milli>(std::chrono::steady_clock::now() - waitStart).count();
		if(result != VK_SUCCESS)
		{
			vkDirectFallback(sys, vk, std::format(
				"direct fence wait failed/timeout VkResult:{}", int(result)));
			sys->hwFailed = true;
			oldest.inFlight = false;
			vk.directHead = (vk.directHead + 1) % vk.directSlotCount;
			vk.directInFlight--;
			return false;
		}
		// Newer copies may have landed during the wait;
		// present the newest of those, not the waited one.
		readyOffset = newestReady();
		if(readyOffset < 0)
			readyOffset = 0;
	}
	else
		sys->diagVkDirectPollHits++;
	// Drop ready stale frames ahead of the newest one.
	for(int i = 0; i < readyOffset; i++)
	{
		auto &stale = vk.direct[vk.directHead];
		stale.inFlight = false;
		vk.directHead = (vk.directHead + 1) % vk.directSlotCount;
		vk.directInFlight--;
		sys->diagVkDirectDropped++;
	}
	auto &slot = vk.direct[vk.directHead];
	slot.inFlight = false;
	vk.directPresentedSlot = int(vk.directHead);
	vk.directHead = (vk.directHead + 1) % vk.directSlotCount;
	vk.directInFlight--;
	sys->diagVkDirectPresented++;
	sys->diagPresentedFrames++;
	sys->diagVkPresentDelay = int(vk.directSeq - slot.seq);
	sys->frameSize = {vk.directW, vk.directH};
	// AHB/EGLImage texture rows are top-down like the pixmap
	// path, so default bounds (no V flip, unlike the GLideN64
	// FBO texture). Device check confirms orientation.
	Gfx::TextureSpan span = slot.glTexture;
	video.setFormat({{vk.directW, vk.directH}, PixelFmtRGBA8888}, sys->taskCtx);
	video.setExternalImage(span);
	video.startUnchangedFrame(sys->taskCtx);
	sys->framePresented = true;
	return true;
}

bool vkDirectDropOldestIfReady(N64System *sys, VkFrontend &vk)
{
	if(!vk.directInFlight)
		return false;
	auto &slot = vk.direct[vk.directHead];
	if(!slot.inFlight
		|| vk.getFenceStatus(vk.device, slot.fence) != VK_SUCCESS)
		return false;
	slot.inFlight = false;
	vk.directHead = (vk.directHead + 1) % vk.directSlotCount;
	vk.directInFlight--;
	sys->diagVkDirectDropped++;
	return true;
}

// Direct counterpart of the readback submit in
// captureVulkanFrame. Returns 2 when a direct frame was
// presented, 0 when no new picture is ready yet, and -1 when
// direct is unavailable and the caller must use readback for
// the still-pending frame.
int vkCaptureDirect(N64System *sys, VkFrontend &vk, EmuVideo &video,
	bool submitCurrent)
{
	const uint32_t targetDelay = sys->vkPacingMode == 1 ? 2 : 1;
	// aq-diag: ap dropped the oldest ready frame as soon as
	// in-flight exceeded targetDelay+1, which cut waits
	// (223->32) but dropped 463/1819 frames at 2x. Allow one
	// more in-flight frame before dropping: at most one extra
	// frame of presentation delay, fewer dropped frames.
	while(vk.directInFlight > targetDelay + 2
		&& vkDirectDropOldestIfReady(sys, vk))
		;
	// ap-diag: poll-harvest before recording this frame's
	// copy. The oldest copy has had a full core.run to land
	// by now; presenting it here frees its slot before the
	// tail/presented check below, instead of discovering
	// the ring full after the submit and blocking on a
	// fence. Direct harvest is cheap (no CPU convert), so
	// ak's submit-before-harvest ordering is not needed.
	bool harvested{};
	if(submitCurrent && vk.directInFlight > targetDelay)
		harvested = vkDirectHarvest(sys, vk, video, false);
	if(!submitCurrent)
		return vkDirectHarvest(sys, vk, video, false) ? 2 : 0;
	if(!vk.pendingImage)
	{
		vkFlushPendingWork(sys, vk);
		return vkDirectHarvest(sys, vk, video, false) ? 2 : 0;
	}
	int width = sys->hwFrameSize.x, height = sys->hwFrameSize.y;
	if(width <= 0 || height <= 0)
	{
		vkFlushPendingWork(sys, vk);
		return vkDirectHarvest(sys, vk, video, false) ? 2 : 0;
	}
	sys->diagVkLastWidth = width;
	sys->diagVkLastHeight = height;
	sys->diagVkLastFormat = int(vk.pendingFormat);
	bool bgra = vk.pendingFormat == VK_FORMAT_B8G8R8A8_UNORM
		|| vk.pendingFormat == VK_FORMAT_B8G8R8A8_SRGB;
	bool rgba = vk.pendingFormat == VK_FORMAT_R8G8B8A8_UNORM
		|| vk.pendingFormat == VK_FORMAT_R8G8B8A8_SRGB;
	if(!rgba && !bgra)
	{
		vkDirectFallback(sys, vk, std::format(
			"unsupported image format:{} ({}x{})", int(vk.pendingFormat),
			width, height));
		return -1; // pending frame still consumable by readback
	}
	int copyW = std::min(width, 2560);
	int copyH = std::min(height, 1920);
	if(!vk.directReady || vk.directW != copyW || vk.directH != copyH)
	{
		if(vk.directReady)
		{
			// Resolution change: clear the external image so
			// no draw can reference a slot being destroyed.
			video.setExternalImage({});
			vkDestroyDirectSlots(sys, vk);
		}
		if(!vkSetupDirectSlots(sys, vk, video, copyW, copyH, vk.pendingFormat))
			return -1;
	}
	if(vk.directInFlight >= vk.directSlotCount)
		harvested = vkDirectHarvest(sys, vk, video, true) || harvested;
	// Never rewrite the slot currently on screen: if the ring
	// wrapped back to it (poll misses), present the oldest
	// landed frame first to supersede it.
	if(int(vk.directTail) == vk.directPresentedSlot
		&& vk.directInFlight)
		harvested = vkDirectHarvest(sys, vk, video, true) || harvested;
	auto &slot = vk.direct[vk.directTail];
	if(slot.inFlight || int(vk.directTail) == vk.directPresentedSlot)
	{
		// Ring stuck; honour the sync contract and keep the
		// current picture. Next frame retries direct.
		sys->diagVkDirectDropped++;
		vkFlushPendingWork(sys, vk);
		return harvested ? 2 : 0;
	}
	// Core command buffers first, same contract as readback.
	bool hadCmdBuffers = vk.pendingCmdBuffers.size() != 0;
	if(hadCmdBuffers)
	{
		VkSubmitInfo submit{};
		submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submit.commandBufferCount = uint32_t(vk.pendingCmdBuffers.size());
		submit.pCommandBuffers = vk.pendingCmdBuffers.data();
		VkResult result;
		{
			std::lock_guard lock{vk.queueMutex};
			result = vk.queueSubmit(vk.queue, 1, &submit, VK_NULL_HANDLE);
		}
		vk.pendingCmdBuffers.clear();
		if(result != VK_SUCCESS)
		{
			vkDirectFallback(sys, vk, std::format(
				"set_command_buffers submit failed VkResult:{}", int(result)));
			vkFlushPendingWork(sys, vk);
			return harvested ? 2 : 0;
		}
	}
	vk.resetCommandPool(vk.device, slot.cmdPool, 0);
	VkCommandBufferBeginInfo beginInfo{};
	beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vk.beginCommandBuffer(slot.cmdBuffer, &beginInfo);
	bool ownershipTransfer = vk.pendingSrcQueueFamily != VK_QUEUE_FAMILY_IGNORED
		&& vk.pendingSrcQueueFamily != vk.queueFamily;
	auto barrier = [&](VkImage image, VkImageLayout oldLayout,
		VkImageLayout newLayout, uint32_t srcFamily, uint32_t dstFamily,
		VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
		VkPipelineStageFlags dstStage, VkAccessFlags dstAccess)
	{
		VkImageMemoryBarrier b{};
		b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		b.oldLayout = oldLayout;
		b.newLayout = newLayout;
		b.srcQueueFamilyIndex = srcFamily;
		b.dstQueueFamilyIndex = dstFamily;
		b.image = image;
		b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		b.subresourceRange.baseMipLevel = 0;
		b.subresourceRange.levelCount = 1;
		b.subresourceRange.baseArrayLayer = 0;
		b.subresourceRange.layerCount = 1;
		b.srcAccessMask = srcAccess;
		b.dstAccessMask = dstAccess;
		vk.cmdPipelineBarrier(slot.cmdBuffer, srcStage, dstStage, 0,
			0, nullptr, 0, nullptr, 1, &b);
	};
	barrier(vk.pendingImage, vk.pendingLayout,
		VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		ownershipTransfer ? vk.pendingSrcQueueFamily : VK_QUEUE_FAMILY_IGNORED,
		ownershipTransfer ? vk.queueFamily : VK_QUEUE_FAMILY_IGNORED,
		VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
	barrier(slot.image,
		slot.layoutGeneral ? VK_IMAGE_LAYOUT_GENERAL
			: VK_IMAGE_LAYOUT_UNDEFINED,
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
		VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
	if(bgra)
	{
		VkImageBlit region{};
		region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		region.srcSubresource.layerCount = 1;
		region.srcOffsets[1] = {copyW, copyH, 1};
		region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		region.dstSubresource.layerCount = 1;
		region.dstOffsets[1] = {copyW, copyH, 1};
		vk.cmdBlitImage(slot.cmdBuffer, vk.pendingImage,
			VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slot.image,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
			VK_FILTER_NEAREST);
	}
	else
	{
		VkImageCopy region{};
		region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		region.srcSubresource.layerCount = 1;
		region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		region.dstSubresource.layerCount = 1;
		region.extent = {uint32_t(copyW), uint32_t(copyH), 1};
		vk.cmdCopyImage(slot.cmdBuffer, vk.pendingImage,
			VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slot.image,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	}
	// GENERAL is the layout external (GL) access expects; the
	// slot fence orders this copy before GL sampling.
	barrier(slot.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		VK_IMAGE_LAYOUT_GENERAL,
		VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
		VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT);
	barrier(vk.pendingImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		vk.pendingLayout,
		ownershipTransfer ? vk.queueFamily : VK_QUEUE_FAMILY_IGNORED,
		ownershipTransfer ? vk.pendingSrcQueueFamily : VK_QUEUE_FAMILY_IGNORED,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
		VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
		VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
	vk.endCommandBuffer(slot.cmdBuffer);
	vk.resetFences(vk.device, 1, &slot.fence);
	std::vector<VkPipelineStageFlags> waitStages(
		hadCmdBuffers ? 0 : vk.pendingWaitSemaphores.size(),
		VK_PIPELINE_STAGE_TRANSFER_BIT);
	VkSubmitInfo submit{};
	submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	submit.waitSemaphoreCount = uint32_t(waitStages.size());
	submit.pWaitSemaphores = vk.pendingWaitSemaphores.data();
	submit.pWaitDstStageMask = waitStages.data();
	submit.commandBufferCount = 1;
	submit.pCommandBuffers = &slot.cmdBuffer;
	if(vk.pendingSignalSemaphore)
	{
		submit.signalSemaphoreCount = 1;
		submit.pSignalSemaphores = &vk.pendingSignalSemaphore;
	}
	VkResult submitResult;
	{
		std::lock_guard lock{vk.queueMutex};
		submitResult = vk.queueSubmit(vk.queue, 1, &submit, slot.fence);
	}
	vk.pendingWaitSemaphores.clear();
	vk.pendingSignalSemaphore = VK_NULL_HANDLE;
	vk.pendingImage = VK_NULL_HANDLE;
	if(submitResult != VK_SUCCESS)
	{
		vkDirectFallback(sys, vk, std::format(
			"direct copy submit failed VkResult:{}", int(submitResult)));
		sys->hwFailed = true;
		return harvested ? 2 : 0;
	}
	slot.layoutGeneral = true;
	slot.seq = ++vk.directSeq;
	slot.inFlight = true;
	vk.syncFences[vk.syncIndex % vkSyncSlots] = slot.fence;
	vk.directTail = (vk.directTail + 1) % vk.directSlotCount;
	vk.directInFlight++;
	sys->diagVkDirectSubmitted++;
	if(harvested)
		return 2;
	if(vk.directInFlight > targetDelay)
		return vkDirectHarvest(sys, vk, video, false) ? 2 : 0;
	return 0;
}

} // namespace

void N64System::ensureCoreLoaded()
{
	if(!core.loaded())
	{
		gN64 = this;
		core.handle = dlopen("libretro.so", RTLD_NOW | RTLD_LOCAL);
		if(!core.handle)
			throw std::runtime_error(std::format("Failed to load emulator core: {}", dlerror()));
		bool ok = true;
		ok &= resolveSym(core.handle, core.set_environment, "retro_set_environment");
		ok &= resolveSym(core.handle, core.set_video_refresh, "retro_set_video_refresh");
		ok &= resolveSym(core.handle, core.set_audio_sample, "retro_set_audio_sample");
		ok &= resolveSym(core.handle, core.set_audio_sample_batch, "retro_set_audio_sample_batch");
		ok &= resolveSym(core.handle, core.set_input_poll, "retro_set_input_poll");
		ok &= resolveSym(core.handle, core.set_input_state, "retro_set_input_state");
		ok &= resolveSym(core.handle, core.init, "retro_init");
		ok &= resolveSym(core.handle, core.deinit, "retro_deinit");
		ok &= resolveSym(core.handle, core.api_version, "retro_api_version");
		ok &= resolveSym(core.handle, core.get_system_info, "retro_get_system_info");
		ok &= resolveSym(core.handle, core.get_system_av_info, "retro_get_system_av_info");
		ok &= resolveSym(core.handle, core.set_controller_port_device, "retro_set_controller_port_device");
		ok &= resolveSym(core.handle, core.reset, "retro_reset");
		ok &= resolveSym(core.handle, core.run, "retro_run");
		ok &= resolveSym(core.handle, core.serialize_size, "retro_serialize_size");
		ok &= resolveSym(core.handle, core.serialize, "retro_serialize");
		ok &= resolveSym(core.handle, core.unserialize, "retro_unserialize");
		ok &= resolveSym(core.handle, core.load_game, "retro_load_game");
		ok &= resolveSym(core.handle, core.unload_game, "retro_unload_game");
		ok &= resolveSym(core.handle, core.get_memory_data, "retro_get_memory_data");
		ok &= resolveSym(core.handle, core.get_memory_size, "retro_get_memory_size");
		if(!ok)
			throw std::runtime_error("Emulator core is missing required symbols");
		log.info("core api version:{}", core.api_version());
	}
	if(!coreInited)
	{
		// mupen64plus-next only stops its emu thread in retro_deinit,
		// so init/deinit pair per content load (like RetroArch)
		gN64 = this;
		core.set_environment(envCallback);
		core.set_video_refresh(videoCallback);
		core.set_audio_sample(audioSampleCallback);
		core.set_audio_sample_batch(audioBatchCallback);
		core.set_input_poll(inputPollCallback);
		core.set_input_state(inputStateCallback);
		core.init();
		coreInited = true;
	}
}

void N64System::loadContent(IO &io, EmuSystemCreateParams, OnLoadProgressDelegate onLoadProgress)
{
	// aw-diag: startup shows only the framework's default
	// "Loading..." label; load stages go to the log/report
	// breadcrumb only, never to the screen.
	(void)onLoadProgress;
	auto stage = [&](const char *label)
	{
		log.info("load stage:{}", label);
	};
	stage("1/7: save directory");
	gN64 = this;
	systemDir = fallbackSaveDirectory(true);
	saveDir = systemDir;
	// u-diag: preserve/report the previous session BEFORE resetting
	// counters. In t this reset happened first, so the previous-run
	// report contained only zeros and old log tails.
	// j-diag: show where the previous run stopped (crash
	// breadcrumb), persistently (see stage lambda above) and
	// again as a long toast on frame 1
	if(gameLoaded)
	{
		stage("2b/7: closing previous game");
		closeSystem();
	}
	diagFrameCount = 0;
	diagPresentedFrames = 0;
	diagBlackFrames = 0;
	diagUnpresentedRuns = 0;
	diagDupeFrames = 0;
	diagBlackHeld = 0;
	diagBlackStreakMax = 0;
	blackStreak = 0;
	lastPresentedNonblack = false;
	blackHeldStreak = 0;
	diagHwNonblackPct = -1;
	diagHwToastPending = false;
	coreStarted = false;
	pendingAutostate.clear();
	diagAutostateStatus = "(none)";
	diagAutostateSize = 0;
	diagStateSaveOk = diagStateSaveFail = 0;
	diagStateLoadOk = diagStateLoadFail = 0;
	coreSampleRate = 0;
	diagSessionContent = std::string{contentFileName()};
	// af-diag: applied renderer for this load (menu setting,
	// possibly downgraded to Angrylion by probe/fallback below)
	appliedRendererMode = rendererMode == 1 ? 1 : 0;
	appliedRspMode = rspMode; // bt: refined after ROM header check
	appliedCpuMode = cpuMode == 2 ? 1 : 0;
	sessionHomebrew = false;
	useAngrylion = appliedRendererMode == 0;
	diagSessionAngrylion = useAngrylion;
	diagSessionRendererMode = appliedRendererMode;
	diagVkSetImageCount = 0;
	diagVkReadbackOk = 0;
	diagVkReadbackFail = 0;
	diagVkLastWidth = 0;
	diagVkLastHeight = 0;
	diagVkLastFormat = -1;
	diagVkHarvested = 0;
	diagVkFenceWaits = 0;
	diagVkFencePollHits = 0;
	diagVkInFlight = 0;
	diagVkPresentDelay = 0;
	diagVkPollMisses = 0;
	diagVkShortWaits = 0;
	diagVkShortWaitHits = 0;
	diagVkWaitSyncCalls = 0;
	diagVkMemoryType = -1;
	diagVkMemoryFlags = 0;
	diagVkCoreRunMsTotal = 0;
	diagVkCaptureMsTotal = 0;
	diagVkFenceWaitMsTotal = 0;
	diagVkConvertMsTotal = 0;
	diagVkWaitSyncMsTotal = 0;
	diagVkDroppedStale = 0;
	diagVkUnchangedPresents = 0;
	diagVkFrameIntervalCount = 0;
	diagVkFrameIntervalMsTotal = 0;
	diagVkFrameIntervalMsSqTotal = 0;
	diagVkFrameIntervalMsMax = 0;
	diagVkFrameIntervalOver20 = 0;
	diagVkFrameIntervalOver25 = 0;
	diagVkCoreRunMsSqTotal = 0;
	diagVkCoreRunMsMax = 0;
	diagVkLastFrameStartSec = 0;
	diagVkDrawnFrames = 0;
	diagVkSkipFrames = 0;
	diagVkIntervalTrimCount = 0;
	diagVkIntervalTrimMsTotal = 0;
	diagVkIntervalTrimMsSqTotal = 0;
	diagVkIntervalTrimMsMax = 0;
	diagVkIntervalTrimOver20 = 0;
	diagVkIntervalTrimOver25 = 0;
	diagVkIntervalExcluded = 0;
	diagVkIntervalHist = {};
	diagVkCoreRunTrimCount = 0;
	diagVkCoreRunTrimMsTotal = 0;
	diagVkCoreRunTrimMsSqTotal = 0;
	diagVkCoreRunTrimMsMax = 0;
	diagVkCoreRunExcluded = 0;
	diagVkWorkTrimCount = 0;
	diagVkWorkTrimMsTotal = 0;
	diagVkWorkTrimMsSqTotal = 0;
	diagVkWorkTrimMsMax = 0;
	diagVkWorkExcluded = 0;
	diagVkAudioFlushMsTotal = 0;
	diagVkAudioFlushMsMax = 0;
	diagAzInCoreRun = false;
	diagAzFrames = 0;
	diagAzCallbackFrames = 0;
	diagAzCbMsTotal = {};
	diagAzCbCount = {};
	diagAzCbMsMax = {};
	diagAzFirstGapMsTotal = 0;
	diagAzInternalGapMsTotal = 0;
	diagAzTailGapMsTotal = 0;
	diagAzLongestGapMsTotal = 0;
	diagAzLongestGapMsMax = 0;
	diagAzGapCountTotal = 0;
	diagAzSlowFrames = 0;
	diagAzSlowCoreMsTotal = 0;
	diagAzSlowCbMsTotal = {};
	diagAzSlowFirstGapMsTotal = 0;
	diagAzSlowInternalGapMsTotal = 0;
	diagAzSlowTailGapMsTotal = 0;
	diagAzSlowLongestGapMsTotal = 0;
	diagVkLastHarvestedSeq = 0;
	diagVkSeqGapFrames = 0;
	diagSessionVkPacingMode = vkPacingMode;
	diagSessionVkRdpSyncMode = vkRdpSyncMode;
	diagSessionVkUpscaleMode = vkUpscaleMode;
	diagSessionVkPresentMode = vkPresentMode;
	diagSessionVkSsaaMode = vkSsaaMode;
	diagSessionVkViFilterMask = vkViFilterMask;
	diagVkDirectActive = false;
	diagVkDirectSubmitted = 0;
	diagVkDirectPresented = 0;
	diagVkDirectDropped = 0;
	diagVkDirectWaits = 0;
	diagVkDirectWaitMsTotal = 0;
	diagVkDirectSlots = 0;
	diagVkDirectPollHits = 0;
	diagVkDirectPollMisses = 0;
	diagVkDirectProbe = "(not probed)";
	diagVkDirectFallback = "(none)";
	if(appliedRendererMode == 0)
		diagVkStatus = "(paraLLEl not selected)";
	diagSessionRspMode = rspMode;
	diagSessionViOverlayMode = viOverlayMode;
	diagSessionThreadMode = threadMode;
	diagSessionDisableExtraMem = disableExtraMem;
	diagSessionGlStateRestore = diagGlStateRestore;
	diagSessionDepthMode = diagDepthMode;
	diagSessionPresentMode = diagPresentMode;
	diagSessionGlidePreset = diagGlidePreset;
	diagSessionIsolationMode = diagIsolationMode;
	diagWindowStartSec = 0;
	diagSessionStartSec = 0;
	diagWindowFrames = 0;
	diagWindowAudioFrames = 0;
	diagSpeedFps = 0;
	diagSpeedPct = 0;
	diagAudioFramesPerSec = 0;
	diagSessionElapsedSec = 0;
	diagSessionFps = 0;
	diagSessionSpeedPct = 0;
	diagSessionAudioFramesPerSec = 0;
	diagAudioFramesTotal = 0;
	diagAudioFramesLast = 0;
	diagAudioFramesMax = 0;
	diagAudioZeroRuns = 0;
	diagAudioZeroRunsLate = 0;
	diagAudioClippedSamples = 0;
	diagAudioPeak = 0;
	diagAudioBufferFillMaxPct = 0;
	diagAudioBufferCapacityFrames = 0;
	diagAudioOverrunWrites = 0;
	diagAudioDroppedFrames = 0;
	diagAudioSpliceFades = 0;
	diagAudioUnderrunSuspects = 0;
	diagAudioSilenceInserted = 0;
	diagAudioBufferFillMinPct = -1;
	diagAudioBufferFillLastPct = -1;
	audioPrevValid = false;
	audioDrcRatio = 1.;
	diagAudioDrcChunks = 0;
	diagAudioDrcFramesDelta = 0;
	diagAudioDrcRatioMinPermille = 1000;
	diagAudioDrcRatioMaxPermille = 1000;
	audioBuff.reserve(4096); // ar-diag: avoid per-frame realloc growth
	diagGlErrInfo.clear();
	std::snprintf(diagHwStats, sizeof(diagHwStats),
		"(no HW frame sampled yet this session)");
	{
		char buff[192];
		std::snprintf(buff, sizeof(buff),
			"diag ai session start content:%s renderer:%s rsp:%s viOverlay:%s threads:%s extraMemDisabled:%s glRestore:%s depthMode:%d presentMode:%d",
			diagSessionContent.c_str(),
			rendererPluginValue(appliedRendererMode),
			rspPluginValue(rspMode), viOverlayValue(viOverlayMode),
			threadValue(threadMode), extraMemValue(disableExtraMem),
			diagGlStateRestore ? "on" : "off", diagDepthMode, diagPresentMode);
		diagBreadcrumb(this, buff);
	}
	stage("2/7: core init");
	// ac-diag: environ breadcrumbs on from core init through
	// load_game return (see diagEnvironBreadcrumb)
	diagInCoreLoad = true;
	diagHwRenderRefused = false;
	diagHwRenderType = -1;
	ensureCoreLoaded();
	hwRenderRequested = false;
	hwContextReady = false;
	hwFailed = false;
	hwFailNotified = false;
	hwFrameValid = false;
	vkActive = false;
	sessionAngrylion = false;
	// af-diag: probe Vulkan before involving the core; on
	// failure this load runs Angrylion and the persisted
	// renderer setting is left untouched.
	if(appliedRendererMode == 1 && !probeVulkanForDiag())
	{
		log.warn("paraLLEl Vulkan probe failed ({}), using Angrylion",
			diagVkStatus);
		appliedRendererMode = 0;
		useAngrylion = true;
		sessionAngrylion = true;
		diagSessionAngrylion = true;
		diagSessionRendererMode = 0;
		postMessageAsync(this, 8, true,
			"paraLLEl-RDP: Vulkan unavailable, using Angrylion");
	}
	stage("3/7: reading ROM");
	// ROM is memory-passed (need_fullpath=false); zip entries are
	// already extracted by the framework into io. Archive entries
	// are streaming: a single read() may return a partial chunk
	// (and offset reads seek, which archives don't support), so
	// read sequentially until the entry is exhausted.
	std::vector<uint8_t> rom;
	if(io)
	{
		auto size = io.size();
		if(size > 0 && size <= 128 * 1024 * 1024)
		{
			rom.resize(size);
			size_t total{};
			while(total < rom.size())
			{
				auto read = io.read(rom.data() + total, rom.size() - total);
				if(read <= 0)
					break;
				total += size_t(read);
			}
			if(total != rom.size())
			{
				// Never fall back to the raw content file here:
				// for a zip that would hand the archive bytes
				// themselves to the core, which then fails
				// load_game with a misleading error.
				log.error("short ROM read:{} of {} bytes", total, rom.size());
				diagInCoreLoad = false;
				throw std::runtime_error("Failed to read ROM file");
			}
		}
	}
	if(rom.empty())
	{
		// fall back to reading the content location directly
		auto path = std::string{contentLocation()};
		FILE *f = path.starts_with("content://")
			? FileUtils::fopenUri(appContext(), path.c_str(), "rb")
			: std::fopen(path.c_str(), "rb");
		if(f)
		{
			uint8_t buff[65536];
			while(auto n = std::fread(buff, 1, sizeof(buff), f))
				rom.insert(rom.end(), buff, buff + n);
			std::fclose(f);
		}
	}
	if(rom.size() < 0x1000)
	{
		diagInCoreLoad = false;
		throw std::runtime_error("Failed to read ROM file");
	}
	// N64 header magic in the three byte orders; anything else
	// (e.g. archive bytes that slipped through) is not a ROM and
	// should say so instead of blaming the renderer
	uint32_t magic = (uint32_t(rom[0]) << 24) | (uint32_t(rom[1]) << 16)
		| (uint32_t(rom[2]) << 8) | rom[3];
	if(magic != 0x80371240 && magic != 0x37804012 && magic != 0x40123780)
	{
		log.error("bad ROM header magic:{:08X} file:{}", magic, contentFileName());
		diagInCoreLoad = false;
		throw std::runtime_error("Not a Nintendo 64 ROM file");
	}
	// bt/bv: CPU core selection (see cpuMode in system.ccm).
	// Auto and Dynarec use the dynarec; only an explicit
	// Interpreter choice drops to the cached interpreter.
	// The bt/bu homebrew auto safe mode was removed by
	// decision (bv): no automatic renderer/RSP/CPU switch,
	// homebrew detection is kept for diagnostics only.
	sessionHomebrew = isLibdragonHomebrew(rom);
	appliedCpuMode = cpuMode == 2 ? 1 : 0;
	appliedRspMode = rspMode;
	diagSessionCpuMode = appliedCpuMode;
	diagSessionHomebrew = sessionHomebrew;
	diagSessionRspMode = appliedRspMode;
	log.info("loading ROM:{} {} bytes renderer:{} rsp:{} cpu:{} homebrew:{}",
		contentFileName(), rom.size(),
		rendererPluginValue(appliedRendererMode),
		rspPluginValue(appliedRspMode),
		cpuCoreValue(appliedCpuMode), sessionHomebrew);
	// path is only used by the core to probe side files (.ndd/.gb);
	// give it the plain filename so SAF URIs are never fopen'd
	auto name = std::string{contentFileName()};
	retro_game_info info{};
	info.path = name.c_str();
	info.data = rom.data();
	info.size = rom.size();
	stage(appliedRendererMode == 1
		? "4/7: load_game (paraLLEl-RDP, Vulkan)"
		: "4/7: load_game (Angrylion)");
	{
		// ac-diag: bracket plugin initialization inside
		// load_game; ab crashed between ROM_GET_HEADER and
		// M64CMD_EXECUTE with no frontend stage recorded.
		char buff[192];
		std::snprintf(buff, sizeof(buff),
			"load_game entering rdp:%s rsp:%s cpu:%s homebrew:%d viOverlay:%s threads:%s extraMemDisabled:%s",
			rendererPluginValue(appliedRendererMode),
			rspPluginValue(appliedRspMode), cpuCoreValue(appliedCpuMode), int(sessionHomebrew), viOverlayValue(viOverlayMode),
			threadValue(threadMode), extraMemValue(disableExtraMem));
		diagBreadcrumb(this, buff);
	}
	bool loaded = core.load_game(&info);
	// af-diag: a paraLLEl load also counts as failed when the
	// core never asked for Vulkan HW rendering (core built
	// without HAVE_PARALLEL_RDP) or the Vulkan context could
	// not be created during negotiation. Either way, retry
	// once with Angrylion instead of presenting black/crashing
	// in context_reset; the persisted setting is untouched.
	bool parallelFailed = appliedRendererMode == 1
		&& (!loaded || !hwRenderRequested || !vkActive || !vkReady);
	if(parallelFailed)
	{
		std::string reason = !loaded
			? "load_game returned false"
			: !hwRenderRequested
				? "core did not request Vulkan HW render (core without paraLLEl-RDP?)"
				: diagVkStatus;
		log.warn("paraLLEl load failed ({}), retrying with Angrylion", reason);
		diagBreadcrumb(this,
			("paraLLEl failed, Angrylion retry: " + reason).c_str());
		if(loaded)
			core.unload_game();
		core.deinit();
		coreInited = false;
		destroyVulkanContextForDiag();
		appliedRendererMode = 0;
		useAngrylion = true;
		sessionAngrylion = true;
		hwRenderRequested = false;
		hwContextReady = false;
		vkActive = false;
		stage("4b/7: paraLLEl failed, Angrylion retry");
		ensureCoreLoaded();
		loaded = core.load_game(&info);
		if(loaded)
			postMessageAsync(this, 8, true,
				"paraLLEl-RDP failed to start, using Angrylion");
	}
	if(!loaded)
	{
		// leave the core deinitialized so a retry starts clean
		diagBreadcrumb(this, "load_game returned false");
		diagInCoreLoad = false;
		core.deinit();
		coreInited = false;
		destroyVulkanContextForDiag();
		vkActive = false;
		sessionAngrylion = false;
		throw std::runtime_error("Failed to load ROM");
	}
	diagBreadcrumb(this, "load_game returned true");
	diagInCoreLoad = false;
	stage("5/7: load_game returned");
	gameLoaded = true;
	saveLoaded = false;
	saveSnapshot.clear();
	for(unsigned port = 0; port < 4; port++)
		core.set_controller_port_device(port, port < 2 ? RETRO_DEVICE_JOYPAD : RETRO_DEVICE_NONE);
	retro_system_av_info av{};
	core.get_system_av_info(&av);
	if(av.timing.fps > 1.)
		fps = av.timing.fps;
	coreSampleRate = av.timing.sample_rate;
	diagSessionContent = std::string{contentFileName()};
	diagSessionAngrylion = appliedRendererMode == 0;
	diagSessionRendererMode = appliedRendererMode;
	diagSessionRspMode = appliedRspMode;
	diagSessionCpuMode = appliedCpuMode;
	diagSessionHomebrew = sessionHomebrew;
	diagSessionViOverlayMode = viOverlayMode;
	diagSessionThreadMode = threadMode;
	diagSessionDisableExtraMem = disableExtraMem;
	diagSessionGlStateRestore = diagGlStateRestore;
	diagSessionDepthMode = diagDepthMode;
	diagSessionPresentMode = diagPresentMode;
	diagSessionGlidePreset = diagGlidePreset;
	diagSessionIsolationMode = diagIsolationMode;
	log.info("loaded, fps:{} sampleRate:{} base:{}x{} max:{}x{} hwRender:{}",
		fps, av.timing.sample_rate, av.geometry.base_width,
		av.geometry.base_height, av.geometry.max_width,
		av.geometry.max_height, hwRenderRequested);
	stage("6/7: load done, starting");
}

void N64System::presentFrame(const void *data, unsigned width, unsigned height, size_t pitch)
{
	if(!data || !width || !height)
		return;
	width = std::min<unsigned>(width, maxFrameW);
	height = std::min<unsigned>(height, maxFrameH);
	frameSize = {(int)width, (int)height};
	if(pixelFormat == RETRO_PIXEL_FORMAT_RGB565)
	{
		auto *dst = reinterpret_cast<uint16_t*>(frameBuff.data());
		for(unsigned y = 0; y < height; y++)
			std::memcpy(dst + size_t(y) * maxFrameW,
				(const uint8_t*)data + y * pitch, width * 2);
		if(video)
		{
			if(video->hasExternalImage())
				video->setExternalImage({});
			PixmapView pix{{{frameSize}, PixelFmtRGB565}, dst, {maxFrameW, PixmapUnits::PIXEL}};
			video->startFrameWithFormat(taskCtx, pix);
			framePresented = true;
		}
		return;
	}
	// XRGB8888: memory layout B,G,R,X. Two traps here (g-diag
	// black screen with "SW frame has picture"): the X byte is
	// not alpha and mupen64plus-next leaves it 0, and BGRA8888
	// has no AHardwareBuffer format (toAHardwareBufferFormat
	// returns 0), so the default hardware-buffer texture upload
	// silently produces black. Convert to RGBA8888 (swap R/B,
	// force alpha opaque), which the hardware buffer supports.
	// ae-diag: NEON-vectorized R/B swap (was a per-pixel scalar
	// loop over the whole frame every frame). Same result:
	// 0xXXRRGGBB -> 0xAABBGGRR with alpha forced opaque.
	for(unsigned y = 0; y < height; y++)
	{
		auto *src = reinterpret_cast<const uint32_t*>((const uint8_t*)data + y * pitch);
		auto *dst = &frameBuff[size_t(y) * maxFrameW];
		unsigned x = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
		const uint32x4_t alpha = vdupq_n_u32(0xFF000000u);
		const uint32x4_t maskRB = vdupq_n_u32(0x000000FFu);
		const uint32x4_t maskG = vdupq_n_u32(0x0000FF00u);
		for(; x + 4 <= width; x += 4)
		{
			uint32x4_t p = vld1q_u32(src + x);
			uint32x4_t r = vorrq_u32(alpha,
				vorrq_u32(vshlq_n_u32(vandq_u32(p, maskRB), 16),
					vorrq_u32(vandq_u32(p, maskG),
						vshrq_n_u32(vandq_u32(p, vdupq_n_u32(0x00FF0000u)), 16))));
			vst1q_u32(dst + x, r);
		}
#endif
		for(; x < width; x++)
		{
			uint32_t p = src[x]; // 0xXXRRGGBB
			dst[x] = 0xFF000000u | ((p & 0x000000FFu) << 16)
				| (p & 0x0000FF00u) | ((p >> 16) & 0x000000FFu);
		}
	}
	if(diagFrameCount == 60 || diagFrameCount == 180)
	{
		size_t nonblack{};
		for(unsigned y = 0; y < height; y++)
			for(unsigned x = 0; x < width; x++)
				if(frameBuff[size_t(y) * maxFrameW + x] & 0x00FFFFFFu)
					nonblack++;
		int pct = int(nonblack * 100 / (size_t(width) * height));
		log.info("SW frame {} {}x{} nonblack:{}%", diagFrameCount, width, height, pct);
	}
	if(video)
	{
		if(video->hasExternalImage())
			video->setExternalImage({});
		PixmapView pix{{{frameSize}, PixelFmtRGBA8888}, frameBuff.data(), {maxFrameW, PixmapUnits::PIXEL}};
		video->startFrameWithFormat(taskCtx, pix);
		framePresented = true;
	}
}

// ---- af-diag: paraLLEl-RDP (Vulkan) diagnostic path ----

bool N64System::probeVulkanForDiag()
{
	if(!vkState)
	{
		auto *vk = new VkFrontend{};
		vk->sys = this;
		vkState = vk;
	}
	return vkProbe(this, *vkOf(this));
}

bool N64System::createVulkanContextForDiag()
{
	if(!vkState)
	{
		auto *vk = new VkFrontend{};
		vk->sys = this;
		vkState = vk;
	}
	auto &vk = *vkOf(this);
	vk.sys = this;
	if(vk.ready)
		return true;
	if(!vkLoadLoader(this, vk))
		return false;

	// Instance: prefer the core's application info (it carries
	// the Vulkan version paraLLEl targets); bump to 1.1 if the
	// core asked for less, as libretro_vulkan.h allows.
	VkApplicationInfo appInfo{};
	appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	appInfo.pApplicationName = "BitN64";
	appInfo.applicationVersion = 1;
	appInfo.pEngineName = "BitN64";
	appInfo.engineVersion = 1;
	appInfo.apiVersion = VK_API_VERSION_1_1;
	if(vk.hasNegotiation && vk.negotiation.get_application_info)
		if(auto *coreAppInfo = vk.negotiation.get_application_info())
		{
			appInfo = *coreAppInfo;
			if(appInfo.apiVersion < VK_API_VERSION_1_1)
				appInfo.apiVersion = VK_API_VERSION_1_1;
		}
	VkInstanceCreateInfo instanceInfo{};
	instanceInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	instanceInfo.pApplicationInfo = &appInfo;
	// No surface/presentation extensions: presentation is a
	// CPU readback into the software pixmap path.
	if(auto result = vk.createInstance(&instanceInfo, nullptr, &vk.instance);
		result != VK_SUCCESS || !vk.instance)
	{
		vkSetStatus(this, std::format("vkCreateInstance failed VkResult:{}",
			int(result)), true);
		return false;
	}
	bool ok = true;
	ok &= vkResolveInstanceFn(vk, vk.destroyInstance, "vkDestroyInstance");
	ok &= vkResolveInstanceFn(vk, vk.enumeratePhysicalDevices, "vkEnumeratePhysicalDevices");
	ok &= vkResolveInstanceFn(vk, vk.getPhysicalDeviceProperties, "vkGetPhysicalDeviceProperties");
	ok &= vkResolveInstanceFn(vk, vk.getQueueFamilyProperties, "vkGetPhysicalDeviceQueueFamilyProperties");
	ok &= vkResolveInstanceFn(vk, vk.getMemoryProperties, "vkGetPhysicalDeviceMemoryProperties");
	ok &= vkResolveInstanceFn(vk, vk.getPhysicalDeviceFeatures, "vkGetPhysicalDeviceFeatures");
	ok &= vkResolveInstanceFn(vk, vk.enumerateDeviceExtensions, "vkEnumerateDeviceExtensionProperties");
	ok &= vkResolveInstanceFn(vk, vk.createDevice, "vkCreateDevice");
	vkResolveInstanceFn(vk, vk.getFormatProperties,
		"vkGetPhysicalDeviceFormatProperties"); // ao-diag, direct gate only
	ok &= vkResolveInstanceFn(vk, vk.getDeviceProcAddr, "vkGetDeviceProcAddr");
	if(!ok)
	{
		vkSetStatus(this, "missing Vulkan instance functions", true);
		return false;
	}

	// Pick the first physical device with a graphics+compute
	// queue (the only GPU on the test device; the core's
	// create_device may still reject it, which is reported).
	uint32_t deviceCount{};
	vk.enumeratePhysicalDevices(vk.instance, &deviceCount, nullptr);
	std::vector<VkPhysicalDevice> devices(deviceCount);
	if(deviceCount)
		vk.enumeratePhysicalDevices(vk.instance, &deviceCount, devices.data());
	for(auto device : devices)
	{
		uint32_t familyCount{};
		vk.getQueueFamilyProperties(device, &familyCount, nullptr);
		std::vector<VkQueueFamilyProperties> families(familyCount);
		vk.getQueueFamilyProperties(device, &familyCount, families.data());
		for(uint32_t i = 0; i < familyCount; i++)
		{
			if(families[i].queueCount
				&& (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
				&& (families[i].queueFlags & VK_QUEUE_COMPUTE_BIT))
			{
				vk.gpu = device;
				vk.queueFamily = i;
				break;
			}
		}
		if(vk.gpu)
			break;
	}
	if(!vk.gpu)
	{
		vkSetStatus(this, "no physical device with graphics+compute queue", true);
		return false;
	}
	{
		VkPhysicalDeviceProperties props{};
		vk.getPhysicalDeviceProperties(vk.gpu, &props);
		vk.deviceName = props.deviceName;
		vk.deviceApiVersion = props.apiVersion;
		vk.driverVersion = props.driverVersion;
	}

	// ao-diag: probe external-memory device extensions. The
	// AHB set is requested only when direct present was
	// selected for this load and the extensions exist;
	// readback loads create the device exactly as before.
	std::vector<const char*> directExts;
	{
		uint32_t extCount{};
		if(vk.enumerateDeviceExtensions)
			vk.enumerateDeviceExtensions(vk.gpu, nullptr, &extCount, nullptr);
		std::vector<VkExtensionProperties> extProps(extCount);
		if(extCount && vk.enumerateDeviceExtensions)
			vk.enumerateDeviceExtensions(vk.gpu, nullptr, &extCount,
				extProps.data());
		auto hasExt = [&](const char *name)
		{
			for(auto &e : extProps)
				if(std::string_view{e.extensionName} == name)
					return true;
			return false;
		};
		bool ahb = hasExt(VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);
		bool extMem = hasExt(VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME);
		bool extMemFd = hasExt(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
		bool dedicated = hasExt(VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME);
		bool getMemReq2 = hasExt(VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME);
		bool ycbcr = hasExt(VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME);
		diagVkDirectProbe = std::format(
			"vkAhbExt:{} vkExtMem:{} vkExtMemFd:{} vkDedicatedAlloc:{} "
			"vkGetMemReq2:{} vkYcbcr:{} deviceExtCount:{}",
			ahb, extMem, extMemFd, dedicated, getMemReq2, ycbcr, extCount);
		if(diagSessionVkPresentMode == 1 && ahb)
		{
			if(extMem)
				directExts.push_back(VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME);
			if(dedicated)
				directExts.push_back(VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME);
			if(getMemReq2)
				directExts.push_back(VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME);
			if(ycbcr)
				directExts.push_back(VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME);
			directExts.push_back(
				VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);
		}
		else if(diagSessionVkPresentMode == 1)
			diagVkDirectFallback =
				"VK_ANDROID_external_memory_android_hardware_buffer not offered";
	}
	if(vk.hasNegotiation && vk.negotiation.create_device)
	{
		// Let the core create the device so its required
		// extensions/features are honoured. Extra extensions
		// are only the ao-diag AHB set when direct present was
		// selected; no extra core features either way.
		RetroVulkanContext context{};
		VkPhysicalDeviceFeatures requiredFeatures{};
		diagBreadcrumb(this, "Vulkan: core create_device entering");
		bool created = vk.negotiation.create_device(&context, vk.instance,
			vk.gpu, VK_NULL_HANDLE, vk.getInstanceProcAddr,
			directExts.size() ? directExts.data() : nullptr,
			unsigned(directExts.size()), nullptr, 0, &requiredFeatures);
		if((!created || !context.device || !context.queue)
			&& directExts.size())
		{
			// ao-diag: device creation with the AHB set failed;
			// retry once without it so the session still runs
			// paraLLEl with readback present instead of dropping
			// to Angrylion.
			diagVkDirectFallback =
				"core create_device failed with AHB extensions, retried without";
			directExts.clear();
			context = {};
			created = vk.negotiation.create_device(&context, vk.instance,
				vk.gpu, VK_NULL_HANDLE, vk.getInstanceProcAddr,
				nullptr, 0, nullptr, 0, &requiredFeatures);
		}
		diagBreadcrumb(this, created
			? "Vulkan: core create_device returned true"
			: "Vulkan: core create_device returned false");
		if(!created || !context.device || !context.queue)
		{
			// Do not fall back to a frontend-created device
			// here: this core keeps its device context inside
			// create_device, so a substitute device would
			// leave paraLLEl uninitialized. The load falls
			// back to Angrylion instead.
			vkSetStatus(this, std::format(
				"core create_device failed on {} (api {}.{}.{})",
				vk.deviceName, VK_VERSION_MAJOR(vk.deviceApiVersion),
				VK_VERSION_MINOR(vk.deviceApiVersion),
				VK_VERSION_PATCH(vk.deviceApiVersion)), true);
			return false;
		}
		if(context.gpu)
			vk.gpu = context.gpu;
		vk.device = context.device;
		vk.queue = context.queue;
		vk.queueFamily = context.queue_family_index;
		vk.deviceCreatedByCore = true;
	}
	else
	{
		// No negotiation callback: create a plain device with
		// all supported core features. (This core always
		// provides create_device; this is a safety net.)
		float priority = 1.f;
		VkDeviceQueueCreateInfo queueInfo{};
		queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
		queueInfo.queueFamilyIndex = vk.queueFamily;
		queueInfo.queueCount = 1;
		queueInfo.pQueuePriorities = &priority;
		VkPhysicalDeviceFeatures features{};
		vk.getPhysicalDeviceFeatures(vk.gpu, &features);
		VkDeviceCreateInfo deviceInfo{};
		deviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
		deviceInfo.queueCreateInfoCount = 1;
		deviceInfo.pQueueCreateInfos = &queueInfo;
		deviceInfo.enabledExtensionCount = uint32_t(directExts.size());
		deviceInfo.ppEnabledExtensionNames =
			directExts.size() ? directExts.data() : nullptr;
		deviceInfo.pEnabledFeatures = &features;
		if(auto result = vk.createDevice(vk.gpu, &deviceInfo, nullptr, &vk.device);
			result != VK_SUCCESS || !vk.device)
		{
			vkSetStatus(this, std::format(
				"frontend vkCreateDevice failed VkResult:{}", int(result)), true);
			return false;
		}
		vk.deviceCreatedByCore = false;
	}

	ok = true;
	ok &= vkResolveDeviceFn(vk, vk.destroyDevice, "vkDestroyDevice");
	ok &= vkResolveDeviceFn(vk, vk.getDeviceQueue, "vkGetDeviceQueue");
	ok &= vkResolveDeviceFn(vk, vk.deviceWaitIdle, "vkDeviceWaitIdle");
	ok &= vkResolveDeviceFn(vk, vk.queueSubmit, "vkQueueSubmit");
	ok &= vkResolveDeviceFn(vk, vk.queueWaitIdle, "vkQueueWaitIdle");
	ok &= vkResolveDeviceFn(vk, vk.createCommandPool, "vkCreateCommandPool");
	ok &= vkResolveDeviceFn(vk, vk.destroyCommandPool, "vkDestroyCommandPool");
	ok &= vkResolveDeviceFn(vk, vk.allocateCommandBuffers, "vkAllocateCommandBuffers");
	ok &= vkResolveDeviceFn(vk, vk.resetCommandPool, "vkResetCommandPool");
	ok &= vkResolveDeviceFn(vk, vk.beginCommandBuffer, "vkBeginCommandBuffer");
	ok &= vkResolveDeviceFn(vk, vk.endCommandBuffer, "vkEndCommandBuffer");
	ok &= vkResolveDeviceFn(vk, vk.cmdPipelineBarrier, "vkCmdPipelineBarrier");
	ok &= vkResolveDeviceFn(vk, vk.cmdCopyImageToBuffer, "vkCmdCopyImageToBuffer");
	ok &= vkResolveDeviceFn(vk, vk.createBuffer, "vkCreateBuffer");
	ok &= vkResolveDeviceFn(vk, vk.destroyBuffer, "vkDestroyBuffer");
	ok &= vkResolveDeviceFn(vk, vk.getBufferMemoryRequirements, "vkGetBufferMemoryRequirements");
	ok &= vkResolveDeviceFn(vk, vk.allocateMemory, "vkAllocateMemory");
	ok &= vkResolveDeviceFn(vk, vk.freeMemory, "vkFreeMemory");
	ok &= vkResolveDeviceFn(vk, vk.bindBufferMemory, "vkBindBufferMemory");
	ok &= vkResolveDeviceFn(vk, vk.mapMemory, "vkMapMemory");
	ok &= vkResolveDeviceFn(vk, vk.unmapMemory, "vkUnmapMemory");
	ok &= vkResolveDeviceFn(vk, vk.invalidateMappedMemoryRanges, "vkInvalidateMappedMemoryRanges");
	ok &= vkResolveDeviceFn(vk, vk.createFence, "vkCreateFence");
	ok &= vkResolveDeviceFn(vk, vk.destroyFence, "vkDestroyFence");
	ok &= vkResolveDeviceFn(vk, vk.waitForFences, "vkWaitForFences");
	ok &= vkResolveDeviceFn(vk, vk.resetFences, "vkResetFences");
	ok &= vkResolveDeviceFn(vk, vk.getFenceStatus, "vkGetFenceStatus");
	if(!ok)
	{
		vkSetStatus(this, "missing Vulkan device functions", true);
		return false;
	}
	// ao-diag: direct-present device functions (optional;
	// absence latches readback fallback at setup time).
	vkResolveDeviceFn(vk, vk.createImage, "vkCreateImage");
	vkResolveDeviceFn(vk, vk.destroyImage, "vkDestroyImage");
	vkResolveDeviceFn(vk, vk.getImageMemoryRequirements,
		"vkGetImageMemoryRequirements");
	vkResolveDeviceFn(vk, vk.bindImageMemory, "vkBindImageMemory");
	vkResolveDeviceFn(vk, vk.cmdCopyImage, "vkCmdCopyImage");
	vkResolveDeviceFn(vk, vk.cmdBlitImage, "vkCmdBlitImage");
	vk.getMemoryAHB = reinterpret_cast<PFN_vkGetMemoryAndroidHardwareBufferANDROID>(
		vk.getDeviceProcAddr(vk.device,
			"vkGetMemoryAndroidHardwareBufferANDROID"));
	vk.directExtEnabled = directExts.size() != 0 && vk.getMemoryAHB;
	vk.directFailed = false;
	if(diagSessionVkPresentMode == 1 && !vk.directExtEnabled
		&& diagVkDirectFallback == "(none)")
		diagVkDirectFallback = "AHB device function unresolved";
	if(!vk.queue)
		vk.getDeviceQueue(vk.device, vk.queueFamily, 0, &vk.queue);

	// ag-diag: per-ring-slot command pool/buffer + fence.
	for(auto &slot : vk.ring)
	{
		VkCommandPoolCreateInfo poolInfo{};
		poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		poolInfo.queueFamilyIndex = vk.queueFamily;
		if(vk.createCommandPool(vk.device, &poolInfo, nullptr, &slot.cmdPool) != VK_SUCCESS)
		{
			vkSetStatus(this, "vkCreateCommandPool failed", true);
			return false;
		}
		VkCommandBufferAllocateInfo allocInfo{};
		allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		allocInfo.commandPool = slot.cmdPool;
		allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		allocInfo.commandBufferCount = 1;
		if(vk.allocateCommandBuffers(vk.device, &allocInfo, &slot.cmdBuffer) != VK_SUCCESS)
		{
			vkSetStatus(this, "vkAllocateCommandBuffers failed", true);
			return false;
		}
		VkFenceCreateInfo fenceInfo{};
		fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
		fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
		if(vk.createFence(vk.device, &fenceInfo, nullptr, &slot.fence) != VK_SUCCESS)
		{
			vkSetStatus(this, "vkCreateFence failed", true);
			return false;
		}
		slot.inFlight = false;
	}
	vk.ringHead = vk.ringTail = vk.ringInFlight = 0;
	vk.ringSeq = 0;
	vk.syncFences = {};

	vk.iface = {};
	vk.iface.interface_type = RETRO_HW_RENDER_INTERFACE_VULKAN;
	vk.iface.interface_version = 5;
	vk.iface.handle = &vk;
	vk.iface.instance = vk.instance;
	vk.iface.gpu = vk.gpu;
	vk.iface.device = vk.device;
	vk.iface.get_device_proc_addr = vk.getDeviceProcAddr;
	vk.iface.get_instance_proc_addr = vk.getInstanceProcAddr;
	vk.iface.queue = vk.queue;
	vk.iface.queue_index = vk.queueFamily;
	vk.iface.set_image = vkSetImage;
	vk.iface.get_sync_index = vkGetSyncIndex;
	vk.iface.get_sync_index_mask = vkGetSyncIndexMask;
	vk.iface.set_command_buffers = vkSetCommandBuffers;
	vk.iface.wait_sync_index = vkWaitSyncIndex;
	vk.iface.lock_queue = vkLockQueue;
	vk.iface.unlock_queue = vkUnlockQueue;
	vk.iface.set_signal_semaphore = vkSetSignalSemaphore;
	vk.ready = true;
	vkReady = true;
	vkSetStatus(this, std::format(
		"ready: {} api:{}.{}.{} driver:{:#x} queueFamily:{} deviceBy:{} negotiation:v{}",
		vk.deviceName, VK_VERSION_MAJOR(vk.deviceApiVersion),
		VK_VERSION_MINOR(vk.deviceApiVersion),
		VK_VERSION_PATCH(vk.deviceApiVersion), vk.driverVersion,
		vk.queueFamily, vk.deviceCreatedByCore ? "core create_device" : "frontend",
		vk.hasNegotiation ? vk.negotiation.interface_version : 0), true);
	return true;
}

void N64System::destroyVulkanContextForDiag()
{
	auto *vkPtr = vkOf(this);
	vkReady = false;
	if(!vkPtr)
		return;
	auto &vk = *vkPtr;
	if(vk.device && vk.deviceWaitIdle)
	{
		std::lock_guard lock{vk.queueMutex};
		vk.deviceWaitIdle(vk.device);
	}
	vkDestroyDirectSlots(this, vk); // ao-diag, no-op if never set up
	vk.directExtEnabled = false;
	vk.directFailed = false;
	if(vk.device)
	{
		for(auto &slot : vk.ring)
		{
			if(slot.stagingMapped && vk.unmapMemory)
				vk.unmapMemory(vk.device, slot.stagingMemory);
			if(slot.stagingBuffer && vk.destroyBuffer)
				vk.destroyBuffer(vk.device, slot.stagingBuffer, nullptr);
			if(slot.stagingMemory && vk.freeMemory)
				vk.freeMemory(vk.device, slot.stagingMemory, nullptr);
			if(slot.fence && vk.destroyFence)
				vk.destroyFence(vk.device, slot.fence, nullptr);
			if(slot.cmdPool && vk.destroyCommandPool)
				vk.destroyCommandPool(vk.device, slot.cmdPool, nullptr);
			slot = {};
		}
	}
	vk.ringHead = vk.ringTail = vk.ringInFlight = 0;
	vk.ringSeq = 0;
	vk.syncFences = {};
	vk.pendingImage = VK_NULL_HANDLE;
	vk.pendingWaitSemaphores.clear();
	vk.pendingCmdBuffers.clear();
	vk.pendingSignalSemaphore = VK_NULL_HANDLE;
	// Core auxiliary resources first (destroy_device), then
	// the frontend-owned device and instance.
	if(vk.hasNegotiation && vk.negotiation.destroy_device
		&& vk.deviceCreatedByCore)
		vk.negotiation.destroy_device();
	if(vk.device && vk.destroyDevice)
		vk.destroyDevice(vk.device, nullptr);
	if(vk.instance && vk.destroyInstance)
		vk.destroyInstance(vk.instance, nullptr);
	vk.device = VK_NULL_HANDLE;
	vk.instance = VK_NULL_HANDLE;
	vk.gpu = VK_NULL_HANDLE;
	vk.queue = VK_NULL_HANDLE;
	vk.queueFamily = UINT32_MAX;
	vk.deviceCreatedByCore = false;
	vk.ready = false;
	vk.hasNegotiation = false;
	vk.negotiation = {};
	vk.iface = {};
	vk.syncIndex = 0;
	// lib handle and loader entry points stay for the next load
}

int N64System::captureVulkanFrame(EmuVideo &video_, bool submitCurrent)
{
	auto *vkPtr = vkOf(this);
	if(!vkPtr || !vkPtr->ready)
	{
		if(submitCurrent)
		{
			diagVkReadbackFail++;
			vkSetStatus(this, "readback skipped: Vulkan context not ready");
		}
		return 0;
	}
	auto &vk = *vkPtr;
	// ao-diag: direct GL interop present when selected for
	// this load and not latched into readback fallback. A
	// pending screenshot/thumbnail capture uses the readback
	// path for that frame (captureExternalFrame needs a
	// pixmap); the direct ring is drained first so frames do
	// not present out of order afterwards. That one frame
	// pays readback cost, steady-state direct frames do not.
	if(diagSessionVkPresentMode == 1 && !vk.directFailed)
	{
		if(submitCurrent && video_.hasPendingCapture())
		{
			while(vk.directInFlight
				&& !vkDirectDropOldestIfReady(this, vk))
			{
				auto &oldest = vk.direct[vk.directHead];
				if(oldest.inFlight && oldest.fence)
					vk.waitForFences(vk.device, 1, &oldest.fence,
						VK_TRUE, 5'000'000'000ull);
				if(!vkDirectDropOldestIfReady(this, vk))
					break;
			}
		}
		else
		{
			int direct = vkCaptureDirect(this, vk, video_, submitCurrent);
			if(direct >= 0)
				return direct;
			// direct unavailable: fall through to readback
			// with the pending frame still consumable
		}
	}
	using Slot = VkFrontend::ReadbackSlot;

	// Harvest helper: present the oldest in-flight slot.
	// wait=true blocks until its copy lands (ring pressure);
	// wait=false polls and presents only if already done
	// (dupe frames, where stalling would hurt pacing).
	auto harvestOldest = [&](bool wait) -> bool
	{
		if(!vk.ringInFlight)
			return false;
		auto &slot = vk.ring[vk.ringHead];
		if(!slot.inFlight)
			return false;
		if(wait)
		{
			diagVkFenceWaits++;
			auto waitStart = std::chrono::steady_clock::now();
			auto waitResult = vk.waitForFences(vk.device, 1, &slot.fence,
				VK_TRUE, 5'000'000'000ull);
			diagVkFenceWaitMsTotal += std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - waitStart).count();
			if(waitResult != VK_SUCCESS)
			{
				diagVkReadbackFail++;
				vkSetStatus(this, std::format(
					"readback fence wait failed/timeout VkResult:{}",
					int(waitResult)), true);
				hwFailed = true;
				slot.inFlight = false;
				vk.ringHead = (vk.ringHead + 1) % VkFrontend::vkRingSlots;
				vk.ringInFlight--;
				diagVkInFlight = int(vk.ringInFlight);
				return false;
			}
		}
		else if(vk.getFenceStatus(vk.device, slot.fence) != VK_SUCCESS)
		{
			// aw-diag: bounded short wait (0.5ms) before
			// giving up on this frame. Momentary dips
			// (Mario 64 1x ~95%) leave the copy just
			// behind; collecting it now avoids an
			// unchanged present + catch-up skip pair.
			diagVkShortWaits++;
			if(vk.waitForFences(vk.device, 1, &slot.fence,
				VK_TRUE, 500'000ull) != VK_SUCCESS)
			{
				diagVkPollMisses++;
				return false; // not ready yet, present unchanged
			}
			diagVkShortWaitHits++;
		}
		else
			diagVkFencePollHits++;
		if(!slot.stagingCoherent)
		{
			VkMappedMemoryRange range{};
			range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
			range.memory = slot.stagingMemory;
			range.offset = 0;
			range.size = VK_WHOLE_SIZE;
			vk.invalidateMappedMemoryRanges(vk.device, 1, &range);
		}
		auto convertStart = std::chrono::steady_clock::now();
		int copyW = slot.width, copyH = slot.height;
		bool bgra = slot.bgra;
		int idx = (readbackIdx + 1) % int(readbackBuffs.size());
		auto &buff = readbackBuffs[idx];
		if(buff.size() != size_t(copyW) * copyH * 4)
			buff.resize(size_t(copyW) * copyH * 4);
		auto *src = static_cast<const uint8_t*>(slot.stagingMapped);
		// ag-diag: NEON R/B swap (same as ae presentFrame) and
		// sampled near-black count; af's scalar per-pixel loop
		// over the whole frame was part of the present cost.
		size_t pixels = size_t(copyW) * copyH;
		auto *src32 = reinterpret_cast<const uint32_t*>(src);
		auto *dst32 = reinterpret_cast<uint32_t*>(buff.data());
		size_t i = 0;
		if(!bgra)
		{
			// RGBA source (format 37 on device): no R/B swap,
			// only alpha forcing. NEON OR is cheaper than the
			// full swap chain below.
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
			const uint32x4_t alpha = vdupq_n_u32(0xFF000000u);
			for(; i + 4 <= pixels; i += 4)
				vst1q_u32(dst32 + i, vorrq_u32(vld1q_u32(src32 + i), alpha));
#endif
			for(; i < pixels; i++)
				dst32[i] = src32[i] | 0xFF000000u;
		}
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
		if(bgra)
		{
			const uint32x4_t alpha = vdupq_n_u32(0xFF000000u);
			const uint32x4_t maskLo = vdupq_n_u32(0x000000FFu);
			const uint32x4_t maskG = vdupq_n_u32(0x0000FF00u);
			const uint32x4_t maskHi = vdupq_n_u32(0x00FF0000u);
			for(; i + 4 <= pixels; i += 4)
			{
				uint32x4_t p = vld1q_u32(src32 + i); // BGRA in memory
				uint32x4_t r = vorrq_u32(alpha,
					vorrq_u32(vshlq_n_u32(vandq_u32(p, maskLo), 16),
						vorrq_u32(vandq_u32(p, maskG),
							vshrq_n_u32(vandq_u32(p, maskHi), 16))));
				vst1q_u32(dst32 + i, r);
			}
		}
#endif
		for(; i < pixels; i++)
		{
			uint32_t p = src32[i];
			dst32[i] = 0xFF000000u | (bgra
				? ((p & 0x000000FFu) << 16) | (p & 0x0000FF00u)
					| ((p >> 16) & 0x000000FFu)
				: (p & 0x00FFFFFFu));
		}
		size_t sampled{}, sampledNonblack{};
		for(size_t p = 0; p < pixels; p += 64)
		{
			sampled++;
			if(dst32[p] & 0x00FFFFFFu)
				sampledNonblack++;
		}
		bool nearBlack = sampled && sampledNonblack * 100 < sampled;
		diagVkConvertMsTotal += std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - convertStart).count();
		if(nearBlack)
		{
			blackStreak++;
			diagBlackStreakMax = std::max(diagBlackStreakMax, blackStreak);
		}
		else
			blackStreak = 0;
		diagVkReadbackOk++;
		diagVkHarvested++;
		if(diagVkLastHarvestedSeq && slot.seq > diagVkLastHarvestedSeq + 1)
			diagVkSeqGapFrames += int(slot.seq - diagVkLastHarvestedSeq - 1);
		diagVkLastHarvestedSeq = slot.seq;
		diagVkPresentDelay = int(vk.ringSeq - slot.seq);
		slot.inFlight = false;
		vk.ringHead = (vk.ringHead + 1) % VkFrontend::vkRingSlots;
		vk.ringInFlight--;
		diagVkInFlight = int(vk.ringInFlight);
		if(diagFrameCount == 10 || diagFrameCount == 30
			|| diagFrameCount % 60 == 0)
		{
			int pct = sampled ? int(sampledNonblack * 100 / sampled) : 0;
			diagHwNonblackPct = pct;
			std::snprintf(diagHwStats, sizeof(diagHwStats),
				"frame %d paraLLEl %dx%d format:%d nonblack %d%% "
				"set_image:%d readback ok:%d fail:%d syncIndex:%u "
				"ring inFlight:%u delay:%d waits:%d pollHits:%d "
				"speed:%.1f%%",
				diagFrameCount, copyW, copyH, diagVkLastFormat, pct,
				diagVkSetImageCount, diagVkReadbackOk, diagVkReadbackFail,
				vk.syncIndex, vk.ringInFlight, diagVkPresentDelay,
				diagVkFenceWaits, diagVkFencePollHits, diagSpeedPct);
			if(diagFrameCount == 10 || diagFrameCount == 30
				|| diagFrameCount == 60 || diagFrameCount == 180
				|| diagFrameCount == 300 || diagFrameCount == 600)
				diagBreadcrumb(this, diagHwStats);
		}
		// ag-diag: no near-black hold on the paraLLEl path.
		// The hold net exists for GLideN64 blank-VI blacks
		// alternating with real frames; here FrameDuping is on
		// (blank VIs arrive as NULL dupes, held by the caller)
		// and paraLLEl output is exact, so near-black frames
		// are genuine (boot/fades -- af's 91-frame streak).
		// Holding them only added judder on top of ring delay.
		blackHeldStreak = 0;
		lastPresentedNonblack = !nearBlack;
		diagPresentedFrames++;
		if(nearBlack)
			diagBlackFrames++;
		readbackIdx = idx;
		frameSize = {copyW, copyH};
		return true;
	};

	// aj-diag: pacing target. Stable (default) presents the
	// frame submitted one core.run ago; smooth keeps ai's
	// 2-frame target for A/B comparison on device.
	const uint32_t targetDelay = vkPacingMode == 1 ? 2 : 1;
	// Drop the oldest slot without presenting if its copy
	// already landed. Used only to resync an over-deep
	// backlog; dropping a ready frame costs one skipped
	// picture but restores constant delay, which reads as
	// stable pacing instead of repeat-then-jump judder.
	auto dropOldestIfReady = [&]() -> bool
	{
		if(!vk.ringInFlight)
			return false;
		auto &slot = vk.ring[vk.ringHead];
		if(!slot.inFlight
			|| vk.getFenceStatus(vk.device, slot.fence) != VK_SUCCESS)
			return false;
		slot.inFlight = false;
		vk.ringHead = (vk.ringHead + 1) % VkFrontend::vkRingSlots;
		vk.ringInFlight--;
		diagVkInFlight = int(vk.ringInFlight);
		diagVkDroppedStale++;
		return true;
	};
	// Resync before deciding this frame's present: while the
	// backlog is deeper than the target plus the frame about
	// to be submitted, shed ready stale frames.
	while(vk.ringInFlight > targetDelay + 1 && dropOldestIfReady())
		;

	if(!submitCurrent)
		return harvestOldest(false) ? 1 : 0;

	if(!vk.pendingImage)
	{
		diagVkReadbackFail++;
		vkSetStatus(this, "readback skipped: set_image not called before video_cb");
		vkFlushPendingWork(this, vk);
		return harvestOldest(false) ? 1 : 0;
	}
	int width = hwFrameSize.x, height = hwFrameSize.y;
	if(width <= 0 || height <= 0)
	{
		diagVkReadbackFail++;
		vkSetStatus(this, std::format("readback skipped: bad frame size {}x{}",
			width, height));
		vkFlushPendingWork(this, vk);
		return harvestOldest(false) ? 1 : 0;
	}
	diagVkLastWidth = width;
	diagVkLastHeight = height;
	diagVkLastFormat = int(vk.pendingFormat);
	bool bgra = vk.pendingFormat == VK_FORMAT_B8G8R8A8_UNORM
		|| vk.pendingFormat == VK_FORMAT_B8G8R8A8_SRGB;
	bool rgba = vk.pendingFormat == VK_FORMAT_R8G8B8A8_UNORM
		|| vk.pendingFormat == VK_FORMAT_R8G8B8A8_SRGB;
	if(!rgba && !bgra)
	{
		diagVkReadbackFail++;
		vkSetStatus(this, std::format(
			"readback unsupported image format:{} ({}x{})",
			int(vk.pendingFormat), width, height));
		vkFlushPendingWork(this, vk);
		vk.pendingImage = VK_NULL_HANDLE;
		return harvestOldest(false) ? 1 : 0;
	}
	// am-diag: paraLLEl upscaling can report up to 2560x1920
	// (4x of 640x480), past the software frameBuff cap
	// (1280x960 = exactly 2x). The Vulkan staging/readback
	// buffers resize dynamically, so cap only here.
	int copyW = std::min(width, 2560);
	int copyH = std::min(height, 1920);
	VkDeviceSize needed = VkDeviceSize(copyW) * copyH * 4;

	// ak-diag: submit this frame's copy BEFORE harvesting the
	// oldest slot. aj harvested (CPU convert) first, so the
	// GPU copy only started after the convert, and the next
	// frame's poll had that much less time to land. Submitting
	// first overlaps the copy with the convert/present/audio
	// work that follows. Only a full ring harvests up front.
	bool harvested{};
	if(vk.ringInFlight >= VkFrontend::vkRingSlots)
		harvested = harvestOldest(true) || harvested;
	Slot &slot = vk.ring[vk.ringTail];
	if(slot.inFlight) // harvest failed above; do not overwrite
	{
		vkFlushPendingWork(this, vk);
		return harvested ? 1 : 0;
	}
	if(slot.stagingSize < needed)
	{
		if(slot.stagingMapped)
			vk.unmapMemory(vk.device, slot.stagingMemory);
		if(slot.stagingBuffer)
			vk.destroyBuffer(vk.device, slot.stagingBuffer, nullptr);
		if(slot.stagingMemory)
			vk.freeMemory(vk.device, slot.stagingMemory, nullptr);
		slot.stagingMapped = nullptr;
		slot.stagingBuffer = VK_NULL_HANDLE;
		slot.stagingMemory = VK_NULL_HANDLE;
		slot.stagingSize = 0;
		VkBufferCreateInfo bufferInfo{};
		bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bufferInfo.size = needed;
		bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		if(vk.createBuffer(vk.device, &bufferInfo, nullptr,
				&slot.stagingBuffer) != VK_SUCCESS)
		{
			diagVkReadbackFail++;
			vkSetStatus(this, "staging vkCreateBuffer failed");
			vkFlushPendingWork(this, vk);
			return harvested ? 1 : 0;
		}
		VkMemoryRequirements requirements{};
		vk.getBufferMemoryRequirements(vk.device, slot.stagingBuffer, &requirements);
		VkPhysicalDeviceMemoryProperties memProps{};
		vk.getMemoryProperties(vk.gpu, &memProps);
		uint32_t memoryType = UINT32_MAX;
		// ai-diag: CPU reads the whole frame back, so cached
		// memory matters more than coherence (non-coherent is
		// handled by the invalidate in harvestOldest). ah
		// required cached+coherent first and fell back to
		// coherent-uncached on Mali-G57, leaving a cached
		// non-coherent type unused. Preference order:
		// cached+coherent, cached, coherent, any visible.
		for(int pass = 0; pass < 4 && memoryType == UINT32_MAX; pass++)
		{
			VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
				| (pass == 0 || pass == 2 ? VK_MEMORY_PROPERTY_HOST_COHERENT_BIT : 0)
				| (pass < 2 ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : 0);
			for(uint32_t i = 0; i < memProps.memoryTypeCount; i++)
				if((requirements.memoryTypeBits & (1u << i))
					&& (memProps.memoryTypes[i].propertyFlags & wanted) == wanted)
				{
					memoryType = i;
					auto flags = memProps.memoryTypes[i].propertyFlags;
					slot.stagingCoherent = flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
					slot.stagingCached = flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
					diagVkMemoryType = int(i);
					diagVkMemoryFlags = unsigned(flags);
					break;
				}
		}
		if(memoryType == UINT32_MAX)
		{
			diagVkReadbackFail++;
			vkSetStatus(this, "no host-visible staging memory type");
			vkFlushPendingWork(this, vk);
			return harvested ? 1 : 0;
		}
		diagVkStagingCached = slot.stagingCached;
		diagVkStagingCoherent = slot.stagingCoherent;
		VkMemoryAllocateInfo allocInfo{};
		allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		allocInfo.allocationSize = requirements.size;
		allocInfo.memoryTypeIndex = memoryType;
		if(vk.allocateMemory(vk.device, &allocInfo, nullptr,
				&slot.stagingMemory) != VK_SUCCESS
			|| vk.bindBufferMemory(vk.device, slot.stagingBuffer,
				slot.stagingMemory, 0) != VK_SUCCESS
			|| vk.mapMemory(vk.device, slot.stagingMemory, 0, needed, 0,
				&slot.stagingMapped) != VK_SUCCESS)
		{
			diagVkReadbackFail++;
			vkSetStatus(this, "staging memory allocate/bind/map failed");
			vkFlushPendingWork(this, vk);
			return harvested ? 1 : 0;
		}
		slot.stagingSize = needed;
	}

	// Core command buffers (if any) go first, per the
	// set_command_buffers contract; their semaphores are
	// ignored in that mode, so wait semaphores only gate the
	// readback submit below when no command buffers were given.
	bool hadCmdBuffers = vk.pendingCmdBuffers.size() != 0;
	if(hadCmdBuffers)
	{
		VkSubmitInfo submit{};
		submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submit.commandBufferCount = uint32_t(vk.pendingCmdBuffers.size());
		submit.pCommandBuffers = vk.pendingCmdBuffers.data();
		VkResult result;
		{
			std::lock_guard lock{vk.queueMutex};
			result = vk.queueSubmit(vk.queue, 1, &submit, VK_NULL_HANDLE);
		}
		vk.pendingCmdBuffers.clear();
		if(result != VK_SUCCESS)
		{
			diagVkReadbackFail++;
			vkSetStatus(this, std::format(
				"set_command_buffers submit failed VkResult:{}",
				int(result)));
			return harvested ? 1 : 0;
		}
	}

	vk.resetCommandPool(vk.device, slot.cmdPool, 0);
	VkCommandBufferBeginInfo beginInfo{};
	beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vk.beginCommandBuffer(slot.cmdBuffer, &beginInfo);
	bool ownershipTransfer = vk.pendingSrcQueueFamily != VK_QUEUE_FAMILY_IGNORED
		&& vk.pendingSrcQueueFamily != vk.queueFamily;
	auto imageBarrier = [&](VkImageLayout oldLayout, VkImageLayout newLayout,
		uint32_t srcFamily, uint32_t dstFamily,
		VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
		VkPipelineStageFlags dstStage, VkAccessFlags dstAccess)
	{
		VkImageMemoryBarrier barrier{};
		barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		barrier.oldLayout = oldLayout;
		barrier.newLayout = newLayout;
		barrier.srcQueueFamilyIndex = srcFamily;
		barrier.dstQueueFamilyIndex = dstFamily;
		barrier.image = vk.pendingImage;
		barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		barrier.subresourceRange.baseMipLevel = 0;
		barrier.subresourceRange.levelCount = 1;
		barrier.subresourceRange.baseArrayLayer = 0;
		barrier.subresourceRange.layerCount = 1;
		barrier.srcAccessMask = srcAccess;
		barrier.dstAccessMask = dstAccess;
		vk.cmdPipelineBarrier(slot.cmdBuffer, srcStage, dstStage, 0,
			0, nullptr, 0, nullptr, 1, &barrier);
	};
	imageBarrier(vk.pendingLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		ownershipTransfer ? vk.pendingSrcQueueFamily : VK_QUEUE_FAMILY_IGNORED,
		ownershipTransfer ? vk.queueFamily : VK_QUEUE_FAMILY_IGNORED,
		VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
	VkBufferImageCopy region{};
	region.bufferOffset = 0;
	region.bufferRowLength = 0; // tightly packed
	region.bufferImageHeight = 0;
	region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	region.imageSubresource.mipLevel = 0;
	region.imageSubresource.baseArrayLayer = 0;
	region.imageSubresource.layerCount = 1;
	region.imageOffset = {0, 0, 0};
	region.imageExtent = {uint32_t(copyW), uint32_t(copyH), 1};
	vk.cmdCopyImageToBuffer(slot.cmdBuffer, vk.pendingImage,
		VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slot.stagingBuffer, 1, &region);
	// Restore the layout (and ownership) the core handed over,
	// so its next use of the image sees the expected state.
	imageBarrier(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vk.pendingLayout,
		ownershipTransfer ? vk.queueFamily : VK_QUEUE_FAMILY_IGNORED,
		ownershipTransfer ? vk.pendingSrcQueueFamily : VK_QUEUE_FAMILY_IGNORED,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
		VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
		VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
	vk.endCommandBuffer(slot.cmdBuffer);

	vk.resetFences(vk.device, 1, &slot.fence);
	std::vector<VkPipelineStageFlags> waitStages(
		hadCmdBuffers ? 0 : vk.pendingWaitSemaphores.size(),
		VK_PIPELINE_STAGE_TRANSFER_BIT);
	VkSubmitInfo submit{};
	submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	submit.waitSemaphoreCount = uint32_t(waitStages.size());
	submit.pWaitSemaphores = vk.pendingWaitSemaphores.data();
	submit.pWaitDstStageMask = waitStages.data();
	submit.commandBufferCount = 1;
	submit.pCommandBuffers = &slot.cmdBuffer;
	if(vk.pendingSignalSemaphore)
	{
		submit.signalSemaphoreCount = 1;
		submit.pSignalSemaphores = &vk.pendingSignalSemaphore;
	}
	VkResult submitResult;
	{
		std::lock_guard lock{vk.queueMutex};
		submitResult = vk.queueSubmit(vk.queue, 1, &submit, slot.fence);
	}
	vk.pendingWaitSemaphores.clear();
	vk.pendingSignalSemaphore = VK_NULL_HANDLE;
	vk.pendingImage = VK_NULL_HANDLE;
	if(submitResult != VK_SUCCESS)
	{
		diagVkReadbackFail++;
		vkSetStatus(this, std::format("readback submit failed VkResult:{}",
			int(submitResult)));
		hwFailed = true;
		return harvested ? 1 : 0;
	}
	slot.width = copyW;
	slot.height = copyH;
	slot.bgra = bgra;
	slot.seq = ++vk.ringSeq;
	slot.inFlight = true;
	vk.syncFences[vk.syncIndex % vkSyncSlots] = slot.fence;
	vk.ringTail = (vk.ringTail + 1) % VkFrontend::vkRingSlots;
	vk.ringInFlight++;
	diagVkInFlight = int(vk.ringInFlight);
	(void)video_;
	if(harvested)
		return true;
	// Poll-only after submit. Blocking here was ah's
	// every-frame fence wait; if the oldest copy has not
	// landed yet, present unchanged this frame and collect
	// it after another core.run. The resync drop above keeps
	// a poll miss from making the delay permanently deeper.
	if(vk.ringInFlight > targetDelay)
		return harvestOldest(false) ? 1 : 0;
	return 0;
}

void N64System::runCoreVulkan(EmuVideo &video_)
{
	auto *vkPtr = vkOf(this);
	if(!hwContextReady && !hwFailed)
	{
		diagBreadcrumb(this, "paraLLEl context_reset entering");
		if(!vkReady)
			createVulkanContextForDiag();
		if(vkReady && hwRender.context_reset)
		{
			hwRender.context_reset();
			hwContextReady = true;
			diagBreadcrumb(this, "paraLLEl context_reset returned");
		}
		else
		{
			hwFailed = true;
			vkSetStatus(this, "context_reset skipped: " + diagVkStatus, true);
		}
	}
	hwFrameValid = false;
	// ak-diag: breadcrumb writes two files per call; every
	// 10 frames forever (aj) is a periodic hitch on the emu
	// thread. Milestones only after startup.
	bool bracket = diagFrameCount <= 10 || diagFrameCount == 30
		|| diagFrameCount == 60 || diagFrameCount == 120
		|| diagFrameCount == 180 || diagFrameCount == 300
		|| diagFrameCount == 600;
	if(!hwFailed)
	{
		if(bracket)
		{
			char buff[96];
			std::snprintf(buff, sizeof(buff),
				"core.run frame %d entering (paraLLEl)", diagFrameCount);
			diagBreadcrumb(this, buff);
		}
		auto coreStart = std::chrono::steady_clock::now();
		diagAzBegin(this);
		core.run();
		double coreMs = std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - coreStart).count();
		diagAzEnd(this, coreMs);
		diagVkCoreRunMsTotal += coreMs;
		diagVkCoreRunMsSqTotal += coreMs * coreMs;
		diagVkCoreRunMsMax = std::max(diagVkCoreRunMsMax, coreMs);
		if(coreMs <= 50.0)
		{
			diagVkCoreRunTrimCount++;
			diagVkCoreRunTrimMsTotal += coreMs;
			diagVkCoreRunTrimMsSqTotal += coreMs * coreMs;
			diagVkCoreRunTrimMsMax = std::max(diagVkCoreRunTrimMsMax, coreMs);
		}
		else
			diagVkCoreRunExcluded++; // menu/pause/state-save stop
		if(bracket)
		{
			char buff[96];
			std::snprintf(buff, sizeof(buff),
				"core.run frame %d returned (paraLLEl)", diagFrameCount);
			diagBreadcrumb(this, buff);
		}
	}
	int captured{};
	auto captureStart = std::chrono::steady_clock::now();
	if(hwFrameValid && !hwFailed)
		captured = captureVulkanFrame(video_, true);
	else if(!hwFailed)
	{
		// dupe frame: honour the sync contract, then present
		// a ring frame if its copy already landed (poll only,
		// no stall) so 30fps games still pace at 60Hz
		if(vkPtr)
			vkFlushPendingWork(this, *vkPtr);
		captured = captureVulkanFrame(video_, false);
		if(!captured)
			diagUnpresentedRuns++;
	}
	diagVkCaptureMsTotal += std::chrono::duration<double, std::milli>(
		std::chrono::steady_clock::now() - captureStart).count();
	if(captured == 2)
	{
		// ao-diag: direct GL texture already set as the
		// external image and presented by vkDirectHarvest.
		framePresented = true;
	}
	else if(captured == 1
		&& readbackBuffs[readbackIdx].size() == size_t(frameSize.x) * frameSize.y * 4)
	{
		if(video_.hasExternalImage())
			video_.setExternalImage({});
		PixmapView pix{{{frameSize}, PixelFmtRGBA8888},
			readbackBuffs[readbackIdx].data()};
		video_.startFrameWithFormat(taskCtx, pix);
		framePresented = true;
		if(video_.hasPendingCapture())
			video_.captureExternalFrame(taskCtx, pix);
	}
	else
	{
		diagVkUnchangedPresents++;
		video_.startUnchangedFrame(taskCtx);
	}
	if(hwFrameValid && vkPtr)
		vkPtr->syncIndex = (vkPtr->syncIndex + 1) % vkSyncSlots;
}

// ---- HW rendering ----

void N64System::setupHwContextInGL()
{
	// GL thread only
	diagBreadcrumb(this, "setupHw entering (GL thread)");
	auto version = (const char*)glGetString(GL_VERSION);
	log.info("GL version:{}", version ? version : "(null)");
	{
		auto *renderer = (const char*)glGetString(GL_RENDERER);
		auto *vendor = (const char*)glGetString(GL_VENDOR);
		std::snprintf(diagGlInfo, sizeof(diagGlInfo), "%s | %s | %s",
			version ? version : "?", renderer ? renderer : "?",
			vendor ? vendor : "?");
	}
	if(!version || !std::string_view{version}.contains("OpenGL ES 3"))
	{
		log.error("GLideN64 needs OpenGL ES 3, context is not ES3");
		hwFailed = true;
		return;
	}
	if(!hwFbo)
	{
		glGenFramebuffers(1, &hwFbo);
		glGenRenderbuffers(1, &hwDepthRb);
		glGenRenderbuffers(1, &hwColorRb);
	}
	glBindFramebuffer(GL_FRAMEBUFFER, hwFbo);
	// w-diag present mode 2: color renderbuffer instead of the
	// imagine texture as GLideN64's default-framebuffer color
	// attachment. Everything else (readback present, depth RB)
	// is identical to mode 0, isolating texture-attachment /
	// swizzle / sampler state on the blit target.
	if(diagPresentMode == 2)
	{
		glBindRenderbuffer(GL_RENDERBUFFER, hwColorRb);
		glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8,
			hwSize.x, hwSize.y);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER,
			GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, hwColorRb);
	}
	else
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			GL_TEXTURE_2D, hwTexture.texName(), 0);
	// GLideN64 does not write a meaningful alpha channel (N64
	// framebuffer alpha is unused), so the FBO alpha stays 0 and
	// the external texture composites as transparent/black on
	// the Android surface. Force sampled alpha to 1 via swizzle
	// instead of a per-frame alpha clear (g-diag crashed after
	// the first toast; the clear + stats readback added after
	// core.run are removed in h-diag to isolate that).
	if(diagPresentMode != 2)
	{
		glBindTexture(GL_TEXTURE_2D, hwTexture.texName());
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_ONE);
	}
	glBindRenderbuffer(GL_RENDERBUFFER, hwDepthRb);
	// t-diag: depth-only DEPTH_COMPONENT24, matching what the
	// core asked for (SET_HW_RENDER depth=true, stencil=false)
	// and GLideN64's own depth texture format
	// (depthInternalFormat = GL_DEPTH_COMPONENT24 in its GLES3
	// framebuffer formats). i-diag switched to packed
	// DEPTH24_STENCIL8 on a guess; depth blits/copies between
	// GLideN64's DEPTH_COMPONENT24 buffers and a
	// DEPTH24_STENCIL8 default framebuffer are format-mismatched
	// (GLES allows no conversion for depth blits), which matches
	// the glErr 502/506 in device reports and can leave depth
	// contents garbage so most geometry is depth-rejected --
	// the "mostly black, fragments only" picture on device.
	glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, hwSize.x, hwSize.y);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
		GL_RENDERBUFFER, hwDepthRb);
	auto status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	if(status != GL_FRAMEBUFFER_COMPLETE)
	{
		log.error("core FBO incomplete:{:X}", status);
		hwFailed = true;
		return;
	}
	glViewport(0, 0, hwSize.x, hwSize.y);
	glClearColor(0.f, 0.f, 0.f, 1.f);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	log.info("calling context_reset, FBO:{} tex:{} {}x{}",
		hwFbo, hwTexture.texName(), hwSize.x, hwSize.y);
	diagBreadcrumb(this, "setupHw FBO complete, context_reset entering");
	hwRender.context_reset();
	diagBreadcrumb(this, "context_reset returned");
	hwContextReady = true;
}

void N64System::destroyHwContextInGL(bool callContextDestroy)
{
	// GL thread only
	// n-diag: core GL state snapshot is meaningless after destroy
	coreGlStateValid = false;
	if(callContextDestroy && hwContextReady && hwRender.context_destroy)
	{
		log.info("calling context_destroy");
		hwRender.context_destroy();
	}
	hwContextReady = false;
	if(hwFbo)
	{
		glDeleteFramebuffers(1, &hwFbo);
		hwFbo = 0;
	}
	if(hwDepthRb)
	{
		glDeleteRenderbuffers(1, &hwDepthRb);
		hwDepthRb = 0;
	}
	if(hwColorRb)
	{
		glDeleteRenderbuffers(1, &hwColorRb);
		hwColorRb = 0;
	}
}

bool N64System::captureHwFrameIfNeeded(EmuVideo &video_)
{
	// GL thread, core FBO bound, after retro_run. Only called when
	// a screenshot/thumbnail capture is pending, so the readback
	// cost is paid on capture frames only. Rows are flipped into
	// top-first order for the pixmap; the capture itself is
	// delivered on the emu thread by the caller.
	if(hwFailed || !hwFbo)
		return false;
	// p-diag: capture into the buffer that was NOT last presented;
	// the presented one may still be read by EmuVideo's async
	// texture upload (pointer-only capture, MessageReplyMode::none)
	int idx = readbackIdx ^ 1;
	auto &readbackBuff = readbackBuffs[idx];
	readbackBuff.resize(size_t(hwSize.x) * hwSize.y * 4);
	// q-diag: p-diag sized this from the OLD buffer
	// (readbackBuffs[readbackIdx]), which is empty on the first
	// presented frame, so glReadPixels wrote a full frame into a
	// zero-size allocation -> signal 11 right after
	// "core.run frame 1 returned (GL)" on device.
	std::vector<uint8_t> flipped(readbackBuff.size());
	glBindFramebuffer(GL_FRAMEBUFFER, hwFbo);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(0, 0, hwSize.x, hwSize.y, GL_RGBA, GL_UNSIGNED_BYTE, flipped.data());
	size_t rowBytes = size_t(hwSize.x) * 4;
	for(int y = 0; y < hwSize.y; y++)
		std::memcpy(&readbackBuff[size_t(y) * rowBytes],
			&flipped[size_t(hwSize.y - 1 - y) * rowBytes], rowBytes);
	// N64 framebuffer alpha is meaningless and often 0; force
	// opaque so the readback presents instead of compositing black.
	// r-diag: also count near-black presented frames (blank-VI
	// black swaps from GLideN64 would show up here)
	size_t nonblack{};
	for(size_t i = 0; i + 3 < readbackBuff.size(); i += 4)
	{
		if(readbackBuff[i] | readbackBuff[i + 1] | readbackBuff[i + 2])
			nonblack++;
		readbackBuff[i + 3] = 0xFF;
	}
	bool nearBlack = nonblack * 100 < readbackBuff.size() / 4;
	// s-diag safety net, extended in t-diag: hold near-black
	// frames while the last presented frame had a picture, up to
	// 3 in a row. s-diag held only a single black frame, but the
	// device report (presented 892, near-black presented 329,
	// black held 135, dupe 0) shows blacks often arrive in runs
	// of 2-3 (blank VIs at 60Hz against 20-30fps rendering), so
	// the single-frame net caught only ~1/3 of them and the rest
	// still alternated on screen. A real fade to black is delayed
	// by at most 3 frames (50ms) before the 4th black presents.
	// Returning false makes the caller present the unchanged
	// previous frame; readbackIdx is left alone so the next
	// capture reuses this buffer slot.
	if(nearBlack)
	{
		blackStreak++;
		diagBlackStreakMax = std::max(diagBlackStreakMax, blackStreak);
	}
	else
		blackStreak = 0;
	if(nearBlack && lastPresentedNonblack && blackHeldStreak < 3)
	{
		blackHeldStreak++;
		diagBlackHeld++;
		(void)video_;
		return false;
	}
	blackHeldStreak = 0;
	lastPresentedNonblack = !nearBlack;
	diagPresentedFrames++;
	if(nearBlack)
		diagBlackFrames++;
	readbackIdx = idx;
	(void)video_;
	return true;
}

void N64System::ensureHwTexture(EmuVideo &video_)
{
	if(!hwTexture || hwSize != WSize{640, 480})
	{
		hwSize = {640, 480};
		Gfx::TextureConfig conf{{hwSize, PixelFmtRGBA8888}, Gfx::SamplerConfigs::noMipClamp};
		hwTexture = video_.renderer().makeTexture(conf);
		log.info("created core render texture {}x{}", hwSize.x, hwSize.y);
	}
}

void N64System::runCoreOnGLThread(EmuVideo &video_)
{
	// emu thread: prepare texture object (imagine posts its GL work
	// to the renderer thread), then run the core synchronously there.
	// retro_init/load_game ran on the loader thread; the core patch
	// (retro_thread = co_active() in retro_run) makes the coroutine
	// return to this GL thread instead of the loader thread's stale
	// libco context, which was the Diag 6/7 hang.
	auto &task = video_.renderer().task();
	rTask = &task;
	ensureHwTexture(video_);
	video_.setFormat({hwSize, PixelFmtRGBA8888}, taskCtx);

	// l-diag: read the FBO back every presented frame and present
	// through the software pixmap path (external-texture compositing
	// stayed black on the user's Mali-G57).
	// p-diag: do NOT setExternalImage(hwTexture) before the core run
	// any more. o-diag toggled external->pixmap every frame, so any
	// draw landing between the two showed the core FBO texture
	// directly (mid-render or just-cleared) alternating with the
	// readback frame -- the on-device flicker. The pixmap path is
	// now the only thing ever displayed. The magenta first frame
	// is also gone (picture confirmed in o-diag).
	bool captured{};
	bool firstFrame = diagFrameCount <= 1 && !coreStarted;
	hwFrameValid = false; // set by videoCallback during core.run
	task.runSync([this, &video_, &captured]()
	{
		// v-diag: localize glErr 502/506. The u stats sampled
		// glGetError only at stats time, so the error could have
		// come from the core, our restore, or the readback.
		auto noteGlError = [this](const char *stage)
		{
			auto err = glGetError();
			if(err != GL_NO_ERROR
				|| GlStateSave::lastErrorInfo.size())
				diagGlErrInfo = std::format(
					"frame {} stage:{} glErr:{:X} {}",
					diagFrameCount, stage, unsigned(err),
					GlStateSave::lastErrorInfo);
		};
		GlStateSave saved;
		saved.save();
		bool justSetupContext{};
		if(!hwContextReady && !hwFailed)
		{
			// context_reset must start from the neutral state
			// glsm's zeroed cache assumes, not imagine's UI state
			resetNeutralGlState();
			setupHwContextInGL();
			justSetupContext = hwContextReady;
		}
		if(!hwFailed)
		{
			// n-diag: restore the state the core left last time
			// (see enterCoreGlState); imagine's intervening draws
			// and our own state restore must not leak into glsm.
			// r-diag: do NOT override FBO/viewport/scissor/masks
			// after this (l-diag did): those writes desync
			// GLideN64's and glsm's state caches from the real
			// GL state, and cache-hit calls then get skipped
			// against the wrong state. The snapshot restore is
			// the whole isolation mechanism.
			enterCoreGlState(justSetupContext, diagGlStateRestore,
					diagIsolationMode, hwFbo, hwSize.x, hwSize.y);
			noteGlError("enterCore");
			// j-diag: bracket core.run itself on the GL
			// thread for the first frames, so a crash in
			// context_reset vs first core.run vs later
			// frames is distinguishable from the breadcrumb
			bool bracket = diagFrameCount <= 10
				|| diagFrameCount % 10 == 0;
			char buff[96];
			if(bracket)
			{
				std::snprintf(buff, sizeof(buff),
					"core.run frame %d entering (GL)", diagFrameCount);
				diagBreadcrumb(this, buff);
			}
			core.run();
			noteGlError("core.run");
			// r-diag: snapshot core-end GL state before any
			// frontend GL work below (readback binds hwFbo,
			// sets PACK_ALIGNMENT); see snapshotCoreGlState
			snapshotCoreGlState();
			noteGlError("snapshot");
			if(bracket)
			{
				std::snprintf(buff, sizeof(buff),
					"core.run frame %d returned (GL)", diagFrameCount);
				diagBreadcrumb(this, buff);
			}
			if(!hwFrameValid)
				diagUnpresentedRuns++;
			// p-diag: only read back/present when the core
			// actually presented this run (video_cb with
			// RETRO_HW_FRAME_BUFFER_VALID). On runs without a
			// present (VI blank / duped frame) the FBO may hold
			// a cleared or half-rendered image; presenting it
			// alternated black/partial frames with real ones.
			if(hwFrameValid)
			{
				// w-diag present mode 1 (external texture
				// direct): no per-frame readback; hwTexture
				// is shown as-is after the task. Readback
				// still runs on stats-sample frames and
				// when a screenshot/thumbnail is pending,
				// so reports keep nonblack% and captures
				// keep working. The near-black hold net
				// cannot run without readback, so blank-VI
				// blacks may show in this mode -- that is
				// expected; judge geometry only.
				bool sampleFrame = diagFrameCount == 10
					|| diagFrameCount == 30
					|| diagFrameCount % 60 == 0;
				if(diagPresentMode != 1 || sampleFrame
					|| video_.hasPendingCapture())
					captured = captureHwFrameIfNeeded(video_);
				else
					diagPresentedFrames++;
				noteGlError("readback");
				// u-diag: sample every 60 frames as well as the
				// early milestones, so the Mario opening scene is
				// captured even when it starts after frame 300.
				if(captured && (diagFrameCount == 10
					|| diagFrameCount == 30
					|| diagFrameCount % 60 == 0))
				{
					size_t nonblack{}, alphaZero{};
					for(size_t i = 0; i + 3 < readbackBuffs[readbackIdx].size(); i += 4)
					{
						if(readbackBuffs[readbackIdx][i] | readbackBuffs[readbackIdx][i + 1]
							| readbackBuffs[readbackIdx][i + 2])
							nonblack++;
					}
					// alpha was forced opaque above; sample the
					// raw FBO alpha separately via stats note
					size_t total = readbackBuffs[readbackIdx].size() / 4;
					int pct = total ? int(nonblack * 100 / total) : 0;
					// n/u-diag: record the GL state the core left
					// behind (from the snapshot taken immediately
					// after core.run, before readback), so a report
					// shows whether blend/cull/scissor/viewport,
					// depth, VAO, draw/read buffer selection, or a
					// GL error explains missing geometry.
					// t-diag: is our texture still the hwFbo color
					// attachment, or did the core swap it (then the
					// readback reads a different-sized image and
					// only fragments land in the 640x480 window)?
					GLint colorAtt{}, colorAttType{}, depthAtt{};
					GLint colorTexW{}, colorTexH{}, depthRbW{}, depthRbH{};
					GLenum fboStatus{};
					glBindFramebuffer(GL_FRAMEBUFFER, hwFbo);
					fboStatus = glCheckFramebufferStatus(GL_FRAMEBUFFER);
					// GLES has no texture-size query; hwTexture is
					// created at hwSize in ensureHwTexture
					colorTexW = hwSize.x;
					colorTexH = hwSize.y;
					glBindRenderbuffer(GL_RENDERBUFFER, hwDepthRb);
					glGetRenderbufferParameteriv(GL_RENDERBUFFER,
						GL_RENDERBUFFER_WIDTH, &depthRbW);
					glGetRenderbufferParameteriv(GL_RENDERBUFFER,
						GL_RENDERBUFFER_HEIGHT, &depthRbH);
					glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER,
						GL_COLOR_ATTACHMENT0,
						GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &colorAtt);
					glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER,
						GL_COLOR_ATTACHMENT0,
						GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &colorAttType);
					glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER,
						GL_DEPTH_ATTACHMENT,
						GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &depthAtt);
					auto capOn = [](GLenum cap)
					{
						for(int i = 0; i < GlStateSave::capCount; i++)
							if(GlStateSave::capList[i] == cap)
								return int(coreGlState.caps[i]);
						return -1;
					};
					std::snprintf(diagHwStats, sizeof(diagHwStats),
						"frame %d FBO %dx%d nonblack %d%% glErr:%X glRestore:%s speed:%.1f%% "
						"drawFbo:%d readFbo:%d hwFbo:%u drawBuf:%X readBuf:%X "
						"viewport:%d,%d,%d,%d scissor:%d,%d,%d,%d prog:%d vao:%d "
						"blend:%d depth:%d depthFunc:%X depthMask:%d cull:%d cullMode:%X frontFace:%X scissorTest:%d "
						"colorAtt:%d/%X hwTex:%u depthAtt:%d "
						"vidCb:%dx%d colorTex:%dx%d depthRb:%dx%d fboStatus:%X depthMode:%d presentMode:%d isolation:%d errStage:%s",
						diagFrameCount, hwSize.x, hwSize.y, pct,
						unsigned(glGetError()),
						diagGlStateRestore ? "on" : "off", diagSpeedPct,
						coreGlState.drawFbo, coreGlState.readFbo, hwFbo,
						unsigned(coreGlState.drawBufferCount ? coreGlState.drawBuffers[0] : 0),
						unsigned(coreGlState.readBuffer),
						coreGlState.viewport[0], coreGlState.viewport[1],
						coreGlState.viewport[2], coreGlState.viewport[3],
						coreGlState.scissor[0], coreGlState.scissor[1],
						coreGlState.scissor[2], coreGlState.scissor[3],
						coreGlState.program, coreGlState.vao,
						capOn(GL_BLEND), capOn(GL_DEPTH_TEST),
						unsigned(coreGlState.depthFunc),
						int(coreGlState.depthMask), capOn(GL_CULL_FACE),
						unsigned(coreGlState.cullMode),
						unsigned(coreGlState.frontFace),
						capOn(GL_SCISSOR_TEST),
						colorAtt, unsigned(colorAttType),
						hwTexture.texName(), depthAtt,
						hwFrameSize.x, hwFrameSize.y,
						colorTexW, colorTexH, depthRbW, depthRbH,
						unsigned(fboStatus), diagDepthMode, diagPresentMode, diagIsolationMode,
						diagGlErrInfo.size() ? diagGlErrInfo.c_str()
							: "(none)");
					if(diagFrameCount == 10 || diagFrameCount == 30
						|| diagFrameCount == 60 || diagFrameCount == 180
						|| diagFrameCount == 300 || diagFrameCount == 600)
						diagBreadcrumb(this, diagHwStats);
					// m-diag: do NOT toast from here. l-diag
					// posted "Diag L" from this GL thread at
					// frames 60/180/300, and runFrame then
					// immediately posted "Diag J: frame N OK"
					// for the same frame count, overwriting it
					// before it could be read (user: no Diag
					// display). Hand the result to the emu
					// thread, which toasts after the milestone
					// switch, and also paint the verdict into
					// the presented frame itself (below).
					// p-diag: stats go to breadcrumb/crash
					// report only; verdict strip + toast removed
					// (picture confirmed on device in o-diag)
					diagHwNonblackPct = pct;
					(void)alphaZero;
				}
			}
			// r-diag: core-end state was snapshotted right after
			// core.run (before readback); just put imagine's
			// state back here
			saved.restore();
			noteGlError("imagineRestore");
		}
		else
			saved.restore();
	});
	if(diagPresentMode == 1 && hwFrameValid)
	{
		// w-diag: present the core FBO texture directly.
		// Bounds flip V (bottom-left origin, as in
		// renderFramebuffer's external fallback).
		Gfx::TextureSpan span = hwTexture;
		span.bounds = {{0.f, 1.f}, {1.f, 0.f}};
		video_.setExternalImage(span);
		frameSize = hwSize;
		video_.startUnchangedFrame(taskCtx);
		framePresented = true;
	}
	else if(diagPresentMode != 1 && captured
		&& readbackBuffs[readbackIdx].size() == size_t(hwSize.x) * hwSize.y * 4)
	{
		if(video_.hasExternalImage())
			video_.setExternalImage({});
		frameSize = hwSize;
		PixmapView pix{{{hwSize}, PixelFmtRGBA8888}, readbackBuffs[readbackIdx].data()};
		video_.startFrameWithFormat(taskCtx, pix);
		framePresented = true;
	}
	else
		video_.startUnchangedFrame(taskCtx);
	if(firstFrame)
		log.info("diag F2: first GL core frame returned");
	if(captured && video_.hasPendingCapture())
	{
		PixmapView pix{{{hwSize}, PixelFmtRGBA8888}, readbackBuffs[readbackIdx].data()};
		video_.captureExternalFrame(taskCtx, pix);
	}
}

void N64System::runFrame(EmuSystemTaskContext taskCtx_, EmuVideo *video_, EmuAudio *audio_)
{
	gN64 = this;
	taskCtx = taskCtx_;
	video = video_;
	audio = audio_;
	framePresented = false;
	audioBuff.clear();
	auto workStart = std::chrono::steady_clock::now();
	if(gameLoaded)
	{
		// ak-diag: drawn-to-drawn frame interval on the
		// paraLLEl path. aj measured every runFrame start,
		// including catch-up skip frames inside the same vsync
		// callback (aj Mario: 2118 core frames, 912 presented),
		// and menu stops poisoned the averages. Skip frames are
		// counted separately; intervals over 50ms are excluded
		// from the trimmed stats and counted as stops.
		if(vkActive)
		{
			if(video_)
				diagVkDrawnFrames++;
			else
				diagVkSkipFrames++;
			if(video_)
			{
				// ar-diag (lightening): reuse the frame-start
				// timestamp instead of a second clock read.
				double nowSec = std::chrono::duration_cast<FloatSeconds>(
					workStart.time_since_epoch()).count();
				if(diagVkLastFrameStartSec > 0 && diagFrameCount > 60)
				{
					double intervalMs =
						(nowSec - diagVkLastFrameStartSec) * 1000.0;
					if(intervalMs > 0 && intervalMs < 250.0)
					{
						diagVkFrameIntervalCount++;
						diagVkFrameIntervalMsTotal += intervalMs;
						diagVkFrameIntervalMsSqTotal += intervalMs * intervalMs;
						diagVkFrameIntervalMsMax =
							std::max(diagVkFrameIntervalMsMax, intervalMs);
						if(intervalMs > 20.0)
							diagVkFrameIntervalOver20++;
						if(intervalMs > 25.0)
							diagVkFrameIntervalOver25++;
					}
					if(intervalMs > 0 && intervalMs <= 50.0)
					{
						diagVkIntervalTrimCount++;
						diagVkIntervalTrimMsTotal += intervalMs;
						diagVkIntervalTrimMsSqTotal += intervalMs * intervalMs;
						diagVkIntervalTrimMsMax =
							std::max(diagVkIntervalTrimMsMax, intervalMs);
						if(intervalMs > 20.0)
							diagVkIntervalTrimOver20++;
						if(intervalMs > 25.0)
							diagVkIntervalTrimOver25++;
						int bucket = intervalMs <= 17.0 ? 0
							: intervalMs <= 20.0 ? 1
							: intervalMs <= 25.0 ? 2
							: intervalMs <= 34.0 ? 3 : 4;
						diagVkIntervalHist[bucket]++;
					}
					else if(intervalMs > 50.0)
						diagVkIntervalExcluded++;
				}
				diagVkLastFrameStartSec = nowSec;
			}
		}
		diagFrameCount++;
		if(diagFrameCount == 1)
			log.info("diag F1: first frame, hwRender:{}", hwRenderRequested);
		if(diagFrameCount == 1)
			diagBreadcrumb(this, vkActive
				? "frame 1 entering paraLLEl core.run"
				: hwRenderRequested
					? "frame 1 entering GLideN64 core.run"
					: "frame 1 entering Angrylion core.run");
		if(vkActive && video_)
			runCoreVulkan(*video_);
		else if(hwRenderRequested && video_)
			runCoreOnGLThread(*video_);
		else
		{
			// az-diag: same breakdown on the Angrylion /
			// skip-frame path for comparison
			auto azStart = std::chrono::steady_clock::now();
			diagAzBegin(this);
			core.run();
			diagAzEnd(this, std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - azStart).count());
		}
		coreStarted = true;
		if(pendingAutostate.size())
		{
			// ax-diag: deferred autosave restore (see system.ccm).
			// One fresh-boot frame was presented; the restored
			// state takes over from the next frame.
			auto pending = std::move(pendingAutostate);
			pendingAutostate.clear();
			bool ok = coreStateOp(true, pending);
			diagAutostateSize = pending.size();
			if(ok) diagStateLoadOk++; else diagStateLoadFail++;
			diagAutostateStatus = ok ? "restored after first frame"
				: "restore FAILED after first frame (unserialize refused)";
			log.info("ax-diag: autostate {} ({} bytes, stateSize {})",
				ok ? "restored" : "restore failed", pending.size(),
				core.serialize_size());
			audioBuff.clear();
		}
		// i-diag: fine-grained milestones so the last blue toast
		// before a crash brackets the frame range; breadcrumb
		// file is updated every 10 frames for the next load.
		switch(diagFrameCount)
		{
			case 1:
				diagBreadcrumb(this, "frame 1 returned OK");
				break;
			case 10:
				diagBreadcrumb(this, "frame 10 returned OK");
				break;
			case 30:
				diagBreadcrumb(this, "frame 30 returned OK");
				break;
			case 60:
				diagBreadcrumb(this, "frame 60 returned OK");
				break;
			case 120:
				diagBreadcrumb(this, "frame 120 returned OK");
				break;
			case 180:
				diagBreadcrumb(this, "frame 180 returned OK");
				break;
			case 300:
				diagBreadcrumb(this, "frame 300 returned OK");
				break;
			case 600:
				diagBreadcrumb(this, "frame 600 returned OK");
				break;
			default:
				if(diagFrameCount % 60 == 0 && diagFrameCount < 600) // ak-diag: breadcrumb file IO throttle
				{
					char buff[64];
					std::snprintf(buff, sizeof(buff),
						"frame %d returned OK", diagFrameCount);
					diagBreadcrumb(this, buff);
				}
				break;
		}
		if(hwFailed && !hwFailNotified)
		{
			// e.g. GLES2-only device: say why the screen is black
			// and where the software renderer switch lives
			hwFailNotified = true;
			postMessageAsync(this, 8, true,
				vkActive ? "paraLLEl-RDP (Vulkan) failed; switch Renderer to Angrylion and reload" : "Renderer failed; switch Renderer to Angrylion and reload");
		}
		// u-diag: effective speed and audio production. The core
		// sample rate is fixed 44100Hz and AppMeta forces the
		// frontend to 44100Hz, so distortion is more likely speed
		// below 100% (audio underproduction/underrun) or bursty
		// delivery than a rate mismatch. Measure both.
		{
			int audioFrames = int(audioBuff.size() / 2);
			diagAudioFramesLast = audioFrames;
			diagAudioFramesMax = std::max(diagAudioFramesMax, audioFrames);
			if(audioFrames == 0)
			{
				diagAudioZeroRuns++;
				if(diagFrameCount > 120)
					diagAudioZeroRunsLate++;
			}
			// v-diag: clipping in core output?
			// ar-diag (lightening): sample every 8th sample
			// for the diag peak/clip stats instead of scanning
			// the whole chunk on the emu thread every frame.
			for(size_t i = 0; i < audioBuff.size(); i += 8)
			{
				int v = std::abs(int(audioBuff[i]));
				diagAudioPeak = std::max(diagAudioPeak, v);
				if(v >= 32760)
					diagAudioClippedSamples++;
			}
			if(audio_)
			{
				auto capacity = audio_->framesCapacity();
				diagAudioBufferCapacityFrames = int(capacity);
				if(capacity)
				{
					int fillPct = int(audio_->framesWritten() * 100 / capacity);
					diagAudioBufferFillMaxPct = std::max(
						diagAudioBufferFillMaxPct, fillPct);
					diagAudioBufferFillLastPct = fillPct;
					// ar-diag: fill minimum after startup is
					// the underrun-risk gauge (0% = starved).
					if(diagFrameCount > 120)
						diagAudioBufferFillMinPct =
							diagAudioBufferFillMinPct < 0 ? fillPct
							: std::min(diagAudioBufferFillMinPct, fillPct);
				}
			}
			diagAudioFramesTotal += audioFrames;
			diagSessionGlStateRestore = diagGlStateRestore;
			// ar-diag (lightening): frame-start timestamp
			// is close enough for the 1s speed window and
			// saves a clock read per frame.
			double nowSec = std::chrono::duration_cast<FloatSeconds>(
				workStart.time_since_epoch()).count();
			if(diagSessionStartSec == 0)
			{
				diagSessionStartSec = nowSec;
				diagWindowStartSec = nowSec;
			}
			else
			{
				diagWindowFrames++;
				diagWindowAudioFrames += audioFrames;
				double windowElapsed = nowSec - diagWindowStartSec;
				if(windowElapsed >= 1.0 && diagWindowFrames > 0)
				{
					diagSpeedFps = diagWindowFrames / windowElapsed;
					diagSpeedPct = fps > 0 ? diagSpeedFps * 100.0 / fps : 0;
					diagAudioFramesPerSec =
						double(diagWindowAudioFrames) / windowElapsed;
					diagWindowStartSec = nowSec;
					diagWindowFrames = 0;
					diagWindowAudioFrames = 0;
				}
				diagSessionElapsedSec = nowSec - diagSessionStartSec;
				if(diagSessionElapsedSec > 0.5)
				{
					diagSessionFps = std::max(diagFrameCount - 1, 0)
						/ diagSessionElapsedSec;
					diagSessionSpeedPct = fps > 0
						? diagSessionFps * 100.0 / fps : 0;
					diagSessionAudioFramesPerSec =
						double(diagAudioFramesTotal) / diagSessionElapsedSec;
				}
			}
			// ak-diag: was every 60 frames (file write+rename
			// on the emu thread once a second); 600 is plenty
			// for crash preservation.
		}
		// flush audio produced by the core (buffered in callbacks so
		// EmuAudio is only written from the emu thread)
		// w-diag: at ~101% speed the ring buffer sits near full
		// (fill max 78-97% in v reports); when a chunk does not
		// fit, EmuAudio::writeFrames thins the WHOLE chunk by
		// nearest-neighbour resampling, which is audible as
		// distortion. Drop the oldest excess frames instead so
		// what is written plays at correct pitch; the splice is
		// ~1% of frames at this overproduction rate.
		auto audioFlushStart = std::chrono::steady_clock::now();
		if(audio_ && audioBuff.size())
		{
			size_t frames = audioBuff.size() / 2;
			// as-diag: dynamic rate control. ar report (Mario
			// Story OP): buffer fill max 93%, last 72%, 87
			// overrun splices in 34s at ~100.8% speed -- the
			// ring sits near full and every overflow joins
			// waveforms at a splice, audible as a small pop
			// at sound onsets. Instead of burst-dropping,
			// resample each chunk by a fill-error ratio
			// (target 45% of capacity, gain 0.03, clamped to
			// -1.6%/+1.2%, smoothed) with endpoint-preserving
			// linear interpolation, so chunk boundaries stay
			// continuous and the buffer is steered away from
			// both overflow and starvation. Pitch shift is
			// at most ~1.6% only while fill is extreme; in
			// steady state it equals the production/playback
			// mismatch (~0.8% here). Skipped in FF, where
			// EmuAudio thinning already governs the rate.
			if(diagFrameCount > 120 && frames >= 64
				&& diagSpeedPct <= 110.)
			{
				auto capacity = audio_->framesCapacity();
				if(capacity)
				{
					double fillRatio = double(audio_->framesWritten())
						/ double(capacity);
					double target = 1. - 0.03 * (fillRatio - 0.45);
					target = std::clamp(target, 0.984, 1.012);
					audioDrcRatio += (target - audioDrcRatio) * 0.05;
					size_t outFrames = size_t(std::llround(
						double(frames) * audioDrcRatio));
					if(outFrames >= 2 && outFrames != frames)
					{
						audioDrcBuff.resize(outFrames * 2);
						double step = double(frames - 1)
							/ double(outFrames - 1);
						for(size_t i = 0; i < outFrames; i++)
						{
							double pos = double(i) * step;
							size_t i0 = size_t(pos);
							size_t i1 = std::min(i0 + 1, frames - 1);
							float frac = float(pos - double(i0));
							for(int ch = 0; ch < 2; ch++)
							{
								float a = audioBuff[i0 * 2 + ch];
								float b = audioBuff[i1 * 2 + ch];
								audioDrcBuff[i * 2 + ch] =
									int16_t(a + (b - a) * frac);
							}
						}
						audioBuff.swap(audioDrcBuff);
						diagAudioDrcChunks++;
						diagAudioDrcFramesDelta +=
							(long long)outFrames - (long long)frames;
						int permille = int(audioDrcRatio * 1000.);
						diagAudioDrcRatioMinPermille = std::min(
							diagAudioDrcRatioMinPermille, permille);
						diagAudioDrcRatioMaxPermille = std::max(
							diagAudioDrcRatioMaxPermille, permille);
						frames = outFrames;
					}
				}
			}
			size_t freeFrames = audio_->framesFree();
			// ar-diag: audio pop guard. Two discontinuity
			// sources were audible as "butsu" pops:
			// (1) overrun splice (below): dropping the oldest
			// excess joins unrelated waveforms hard.
			// Crossfade the kept head with the dropped
			// segment's continuation (the audio that would
			// have followed the previous chunk) over up to
			// 128 frames (~2.9ms) so the join is smooth.
			// (2) underrun resume: buffer empty before this
			// write after startup means a starvation gap was
			// likely just played as silence; fade the head
			// in from 0 over 128 frames instead of resuming
			// at full amplitude. Neither changes pitch or
			// timing; both are counted in the report.
			bool starved = diagFrameCount > 120 && audioPrevValid
				&& audio_->framesWritten() == 0;
			if(starved)
				diagAudioUnderrunSuspects++;
			if(freeFrames && frames > freeFrames)
			{
				size_t drop = frames - freeFrames;
				diagAudioOverrunWrites++;
				diagAudioDroppedFrames += (long long)drop;
				size_t fade = std::min({size_t(256), drop, freeFrames}); // as-diag: 128 -> 256
				for(size_t i = 0; i < fade; i++)
				{
					float t = float(i + 1) / float(fade + 1);
					for(int ch = 0; ch < 2; ch++)
					{
						float cont = audioBuff[i * 2 + ch];
						float kept = audioBuff[(drop + i) * 2 + ch];
						audioBuff[(drop + i) * 2 + ch] =
							int16_t(cont * (1.f - t) + kept * t);
					}
				}
				if(fade)
					diagAudioSpliceFades++;
				audioPrevSample[0] = audioBuff[(frames - 1) * 2];
				audioPrevSample[1] = audioBuff[(frames - 1) * 2 + 1];
				audioPrevValid = true;
				audio_->writeFrames(
					audioBuff.data() + drop * 2, freeFrames);
			}
			else
			{
				if(starved)
				{
					size_t fade = std::min(size_t(256), frames); // as-diag: 128 -> 256
					for(size_t i = 0; i < fade; i++)
					{
						float t = float(i + 1) / float(fade + 1);
						audioBuff[i * 2] = int16_t(audioBuff[i * 2] * t);
						audioBuff[i * 2 + 1] = int16_t(audioBuff[i * 2 + 1] * t);
					}
				}
				audioPrevSample[0] = audioBuff[(frames - 1) * 2];
				audioPrevSample[1] = audioBuff[(frames - 1) * 2 + 1];
				audioPrevValid = true;
				audio_->writeFrames(audioBuff.data(), frames);
			}
		}
		else if(audio_ && diagFrameCount > 120 && audioPrevValid
			&& diagSpeedPct > 0 && diagSpeedPct <= 105.0
			&& audio_->framesWritten() < 368)
		{
			// ar-diag: zero-audio run while the ring is nearly
			// empty (speed dip): insert a half frame of
			// silence decaying from the last sample instead
			// of letting the stream underrun into its
			// BUFFER/refill state, whose gap + resume is the
			// louder pop. Skipped during FF (speed > 105%),
			// where thinning already governs the rate.
			static int16_t silence[368 * 2];
			for(size_t i = 0; i < 368; i++)
			{
				float t = 1.f - float(i + 1) / 369.f;
				silence[i * 2] = int16_t(audioPrevSample[0] * t);
				silence[i * 2 + 1] = int16_t(audioPrevSample[1] * t);
			}
			audio_->writeFrames(silence, 368);
			diagAudioSilenceInserted++;
			audioPrevSample[0] = audioPrevSample[1] = 0;
		}
		if(vkActive)
		{
			double flushMs = std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - audioFlushStart).count();
			diagVkAudioFlushMsTotal += flushMs;
			diagVkAudioFlushMsMax = std::max(diagVkAudioFlushMsMax, flushMs);
		}
		for(int player = 0; player < 2; player++)
			for(int i = 0; i < 14; i++)
				if(latchPolls[player][i] && --latchPolls[player][i] == 0)
					latchedBits[player] &= ~(1u << i);
		if(saveLoaded && saveSnapshot.size() && diagFrameCount % 15 == 0) // ak-diag: memcmp throttle
		{
			auto size = core.get_memory_size(RETRO_MEMORY_SAVE_RAM);
			auto *data = (uint8_t*)core.get_memory_data(RETRO_MEMORY_SAVE_RAM);
			if(data && size == saveSnapshot.size()
				&& std::memcmp(data, saveSnapshot.data(), size) != 0)
			{
				saveSnapshot.assign(data, data + size);
				onBackupMemoryWritten();
			}
		}
	}
	if(video_ && !framePresented)
		video_->startUnchangedFrame(taskCtx);
	if(vkActive && gameLoaded)
	{
		double workMs = std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - workStart).count();
		if(workMs <= 50.0)
		{
			diagVkWorkTrimCount++;
			diagVkWorkTrimMsTotal += workMs;
			diagVkWorkTrimMsSqTotal += workMs * workMs;
			diagVkWorkTrimMsMax = std::max(diagVkWorkTrimMsMax, workMs);
		}
		else
			diagVkWorkExcluded++;
	}
	video = nullptr;
	audio = nullptr;
}

void N64System::renderFramebuffer(EmuVideo &video_)
{
	rTask = &video_.renderer().task();
	if(vkActive)
	{
		// ao-diag: last direct-presented GL texture, if any
		if(auto *vkPtr = vkOf(this);
			vkPtr && vkPtr->directReady && vkPtr->directPresentedSlot >= 0)
		{
			auto &slot = vkPtr->direct[vkPtr->directPresentedSlot];
			Gfx::TextureSpan span = slot.glTexture;
			video_.setFormat({{vkPtr->directW, vkPtr->directH},
				PixelFmtRGBA8888}, {});
			video_.setExternalImage(span);
			video_.startUnchangedFrame({});
			return;
		}
		// af-diag: last Vulkan readback frame, software pixmap
		if(readbackBuffs[readbackIdx].size()
			== size_t(frameSize.x) * frameSize.y * 4
			&& frameSize.x > 0 && frameSize.y > 0)
		{
			if(video_.hasExternalImage())
				video_.setExternalImage({});
			PixmapView pix{{{frameSize}, PixelFmtRGBA8888},
				readbackBuffs[readbackIdx].data()};
			video_.startFrameWithFormat({}, pix);
		}
		else
			video_.startUnchangedFrame({});
		return;
	}
	if(hwRenderRequested && hwTexture)
	{
		if(diagPresentMode == 1)
		{
			Gfx::TextureSpan span = hwTexture;
			span.bounds = {{0.f, 1.f}, {1.f, 0.f}};
			video_.setExternalImage(span);
			video_.setFormat({hwSize, PixelFmtRGBA8888}, {});
			video_.startUnchangedFrame({});
			return;
		}
		if(readbackBuffs[readbackIdx].size() == size_t(hwSize.x) * hwSize.y * 4)
		{
			if(video_.hasExternalImage())
				video_.setExternalImage({});
			PixmapView pix{{{hwSize}, PixelFmtRGBA8888}, readbackBuffs[readbackIdx].data()};
			video_.startFrameWithFormat({}, pix);
			return;
		}
		Gfx::TextureSpan span = hwTexture;
		span.bounds = {{0.f, 1.f}, {1.f, 0.f}};
		video_.setExternalImage(span);
		video_.setFormat({hwSize, PixelFmtRGBA8888}, {});
		video_.startUnchangedFrame({});
		return;
	}
	if(pixelFormat == RETRO_PIXEL_FORMAT_RGB565)
	{
		PixmapView pix{{{frameSize}, PixelFmtRGB565},
			reinterpret_cast<uint16_t*>(frameBuff.data()), {maxFrameW, PixmapUnits::PIXEL}};
		video_.startFrameWithFormat({}, pix);
	}
	else
	{
		PixmapView pix{{{frameSize}, PixelFmtRGBA8888}, frameBuff.data(), {maxFrameW, PixmapUnits::PIXEL}};
		video_.startFrameWithFormat({}, pix);
	}
}

void N64System::reset(EmuApp &, ResetMode)
{
	if(!gameLoaded)
		return;
	if(hwRenderRequested && !vkActive)
	{
		auto &appVideo = EmuApp::get(appContext()).video;
		if(appVideo.hasRendererTask())
		{
			ensureHwTexture(appVideo);
			rTask = &appVideo.renderer().task();
			rTask->runSync([this]()
			{
				GlStateSave saved;
				saved.save();
				bool justSetupContext{};
				if(!hwContextReady && !hwFailed)
				{
					resetNeutralGlState();
					setupHwContextInGL();
					justSetupContext = hwContextReady;
				}
				if(!hwFailed)
				{
					// r-diag: no FBO/viewport overrides after
					// enter (cache desync, see runCoreOnGLThread)
					enterCoreGlState(justSetupContext, diagGlStateRestore,
					diagIsolationMode, hwFbo, hwSize.x, hwSize.y);
					core.reset();
					leaveCoreGlState(saved);
				}
				else
					saved.restore();
			});
			return;
		}
	}
	core.reset();
}

bool N64System::coreStateOp(bool isLoad, std::span<uint8_t> buff)
{
	// serialize/unserialize switch to the game coroutine and, with
	// GLideN64, issue GL calls, so they belong on the GL thread with
	// the context set up -- including the autosave load/save that
	// runs before the first frame. The core also refuses state ops
	// until retro_run has run once (initializing flag), so run one
	// frame first in that case; an autosave restore overwrites the
	// result anyway.
	if(!coreStarted)
	{
		// e-diag/fix: do not run the core from the autosave path
		// before the first presented frame. In c/d builds the
		// launch-time autosave save ran context_reset + core.run +
		// serialize on the GL thread while the UI thread blocked
		// in runSync, and the screen never left Diag 6/7.
		// Refusing here is caught by AutosaveManager; the first
		// regular frame then starts the core, and later autosaves
		// (coreStarted) work as before.
		log.info("diag F0: autosave {} skipped (core not started)",
			isLoad ? "load" : "save");
		return false;
	}
	bool ok{};
	diagBreadcrumb(this, isLoad ? "state load (unserialize) entering"
		: "state save (serialize) entering");
	// af-diag: paraLLEl serialize runs on the emu thread like
	// Angrylion (no GL context involved)
	if(hwRenderRequested && !vkActive)
	{
		auto &appVideo = EmuApp::get(appContext()).video;
		if(!appVideo.hasRendererTask())
			return false;
		ensureHwTexture(appVideo);
		rTask = &appVideo.renderer().task();
		rTask->runSync([&]()
		{
			GlStateSave saved;
			saved.save();
			bool justSetupContext{};
			if(!hwContextReady && !hwFailed)
			{
				resetNeutralGlState();
				setupHwContextInGL();
				justSetupContext = hwContextReady;
			}
			if(!hwFailed)
			{
				// r-diag: no FBO/viewport overrides after enter
				enterCoreGlState(justSetupContext, diagGlStateRestore,
					diagIsolationMode, hwFbo, hwSize.x, hwSize.y);
				ok = isLoad ? core.unserialize(buff.data(), buff.size())
					: core.serialize(buff.data(), buff.size());
				leaveCoreGlState(saved);
			}
			else
				saved.restore();
		});
	}
	else
	{
		ok = isLoad ? core.unserialize(buff.data(), buff.size())
			: core.serialize(buff.data(), buff.size());
	}
	audioBuff.clear(); // frame run above was not presented
	diagBreadcrumb(this, isLoad ? "state load returned"
		: "state save returned");
	return ok;
}

void N64System::closeSystem()
{
	diagBreadcrumb(this, "closeSystem entering");
	if(gameLoaded)
	{
		if(vkActive)
		{
			// ao-diag: drop the direct external image before
			// its slot textures are destroyed in teardown
			if(auto &appVideo = EmuApp::get(appContext()).video;
				appVideo.hasExternalImage())
				appVideo.setExternalImage({});
			// af-diag: context_destroy (paraLLEl deinit) ->
			// unload -> deinit -> frontend Vulkan teardown
			// (destroy_device, device, instance), all on the
			// emu thread; no GL involvement.
			diagBreadcrumb(this, "paraLLEl close: context_destroy entering");
			if(hwRender.context_destroy)
				hwRender.context_destroy();
			diagBreadcrumb(this, "paraLLEl close: unload/deinit entering");
			core.unload_game();
			core.deinit();
			destroyVulkanContextForDiag();
			diagBreadcrumb(this, "paraLLEl close: Vulkan teardown done");
		}
		else
		{
			// context_destroy + unload + deinit on the GL thread when HW
			// rendering was active: deinit stops the emu thread, which
			// may issue final GL calls during gfx plugin shutdown
			auto shutdown = [this]()
			{
				if(hwContextReady)
					destroyHwContextInGL(true);
				core.unload_game();
				core.deinit();
			};
			if(hwContextReady && rTask)
				rTask->runSync(shutdown);
			else
				shutdown();
		}
		coreInited = false;
		gameLoaded = false;
		hwRenderRequested = false;
		hwContextReady = false;
		vkActive = false;
	}
	pendingAutostate.clear();
	saveIO = {};
	saveLoaded = false;
	saveSnapshot.clear();
	clearInputBuffers();
	diagBreadcrumb(this, "clean close");
}

FS::FileString N64System::stateFilename(int slot, std::string_view name) const
{
	return format<FS::FileString>("{}.0{}.sta", name, saveSlotCharUpper(slot));
}

size_t N64System::stateSize()
{
	return gameLoaded ? core.serialize_size() : 0;
}

void N64System::readState(EmuApp&, std::span<uint8_t> buff)
{
	if(!gameLoaded)
		throw std::runtime_error("Invalid state data");
	if(!coreStarted)
	{
		// ax-diag: launch-time autosave restore. The core refuses
		// unserialize before the first retro_run, and refusing
		// here made autostate never restore (error toast, fresh
		// boot, close-save overwrote the slot). Defer instead.
		pendingAutostate.assign(buff.begin(), buff.end());
		diagAutostateSize = buff.size();
		diagAutostateStatus = "deferred to first frame";
		log.info("ax-diag: autostate restore deferred ({} bytes)", buff.size());
		return;
	}
	if(!coreStateOp(true, buff))
	{
		diagStateLoadFail++;
		diagAutostateStatus = "load FAILED (unserialize refused)";
		diagAutostateSize = buff.size();
		throw std::runtime_error("Invalid state data");
	}
	diagStateLoadOk++;
	diagAutostateStatus = "loaded";
	diagAutostateSize = buff.size();
}

size_t N64System::writeState(std::span<uint8_t> buff, SaveStateFlags)
{
	if(!gameLoaded)
		throw std::runtime_error("Failed to write state");
	if(!coreStarted)
	{
		// ax-diag: launch-time autosave creation (no state file
		// yet). Serialize refuses before the first retro_run;
		// throwing here showed an error toast on every first
		// launch. Return 0 so an empty placeholder is written;
		// the close/timer autosave later writes the real state.
		diagAutostateStatus = "initial creation deferred (empty placeholder)";
		log.info("ax-diag: initial autosave creation deferred");
		return 0;
	}
	if(!coreStateOp(false, buff))
	{
		diagStateSaveFail++;
		diagAutostateStatus = "save FAILED (serialize refused)";
		diagAutostateSize = buff.size();
		throw std::runtime_error("Failed to write state");
	}
	diagStateSaveOk++;
	diagAutostateStatus = "saved";
	diagAutostateSize = buff.size();
	return buff.size();
}

// ---- SAVE_RAM (.srm) ----

void N64System::loadBackupMemory(EmuApp &app)
{
	if(!gameLoaded)
	{
		log.warn("loadBackupMemory before game load, skipped");
		return;
	}
	auto size = core.get_memory_size(RETRO_MEMORY_SAVE_RAM);
	auto *data = (uint8_t*)core.get_memory_data(RETRO_MEMORY_SAVE_RAM);
	if(!size || !data)
	{
		log.error("SAVE_RAM unavailable (size:{})", size);
		return;
	}
	log.info("loading save RAM, {} bytes", size);
	saveIO = {};
	app.setupStaticBackupMemoryFile(saveIO, ".srm", size, 0);
	if(!saveIO)
	{
		log.error("failed opening .srm file");
		saveLoaded = false;
		return;
	}
	std::vector<uint8_t> fileData(size);
	auto readBytes = saveIO.read(std::span{fileData}, 0);
	// The core formats saved_memory (SRAM/EEPROM/FlashRAM/mempaks)
	// at load. A new .srm is zero-filled; only adopt the file when
	// it is not all zeros, otherwise keep the formatted state and
	// write it out (same trap as the PS memory card).
	bool allZero = readBytes.bytes != ssize_t(size)
		|| std::ranges::all_of(fileData, [](uint8_t b) { return b == 0; });
	if(!allZero)
	{
		std::memcpy(data, fileData.data(), size);
		log.info("save RAM loaded from file");
	}
	else
	{
		log.warn("save RAM file is new/empty, using core-formatted state");
		auto written = saveIO.write(std::span{data, size}, 0);
		if(written.bytes != ssize_t(size))
			log.error("failed writing formatted save RAM:{}", written.bytes);
	}
	saveSnapshot.assign(data, data + size);
	saveLoaded = true;
}

void N64System::onFlushBackupMemory(EmuApp &, BackupMemoryDirtyFlags)
{
	if(!gameLoaded || !saveIO)
		return;
	auto size = core.get_memory_size(RETRO_MEMORY_SAVE_RAM);
	auto *data = (uint8_t*)core.get_memory_data(RETRO_MEMORY_SAVE_RAM);
	if(!size || !data)
		return;
	auto written = saveIO.write(std::span{data, size}, 0);
	if(written.bytes != ssize_t(size))
		log.error("save RAM write failed:{} of {}", written.bytes, size);
	else
		log.info("saved save RAM, {} bytes", size);
	saveSnapshot.assign(data, data + size);
}

WallClockTimePoint N64System::backupMemoryLastWriteTime(const EmuApp &app) const
{
	return appContext().fileUriLastWriteTime(app.contentSaveFilePath(".srm").c_str());
}

void N64System::configAudioRate(FrameRate, int)
{
	// core outputs 44100Hz; forcedSoundRate handles the rest
}

void N64System::onOptionsLoaded()
{
	// an-diag: one-time touch layout migration. Runs after the
	// config file is read and before the window/vController
	// configure step, so resetting the groups here leaves them
	// unpositioned and configure() applies the current default
	// order/positions (landscape and portrait). Button size and
	// alpha are separate options and are preserved.
	if(touchLayoutVersion < 1)
	{
		EmuApp::get(appContext()).defaultVController().resetEmulatedDeviceGroups();
		touchLayoutVersion = 1;
	}
	// aq-diag: the FF/Rewind UI button stays in its default
	// top-left corner (user decision: do not move FF); instead
	// the whole landscape gamepad stack (both sides, portrait
	// untouched) shifts down a little so L/Z clear the FF
	// button. Row gaps are preserved; the bottom row had
	// ~5mm of visual padding, so ~3mm down still fits.
	// One-time migration; later user customisation is kept.
	// Devices that ran ap have the FF group at top-centre
	// (CT2DO, x=-160): put it back to the corner. Only that
	// exact ap position is restored, so a user-moved FF
	// button elsewhere is left alone.
	if(touchLayoutVersion < 3)
	{
		auto &vController = EmuApp::get(appContext()).defaultVController();
		for(auto &e : vController.guiElements())
		{
			if(e.layoutPos[0].origin == CT2DO && e.layoutPos[0].pos.x == -160)
				e.layoutPos[0] = {LT2DO,
					{72, e.layoutPos[1].pos.y > 0 ? int(e.layoutPos[1].pos.y) : 72}};
		}
		// Offset from the saved landscape positions themselves
		// (no window yet, so no mm->px conversion): the topmost
		// side element centre sits ~60mm above the bottom edge,
		// so 1/20 of that is ~3mm at any resolution/density.
		int topmostY{};
		bool hasSavedPositions{};
		for(auto &e : vController.deviceElements())
		{
			if((e.layoutOrigin() == LB2DO || e.layoutOrigin() == RB2DO)
				&& e.layoutPos[0].pos.x != -1)
			{
				hasSavedPositions = true;
				topmostY = std::min(topmostY, int(e.layoutPos[0].pos.y));
			}
		}
		if(hasSavedPositions)
		{
			int offset = std::clamp(-topmostY / 20, 16, 80);
			for(auto &e : vController.deviceElements())
			{
				if((e.layoutOrigin() == LB2DO || e.layoutOrigin() == RB2DO)
					&& e.layoutPos[0].pos.x != -1)
					e.layoutPos[0].pos.y = int16_t(e.layoutPos[0].pos.y + offset);
			}
			touchLayoutVersion = 3;
		}
		else
		{
			// Fresh install / just-reset groups: positions are
			// computed later in configure(), after this hook.
			// Stay at 2 so the shift applies on the next launch
			// once the default positions have been saved.
			touchLayoutVersion = 2;
		}
	}
	// at-diag: user asked for the landscape L/R/Z buttons a
	// little lower still (aq already lowered the whole stack).
	// Shift only the shoulder groups (all buttons L/R/Z, so a
	// user-merged group with other buttons is left alone) in
	// the landscape layout (layoutPos[0], LB/RB origin);
	// portrait (layoutPos[1]) is untouched. One-time
	// migration; later user customisation is kept.
	if(touchLayoutVersion < 4)
	{
		auto &vController = EmuApp::get(appContext()).defaultVController();
		int topmostY{};
		bool hasShoulderGroups{};
		bool hasSavedPositions{};
		for(auto &e : vController.deviceElements())
		{
			if((e.layoutOrigin() == LB2DO || e.layoutOrigin() == RB2DO)
				&& e.layoutPos[0].pos.x != -1)
			{
				hasSavedPositions = true;
				topmostY = std::min(topmostY, int(e.layoutPos[0].pos.y));
			}
		}
		for(auto &e : vController.deviceElements())
		{
			auto buttons = e.buttons();
			bool shoulderOnly = !buttons.empty()
				&& std::ranges::all_of(buttons, [](const auto &b)
				{
					return !b.key.isAppKey()
						&& (b.key[0] == KeyCode(N64Key::L)
							|| b.key[0] == KeyCode(N64Key::R)
							|| b.key[0] == KeyCode(N64Key::Z));
				});
			if(!shoulderOnly)
				continue;
			hasShoulderGroups = true;
			if(hasSavedPositions
				&& (e.layoutOrigin() == LB2DO || e.layoutOrigin() == RB2DO)
				&& e.layoutPos[0].pos.x != -1)
			{
				// ~2mm: aq used topmost/20 for ~3mm.
				int offset = std::clamp(-topmostY / 28, 12, 56);
				e.layoutPos[0].pos.y = int16_t(e.layoutPos[0].pos.y + offset);
			}
		}
		if(hasSavedPositions || !hasShoulderGroups)
			touchLayoutVersion = 4;
		// else: fresh install / just-reset groups; positions
		// are computed later in configure(). Leave the
		// version as-is so the shift applies on a later
		// launch once default positions have been saved.
	}
	// au-diag: fine balance pass (user request). Landscape
	// L/R/Z go ~1mm lower again (at lowered them ~2mm; FF
	// still overlapped), the C diamond spacing narrows a
	// little, and A/B take the real pad's diagonal relation
	// (B upper-left, A lower-right) instead of sitting flat.
	// The narrower C diamond shrinks ~2mm in both dimensions
	// around its centre, which reopens the gap the lower
	// shoulders close; the A/B group centre shifts up a
	// little in landscape so the taller diagonal group does
	// not push A into the bottom edge. Group spacing/stagger
	// are shared between orientations, so the C narrowing
	// and A/B diagonal also show in portrait; positions
	// there are untouched. Only untouched defaults are
	// changed (spacing 2mm, flat stagger), so user
	// customisation is preserved. One-time migration.
	if(touchLayoutVersion < 5)
	{
		auto &vController = EmuApp::get(appContext()).defaultVController();
		int topmostY{};
		bool hasShoulderGroups{};
		bool hasSavedPositions{};
		for(auto &e : vController.deviceElements())
		{
			if((e.layoutOrigin() == LB2DO || e.layoutOrigin() == RB2DO)
				&& e.layoutPos[0].pos.x != -1)
			{
				hasSavedPositions = true;
				topmostY = std::min(topmostY, int(e.layoutPos[0].pos.y));
			}
		}
		// aq used topmost/20 for ~3mm, so /60 is ~1mm.
		int shoulderOffset = std::clamp(-topmostY / 60, 6, 28);
		int abUpOffset = std::clamp(-topmostY / 40, 8, 42); // ~1.5mm
		for(auto &e : vController.deviceElements())
		{
			auto buttons = e.buttons();
			if(buttons.empty())
				continue;
			auto allKeys = [&](auto... keys)
			{
				return std::ranges::all_of(buttons, [&](const auto &b)
				{
					return !b.key.isAppKey()
						&& ((b.key[0] == KeyCode(keys)) || ...);
				});
			};
			bool landscapeSaved = hasSavedPositions
				&& (e.layoutOrigin() == LB2DO || e.layoutOrigin() == RB2DO)
				&& e.layoutPos[0].pos.x != -1;
			if(allKeys(N64Key::L, N64Key::R, N64Key::Z))
			{
				hasShoulderGroups = true;
				if(landscapeSaved)
					e.layoutPos[0].pos.y = int16_t(e.layoutPos[0].pos.y + shoulderOffset);
			}
			else if(allKeys(N64Key::CUp, N64Key::CRight, N64Key::CDown, N64Key::CLeft))
			{
				// Narrow the diamond a little: 2mm -> 1mm
				// spacing, only if still at the default.
				if(auto *grp = e.buttonGroup(); grp && grp->spacing() == 2)
					grp->layout.spacingMM = 1;
			}
			else if(allKeys(N64Key::A, N64Key::B) && buttons.size() == 2)
			{
				// Real pad relation: B upper-left, A
				// lower-right. Buttons are ordered B, A;
				// stagger type 1 drops the second button
				// by half a button height. Only if the
				// group is still flat (default stagger).
				if(auto *grp = e.buttonGroup(); grp && grp->stagger() == 2
					&& buttons[0].key[0] == KeyCode(N64Key::B))
				{
					grp->setStaggerType(1);
					if(landscapeSaved)
						e.layoutPos[0].pos.y = int16_t(e.layoutPos[0].pos.y - abUpOffset);
				}
			}
		}
		if(hasSavedPositions || !hasShoulderGroups)
			touchLayoutVersion = 5;
		// else: fresh install; leave the version as-is so the
		// shoulder shift applies once default positions have
		// been saved (spacing/stagger guards above keep the
		// re-run from overriding later customisation).
	}
	// bh-diag: landscape A was hard to hit (user report).
	// A is the lowest/rightmost button (au diagonal drops it
	// half a button below B) and aq lowered the whole
	// landscape stack ~3mm while au only raised A/B ~1.5mm,
	// leaving A's hit area (button + spacing padding) only
	// ~2-3mm from the bottom edge -- inside the Android
	// bottom-gesture / edge-rejection zone and where the
	// thumb meets the bezel. Portrait keeps +3mm more bottom
	// padding, which is why only landscape felt wrong; the
	// hit rect itself matches the sprite and A/B is checked
	// before the C group, so nothing steals the touch.
	// Raise the landscape A/B group ~3mm and shift it ~1mm
	// left for edge clearance; portrait untouched. One-time
	// migration; later user customisation is kept.
	if(touchLayoutVersion < 6)
	{
		auto &vController = EmuApp::get(appContext()).defaultVController();
		int topmostY{};
		bool hasSavedPositions{};
		for(auto &e : vController.deviceElements())
		{
			if((e.layoutOrigin() == LB2DO || e.layoutOrigin() == RB2DO)
				&& e.layoutPos[0].pos.x != -1)
			{
				hasSavedPositions = true;
				topmostY = std::min(topmostY, int(e.layoutPos[0].pos.y));
			}
		}
		if(hasSavedPositions)
		{
			// aq used topmost/20 for ~3mm, so /60 is ~1mm.
			int upOffset = std::clamp(-topmostY / 20, 16, 80);
			int leftOffset = std::clamp(-topmostY / 60, 6, 28);
			for(auto &e : vController.deviceElements())
			{
				auto buttons = e.buttons();
				bool abOnly = buttons.size() == 2
					&& std::ranges::all_of(buttons, [](const auto &b)
					{
						return !b.key.isAppKey()
							&& (b.key[0] == KeyCode(N64Key::A)
								|| b.key[0] == KeyCode(N64Key::B));
					});
				if(abOnly && e.layoutOrigin() == RB2DO
					&& e.layoutPos[0].pos.x != -1)
				{
					e.layoutPos[0].pos.y = int16_t(e.layoutPos[0].pos.y - upOffset);
					e.layoutPos[0].pos.x = int16_t(e.layoutPos[0].pos.x - leftOffset);
				}
			}
			touchLayoutVersion = 6;
		}
		// else: fresh install; leave the version as-is so the
		// shift applies once default positions have been saved.
	}
	// bj-diag: A/B back to a flat side-by-side row (user
	// decision). Even after the bh raise, the lower part of
	// A (the au diagonal drops it half a button below B, so
	// it alone sits closest to the bottom edge) still felt
	// unresponsive in landscape. Flattening the stagger
	// (type 1 -> 2, shared by both orientations) lifts A's
	// bottom edge by a quarter button height at the same
	// group centre and lowers the group top, widening the
	// gap to the C diamond; the landscape group also rises
	// ~1.5mm more, so both buttons end up well clear of the
	// bottom edge/gesture zone while the top stays below
	// where the diagonal B top was. Portrait already keeps
	// +3mm more bottom padding, so its centre is untouched.
	// B stays left, A right (order restored if reversed),
	// and the group is forced to a single row of 2. Only an
	// exact A/B group is touched; split/merged groups are
	// left alone. One-time migration; later user
	// customisation is kept.
	if(touchLayoutVersion < 7)
	{
		auto &vController = EmuApp::get(appContext()).defaultVController();
		int topmostY{};
		bool hasSavedPositions{};
		for(auto &e : vController.deviceElements())
		{
			if((e.layoutOrigin() == LB2DO || e.layoutOrigin() == RB2DO)
				&& e.layoutPos[0].pos.x != -1)
			{
				hasSavedPositions = true;
				topmostY = std::min(topmostY, int(e.layoutPos[0].pos.y));
			}
		}
		// aq used topmost/20 for ~3mm, so /40 is ~1.5mm.
		int upOffset = std::clamp(-topmostY / 40, 8, 42);
		for(auto &e : vController.deviceElements())
		{
			auto *grp = e.buttonGroup();
			if(!grp || grp->buttons.size() != 2)
				continue;
			bool abOnly = std::ranges::all_of(grp->buttons, [](const auto &b)
			{
				return !b.key.isAppKey()
					&& (b.key[0] == KeyCode(N64Key::A)
						|| b.key[0] == KeyCode(N64Key::B));
			});
			if(!abOnly
				|| grp->buttons[0].key[0] == grp->buttons[1].key[0])
				continue;
			if(grp->buttons[0].key[0] == KeyCode(N64Key::A))
				std::swap(grp->buttons[0], grp->buttons[1]);
			grp->layout.rowItems = 2;
			grp->setStaggerType(2); // flat: B left, A right, same height
			if(hasSavedPositions && e.layoutOrigin() == RB2DO
				&& e.layoutPos[0].pos.x != -1)
				e.layoutPos[0].pos.y = int16_t(e.layoutPos[0].pos.y - upOffset);
		}
		if(hasSavedPositions)
			touchLayoutVersion = 7;
		// else: fresh install; the flattening above already
		// applies, but leave the version as-is so the aq-bj
		// position shifts still run on the next launch once
		// default positions have been saved (au re-applies
		// the diagonal there, then this block flattens it
		// again and marks version 7).
	}
	// bk-diag: fine balance pass (user request, from the
	// bj screenshot). The bj landscape A/B raise (~1.5mm on
	// top of bh's ~3mm) went a little too far, so give
	// back about half of it (~0.75mm down); the flat row
	// still keeps both buttons' bottom edges well clear of
	// the bottom edge/gesture zone that made A feel
	// unresponsive. The landscape D-Pad rises ~1mm to
	// balance the left stack (more clearance from the
	// stick below, still clear of L/Z above). Portrait is
	// untouched. Only an exact A/B group and the D-Pad
	// element are touched; split/merged groups are left
	// alone. One-time migration; later user customisation
	// is kept.
	if(touchLayoutVersion < 8)
	{
		auto &vController = EmuApp::get(appContext()).defaultVController();
		int topmostY{};
		bool hasSavedPositions{};
		for(auto &e : vController.deviceElements())
		{
			if((e.layoutOrigin() == LB2DO || e.layoutOrigin() == RB2DO)
				&& e.layoutPos[0].pos.x != -1)
			{
				hasSavedPositions = true;
				topmostY = std::min(topmostY, int(e.layoutPos[0].pos.y));
			}
		}
		if(hasSavedPositions)
		{
			// aq used topmost/20 for ~3mm, so /80 is
			// ~0.75mm and /60 is ~1mm.
			int abDownOffset = std::clamp(-topmostY / 80, 4, 21);
			int dpadUpOffset = std::clamp(-topmostY / 60, 6, 28);
			for(auto &e : vController.deviceElements())
			{
				if(e.layoutPos[0].pos.x == -1)
					continue;
				if(e.dPad() && e.layoutOrigin() == LB2DO)
				{
					e.layoutPos[0].pos.y = int16_t(e.layoutPos[0].pos.y - dpadUpOffset);
					continue;
				}
				auto *grp = e.buttonGroup();
				if(!grp || grp->buttons.size() != 2)
					continue;
				bool abOnly = std::ranges::all_of(grp->buttons, [](const auto &b)
				{
					return !b.key.isAppKey()
						&& (b.key[0] == KeyCode(N64Key::A)
							|| b.key[0] == KeyCode(N64Key::B));
				});
				if(abOnly && e.layoutOrigin() == RB2DO)
					e.layoutPos[0].pos.y = int16_t(e.layoutPos[0].pos.y + abDownOffset);
			}
			touchLayoutVersion = 8;
		}
		// else: fresh install; leave the version as-is so
		// the aq-bk position shifts run on the next launch
		// once default positions have been saved.
	}
	// bl-diag: a little more air between A and B (user
	// request). Spacing is integer mm, so the smallest
	// step is the default 2mm -> 3mm (the C diamond was
	// narrowed to 1mm in au and is not touched). Spacing
	// is shared by both orientations. The group is
	// centre-anchored, so widening alone would move A
	// ~0.5mm toward the right edge; shift the centre
	// ~0.5mm left in both orientations instead, keeping
	// A exactly where bk put it and moving only B away.
	// Only an exact A/B group still at the default
	// spacing is changed, so a user-customised spacing
	// (and split/merged groups) are left alone. One-time
	// migration; later user customisation is kept.
	if(touchLayoutVersion < 9)
	{
		auto &vController = EmuApp::get(appContext()).defaultVController();
		int topmostY{};
		bool hasSavedPositions{};
		for(auto &e : vController.deviceElements())
		{
			if((e.layoutOrigin() == LB2DO || e.layoutOrigin() == RB2DO)
				&& e.layoutPos[0].pos.x != -1)
			{
				hasSavedPositions = true;
				topmostY = std::min(topmostY, int(e.layoutPos[0].pos.y));
			}
		}
		if(hasSavedPositions)
		{
			// aq used topmost/20 for ~3mm, so /120 is ~0.5mm.
			int leftOffset = std::clamp(-topmostY / 120, 2, 14);
			for(auto &e : vController.deviceElements())
			{
				auto *grp = e.buttonGroup();
				if(!grp || grp->buttons.size() != 2 || grp->spacing() != 2)
					continue;
				bool abOnly = std::ranges::all_of(grp->buttons, [](const auto &b)
				{
					return !b.key.isAppKey()
						&& (b.key[0] == KeyCode(N64Key::A)
							|| b.key[0] == KeyCode(N64Key::B));
				});
				if(!abOnly || e.layoutOrigin() != RB2DO)
					continue;
				grp->layout.spacingMM = 3;
				if(e.layoutPos[0].pos.x != -1)
					e.layoutPos[0].pos.x = int16_t(e.layoutPos[0].pos.x - leftOffset);
				if(e.layoutPos[1].pos.x != -1)
					e.layoutPos[1].pos.x = int16_t(e.layoutPos[1].pos.x - leftOffset);
			}
			touchLayoutVersion = 9;
		}
		// else: fresh install; leave the version as-is so
		// the aq-bl migrations run on the next launch once
		// default positions have been saved.
	}
	// bm-diag: C diamond spacing 1mm -> 0mm (user
	// request; even 1mm still looks wide in the Edit
	// Buttons preview). Spacing 0 was already a valid
	// value (setSpacing/validate accept 0..8 and Custom
	// Value allowed 0), it just was not in the preset
	// list; TouchConfigView now offers 0mm too. The
	// group is centre-anchored, so narrowing shrinks
	// the diamond ~2mm in both dimensions around its
	// centre with no edge risk and no position shift.
	// Spacing is shared by both orientations. Only an
	// exact C group still at the au default (1mm) is
	// changed, so a user-customised spacing (and
	// split/merged groups) are left alone. One-time
	// migration; later user customisation is kept.
	if(touchLayoutVersion < 10)
	{
		auto &vController = EmuApp::get(appContext()).defaultVController();
		bool hasSavedPositions{};
		for(auto &e : vController.deviceElements())
		{
			if((e.layoutOrigin() == LB2DO || e.layoutOrigin() == RB2DO)
				&& e.layoutPos[0].pos.x != -1)
				hasSavedPositions = true;
			auto *grp = e.buttonGroup();
			if(!grp || grp->buttons.size() != 4 || grp->spacing() != 1)
				continue;
			bool cOnly = std::ranges::all_of(grp->buttons, [](const auto &b)
			{
				return !b.key.isAppKey()
					&& (b.key[0] == KeyCode(N64Key::CUp)
						|| b.key[0] == KeyCode(N64Key::CRight)
						|| b.key[0] == KeyCode(N64Key::CDown)
						|| b.key[0] == KeyCode(N64Key::CLeft));
			});
			// All four distinct C keys, not a merged dup.
			if(cOnly)
			{
				for(auto key : {N64Key::CUp, N64Key::CRight,
					N64Key::CDown, N64Key::CLeft})
				{
					if(std::ranges::count_if(grp->buttons,
						[key](const auto &b)
						{ return b.key[0] == KeyCode(key); }) != 1)
						cOnly = false;
				}
			}
			if(cOnly)
				grp->layout.spacingMM = 0;
		}
		if(hasSavedPositions)
			touchLayoutVersion = 10;
		// else: fresh install; the spacing above already
		// applies, but leave the version as-is so the
		// aq-bl position shifts still run on the next
		// launch once default positions have been saved
		// (the spacing guard keeps the re-run from
		// overriding later customisation).
	}
	// bn-diag: move Z from the left shoulder group to the
	// left of R (user request; Z is often held together
	// with stick movement, so it should not share the
	// stick thumb's side). Only the exact default groups
	// ({L,Z} and {R}) are converted; split/merged/custom
	// groups are left alone. Group positions are
	// centre-anchored, so both group centres shift left
	// by half a button pitch ((button size + spacing)/2,
	// per-group spacing) to keep L and R exactly where
	// they were, with Z appearing left of R. The same px
	// offset applies to both orientations (pos.x
	// decreasing moves left for LB and RB origins alike);
	// unsaved positions (pos.x == -1) are untouched.
	// One-time migration; later user customisation is
	// kept.
	if(touchLayoutVersion < 11)
	{
		auto &vController = EmuApp::get(appContext()).defaultVController();
		int topmostY{};
		bool hasSavedPositions{};
		for(auto &e : vController.deviceElements())
		{
			if((e.layoutOrigin() == LB2DO || e.layoutOrigin() == RB2DO)
				&& e.layoutPos[0].pos.x != -1)
			{
				hasSavedPositions = true;
				topmostY = std::min(topmostY, int(e.layoutPos[0].pos.y));
			}
		}
		int lzIdx{-1};
		int rIdx{-1};
		auto elems = vController.deviceElements();
		for(int i = 0; i < int(elems.size()); i++)
		{
			auto &e = elems[i];
			auto *grp = e.buttonGroup();
			if(!grp)
				continue;
			auto hasKey = [&](N64Key key)
			{
				return std::ranges::count_if(grp->buttons,
					[key](const auto &b)
					{ return !b.key.isAppKey()
						&& b.key[0] == KeyCode(key); }) == 1;
			};
			if(grp->buttons.size() == 2
				&& hasKey(N64Key::L) && hasKey(N64Key::Z))
				lzIdx = i;
			else if(grp->buttons.size() == 1 && hasKey(N64Key::R))
				rIdx = i;
		}
		if(lzIdx >= 0 && rIdx >= 0)
		{
			auto *lzGrp = elems[lzIdx].buttonGroup();
			auto *rGrp = elems[rIdx].buttonGroup();
			auto zIt = std::ranges::find_if(lzGrp->buttons,
				[](const auto &b)
				{ return !b.key.isAppKey()
					&& b.key[0] == KeyCode(N64Key::Z); });
			auto zButton = *zIt;
			lzGrp->buttons.erase(zIt);
			rGrp->buttons.insert(rGrp->buttons.begin(), zButton);
			lzGrp->layout.rowItems = 1;
			rGrp->layout.rowItems = 2;
			// aq used topmost/20 for ~3mm, so /60 is ~1mm.
			// Half pitch in mm100x: (buttonSize + spacing)/2.
			auto shiftCentreLeft = [&](auto &e, int spacingMM)
			{
				if(!hasSavedPositions || topmostY >= 0)
					return;
				int halfPitchMM100x = (int(vController.buttonSize())
					+ spacingMM * 100) / 2;
				int offset = (-topmostY * halfPitchMM100x) / (60 * 100);
				for(auto &lPos : e.layoutPos)
				{
					if(lPos.pos.x != -1)
						lPos.pos.x = int16_t(lPos.pos.x - offset);
				}
			};
			shiftCentreLeft(elems[lzIdx], lzGrp->spacing());
			shiftCentreLeft(elems[rIdx], rGrp->spacing());
		}
		if(hasSavedPositions)
			touchLayoutVersion = 11;
		// else: fresh install; the default components are
		// already L alone / Z-R, so no {L,Z}+{R} pair
		// exists and this is a no-op. Leave the version
		// as-is so the aq-bm position shifts still run on
		// the next launch once default positions have been
		// saved (the exact-group guard keeps the re-run
		// from touching the new groups).
	}
}

bool N64System::readConfig(ConfigType type, MapIO &io, unsigned key)
{
	if(type == ConfigType::MAIN)
	{
		switch(key)
		{
			case CFGKEY_RENDERER:
			{
				// ab-diag: GLideN64 cut; discard any persisted
				// renderer choice so old configs cannot enter
				// the GLide path.
				bool discard{};
				bool ok = readOptionValue(io, discard);
				useAngrylion = true;
				return ok;
			}
			case CFGKEY_RSP:
			{
				// ab-diag: old bool HLE/CXD4 choice discarded.
				bool discard{};
				return readOptionValue(io, discard);
			}
			case CFGKEY_RENDERER_MODE:
			{
				// ar-diag: paraLLEl-RDP is the default; only
				// an explicitly saved 0 selects Angrylion.
				// (Pre-ar configs never wrote 0, so an old
				// explicit Angrylion choice is indistinguishable
				// from unset and lands on paraLLEl once; from
				// ar on, choosing Angrylion writes 0.)
				int v{};
				bool ok = readOptionValue(io, v);
				rendererMode = v == 1 ? 1 : 0;
				useAngrylion = rendererMode == 0;
				return ok;
			}
			case CFGKEY_RSP_MODE:
			{
				int v{};
				bool ok = readOptionValue(io, v);
				// ad-diag: only an explicit 1 selects the CXD4
				// fallback; anything else is Parallel (default).
				// ac never persisted its CXD4 default, so ac
				// configs land on Parallel.
				rspMode = v == 1 ? 1 : 0;
				return ok;
			}
			case CFGKEY_VI_OVERLAY:
			{
				// aw-diag: diagnostic switch folded away;
				// persisted value discarded, default fixed.
				int discard{};
				bool ok = readOptionValue(io, discard);
				viOverlayMode = 0;
				return ok;
			}
			case CFGKEY_THREADS:
			{
				// aw-diag: diagnostic switch folded away;
				// persisted value discarded, default fixed.
				int discard{};
				bool ok = readOptionValue(io, discard);
				threadMode = 0;
				return ok;
			}
			case CFGKEY_DISABLE_EXTRA_MEM:
			{
				bool v{};
				bool ok = readOptionValue(io, v);
				disableExtraMem = v;
				return ok;
			}
			case CFGKEY_CPU_MODE:
			{
				int v{};
				bool ok = readOptionValue(io, v);
				// bt: 0 = Auto (default), 1 = Dynarec,
				// 2 = Interpreter.
				cpuMode = v >= 0 && v <= 2 ? v : 0;
				return ok;
			}
			case CFGKEY_VK_PACING:
			{
				// aw-diag: diagnostic switch folded away;
				// persisted value discarded, default fixed.
				int discard{};
				bool ok = readOptionValue(io, discard);
				vkPacingMode = 0;
				return ok;
			}
			case CFGKEY_VK_RDP_SYNC:
			{
				// aw-diag: diagnostic switch folded away;
				// persisted value discarded, default fixed.
				int discard{};
				bool ok = readOptionValue(io, discard);
				vkRdpSyncMode = 0;
				return ok;
			}
			case CFGKEY_VK_UPSCALE:
			{
				int v{};
				bool ok = readOptionValue(io, v);
				// am-diag: 0 = 1x native default, 1 = 2x, 2 = 4x.
				// 2x/4x are Pro-only: a value saved by an older
				// free build (or copied from Pro) is forced back
				// to 1x here, so the menu also shows 1x and the
				// next config write drops the key entirely.
				vkUpscaleMode = v >= 1 && v <= 2 && isProPackage() ? v : 0;
				return ok;
			}
			case CFGKEY_TOUCH_LAYOUT:
			{
				int v{};
				bool ok = readOptionValue(io, v);
				touchLayoutVersion = v;
				return ok;
			}
			case CFGKEY_VK_PRESENT:
			{
				// aw-diag: diagnostic switch folded away;
				// persisted value discarded, default fixed.
				int discard{};
				bool ok = readOptionValue(io, discard);
				vkPresentMode = 0;
				return ok;
			}
			case CFGKEY_VK_SSAA:
			{
				int v{};
				bool ok = readOptionValue(io, v);
				// av-diag: only an explicit 1 enables SSAA;
				// off is the default. SSAA is Pro-only: a
				// value saved by an older free build (or
				// copied from Pro) is forced back to Off
				// here, so the menu also shows Off and the
				// next config write drops the key entirely.
				vkSsaaMode = v == 1 && isProPackage() ? 1 : 0;
				return ok;
			}
			case CFGKEY_VK_VI_FILTER:
			{
				int v{};
				bool ok = readOptionValue(io, v);
				// bc-diag: migrate the bb group switch;
				// explicit 0 meant all five off. A saved
				// mask (key 318) read later overrides this.
				vkViFilterMask = 31; // bd: VI filters all on fixed
				return ok;
			}
			case CFGKEY_VK_VI_FILTER_MASK:
			{
				int v{};
				bool ok = readOptionValue(io, v);
				// bc-diag: only the five known bits count;
				// all on (31) is the default.
				vkViFilterMask = 31; // bd: ignore saved mask
				return ok;
			}
			case CFGKEY_DIAG_GL_STATE_RESTORE:
			{
				bool discard{};
				bool ok = readOptionValue(io, discard);
				diagGlStateRestore = true;
				return ok;
			}
			case CFGKEY_DIAG_DEPTH_MODE:
			{
				// w-diag: depth A/B ruled out (all modes
				// identical on device); do not carry a
				// persisted non-default mode into w.
				// The menu can still select it for a
				// reload within this app session.
				int discard{};
				bool ok = readOptionValue(io, discard);
				diagDepthMode = 0;
				return ok;
			}
			case CFGKEY_DIAG_PRESENT_MODE:
			{
				// x-diag: present A/B ruled out (all modes
				// identical); do not carry a persisted
				// non-default mode into x.
				int discard{};
				bool ok = readOptionValue(io, discard);
				diagPresentMode = 0;
				return ok;
			}
			case CFGKEY_DIAG_GLIDE_PRESET:
			{
				// z-diag: color copy Off (preset 4) is the
				// new default; do not carry a persisted
				// y-diag preset into z. The menu can still
				// select A/B presets for a reload within
				// this app session.
				// ab-diag: GLideN64 is cut (see
				// useAngrylion); preset value is dormant.
				int discard{};
				bool ok = readOptionValue(io, discard);
				diagGlidePreset = 4;
				return ok;
			}
		}
	}
	return false;
}

void N64System::writeConfig(ConfigType type, FileIO &io)
{
	if(type == ConfigType::MAIN)
	{
		// ar-diag: renderer switch persisted; paraLLEl (1)
		// is the default and is not written, Angrylion (0)
		// is written explicitly so it survives the default.
		writeOptionValueIfNotDefault(io, CFGKEY_RENDERER_MODE, rendererMode, 1);
		writeOptionValueIfNotDefault(io, CFGKEY_RSP_MODE, rspMode, 0); // ad-diag: Parallel default
		writeOptionValueIfNotDefault(io, CFGKEY_DISABLE_EXTRA_MEM, disableExtraMem, false);
		writeOptionValueIfNotDefault(io, CFGKEY_CPU_MODE, cpuMode, 0); // bt: Auto default
		writeOptionValueIfNotDefault(io, CFGKEY_VK_UPSCALE, isProPackage() ? vkUpscaleMode : 0, 0); // aw-diag: Resolution, 1x native default; 2x/4x Pro-only, never persisted by the free package
		// folded diagnostic switches (VI Overlay/Threads/Pacing/RDP Sync/Present) are not persisted
		writeOptionValue(io, CFGKEY_TOUCH_LAYOUT, touchLayoutVersion); // an-diag: always persist migration marker
		writeOptionValueIfNotDefault(io, CFGKEY_VK_SSAA, isProPackage() ? vkSsaaMode : 0, 0); // av-diag: SSAA off default; Pro-only, never persisted by the free package
		writeOptionValueIfNotDefault(io, CFGKEY_VK_VI_FILTER_MASK, vkViFilterMask, 31); // bc-diag: VI filters all on default
		// depth mode intentionally not persisted (see readConfig)
		// present mode intentionally not persisted (see readConfig)
		// glide preset intentionally not persisted (see readConfig)
	}
}

}
